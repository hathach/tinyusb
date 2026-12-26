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

// count the closes of address 0 and of the child's address 1, and the HCD transfers usbh starts, the hub's status poll
// among them
static uint8_t dev0_close_count;
static uint8_t child_close_count;
static uint8_t edpt_xfer_count;
void hcd_device_close_counted(uint8_t rhport, uint8_t daddr) {
  (void) rhport;
  if (daddr == 0) {
    dev0_close_count++;
  } else if (daddr == 1) {
    child_close_count++;
  }
}
#define hcd_device_close hcd_device_close_counted

bool hcd_edpt_xfer_counted(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t *buffer, uint16_t buflen) {
  (void) rhport;
  (void) daddr;
  (void) ep_addr;
  (void) buffer;
  (void) buflen;
  edpt_xfer_count++;
  return true;
}
#define hcd_edpt_xfer hcd_edpt_xfer_counted

// Include the production implementation to drive process_enumeration() directly.
#include "host/usbh.c"
#include "host/hub.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("usbh_test_hcd_stubs.c")
TEST_SOURCE_FILE("usbh_remove_tree_callbacks.c") // a hcd_deinit() that succeeds, for tuh_deinit()

enum {
  RHPORT    = 0,
  HUB_ADDR  = CFG_TUH_DEVICE_MAX + 1,
  HUB_PORT  = 1,
  HUB_EP_IN = 0x81,
  HUB2_ADDR = HUB_ADDR + 1, // a second hub, on another root port
};

static uint8_t                setup_count;
static uint8_t                last_setup_daddr;
static tusb_control_request_t last_setup;
static bool                   setup_send_fails;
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

// observers usbh_remove_tree_callbacks.c calls
void remove_tree_umount_observer(uint8_t daddr) {
  (void) daddr;
}

void remove_tree_hcd_deinit_observer(void) {}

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

static bool hub_status_polled(void) {
  return usbh_edpt_busy(HUB_ADDR, HUB_EP_IN);
}

// Leave a port status in the hub's ctrl_buf as an earlier GET_STATUS would, then free the control slot
static void stage_port_status_speed(bool connected, bool reset_changed, bool high_speed) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, HUB_PORT, NULL, noop_cb, 0));
  control_xfer_start_next();
  hub_port_status_response_t *status = (hub_port_status_response_t *) _usbh_data.ctrl_xfer_info.data.buffer;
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

// a failed child left in the Default state would answer address 0 with the next child: its port disable is the only
// request sent (no PORT_RESET on a failure), its enumeration left open, holding every attach, until the stage ends
static void assert_dev0_port_disable_sent(void) {
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(1, _usbh_data.enum_xfer_retry);
  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  assert_port_disable_sent(1);
}

// the port disable waits for its retry delay, armed just now; the enumeration stays open
static void assert_port_disable_retry_armed(void) {
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_TRUE(_usbh_data.call_after.func == enum_delay_async);
  TEST_ASSERT_EQUAL(ENUM_AFTER_PORT_DISABLE_RETRY_DELAY, _usbh_data.call_after.arg);
  TEST_ASSERT_EQUAL(now_ms + ENUM_XFER_RETRY_DELAY_MS + 1, _usbh_data.call_after.at_ms);
  TEST_ASSERT_FALSE(hub_status_polled());
}

// the usbh task runs as the retry delay runs out, and not a millisecond before
static void run_port_disable_retry(void) {
  assert_port_disable_retry_armed();
  const uint8_t sent = setup_count;
  now_ms += ENUM_XFER_RETRY_DELAY_MS;
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(sent, setup_count);
  TEST_ASSERT_TRUE(_usbh_data.call_after.func == enum_delay_async);

  now_ms++;
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
}

// the stage ended at once: the failed child's enumeration is closed, the hub polled again, no retry left armed
static void assert_dev0_stage_ended(void) {
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  TEST_ASSERT_TRUE(hub_status_polled());
}

// the hub's GET_STATUS reply for the port being enumerated completes with actual_len bytes; the request it leads to
// starts on the usbh task's next pass
static void complete_port_status(uintptr_t state, uint32_t actual_len) {
  tuh_xfer_t xfer = {
    .daddr      = 0,
    .ep_addr    = 0,
    .result     = XFER_RESULT_SUCCESS,
    .actual_len = actual_len,
    .user_data  = state,
  };
  process_enumeration(&xfer);
  control_xfer_start_next();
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

// the child enumerating at CHILD_ADDR fails a request with every retry spent
static void fail_enumerating_child(void) {
  _usbh_data.enum_attempt      = CFG_TUH_ENUM_ATTEMPT_MAX - 1;
  _usbh_data.enum_xfer_retry   = ENUM_XFER_ATTEMPT_MAX - 1;

  tuh_xfer_t xfer = {
    .daddr = CHILD_ADDR, .result = XFER_RESULT_FAILED, .user_data = enum_user_data(ENUM_GET_STRING_LANGUAGE_ID_LEN)
  };
  process_enumeration(&xfer);
  control_xfer_start_next();
}

// the child on HUB_PORT took CHILD_ADDR, then failed a request with every retry spent
static void fail_addressed_child(void) {
  address_child();
  fail_enumerating_child();
}

static bool child_addr_free(void) {
  return enum_get_new_address(false) == CHILD_ADDR;
}

// a failed addressed child left enabled answers with the next child given its address: closed and cleared, its address
// held, its port disable the only request sent, its enumeration left open at address 0, holding every attach
static void assert_child_port_disable_sent(void) {
  TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.enum_failed_child_daddr);
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->addressed);
  TEST_ASSERT_FALSE(tuh_connected(CHILD_ADDR));
  TEST_ASSERT_FALSE(child_addr_free());
  assert_dev0_port_disable_sent();
}

// the failed child's address is free again, no cleanup holds it
static void assert_child_addr_freed(void) {
  TEST_ASSERT_EQUAL(0, _usbh_data.enum_failed_child_daddr);
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->connected);
  TEST_ASSERT_TRUE(child_addr_free());
}

// the stage ended without the port disabled: the failed child's address stays out of use until it is removed
static void assert_child_addr_kept(void) {
  TEST_ASSERT_EQUAL(0, _usbh_data.enum_failed_child_daddr);
  TEST_ASSERT_TRUE(get_device(CHILD_ADDR)->connected);
  TEST_ASSERT_FALSE(tuh_connected(CHILD_ADDR));
  TEST_ASSERT_FALSE(child_addr_free());
}

