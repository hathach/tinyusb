/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include <string.h>
#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("mtp_device.c")

#include "mock_dcd.h"

//--------------------------------------------------------------------+
// Fixture: one MTP interface, dcd calls recorded in a log, app callbacks driven by knobs
//--------------------------------------------------------------------+
enum {
  EP_CTRL_OUT = 0x00,
  EP_CTRL_IN  = 0x80,
  EP_EVT_IN   = 0x81,
  EP_OUT      = 0x02,
  EP_IN       = 0x82,
};

enum { RHPORT = 0, BUFSIZE = CFG_TUD_MTP_EP_BUFSIZE, HDR = sizeof(mtp_container_header_t) };

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_MTP_DESC_LEN)
#define DESC_CONFIG(_epsize) { \
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, CONFIG_TOTAL_LEN, 0, 100), \
  TUD_MTP_DESCRIPTOR(0, 0, EP_EVT_IN, 8, 10, EP_OUT, EP_IN, _epsize) }

static const uint8_t desc_config_fs[] = DESC_CONFIG(64);
static const uint8_t desc_config_hs[] = DESC_CONFIG(512);
static const uint8_t* desc_config;
static uint16_t ep_mps;

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_config; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

// dcd call log. An IN transfer's bytes are snapshotted at submission: a dcd may copy them right
// away, so the driver must not fix the buffer up afterwards.
typedef enum { DCD_XFER, DCD_STALL, DCD_CLEAR_STALL } dcd_call_type_t;
typedef struct {
  dcd_call_type_t type;
  uint8_t ep;
  bool ep0_done; // EP0 transfer already driven by host_control(), skipped by expect_call()
  uint16_t len;
  uint8_t* buf;
  uint8_t data[BUFSIZE];
  uint32_t app_received; // app.received at submission: what a read was armed over
} dcd_call_t;

static dcd_call_t log_calls[64];
static uint32_t log_count;
static uint32_t log_cursor; // calls before it were already checked

// one outstanding transfer per endpoint, retired by its completion or a stall
typedef struct {
  bool active;
  uint8_t* buf;
  uint16_t len;
  const dcd_call_t* call;
} xfer_t;
static xfer_t xfers[2][16]; // [dir][epnum]

static int dcd_refuse_ep; // the dcd refuses the next transfer on this endpoint, once; -1: none
// an interrupt that fires, once, at the next stall of EP_IN; NULL: none
static void (*isr_at_in_stall)(void);

static uint32_t app_received_now(void);

static xfer_t* xfer_of(uint8_t ep) {
  return &xfers[tu_edpt_dir(ep)][tu_edpt_number(ep)];
}

static bool stub_edpt_xfer(uint8_t rhport, uint8_t ep, uint8_t* buf, uint16_t len, bool is_isr, int n) {
  (void) rhport; (void) is_isr; (void) n;
  if (ep == dcd_refuse_ep) {
    dcd_refuse_ep = -1;
    return false;
  }
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(log_calls), log_count);
  TEST_ASSERT_LESS_OR_EQUAL_MESSAGE(BUFSIZE, len, "transfer longer than the endpoint buffer");
  dcd_call_t* c = &log_calls[log_count++];
  *c = (dcd_call_t){ .type = DCD_XFER, .ep = ep, .len = len, .buf = buf, .app_received = app_received_now() };
  if (tu_edpt_dir(ep) == TUSB_DIR_IN && len) memcpy(c->data, buf, len);
  xfer_t* x = xfer_of(ep);
  TEST_ASSERT_FALSE_MESSAGE(x->active, "transfer queued on a busy endpoint");
  *x = (xfer_t){ true, buf, len, c };
  return true;
}
static void fire(void (**isr)(void)) {
  void (*const f)(void) = *isr;
  *isr = NULL;
  if (f) f();
}
static void stub_edpt_stall(uint8_t rhport, uint8_t ep, int n) {
  (void) rhport; (void) n;
  log_calls[log_count++] = (dcd_call_t){ .type = DCD_STALL, .ep = ep };
  if (ep == EP_IN) fire(&isr_at_in_stall);
  xfer_of(ep)->active = false; // a dcd disables the endpoint, dropping its transfer
}
static void stub_edpt_clear_stall(uint8_t rhport, uint8_t ep, int n) {
  (void) rhport; (void) n;
  log_calls[log_count++] = (dcd_call_t){ .type = DCD_CLEAR_STALL, .ep = ep };
}
// a dcd that supports dcd_edpt_abort_xfer(): the transfer is dropped without a stall
static uint32_t abort_calls;
static bool stub_edpt_abort_xfer(uint8_t rhport, uint8_t ep, int n) {
  (void) rhport; (void) n;
  abort_calls++;
  xfer_of(ep)->active = false;
  return true;
}
static void stub_int_enable(uint8_t rhport, int n) {
  (void) rhport; (void) n;
}
// the host drained the abandoned data IN after the dcd reported its next command
static void isr_in_drained(void) {
  xfer_of(EP_IN)->active = false; // not host_finish(): the command already overwrote the buffer
  dcd_event_xfer_complete(RHPORT, EP_IN, BUFSIZE, XFER_RESULT_SUCCESS, true);
}
// events the usbd queue accepted: usbd invokes the hook only for an event it queued
static uint32_t events_queued;
void tud_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr) {
  (void) rhport; (void) eventid; (void) in_isr;
  events_queued++;
}
// interrupt producers queue n filler events, every one accepted; a filler runs func (NULL: nothing)
static void isr_send_fillers(unsigned n, osal_task_func_t func) {
  const dcd_event_t filler = { .rhport = RHPORT, .event_id = USBD_EVENT_FUNC_CALL, .func_call = { .func = func } };
  const uint32_t queued = events_queued;
  for (unsigned i = 0; i < n; i++) dcd_event_handler(&filler, true);
  TEST_ASSERT_EQUAL_MESSAGE(n, events_queued - queued, "filler event rejected by a full queue");
}
// interrupt producers take every slot of the (empty) event queue
static void isr_fill_queue(void) {
  isr_send_fillers(CFG_TUD_TASK_QUEUE_SZ, NULL);
}
static void run_task_until_idle(void) {
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ / CFG_TUD_TASK_EVENTS_PER_RUN + 2; i++) tud_task();
}
static bool stub_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc, int n) {
  (void) rhport; (void) desc; (void) n;
  return true;
}

// next unchecked call must be `type` on `ep` (and `len` for a transfer); returns it
static const dcd_call_t* expect_call(dcd_call_type_t type, uint8_t ep, uint16_t len) {
  while (log_cursor < log_count && log_calls[log_cursor].ep0_done) log_cursor++;
  TEST_ASSERT_MESSAGE(log_cursor < log_count, "expected a dcd call, got none");
  const dcd_call_t* c = &log_calls[log_cursor++];
  TEST_ASSERT_EQUAL_MESSAGE(type, c->type, "dcd call type");
  TEST_ASSERT_EQUAL_HEX8_MESSAGE(ep, c->ep, "dcd call endpoint");
  if (type == DCD_XFER) {
    TEST_ASSERT_EQUAL_MESSAGE(len, c->len, "dcd transfer length");
  }
  return c;
}
static void expect_no_more_calls(void) {
  while (log_cursor < log_count && log_calls[log_cursor].ep0_done) log_cursor++;
  TEST_ASSERT_EQUAL_MESSAGE(log_count, log_cursor, "unexpected dcd call");
}
static void expect_stall_both(void) {
  expect_call(DCD_STALL, EP_OUT, 0);
  expect_call(DCD_STALL, EP_IN, 0);
}
static void expect_command_read(void) {
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
}
static void expect_bulk_reset(void) {
  expect_call(DCD_STALL, EP_OUT, 0);
  expect_call(DCD_CLEAR_STALL, EP_OUT, 0);
  expect_call(DCD_STALL, EP_IN, 0);
  expect_call(DCD_CLEAR_STALL, EP_IN, 0);
}
static void expect_bulk_aborted(void) {
  expect_bulk_reset();
  expect_command_read();
}

// the host finishes the outstanding transfer on `ep`: fills an OUT read with `len` bytes of
// `data`, or retires an IN transfer after checking its buffer was left alone while queued. Its
// completion event is not queued yet.
static void host_finish(uint8_t ep, const void* data, uint32_t len) {
  xfer_t* x = xfer_of(ep);
  TEST_ASSERT_TRUE_MESSAGE(x->active, "completion for an endpoint with no transfer queued");
  TEST_ASSERT_LESS_OR_EQUAL_MESSAGE(x->len, len, "completion longer than the queued transfer");
  if (tu_edpt_dir(ep) == TUSB_DIR_OUT) {
    if (len) memcpy(x->buf, data, len);
  } else {
    TEST_ASSERT_EQUAL_MESSAGE(x->len, len, "IN transfer completed short");
    if (len) TEST_ASSERT_EQUAL_MEMORY_MESSAGE(x->call->data, x->buf, len, "IN buffer changed while queued");
  }
  x->active = false;
}
static void host_complete(uint8_t ep, const void* data, uint32_t len, xfer_result_t result) {
  host_finish(ep, data, len);
  dcd_event_xfer_complete(RHPORT, ep, len, result, false);
  tud_task();
}
static void host_out(const void* data, uint32_t len) {
  host_complete(EP_OUT, data, len, XFER_RESULT_SUCCESS);
}
static void host_in_done(uint32_t len) {
  host_complete(EP_IN, NULL, len, XFER_RESULT_SUCCESS);
}

static uint32_t next_tid = 1;
static mtp_container_command_t make_command(uint16_t code, const uint32_t* params, uint8_t nparams) {
  mtp_container_command_t cmd = { .header = { .len = HDR + 4u * nparams, .type = MTP_CONTAINER_TYPE_COMMAND_BLOCK,
                                              .code = code, .transaction_id = next_tid++ } };
  if (nparams) memcpy(cmd.params, params, 4u * nparams);
  return cmd;
}
static uint32_t host_command(uint16_t code, const uint32_t* params, uint8_t nparams) {
  const mtp_container_command_t cmd = make_command(code, params, nparams);
  host_out(&cmd, cmd.header.len);
  return cmd.header.transaction_id;
}

