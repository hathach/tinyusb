/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

// count TU_ASSERT() hits in usbh.c and hub.c, both built into this unit
#define CFG_TUSB_DEBUG_BREAKPOINT enum_hub_breakpoint_hook

// osal_none ignores the wait, so record what an RTOS build would block for
#include "tusb.h"
static uint32_t queue_wait_ms;
static bool queue_receive_recorded(osal_queue_t qhdl, void *data, uint32_t msec) {
  queue_wait_ms = msec;
  return osal_queue_receive(qhdl, data, msec);
}
#define osal_queue_receive queue_receive_recorded

// the shared stub's clock stands still: let a test move it
static uint32_t now_ms;
static uint32_t time_millis_now(void) {
  return now_ms;
}
#define tusb_time_millis_api time_millis_now

// Include the production implementation to drive process_enumeration() directly.
#include "host/usbh.c"
#include "host/hub.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("usbh_test_hcd_stubs.c")

enum {
  RHPORT    = 0,
  HUB_ADDR  = CFG_TUH_DEVICE_MAX + 1,
  HUB_PORT  = 1,
  HUB_EP_IN = 0x81,
  HUB2_ADDR = HUB_ADDR + 1, // a second hub, on another root port
};

static uint8_t                setup_count;
static uint8_t                sent_windex[CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 4]; // wIndex of each request sent, in order, while setup_count fits
static uint8_t                last_setup_daddr;
static tusb_control_request_t last_setup;
static bool                   setup_send_fails;
static uint8_t                cb_count;   // completion callbacks recorded by record_cb()
static uint8_t                chain_left; // requests record_and_chain_cb() still chains
static uint8_t                breakpoint_count;

// the hub STALLs every request sent, its completion posted as the HCD would. Capped: past it every submit is refused,
// so a usbh task resending without end still returns
enum { HUB_STALL_MAX = 60 };
static bool    hub_stalls;
static uint8_t hub_stall_count;
static uint8_t port_disable_stalled;

void enum_hub_breakpoint_hook(void) {
  breakpoint_count++;
}

//--------------------------------------------------------------------+
// HCD stubs
//--------------------------------------------------------------------+
static bool port_disable_last_sent(void) {
  return last_setup.bRequest == HUB_REQUEST_CLEAR_FEATURE && tu_le16toh(last_setup.wValue) == HUB_FEATURE_PORT_ENABLE;
}

bool hcd_setup_send(uint8_t rhport, uint8_t daddr, const uint8_t setup_packet[8]) {
  (void) rhport;
  last_setup_daddr = daddr;
  memcpy(&last_setup, setup_packet, sizeof(last_setup));
  if (setup_count < TU_ARRAY_SIZE(sent_windex)) {
    sent_windex[setup_count] = (uint8_t) tu_le16toh(last_setup.wIndex);
  }
  setup_count++;
  if (setup_send_fails) {
    return false;
  }
  if (hub_stalls) {
    if (hub_stall_count >= HUB_STALL_MAX) {
      return false;
    }
    hub_stall_count++;
    if (port_disable_last_sent()) {
      port_disable_stalled++;
    }
    hcd_event_xfer_complete(daddr, 0x00, 0, XFER_RESULT_STALLED, false);
  }
  return true;
}

//--------------------------------------------------------------------+
// Helpers
//--------------------------------------------------------------------+
static void noop_cb(tuh_xfer_t *xfer) {
  (void) xfer;
}

static void noop_defer(uintptr_t param) {
  (void) param;
}

static bool hub_status_polled(void) {
  return usbh_edpt_busy(HUB_ADDR, HUB_EP_IN);
}

// Leave a port status in the hub's ctrl_buf as an earlier GET_STATUS would, then free the control slot
static void stage_port_status_speed(bool connected, bool reset_changed, bool high_speed) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, HUB_PORT, NULL, noop_cb, 0));
  hub_port_status_response_t *status = (hub_port_status_response_t *) _usbh_data.ctrl_xfer_info.buffer;
  TEST_ASSERT_NOT_NULL(status);
  tu_memclr(status, sizeof(*status));
  status->status.connection = connected ? 1 : 0;
  status->status.high_speed = high_speed ? 1 : 0;
  status->change.reset      = reset_changed ? 1 : 0;

  tu_memclr(&_usbh_data.ctrl_xfer_info, sizeof(_usbh_data.ctrl_xfer_info));
  setup_count = 0;
}

static void stage_port_status(bool connected, bool reset_changed) {
  stage_port_status_speed(connected, reset_changed, false);
}