// the hub reports a child connected on hub_port, as hub.c posts it
static void child_attached(uint8_t hub_port) {
  hcd_event_t attach = {
    .rhport = RHPORT, .event_id = HCD_EVENT_DEVICE_ATTACH, .connection = {.hub_addr = HUB_ADDR, .hub_port = hub_port}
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

// the child on HUB_PORT, highspeed on a fullspeed hub, fails at address 0 right after queue_first(NULL) ran: what it
// submits is queued ahead of the port disable, its first request started by the usbh task's next pass
static void child_fails_at_dev0_after(tuh_xfer_cb_t queue_first) {
  get_device(HUB_ADDR)->bus_info.speed = TUSB_SPEED_FULL;
  stage_port_status_speed(true, false, true);
  if (queue_first != NULL) {
    queue_first(NULL);
  }
  complete_port_status(ENUM_HUB_CLEAR_RESET_COMPLETE, sizeof(hub_port_status_response_t));
}

static void refuse_sends(tuh_xfer_t *xfer) {
  (void) xfer;
  setup_send_fails = true;
}

static void hold_control_slot(tuh_xfer_t *xfer) {
  (void) xfer;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
}

// the child on HUB_PORT failed at address 0: its port disable is in flight
static void fail_child_at_dev0(void) {
  child_fails_at_dev0_after(NULL);
  assert_dev0_port_disable_sent();
}

// the child on HUB_PORT failed at address 0 and the HCD refused its port disable, which fails it: it is sent again after
// the retry delay
static void fail_child_at_dev0_refused(void) {
  child_fails_at_dev0_after(refuse_sends);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  assert_port_disable_sent(1);
  assert_port_disable_retry_armed();
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the child on HUB_PORT failed at address 0 while another request to the hub held the control slot: its port disable
// waits in the pending queue
static void fail_child_at_dev0_queued(void) {
  child_fails_at_dev0_after(hold_control_slot);
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(1, setup_count); // the GET_STATUS only
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);
}

// the child on HUB_PORT failed at address 0 and the hub answered the port disable with result
static void fail_child_port_disable(xfer_result_t result) {
  fail_child_at_dev0();
  control_xfer_complete(result);
}

// the attach on rhport:hub_addr:hub_port enumerates, none left held
static void assert_attach_ran(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port) {
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(rhport, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_EQUAL(hub_addr, _usbh_data.dev0_bus.hub_addr);
  TEST_ASSERT_EQUAL(hub_port, _usbh_data.dev0_bus.hub_port);
  TEST_ASSERT_TRUE(osal_queue_empty(_usbh_daq));
}

// while the failed child's port disable is pending the next child, attached on HUB_PORT + 1, is held. No hub is polled
// for it: that would report more attaches than the deferred queue holds, and race the held child's port reset
static void assert_next_child_held(void) {
  child_attached(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(HUB_PORT, _usbh_data.dev0_bus.hub_port);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  TEST_ASSERT_FALSE(hub_status_polled());
}

// the next child attached on HUB_PORT + 1 enumerates right away
static void assert_next_child_enumerates(void) {
  child_attached(HUB_PORT + 1);
  assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1);
}

// the held attach runs as tuh_task() would run it
static void run_deferred_attach(void) {
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  hcd_event_t event;
  TEST_ASSERT_TRUE(osal_queue_receive(_usbh_daq, &event, 0));
  TEST_ASSERT_TRUE(usbh_process_event(&event, false));
  assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1);
}

// a device attached straight to RHPORT + 1, its own bus: held all the same while the stage runs
static void other_rhport_attached_held(void) {
  hcd_event_t attach = {
    .rhport = RHPORT + 1, .event_id = HCD_EVENT_DEVICE_ATTACH, .connection = {.hub_addr = 0, .hub_port = 0}
  };
  TEST_ASSERT_TRUE(usbh_process_event(&attach, false));
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(RHPORT, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));
}

// the hub reports rhport:hub_addr:hub_port unplugged; hub_addr 0 is the whole root port
static void port_removed(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port) {
  hcd_event_t remove = {
    .rhport = rhport, .event_id = HCD_EVENT_DEVICE_REMOVE, .connection = {.hub_addr = hub_addr, .hub_port = hub_port}
  };
  TEST_ASSERT_TRUE(usbh_process_event(&remove, false));
}

// the hub, behind a parent hub, is unplugged: the parent reports its port, which leaves the failed child to the stage
enum {
  PARENT_HUB_ADDR = HUB2_ADDR,
  PARENT_HUB_PORT = 2,
};

static void hub_unplugged(void) {
  usbh_device_t *hub     = get_device(HUB_ADDR);
  hub->bus_info.hub_addr = PARENT_HUB_ADDR; // the parent itself is not enumerated here, only named
  hub->bus_info.hub_port = PARENT_HUB_PORT;

  port_removed(RHPORT, PARENT_HUB_ADDR, PARENT_HUB_PORT);
  TEST_ASSERT_FALSE(tuh_connected(HUB_ADDR));
}

// the hub's removal cancelled or found the port disable pending: no finish from its cancel callback, the retry timer
// gives up from the usbh task. Nothing more is sent, the gone hub is not polled, dev0 is closed and the attach held on
// RHPORT + 1 enumerates
static void assert_hub_removal_ends_stage(uint8_t sent) {
  assert_port_disable_retry_armed();
  TEST_ASSERT_EQUAL(sent, setup_count);

  run_port_disable_retry();
  TEST_ASSERT_EQUAL(sent, setup_count);
  TEST_ASSERT_FALSE(hub_status_polled());
  assert_attach_ran(RHPORT + 1, 0, 0);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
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
static uint8_t retry_cb_count_at_func_call;

static void count_func_call(void *param) {
  (void) param;
  func_call_count++;
  retry_cb_count_at_func_call = retry_cb_count;
}

// a request to the failed child still in flight when it fails: its cancel callback, run by the child's close, attaches
// the next child. Production cannot, usbh_task_run() skips while ctrl_cancelling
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
    .daddr = 0, .result = XFER_RESULT_SUCCESS, .actual_len = sizeof(desc_dev8),
    .user_data = enum_user_data(ENUM_SET_ADDR)
  };
  process_enumeration(&xfer);
  control_xfer_start_next();
}

// what the failed child's cleanup ran, in order
enum {
  EV_CHILD_XFER = 1, // a control transfer to the child completed
  EV_DRV_A_CLOSE,
  EV_DRV_B_CLOSE,
};
static uint8_t event_log[8];
static uint8_t event_count;

static void log_event(uint8_t event) {
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(event_log), event_count);
  event_log[event_count++] = event;
}

static void log_child_xfer_cb(tuh_xfer_t *xfer) {
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, xfer->result);
  log_event(EV_CHILD_XFER);
}

// two class drivers, each opening the vendor interfaces of its subclass (1 or 2): their closes of the child are counted
// and logged
static uint8_t drv_close_count[2];

static uint16_t drv_open(uint8_t subclass, const tusb_desc_interface_t *desc_itf) {
  return (desc_itf->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC && desc_itf->bInterfaceSubClass == subclass)
           ? sizeof(tusb_desc_interface_t) : 0;
}

static void drv_close(uint8_t drv, uint8_t daddr) {
  if (daddr != CHILD_ADDR) {
    return;
  }
  drv_close_count[drv]++;
  log_event((uint8_t) (EV_DRV_A_CLOSE + drv));
}

static uint16_t drv_a_open(uint8_t rhport, uint8_t daddr, const tusb_desc_interface_t *desc_itf, uint16_t max_len) {
  (void) rhport;
  (void) daddr;
  (void) max_len;
  return drv_open(1, desc_itf);
}

static uint16_t drv_b_open(uint8_t rhport, uint8_t daddr, const tusb_desc_interface_t *desc_itf, uint16_t max_len) {
  (void) rhport;
  (void) daddr;
  (void) max_len;
  return drv_open(2, desc_itf);
}

static void drv_a_close(uint8_t daddr) {
  drv_close(0, daddr);
}

static void drv_b_close(uint8_t daddr) {
  drv_close(1, daddr);
}

static const usbh_class_driver_t two_drivers[] = {
  {.name = "A", .open = drv_a_open, .close = drv_a_close},
  {.name = "B", .open = drv_b_open, .close = drv_b_close},
};

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
void setUp(void) {
  TEST_ASSERT_EQUAL(0, breakpoint_count); // a test calling setUp() per case: the case before it hit none
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8; // no EP0 abort recorded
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
  last_setup_daddr = 0;
  tu_memclr(&last_setup, sizeof(last_setup));
  setup_send_fails = false;
  breakpoint_count = 0;
  queue_wait_ms    = 0;
  now_ms           = 0;
  chain_refused    = 0;
  retry_cb_count   = 0;
  func_call_count  = 0;
  retry_cb_count_at_func_call = 0;
  hub_stalls           = false;
  hub_stall_count      = 0;
  port_disable_stalled = 0;
  dev0_close_count     = 0;
  child_close_count    = 0;
  edpt_xfer_count      = 0;
  event_count          = 0;
  tu_memclr(drv_close_count, sizeof(drv_close_count));
}

void tearDown(void) {
  _usbh_controller_id = TUSB_INDEX_INVALID_8;
  const uint8_t hits = breakpoint_count;
  breakpoint_count   = 0; // a failure here must not fail the next test's setUp() too
  TEST_ASSERT_EQUAL(0, hits);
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

    assert_dev0_port_disable_sent();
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

      assert_dev0_port_disable_sent();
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

  assert_dev0_port_disable_sent();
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
  for (uint8_t daddr = 1; daddr <= CFG_TUH_DEVICE_MAX; daddr++) {
    get_device(daddr)->connected = 1;
  }
  second_child_set_address(HUB_PORT);

  assert_dev0_port_disable_sent();
}

