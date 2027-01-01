/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// The direct endpoints of the vendor class shared by an application task and the usbd task (#4525). The two tasks are
// function calls: one runs the other at a chosen point, or, if the driver's lock is held there, when it is released.

#include <string.h>

#include "unity.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"

#define VENDOR_DEVICE_TEST_CONTROL_STUBS
#include "vendor_device_test.h"

static void test_lock(void);
static void test_unlock(void);
static void test_mutex_delete(void);

#undef OSAL_MUTEX_REQUIRED
#undef OSAL_MUTEX_DEF
#undef osal_mutex_create
#undef osal_mutex_delete
#undef osal_mutex_lock
#undef osal_mutex_unlock
#define OSAL_MUTEX_REQUIRED              1
#define OSAL_MUTEX_DEF(_name)            osal_mutex_def_t _name
#define osal_mutex_create(_mutex_def)    (_mutex_def)
#define osal_mutex_delete(_mutex_hdl)    ((void) (_mutex_hdl), test_mutex_delete(), true)
#define osal_mutex_lock(_mutex_hdl, _ms) (test_lock(), true)
#define osal_mutex_unlock(_mutex_hdl)    (test_unlock(), true)

// the driver's weak callbacks are in this file too: as gnu_inline they give way to the ones below
#undef TU_ATTR_WEAK
#define TU_ATTR_WEAK extern inline __attribute__((gnu_inline))

#include "class/vendor/vendor_device.c"

TU_VERIFY_STATIC(!CFG_TUD_VENDOR_TXRX_BUFFERED && CFG_TUD_VENDOR_RX_MANUAL_XFER, "test configuration");

enum {
  BULK_OUT = 0x01, BULK_IN = 0x81,
  INT_OUT  = 0x02, INT_IN  = 0x82,
  ISO_OUT  = 0x03, ISO_IN  = 0x83,
  BULK_OUT2 = 0x04, BULK_IN2 = 0x84,
  EP_NUM_MAX = 5,
};

// alt 0 has no endpoint, alt 1 has all three pairs, alt 2 has another bulk pair
static const uint8_t desc_vendor[] = {
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  9, TUSB_DESC_INTERFACE, 0, 1, 6, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  7, TUSB_DESC_ENDPOINT, BULK_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  7, TUSB_DESC_ENDPOINT, BULK_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  7, TUSB_DESC_ENDPOINT, INT_OUT, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(64), 1,
  7, TUSB_DESC_ENDPOINT, INT_IN, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(64), 1,
  7, TUSB_DESC_ENDPOINT, ISO_OUT, TUSB_XFER_ISOCHRONOUS, U16_TO_U8S_LE(64), 1,
  7, TUSB_DESC_ENDPOINT, ISO_IN, TUSB_XFER_ISOCHRONOUS, U16_TO_U8S_LE(64), 1,
  9, TUSB_DESC_INTERFACE, 0, 2, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  7, TUSB_DESC_ENDPOINT, BULK_OUT2, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  7, TUSB_DESC_ENDPOINT, BULK_IN2, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
};

static bool    locked;
static void  (*blocked_task)(void);  // waits for the lock
static void  (*before_lock)(void);   // one-shot: runs as another task right before the next take
static void  (*after_claim)(void);   // one-shot: runs as another task right after the next claim
static uint8_t ep_state[EP_NUM_MAX][2];
static bool    ep_armed[EP_NUM_MAX][2]; // in the controller
static unsigned submit_count;
static bool     refuse_xfer; // the controller refuses the next transfers

static void run_other_task(void (**hook)(void)) {
  void (*task)(void) = *hook;
  *hook = NULL;
  if (task == NULL) {
    return;
  }
  if (locked) {
    blocked_task = task;
  } else {
    task();
  }
}

static void test_lock(void) {
  run_other_task(&before_lock);
  TEST_ASSERT_FALSE_MESSAGE(locked, "taken twice by one task");
  locked = true;
}

static void test_unlock(void) {
  TEST_ASSERT_TRUE(locked);
  locked = false;
  run_other_task(&blocked_task);
}

//--------------------------------------------------------------------+
// usbd: the endpoint state as in usbd.c
//--------------------------------------------------------------------+
static uint8_t* state_of(uint8_t ep_addr) {
  return &ep_state[tu_edpt_number(ep_addr)][tu_edpt_dir(ep_addr)];
}

static bool* armed_of(uint8_t ep_addr) {
  return &ep_armed[tu_edpt_number(ep_addr)][tu_edpt_dir(ep_addr)];
}