// Drive a control request through every stage, completing each EP0 transfer the stack queues
// until its status stage is done. Other endpoints' calls stay in the log for expect_call().
// `data_out` fills the data stage read, `data_in` receives what the device sends; returns the
// data stage length, or -1 if the request was stalled instead of completed.
static int host_control(const tusb_control_request_t* req, const void* data_out, uint8_t* data_in) {
  int data_len = 0;
  bool status_done = false;
  // the status stage runs opposite to the data stage; IN when there is no data stage
  const uint8_t status_ep = (req->wLength && req->bmRequestType_bit.direction == TUSB_DIR_IN) ? EP_CTRL_OUT : EP_CTRL_IN;
  uint32_t scan = log_count;
  dcd_event_setup_received(RHPORT, (const uint8_t*) req, false);
  tud_task();
  while (!status_done) {
    bool progressed = false;
    for (; scan < log_count; scan++) {
      dcd_call_t* c = &log_calls[scan];
      if (tu_edpt_number(c->ep) != 0) continue;
      c->ep0_done = true;
      if (c->type == DCD_STALL) return -1;
      if (c->type != DCD_XFER) continue;
      if (c->ep == status_ep && c->len == 0) {
        status_done = true;
      } else if (c->ep == EP_CTRL_IN) {
        if (data_in) memcpy(data_in + data_len, c->buf, c->len);
        data_len += c->len;
      } else {
        memcpy(c->buf, (const uint8_t*) data_out + data_len, c->len);
        data_len += c->len;
      }
      xfer_of(c->ep)->active = false;
      dcd_event_xfer_complete(RHPORT, c->ep, c->len, XFER_RESULT_SUCCESS, false);
      tud_task();
      progressed = true;
      scan++;
      break; // the completion may have queued more calls: rescan from here
    }
    TEST_ASSERT_TRUE_MESSAGE(progressed, "control request never reached its status stage");
  }
  return data_len;
}

//--------------------------------------------------------------------+
// Application callbacks
//--------------------------------------------------------------------+
typedef enum { APP_NO_DATA, APP_SEND, APP_RECEIVE } app_data_mode_t;

static struct {
  app_data_mode_t data_mode;
  uint32_t data_len;      // bytes to send (APP_SEND) or expected (APP_RECEIVE)
  int32_t cmd_ret, xfer_ret, complete_ret;
  bool defer_response;    // complete_cb returns without responding
  uint32_t respond_at_xfer; // data_xfer_cb call number that responds instead of continuing (0: never)
  bool queue_twice;       // the first data_send/receive is repeated: the second must be refused
  bool silent;            // command_received_cb does nothing: the test drives the API itself
  bool receive_after_last; // data_xfer_cb arms a read after the last payload too
  bool rx_count_only;     // APP_RECEIVE counts the payload without storing it
  uint16_t resp_code;
  uint8_t resp_nparams;
  bool resp_refused_once; // the dcd refuses the first response, which the app retries unchanged

  uint32_t cmd_calls, xfer_calls, complete_calls, resp_complete_calls, cancel_calls, reset_calls, status_calls;
  uint8_t complete_phase;
  uint32_t received; // bytes received in APP_RECEIVE
  uint8_t rx[4 * BUFSIZE];
} app;

static uint8_t pattern(uint32_t i) { return (uint8_t) (i * 7 + 3); }
static uint32_t app_received_now(void) { return app.received; }

static void app_respond(tud_mtp_cb_data_t* cb) {
  if (cb->phase == MTP_PHASE_DATA) {
    cb->io_container.header->len = HDR; // early response: the header still describes the data
  } else {
    TEST_ASSERT_EQUAL_MESSAGE(HDR, cb->io_container.header->len, "driver must hand over a bare header");
  }
  cb->io_container.header->code = app.resp_code;
  for (uint8_t i = 0; i < app.resp_nparams; i++) mtp_container_add_uint32(&cb->io_container, 0x1000 + i);
  if (app.resp_refused_once) {
    app.resp_refused_once = false;
    dcd_refuse_ep = EP_IN;
    TEST_ASSERT_FALSE(tud_mtp_response_send(&cb->io_container));
    TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "response never attempted");
  }
  TEST_ASSERT_TRUE(tud_mtp_response_send(&cb->io_container));
}

static void app_send_next(tud_mtp_cb_data_t* cb) {
  mtp_container_info_t* io = &cb->io_container;
  const uint32_t offset = (cb->phase == MTP_PHASE_COMMAND) ? 0 : cb->total_xferred_bytes - HDR;
  const uint32_t n = tu_min32(app.data_len - offset, io->payload_bytes);
  for (uint32_t i = 0; i < n; i++) io->payload[i] = pattern(offset + i);
  if (cb->phase == MTP_PHASE_COMMAND) {
    io->header->len = HDR + app.data_len;
    TEST_ASSERT_TRUE(tud_mtp_data_send(io));
    if (app.queue_twice) TEST_ASSERT_FALSE(tud_mtp_data_send(io));
  } else if (n > 0) {
    TEST_ASSERT_TRUE(tud_mtp_data_send(io));
  }
}

const mtp_container_command_t* last_command;
int32_t tud_mtp_command_received_cb(tud_mtp_cb_data_t* cb) {
  app.cmd_calls++;
  last_command = cb->command_container;
  if (app.cmd_ret < 0) return app.cmd_ret;
  if (app.silent) return 0;
  switch (app.data_mode) {
    case APP_SEND: app_send_next(cb); break;
    case APP_RECEIVE:
      TEST_ASSERT_TRUE(tud_mtp_data_receive(&cb->io_container));
      if (app.queue_twice) TEST_ASSERT_FALSE(tud_mtp_data_receive(&cb->io_container));
      break;
    default: app_respond(cb); break;
  }
  return 0;
}

int32_t tud_mtp_data_xfer_cb(tud_mtp_cb_data_t* cb) {
  app.xfer_calls++;
  if (app.xfer_ret < 0) return app.xfer_ret;
  if (app.respond_at_xfer == app.xfer_calls) {
    app_respond(cb);
    return 0;
  }
  if (app.data_mode == APP_SEND) {
    app_send_next(cb);
  } else if (app.data_mode == APP_RECEIVE) {
    mtp_container_info_t* io = &cb->io_container;
    if (!app.rx_count_only) {
      TEST_ASSERT_LESS_OR_EQUAL(sizeof(app.rx), app.received + io->payload_bytes);
      memcpy(app.rx + app.received, io->payload, io->payload_bytes);
    }
    app.received += io->payload_bytes;
    if (app.receive_after_last || cb->total_xferred_bytes < io->header->len) TEST_ASSERT_TRUE(tud_mtp_data_receive(io));
  }
  return 0;
}

int32_t tud_mtp_data_complete_cb(tud_mtp_cb_data_t* cb) {
  app.complete_calls++;
  app.complete_phase = cb->phase;
  if (app.complete_ret < 0) return app.complete_ret;
  if (!app.defer_response) app_respond(cb);
  return 0;
}

int32_t tud_mtp_response_complete_cb(tud_mtp_cb_data_t* cb) { (void) cb; app.resp_complete_calls++; return 0; }
bool tud_mtp_request_cancel_cb(tud_mtp_request_cb_data_t* cb) { (void) cb; app.cancel_calls++; return true; }
bool tud_mtp_request_device_reset_cb(tud_mtp_request_cb_data_t* cb) { (void) cb; app.reset_calls++; return true; }
int32_t tud_mtp_request_get_device_status_cb(tud_mtp_request_cb_data_t* cb) {
  app.status_calls++;
  uint16_t* buf16 = (uint16_t*)(uintptr_t) cb->buf;
  buf16[0] = 4;
  buf16[1] = MTP_RESP_OK;
  return 4;
}

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
static void log_reset(void) {
  log_count = log_cursor = 0;
}

// bus reset at `speed`, SET_CONFIGURATION, then the driver arms its first command read
static void open_device_desc(tusb_speed_t speed, const uint8_t* desc, uint16_t out_mps) {
  desc_config = desc;
  ep_mps = out_mps;
  dcd_event_bus_reset(RHPORT, speed, false);
  tud_task();
  log_reset();

  const tusb_control_request_t set_config = { .bmRequestType = 0x00, .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1 };
  TEST_ASSERT_EQUAL(0, host_control(&set_config, NULL, NULL));
  expect_command_read();
  expect_no_more_calls();
  memset(&app, 0, sizeof(app));
  app.resp_code = MTP_RESP_OK;
}
static void open_device(tusb_speed_t speed) {
  const bool is_hs = (speed == TUSB_SPEED_HIGH);
  open_device_desc(speed, is_hs ? desc_config_hs : desc_config_fs, is_hs ? 512 : 64);
}

void setUp(void) {
  dcd_int_disable_Ignore();
  dcd_int_enable_Stub(stub_int_enable);
  dcd_edpt_close_all_Ignore();
  dcd_set_address_Ignore();
  dcd_edpt0_status_complete_Ignore();
  dcd_edpt0_setup_begin_IgnoreAndReturn(true);
  dcd_edpt_open_Stub(stub_edpt_open);
  dcd_edpt_xfer_Stub(stub_edpt_xfer);
  dcd_edpt_stall_Stub(stub_edpt_stall);
  dcd_edpt_clear_stall_Stub(stub_edpt_clear_stall);
  dcd_edpt_abort_xfer_IgnoreAndReturn(false); // the stall + clear-stall stand-in, which the call log records
  memset(xfers, 0, sizeof(xfers));
  dcd_refuse_ep = -1;
  isr_at_in_stall = NULL;
  log_reset();

  if (!tud_inited()) {
    tusb_rhport_init_t dev_init = { .role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO };
    dcd_init_ExpectAndReturn(RHPORT, &dev_init, true);
    tusb_init(RHPORT, &dev_init);
  }
}

void tearDown(void) {}