// the port disabled on the first try: the failed child's enumeration closes and the hub status poll resumes
void test_hub_port_disabled_rearms_status_poll(void) {
  fail_child_port_disable(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  TEST_ASSERT_EQUAL(1, setup_count);
}

// the hub did not disable the port, so the failed child still answers address 0: the disable is sent again once the
// retry delay ran out, the hub left unpolled and the next child held meanwhile, until the hub disables the port
void test_hub_port_not_disabled_resends_after_delay(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_child_port_disable(results[i]);
    assert_port_disable_sent(1);
    assert_next_child_held();

    run_port_disable_retry();
    assert_port_disable_sent(2);
    TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
    TEST_ASSERT_NULL(_usbh_data.call_after.func);

    control_xfer_complete(XFER_RESULT_SUCCESS);
    assert_dev0_stage_ended();
    run_deferred_attach();
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// two STALLs, then the third and last request disables the port
void test_hub_port_disabled_on_last_attempt(void) {
  fail_child_at_dev0();
  assert_next_child_held();
  for (uint8_t sent = 1; sent < ENUM_XFER_ATTEMPT_MAX; sent++) {
    control_xfer_complete(XFER_RESULT_STALLED);
    run_port_disable_retry();
    assert_port_disable_sent(sent + 1);
  }
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, _usbh_data.enum_xfer_retry);

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
  run_deferred_attach();
}

// a timeout or an abort ended the request without the hub's answer: the stage ends at once, nothing is resent
void test_hub_port_disable_timeout_or_abort_ends_stage(void) {
  const xfer_result_t results[] = {XFER_RESULT_TIMEOUT, XFER_RESULT_ABORTED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_child_at_dev0();
    assert_next_child_held();

    control_xfer_complete(results[i]);
    assert_dev0_stage_ended();
    TEST_ASSERT_EQUAL(1, setup_count);
    run_deferred_attach();
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// a port disable the HCD refused is sent again only once the retry delay ran out
void test_hub_port_disable_refused_resent_after_delay(void) {
  fail_child_at_dev0_refused();
  assert_next_child_held();

  setup_send_fails = false;
  run_port_disable_retry();
  assert_port_disable_sent(2);
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  run_deferred_attach();
}

// a port disable refused at every submit: each refusal spends an attempt, and the last one gives up after one more
// delay, polling the hub again and releasing the held attach
void test_hub_port_disable_refused_counts_toward_attempts(void) {
  fail_child_at_dev0_refused();
  assert_next_child_held();
  for (uint8_t sent = 2; sent <= ENUM_XFER_ATTEMPT_MAX; sent++) {
    run_port_disable_retry();
    assert_port_disable_sent(sent);
  }

  run_port_disable_retry();
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
  TEST_ASSERT_TRUE(hub_status_polled());
  assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1);
}

// a refused resend has no event to wake an RTOS task blocked in tuh_task(): it waits only until the next retry is due
void test_hub_port_disable_refused_resend_bounds_task_wait(void) {
  fail_child_at_dev0_refused();
  now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
  (void) tuh_task_ext(UINT32_MAX, false);
  assert_port_disable_sent(2);
  assert_port_disable_retry_armed();
  TEST_ASSERT_EQUAL(ENUM_XFER_RETRY_DELAY_MS + 1, queue_wait_ms);
}

// a port disable queued behind a busy control slot is sent next, even while another driver's transfers chain from each
// other's completion callbacks: the hold on the next attach ends
void test_hub_port_disable_queued_sent_under_chained_traffic(void) {
  child_fails_at_dev0_after(chained_xfer_cb);
  TEST_ASSERT_EQUAL(1, setup_count); // the chained GET_STATUS only, the port disable waits in the queue
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);

  control_xfer_complete(XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  assert_port_disable_sent(2);
  assert_next_child_held();

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  run_deferred_attach();
}

// the pending queue is full when a chained transfer completes: the chain's next transfer still queues, in the place
// kept for the idle slot, and does not claim the slot ahead of the queued port disable
void test_hub_port_disable_queued_sent_with_full_queue_under_chained_traffic(void) {
  child_fails_at_dev0_after(chained_until_refused_cb);
  while (hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0)) {}
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count()); // the port disable not counted

  uint8_t completions = 0;
  while (!port_disable_last_sent() && completions < 8) {
    control_xfer_complete(XFER_RESULT_SUCCESS);
    (void) tuh_task_ext(0, false);
    completions++;
  }
  TEST_ASSERT_EQUAL(1, completions);
  TEST_ASSERT_EQUAL(0, chain_refused);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count());
  assert_next_child_held();

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
}

// a completion callback submitting two requests while the pending queue is full: the first takes the place kept for the
// idle slot, the second is refused
static bool submit_twice_results[2];

static void submit_twice_cb(tuh_xfer_t *xfer) {
  (void) xfer;
  submit_twice_results[0] = hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0);
  submit_twice_results[1] = hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0);
}

void test_control_xfer_full_queue_chain_takes_reserved_place(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, submit_twice_cb, 0));
  control_xfer_start_next();
  while (hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0)) {}
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());

  setup_count = 0;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(submit_twice_results[0]);
  TEST_ASSERT_FALSE(submit_twice_results[1]);
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count());

  control_xfer_start_next();
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());
}

//------------- The queue place kept for enumeration -------------//

// an application's requests, each telling its place in submit order as it completes
static uint8_t app_submitted;
static uint8_t app_completed;
static xfer_result_t app_result;
static bool app_chains; // the next completion submits again, twice

static bool app_submit(void);

static void app_cb(tuh_xfer_t *xfer) {
  TEST_ASSERT_EQUAL(app_completed, xfer->user_data);
  TEST_ASSERT_EQUAL(app_result, xfer->result);
  app_completed++;
  if (app_chains) {
    app_chains = false;
    TEST_ASSERT_TRUE(app_submit()); // the place kept for the idle slot
    TEST_ASSERT_FALSE(app_submit());
  }
}

static bool app_submit(void) {
  const bool ok = hub_port_get_status(HUB_ADDR, 0, chain_buf, app_cb, app_submitted);
  app_submitted += ok ? 1 : 0;
  return ok;
}

// the application holds the control slot and every queue place it can get
static void app_fills_queue(void) {
  app_submitted = app_completed = 0;
  app_result    = XFER_RESULT_SUCCESS;
  app_chains    = false;
  TEST_ASSERT_TRUE(app_submit());
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(1, setup_count);
  while (app_submit()) {}
  TEST_ASSERT_EQUAL(1 + CFG_TUH_CONTROL_PENDING_QUEUE_SZ, app_submitted);
}

// enumeration's request to daddr is queued behind the application's, taking none of its places: each of those is sent
// first, in order, and as many can be submitted meanwhile as without it
static void assert_enum_request_sent_last(uint8_t daddr) {
  TEST_ASSERT_NOT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count());
  TEST_ASSERT_FALSE(app_submit());

  const uint8_t ahead = app_submitted;
  app_chains = true;
  while (app_completed < ahead) {
    control_xfer_complete(XFER_RESULT_SUCCESS);
    control_xfer_start_next();
  }
  TEST_ASSERT_EQUAL(ahead + 1, setup_count);
  TEST_ASSERT_EQUAL(daddr, last_setup_daddr);
  TEST_ASSERT_TRUE(is_enum_request(_usbh_data.ctrl_xfer_info.data.complete_cb));
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
}

// every delayed step of enumeration that sends a request, with the slot busy and the queue full (#4683)
void test_enum_delay_full_queue_keeps_enumeration(void) {
  static const struct {
    uint8_t state;
    uint8_t daddr;
  } steps[] = {
    {ENUM_AFTER_DEBOUNCING_DELAY, HUB_ADDR},
    {ENUM_AFTER_RESET_HUB_DELAY, HUB_ADDR},
    {ENUM_AFTER_RESET_HUB_DELAY_RETRY, HUB_ADDR},
    {ENUM_AFTER_RESET_RECOVERY_DELAY, 0},
    {ENUM_AFTER_SET_ADDRESS_RECOVERY_DELAY, CHILD_ADDR},
    {ENUM_AFTER_PORT_DISABLE_RETRY_DELAY, HUB_ADDR},
  };
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(steps); i++) {
    setUp();
    if (steps[i].daddr == CHILD_ADDR) {
      address_child();
      get_device(CHILD_ADDR)->desc_device.bMaxPacketSize0 = 64;
    }
    app_fills_queue();
    enum_delay_async(steps[i].state);
    assert_enum_request_sent_last(steps[i].daddr);
  }
}

// a failed request is sent again after its delay, with the queue full by then
void test_enum_xfer_retry_full_queue_keeps_enumeration(void) {
  enum_delay_async(ENUM_AFTER_RESET_RECOVERY_DELAY);
  control_xfer_start_next();
  control_xfer_complete(XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(ENUM_AFTER_XFER_RETRY_DELAY, _usbh_data.call_after.arg);
  tu_memclr(&_usbh_data.call_after, sizeof(_usbh_data.call_after));

  setup_count = 0;
  app_fills_queue();
  enum_delay_async(ENUM_AFTER_XFER_RETRY_DELAY);
  assert_enum_request_sent_last(0);
  TEST_ASSERT_EQUAL(1, _usbh_data.enum_xfer_retry); // not refused, which would count another attempt
}

// a request left queued by an ended attempt holds neither the next one's place nor the chained one, however often the
// device is replugged
void test_enum_full_queue_with_request_of_ended_attempt(void) {
  app_fills_queue();
  enum_delay_async(ENUM_AFTER_DEBOUNCING_DELAY);
  for (uint8_t i = 0; i < 3; i++) {
    port_removed(RHPORT, HUB_ADDR, HUB_PORT);
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
    child_attached(HUB_PORT);
    TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
    tu_memclr(&_usbh_data.call_after, sizeof(_usbh_data.call_after));
    enum_delay_async(ENUM_AFTER_DEBOUNCING_DELAY);
  }
  assert_enum_request_sent_last(HUB_ADDR);
  TEST_ASSERT_EQUAL(enum_user_data(ENUM_HUB_RERSET), _usbh_data.ctrl_xfer_info.data.user_data);
}

// another task's EP0 abort for the hub, recorded for the usbh task's next pass; the port is replugged before that pass,
// which drops the ended attempt's request
static void hub_abort_recorded_then_replug(void) {
  _usbh_data.ctrl_abort_daddr = HUB_ADDR; // no scheduler here: tuh_edpt_abort_xfer() would carry it out at once
  port_removed(RHPORT, HUB_ADDR, HUB_PORT);
  child_attached(HUB_PORT);
  TEST_ASSERT_NULL(control_xfer_queue_find(offsetof(usbh_pending_ctrl_t, is_enum), true));
}

// the ended attempt's request was the hub's oldest, the recorded abort's target: the abort is dropped with it, and the
// application's request behind it is still sent
void test_enum_ended_attempt_request_takes_its_abort(void) {
  app_submitted = app_completed = 0;
  app_chains    = false;
  app_result    = XFER_RESULT_SUCCESS;
  enum_delay_async(ENUM_AFTER_DEBOUNCING_DELAY);
  TEST_ASSERT_TRUE(app_submit());

  hub_abort_recorded_then_replug();
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  control_xfer_process_abort();
  TEST_ASSERT_EQUAL(0, app_completed);
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(1, setup_count);
  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, app_completed);
}

