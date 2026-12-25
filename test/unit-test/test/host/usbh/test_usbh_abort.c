/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

// Include the production implementation to set endpoint state and process events directly.
#include "host/usbh.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("usbh_abort_hcd_close.c")

enum {
  RHPORT = 0,
  DADDR  = 1,
  EP_IN  = 0x81,
};

static bool     hcd_abort_result;
uint8_t         hcd_abort_count; // shared with hcd_edpt_close() in usbh_abort_hcd_close.c
static uint8_t  hcd_abort_ep;
uint8_t         hcd_close_count;
static uint8_t  xfer_cb_count;
static uint32_t xfer_cb_len;
static xfer_result_t xfer_cb_result;
static bool     xfer_cb_resubmits;
static bool     xfer_cb_resubmit_ok;
static uint8_t  hcd_xfer_count;
static uint8_t  hcd_close_count_at_cb;

//--------------------------------------------------------------------+
// HCD stubs
//--------------------------------------------------------------------+
uint32_t tusb_time_millis_api(void) {
  return 0;
}

bool hcd_init(uint8_t rhport, const tusb_rhport_init_t *rh_init) {
  (void) rhport;
  (void) rh_init;
  return true;
}

void hcd_int_handler(uint8_t rhport, bool in_isr) {
  (void) rhport;
  (void) in_isr;
}

void hcd_int_enable(uint8_t rhport) {
  (void) rhport;
}

void hcd_int_disable(uint8_t rhport) {
  (void) rhport;
}

bool hcd_port_connect_status(uint8_t rhport) {
  (void) rhport;
  return true;
}

void hcd_port_reset(uint8_t rhport) {
  (void) rhport;
}

void hcd_port_reset_end(uint8_t rhport) {
  (void) rhport;
}

tusb_speed_t hcd_port_speed_get(uint8_t rhport) {
  (void) rhport;
  return TUSB_SPEED_FULL;
}

void hcd_device_close(uint8_t rhport, uint8_t daddr) {
  (void) rhport;
  (void) daddr;
}

bool hcd_setup_send(uint8_t rhport, uint8_t daddr, const uint8_t setup_packet[8]) {
  (void) rhport;
  (void) daddr;
  (void) setup_packet;
  return true;
}

bool hcd_edpt_open(uint8_t rhport, uint8_t daddr, const tusb_desc_endpoint_t *ep_desc) {
  (void) rhport;
  (void) daddr;
  (void) ep_desc;
  return true;
}

bool hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t *buffer, uint16_t buflen) {
  (void) rhport;
  (void) daddr;
  (void) ep_addr;
  (void) buffer;
  (void) buflen;
  hcd_xfer_count++;
  return true;
}

// true: the transfer was still pending and is aborted; false: the HCD has none (completed, its event queued)
bool hcd_edpt_abort_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport;
  (void) daddr;
  hcd_abort_count++;
  hcd_abort_ep = ep_addr;
  return hcd_abort_result;
}

bool hcd_edpt_clear_stall(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport;
  (void) daddr;
  (void) ep_addr;
  return true;
}

//--------------------------------------------------------------------+
// Fake class driver owning EP_IN
//--------------------------------------------------------------------+
static bool fake_xfer_cb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  static uint8_t buf[8];
  xfer_cb_count++;
  xfer_cb_len    = xferred_bytes;
  xfer_cb_result = result;
  if (xfer_cb_resubmits) {
    xfer_cb_resubmit_ok = usbh_edpt_claim(dev_addr, ep_addr) && usbh_edpt_xfer(dev_addr, ep_addr, buf, sizeof(buf));
  }
  return true;
}

static const usbh_class_driver_t fake_driver = {
  .name    = "FAKE",
  .xfer_cb = fake_xfer_cb,
};

static volatile uint8_t *ep_in_status(void) {
  return &get_device(DADDR)->ep_status[tu_edpt_number(EP_IN)][tu_edpt_dir(EP_IN)];
}