// the port disable was sent count times in all, the last still awaited or waiting to be resent: the hub is not polled
static void assert_port_disable_sent(uint8_t count) {
  TEST_ASSERT_EQUAL(count, setup_count);
  TEST_ASSERT_EQUAL(HUB_ADDR, last_setup_daddr);
  TEST_ASSERT_EQUAL(HUB_REQUEST_CLEAR_FEATURE, last_setup.bRequest);
  TEST_ASSERT_EQUAL(HUB_FEATURE_PORT_ENABLE, tu_le16toh(last_setup.wValue));
  TEST_ASSERT_EQUAL(HUB_PORT, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_FALSE(hub_status_polled());
}

// a failed child left in the Default state would answer address 0 with the next child: its port is disabled, the
// only request sent (no PORT_RESET on a failure)
static void assert_port_disabled(void) {
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  assert_port_disable_sent(1);
}

// the hub's GET_STATUS reply for the port being enumerated completes with actual_len bytes
static void complete_port_status(uintptr_t state, uint32_t actual_len) {
  tuh_xfer_t xfer = {
    .daddr      = 0,
    .ep_addr    = 0,
    .result     = XFER_RESULT_SUCCESS,
    .actual_len = actual_len,
    .user_data  = state,
  };
  process_enumeration(&xfer);
}

enum {
  CHILD_ADDR = 1, // the only device address (CFG_TUH_DEVICE_MAX = 1)
};

// the child on HUB_PORT took CHILD_ADDR and enumerates there
static void address_child(void) {
  usbh_device_t *child = get_device(CHILD_ADDR);
  child->bus_info      = _usbh_data.dev0_bus;
  child->connected     = 1;
  child->addressed     = 1;

  _usbh_data.enumerating_daddr = CHILD_ADDR;
}

// the child on HUB_PORT took CHILD_ADDR, then failed a request with every retry spent
static void fail_addressed_child(void) {
  address_child();
  _usbh_data.enum_attempt      = CFG_TUH_ENUM_ATTEMPT_MAX - 1;
  _usbh_data.enum_xfer_retry   = ENUM_XFER_ATTEMPT_MAX - 1;

  tuh_xfer_t xfer = {.daddr = CHILD_ADDR, .result = XFER_RESULT_FAILED, .user_data = ENUM_GET_STRING_LANGUAGE_ID_LEN};
  process_enumeration(&xfer);
}

static bool child_addr_free(void) {
  return enum_get_new_address(false) == CHILD_ADDR;
}

// the hub reports a child connected on hub_port, as hub.c posts it
static void child_attached(uint8_t hub_port) {
  hcd_event_t attach = {
    .rhport = RHPORT, .event_id = HCD_EVENT_DEVICE_ATTACH, .connection = {.hub_addr = HUB_ADDR, .hub_port = hub_port}
  };
  TEST_ASSERT_TRUE(usbh_process_event(&attach, false));
}

// the child on HUB_PORT, highspeed on a fullspeed hub, fails at address 0, with its port disable refused at submit or not
static void child_fails_at_dev0(bool disable_send_fails) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  setup_send_fails = disable_send_fails;
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));
}

// the child on HUB_PORT failed at address 0: its port disable is in flight
static void fail_child_at_dev0(void) {
  child_fails_at_dev0(false);
  assert_port_disabled();
}

// the child on HUB_PORT failed at address 0 and its port disable was refused at submit
static void fail_child_at_dev0_unsent(void) {
  child_fails_at_dev0(true);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  assert_port_disable_sent(1);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the child on HUB_PORT failed at address 0 and the hub answered the port disable with result
static void fail_child_port_disable(xfer_result_t result) {
  fail_child_at_dev0();
  control_xfer_complete(HUB_ADDR, result);
}

// while the failed child's port disable is in flight the next child, attached on HUB_PORT + 1, is held. No hub is polled
// for it: that would report more attaches than the deferred queue holds, and race the held child's port reset
static void assert_next_child_held(void) {
  child_attached(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  TEST_ASSERT_FALSE(hub_status_polled());
}

// the next child attached on HUB_PORT + 1 enumerates right away
static void assert_next_child_enumerates(void) {
  child_attached(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(HUB_PORT + 1, _usbh_data.dev0_bus.hub_port);
  TEST_ASSERT_TRUE(osal_queue_empty(_usbh_daq));
}

// the held attach runs as tuh_task() would run it
static void run_deferred_attach(void) {
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  hcd_event_t event;
  TEST_ASSERT_TRUE(osal_queue_receive(_usbh_daq, &event, 0));
  TEST_ASSERT_TRUE(usbh_process_event(&event, false));
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(HUB_PORT + 1, _usbh_data.dev0_bus.hub_port);
}

// the second hub, on RHPORT + 1, reports a child connected on HUB_PORT
static void second_hub_child_attached(void) {
  usbh_device_t *hub2   = get_device(HUB2_ADDR);
  hub2->bus_info.rhport = RHPORT + 1;
  hub2->bus_info.speed  = TUSB_SPEED_FULL;
  hub2->connected       = 1;
  hub2->addressed       = 1;
  hub2->configured      = 1;
  hub2->mounted         = 1;
  get_hub_itf(HUB2_ADDR)->ep_in     = HUB_EP_IN;
  get_hub_itf(HUB2_ADDR)->ep_in_mps = 1;

  hcd_event_t attach = {
    .rhport = RHPORT + 1, .event_id = HCD_EVENT_DEVICE_ATTACH, .connection = {.hub_addr = HUB2_ADDR, .hub_port = HUB_PORT}
  };
  TEST_ASSERT_TRUE(usbh_process_event(&attach, false));
}

// another driver's control transfers, each submitted from the previous one's callback: the control slot never idles
static uint8_t chain_buf[4];

static void chained_xfer_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, chained_xfer_cb, 0));
}

// the same chain, ending once a transfer is refused
static uint8_t chain_refused;

static void chained_until_refused_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  if (!hub_port_get_status(HUB_ADDR, 0, chain_buf, chained_until_refused_cb, 0)) {
    chain_refused++;
  }
}

// a driver resubmitting a failed transfer until it is refused. Capped: a usbh task that never returns ends the test
enum { RETRY_CB_MAX = 32 };
static uint8_t retry_cb_count;