// an older request of the hub, queued or in the slot, is the recorded abort's target: the abort outlives the ended
// attempt's request and ends that one only
void test_enum_ended_attempt_request_leaves_older_abort(void) {
  for (uint8_t in_slot = 0; in_slot < 2; in_slot++) {
    setUp();
    app_submitted = app_completed = 0;
    app_chains    = false;
    app_result    = XFER_RESULT_ABORTED;
    TEST_ASSERT_TRUE(app_submit());
    if (in_slot) {
      control_xfer_start_next();
    }
    enum_delay_async(ENUM_AFTER_DEBOUNCING_DELAY);
    TEST_ASSERT_TRUE(app_submit());

    hub_abort_recorded_then_replug();
    TEST_ASSERT_EQUAL(HUB_ADDR, _usbh_data.ctrl_abort_daddr);
    control_xfer_process_abort();
    TEST_ASSERT_EQUAL(1, app_completed);
    TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  }
}

// the hub is unplugged with the queue full and enumeration's request in its place: each request ends once, and the
// enumeration with them
void test_enum_full_queue_hub_removed_cancels_once(void) {
  app_fills_queue();
  enum_delay_async(ENUM_AFTER_DEBOUNCING_DELAY);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count());
  other_rhport_attached_held();

  app_result = XFER_RESULT_FAILED;
  hub_unplugged();
  TEST_ASSERT_EQUAL(app_submitted, app_completed);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  // the failed request's retries find the hub gone
  for (uint8_t i = 0; i < 2 * ENUM_XFER_ATTEMPT_MAX && _usbh_data.dev0_bus.rhport == RHPORT; i++) {
    now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
    (void) tuh_task_ext(0, false);
  }
  assert_attach_ran(RHPORT + 1, 0, 0);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(app_submitted, app_completed);
}

// an application's SET_ADDRESS on a full queue is refused like any other request, with no breakpoint (checked by
// tearDown)
void test_address_set_full_queue_refused(void) {
  app_fills_queue();
  TEST_ASSERT_FALSE(tuh_address_set(HUB_ADDR, HUB_ADDR, app_cb, 0));
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());
}

static xfer_result_t recorded_result;

static void record_result_cb(tuh_xfer_t *xfer) {
  recorded_result = xfer->result;
}

// a stale head stays queued through the finished callback, whose first chain takes the place kept for the idle slot; the
// next dispatch fails the stale head unsent before starting the next
void test_control_xfer_full_queue_stale_head_failed_by_next_dispatch(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, submit_twice_cb, 0));
  control_xfer_start_next();
  recorded_result = XFER_RESULT_INVALID;
  TEST_ASSERT_TRUE(hub_port_get_status(0, 0, chain_buf, record_result_cb, 0)); // the head, to dev0
  while (hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0)) {}
  _usbh_data.enumerating_daddr = TUSB_INDEX_INVALID_8; // dev0 gone: its request is stale

  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());

  setup_count = 0;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(submit_twice_results[0]);
  TEST_ASSERT_FALSE(submit_twice_results[1]);
  TEST_ASSERT_EQUAL(0, setup_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_INVALID, recorded_result);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count());

  control_xfer_start_next();
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, recorded_result); // failed unsent
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(HUB_ADDR, last_setup_daddr);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ - 1, control_xfer_pending_count());
}

// requests the HCD refuses fail in turn, each pass bounded by the requests queued on entry: a retry from such a
// failure's callback waits for the next pass, so the usbh task reaches its event queue (e.g. dwc2 refuses until the
// queued remove event is processed), and never blocks there with retries left queued
void test_refused_dispatch_retries_leave_task(void) {
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  control_xfer_start_next();
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, retry_on_failure_cb, 0));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, retry_on_failure_cb, 0));
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count());
  usbh_defer_func(count_func_call, NULL, false);

  setup_send_fails = true;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(0, retry_cb_count); // nothing starts before the next dispatch

  (void) tuh_task_ext(UINT32_MAX, false);
  TEST_ASSERT_EQUAL(2, retry_cb_count_at_func_call); // one pass, each request failed once, before the event
  TEST_ASSERT_EQUAL(1, func_call_count);
  TEST_ASSERT_EQUAL(4, retry_cb_count); // one more pass after the event, then the empty queue ends the run
  TEST_ASSERT_EQUAL(0, queue_wait_ms);
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);

  setup_send_fails = false;
  setup_count      = 0;
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
}

// a port disable refused as the request before it completes never reached the hub: the next dispatch fails it, which
// spends an attempt, and it is sent again after the retry delay, the next child held until the hub disabled the port
void test_hub_port_disable_refused_at_dispatch_resent_after_delay(void) {
  fail_child_at_dev0_queued();
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, noop_cb, 0));
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count()); // the port disable, then another request

  setup_send_fails = true;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(3, setup_count); // both queued requests refused
  TEST_ASSERT_EQUAL(1, _usbh_data.enum_xfer_retry);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  assert_port_disable_retry_armed();
  assert_next_child_held();

  setup_send_fails = false;
  run_port_disable_retry();
  TEST_ASSERT_EQUAL(4, setup_count);
  TEST_ASSERT_TRUE(port_disable_last_sent());
  TEST_ASSERT_EQUAL(2, _usbh_data.enum_xfer_retry);

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  run_deferred_attach();
}

// a port disable refused at dispatch arms its retry from inside the usbh task, after the run's due function: the task's
// queue wait still ends when the retry is due, as an RTOS task blocked there gets no event for it
void test_hub_port_disable_refused_at_dispatch_bounds_task_wait(void) {
  fail_child_at_dev0_queued();
  setup_send_fails = true;
  control_xfer_complete(XFER_RESULT_SUCCESS);

  (void) tuh_task_ext(UINT32_MAX, false);
  TEST_ASSERT_EQUAL(2, setup_count);
  TEST_ASSERT_TRUE(port_disable_last_sent());
  assert_port_disable_retry_armed();
  TEST_ASSERT_EQUAL(ENUM_XFER_RETRY_DELAY_MS + 1, queue_wait_ms);
}

// a request held in the control slot, then one whose failure waits on blocking requests
static void queue_sync_waiting_cb(tuh_xfer_t *xfer) {
  hold_control_slot(xfer);
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 0, chain_buf, two_sync_xfers_on_failure_cb, 0));
}

// the callback of a request refused at dispatch waits on blocking requests, running the usbh task: the queued port
// disable it sends there reaches the hub, whose STALL arms the retry. The delay, not those nested runs, paces the next
// request, and the third STALL gives up
void test_hub_port_disable_in_refused_callback_sync_wait_arms_retry(void) {
  child_fails_at_dev0_after(queue_sync_waiting_cb);
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count()); // the refused request, then the port disable

  setup_send_fails = true;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(1, retry_cb_count);
  TEST_ASSERT_EQUAL(1, port_disable_stalled);
  TEST_ASSERT_EQUAL(3, hub_stall_count); // both blocking requests sent
  TEST_ASSERT_EQUAL(1, _usbh_data.enum_xfer_retry);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);

  for (uint8_t stalled = 2; stalled <= ENUM_XFER_ATTEMPT_MAX; stalled++) {
    run_port_disable_retry();
    TEST_ASSERT_EQUAL(stalled, port_disable_stalled);
  }
  run_port_disable_retry();
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, port_disable_stalled);
  assert_dev0_stage_ended();
}

// logs callbacks by user_data; 3 is the blocking request returning
static void log_order_cb(tuh_xfer_t *xfer) {
  log_event((uint8_t) xfer->user_data);
}

static void sync_wait_from_cb(tuh_xfer_t *xfer) {
  log_order_cb(xfer);
  xfer_result_t result = XFER_RESULT_INVALID;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 3, chain_buf, NULL, (uintptr_t) &result));
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, result);
  log_event(3);
}