//--------------------------------------------------------------------+
// Helpers for the common transaction shapes
//--------------------------------------------------------------------+
// the response container queued by `c`, carrying the `nparams` params app_respond() adds
static void check_response(const dcd_call_t* c, uint32_t tid, uint16_t code, uint8_t nparams) {
  const mtp_container_command_t* resp = (const mtp_container_command_t*) c->data;
  TEST_ASSERT_EQUAL(HDR + 4u * nparams, resp->header.len);
  TEST_ASSERT_EQUAL(MTP_CONTAINER_TYPE_RESPONSE_BLOCK, resp->header.type);
  TEST_ASSERT_EQUAL_HEX16(code, resp->header.code);
  TEST_ASSERT_EQUAL(tid, resp->header.transaction_id);
  for (uint8_t i = 0; i < nparams; i++) TEST_ASSERT_EQUAL_HEX32(0x1000 + i, resp->params[i]);
}

// A response is queued on IN; check it, retire it, expect the next command read.
static void expect_response(uint32_t tid, uint16_t code, uint8_t nparams) {
  const dcd_call_t* c = expect_call(DCD_XFER, EP_IN, HDR + 4u * nparams);
  check_response(c, tid, code, nparams);
  expect_no_more_calls();
  host_in_done(c->len);
  expect_command_read();
  expect_no_more_calls();
}

// a data-OUT transaction the host declares `total` payload bytes for; returns the tid
static uint32_t start_data_out(uint32_t total, uint8_t* pkt) {
  app.data_mode = APP_RECEIVE;
  const uint32_t tid = host_command(MTP_OP_SEND_OBJECT_INFO, NULL, 0);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();
  mtp_container_header_t* h = (mtp_container_header_t*) pkt;
  *h = (mtp_container_header_t){ .len = HDR + total, .type = MTP_CONTAINER_TYPE_DATA_BLOCK, .code = MTP_OP_SEND_OBJECT_INFO, .transaction_id = tid };
  for (uint32_t i = HDR; i < BUFSIZE; i++) pkt[i] = pattern(i - HDR);
  return tid;
}

// a data-IN transaction the app sends `len` payload bytes for; returns the tid
static uint32_t start_data_in(uint32_t len) {
  app.data_mode = APP_SEND;
  app.data_len = len;
  return host_command(MTP_OP_GET_DEVICE_INFO, NULL, 0);
}

// the next command, OpenSession, is answered OK
static void expect_next_command_ok(void) {
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  expect_response(tid, MTP_RESP_OK, 0);
}

static mtp_container_info_t headered_io(void) {
  mtp_container_header_t* h = (mtp_container_header_t*) xfer_of(EP_OUT)->buf;
  return (mtp_container_info_t){ .header = h, .payload = (uint8_t*) h + HDR, .payload_bytes = BUFSIZE - HDR };
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
static void check_no_data_command(tusb_speed_t speed) {
  open_device(speed);
  app.resp_nparams = 1;
  const uint32_t p[] = { 0xAABBCCDD };
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, p, 1);
  TEST_ASSERT_EQUAL(1, app.cmd_calls);
  expect_response(tid, MTP_RESP_OK, 1);
  TEST_ASSERT_EQUAL(1, app.resp_complete_calls);
}

void test_no_data_command_fs(void) { check_no_data_command(TUSB_SPEED_FULL); }
void test_no_data_command_hs(void) { check_no_data_command(TUSB_SPEED_HIGH); }

// data IN of `len` payload bytes, ending with a ZLP when `zlp`: every block's bytes are checked
static void check_data_in_len(tusb_speed_t speed, uint32_t len, bool zlp) {
  open_device(speed);
  const uint32_t tid = start_data_in(len);
  uint32_t sent = 0; // container bytes, header included
  while (sent < HDR + len) {
    const uint16_t n = (uint16_t) tu_min32(HDR + len - sent, BUFSIZE);
    const dcd_call_t* c = expect_call(DCD_XFER, EP_IN, n);
    uint32_t i = 0;
    if (sent == 0) {
      const mtp_container_header_t* h = (const mtp_container_header_t*) c->data;
      TEST_ASSERT_EQUAL(HDR + len, h->len);
      TEST_ASSERT_EQUAL(MTP_CONTAINER_TYPE_DATA_BLOCK, h->type);
      TEST_ASSERT_EQUAL(tid, h->transaction_id);
      i = HDR;
    }
    for (; i < n; i++) TEST_ASSERT_EQUAL_HEX8(pattern(sent + i - HDR), c->data[i]);
    expect_no_more_calls();
    host_in_done(n);
    sent += n;
  }
  if (zlp) {
    expect_call(DCD_XFER, EP_IN, 0);
    expect_no_more_calls();
    TEST_ASSERT_EQUAL(0, app.complete_calls);
    host_in_done(0);
  }
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  TEST_ASSERT_EQUAL(MTP_PHASE_DATA_COMPLETE, app.complete_phase);
  expect_response(tid, MTP_RESP_OK, 0);
}

// 700 bytes = 512 + 200, no ZLP since the last packet is short
void test_data_in_fs(void) { check_data_in_len(TUSB_SPEED_FULL, 700, false); }
void test_data_in_hs(void) { check_data_in_len(TUSB_SPEED_HIGH, 700, false); }

// data OUT: the host declares 700 bytes in its container header; the app only asked for a read
static void check_data_out(tusb_speed_t speed) {
  open_device(speed);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(700, pkt);
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL(1, app.xfer_calls);
  TEST_ASSERT_EQUAL(BUFSIZE - HDR, app.received);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();

  for (uint32_t i = 0; i < 700 + HDR - BUFSIZE; i++) pkt[i] = pattern(BUFSIZE - HDR + i);
  host_out(pkt, 700 + HDR - BUFSIZE);
  TEST_ASSERT_EQUAL(2, app.xfer_calls);
  TEST_ASSERT_EQUAL(700, app.received);
  for (uint32_t i = 0; i < 700; i++) TEST_ASSERT_EQUAL_HEX8(pattern(i), app.rx[i]);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  TEST_ASSERT_EQUAL(MTP_PHASE_DATA_COMPLETE, app.complete_phase);
  expect_response(tid, MTP_RESP_OK, 0);
}

void test_data_out_fs(void) { check_data_out(TUSB_SPEED_FULL); }
void test_data_out_hs(void) { check_data_out(TUSB_SPEED_HIGH); }

//--------------------------------------------------------------------+
// Class and standard requests
//--------------------------------------------------------------------+
static const tusb_control_request_t req_cancel = { .bmRequestType = 0x21, .bRequest = MTP_REQ_CANCEL, .wLength = sizeof(mtp_request_reset_cancel_data_t) };
static const tusb_control_request_t req_reset = { .bmRequestType = 0x21, .bRequest = MTP_REQ_RESET };
static const tusb_control_request_t req_status = { .bmRequestType = 0xA1, .bRequest = MTP_REQ_GET_DEVICE_STATUS, .wLength = 16 };

static void host_cancel(uint32_t tid) {
  const mtp_request_reset_cancel_data_t data = { .code = MTP_EVENT_CANCEL_TRANSACTION, .transaction_id = tid };
  TEST_ASSERT_EQUAL(6, host_control(&req_cancel, &data, NULL));
}
static void host_clear_halt(uint8_t ep) {
  const tusb_control_request_t req = { .bmRequestType = 0x02, .bRequest = TUSB_REQ_CLEAR_FEATURE,
                                       .wValue = TUSB_REQ_FEATURE_EDPT_HALT, .wIndex = ep };
  TEST_ASSERT_EQUAL(0, host_control(&req, NULL, NULL));
  expect_call(DCD_CLEAR_STALL, ep, 0);
}
// Get Device Status: returns the status code, and the halted endpoints in ep[] when 8 bytes came back
static uint16_t host_device_status(uint8_t ep[2]) {
  uint8_t buf[16] = { 0 };
  const int len = host_control(&req_status, NULL, buf);
  uint16_t buf16[4];
  memcpy(buf16, buf, sizeof(buf16));
  TEST_ASSERT_EQUAL(buf16[0], len);
  if (len == 8) {
    ep[0] = (uint8_t) buf16[2];
    ep[1] = (uint8_t) buf16[3];
  } else {
    TEST_ASSERT_EQUAL(4, len);
  }
  return buf16[1];
}
static void expect_status_ok(void) {
  const uint32_t before = app.status_calls;
  TEST_ASSERT_EQUAL_HEX16(MTP_RESP_OK, host_device_status(NULL));
  TEST_ASSERT_EQUAL(before + 1, app.status_calls);
}
static void expect_status_cancelled(void) {
  const uint32_t before = app.status_calls;
  uint8_t ep[2];
  TEST_ASSERT_EQUAL_HEX16(MTP_RESP_TRANSACTION_CANCELLED, host_device_status(ep));
  TEST_ASSERT_EQUAL_HEX8(EP_IN, ep[0]);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, ep[1]);
  TEST_ASSERT_EQUAL_MESSAGE(before, app.status_calls, "driver must answer the error phase itself");
}

// Both bulk endpoints are stalled and nothing else is queued: the host clears them in `first`,
// `second` order; the command read is armed only once both are clear.
static void recover_from_error(uint8_t first, uint8_t second) {
  expect_stall_both();
  expect_no_more_calls();
  expect_status_cancelled();
  host_clear_halt(first);
  expect_no_more_calls();
  expect_status_cancelled();
  host_clear_halt(second);
  expect_command_read();
  expect_no_more_calls();
  expect_status_ok();
}

//--------------------------------------------------------------------+
// Command phase
//--------------------------------------------------------------------+
void test_absent_params_are_zeroed(void) {
  open_device(TUSB_SPEED_HIGH);
  const uint32_t five[5] = { 1, 2, 3, 4, 5 };
  uint32_t tid = host_command(MTP_OP_GET_OBJECT_HANDLES, five, 5);
  expect_response(tid, MTP_RESP_OK, 0);
  const uint32_t one[1] = { 0xAA };
  tid = host_command(MTP_OP_GET_OBJECT, one, 1);
  TEST_ASSERT_EQUAL_HEX32(0xAA, last_command->params[0]);
  for (int i = 1; i < 5; i++) TEST_ASSERT_EQUAL_HEX32(0, last_command->params[i]);
  expect_response(tid, MTP_RESP_OK, 0);
}