static void retry_on_failure_cb(tuh_xfer_t *xfer) {
  retry_cb_count++;
  if (xfer->result != XFER_RESULT_SUCCESS && retry_cb_count < RETRY_CB_MAX) {
    (void) hub_port_get_status(HUB_ADDR, 0, chain_buf, retry_on_failure_cb, 0);
  }
}

// a driver answering a failure with two blocking requests, as a bare-metal (OS_NONE) driver may
static void two_sync_xfers_on_failure_cb(tuh_xfer_t *xfer) {
  retry_cb_count++;
  if (xfer->result != XFER_RESULT_SUCCESS) {
    setup_send_fails = false;
    hub_stalls       = true;
    (void) hub_port_get_status(HUB_ADDR, 0, chain_buf, NULL, 0);
    (void) hub_port_get_status(HUB_ADDR, 0, chain_buf, NULL, 0);
  }
}

static uint8_t func_call_count;

static void count_func_call(void *param) {
  (void) param;
  func_call_count++;
}

// a request to the failed child still in flight when its enumeration ends: its cancel callback, run by the teardown,
// starts the next child's enumeration. Production cannot, usbh_task_run() skips while ctrl_cancelling: this only covers
// enum_full_complete()'s defensive dev0_bus snapshot
static void in_flight_cb_attaches_next_child(tuh_xfer_t *xfer) {
  (void) xfer;
  child_attached(HUB_PORT + 1);
}

// a second child on another port of the hub reaches SET_ADDRESS
static void second_child_set_address(uint8_t hub_port) {
  static const uint8_t desc_dev8[8] = {18, TUSB_DESC_DEVICE, U16_TO_U8S_LE(0x0200), 0, 0, 0, 64};
  _usbh_data.enumerating_daddr = 0;
  _usbh_data.dev0_bus.hub_port = hub_port;
  memcpy(_usbh_epbuf.ctrl, desc_dev8, sizeof(desc_dev8));
  setup_count = 0;

  tuh_xfer_t xfer = {
    .daddr = 0, .result = XFER_RESULT_SUCCESS, .actual_len = sizeof(desc_dev8), .user_data = ENUM_SET_ADDR
  };
  process_enumeration(&xfer);
}

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
void setUp(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  for (uint8_t i = 0; i < TOTAL_DEVICES; i++) {
    clear_device(&_usbh_devices[i]);
  }
  _app_driver       = NULL;
  _app_driver_count = 0;

  _usbh_q   = osal_queue_create(&_usbh_qdef);
  _usbh_daq = osal_queue_create(&_usbh_daqdef);
  tu_fifo_clear(&_usbh_pending_ctrl_q);
  _usbh_controller_id = RHPORT; // tuh_inited(), for tuh_task_event_ready()

  usbh_device_t *hub   = get_device(HUB_ADDR);
  hub->bus_info.rhport = RHPORT;
  hub->connected       = 1;
  hub->addressed       = 1;
  hub->configured      = 1;
  hub->mounted         = 1;

  // the hub's status endpoint is open and idle, as while it waits for this child's enumeration
  tu_memclr(hub_itfs, sizeof(hub_itfs));
  get_hub_itf(HUB_ADDR)->ep_in     = HUB_EP_IN;
  get_hub_itf(HUB_ADDR)->ep_in_mps = 1;

  // a device on the hub's port is being enumerated at address 0
  _usbh_data.enumerating_daddr = 0;
  _usbh_data.dev0_bus.rhport   = RHPORT;
  _usbh_data.dev0_bus.hub_addr = HUB_ADDR;
  _usbh_data.dev0_bus.hub_port = HUB_PORT;
  _usbh_data.dev0_bus.speed    = TUSB_SPEED_FULL;

  setup_count      = 0;
  tu_memclr(sent_windex, sizeof(sent_windex));
  cb_count         = 0;
  chain_left       = 0;
  last_setup_daddr = 0;
  tu_memclr(&last_setup, sizeof(last_setup));
  setup_send_fails = false;
  breakpoint_count = 0;
  queue_wait_ms    = 0;
  now_ms           = 0;
  chain_refused    = 0;
  retry_cb_count   = 0;
  func_call_count  = 0;
  hub_stalls           = false;
  hub_stall_count      = 0;
  port_disable_stalled = 0;
}