// a finished callback waiting on a blocking request, as a bare-metal driver may, runs the usbh task nested: the next
// request, queued before the blocking one, completes first, then the blocking one
void test_sync_wait_in_finished_callback_keeps_order(void) {
  hub_stalls = true;
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 1, chain_buf, sync_wait_from_cb, 1));
  TEST_ASSERT_TRUE(hub_port_get_status(HUB_ADDR, 2, chain_buf, log_order_cb, 2));

  (void) tuh_task_ext(0, false);

  TEST_ASSERT_EQUAL(3, event_count);
  TEST_ASSERT_EQUAL(1, event_log[0]);
  TEST_ASSERT_EQUAL(2, event_log[1]);
  TEST_ASSERT_EQUAL(3, event_log[2]);
  TEST_ASSERT_EQUAL(3, setup_count);
  TEST_ASSERT_EQUAL(3, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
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
}

// a failed child left enabled at its address answers alongside the next child given that address: its port is disabled,
// and the address held until it is
void test_hub_addressed_child_failure_disables_port(void) {
  fail_addressed_child();
  assert_child_port_disable_sent();

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  assert_child_addr_freed();
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_EQUAL(1, child_close_count); // closed once, before the port disable; dev0 was closed at SET_ADDRESS
  TEST_ASSERT_EQUAL(0, dev0_close_count);
}

// the child, configured, opens both drivers and fails to bind a third interface, numbered beyond itf2drv
static void bind_fail_addressed_child(void) {
  static const uint8_t desc_cfg[] = {
    9, TUSB_DESC_CONFIGURATION, U16_TO_U8S_LE(9 + 3 * 9), 3, 1, 0, 0x80, 50,
    9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 1, 0, 0,
    9, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 2, 0, 0,
    9, TUSB_DESC_INTERFACE, CFG_TUH_INTERFACE_MAX, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 1, 0, 0,
  };
  _app_driver       = two_drivers;
  _app_driver_count = TU_ARRAY_SIZE(two_drivers);
  address_child();
  memcpy(_usbh_epbuf.ctrl, desc_cfg, sizeof(desc_cfg));

  tuh_xfer_t xfer = {
    .daddr = CHILD_ADDR, .result = XFER_RESULT_SUCCESS, .user_data = enum_user_data(ENUM_CONFIG_DRIVER)
  };
  process_enumeration(&xfer);
  control_xfer_start_next();
}

// the hub reports a status change on port, as usbh delivers its interrupt transfer
static void hub_poll_reports_port(uint8_t port) {
  get_hub_itf(HUB_ADDR)->bNbrPorts          = HUB_PORT + 1;
  get_hub_epbuf(HUB_ADDR)->status_change[0] = (uint8_t) TU_BIT(port);
  get_device(HUB_ADDR)->ep_status[tu_edpt_number(HUB_EP_IN)][tu_edpt_dir(HUB_EP_IN)] = 0;
  TEST_ASSERT_TRUE(hub_xfer_cb(HUB_ADDR, HUB_EP_IN, XFER_RESULT_SUCCESS, 1));
  control_xfer_start_next();
}

// the child's drivers failed to bind: the hub stays unpolled until its port is disabled, then resumes once, so a
// sibling's port change starts a single status sequence, not a second one into the same ctrl_buf
void test_hub_addressed_child_bind_failure_resumes_poll_once(void) {
  bind_fail_addressed_child();
  assert_child_port_disable_sent();
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->mounted);

  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());

  hub_poll_reports_port(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(2, setup_count);
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);
  TEST_ASSERT_EQUAL(HUB_PORT + 1, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_FALSE(hub_status_polled()); // the sequence resumes it once done
}

// SET_CONFIGURATION aborted in flight: the child is neither configured nor mounted, its port disabled
void test_hub_addressed_child_set_config_aborted_fails(void) {
  address_child();
  TEST_ASSERT_TRUE(tuh_configuration_set(CHILD_ADDR, 1, process_enumeration, enum_user_data(ENUM_CONFIG_DRIVER)));
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.ctrl_xfer_info.daddr);
  setup_count = 0;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(CHILD_ADDR, 0));
  control_xfer_process_abort();
  control_xfer_start_next();
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->configured);
  TEST_ASSERT_FALSE(get_device(CHILD_ADDR)->mounted);
  assert_child_port_disable_sent();
}

// the hub never disables the failed child's port: the disable is sent again after each retry delay, the address and
// the next child held meanwhile; after ENUM_XFER_ATTEMPT_MAX requests the stage gives up, polling the hub again and
// releasing the next child, and the address stays held until the hub reports the failed child unplugged
void test_hub_addressed_child_port_not_disabled_keeps_address(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_addressed_child();
    assert_child_port_disable_sent();
    assert_next_child_held();
    for (uint8_t sent = 2; sent <= ENUM_XFER_ATTEMPT_MAX; sent++) {
      control_xfer_complete(results[i]);
      TEST_ASSERT_FALSE(child_addr_free());
      run_port_disable_retry();
      assert_port_disable_sent(sent);
    }

    control_xfer_complete(results[i]);
    run_port_disable_retry();
    TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
    TEST_ASSERT_TRUE(hub_status_polled());
    assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1);
    assert_child_addr_kept();

    port_removed(RHPORT, HUB_ADDR, HUB_PORT);
    assert_child_addr_freed();
    assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1); // the next child's enumeration goes on
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the HCD refuses every port disable: each refusal spends an attempt and is sent again after the retry delay, the last
// one gives up, polling the hub again, the failed child's address still held
void test_hub_addressed_child_port_disable_not_sent_keeps_address(void) {
  setup_send_fails = true;
  fail_addressed_child();
  TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.enum_failed_child_daddr);
  assert_port_disable_sent(1);
  for (uint8_t sent = 2; sent <= ENUM_XFER_ATTEMPT_MAX; sent++) {
    run_port_disable_retry();
    assert_port_disable_sent(sent);
  }

  run_port_disable_retry();
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_TRUE(hub_status_polled());
  assert_child_addr_kept();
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

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  run_deferred_attach();
}

// the hub never disables the port: after ENUM_XFER_ATTEMPT_MAX requests, and no further one, the stage gives up one
// retry delay after the last failure, polling the hub again and releasing the next child, rather than every later
// attach held and the hub left unserviced until the failed child is unplugged
void test_hub_child_port_not_disabled_releases_next_attach(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_child_at_dev0();
    assert_next_child_held();
    for (uint8_t sent = 2; sent <= ENUM_XFER_ATTEMPT_MAX; sent++) {
      control_xfer_complete(results[i]);
      run_port_disable_retry();
      assert_port_disable_sent(sent);
    }

    control_xfer_complete(results[i]);
    assert_port_disable_retry_armed(); // no finish from the failure's callback
    TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));

    run_port_disable_retry();
    TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
    TEST_ASSERT_TRUE(hub_status_polled());
    assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1);
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// refusals by the HCD and hub STALLs share the attempts
void test_hub_port_disable_refusals_and_stalls_share_attempts(void) {
  fail_child_at_dev0_refused();
  assert_next_child_held();

  setup_send_fails = false;
  run_port_disable_retry();
  assert_port_disable_sent(2);
  control_xfer_complete(XFER_RESULT_STALLED);

  setup_send_fails = true;
  run_port_disable_retry();
  assert_port_disable_sent(ENUM_XFER_ATTEMPT_MAX);

  setup_send_fails = false;
  run_port_disable_retry();
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
  TEST_ASSERT_TRUE(hub_status_polled());
  assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT + 1);
}

// the failed child's enumeration stays open through the stage, and there is one dev0: a device attached to another root
// port is held too, and enumerates once the hub disabled the port
void test_hub_child_port_disable_holds_every_rhport(void) {
  fail_child_at_dev0();
  other_rhport_attached_held();
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  assert_attach_ran(RHPORT + 1, 0, 0);
}