static void check_bad_command(const void* data, uint32_t len) {
  open_device(TUSB_SPEED_HIGH);
  host_out(data, len);
  TEST_ASSERT_EQUAL(0, app.cmd_calls);
  recover_from_error(EP_OUT, EP_IN);
}
void test_runt_command_stalls(void) {
  const uint8_t runt[8] = { 8, 0, 0, 0, 1, 0, 1, 0x10 };
  check_bad_command(runt, sizeof(runt));
}
void test_command_with_short_header_len_stalls(void) {
  const mtp_container_command_t cmd = { .header = { .len = 4, .type = MTP_CONTAINER_TYPE_COMMAND_BLOCK, .code = MTP_OP_OPEN_SESSION, .transaction_id = 9 } };
  check_bad_command(&cmd, HDR);
}
void test_non_command_container_stalls(void) {
  const mtp_container_command_t cmd = { .header = { .len = HDR, .type = MTP_CONTAINER_TYPE_DATA_BLOCK, .code = MTP_OP_OPEN_SESSION, .transaction_id = 9 } };
  check_bad_command(&cmd, HDR);
}
// declares 5 params but only its header arrived: not dispatched with zeros in their place
void test_command_shorter_than_declared_stalls(void) {
  const mtp_container_command_t cmd = { .header = { .len = sizeof(mtp_container_command_t), .type = MTP_CONTAINER_TYPE_COMMAND_BLOCK, .code = MTP_OP_GET_OBJECT_HANDLES, .transaction_id = 9 } };
  check_bad_command(&cmd, HDR);
}
void test_command_with_six_params_stalls(void) {
  uint32_t cmd[(HDR + 24) / 4] = { 0 };
  const mtp_container_header_t h = { .len = sizeof(cmd), .type = MTP_CONTAINER_TYPE_COMMAND_BLOCK, .code = MTP_OP_GET_OBJECT_HANDLES, .transaction_id = 9 };
  memcpy(cmd, &h, HDR);
  check_bad_command(cmd, sizeof(cmd));
}
void test_command_with_partial_param_stalls(void) {
  const mtp_container_command_t cmd = { .header = { .len = HDR + 2, .type = MTP_CONTAINER_TYPE_COMMAND_BLOCK, .code = MTP_OP_GET_OBJECT, .transaction_id = 9 }, .params = { 0xAA } };
  check_bad_command(&cmd, HDR + 2);
}
void test_command_callback_negative_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  app.cmd_ret = -1;
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  recover_from_error(EP_IN, EP_OUT);
}
void test_leftover_zlp_in_command_phase_is_absorbed(void) {
  open_device(TUSB_SPEED_HIGH);
  host_out(NULL, 0);
  TEST_ASSERT_EQUAL(0, app.cmd_calls);
  expect_command_read();
  expect_no_more_calls();
  expect_next_command_ok();
}

// the dcd refuses the command read after a leftover ZLP: halt rather than idle with nothing armed
void test_leftover_zlp_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  dcd_refuse_ep = EP_OUT;
  host_out(NULL, 0);
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "command read never attempted");
  TEST_ASSERT_EQUAL(0, app.cmd_calls);
  recover_from_error(EP_OUT, EP_IN);
  expect_next_command_ok();
}

// the dcd refuses the command read once the response is sent: halt rather than idle with nothing armed
void test_response_complete_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  const uint16_t resp_len = expect_call(DCD_XFER, EP_IN, HDR)->len;
  expect_no_more_calls();
  dcd_refuse_ep = EP_OUT;
  host_in_done(resp_len);
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "command read never attempted");
  TEST_ASSERT_EQUAL(1, app.resp_complete_calls);
  recover_from_error(EP_IN, EP_OUT);
  expect_next_command_ok();
}