void tearDown(void) {
  _usbh_controller_id = TUSB_INDEX_INVALID_8;
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
// a short reply leaves a stale status in ctrl_buf: enumeration must fail instead of resetting the port on it
void test_hub_reset_short_status_fails(void) {
  for (uint32_t len = 0; len < sizeof(hub_port_status_response_t); len++) {
    setUp();
    stage_port_status(true, false);
    complete_port_status(ENUM_HUB_RERSET, len);

    assert_port_disabled();
  }
}

void test_hub_reset_full_status_resets_port(void) {
  stage_port_status(true, false);
  complete_port_status(ENUM_HUB_RERSET, sizeof(hub_port_status_response_t));

  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(HUB_REQUEST_SET_FEATURE, last_setup.bRequest);
  TEST_ASSERT_EQUAL(HUB_FEATURE_PORT_RESET, tu_le16toh(last_setup.wValue));
  TEST_ASSERT_EQUAL(HUB_PORT, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
}

void test_hub_clear_reset_short_status_fails(void) {
  const uintptr_t states[] = {ENUM_HUB_CLEAR_RESET, ENUM_HUB_CLEAR_RESET_RETRY};
  for (size_t i = 0; i < TU_ARRAY_SIZE(states); i++) {
    for (uint32_t len = 0; len < sizeof(hub_port_status_response_t); len++) {
      setUp();
      stage_port_status(true, true);
      complete_port_status(states[i], len);

      assert_port_disabled();
    }
  }
}

void test_hub_clear_reset_full_status_clears_change(void) {
  const uintptr_t states[] = {ENUM_HUB_CLEAR_RESET, ENUM_HUB_CLEAR_RESET_RETRY};
  for (size_t i = 0; i < TU_ARRAY_SIZE(states); i++) {
    setUp();
    stage_port_status(true, true);
    complete_port_status(states[i], sizeof(hub_port_status_response_t));

    TEST_ASSERT_EQUAL(1, setup_count);
    TEST_ASSERT_EQUAL(HUB_REQUEST_CLEAR_FEATURE, last_setup.bRequest);
    TEST_ASSERT_EQUAL(HUB_FEATURE_PORT_RESET_CHANGE, tu_le16toh(last_setup.wValue));
    TEST_ASSERT_EQUAL(HUB_PORT, tu_le16toh(last_setup.wIndex));
    TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  }
}

// a fullspeed hub (always the case on a fullspeed host) cannot run a highspeed child: its endpoint sizes would exceed
// the buffers, which are sized to the host speed
void test_hub_highspeed_child_on_fullspeed_hub_fails(void) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));

  assert_port_disabled();
}

void test_hub_highspeed_child_on_highspeed_hub_enumerates(void) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_HIGH;
  stage_port_status_speed(true, false, true);
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));

  TEST_ASSERT_EQUAL(TUSB_SPEED_HIGH, _usbh_data.dev0_bus.speed);
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
}

// every address taken: the child stays at address 0, so its port is disabled before the next child is reset
void test_hub_child_no_free_address_disables_port(void) {
  static const uint8_t desc_dev8[8] = {18, TUSB_DESC_DEVICE, U16_TO_U8S_LE(0x0200), 0, 0, 0, 64};
  for (uint8_t daddr = 1; daddr <= CFG_TUH_DEVICE_MAX; daddr++) {
    get_device(daddr)->connected = 1;
  }
  memcpy(_usbh_epbuf.ctrl, desc_dev8, sizeof(desc_dev8));

  tuh_xfer_t xfer = {
    .daddr = 0, .result = XFER_RESULT_SUCCESS, .actual_len = sizeof(desc_dev8), .user_data = ENUM_SET_ADDR
  };
  process_enumeration(&xfer);

  assert_port_disabled();
}

// the hub status poll resumes once the port is disabled
void test_hub_port_disabled_rearms_status_poll(void) {
  fail_child_port_disable(XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
}

// the hub did not disable the port, so the failed child still answers address 0: the disable is sent again, the hub
// left unpolled and the next child held, until the hub disables the port
void test_hub_port_not_disabled_resends_disable(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED, XFER_RESULT_TIMEOUT};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_child_port_disable(results[i]);
    assert_port_disable_sent(2);
    assert_next_child_held();

    control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
    TEST_ASSERT_TRUE(hub_status_polled());
    run_deferred_attach();
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// refusals at submit never reached the hub, so they spend no attempt: the hold stays until the hub disabled the port
void test_hub_port_disable_refused_keeps_hold_until_disabled(void) {
  fail_child_at_dev0_unsent();
  for (uint8_t attempt = 2; attempt <= USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX + 1; attempt++) {
    TEST_ASSERT_TRUE(tuh_task_event_ready());
    (void) tuh_task_ext(0, false);
    assert_port_disable_sent(attempt);
    TEST_ASSERT_EQUAL(HUB_ADDR, _usbh_data.failed_dev0_bus.hub_addr);
  }

  setup_send_fails = false;
  (void) tuh_task_ext(0, false);
  assert_port_disable_sent(USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX + 2);
  assert_next_child_held();

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  run_deferred_attach();
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the port disable is refused at every submit: once refused for a control transfer timeout the hub is polled again
void test_hub_port_disable_never_sent_polls_hub(void) {
  fail_child_at_dev0_unsent();
  now_ms = CFG_TUH_CONTROL_TIMEOUT_MS - 1;
  (void) tuh_task_ext(0, false);
  assert_port_disable_sent(2);

  now_ms = CFG_TUH_CONTROL_TIMEOUT_MS;
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(2, setup_count);
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_bus.hub_addr);
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// sustained control traffic keeps the control slot busy: the refused port disable is still given up on once refused for
// a control transfer timeout, and the hub polled again
void test_hub_port_disable_refused_given_up_under_sustained_traffic(void) {
  fail_child_at_dev0_unsent();
  setup_send_fails = false;
  chained_xfer_cb(NULL);

  for (now_ms = 1; now_ms < CFG_TUH_CONTROL_TIMEOUT_MS; now_ms += 100) {
    control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
    (void) tuh_task_ext(0, false);
    TEST_ASSERT_EQUAL(HUB_ADDR, _usbh_data.failed_dev0_bus.hub_addr);
    TEST_ASSERT_FALSE(hub_status_polled());
  }

  now_ms = CFG_TUH_CONTROL_TIMEOUT_MS;
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_bus.hub_addr);
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest); // no port disable resent
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a refused resend has no event to wake an RTOS task blocked in tuh_task(): it waits only until the next resend is due
void test_hub_port_disable_refused_resend_bounds_task_wait(void) {
  fail_child_at_dev0_unsent();
  (void) tuh_task_ext(UINT32_MAX, false);
  assert_port_disable_sent(2);
  TEST_ASSERT_EQUAL(1, _usbh_data.failed_dev0_unsent);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  TEST_ASSERT_EQUAL(USBH_ENUM_PORT_DISABLE_RESEND_MS, queue_wait_ms);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a busy control slot delays the refused port disable's resend, not its give-up: an RTOS task blocked in tuh_task()
// wakes at the refusal deadline, not at the later watchdog of a transfer that never completes
void test_hub_port_disable_refused_busy_slot_bounds_task_wait(void) {
  fail_child_at_dev0_unsent();
  setup_send_fails = false;
  now_ms           = CFG_TUH_CONTROL_TIMEOUT_MS / 2;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));

  // osal_none's tuh_task() runs only with work ready: a due deferred call, which queues no event, stands in for a wake
  TEST_ASSERT_TRUE(usbh_defer_func_ms_async(0, noop_defer, 0));
  now_ms++;
  (void) tuh_task_ext(UINT32_MAX, false);
  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  TEST_ASSERT_EQUAL(1, _usbh_data.failed_dev0_unsent);
  TEST_ASSERT_EQUAL(_usbh_data.failed_dev0_refused_until_ms - now_ms, queue_wait_ms);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a port disable queued behind a busy control slot is sent next, even while another driver's transfers chain from each
// other's completion callbacks: the hold on the next attach ends
void test_hub_port_disable_queued_sent_under_chained_traffic(void) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  chained_xfer_cb(NULL);
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));
  TEST_ASSERT_EQUAL(1, setup_count); // the chained GET_STATUS only, the port disable waits in the queue
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  assert_port_disable_sent(2);
  assert_next_child_held();

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  run_deferred_attach();
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the pending queue is full when a chained transfer completes: the chain's next transfer still queues, in the entry the
// queue's head left for the slot, and does not overtake the queued port disable
void test_hub_port_disable_queued_sent_with_full_queue_under_chained_traffic(void) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  chained_until_refused_cb(NULL);
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));
  while (hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0)) {}
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());

  uint8_t completions = 0;
  while (!port_disable_last_sent() && completions < 8) {
    control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
    (void) tuh_task_ext(0, false);
    completions++;
  }
  TEST_ASSERT_EQUAL(1, completions);
  TEST_ASSERT_EQUAL(0, chain_refused);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());
  assert_next_child_held();

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a completion callback submitting two requests while the pending queue is full: the queue's head is already in the
// slot, unsent, so the first takes the entry it left and the second is refused, the queue being full again
static bool submit_twice_results[2];