static void retire(uint8_t ep_addr) {
  *state_of(ep_addr) = 0;
  *armed_of(ep_addr) = false;
}

bool usbd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc_ep) {
  (void) rhport;
  retire(desc_ep->bEndpointAddress);
  return true;
}

void usbd_edpt_close(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  retire(ep_addr);
}

bool usbd_edpt_iso_alloc(uint8_t rhport, uint8_t ep_addr, uint16_t largest_packet_size) {
  (void) rhport;
  (void) ep_addr;
  (void) largest_packet_size;
  return true;
}

bool usbd_edpt_iso_activate(uint8_t rhport, const tusb_desc_endpoint_t* desc_ep) {
  (void) rhport;
  retire(desc_ep->bEndpointAddress);
  return true;
}

bool usbd_edpt_claim(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  uint8_t* state = state_of(ep_addr);
  if (*state & (TU_EDPT_STATE_BUSY | TU_EDPT_STATE_CLAIMED | TU_EDPT_STATE_RX_PENDING)) {
    return false;
  }
  *state |= TU_EDPT_STATE_CLAIMED;
  run_other_task(&after_claim);
  return true;
}

void usbd_edpt_rx_consume(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  *state_of(ep_addr) &= (uint8_t) ~TU_EDPT_STATE_RX_PENDING;
}

bool usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t* buffer, uint16_t total_bytes, bool is_isr) {
  (void) rhport;
  (void) buffer;
  (void) is_isr;
  uint8_t* state = state_of(ep_addr);
  TEST_ASSERT_EQUAL_HEX8_MESSAGE(0, *state & TU_EDPT_STATE_BUSY, "transfer queued on a busy endpoint");
  TEST_ASSERT_EQUAL_UINT16(64, total_bytes);
  *state = (uint8_t) ((*state & ~TU_EDPT_STATE_RX_PENDING) | TU_EDPT_STATE_BUSY);
  if (refuse_xfer) {
    *state &= (uint8_t) ~(TU_EDPT_STATE_BUSY | TU_EDPT_STATE_CLAIMED);
    return false;
  }
  *armed_of(ep_addr) = true;
  submit_count++;
  return true;
}

bool usbd_edpt_busy(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  return (*state_of(ep_addr) & TU_EDPT_STATE_BUSY) != 0;
}

void usbd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  *armed_of(ep_addr) = false;
  *state_of(ep_addr) |= TU_EDPT_STATE_STALLED | TU_EDPT_STATE_BUSY;
}

void usbd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  *state_of(ep_addr) &= (uint8_t) ~(TU_EDPT_STATE_STALLED | TU_EDPT_STATE_BUSY | TU_EDPT_STATE_CLAIMED);
}

// The controller filled the buffer of an armed OUT endpoint: usbd's part before the class callback
static void complete_out(uint8_t ep_addr) {
  *armed_of(ep_addr) = false;
  *state_of(ep_addr) = (uint8_t) ((*state_of(ep_addr) & ~(TU_EDPT_STATE_BUSY | TU_EDPT_STATE_CLAIMED)) |
                                  TU_EDPT_STATE_RX_PENDING);
}

static void set_alt(uint8_t alt) {
  const tusb_control_request_t request = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = alt, .wIndex = 0, .wLength = 0};
  TEST_ASSERT_TRUE(vendord_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
}

static void select_alt0(void) {
  set_alt(0);
}

static void select_alt2(void) {
  set_alt(2);
}

// the driver's reset, then usbd clears its state
static void bus_reset(void) {
  vendord_reset(0);
  tu_memclr(ep_state, sizeof(ep_state));
  tu_memclr(ep_armed, sizeof(ep_armed));
}

//--------------------------------------------------------------------+
// Application
//--------------------------------------------------------------------+
static const uint8_t tx_data[64];

static bool write_bulk(void) {
  return tud_vendor_write(tx_data, sizeof(tx_data)) == sizeof(tx_data);
}

static bool write_int(void) {
  return tud_vendor_int_write(tx_data, sizeof(tx_data)) == sizeof(tx_data);
}

static bool write_iso(void) {
  return tud_vendor_iso_write(tx_data, sizeof(tx_data)) == sizeof(tx_data);
}

typedef struct {
  uint8_t ep_addr;
  bool (*start)(void);
} direct_ep_t;

static const direct_ep_t direct_ep[] = {
  {BULK_OUT, tud_vendor_read_xfer}, {INT_OUT, tud_vendor_int_read_xfer}, {ISO_OUT, tud_vendor_iso_read_xfer},
  {BULK_IN, write_bulk},            {INT_IN, write_int},                 {ISO_IN, write_iso},
};