//--------------------------------------------------------------------+
// Data OUT
//--------------------------------------------------------------------+
// the first packet is a full buffer and the host declared more: the phase does not end early
void test_data_out_short_packet_does_not_finish(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(700, pkt);
  host_out(pkt, 300); // a short packet, but the host still owes 412 bytes
  TEST_ASSERT_EQUAL(1, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();
  host_out(pkt, 700 + HDR - 300);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

// exactly 2 full buffers: the last payload is delivered before the ZLP read is armed, and
// data_complete_cb runs once, on the ZLP
void test_data_out_full_buffer_boundary_then_zlp(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(2 * BUFSIZE - HDR, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL(2, app.xfer_calls);
  TEST_ASSERT_EQUAL(2 * BUFSIZE - HDR, app.received);
  TEST_ASSERT_EQUAL_MESSAGE(0, app.complete_calls, "complete before the terminating ZLP");
  const dcd_call_t* zlp_read = expect_call(DCD_XFER, EP_OUT, BUFSIZE); // the ZLP read, full-sized
  TEST_ASSERT_EQUAL_MESSAGE(2 * BUFSIZE - HDR, zlp_read->app_received, "ZLP read armed over the undelivered final payload");
  for (uint32_t i = 0; i < BUFSIZE - HDR; i++) TEST_ASSERT_EQUAL_HEX8(pattern(i), app.rx[i]);
  for (uint32_t i = 0; i < BUFSIZE; i++) TEST_ASSERT_EQUAL_HEX8(pkt[i], app.rx[BUFSIZE - HDR + i]);
  expect_no_more_calls();
  host_out(NULL, 0);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  TEST_ASSERT_EQUAL(2, app.xfer_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

// the dcd refuses the terminating ZLP's read: halt rather than wait in DATA with nothing armed
void test_data_out_zlp_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(BUFSIZE - HDR, pkt);
  dcd_refuse_ep = EP_OUT;
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "ZLP read never attempted");
  TEST_ASSERT_EQUAL(1, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  recover_from_error(EP_OUT, EP_IN);
}

// the app armed its own read on the last full buffer: that read takes the ZLP, no halt
void test_data_out_app_read_takes_zlp(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(BUFSIZE - HDR, pkt);
  app.receive_after_last = true;
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();
  host_out(NULL, 0);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

// ContainerLength 0xFFFFFFFF (MTP 1.1 Appendix H): the data phase has no declared length
static uint32_t start_data_out_unknown(uint8_t* pkt) {
  const uint32_t tid = start_data_out(0, pkt);
  ((mtp_container_header_t*) pkt)->len = UINT32_MAX;
  return tid;
}

// the short packet ends the phase, and header->len then reads what arrived: the app stops re-arming
static void check_data_out_unknown_short(tusb_speed_t speed, uint32_t full_buffers, uint32_t last) {
  open_device(speed);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out_unknown(pkt);
  for (uint32_t i = 0; i < full_buffers; i++) {
    host_out(pkt, BUFSIZE);
    TEST_ASSERT_EQUAL(0, app.complete_calls);
    expect_call(DCD_XFER, EP_OUT, BUFSIZE);
    expect_no_more_calls();
  }
  host_out(pkt, last);
  const uint32_t total = full_buffers * BUFSIZE + last - HDR;
  TEST_ASSERT_EQUAL(full_buffers + 1, app.xfer_calls);
  TEST_ASSERT_EQUAL(total, app.received);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  TEST_ASSERT_EQUAL(MTP_PHASE_DATA_COMPLETE, app.complete_phase);
  expect_response(tid, MTP_RESP_OK, 0);
}

void test_data_out_unknown_len_single_short_packet(void) { check_data_out_unknown_short(TUSB_SPEED_HIGH, 0, 300); }
void test_data_out_unknown_len_short_after_full_buffers(void) { check_data_out_unknown_short(TUSB_SPEED_HIGH, 2, 100); }
void test_data_out_unknown_len_one_byte_after_full_buffer(void) { check_data_out_unknown_short(TUSB_SPEED_HIGH, 1, 1); }
// full speed: whole 64-byte packets then a ZLP end the read before the buffer fills
void test_data_out_unknown_len_fs_packets_then_zlp(void) { check_data_out_unknown_short(TUSB_SPEED_FULL, 1, 3 * 64); }

// past 4 GiB the 32-bit count wraps to 0: the next packet is payload, not a container header
void test_data_out_unknown_len_past_4gib(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out_unknown(pkt);
  app.rx_count_only = true;
  const uint32_t full_buffers = (uint32_t) ((1ull << 32) / BUFSIZE) + 1; // the count wraps to 0, then one more
  for (uint32_t i = 0; i < full_buffers; i++) {
    host_out(pkt, BUFSIZE);
    log_reset(); // only the read each completion re-arms, checked below
    if (i == 0) memset(pkt, 0xA5, sizeof(pkt)); // payload from here: no container header to mistake
  }
  TEST_ASSERT_EQUAL(full_buffers, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  TEST_ASSERT_TRUE_MESSAGE(xfer_of(EP_OUT)->active, "no read armed after the wrap");
  host_out(pkt, 100);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  TEST_ASSERT_EQUAL(MTP_PHASE_DATA_COMPLETE, app.complete_phase);
  expect_response(tid, MTP_RESP_OK, 0);
}

// a whole number of buffers: the app's own read takes the terminating ZLP
void test_data_out_unknown_len_full_buffers_then_zlp(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out_unknown(pkt);
  for (uint32_t i = 0; i < 2; i++) {
    host_out(pkt, BUFSIZE);
    expect_call(DCD_XFER, EP_OUT, BUFSIZE);
    expect_no_more_calls();
  }
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  host_out(NULL, 0);
  TEST_ASSERT_EQUAL(2 * BUFSIZE - HDR, app.received);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

// a header-only first packet is Appendix H's split header, not the end of the phase
void test_data_out_unknown_len_split_header(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out_unknown(pkt);
  host_out(pkt, HDR);
  TEST_ASSERT_EQUAL(1, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.received);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();
  for (uint32_t i = 0; i < 100; i++) pkt[i] = pattern(i);
  host_out(pkt, 100);
  TEST_ASSERT_EQUAL(100, app.received);
  for (uint32_t i = 0; i < 100; i++) TEST_ASSERT_EQUAL_HEX8(pattern(i), app.rx[i]);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

void test_data_out_runt_first_packet_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(100, pkt);
  host_out(pkt, 8);
  TEST_ASSERT_EQUAL(0, app.xfer_calls);
  recover_from_error(EP_OUT, EP_IN);
}

// a first data-OUT container that is not this transaction's data block never reaches the application
static void check_data_out_foreign_header(uint16_t type, uint16_t code, uint32_t tid_delta) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(100, pkt);
  mtp_container_header_t* h = (mtp_container_header_t*) pkt;
  h->type = type;
  h->code = code;
  h->transaction_id = tid + tid_delta;
  host_out(pkt, HDR + 100);
  TEST_ASSERT_EQUAL(0, app.xfer_calls);
  recover_from_error(EP_OUT, EP_IN);
}

void test_data_out_non_data_container_stalls(void) {
  check_data_out_foreign_header(MTP_CONTAINER_TYPE_COMMAND_BLOCK, MTP_OP_SEND_OBJECT_INFO, 0);
}
void test_data_out_other_operation_stalls(void) {
  check_data_out_foreign_header(MTP_CONTAINER_TYPE_DATA_BLOCK, MTP_OP_SEND_OBJECT, 0);
}
void test_data_out_other_transaction_stalls(void) {
  check_data_out_foreign_header(MTP_CONTAINER_TYPE_DATA_BLOCK, MTP_OP_SEND_OBJECT_INFO, 1);
}

void test_data_out_xfer_callback_negative_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(1000, pkt);
  app.xfer_ret = -1;
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  recover_from_error(EP_OUT, EP_IN);
}

void test_data_out_complete_callback_negative_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(100, pkt);
  app.complete_ret = -1;
  host_out(pkt, HDR + 100);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  recover_from_error(EP_IN, EP_OUT);
}

void test_data_out_failed_transfer_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(1000, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  host_complete(EP_OUT, NULL, 0, XFER_RESULT_FAILED); // a 0-byte failure is not a ZLP
  TEST_ASSERT_EQUAL(1, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  recover_from_error(EP_OUT, EP_IN);
}

// the app answers from the 1st packet while the host still owes data: device-initiated cancel
void test_early_response_mid_data_out_is_a_cancel(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(1000, pkt);
  app.respond_at_xfer = 1;
  app.resp_code = MTP_RESP_INVALID_PARAMETER;
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  // nothing is queued on ep_in: a DCD keeping a loaded IN packet across the stall and clear-halt
  // would otherwise answer the next command with this response
  recover_from_error(EP_OUT, EP_IN);
}

// same, answered from a 2nd packet that still does not end the phase
void test_early_response_mid_data_out_headerless_is_a_cancel(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(3 * BUFSIZE - HDR, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  app.respond_at_xfer = 2;
  app.resp_code = MTP_RESP_INVALID_PARAMETER;
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  recover_from_error(EP_OUT, EP_IN);
}

// the app answers from the last packet: the response goes out and the host's ZLP is absorbed
void test_early_response_on_complete_data_out(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(BUFSIZE - HDR, pkt);
  app.respond_at_xfer = 1;
  host_out(pkt, BUFSIZE);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  const dcd_call_t* resp = expect_call(DCD_XFER, EP_IN, HDR);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE); // ZLP read
  expect_no_more_calls();
  host_out(NULL, 0);                      // the ZLP lands in RESPONSE and is absorbed
  expect_no_more_calls();
  host_in_done(resp->len);
  expect_command_read();
  expect_no_more_calls();
  TEST_ASSERT_EQUAL(1, app.resp_complete_calls);
  app.data_mode = APP_NO_DATA;
  app.respond_at_xfer = 0;
  const uint32_t next = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  TEST_ASSERT_EQUAL(tid + 1, next);
  expect_response(next, MTP_RESP_OK, 0);
}

// same, with the response retiring before the ZLP arrives
void test_early_response_on_complete_data_out_response_first(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(BUFSIZE - HDR, pkt);
  app.respond_at_xfer = 1;
  host_out(pkt, BUFSIZE);
  const dcd_call_t* resp = expect_call(DCD_XFER, EP_IN, HDR);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  host_in_done(resp->len);
  expect_no_more_calls(); // the ZLP read is still out: no second read over it
  host_out(NULL, 0);
  expect_command_read();
  expect_no_more_calls();
}

void test_nonzero_out_in_response_phase_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(BUFSIZE - HDR, pkt);
  app.respond_at_xfer = 1;
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_IN, HDR);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  host_out(pkt, 16); // not the terminating ZLP
  recover_from_error(EP_OUT, EP_IN);
}

// response from a 2nd+ packet: the headerless view's params sit where the header goes; when the
// dcd refuses the first attempt, the retry must find the headerless view intact
static void check_response_from_headerless(bool refused) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(2 * BUFSIZE - HDR, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  app.respond_at_xfer = 2;
  app.resp_nparams = 2;
  app.resp_refused_once = refused;
  host_out(pkt, BUFSIZE);
  check_response(expect_call(DCD_XFER, EP_IN, HDR + 8), tid, MTP_RESP_OK, 2);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE); // ZLP read
  expect_no_more_calls();
}

void test_response_from_headerless_packet_keeps_params(void) { check_response_from_headerless(false); }
void test_response_from_headerless_packet_retried_after_refusal(void) { check_response_from_headerless(true); }

void test_deferred_response_after_data_complete(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(100, pkt);
  app.defer_response = true;
  host_out(pkt, HDR + 100);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_no_more_calls(); // nothing armed while the app decides
  // respond later, from task context, with the headered container
  mtp_container_info_t io = headered_io();
  io.header->len = HDR;
  io.header->code = MTP_RESP_OK;
  TEST_ASSERT_TRUE(tud_mtp_response_send(&io));
  expect_response(tid, MTP_RESP_OK, 0);
}

void test_stray_completion_in_data_complete_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  start_data_out(100, pkt);
  app.defer_response = true;
  host_out(pkt, HDR + 100);
  expect_no_more_calls();
  // the app queued its own transfer on ep_in instead of responding
  TEST_ASSERT_TRUE(usbd_edpt_claim(RHPORT, EP_IN));
  TEST_ASSERT_TRUE(usbd_edpt_xfer(RHPORT, EP_IN, pkt, 4, false));
  expect_call(DCD_XFER, EP_IN, 4);
  host_in_done(4);
  recover_from_error(EP_IN, EP_OUT);
}

void test_data_receive_refused_while_read_outstanding(void) {
  open_device(TUSB_SPEED_HIGH);
  app.queue_twice = true;
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(100, pkt); // asserts the 2nd receive returned false
  host_out(pkt, HDR + 100);
  expect_response(tid, MTP_RESP_OK, 0);
}

//--------------------------------------------------------------------+
// Data IN
//--------------------------------------------------------------------+
void test_data_in_fs_short_no_zlp(void) { check_data_in_len(TUSB_SPEED_FULL, 100, false); }
void test_data_in_fs_packet_multiple_zlp(void) { check_data_in_len(TUSB_SPEED_FULL, 64 - HDR, true); }
void test_data_in_hs_buffer_multiple_zlp(void) { check_data_in_len(TUSB_SPEED_HIGH, 2 * BUFSIZE - HDR, true); }
void test_data_in_hs_fs_packet_multiple_no_zlp(void) { check_data_in_len(TUSB_SPEED_HIGH, 64 - HDR, false); }

void test_data_in_xfer_callback_negative_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE);
  app.xfer_ret = -1;
  host_in_done(BUFSIZE);
  recover_from_error(EP_IN, EP_OUT);
}

void test_data_in_complete_callback_negative_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  app.complete_ret = -1;
  start_data_in(100);
  expect_call(DCD_XFER, EP_IN, HDR + 100);
  host_in_done(HDR + 100);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  recover_from_error(EP_OUT, EP_IN);
}

void test_data_in_failed_transfer_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  start_data_in(100);
  expect_call(DCD_XFER, EP_IN, HDR + 100);
  host_complete(EP_IN, NULL, HDR + 100, XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(0, app.complete_calls);
  recover_from_error(EP_OUT, EP_IN);
}

void test_data_send_refused_while_transfer_outstanding(void) {
  open_device(TUSB_SPEED_HIGH);
  app.queue_twice = true;
  const uint32_t tid = start_data_in(100);
  expect_call(DCD_XFER, EP_IN, HDR + 100);
  expect_no_more_calls();
  host_in_done(HDR + 100);
  expect_response(tid, MTP_RESP_OK, 0);
}

//--------------------------------------------------------------------+
// Cancel, Device Reset, Get Device Status, halt
//--------------------------------------------------------------------+
void test_cancel_in_data_out_rearms_read(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(1000, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE); // the app's read for the rest is outstanding
  host_cancel(tid);
  TEST_ASSERT_EQUAL(1, app.cancel_calls);
  expect_no_more_calls(); // that read receives the next command
  app.data_mode = APP_NO_DATA;
  const uint32_t next = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  TEST_ASSERT_EQUAL(2, app.cmd_calls);
  expect_response(next, MTP_RESP_OK, 0);
}