// the completion event of EP_IN's transfer, as the HCD queued it before the abort
static void process_ep_in_complete(uint32_t len) {
  hcd_event_t event = {
    .rhport        = RHPORT,
    .event_id      = HCD_EVENT_XFER_COMPLETE,
    .dev_addr      = DADDR,
    .xfer_complete = {.ep_addr = EP_IN, .result = XFER_RESULT_SUCCESS, .len = len},
  };
  usbh_process_event(&event, false);
}

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
void setUp(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8; // no EP0 abort recorded
  for (uint8_t i = 0; i < TOTAL_DEVICES; i++) {
    clear_device(&_usbh_devices[i]);
  }
  _app_driver         = &fake_driver;
  _app_driver_count   = 1;
  _usbh_controller_id = RHPORT;

  hcd_abort_result = true;
  hcd_abort_count  = 0;
  hcd_abort_ep     = 0;
  hcd_close_count  = 0;
  xfer_cb_count    = 0;
  xfer_cb_len      = 0;
  xfer_cb_result   = XFER_RESULT_INVALID;
  xfer_cb_resubmits     = false;
  xfer_cb_resubmit_ok   = false;
  hcd_xfer_count        = 0;
  hcd_close_count_at_cb = 0xFF;

  usbh_device_t *dev   = get_device(DADDR);
  dev->bus_info.rhport = RHPORT;
  dev->connected       = 1;
  dev->addressed       = 1;
  dev->configured      = 1;
  dev->mounted         = 1;
  dev->ep2drv[tu_edpt_number(EP_IN)][tu_edpt_dir(EP_IN)] = 0;

  // a transfer on EP_IN, as usbh_edpt_claim() + usbh_edpt_xfer() leave it
  *ep_in_status() = TU_EDPT_STATE_CLAIMED | TU_EDPT_STATE_BUSY;
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
void test_abort_pending_transfer_releases_endpoint(void) {
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, hcd_abort_ep);
  TEST_ASSERT_EQUAL(1, xfer_cb_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, xfer_cb_result);
  TEST_ASSERT_EQUAL(0, xfer_cb_len);
  TEST_ASSERT_EQUAL_HEX8(0, *ep_in_status());
  TEST_ASSERT_TRUE(usbh_edpt_claim(DADDR, EP_IN));
}

// hcd_lpc_ip3516.c may return true for a transfer whose completion is already queued: one callback all the same
void test_abort_drops_completion_already_queued(void) {
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  process_ep_in_complete(64);

  TEST_ASSERT_EQUAL(1, xfer_cb_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, xfer_cb_result);
}

// A callback that submits again whatever the result must not undo the abort
void test_abort_callback_cannot_resubmit(void) {
  xfer_cb_resubmits = true;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));

  TEST_ASSERT_EQUAL(1, xfer_cb_count);
  TEST_ASSERT_FALSE(xfer_cb_resubmit_ok);
  TEST_ASSERT_EQUAL(0, hcd_xfer_count);
  TEST_ASSERT_EQUAL_HEX8(0, *ep_in_status());

  // outside it the endpoint works again
  static uint8_t buf[8];
  TEST_ASSERT_TRUE(usbh_edpt_claim(DADDR, EP_IN));
  TEST_ASSERT_TRUE(usbh_edpt_xfer(DADDR, EP_IN, buf, sizeof(buf)));
}

static uint8_t    app_cb_count;
static tuh_xfer_t app_cb_xfer;

static void app_cb(tuh_xfer_t *xfer) {
  app_cb_count++;
  app_cb_xfer           = *xfer;
  hcd_close_count_at_cb = hcd_close_count;
}

static void submit_app_xfer(void) {
  static uint8_t buf[8];
  *ep_in_status() = 0;
  app_cb_count    = 0;
  tuh_xfer_t xfer = {
    .daddr = DADDR, .ep_addr = EP_IN, .buflen = sizeof(buf), .buffer = buf, .complete_cb = app_cb, .user_data = 0x1234};
  TEST_ASSERT_TRUE(tuh_edpt_xfer(&xfer));
}

static void assert_app_cb_aborted(void) {
  TEST_ASSERT_EQUAL(1, app_cb_count);
  TEST_ASSERT_EQUAL(DADDR, app_cb_xfer.daddr);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, app_cb_xfer.ep_addr);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, app_cb_xfer.result);
  TEST_ASSERT_EQUAL(0, app_cb_xfer.actual_len);
  TEST_ASSERT_EQUAL_HEX32(0x1234, app_cb_xfer.user_data);
  TEST_ASSERT_EQUAL(0, xfer_cb_count); // instead of the class driver's
}