static void submit_twice_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  submit_twice_results[0] = hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0);
  submit_twice_results[1] = hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0);
}

void test_control_xfer_full_queue_idle_slot_refused(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, submit_twice_cb, 0));
  while (hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0)) {}
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());

  setup_count = 0;
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(submit_twice_results[0]);
  TEST_ASSERT_FALSE(submit_twice_results[1]);
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());

  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// what a completion callback sees of the slot and the queue, and the order the callbacks ran in (each request's wIndex)
static uint8_t  seen_stage;
static uint16_t seen_pending;
static uint8_t  seen_setups;
static uint8_t  cb_order[CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 2];
static xfer_result_t cb_result;

static void record_cb(tuh_xfer_t *xfer) {
  seen_stage   = _usbh_data.ctrl_xfer_info.stage;
  seen_pending = control_xfer_pending_count();
  seen_setups  = setup_count;
  cb_result    = xfer->result;
  if (cb_count < TU_ARRAY_SIZE(cb_order)) {
    cb_order[cb_count] = (uint8_t) tu_le16toh(xfer->setup->wIndex);
  }
  cb_count++;
}

// the request in the slot, sent, then one queued behind it
static void submit_sent_and_queued(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, record_cb, 0));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 1, chain_buf, record_cb, 0));
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  setup_count = 0;
}

// a completion hands the slot to the queue's head before its callback, sending nothing: the callback, or another task,
// finds the slot taken and cannot overtake the queued request
void test_control_xfer_completion_loads_head_before_callback(void) {
  submit_sent_and_queued();
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, cb_count);
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, seen_stage);
  TEST_ASSERT_EQUAL(0, seen_pending);
  TEST_ASSERT_EQUAL(0, seen_setups);
  TEST_ASSERT_EQUAL(1, tu_le16toh(_usbh_epbuf.request.wIndex));

  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(1, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a late HCD event of the finished request, same device, does not drive the loaded one, which was never sent
void test_control_xfer_loaded_drops_late_hcd_event(void) {
  submit_sent_and_queued();
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(usbh_control_xfer_cb(HUB_ADDR, 0x00, XFER_RESULT_SUCCESS, 0));
  TEST_ASSERT_TRUE(usbh_control_xfer_cb(HUB_ADDR, 0x00, XFER_RESULT_FAILED, 0));
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(1, cb_count);
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a loaded request is not timed out: its deadline starts when it is sent
void test_control_xfer_loaded_deadline_starts_at_send(void) {
  submit_sent_and_queued();
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  now_ms += 2 * CFG_TUH_CONTROL_TIMEOUT_MS;
  control_xfer_timeout_expired();
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(1, cb_count);

  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(1, cb_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(now_ms + CFG_TUH_CONTROL_TIMEOUT_MS, _usbh_data.ctrl_xfer_info.timeout_at_ms);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// aborting a loaded request fails it unsent and leaves the slot to the usbh task, which sends the next queued one
void test_control_xfer_abort_loaded(void) {
  submit_sent_and_queued();
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 2, chain_buf, record_cb, 0));
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(HUB_ADDR, 0));
  TEST_ASSERT_EQUAL(2, cb_count);
  TEST_ASSERT_EQUAL(1, cb_order[1]);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, cb_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, seen_stage);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, setup_count);

  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(2, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// removing the device fails its loaded request, then its queued one, in submit order, and loads nothing meanwhile
void test_control_xfer_cancel_device_fails_loaded_then_queued(void) {
  submit_sent_and_queued();
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 2, chain_buf, record_cb, 0));
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);

  control_xfer_cancel_device(HUB_ADDR);
  TEST_ASSERT_EQUAL(3, cb_count);
  TEST_ASSERT_EQUAL(1, cb_order[1]);
  TEST_ASSERT_EQUAL(2, cb_order[2]);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, cb_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, seen_stage);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a blocking request waits for room in a full queue, then behind the queued requests, rather than claim the slot ahead