// The host cancels with `packets` full-size packets of the data already in the outstanding read: the next command lands
// behind them in the same read
static void check_cancel_with_part_filled_read(uint32_t packets, uint8_t nparams) {
  open_device(TUSB_SPEED_FULL);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(3 * BUFSIZE, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  host_cancel(tid);
  expect_no_more_calls(); // no abort: it can reset the data toggle under the host

  app.data_mode = APP_NO_DATA;
  const uint32_t params[5] = {1, 2, 3, 4, 5};
  const mtp_container_command_t cmd = make_command(MTP_OP_OPEN_SESSION, params, nparams);
  const uint32_t abandoned = packets * ep_mps;
  for (uint32_t i = 0; i < abandoned; i++) pkt[i] = pattern(BUFSIZE - HDR + i);
  memcpy(pkt + abandoned, &cmd, cmd.header.len);
  host_out(pkt, abandoned + cmd.header.len);
  TEST_ASSERT_EQUAL(2, app.cmd_calls);
  TEST_ASSERT_EQUAL_MEMORY(&cmd, last_command, cmd.header.len);
  expect_response(cmd.header.transaction_id, MTP_RESP_OK, 0);
  expect_next_command_ok();
}

void test_cancel_with_part_filled_read(void) { check_cancel_with_part_filled_read(3, 0); }
void test_cancel_with_part_filled_read_max_command(void) { check_cancel_with_part_filled_read(7, 5); }

// the abandoned data fills the outstanding read, or ends in a ZLP: nothing of it is a command
static void check_cancel_with_only_abandoned_data(uint32_t len) {
  open_device(TUSB_SPEED_FULL);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(3 * BUFSIZE, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  host_cancel(tid);
  host_out(pkt, len);
  expect_command_read();
  expect_no_more_calls();
  app.data_mode = APP_NO_DATA;
  expect_next_command_ok();
}

void test_cancel_with_read_filled_by_abandoned_data(void) { check_cancel_with_only_abandoned_data(BUFSIZE); }
void test_cancel_with_abandoned_data_then_zlp(void) { check_cancel_with_only_abandoned_data(2 * 64); }

// Bulk OUT packets below 64 bytes: a command block can fill whole packets like the abandoned data ahead of it, so the
// read stalls rather than dropping the command
void test_cancel_with_small_out_packets_stalls(void) {
  static uint8_t desc[] = DESC_CONFIG(32);
  desc[sizeof(desc) - 3] = 64; // wMaxPacketSize of bulk IN, the last endpoint: only the OUT one counts
  open_device_desc(TUSB_SPEED_FULL, desc, 32);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(3 * BUFSIZE, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  host_cancel(tid);

  const uint32_t params[5] = {1, 2, 3, 4, 5};
  const mtp_container_command_t cmd = make_command(MTP_OP_OPEN_SESSION, params, 5);
  for (uint32_t i = 0; i < ep_mps; i++) pkt[i] = pattern(BUFSIZE - HDR + i);
  memcpy(pkt + ep_mps, &cmd, sizeof(cmd));
  host_out(pkt, ep_mps + sizeof(cmd));
  TEST_ASSERT_EQUAL(1, app.cmd_calls); // the cancelled one
  recover_from_error(EP_OUT, EP_IN);
}

// only a read left over from a cancelled data OUT is searched: garbage ahead of a command still stalls
void test_command_behind_garbage_stalls(void) {
  open_device(TUSB_SPEED_FULL);
  uint8_t pkt[BUFSIZE] = {0};
  const mtp_container_command_t cmd = make_command(MTP_OP_OPEN_SESSION, NULL, 0);
  memcpy(pkt + ep_mps, &cmd, cmd.header.len);
  host_out(pkt, ep_mps + cmd.header.len);
  TEST_ASSERT_EQUAL(0, app.cmd_calls);
  recover_from_error(EP_OUT, EP_IN);
}

// nor is the read of the ZLP that the transaction after the cancel still owes when it is answered
void test_command_behind_garbage_stalls_after_cancel(void) {
  open_device(TUSB_SPEED_FULL);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(3 * BUFSIZE, pkt);
  host_cancel(tid);
  start_data_out(BUFSIZE - HDR, pkt); // takes the read left by the cancel
  app.respond_at_xfer = 1;
  host_out(pkt, BUFSIZE);
  const dcd_call_t* resp = expect_call(DCD_XFER, EP_IN, HDR);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE); // ZLP read
  host_in_done(resp->len);
  expect_no_more_calls();

  const mtp_container_command_t cmd = make_command(MTP_OP_OPEN_SESSION, NULL, 0);
  tu_memclr(pkt, ep_mps);
  memcpy(pkt + ep_mps, &cmd, cmd.header.len);
  host_out(pkt, ep_mps + cmd.header.len);
  recover_from_error(EP_OUT, EP_IN);
}

// the host abandoned a ZLP it owed: the leftover read absorbs the ZLP if it still comes
void test_cancel_then_leftover_zlp(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(BUFSIZE - HDR, pkt);
  host_out(pkt, BUFSIZE);
  expect_call(DCD_XFER, EP_OUT, BUFSIZE); // ZLP read
  host_cancel(tid);
  expect_no_more_calls();
  host_out(NULL, 0);
  expect_command_read();
  expect_no_more_calls();
  TEST_ASSERT_EQUAL_MESSAGE(0, app.complete_calls, "the abandoned transaction must not complete");
}

// Still Image CDD 1.0 7.2.1.1: the host stops issuing IN tokens, so the abandoned data IN is never
// drained; the next command retires it instead of the host needing Device Reset
void test_cancel_in_data_in_next_command_retires_undrained_in(void) {
  open_device(TUSB_SPEED_HIGH);
  const uint32_t tid = start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE);
  host_cancel(tid);
  TEST_ASSERT_EQUAL(1, app.cancel_calls);
  expect_command_read();
  expect_no_more_calls();
  expect_status_ok();
  app.data_mode = APP_NO_DATA;
  const uint32_t next = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  TEST_ASSERT_EQUAL(2, app.cmd_calls);
  TEST_ASSERT_EQUAL_MESSAGE(0, app.xfer_calls, "abandoned data IN must not continue");
  expect_call(DCD_STALL, EP_IN, 0);
  expect_call(DCD_CLEAR_STALL, EP_IN, 0);
  expect_response(next, MTP_RESP_OK, 0);
}

// the dcd refuses the command read Cancel arms while the abandoned data IN is queued: halt
void test_cancel_in_data_in_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  const uint32_t tid = start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE);
  dcd_refuse_ep = EP_OUT;
  host_cancel(tid);
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "command read never attempted");
  TEST_ASSERT_EQUAL(1, app.cancel_calls);
  recover_from_error(EP_OUT, EP_IN);
  app.data_mode = APP_NO_DATA;
  expect_next_command_ok();
}

// libmtp 1.1.22 (ptp_read_cancel_func) polls Get Device Status for as long as it reads Device
// Busy and only then drains the Bulk-in pipe: the drained IN is absorbed and nothing is aborted
void test_cancel_in_data_in_status_polled_before_drain(void) {
  open_device(TUSB_SPEED_HIGH);
  const uint32_t tid = start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE);
  host_cancel(tid);
  expect_command_read();
  expect_no_more_calls();
  expect_status_ok();
  host_in_done(BUFSIZE); // the drain
  TEST_ASSERT_EQUAL_MESSAGE(0, app.xfer_calls, "abandoned data IN must not continue");
  expect_no_more_calls(); // the read armed at Cancel stays armed
  expect_status_ok();
  app.data_mode = APP_NO_DATA;
  expect_next_command_ok();
}

// the abandoned data IN is left queued; the next command read Cancel armed is outstanding
static void cancel_data_in(void) {
  open_device(TUSB_SPEED_HIGH);
  const uint32_t tid = start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE);
  host_cancel(tid);
  expect_command_read();
  expect_no_more_calls();
}

// The host drained the abandoned data IN, then sent `code`, and the dcd reports both completions in
// one pass, the command's first (dcd_ci_hs handles OUT before IN of one endpoint number); returns
// the tid
static uint32_t command_before_drain_completion(uint16_t code) {
  host_finish(EP_IN, NULL, BUFSIZE);
  const mtp_container_command_t cmd = make_command(code, NULL, 0);
  host_finish(EP_OUT, &cmd, cmd.header.len);
  dcd_event_xfer_complete(RHPORT, EP_OUT, cmd.header.len, XFER_RESULT_SUCCESS, false);
  dcd_event_xfer_complete(RHPORT, EP_IN, BUFSIZE, XFER_RESULT_SUCCESS, false);
  tud_task();
  TEST_ASSERT_EQUAL(2, app.cmd_calls);
  TEST_ASSERT_EQUAL_MESSAGE(0, app.xfer_calls, "abandoned data IN must not continue");
  return cmd.header.transaction_id;
}

// the drain's completion must not retire the response: no abort either, the IN was drained
void test_cancel_in_data_in_drain_completion_behind_next_command(void) {
  cancel_data_in();
  app.data_mode = APP_NO_DATA;
  const uint32_t tid = command_before_drain_completion(MTP_OP_OPEN_SESSION);
  TEST_ASSERT_EQUAL_MESSAGE(0, app.resp_complete_calls, "stale IN completion retired the response");
  expect_response(tid, MTP_RESP_OK, 0);
  TEST_ASSERT_EQUAL(1, app.resp_complete_calls);
}