enum { DIRECT_OUT_COUNT = 3 }; // the first ones of direct_ep[]

static unsigned rx_cb_count;
static void   (*in_rx_cb)(uint8_t ep_addr); // what else happens during the callback
static uint8_t  rx_cb_requests; // how often the endpoint is armed while its callback runs, by either task

static void on_rx(const direct_ep_t* ep) {
  TEST_ASSERT_FALSE_MESSAGE(locked, "callback called with the lock held");
  rx_cb_count++;
  for (uint8_t i = 0; i < rx_cb_requests; i++) {
    TEST_ASSERT_TRUE(ep->start());
  }
  if (in_rx_cb) {
    in_rx_cb(ep->ep_addr);
  }
  TEST_ASSERT_FALSE_MESSAGE(*armed_of(ep->ep_addr), "the callback's buffer is given to the controller");
}

void tud_vendor_rx_cb(uint8_t idx, const uint8_t* buffer, uint32_t bufsize) {
  (void) idx;
  (void) buffer;
  (void) bufsize;
  on_rx(&direct_ep[0]);
}

void tud_vendor_int_rx_cb(uint8_t idx, const uint8_t* buffer, uint32_t bufsize) {
  (void) idx;
  (void) buffer;
  (void) bufsize;
  on_rx(&direct_ep[1]);
}

void tud_vendor_iso_rx_cb(uint8_t idx, const uint8_t* buffer, uint32_t bufsize) {
  (void) idx;
  (void) buffer;
  (void) bufsize;
  on_rx(&direct_ep[2]);
}

void tud_vendor_tx_cb(uint8_t idx, uint32_t sent_bytes) {
  (void) idx;
  (void) sent_bytes;
}

void tud_vendor_int_tx_cb(uint8_t idx, uint32_t sent_bytes) {
  (void) idx;
  (void) sent_bytes;
}

void tud_vendor_iso_tx_cb(uint8_t idx, uint32_t sent_bytes) {
  (void) idx;
  (void) sent_bytes;
}

static void open_alt1(void) {
  bus_reset();
  TEST_ASSERT_EQUAL(sizeof(desc_vendor),
                    vendord_open(0, (const tusb_desc_interface_t*) desc_vendor, sizeof(desc_vendor)));
  set_alt(1);
  submit_count = 0;
}

void setUp(void) {
  locked       = false;
  blocked_task = NULL;
  before_lock  = NULL;
  after_claim  = NULL;
  rx_cb_count    = 0;
  rx_cb_requests = 0;
  in_rx_cb       = NULL;
  refuse_xfer    = false;
  vendord_init();
  open_alt1();
}

void tearDown(void) {
}

static void assert_idle(uint8_t ep_addr) {
  TEST_ASSERT_FALSE(*armed_of(ep_addr));
  TEST_ASSERT_EQUAL_HEX8(0, *state_of(ep_addr));
}

//--------------------------------------------------------------------+
// The usbd task retires an endpoint while the application submits on it
//--------------------------------------------------------------------+

// SET_INTERFACE or a bus reset drops the endpoint between the claim and the submission: nothing may stay armed on it
void test_retired_after_claim_leaves_nothing_armed(void) {
  static void (*const retire_all[])(void) = {select_alt0, bus_reset};
  for (size_t r = 0; r < TU_ARRAY_SIZE(retire_all); r++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(direct_ep); i++) {
      open_alt1();
      after_claim = retire_all[r];
      TEST_ASSERT_TRUE(direct_ep[i].start());
      TEST_ASSERT_EQUAL(0, tud_vendor_alt());
      assert_idle(direct_ep[i].ep_addr);
    }
  }
}

// The endpoint is read again once the lock is taken
void test_set_interface_before_lock_is_seen(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(direct_ep); i++) {
    open_alt1();
    before_lock = select_alt0;
    TEST_ASSERT_FALSE(direct_ep[i].start());
    TEST_ASSERT_NULL(before_lock);
    assert_idle(direct_ep[i].ep_addr);
  }
  open_alt1();
  before_lock = select_alt2;
  TEST_ASSERT_TRUE(tud_vendor_read_xfer());
  assert_idle(BULK_OUT);
  TEST_ASSERT_TRUE(*armed_of(BULK_OUT2));
}

static void poll_without_lock(void) {
  locked = true; // a take fails the test
  for (size_t i = 0; i < TU_ARRAY_SIZE(direct_ep); i++) {
    TEST_ASSERT_FALSE(direct_ep[i].start());
  }
  locked = false;
}