// of them. OS_NONE: the blocking call drives the usbh task itself, the hub answering each request sent
void test_control_xfer_sync_queues_behind_full_queue(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, record_cb, 0));
  for (uint8_t port = 1; port <= CFG_TUH_CONTROL_PENDING_QUEUE_SZ; port++) {
    TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, port, chain_buf, record_cb, 0));
  }
  TEST_ASSERT_FALSE(hub_port_get_status(HUB_ADDR, 9, chain_buf, record_cb, 0));
  hub_stalls = true;
  hcd_event_xfer_complete(HUB_ADDR, 0x00, 0, XFER_RESULT_STALLED, false); // the request in the slot

  const uint8_t sync_port = CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, sync_port, chain_buf, NULL, 0));
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, cb_count);
  for (uint8_t i = 0; i <= CFG_TUH_CONTROL_PENDING_QUEUE_SZ; i++) {
    TEST_ASSERT_EQUAL(i, cb_order[i]);
  }
  TEST_ASSERT_EQUAL(sync_port, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// each callback chains another request while chain_left lasts, as a driver walking a sequence of requests

static void record_and_chain_cb(tuh_xfer_t *xfer) {
  record_cb(xfer);
  if (chain_left > 0) {
    chain_left--;
    TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 7, chain_buf, record_and_chain_cb, 0));
  }
}

// a blocking request is sent in its turn while chained traffic keeps the queue busy, not once the chain ends
void test_control_xfer_sync_not_starved_by_chained_traffic(void) {
  chain_left = 4;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, record_and_chain_cb, 0));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 1, chain_buf, record_and_chain_cb, 0));
  hub_stalls = true;
  hcd_event_xfer_complete(HUB_ADDR, 0x00, 0, XFER_RESULT_STALLED, false); // the request in the slot

  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 5, chain_buf, NULL, 0));
  TEST_ASSERT_EQUAL(0, sent_windex[0]);
  TEST_ASSERT_EQUAL(1, sent_windex[1]);
  TEST_ASSERT_EQUAL(5, sent_windex[2]); // ahead of the requests chained meanwhile
  TEST_ASSERT_EQUAL(7, sent_windex[3]);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// requests refused at dispatch fail in turn, and a retry from such a failure's callback is answered at once: the usbh
// task reaches its event queue (e.g. dwc2 refuses until the queued remove event is processed) rather than cycle
// resubmitted requests through the queue
void test_refused_dispatch_retries_leave_task(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, retry_on_failure_cb, 0));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, retry_on_failure_cb, 0));
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count());
  usbh_defer_func(count_func_call, NULL, false);

  setup_send_fails = true;
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(2, retry_cb_count);
  TEST_ASSERT_EQUAL(1, func_call_count);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);

  setup_send_fails = false;
  setup_count      = 0;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a port disable refused at dispatch never reached the hub: it spends no attempt, is resent by the usbh task, and the