// a hub child on another root port is held the same, through the retry delay
void test_hub_child_port_disable_holds_hub_child_on_other_rhport(void) {
  fail_child_at_dev0_refused();
  setup_send_fails = false;
  second_hub_child_attached();
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(RHPORT, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  run_port_disable_retry();
  assert_port_disable_sent(2);
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  hcd_event_t event;
  TEST_ASSERT_TRUE(osal_queue_receive(_usbh_daq, &event, 0));
  TEST_ASSERT_TRUE(usbh_process_event(&event, false));
  assert_attach_ran(RHPORT + 1, HUB2_ADDR, HUB_PORT);
}

// the hub is unplugged while the port disable is in flight: its cancel only arms the retry, which gives up
void test_hub_removed_with_port_disable_in_flight_ends_stage(void) {
  fail_child_at_dev0();
  other_rhport_attached_held();

  hub_unplugged();
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  assert_hub_removal_ends_stage(1);
}

// the hub is unplugged while the port disable waits in the pending queue: it is cancelled unsent, arming the retry
void test_hub_removed_with_port_disable_queued_ends_stage(void) {
  fail_child_at_dev0_queued();
  other_rhport_attached_held();

  hub_unplugged();
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  assert_hub_removal_ends_stage(1);
}

// the hub is unplugged while the port disable waits for its retry delay: the retry finds the hub gone
void test_hub_removed_with_port_disable_waiting_retry_ends_stage(void) {
  fail_child_port_disable(XFER_RESULT_STALLED);
  other_rhport_attached_held();

  hub_unplugged();
  assert_hub_removal_ends_stage(1);
}

// the hub is unplugged while the last attempt is in flight: its cancel still arms the retry rather than finish from the
// callback, and the retry gives up
void test_hub_removed_with_last_port_disable_in_flight_ends_stage(void) {
  fail_child_at_dev0();
  for (uint8_t sent = 2; sent <= ENUM_XFER_ATTEMPT_MAX; sent++) {
    control_xfer_complete(XFER_RESULT_STALLED);
    run_port_disable_retry();
    assert_port_disable_sent(sent);
  }
  other_rhport_attached_held();

  hub_unplugged();
  assert_hub_removal_ends_stage(ENUM_XFER_ATTEMPT_MAX);
}

// the whole root port is unplugged mid-stage, the port disable in flight or waiting for its retry: dev0 goes with it at
// once, the retry timer is cleared, a cancelled request is dropped, and the held attach runs next
void test_root_port_removed_mid_port_disable_closes_dev0(void) {
  for (uint8_t waiting_retry = 0; waiting_retry < 2; waiting_retry++) {
    setUp();
    if (waiting_retry) {
      fail_child_port_disable(XFER_RESULT_STALLED);
    } else {
      fail_child_at_dev0();
    }
    other_rhport_attached_held();

    port_removed(RHPORT, 0, 0);
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
    TEST_ASSERT_NULL(_usbh_data.call_after.func);
    TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
    TEST_ASSERT_FALSE(tuh_connected(HUB_ADDR));
    TEST_ASSERT_FALSE(hub_status_polled());

    now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
    TEST_ASSERT_TRUE(tuh_task_event_ready());
    (void) tuh_task_ext(0, false);
    TEST_ASSERT_EQUAL(1, setup_count);
    assert_attach_ran(RHPORT + 1, 0, 0);
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the hub is unplugged while the last attempt waits in the pending queue: cancelled unsent, it still arms the retry
// rather than finish from the callback, and the retry gives up without a fourth request
void test_hub_removed_with_last_port_disable_queued_ends_stage(void) {
  fail_child_at_dev0();
  control_xfer_complete(XFER_RESULT_STALLED);
  run_port_disable_retry();
  assert_port_disable_sent(2);
  control_xfer_complete(XFER_RESULT_STALLED);
  hold_control_slot(NULL);
  control_xfer_start_next();
  run_port_disable_retry();
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, _usbh_data.enum_xfer_retry);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);
  other_rhport_attached_held();

  hub_unplugged();
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  assert_hub_removal_ends_stage(3); // two port disables, then the GET_STATUS
}

// the parent hub is enumerated, on RHPORT behind a grandparent hub that lies beyond this build's two hub addresses and
// is only named in the parent's bus info
enum {
  GRANDPARENT_HUB_ADDR = TOTAL_DEVICES + 1,
  GRANDPARENT_HUB_PORT = 1,
};

static void parent_hub_connected(void) {
  usbh_device_t *parent     = get_device(PARENT_HUB_ADDR);
  parent->bus_info.rhport   = RHPORT;
  parent->bus_info.hub_addr = GRANDPARENT_HUB_ADDR;
  parent->bus_info.hub_port = GRANDPARENT_HUB_PORT;
  parent->bus_info.speed    = TUSB_SPEED_FULL;
  parent->connected         = 1;
  parent->addressed         = 1;
  parent->configured        = 1;
  parent->mounted           = 1;
  get_hub_itf(PARENT_HUB_ADDR)->ep_in     = HUB_EP_IN;
  get_hub_itf(PARENT_HUB_ADDR)->ep_in_mps = 1;

  usbh_device_t *hub     = get_device(HUB_ADDR);
  hub->bus_info.hub_addr = PARENT_HUB_ADDR;
  hub->bus_info.hub_port = PARENT_HUB_PORT;
}

// the parent hub's upstream port is unplugged, the port disable in flight or queued: remove_device_tree() reaches the
// hub through the parent, and its cancel arms the retry, which gives up
void test_ancestor_hub_removed_mid_port_disable_ends_stage(void) {
  for (uint8_t queued = 0; queued < 2; queued++) {
    setUp();
    parent_hub_connected();
    if (queued) {
      fail_child_at_dev0_queued();
    } else {
      fail_child_at_dev0();
    }
    other_rhport_attached_held();

    port_removed(RHPORT, GRANDPARENT_HUB_ADDR, GRANDPARENT_HUB_PORT);
    TEST_ASSERT_FALSE(tuh_connected(PARENT_HUB_ADDR));
    TEST_ASSERT_FALSE(tuh_connected(HUB_ADDR));
    TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
    assert_hub_removal_ends_stage(1);
  }
}

// tuh_deinit() mid-stage, the port disable in flight, queued or waiting for its retry: dev0 goes with the port, the timer
// is cleared, a cancelled request's callback is dropped, and nothing more is sent
void test_deinit_mid_port_disable_closes_dev0(void) {
  for (uint8_t state = 0; state < 3; state++) {
    setUp();
    if (state == 0) {
      fail_child_at_dev0();
    } else if (state == 1) {
      fail_child_at_dev0_queued();
    } else {
      fail_child_port_disable(XFER_RESULT_STALLED);
    }
    const uint8_t sent = setup_count;

    TEST_ASSERT_TRUE(tuh_deinit(RHPORT));
    TEST_ASSERT_FALSE(tuh_inited());
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
    TEST_ASSERT_NULL(_usbh_data.call_after.func);
    TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
    TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
    TEST_ASSERT_FALSE(tuh_connected(HUB_ADDR));

    now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
    (void) tuh_task_ext(0, false);
    TEST_ASSERT_EQUAL(sent, setup_count);
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the application aborts the port disable in flight: no answer of the hub to retry on, the stage ends at once
void test_hub_port_disable_aborted_by_app_ends_stage(void) {
  fail_child_at_dev0();
  assert_next_child_held();

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(HUB_ADDR, 0));
  control_xfer_process_abort();
  assert_dev0_stage_ended();
  TEST_ASSERT_EQUAL(1, setup_count);
  run_deferred_attach();
}

// the hub never answers the port disable: the control watchdog times it out in the usbh task, which ends the stage
// without a resend
void test_hub_port_disable_watchdog_timeout_ends_stage(void) {
  fail_child_at_dev0();
  assert_next_child_held();

  now_ms = _usbh_data.ctrl_xfer_info.timeout_at_ms - 1;
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  now_ms++;
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  assert_dev0_stage_ended();
  TEST_ASSERT_EQUAL(1, setup_count);
  run_deferred_attach();
}

// the port is disabled: the next child enumerates right away
void test_hub_child_port_disabled_next_attach_enumerates(void) {
  fail_child_port_disable(XFER_RESULT_SUCCESS);
  TEST_ASSERT_TRUE(hub_status_polled());

  assert_next_child_enumerates();
}

// should the failed child's close attach the next child on another port (defensive, see
// in_flight_cb_attaches_next_child()): that attach is held, the port disabled and the address held are still the failed
// child's
void test_hub_addressed_child_teardown_attach_keeps_its_port(void) {
  usbh_ctrl_xfer_info_t *ctrl_info = &_usbh_data.ctrl_xfer_info;
  ctrl_info->daddr            = CHILD_ADDR;
  ctrl_info->stage            = CONTROL_STAGE_DATA;
  ctrl_info->data.complete_cb = in_flight_cb_attaches_next_child;
  fail_addressed_child();

  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(HUB_PORT, _usbh_data.dev0_bus.hub_port);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq));
  TEST_ASSERT_EQUAL(HUB_ADDR, last_setup_daddr);
  TEST_ASSERT_EQUAL(HUB_FEATURE_PORT_ENABLE, tu_le16toh(last_setup.wValue));
  TEST_ASSERT_EQUAL(HUB_PORT, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(HUB_PORT, get_device(CHILD_ADDR)->bus_info.hub_port);
  TEST_ASSERT_FALSE(child_addr_free());

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_child_addr_freed();
  run_deferred_attach();
}

// the child on HUB_PORT failed at CHILD_ADDR, its port disable in flight (0), queued behind another request to the hub
// (1), or waiting for its retry delay after a STALL (2)
enum { DISABLE_IN_FLIGHT, DISABLE_QUEUED, DISABLE_WAITING_RETRY, DISABLE_STATE_COUNT };

static void fail_addressed_child_in(uint8_t state) {
  if (state == DISABLE_QUEUED) {
    hold_control_slot(NULL);
    control_xfer_start_next();
  }
  fail_addressed_child();
  if (state == DISABLE_QUEUED) {
    TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  } else if (state == DISABLE_WAITING_RETRY) {
    control_xfer_complete(XFER_RESULT_STALLED);
    assert_port_disable_retry_armed();
  }
  TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.enum_failed_child_daddr);
}