enum { EP_IN2 = 0x82 };
static bool nested_resubmit_ok[2]; // to EP_IN and to EP_IN2

static void submit_both_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  for (uint8_t i = 0; i < 2; i++) {
    tuh_xfer_t next = {.daddr = DADDR, .ep_addr = (i == 0) ? EP_IN : EP_IN2, .complete_cb = submit_both_cb};
    nested_resubmit_ok[i] = tuh_edpt_xfer(&next);
  }
}

static void abort_other_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN2));
  TEST_ASSERT_FALSE(usbh_edpt_claim(DADDR, EP_IN));
  TEST_ASSERT_TRUE(usbh_edpt_claim(DADDR, EP_IN2)); // its own callback has returned
  TEST_ASSERT_TRUE(usbh_edpt_release(DADDR, EP_IN2));
}

// An aborted callback aborts a second endpoint, whose callback submits to both: each is refused during its own callback
void test_nested_abort_callbacks_cannot_resubmit(void) {
  *ep_in_status() = 0;
  nested_resubmit_ok[0] = nested_resubmit_ok[1] = true;
  tuh_xfer_t outer = {.daddr = DADDR, .ep_addr = EP_IN, .complete_cb = abort_other_cb};
  tuh_xfer_t inner = {.daddr = DADDR, .ep_addr = EP_IN2, .complete_cb = submit_both_cb};
  TEST_ASSERT_TRUE(tuh_edpt_xfer(&outer));
  TEST_ASSERT_TRUE(tuh_edpt_xfer(&inner));

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  TEST_ASSERT_FALSE(nested_resubmit_ok[0]);
  TEST_ASSERT_FALSE(nested_resubmit_ok[1]);
  TEST_ASSERT_TRUE(tuh_edpt_xfer(&outer));
}

void test_abort_calls_application_callback(void) {
  submit_app_xfer();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  assert_app_cb_aborted();
}

// #2682: an abort from tuh_umount_cb() ends the wait of a task blocked on the transfer
void test_abort_of_removing_device_calls_application_callback(void) {
  submit_app_xfer();
  get_device(DADDR)->removing = 1;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  assert_app_cb_aborted();
}

// Once the HCD has let go of the buffer
void test_close_calls_application_callback(void) {
  submit_app_xfer();
  TEST_ASSERT_TRUE(tuh_edpt_close(DADDR, EP_IN));
  assert_app_cb_aborted();
  TEST_ASSERT_EQUAL(1, hcd_close_count_at_cb);
}

// The HCD dropped the transfer at a root port detach and queued only the removal: the abort finds nothing, no
// completion follows, and the removal ends the transfer, before tuh_umount_cb()
void test_removal_ends_transfer_the_hcd_dropped(void) {
  hcd_abort_result = false;
  submit_app_xfer();
  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  TEST_ASSERT_EQUAL(0, app_cb_count);

  usbh_device_close(RHPORT, DADDR);
  TEST_ASSERT_EQUAL(1, app_cb_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, app_cb_xfer.result);
  TEST_ASSERT_EQUAL_HEX32(0x1234, app_cb_xfer.user_data);
  TEST_ASSERT_EQUAL(0, xfer_cb_count);
  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, EP_IN)); // from tuh_umount_cb(): already over
  TEST_ASSERT_EQUAL(1, app_cb_count);
}

static uint8_t ctrl_stage_at_cb;
static bool    set_config_done_at_cb;
static bool    set_config_done;

static void app_cb_in_set_config(tuh_xfer_t *xfer) {
  app_cb(xfer);
  ctrl_stage_at_cb      = _usbh_data.ctrl_xfer_info.stage;
  set_config_done_at_cb = set_config_done;
}

static void set_config_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  set_config_done = true;
}