// a task still polls when tud_deinit() deletes the mutex
static void test_mutex_delete(void) {
  poll_without_lock();
}

// before tusb_init() and after tud_deinit() there is no mutex to take
void test_unopened_endpoint_takes_no_lock(void) {
  TEST_ASSERT_TRUE(vendord_deinit());
  poll_without_lock();
}

void test_armed_endpoint_takes_no_lock(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(direct_ep); i++) {
    TEST_ASSERT_TRUE(direct_ep[i].start());
  }
  poll_without_lock();
}

//--------------------------------------------------------------------+
// A receive buffer belongs to the callback until that returns
//--------------------------------------------------------------------+

// A polling task runs between the completion and its callback
void test_poll_before_rx_callback_does_not_arm(void) {
  for (size_t i = 0; i < DIRECT_OUT_COUNT; i++) {
    const direct_ep_t* ep = &direct_ep[i];
    TEST_ASSERT_TRUE(ep->start());
    complete_out(ep->ep_addr);
    TEST_ASSERT_FALSE(ep->start());
    TEST_ASSERT_FALSE(*armed_of(ep->ep_addr));

    TEST_ASSERT_TRUE(vendord_xfer_cb(0, ep->ep_addr, XFER_RESULT_SUCCESS, 64));
    TEST_ASSERT_EQUAL(i + 1, rx_cb_count);
    TEST_ASSERT_FALSE(*armed_of(ep->ep_addr)); // nobody asked since
    TEST_ASSERT_TRUE(ep->start());
    TEST_ASSERT_TRUE(*armed_of(ep->ep_addr));
  }
}

// Asked by the callback, by another task meanwhile, or by both: armed once, when the callback has returned
void test_rearm_during_rx_callback_waits_for_its_return(void) {
  for (size_t i = 0; i < DIRECT_OUT_COUNT; i++) {
    const direct_ep_t* ep = &direct_ep[i];
    TEST_ASSERT_TRUE(ep->start());
    for (rx_cb_requests = 1; rx_cb_requests <= 2; rx_cb_requests++) {
      submit_count = 0;
      complete_out(ep->ep_addr);
      TEST_ASSERT_TRUE(vendord_xfer_cb(0, ep->ep_addr, XFER_RESULT_SUCCESS, 64));
      TEST_ASSERT_TRUE(*armed_of(ep->ep_addr));
      TEST_ASSERT_EQUAL(1, submit_count);
      TEST_ASSERT_FALSE(ep->start()); // ongoing
    }
    // the request does not outlive its callback
    rx_cb_requests = 0;
    complete_out(ep->ep_addr);
    TEST_ASSERT_TRUE(vendord_xfer_cb(0, ep->ep_addr, XFER_RESULT_SUCCESS, 64));
    TEST_ASSERT_FALSE(*armed_of(ep->ep_addr));
  }
}

static void refuse_from_now(uint8_t ep_addr) {
  (void) ep_addr;
  refuse_xfer = true;
}

// The re-arm accepted during the callback fails when it returns: the endpoint can be armed again later
void test_refused_rearm_releases_endpoint(void) {
  rx_cb_requests = 1;
  in_rx_cb       = refuse_from_now;
  for (size_t i = 0; i < DIRECT_OUT_COUNT; i++) {
    const direct_ep_t* ep = &direct_ep[i];
    TEST_ASSERT_TRUE(ep->start());
    complete_out(ep->ep_addr);
    TEST_ASSERT_TRUE(vendord_xfer_cb(0, ep->ep_addr, XFER_RESULT_SUCCESS, 64));
    TEST_ASSERT_FALSE(*armed_of(ep->ep_addr));

    refuse_xfer = false;
    TEST_ASSERT_TRUE(ep->start());
    TEST_ASSERT_TRUE(*armed_of(ep->ep_addr));
  }
}

// SET_INTERFACE is served before a completion queued earlier: the endpoint can still be armed when selected again
void test_completion_after_deselection_releases_endpoint(void) {
  TEST_ASSERT_TRUE(tud_vendor_read_xfer());
  set_alt(0);
  complete_out(BULK_OUT);
  TEST_ASSERT_FALSE(vendord_xfer_cb(0, BULK_OUT, XFER_RESULT_SUCCESS, 64));
  TEST_ASSERT_EQUAL(0, rx_cb_count);

  set_alt(1);
  TEST_ASSERT_TRUE(tud_vendor_read_xfer());
  TEST_ASSERT_TRUE(*armed_of(BULK_OUT));
}