// what goes upstream of the failed child: its hub, the hub's parent, or the whole root port
enum { REMOVE_HUB, REMOVE_ANCESTOR, REMOVE_ROOT_PORT, REMOVE_KIND_COUNT };
static uint8_t removal_kind;

static void prepare_removal(uint8_t kind) {
  removal_kind = kind;
  if (kind == REMOVE_ANCESTOR) {
    parent_hub_connected();
  }
}

static void remove_upstream(void) {
  if (removal_kind == REMOVE_HUB) {
    hub_unplugged();
  } else if (removal_kind == REMOVE_ANCESTOR) {
    port_removed(RHPORT, GRANDPARENT_HUB_ADDR, GRANDPARENT_HUB_PORT);
  } else {
    port_removed(RHPORT, 0, 0);
  }
  TEST_ASSERT_FALSE(tuh_connected(HUB_ADDR));
}

static void unplug_child_port(void) {
  port_removed(RHPORT, HUB_ADDR, HUB_PORT);
}

// a removal reached the failed child: the stage ended at once, its address freed, no retry left armed and nothing left
// queued; once the retry delay would have run out, nothing more was sent and the attach held on RHPORT + 1 enumerates
static void assert_child_removal_ends_stage(uint8_t sent) {
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  assert_child_addr_freed();

  now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(sent, setup_count);
  assert_attach_ran(RHPORT + 1, 0, 0);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// the hub STALLs or fails the first port disable: it is sent again after the retry delay, the address and the next
// child held meanwhile, and the address freed once the hub disabled the port
void test_hub_addressed_child_port_disable_resent_until_disabled(void) {
  const xfer_result_t results[] = {XFER_RESULT_STALLED, XFER_RESULT_FAILED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_addressed_child();
    control_xfer_complete(results[i]);
    assert_port_disable_retry_armed();
    TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.enum_failed_child_daddr);
    TEST_ASSERT_FALSE(child_addr_free());
    assert_next_child_held();

    run_port_disable_retry();
    assert_port_disable_sent(2);
    TEST_ASSERT_FALSE(child_addr_free());

    control_xfer_complete(XFER_RESULT_SUCCESS);
    assert_dev0_stage_ended();
    assert_child_addr_freed();
    run_deferred_attach();
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// a timeout or an abort ended the port disable without the hub's answer: the stage ends at once, nothing is resent, and
// the failed child's address stays held
void test_hub_addressed_child_port_disable_timeout_or_abort_keeps_address(void) {
  const xfer_result_t results[] = {XFER_RESULT_TIMEOUT, XFER_RESULT_ABORTED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    setUp();
    fail_addressed_child();
    assert_next_child_held();

    control_xfer_complete(results[i]);
    assert_dev0_stage_ended();
    TEST_ASSERT_EQUAL(1, setup_count);
    assert_child_addr_kept();
    run_deferred_attach();
    assert_child_addr_kept();
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the failed child's stage holds every attach through the retry delay: a device on another root port and a hub child on
// another root port alike, until the hub disabled the port
void test_hub_addressed_child_port_disable_holds_every_rhport(void) {
  setup_send_fails = true;
  fail_addressed_child();
  setup_send_fails = false;
  assert_port_disable_retry_armed();
  other_rhport_attached_held();
  second_hub_child_attached();
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(RHPORT, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  run_port_disable_retry();
  assert_port_disable_sent(2);
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  control_xfer_complete(XFER_RESULT_SUCCESS);
  assert_dev0_stage_ended();
  assert_child_addr_freed();
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(RHPORT + 1, _usbh_data.dev0_bus.rhport);
  TEST_ASSERT_EQUAL(0, _usbh_data.dev0_bus.hub_addr);
  TEST_ASSERT_FALSE(osal_queue_empty(_usbh_daq)); // the hub child waits for this one
}

// the hub, its parent or the whole root port is unplugged during the retries, the port disable in flight, queued or
// waiting for its retry delay: the failed child goes with it, which ends the stage at once and frees its address
void test_hub_addressed_child_upstream_removed_frees_address(void) {
  for (uint8_t kind = 0; kind < REMOVE_KIND_COUNT; kind++) {
    for (uint8_t state = 0; state < DISABLE_STATE_COUNT; state++) {
      setUp();
      prepare_removal(kind);
      fail_addressed_child_in(state);
      other_rhport_attached_held();
      const uint8_t sent = setup_count;

      remove_upstream();
      TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
      TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
      TEST_ASSERT_FALSE(hub_status_polled());
      assert_child_removal_ends_stage(sent);
    }
  }
}

// tuh_deinit() during the retries: the failed child goes with the port, its address freed, and nothing more is sent
void test_hub_addressed_child_deinit_frees_address(void) {
  for (uint8_t state = 0; state < DISABLE_STATE_COUNT; state++) {
    setUp();
    fail_addressed_child_in(state);
    const uint8_t sent = setup_count;

    TEST_ASSERT_TRUE(tuh_deinit(RHPORT));
    TEST_ASSERT_FALSE(tuh_inited());
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
    TEST_ASSERT_NULL(_usbh_data.call_after.func);
    TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
    TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
    assert_child_addr_freed();

    now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
    (void) tuh_task_ext(0, false);
    TEST_ASSERT_EQUAL(sent, setup_count);
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the hub reports the failed child's own port unplugged during the retries: the stage ends at once and
// remove_device_tree() frees the held address, the hub staying
void test_hub_addressed_child_port_unplugged_frees_address(void) {
  for (uint8_t state = 0; state < DISABLE_STATE_COUNT; state++) {
    setUp();
    fail_addressed_child_in(state);
    other_rhport_attached_held();
    const uint8_t sent = setup_count;

    unplug_child_port();
    TEST_ASSERT_TRUE(tuh_connected(HUB_ADDR));
    assert_child_removal_ends_stage(sent);
  }
}

// the port disable in flight when the child's port was unplugged completes late: neither the next attempt on that port,
// still at address 0, nor one that has since taken the freed address is touched
void test_hub_addressed_child_late_port_disable_after_unplug_ignored(void) {
  for (uint8_t reused = 0; reused < 2; reused++) {
    setUp();
    fail_addressed_child();
    unplug_child_port();
    assert_child_addr_freed();
    child_attached(HUB_PORT);
    assert_attach_ran(RHPORT, HUB_ADDR, HUB_PORT);
    if (reused) {
      address_child();
    }
    const uint8_t enum_gen = _usbh_data.enum_gen;

    control_xfer_complete(XFER_RESULT_SUCCESS);
    TEST_ASSERT_EQUAL(enum_gen, _usbh_data.enum_gen);
    TEST_ASSERT_FALSE(hub_status_polled()); // the new attempt goes on
    if (reused) {
      TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.enumerating_daddr);
      TEST_ASSERT_TRUE(tuh_connected(CHILD_ADDR));
      TEST_ASSERT_TRUE(get_device(CHILD_ADDR)->addressed);
    } else {
      TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
      TEST_ASSERT_TRUE(_usbh_data.call_after.func == enum_delay_async);
      TEST_ASSERT_EQUAL(ENUM_AFTER_DEBOUNCING_DELAY, _usbh_data.call_after.arg);
    }
    TEST_ASSERT_EQUAL(1, setup_count);
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

// the failed child's control transfers, in flight and queued, are failed by its close while its class drivers still
// hold their state: before any driver is closed
void test_hub_addressed_child_xfers_failed_before_driver_close(void) {
  static uint8_t desc_buf[8];
  _app_driver       = two_drivers;
  _app_driver_count = TU_ARRAY_SIZE(two_drivers);
  address_child();
  TEST_ASSERT_TRUE(tuh_descriptor_get_device(CHILD_ADDR, desc_buf, sizeof(desc_buf), log_child_xfer_cb, 0));
  TEST_ASSERT_TRUE(tuh_descriptor_get_device(CHILD_ADDR, desc_buf, sizeof(desc_buf), log_child_xfer_cb, 0));
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  setup_count = 0;

  fail_enumerating_child();
  TEST_ASSERT_EQUAL(4, event_count);
  TEST_ASSERT_EQUAL(EV_CHILD_XFER, event_log[0]);
  TEST_ASSERT_EQUAL(EV_CHILD_XFER, event_log[1]);
  TEST_ASSERT_EQUAL(EV_DRV_A_CLOSE, event_log[2]);
  TEST_ASSERT_EQUAL(EV_DRV_B_CLOSE, event_log[3]);
  assert_child_port_disable_sent();
}

// the binding failed: the drivers are closed once each, by the port disable's cleanup after the child's close
void test_hub_addressed_child_bind_failure_closes_each_driver_once(void) {
  bind_fail_addressed_child();
  TEST_ASSERT_EQUAL(1, drv_close_count[0]);
  TEST_ASSERT_EQUAL(1, drv_close_count[1]);
  assert_child_port_disable_sent();

  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, drv_close_count[0]);
  TEST_ASSERT_EQUAL(1, drv_close_count[1]);
}

// the hub's status poll is active as the child fails, as once ENUM_CONFIG_DRIVER armed it: the cleanup and the retries
// leave it alone, and the end of the stage arms no second one
void test_hub_addressed_child_cleanup_keeps_active_status_poll(void) {
  TEST_ASSERT_TRUE(hub_edpt_status_xfer(HUB_ADDR));
  edpt_xfer_count = 0;
  fail_addressed_child();
  TEST_ASSERT_EQUAL(CHILD_ADDR, _usbh_data.enum_failed_child_daddr);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_TRUE(port_disable_last_sent());
  TEST_ASSERT_TRUE(hub_status_polled());

  control_xfer_complete(XFER_RESULT_STALLED);
  now_ms += ENUM_XFER_RETRY_DELAY_MS + 1;
  (void) tuh_task_ext(0, false);
  TEST_ASSERT_EQUAL(2, setup_count);
  TEST_ASSERT_TRUE(port_disable_last_sent());
  TEST_ASSERT_TRUE(hub_status_polled());

  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  assert_child_addr_freed();
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_EQUAL(0, edpt_xfer_count);
}

// child A gives up with its port never disabled, keeping its address; child B, attached next, finds no free address and
// fails at address 0, and its port is disabled: A's address stays held until A is removed
void test_hub_failed_children_first_gives_up_second_disables(void) {
  fail_addressed_child();
  for (uint8_t sent = 2; sent <= ENUM_XFER_ATTEMPT_MAX + 1; sent++) {
    control_xfer_complete(XFER_RESULT_STALLED);
    run_port_disable_retry();
  }
  TEST_ASSERT_EQUAL(ENUM_XFER_ATTEMPT_MAX, setup_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  assert_child_addr_kept();

  second_child_set_address(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(1, setup_count);
  TEST_ASSERT_TRUE(port_disable_last_sent());
  TEST_ASSERT_EQUAL(HUB_PORT + 1, tu_le16toh(last_setup.wIndex));
  TEST_ASSERT_EQUAL(0, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(0, _usbh_data.enum_failed_child_daddr);

  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  assert_child_addr_kept();

  unplug_child_port();
  assert_child_addr_freed();
}

// a device straight on the root port enumerates at address 0 with a request in flight: the unplug of the whole root
// port matches dev0 both as its own port and as the root port, and closes it once, failing its request once
static uint8_t dev0_xfer_failed;

static void count_dev0_failure_cb(tuh_xfer_t *xfer) {
  if (xfer->result == XFER_RESULT_FAILED) {
    dev0_xfer_failed++;
  }
}

void test_root_dev0_removed_closes_dev0_once(void) {
  static uint8_t desc_buf[8];
  get_device(HUB_ADDR)->bus_info.rhport = RHPORT + 1; // the hub elsewhere
  _usbh_data.dev0_bus.hub_addr = 0;
  _usbh_data.dev0_bus.hub_port = 0;
  dev0_xfer_failed = 0;
  TEST_ASSERT_TRUE(tuh_descriptor_get_device(0, desc_buf, sizeof(desc_buf), count_dev0_failure_cb, 0));
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(1, setup_count);

  port_removed(RHPORT, 0, 0);
  TEST_ASSERT_EQUAL(1, dev0_close_count);
  TEST_ASSERT_EQUAL(1, dev0_xfer_failed);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

// an abort of the child's enumeration request from the application, carried out inside the call: the attempt fails
// and the child's close cancels its queued request, whose callback cannot deinit the host under the abort. The cleanup
// goes on as without it.
static bool deinit_in_cb_ok;

static void deinit_from_child_xfer_cb(tuh_xfer_t *xfer) {
  log_child_xfer_cb(xfer);
  deinit_in_cb_ok = tuh_deinit(RHPORT);
}

void test_hub_addressed_child_abort_cancel_deinit_is_refused(void) {
  static uint8_t desc_buf[8];
  _app_driver       = two_drivers;
  _app_driver_count = TU_ARRAY_SIZE(two_drivers);
  address_child();
  TEST_ASSERT_TRUE(tuh_descriptor_get_device(CHILD_ADDR, desc_buf, sizeof(desc_buf), process_enumeration,
                                             enum_user_data(ENUM_GET_STRING_LANGUAGE_ID_LEN)));
  TEST_ASSERT_TRUE(tuh_descriptor_get_device(CHILD_ADDR, desc_buf, sizeof(desc_buf), deinit_from_child_xfer_cb, 0));
  control_xfer_start_next();
  setup_count     = 0;
  deinit_in_cb_ok = true;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(CHILD_ADDR, 0));

  TEST_ASSERT_FALSE(deinit_in_cb_ok);
  TEST_ASSERT_TRUE(tuh_inited());
  TEST_ASSERT_EQUAL(0, _usbh_data.task_depth);
  TEST_ASSERT_EQUAL(3, event_count);
  TEST_ASSERT_EQUAL(EV_CHILD_XFER, event_log[0]);
  TEST_ASSERT_EQUAL(EV_DRV_A_CLOSE, event_log[1]);
  TEST_ASSERT_EQUAL(EV_DRV_B_CLOSE, event_log[2]);

  (void) tuh_task_ext(0, false);
  assert_child_port_disable_sent(); // queued by the failed attempt, started by the next pass
}

// the GET_STATUS of the hub's status sequence completes with no change left: the sequence ends and re-arms the poll
static void complete_hub_status_sequence(void) {
  TEST_ASSERT_EQUAL(HUB_REQUEST_GET_STATUS, last_setup.bRequest);
  tu_memclr(get_hub_epbuf(HUB_ADDR)->ctrl_buf, sizeof(hub_port_status_response_t));
  _usbh_data.ctrl_xfer_info.actual_len = sizeof(hub_port_status_response_t);
  control_xfer_complete(XFER_RESULT_SUCCESS);
}

// the armed poll reports a sibling's change during the failed child's cleanup: the hub's status sequence queues behind
// the port disable, is started by the next dispatch after it completes, and keeps the hub's poll: the end of the stage
// arms none, the sequence re-arms it once when done
void test_hub_addressed_child_stage_end_leaves_poll_to_status_sequence(void) {
  TEST_ASSERT_TRUE(hub_edpt_status_xfer(HUB_ADDR));
  edpt_xfer_count = 0;
  fail_addressed_child();
  TEST_ASSERT_EQUAL(1, setup_count);

  hub_poll_reports_port(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count()); // the GET_STATUS, behind the port disable
  TEST_ASSERT_FALSE(hub_status_polled());

  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, setup_count);
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(2, setup_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  assert_child_addr_freed();
  TEST_ASSERT_FALSE(hub_status_polled());
  TEST_ASSERT_EQUAL(0, edpt_xfer_count);

  complete_hub_status_sequence();
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_EQUAL(1, edpt_xfer_count);
  TEST_ASSERT_EQUAL(2, setup_count);
}

// the same for the poll ENUM_CONFIG_DRIVER arms as a child configures while the hub's status sequence runs
void test_hub_child_config_leaves_poll_to_status_sequence(void) {
  static const uint8_t desc_cfg[] = {9, TUSB_DESC_CONFIGURATION, U16_TO_U8S_LE(9), 0, 1, 0, 0x80, 50};
  TEST_ASSERT_TRUE(hub_edpt_status_xfer(HUB_ADDR));
  hub_poll_reports_port(HUB_PORT + 1);
  TEST_ASSERT_EQUAL(1, setup_count);
  edpt_xfer_count = 0;

  address_child();
  memcpy(_usbh_epbuf.ctrl, desc_cfg, sizeof(desc_cfg));
  tuh_xfer_t xfer = {
    .daddr = CHILD_ADDR, .result = XFER_RESULT_SUCCESS, .user_data = enum_user_data(ENUM_CONFIG_DRIVER)
  };
  process_enumeration(&xfer);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr); // configured, no interface
  TEST_ASSERT_TRUE(tuh_mounted(CHILD_ADDR));
  TEST_ASSERT_FALSE(hub_status_polled());
  TEST_ASSERT_EQUAL(0, edpt_xfer_count);

  complete_hub_status_sequence();
  TEST_ASSERT_TRUE(hub_status_polled());
  TEST_ASSERT_EQUAL(1, edpt_xfer_count);
}