// next child stays held until the hub disabled the port
void test_hub_port_disable_refused_at_dispatch_spends_no_attempt(void) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count()); // the port disable, then another request

  setup_send_fails = true;
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_attempt);
  TEST_ASSERT_EQUAL(1, _usbh_data.failed_dev0_unsent);
  TEST_ASSERT_EQUAL(HUB_ADDR, _usbh_data.failed_dev0_bus.hub_addr);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_FALSE(hub_status_polled());

  setup_send_fails = false;
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_TRUE(port_disable_last_sent());
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_unsent);
  assert_next_child_held();

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  run_deferred_attach();
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the callback of a request refused at dispatch waits on blocking requests, running the usbh task: the queued port
// disable it sends there reaches the hub, so each refusal spends an attempt and the port is given up on
void test_hub_port_disable_in_refused_callback_sync_wait_spends_attempts(void) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, two_sync_xfers_on_failure_cb, 0));
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count()); // the refused request, then the port disable

  setup_send_fails = true;
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, retry_cb_count);
  TEST_ASSERT_EQUAL(USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX, port_disable_stalled);
  TEST_ASSERT_EQUAL(USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX + 2, hub_stall_count); // both blocking requests sent
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_bus.hub_addr); // given up
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_unsent);
  TEST_ASSERT_FALSE(_usbh_data.ctrl_dispatch_refused);
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the hub was unplugged (and closed) while its child debounced: the child fails with no request to the gone hub and no
// assert
void test_hub_removed_child_fails_without_request(void) {
  usbh_device_t *hub = get_device(HUB_ADDR);
  hub->connected     = 0;
  hub->configured    = 0;
  hub->mounted       = 0;
  hub_close(HUB_ADDR);

  enum_delay_async(ENUM_AFTER_DEBOUNCING_DELAY);

  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// a failed child left enabled at its address answers alongside the next child given that address: its port is disabled,
// and the address held until it is
void test_hub_addressed_child_failure_disables_port(void) {
  fail_addressed_child();

  assert_port_disabled();
  TEST_ASSERT_FALSE(child_addr_free());
  TEST_ASSERT_FALSE(tuh_connected(CHILD_ADDR));

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(child_addr_free());
  TEST_ASSERT_TRUE(hub_status_polled());
}

// a driver binding the vendor interface of the child's configuration, numbered beyond itf2drv: the binding is refused
static uint16_t vendor_open(uint8_t rhport, uint8_t daddr, const tusb_desc_interface_t *desc_itf, uint16_t max_len) {
  (void) rhport;
  (void) daddr;
  (void) max_len;
  return desc_itf->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC ? sizeof(tusb_desc_interface_t) : 0;
}

static void vendor_close(uint8_t daddr) {
  (void) daddr;
}

static const usbh_class_driver_t vendor_driver = {
  .name  = "VENDOR",
  .open  = vendor_open,
  .close = vendor_close,
};

// the child, configured, fails to bind its class drivers
static void bind_fail_addressed_child(void) {
  static const uint8_t desc_cfg[] = {
    9, TUSB_DESC_CONFIGURATION, U16_TO_U8S_LE(9 + 9), 1, 1, 0, 0x80, 50,
    9, TUSB_DESC_INTERFACE, CFG_TUH_INTERFACE_MAX, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  };
  _app_driver       = &vendor_driver;
  _app_driver_count = 1;
  address_child();
  memcpy(_usbh_epbuf.ctrl, desc_cfg, sizeof(desc_cfg));

  tuh_xfer_t xfer = {.daddr = CHILD_ADDR, .result = XFER_RESULT_SUCCESS, .user_data = ENUM_CONFIG_DRIVER};
  process_enumeration(&xfer);
}

// the hub reports a status change on port, as usbh delivers its interrupt transfer
static void hub_poll_reports_port(uint8_t port) {
  get_hub_itf(HUB_ADDR)->bNbrPorts          = HUB_PORT + 1;
  get_hub_epbuf(HUB_ADDR)->status_change[0] = (uint8_t) TU_BIT(port);
  get_device(HUB_ADDR)->ep_status[tu_edpt_number(HUB_EP_IN)][tu_edpt_dir(HUB_EP_IN)] = 0;
  TEST_ASSERT_TRUE(hub_xfer_cb(HUB_ADDR, HUB_EP_IN, XFER_RESULT_SUCCESS, 1));
}

// the child's drivers failed to bind: the hub stays unpolled until its port is disabled, then resumes once, so a
// sibling's port change starts a single status sequence, not a second one into the same ctrl_buf
void test_hub_addressed_child_bind_failure_resumes_poll_once(void) {
  bind_fail_addressed_child();
  assert_port_disabled();
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->mounted);

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());

  hub_poll_reports_port(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(2, setup_count);
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);
  TEST_ASSERT_EQUAL(HUB_PORT + 1, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_FALSE(hub_status_polled()); // the sequence resumes it once done
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// SET_CONFIGURATION aborted while loaded behind another request, never sent: the child is neither configured nor
// mounted, and fails as on any other failed request, its port disabled
void test_hub_addressed_child_set_config_aborted_unsent_fails(void) {
  address_child();
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  TEST_ASSERT_TRUE(tuh_configuration_set(CHILD_ADDR, 1, process_enumeration, ENUM_CONFIG_DRIVER));
  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.ctrl_xfer_info.daddr);
  setup_count = 0;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(CHILD_ADDR, 0));
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->configured);
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->mounted);
  assert_port_disabled(); // the only request sent, no SET_CONFIGURATION
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the hub did not disable the failed child's port: the next child on another port is not given its address, which is
// freed once the hub reports the failed child unplugged
void test_hub_addressed_child_port_not_disabled_keeps_address(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_addressed_child();
    assert_port_disabled();

    control_xfer_complete(HUB_ADDR, results[i]);
    TEST_ASSERT_TRUE(hub_status_polled());
    TEST_ASSERT_FALSE(child_addr_free());

    second_child_set_address(HUB_PORT + 1);
    TEST_ASSERT_EQUAL(1, setup_count);
    TEST_ASSERT_EQUAL(HUB_ADDR, last_setup_daddr); // no SET_ADDRESS, the second child's port is disabled
    TEST_ASSERT_EQUAL(HUB_REQUEST_CLEAR_FEATURE, last_setup.bRequest);
    TEST_ASSERT_EQUAL(HUB_PORT + 1, tu_le16toh(last_setup.wIndex));
    tu_memclr(&_usbh_data.ctrl_xfer_info, sizeof(_usbh_data.ctrl_xfer_info));

    remove_device_tree(RHPORT, HUB_ADDR, HUB_PORT);
    TEST_ASSERT_TRUE(child_addr_free());
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the port disable cannot be sent: the hub is polled right away, and the failed child keeps its address
void test_hub_addressed_child_port_disable_not_sent_keeps_address(void) {
  setup_send_fails = true;
  fail_addressed_child();

  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(HUB_FEATURE_PORT_ENABLE, tu_le16toh(last_setup.wValue));
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_FALSE(child_addr_free());
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the hub was removed: its failed child is gone with it, so nothing is sent and the address is free
void test_hub_removed_addressed_child_frees_address(void) {
  get_device(HUB_ADDR)->connected = 0;
  fail_addressed_child();

  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_TRUE(child_addr_free());
}

// a child that failed at address 0 answers there until its port is disabled: the next child is not reset into address 0
// until the hub disabled the port
void test_hub_child_port_disable_holds_next_attach(void) {
  fail_child_at_dev0();
  assert_next_child_held();

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  run_deferred_attach();
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the hub never disables the port: after USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX attempts it is polled again and the next
// child released, rather than every later attach held and the hub left unserviced until the failed child is unplugged
void test_hub_child_port_not_disabled_releases_next_attach(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED, XFER_RESULT_TIMEOUT};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_child_at_dev0();
    for (uint8_t attempt = 2; attempt <= USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX; attempt++) {
      control_xfer_complete(HUB_ADDR, results[i]);
      assert_port_disable_sent(attempt);
    }
    assert_next_child_held();

    control_xfer_complete(HUB_ADDR, results[i]);
    TEST_ASSERT_EQUAL(USBH_ENUM_PORT_DISABLE_ATTEMPT_MAX, setup_count);
    TEST_ASSERT_TRUE(hub_status_polled());
    run_deferred_attach();
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// address 0 is per bus: the port disable on RHPORT does not hold a device attached to another root port
void test_hub_child_port_disable_holds_only_its_rhport(void) {
  fail_child_at_dev0();

  hcd_event_t attach = {
    .rhport = RHPORT + 1, .event_id = HCD_EVENT_DEVICE_ATTACH, .connection = {.hub_addr = 0, .hub_port = 0}
  };
  TEST_ASSERT_TRUE(usbh_process_event(&attach, false));
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(RHPORT + 1, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_TRUE(osal_queue_empty(_usbh_daq));
}

// a hub child on another root port could fail at address 0 too, and there is one hold: it waits for the hold to end
void test_hub_child_port_disable_holds_hub_child_on_other_rhport(void) {
  fail_child_at_dev0_unsent();
  setup_send_fails = false;
  second_hub_child_attached();
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));
  TEST_ASSERT_EQUAL(HUB_ADDR, _usbh_data.failed_dev0_bus.hub_addr);

  (void) tuh_task_ext(0, false);
  assert_port_disable_sent(2);
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  hcd_event_t event;
  TEST_ASSERT_TRUE(osal_queue_receive(_usbh_daq, &event, 0));
  TEST_ASSERT_TRUE(usbh_process_event(&event, false));
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(RHPORT + 1, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_EQUAL(HUB2_ADDR, _usbh_data.dev0_bus.hub_addr);
}

// the port disable cannot be sent: the next child stays held while the usbh task sends it again
void test_hub_child_port_disable_not_sent_holds_next_attach(void) {
  fail_child_at_dev0_unsent();
  setup_send_fails = false;
  child_attached(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));

  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  assert_port_disable_sent(2);
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  control_xfer_complete(HUB_ADDR, XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());
  run_deferred_attach();
}

// the hub is removed while the port disable waits to be resent: nothing is sent to it, and the hold ends
void test_hub_removed_with_port_disable_unsent_releases_hold(void) {
  fail_child_at_dev0_unsent();
  setup_send_fails = false;

  remove_device_tree(RHPORT, 0, 0);
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(0, _usbh_data.failed_dev0_bus.hub_addr);
  TEST_ASSERT_FALSE(tuh_task_event_ready());
}

// the hub is removed while the port disable is in flight: the request fails with it, which releases the next child
void test_hub_removed_with_port_disable_in_flight_releases_next_attach(void) {
  fail_child_at_dev0();
  assert_next_child_held();

  remove_device_tree(RHPORT, 0, 0);
  TEST_ASSERT_FALSE(tuh_connected(HUB_ADDR));
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the port is disabled: the next child enumerates right away
void test_hub_child_port_disabled_next_attach_enumerates(void) {
  fail_child_port_disable(XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());

  assert_next_child_enumerates();
}

// should the failed child's teardown start the next child's enumeration on another port (defensive, see
// in_flight_cb_attaches_next_child()): the port disabled and the address held are still the failed child's
void test_hub_addressed_child_teardown_attach_keeps_its_port(void) {
  usbh_ctrl_xfer_info_t *ctrl_info = &_usbh_data.ctrl_xfer_info;
  ctrl_info->daddr       = CHILD_ADDR;
  ctrl_info->stage       = CONTROL_STAGE_DATA;
  ctrl_info->complete_cb = in_flight_cb_attaches_next_child;
  fail_addressed_child();

  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(HUB_PORT + 1, _usbh_data.dev0_bus.hub_port);
  TEST_ASSERT_EQUAL(HUB_ADDR, last_setup_daddr);
  TEST_ASSERT_EQUAL(HUB_FEATURE_PORT_ENABLE, tu_le16toh(last_setup.wValue));
  TEST_ASSERT_EQUAL(HUB_PORT, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(HUB_PORT, get_device(CHILD_ADDR)->bus_info.hub_port);
  TEST_ASSERT_FALSE(child_addr_free());
}