// ... nor count as the next command's data IN
void test_cancel_in_data_in_drain_completion_behind_next_data_in(void) {
  cancel_data_in();
  app.data_len = 100;
  const uint32_t tid = command_before_drain_completion(MTP_OP_GET_DEVICE_INFO);
  TEST_ASSERT_EQUAL_MESSAGE(0, app.complete_calls, "stale IN completion ended the data phase");
  expect_call(DCD_XFER, EP_IN, HDR + 100);
  expect_no_more_calls();
  host_in_done(HDR + 100);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

// the next command is reported, but does not reach the task before the event queued after it;
// returns the tid
static uint32_t queue_command_after_cancel_data_in(void) {
  cancel_data_in();
  app.data_mode = APP_NO_DATA;
  const mtp_container_command_t cmd = make_command(MTP_OP_OPEN_SESSION, NULL, 0);
  host_finish(EP_OUT, &cmd, cmd.header.len);
  dcd_event_xfer_complete(RHPORT, EP_OUT, cmd.header.len, XFER_RESULT_SUCCESS, false);
  return cmd.header.transaction_id;
}

// the drain completes after the dcd reported the command: absorbed, nothing aborted. The task reads the
// queue without masking interrupts, so this is also the drain landing just after the task took it.
void test_cancel_in_data_in_drain_completion_after_next_command(void) {
  const uint32_t tid = queue_command_after_cancel_data_in();
  isr_in_drained();
  tud_task();
  TEST_ASSERT_EQUAL(2, app.cmd_calls);
  TEST_ASSERT_EQUAL(0, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.resp_complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
  TEST_ASSERT_EQUAL(1, app.resp_complete_calls);
}

// the drain completes as the IN is aborted: its completion lands behind the abort and must still
// be absorbed
void test_cancel_in_data_in_drain_completion_at_abort(void) {
  cancel_data_in();
  app.data_mode = APP_NO_DATA;
  isr_at_in_stall = isr_in_drained;
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  TEST_ASSERT_NULL_MESSAGE(isr_at_in_stall, "command answered without retiring the IN");
  TEST_ASSERT_EQUAL(2, app.cmd_calls);
  TEST_ASSERT_EQUAL(0, app.xfer_calls);
  TEST_ASSERT_EQUAL(0, app.resp_complete_calls);
  expect_call(DCD_STALL, EP_IN, 0);
  expect_call(DCD_CLEAR_STALL, EP_IN, 0);
  expect_response(tid, MTP_RESP_OK, 0);
  TEST_ASSERT_EQUAL(1, app.resp_complete_calls);
}

// first filler behind the command: the task took the command, which now waits, then this filler;
// interrupt producers retake both slots
static unsigned refills_after_take;
static void isr_refill_after_take(void* param) {
  (void) param;
  refills_after_take++;
  isr_send_fillers(2, NULL);
}

// the command waits for an undrained IN while interrupt producers keep the event queue full: it is
// still answered, once the queue drains. isr NULL: they fill it right behind the command, and again
// once the task has taken it.
static void check_undrained_in_with_queue_refilled(void (**isr)(void)) {
  const uint32_t tid = queue_command_after_cancel_data_in();
  refills_after_take = 0;
  if (isr != NULL) {
    *isr = isr_fill_queue;
  } else {
    // the command holds one slot, these fill the rest
    isr_send_fillers(1, isr_refill_after_take);
    isr_send_fillers(CFG_TUD_TASK_QUEUE_SZ - 2, NULL);
  }
  run_task_until_idle();
  if (isr != NULL) {
    TEST_ASSERT_NULL(*isr);
  } else {
    TEST_ASSERT_EQUAL_MESSAGE(1, refills_after_take, "queue not refilled after the task took the command");
  }
  TEST_ASSERT_EQUAL_MESSAGE(2, app.cmd_calls, "waiting command lost");
  expect_call(DCD_STALL, EP_IN, 0);
  expect_call(DCD_CLEAR_STALL, EP_IN, 0);
  expect_response(tid, MTP_RESP_OK, 0);
}
// ... refilled right behind the command, and to full again once the task has taken it and the command waits
void test_cancel_in_data_in_queue_refilled_behind_next_command(void) {
  check_undrained_in_with_queue_refilled(NULL);
}
// ... refilled as the IN is aborted
void test_cancel_in_data_in_queue_refilled_at_abort(void) {
  check_undrained_in_with_queue_refilled(&isr_at_in_stall);
}

static void other_after_queue_call(void* param) { (void) param; }

// usbd holds another call: the command cannot be ordered behind the IN, halt for the host to recover
void test_cancel_in_data_in_waiting_command_refused_halts(void) {
  cancel_data_in();
  app.data_mode = APP_NO_DATA;
  TEST_ASSERT_TRUE(usbd_defer_func_after_queue(other_after_queue_call, NULL));
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  TEST_ASSERT_EQUAL(1, app.cmd_calls);
  recover_from_error(EP_OUT, EP_IN);
  expect_next_command_ok();
}

// a bus reset drops the command that waits for the abandoned data IN
void test_cancel_in_data_in_bus_reset_drops_waiting_command(void) {
  queue_command_after_cancel_data_in();
  dcd_event_bus_reset(RHPORT, TUSB_SPEED_HIGH, false);
  tud_task();
  TEST_ASSERT_EQUAL(1, app.cmd_calls);
  expect_no_more_calls();
}

// ... and so does Device Reset
void test_cancel_in_data_in_device_reset_drops_waiting_command(void) {
  queue_command_after_cancel_data_in();
  TEST_ASSERT_EQUAL(0, host_control(&req_reset, NULL, NULL));
  TEST_ASSERT_EQUAL(1, app.cmd_calls);
  TEST_ASSERT_EQUAL(1, app.reset_calls);
  expect_bulk_aborted();
  expect_no_more_calls();
  expect_next_command_ok();
}

void test_cancel_in_data_complete_returns_to_command(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(100, pkt);
  app.defer_response = true;
  host_out(pkt, HDR + 100);
  expect_no_more_calls();
  host_cancel(tid);
  expect_command_read();
  expect_no_more_calls();
}

// the dcd refuses the command read Cancel arms: halt rather than idle with nothing armed
void test_cancel_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t pkt[BUFSIZE];
  const uint32_t tid = start_data_out(100, pkt);
  app.defer_response = true;
  host_out(pkt, HDR + 100);
  expect_no_more_calls();
  dcd_refuse_ep = EP_OUT;
  host_cancel(tid);
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "command read never attempted");
  TEST_ASSERT_EQUAL(1, app.cancel_calls);
  recover_from_error(EP_OUT, EP_IN);
  app.data_mode = APP_NO_DATA;
  expect_next_command_ok();
}

void test_cancel_in_command_and_response_changes_nothing(void) {
  open_device(TUSB_SPEED_HIGH);
  host_cancel(0);
  TEST_ASSERT_EQUAL(1, app.cancel_calls);
  expect_no_more_calls(); // the command read stays armed
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  const dcd_call_t* resp = expect_call(DCD_XFER, EP_IN, HDR);
  host_cancel(tid);
  expect_no_more_calls(); // the response stays queued
  host_in_done(resp->len);
  expect_command_read();
  expect_no_more_calls();
}

void test_device_reset_in_data_phase(void) {
  open_device(TUSB_SPEED_HIGH);
  start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE); // busy, never drained by the host
  TEST_ASSERT_EQUAL(0, host_control(&req_reset, NULL, NULL));
  TEST_ASSERT_EQUAL(1, app.reset_calls);
  expect_bulk_aborted();
  expect_no_more_calls();
  expect_status_ok();
  app.data_mode = APP_NO_DATA;
  expect_next_command_ok();
}

void test_device_reset_in_error_phase(void) {
  open_device(TUSB_SPEED_HIGH);
  app.cmd_ret = -1;
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  expect_stall_both();
  expect_status_cancelled();
  TEST_ASSERT_EQUAL(0, host_control(&req_reset, NULL, NULL));
  expect_bulk_aborted();
  expect_no_more_calls();
  expect_status_ok();
}

// the dcd refuses the command read after Device Reset: halt rather than idle with nothing armed
void test_device_reset_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  dcd_refuse_ep = EP_OUT;
  TEST_ASSERT_EQUAL(0, host_control(&req_reset, NULL, NULL));
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "command read never attempted");
  TEST_ASSERT_EQUAL(1, app.reset_calls);
  expect_bulk_reset();
  recover_from_error(EP_IN, EP_OUT);
  expect_next_command_ok();
}

// a dcd that aborts a transfer: Device Reset returns both bulk endpoints to idle with no stall
// on the wire and no clear-stall resetting their toggles
void test_device_reset_in_data_phase_aborts_without_stall(void) {
  dcd_edpt_abort_xfer_Stub(stub_edpt_abort_xfer);
  abort_calls = 0;
  open_device(TUSB_SPEED_HIGH);
  start_data_in(1000);
  expect_call(DCD_XFER, EP_IN, BUFSIZE); // busy, never drained by the host
  TEST_ASSERT_EQUAL(0, host_control(&req_reset, NULL, NULL));
  TEST_ASSERT_EQUAL(1, app.reset_calls);
  TEST_ASSERT_EQUAL_MESSAGE(2, abort_calls, "both bulk endpoints aborted");
  for (uint32_t i = 0; i < log_count; i++) {
    TEST_ASSERT_NOT_EQUAL_MESSAGE(DCD_STALL, log_calls[i].type, "Device Reset stalled an endpoint");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(DCD_CLEAR_STALL, log_calls[i].type, "Device Reset cleared a stall");
  }
  expect_command_read();
  expect_no_more_calls();
  expect_status_ok();
  app.data_mode = APP_NO_DATA;
  expect_next_command_ok();
}

// the dcd refuses the command read once the host has cleared both halts: halt again
void test_clear_halt_read_refused_stalls(void) {
  open_device(TUSB_SPEED_HIGH);
  app.cmd_ret = -1;
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  expect_stall_both();
  host_clear_halt(EP_IN);
  expect_no_more_calls();
  dcd_refuse_ep = EP_OUT;
  host_clear_halt(EP_OUT);
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "command read never attempted");
  recover_from_error(EP_IN, EP_OUT);
  app.cmd_ret = 0;
  expect_next_command_ok();
}

void test_clear_halt_outside_error_phase_does_not_rearm(void) {
  open_device(TUSB_SPEED_HIGH);
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  const dcd_call_t* resp = expect_call(DCD_XFER, EP_IN, HDR);
  host_clear_halt(EP_OUT); // a toggle reset while the response is queued
  expect_no_more_calls();
  host_in_done(resp->len);
  expect_command_read();
  expect_no_more_calls();
}