// SET_CONFIGURATION aborts the device's transfers: their callbacks run with the control slot free and before the
// request's own callback
void test_set_configuration_calls_aborted_callbacks(void) {
  static const tusb_control_request_t set_config = {.bmRequestType = 0x00, .bRequest = TUSB_REQ_SET_CONFIGURATION,
                                                    .wValue = 1};
  submit_app_xfer();
  get_device(DADDR)->ep_callback[tu_edpt_number(EP_IN)][TUSB_DIR_IN].complete_cb = app_cb_in_set_config;
  _usbh_epbuf.request                        = set_config;
  _usbh_data.ctrl_xfer_info.daddr            = DADDR;
  _usbh_data.ctrl_xfer_info.stage            = CONTROL_STAGE_ACK;
  _usbh_data.ctrl_xfer_info.data.complete_cb = set_config_cb;
  set_config_done = false;

  TEST_ASSERT_TRUE(usbh_control_xfer_cb(DADDR, 0x80, XFER_RESULT_SUCCESS, 0));

  assert_app_cb_aborted();
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, ctrl_stage_at_cb);
  TEST_ASSERT_FALSE(set_config_done_at_cb);
  TEST_ASSERT_TRUE(set_config_done);
}

// The transfer completed before the abort: its event is still queued. The endpoint must stay busy until that event
// is processed, or a new transfer started into the same buffer would be completed by it (and released early).
void test_abort_completed_transfer_leaves_endpoint_to_its_event(void) {
  hcd_abort_result = false;

  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, hcd_abort_ep);
  TEST_ASSERT_EQUAL_HEX8(TU_EDPT_STATE_CLAIMED | TU_EDPT_STATE_BUSY, *ep_in_status());
  TEST_ASSERT_FALSE(usbh_edpt_claim(DADDR, EP_IN));

  process_ep_in_complete(64);

  TEST_ASSERT_EQUAL(1, xfer_cb_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, xfer_cb_result);
  TEST_ASSERT_EQUAL(64, xfer_cb_len);
  TEST_ASSERT_EQUAL_HEX8(0, *ep_in_status());

  // the next transfer gets its own completion
  submit_app_xfer();
  TEST_ASSERT_EQUAL(0, app_cb_count);
  process_ep_in_complete(8);
  TEST_ASSERT_EQUAL(1, app_cb_count);
  TEST_ASSERT_EQUAL(1, xfer_cb_count);
}

void test_abort_idle_endpoint_returns_false(void) {
  *ep_in_status() = 0;

  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
}

// Closing aborts first: MAX3421 clears the endpoint record in close, after which its abort no longer finds the endpoint.
void test_close_aborts_before_closing(void) {
  TEST_ASSERT_TRUE(tuh_edpt_close(DADDR, EP_IN));

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, hcd_abort_ep);
  TEST_ASSERT_EQUAL(1, hcd_close_count);
  TEST_ASSERT_EQUAL(0, xfer_cb_count); // the class driver closes its own endpoints: it is not told
  TEST_ASSERT_EQUAL_HEX8(0, *ep_in_status());
}

// A device being removed is closed in the HCD by its own teardown: aborting its transfer releases usbh's state only,
// and nothing can be started on the endpoint before that close
void test_abort_removing_device_skips_hcd(void) {
  static uint8_t buf[8];
  get_device(DADDR)->removing = 1;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, EP_IN));
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(0, xfer_cb_count); // the class driver is closed next, or already
  TEST_ASSERT_EQUAL_HEX8(0, *ep_in_status());

  TEST_ASSERT_TRUE(usbh_edpt_claim(DADDR, EP_IN));
  TEST_ASSERT_FALSE(usbh_edpt_xfer(DADDR, EP_IN, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL_HEX8(0, *ep_in_status());
}

static xfer_result_t ctrl_cb_result;
static void ctrl_cb(tuh_xfer_t *xfer) {
  ctrl_cb_result = xfer->result;
}

// An EP0 abort reaches the HCD on the endpoint the request's stage is active on, not the EP0 address the caller named:
// samd and stm32_fsdev abort only the direction given. Without an RTOS it is carried out inside the call.
void test_abort_control_uses_active_stage_endpoint(void) {
  static const tusb_control_request_t get_status = {
    .bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_STATUS, .wValue = 0, .wIndex = 0, .wLength = 2};
  _usbh_epbuf.request                         = get_status;
  _usbh_data.ctrl_xfer_info.daddr             = DADDR;
  _usbh_data.ctrl_xfer_info.stage             = CONTROL_STAGE_DATA;
  _usbh_data.ctrl_xfer_info.data.complete_cb  = ctrl_cb;
  ctrl_cb_result                              = XFER_RESULT_INVALID;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0x00));
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(0x80, hcd_abort_ep);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, ctrl_cb_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}