void test_interface_standard_requests_reach_usbd(void) {
  open_device(TUSB_SPEED_HIGH);
  uint8_t st[2] = { 0xFF, 0xFF };
  const tusb_control_request_t get_status_itf = { .bmRequestType = 0x81, .bRequest = TUSB_REQ_GET_STATUS, .wIndex = 0, .wLength = 2 };
  TEST_ASSERT_EQUAL(2, host_control(&get_status_itf, NULL, st));
  TEST_ASSERT_EQUAL_HEX8(0, st[0]);
  TEST_ASSERT_EQUAL_HEX8(0, st[1]);
  const tusb_control_request_t get_itf = { .bmRequestType = 0x81, .bRequest = TUSB_REQ_GET_INTERFACE, .wIndex = 0, .wLength = 1 };
  TEST_ASSERT_EQUAL(1, host_control(&get_itf, NULL, st));
  TEST_ASSERT_EQUAL_HEX8(0, st[0]);
  // endpoint GET_STATUS reports the halt bit usbd tracks
  app.cmd_ret = -1;
  host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  expect_stall_both();
  const tusb_control_request_t get_status_ep = { .bmRequestType = 0x82, .bRequest = TUSB_REQ_GET_STATUS, .wIndex = EP_IN, .wLength = 2 };
  TEST_ASSERT_EQUAL(2, host_control(&get_status_ep, NULL, st));
  TEST_ASSERT_EQUAL_HEX8(1, st[0]);
  expect_no_more_calls();
}

//--------------------------------------------------------------------+
// mtp_container_get_string()
//--------------------------------------------------------------------+
static void check_get_string(uint8_t count, size_t cap, size_t expect_copied) {
  uint8_t wire[1 + 2 * 255];
  wire[0] = count;
  for (uint32_t i = 0; i < count; i++) {
    wire[1 + 2 * i] = (uint8_t) ('a' + i % 26);
    wire[2 + 2 * i] = (uint8_t) (i + 1); // never a NUL on the wire
  }
  uint16_t dst[256 + 1];
  memset(dst, 0xEE, sizeof(dst)); // 0xEEEE canary past cap
  TEST_ASSERT_EQUAL(1 + 2 * count, mtp_container_get_string(wire, dst, cap));
  for (size_t i = 0; i < expect_copied; i++) {
    TEST_ASSERT_EQUAL_HEX16(((i + 1) << 8) | (uint8_t) ('a' + i % 26), dst[i]);
  }
  if (cap > 0) TEST_ASSERT_EQUAL_HEX16(0, dst[expect_copied]);
  for (size_t i = cap; i < TU_ARRAY_SIZE(dst); i++) TEST_ASSERT_EQUAL_HEX16(0xEEEE, dst[i]);
}
void test_get_string_fits(void) { check_get_string(5, 16, 5); }
void test_get_string_exact_capacity_truncates_one(void) { check_get_string(16, 16, 15); }
void test_get_string_max_count_into_small_buffer(void) { check_get_string(255, 8, 7); }
void test_get_string_count_zero(void) { check_get_string(0, 8, 0); }
void test_get_string_capacity_one(void) { check_get_string(5, 1, 0); }
void test_get_string_capacity_zero_writes_nothing(void) { check_get_string(5, 0, 0); }

//--------------------------------------------------------------------+
// Refused API calls leave the transaction where it was
//--------------------------------------------------------------------+
// still in the command phase after a refusal: a data IN started now is a first block, with
// the header's length (a phase already in RESPONSE would send nothing)
static void expect_still_in_command_phase(mtp_container_info_t* io, uint32_t tid, uint32_t payload_len) {
  io->header->len = HDR + payload_len;
  TEST_ASSERT_TRUE(tud_mtp_data_send(io));
  const dcd_call_t* c = expect_call(DCD_XFER, EP_IN, HDR + payload_len);
  const mtp_generic_container_t* d = (const mtp_generic_container_t*) c->data;
  TEST_ASSERT_EQUAL(HDR + payload_len, d->header.len);
  TEST_ASSERT_EQUAL(MTP_CONTAINER_TYPE_DATA_BLOCK, d->header.type);
  TEST_ASSERT_EQUAL(tid, d->header.transaction_id);
  expect_no_more_calls();
  host_in_done(HDR + payload_len);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

// ep_in is held by someone else when the app starts its data IN: refused, and the retry is
// still treated as the first block, taking its length from the header (a phase left in DATA
// would keep the refused call's total_len)
void test_data_send_refused_from_command_keeps_phase(void) {
  open_device(TUSB_SPEED_HIGH);
  app.silent = true;
  const uint32_t tid = host_command(MTP_OP_GET_DEVICE_INFO, NULL, 0);
  expect_no_more_calls();
  TEST_ASSERT_TRUE(usbd_edpt_claim(RHPORT, EP_IN));

  mtp_container_info_t io = headered_io();
  io.header->len = HDR + 100;
  for (uint32_t i = 0; i < 100; i++) io.payload[i] = pattern(i);
  TEST_ASSERT_FALSE(tud_mtp_data_send(&io));
  expect_no_more_calls();

  TEST_ASSERT_TRUE(usbd_edpt_release(RHPORT, EP_IN));
  expect_still_in_command_phase(&io, tid, 200);
}

// same, with the dcd refusing the transfer after the claim succeeded
void test_data_send_refused_by_dcd_keeps_phase(void) {
  open_device(TUSB_SPEED_HIGH);
  app.silent = true;
  const uint32_t tid = host_command(MTP_OP_GET_DEVICE_INFO, NULL, 0);
  mtp_container_info_t io = headered_io();
  io.header->len = HDR + 100;
  dcd_refuse_ep = EP_IN;
  TEST_ASSERT_FALSE(tud_mtp_data_send(&io));
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "data IN never attempted");
  expect_no_more_calls();
  expect_still_in_command_phase(&io, tid, 200);
}

void test_data_receive_refused_from_command_keeps_phase(void) {
  open_device(TUSB_SPEED_HIGH);
  app.silent = true;
  const uint32_t tid = host_command(MTP_OP_SEND_OBJECT_INFO, NULL, 0);
  expect_no_more_calls();
  usbd_edpt_rx_consume(RHPORT, EP_OUT);
  TEST_ASSERT_TRUE(usbd_edpt_claim(RHPORT, EP_OUT));

  mtp_container_info_t io = headered_io();
  TEST_ASSERT_FALSE(tud_mtp_data_receive(&io));
  expect_no_more_calls();
  // still in the command phase: a Cancel has no data phase to end, so nothing is re-armed
  host_cancel(tid);
  expect_no_more_calls();

  TEST_ASSERT_TRUE(usbd_edpt_release(RHPORT, EP_OUT));
  app.silent = false;
  app.data_mode = APP_RECEIVE;
  TEST_ASSERT_TRUE(tud_mtp_data_receive(&io));
  expect_call(DCD_XFER, EP_OUT, BUFSIZE);
  expect_no_more_calls();
  uint8_t pkt[BUFSIZE];
  mtp_container_header_t* h = (mtp_container_header_t*) pkt;
  *h = (mtp_container_header_t){ .len = HDR + 100, .type = MTP_CONTAINER_TYPE_DATA_BLOCK, .code = MTP_OP_SEND_OBJECT_INFO, .transaction_id = tid };
  host_out(pkt, HDR + 100);
  TEST_ASSERT_EQUAL(1, app.xfer_calls); // the 1st packet is parsed as such: the header set total_len
  TEST_ASSERT_EQUAL(100, app.received);
  TEST_ASSERT_EQUAL(1, app.complete_calls);
  expect_response(tid, MTP_RESP_OK, 0);
}

void test_response_refused_while_in_busy_leaves_buffer(void) {
  open_device(TUSB_SPEED_HIGH);
  app.silent = true;
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  TEST_ASSERT_TRUE(usbd_edpt_claim(RHPORT, EP_IN));
  mtp_container_info_t io = headered_io();
  io.header->len = HDR;
  io.header->code = MTP_RESP_OK;
  uint8_t before[HDR];
  memcpy(before, io.header, HDR);
  TEST_ASSERT_FALSE(tud_mtp_response_send(&io));
  TEST_ASSERT_EQUAL_MEMORY(before, io.header, HDR);
  expect_no_more_calls();
  TEST_ASSERT_TRUE(usbd_edpt_release(RHPORT, EP_IN));
  expect_still_in_command_phase(&io, tid, 100);
}

// the dcd refuses the response transfer: nothing was queued, so the phase stays in command
void test_response_refused_by_dcd_keeps_phase(void) {
  open_device(TUSB_SPEED_HIGH);
  app.silent = true;
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  mtp_container_info_t io = headered_io();
  io.header->len = HDR;
  io.header->code = MTP_RESP_OK;
  dcd_refuse_ep = EP_IN;
  TEST_ASSERT_FALSE(tud_mtp_response_send(&io));
  TEST_ASSERT_EQUAL_MESSAGE(-1, dcd_refuse_ep, "response never attempted");
  expect_no_more_calls();
  expect_still_in_command_phase(&io, tid, 100);
}

void test_response_refused_for_bad_length_leaves_buffer(void) {
  open_device(TUSB_SPEED_HIGH);
  app.silent = true;
  const uint32_t tid = host_command(MTP_OP_OPEN_SESSION, NULL, 0);
  mtp_container_info_t io = headered_io();
  io.header->code = MTP_RESP_OK;
  const uint32_t bad[] = { HDR - 1, 0, BUFSIZE + 1 };
  for (size_t i = 0; i < TU_ARRAY_SIZE(bad); i++) {
    io.header->len = bad[i];
    uint8_t before[HDR];
    memcpy(before, io.header, HDR);
    TEST_ASSERT_FALSE(tud_mtp_response_send(&io));
    TEST_ASSERT_EQUAL_MEMORY(before, io.header, HDR);
    expect_no_more_calls();
  }
  expect_still_in_command_phase(&io, tid, 100);
}

void test_event_send_while_busy_keeps_in_flight_event(void) {
  open_device(TUSB_SPEED_FULL);
  mtp_event_t first = { .code = MTP_EVENT_OBJECT_ADDED, .params = { 1 } };
  mtp_event_t second = { .code = MTP_EVENT_OBJECT_REMOVED, .params = { 2 } };

  TEST_ASSERT_TRUE(tud_mtp_event_send(&first));
  const dcd_call_t* c = expect_call(DCD_XFER, EP_EVT_IN, sizeof(mtp_event_t));
  TEST_ASSERT_FALSE(tud_mtp_event_send(&second));
  expect_no_more_calls();
  TEST_ASSERT_EQUAL_MEMORY(&first, c->buf, sizeof(mtp_event_t));
}
