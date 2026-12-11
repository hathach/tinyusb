/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

// Route usbh.c's HCD calls to this suite: device close and abort are counted below, open by the shared stub, endpoint
// close lands on usbh.c's weak default, which fails, so a successful tuh_edpt_close() proves it made no HCD call.
#define hcd_device_close    counted_hcd_device_close
#define hcd_edpt_abort_xfer counted_hcd_edpt_abort_xfer
#define hcd_edpt_close      weak_hcd_edpt_close

#include "tusb.h"

// usbh.c's mutex releases (a no-op macro on OS_NONE) run a one-shot hook, standing in for another task scheduled there
static void (*unlock_hook)(void);
static bool unlock_hooked(void) {
  void (*hook)(void) = unlock_hook;
  unlock_hook = NULL;
  if (hook != NULL) {
    hook();
  }
  return true;
}
#undef osal_mutex_unlock
#define osal_mutex_unlock(_mutex_hdl) unlock_hooked()

// Include the production implementation to build a device tree and drive remove_device_tree() directly.
#include "host/usbh.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("hub.c")
TEST_SOURCE_FILE("usbh_remove_tree_callbacks.c")
TEST_SOURCE_FILE("usbh_test_hcd_stubs.c")

enum {
  RHPORT = 0,
  RHPORT_OTHER = 1,
  DEV_A  = 1,
  DEV_B  = 2,
  DEV_D  = 3,
  HUB_1  = CFG_TUH_DEVICE_MAX + 1,
  HUB_2  = CFG_TUH_DEVICE_MAX + 2,
};

TU_VERIFY_STATIC(CFG_TUH_DEVICE_MAX == 3 && CFG_TUH_HUB == 2, "tree layout needs 3 devices and 2 hubs");

static uint8_t umount_count;
static uint8_t first_umount_daddr;
static bool    connected_at_first_umount[TOTAL_DEVICES + 1];
static uint8_t umount_count_at_hcd_deinit;
static bool    umount_runs_task;
static bool    umount_runs_deinit;
static bool    event_ready_in_umount;
static uint8_t umount_sync_xfer_daddr;
static bool    umount_sync_xfer_ok;
static uint8_t setup_send_count;

static bool sync_set_feature(uint8_t daddr) {
  static const tusb_control_request_t request = {
    .bmRequestType_bit = {
      .recipient = TUSB_REQ_RCPT_DEVICE,
      .type      = TUSB_REQ_TYPE_STANDARD,
      .direction = TUSB_DIR_OUT
    },
    .bRequest = TUSB_REQ_SET_FEATURE,
  };
  tuh_xfer_t sync_xfer = { .daddr = daddr, .ep_addr = 0, .setup = &request };
  return tuh_control_xfer(&sync_xfer);
}

void remove_tree_hcd_deinit_observer(void) {
  umount_count_at_hcd_deinit = umount_count;
}

// Order of control callbacks, unmount and class close, each as (kind, value)
enum {
  EV_XFER   = 1, // value: user_data of the completed request
  EV_UMOUNT = 2, // value: daddr
  EV_CLOSE  = 3, // value: daddr
};
typedef struct {
  uint8_t       kind;
  uintptr_t     value;
  xfer_result_t result;
} event_t;
static event_t events[16];
static uint8_t event_count;

static void log_event(uint8_t kind, uintptr_t value, xfer_result_t result) {
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(events), event_count);
  events[event_count++] = (event_t){.kind = kind, .value = value, .result = result};
}

static void assert_event(uint8_t idx, uint8_t kind, uintptr_t value) {
  TEST_ASSERT_LESS_THAN(event_count, idx);
  TEST_ASSERT_EQUAL(kind, events[idx].kind);
  TEST_ASSERT_EQUAL(value, events[idx].value);
  if (kind == EV_XFER) {
    TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, events[idx].result);
  }
}

static const tusb_desc_endpoint_t bulk_in_desc = {
  .bLength          = sizeof(tusb_desc_endpoint_t),
  .bDescriptorType  = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = 0x81,
  .bmAttributes     = {.xfer = TUSB_XFER_BULK},
  .wMaxPacketSize   = 64,
  .bInterval        = 0};

extern uint8_t hcd_edpt_open_count;
static uint8_t hcd_edpt_abort_count;
static uint8_t hcd_device_close_count[TOTAL_DEVICES + 1]; // by address, dev0 included

// tuh_umount_cb() is where an application may drive tuh_task(): snapshot what it would see there
static bool umount_xfer_tried;
static bool umount_xfer_ok;
static uint8_t umount_ep_state_after_xfer;
static bool umount_edpt_open_tried;
static bool umount_edpt_open_ok;
static bool umount_edpt_close_tried;
static bool umount_edpt_close_ok;
static uint8_t umount_ep_state_after_close;
static bool umount_edpt_abort_tried;
static bool umount_edpt_abort_ok;
static uint8_t umount_ep_state_after_abort;
static uint8_t peer_close_daddr; // closed from the first tuh_umount_cb(), before its own hcd_device_close()
static bool    peer_close_ok;
static uint8_t peer_ep_state_after_close;
static uint8_t peer_abort_count;
static bool    umount_task_tried;
static bool    dev_b_configured_after_task;

void remove_tree_umount_observer(uint8_t daddr) {
  log_event(EV_UMOUNT, daddr, XFER_RESULT_INVALID);
  if (umount_xfer_tried) {
    static uint8_t buf[8];
    umount_xfer_ok             = usbh_edpt_xfer(daddr, 0x81, buf, sizeof(buf));
    umount_ep_state_after_xfer = get_device(daddr)->ep_status[1][TUSB_DIR_IN];
  }
  if (umount_edpt_open_tried) {
    umount_edpt_open_ok = tuh_edpt_open(daddr, &bulk_in_desc);
  }
  if (umount_edpt_close_tried) {
    umount_edpt_close_ok        = tuh_edpt_close(daddr, 0x81);
    umount_ep_state_after_close = get_device(daddr)->ep_status[1][TUSB_DIR_IN];
  }
  if (umount_edpt_abort_tried) {
    umount_edpt_abort_ok        = tuh_edpt_abort_xfer(daddr, 0x81);
    umount_ep_state_after_abort = get_device(daddr)->ep_status[1][TUSB_DIR_IN];
  }
  if (umount_task_tried && umount_count == 0) {
    (void) tuh_task_ext(0, false);
    dev_b_configured_after_task = get_device(DEV_B)->configured;
  }
  if (umount_count == 0) {
    if (peer_close_daddr != 0) {
      peer_close_ok             = tuh_edpt_close(peer_close_daddr, 0x81);
      peer_ep_state_after_close = get_device(peer_close_daddr)->ep_status[1][TUSB_DIR_IN];
      peer_abort_count          = hcd_edpt_abort_count;
    }
    first_umount_daddr = daddr;
    for (uint8_t addr = 1; addr <= TOTAL_DEVICES; addr++) {
      connected_at_first_umount[addr] = tuh_connected(addr);
    }
  }
  umount_count++;
  if (umount_runs_task) {
    event_ready_in_umount = tuh_task_event_ready();
    (void) tuh_task_ext(0, false);
  }
  if (umount_runs_deinit) {
    (void) tuh_deinit(RHPORT);
  }
  if (umount_sync_xfer_daddr != 0) {
    umount_sync_xfer_ok = sync_set_feature(umount_sync_xfer_daddr);
  }
}

//--------------------------------------------------------------------+
// HCD stubs
//--------------------------------------------------------------------+
bool hcd_setup_send(uint8_t rhport, uint8_t daddr, const uint8_t setup_packet[8]) {
  (void) rhport;
  (void) daddr;
  (void) setup_packet;
  setup_send_count++;
  return true;
}

void counted_hcd_device_close(uint8_t rhport, uint8_t daddr) {
  (void) rhport;
  hcd_device_close_count[daddr]++;
}

bool counted_hcd_edpt_abort_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport;
  (void) daddr;
  (void) ep_addr;
  hcd_edpt_abort_count++;
  return true;
}

//--------------------------------------------------------------------+
// Class driver observing its close
//--------------------------------------------------------------------+
static uint8_t close_daddr_filter; // only this device's close is logged; the hub driver closes every daddr too

static void fake_close(uint8_t daddr) {
  if (daddr == close_daddr_filter) {
    log_event(EV_CLOSE, daddr, XFER_RESULT_INVALID);
  }
}

static const usbh_class_driver_t fake_driver = {.name = "fake", .close = fake_close};

//--------------------------------------------------------------------+
// Control requests
//--------------------------------------------------------------------+
static const tusb_control_request_t get_status = {
  .bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_STATUS, .wValue = 0, .wIndex = 0, .wLength = 0};

typedef void (*xfer_hook_t)(const tuh_xfer_t *xfer);
static xfer_hook_t xfer_hook; // run from the next completion callback, then cleared

static void xfer_logger(tuh_xfer_t *xfer) {
  log_event(EV_XFER, xfer->user_data, xfer->result);
  xfer_hook_t hook = xfer_hook;
  xfer_hook        = NULL;
  if (hook != NULL) {
    hook(xfer);
  }
}

static bool submit(uint8_t daddr, uintptr_t tag) {
  tuh_xfer_t xfer = {
    .daddr = daddr, .ep_addr = 0, .setup = &get_status, .buffer = NULL, .complete_cb = xfer_logger, .user_data = tag};
  return tuh_control_xfer(&xfer);
}

//--------------------------------------------------------------------+
// Helpers
//--------------------------------------------------------------------+
static void attach(uint8_t daddr, uint8_t hub_addr, uint8_t hub_port) {
  usbh_device_t *dev     = get_device(daddr);
  dev->bus_info.rhport   = RHPORT;
  dev->bus_info.hub_addr = hub_addr;
  dev->bus_info.hub_port = hub_port;
  dev->connected         = 1;
  dev->addressed         = 1;
  dev->configured        = 1;
  dev->mounted           = 1;
}

static void assert_removed(uint8_t daddr) {
  const usbh_device_t *dev = get_device(daddr);
  TEST_ASSERT_FALSE(dev->connected);
  TEST_ASSERT_FALSE(dev->removing);
}

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
void setUp(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  for (uint8_t i = 0; i < TOTAL_DEVICES; i++) {
    clear_device(&_usbh_devices[i]);
  }
  _app_driver       = &fake_driver;
  _app_driver_count = 1;
  close_daddr_filter = 0;
  tu_fifo_clear(&_usbh_pending_ctrl_q);
  _usbh_controller_id = TUSB_INDEX_INVALID_8;
  event_count = 0;
  xfer_hook   = NULL;
  umount_xfer_tried = false;
  umount_xfer_ok    = false;
  umount_ep_state_after_xfer = 0xFF;
  umount_edpt_open_tried  = false;
  umount_edpt_open_ok     = false;
  umount_edpt_close_tried = false;
  umount_edpt_close_ok    = false;
  umount_ep_state_after_close = 0xFF;
  umount_edpt_abort_tried     = false;
  umount_edpt_abort_ok        = false;
  umount_ep_state_after_abort = 0xFF;
  peer_close_daddr          = 0;
  peer_close_ok             = true;
  peer_ep_state_after_close = 0xFF;
  peer_abort_count          = 0;
  umount_task_tried         = false;
  dev_b_configured_after_task = false;
  hcd_edpt_open_count  = 0;
  hcd_edpt_abort_count = 0;
  tu_memclr(hcd_device_close_count, sizeof(hcd_device_close_count));
  _usbh_data.enumerating_daddr = TUSB_INDEX_INVALID_8;

  umount_count               = 0;
  first_umount_daddr         = 0;
  umount_count_at_hcd_deinit = 0xFF;
  umount_runs_task           = false;
  umount_runs_deinit         = false;
  event_ready_in_umount      = false;
  umount_sync_xfer_daddr     = 0;
  umount_sync_xfer_ok        = false;
  setup_send_count           = 0;
  tu_memclr(connected_at_first_umount, sizeof(connected_at_first_umount));
}

void tearDown(void) {
  if (_usbh_q != NULL) {
    osal_queue_delete(_usbh_q);
    _usbh_q = NULL;
  }
  if (_usbh_daq != NULL) {
    osal_queue_delete(_usbh_daq);
    _usbh_daq = NULL;
  }
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
// unplugging a root hub: B is torn down after A, but must already read unplugged in A's unmount callback
void test_remove_root_hub_marks_siblings_before_umount_cb(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);

  remove_device_tree(RHPORT, 0, 0);

  TEST_ASSERT_EQUAL(2, umount_count);
  TEST_ASSERT_EQUAL(DEV_A, first_umount_daddr);
  TEST_ASSERT_FALSE(connected_at_first_umount[DEV_B]);
  TEST_ASSERT_FALSE(connected_at_first_umount[HUB_1]);

  assert_removed(DEV_A);
  assert_removed(DEV_B);
  assert_removed(HUB_1);
}

// unplugging a downstream hub: the devices behind it are reached on a later pass, so they must be marked up front,
// while the rest of the tree stays connected
void test_remove_nested_hub_marks_subtree_only(void) {
  attach(HUB_1, 0, 0);
  attach(HUB_2, HUB_1, 1);
  attach(DEV_D, HUB_1, 2);
  attach(DEV_A, HUB_2, 1);
  attach(DEV_B, HUB_2, 2);

  remove_device_tree(RHPORT, HUB_1, 1);

  TEST_ASSERT_EQUAL(2, umount_count);
  TEST_ASSERT_EQUAL(DEV_A, first_umount_daddr);
  TEST_ASSERT_FALSE(connected_at_first_umount[DEV_B]);
  TEST_ASSERT_FALSE(connected_at_first_umount[HUB_2]);
  TEST_ASSERT_TRUE(connected_at_first_umount[DEV_D]);
  TEST_ASSERT_TRUE(connected_at_first_umount[HUB_1]);

  assert_removed(DEV_A);
  assert_removed(DEV_B);
  assert_removed(HUB_2);
  TEST_ASSERT_TRUE(tuh_connected(DEV_D));
  TEST_ASSERT_TRUE(tuh_connected(HUB_1));
}

// Every control request of the unplugged device fails, in flight first then queued in submit order, before its
// tuh_umount_cb() and class close; another device's queued requests keep their order and still dispatch.
void test_remove_fails_device_control_xfers_before_umount_and_close(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);
  close_daddr_filter = DEV_A;

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA2));
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1));
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA3));
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB2));

  remove_device_tree(RHPORT, HUB_1, 1);

  TEST_ASSERT_EQUAL(5, event_count);
  assert_event(0, EV_XFER, 0xA1);
  assert_event(1, EV_XFER, 0xA2);
  assert_event(2, EV_XFER, 0xA3);
  assert_event(3, EV_UMOUNT, DEV_A);
  assert_event(4, EV_CLOSE, DEV_A);
  assert_removed(DEV_A);

  TEST_ASSERT_EQUAL(2, control_xfer_pending_count());
  control_xfer_dispatch_pending();
  TEST_ASSERT_EQUAL(DEV_B, _usbh_data.ctrl_xfer_info.daddr);
  TEST_ASSERT_EQUAL(0xB1, _usbh_data.ctrl_xfer_info.user_data);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
}

// Another device's transfer in flight is left untouched while the unplugged device's queued requests fail
void test_remove_keeps_other_device_xfer_in_flight(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);

  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1));
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA2));

  remove_device_tree(RHPORT, HUB_1, 1);

  TEST_ASSERT_EQUAL(3, event_count);
  assert_event(0, EV_XFER, 0xA1);
  assert_event(1, EV_XFER, 0xA2);
  assert_event(2, EV_UMOUNT, DEV_A);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(DEV_B, _usbh_data.ctrl_xfer_info.daddr);
  TEST_ASSERT_EQUAL(0xB1, _usbh_data.ctrl_xfer_info.user_data);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

static bool resubmit_a_ok;
static bool submit_b_ok;
static bool sync_b_ok;

static void resubmit_from_cancel(const tuh_xfer_t *xfer) {
  (void) xfer;
  resubmit_a_ok = submit(DEV_A, 0xA9);
  submit_b_ok   = submit(DEV_B, 0xB9);
  tuh_xfer_t sync_xfer = {.daddr = DEV_B, .ep_addr = 0, .setup = &get_status, .complete_cb = NULL};
  sync_b_ok = tuh_control_xfer(&sync_xfer);
}

// A cancel callback cannot queue for the closed device, nor wait on a blocking request; another device's request
// takes the freed slot
void test_remove_cancel_callback_resubmit(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA2));
  resubmit_a_ok = true;
  xfer_hook     = resubmit_from_cancel;

  remove_device_tree(RHPORT, HUB_1, 1);

  TEST_ASSERT_FALSE(resubmit_a_ok);
  TEST_ASSERT_TRUE(submit_b_ok);
  TEST_ASSERT_FALSE(sync_b_ok);
  assert_event(0, EV_XFER, 0xA1);
  assert_event(1, EV_XFER, 0xA2);
  TEST_ASSERT_EQUAL(DEV_B, _usbh_data.ctrl_xfer_info.daddr);
  TEST_ASSERT_EQUAL(0xB9, _usbh_data.ctrl_xfer_info.user_data);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

static void submit_then_abort_from_cancel(const tuh_xfer_t *xfer) {
  (void) xfer;
  submit_b_ok = submit(DEV_B, 0xB9);
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DEV_B, 0));
}

// an abort from a cancel callback loads nothing: the removed device's queued request stays in the FIFO the cancel
// drains, and fails before the device is unmounted
void test_remove_cancel_callback_abort_loads_nothing(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA2));
  xfer_hook = submit_then_abort_from_cancel;
  _usbh_controller_id = RHPORT; // tuh_inited(): tuh_edpt_abort_xfer() refuses before init

  remove_device_tree(RHPORT, HUB_1, 1);
  _usbh_controller_id = TUSB_INDEX_INVALID_8;

  TEST_ASSERT_TRUE(submit_b_ok);
  TEST_ASSERT_EQUAL(4, event_count);
  assert_event(0, EV_XFER, 0xA1);
  TEST_ASSERT_EQUAL(0xB9, events[1].value);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, events[1].result);
  assert_event(2, EV_XFER, 0xA2);
  assert_event(3, EV_UMOUNT, DEV_A);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

static bool unlock_abort_ok;

static void abort_a_at_unlock(void) {
  unlock_abort_ok = tuh_edpt_abort_xfer(DEV_A, 0);
}

// another task aborting while the dispatcher fails a removed device's loaded request finds it already out of the slot:
// the next request is neither aborted nor failed in its place, and is sent
void test_stale_dispatch_takes_request_before_unlock(void) {
  attach(DEV_A, 0, 0);
  attach(DEV_B, 0, 0);
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA2));
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1));
  control_xfer_complete(DEV_A, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, _usbh_data.ctrl_xfer_info.stage);
  get_device(DEV_A)->connected = 0; // removed, its cancel not run yet

  event_count     = 0;
  unlock_abort_ok = true;
  unlock_hook     = abort_a_at_unlock;
  _usbh_controller_id = RHPORT; // tuh_inited(): tuh_edpt_abort_xfer() refuses before init
  control_xfer_dispatch_pending();
  _usbh_controller_id = TUSB_INDEX_INVALID_8;

  TEST_ASSERT_FALSE(unlock_abort_ok);
  TEST_ASSERT_EQUAL(1, event_count);
  assert_event(0, EV_XFER, 0xA2);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(DEV_B, _usbh_data.ctrl_xfer_info.daddr);
  TEST_ASSERT_EQUAL(0xB1, _usbh_data.ctrl_xfer_info.user_data);
}

static void drive_task_from_cancel(const tuh_xfer_t *xfer) {
  (void) xfer;
  (void) tuh_task_ext(0, false);
}

// A cancel callback driving tuh_task() dispatches nothing: the queued request still fails through the cancel
void test_remove_cancel_callback_drives_task(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);
  _usbh_controller_id = RHPORT; // tuh_inited(), so tuh_task() would run

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA2));
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1));
  xfer_hook = drive_task_from_cancel;

  remove_device_tree(RHPORT, HUB_1, 1);
  _usbh_controller_id = TUSB_INDEX_INVALID_8;

  assert_event(0, EV_XFER, 0xA1);
  assert_event(1, EV_XFER, 0xA2);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
}

static uint8_t event_func_count;

static void count_event_func(void* param) {
  (void) param;
  event_func_count++;
}

// init usbh far enough for tuh_task() to run, with one function-call event queued
static void queue_func_event(void) {
  _usbh_controller_id = RHPORT;
  _usbh_q             = osal_queue_create(&_usbh_qdef);
  TEST_ASSERT_NOT_NULL(_usbh_q);
  const hcd_event_t func_event = {
    .rhport = RHPORT, .event_id = USBH_EVENT_FUNC_CALL, .func_call = {.func = count_event_func, .param = NULL}};
  TEST_ASSERT_TRUE(osal_queue_send(_usbh_q, &func_event, false));
}

static bool event_ready_in_cancel;
static bool event_ready_drained;

// as an application would wait in a callback without an RTOS; bounded so a regression fails instead of hanging
static void drain_task_from_cancel(const tuh_xfer_t *xfer) {
  (void) xfer;
  event_ready_in_cancel = tuh_task_event_ready();
  uint8_t rounds = 0;
  while (tuh_task_event_ready() && rounds < 4) {
    (void) tuh_task_ext(0, false);
    rounds++;
  }
  event_ready_drained = !tuh_task_event_ready();
}

// A cancel callback draining with while (tuh_task_event_ready()) tuh_task() must end: tuh_task() processes nothing
// there, neither the queued event nor another device's queued request
void test_remove_cancel_callback_event_ready_is_false(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);
  queue_func_event();
  event_func_count      = 0;
  event_ready_in_cancel = true;
  event_ready_drained   = false;

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1));
  xfer_hook = drain_task_from_cancel;

  remove_device_tree(RHPORT, HUB_1, 1);

  assert_event(0, EV_XFER, 0xA1);
  TEST_ASSERT_FALSE(event_ready_in_cancel);
  TEST_ASSERT_TRUE(event_ready_drained);
  TEST_ASSERT_EQUAL(0, event_func_count);
  TEST_ASSERT_TRUE(tuh_task_event_ready()); // after the cancel, the queued event is reported again
}

// dev0 unplugged while enumerating: its queued request fails with the one in flight
void test_remove_dev0_fails_queued_xfers(void) {
  _usbh_data.enumerating_daddr = 0;
  _usbh_data.dev0_bus.rhport   = RHPORT;

  TEST_ASSERT_TRUE(submit(0, 0x01)); // in flight
  TEST_ASSERT_TRUE(submit(0, 0x02));

  hcd_event_t event = {.rhport = RHPORT, .event_id = HCD_EVENT_DEVICE_REMOVE};
  process_remove_event(&event);

  TEST_ASSERT_EQUAL(2, event_count);
  assert_event(0, EV_XFER, 0x01);
  assert_event(1, EV_XFER, 0x02);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_FALSE(tuh_connected(0));
}

// The HCD closed the device before tuh_umount_cb(): a transfer started from it, e.g. a class advancing a command whose
// completion the callback delivered, is refused and its claim ended
void test_remove_refuses_endpoint_xfer_from_umount_cb(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  umount_xfer_tried = true;
  umount_xfer_ok    = true;
  get_device(DEV_A)->ep_status[1][TUSB_DIR_IN] = TU_EDPT_STATE_CLAIMED;

  remove_device_tree(RHPORT, HUB_1, 1);

  assert_event(0, EV_UMOUNT, DEV_A);
  TEST_ASSERT_FALSE(umount_xfer_ok);
  TEST_ASSERT_EQUAL(0, umount_ep_state_after_xfer);
  assert_removed(DEV_A);
}

static bool cancel_edpt_open_ok;

static void open_from_cancel(const tuh_xfer_t *xfer) {
  cancel_edpt_open_ok = tuh_edpt_open(xfer->daddr, &bulk_in_desc);
}

// The HCD closed the device before its control callbacks and tuh_umount_cb(): an endpoint opened from either, e.g. a
// class reconfiguring after a failed request, would never be freed, so it is refused before the HCD
void test_remove_refuses_edpt_open_from_cancel_and_umount_cb(void) {
  _usbh_controller_id = RHPORT; // tuh_inited(): endpoint open and close refuse before init
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  TEST_ASSERT_TRUE(tuh_edpt_open(DEV_A, &bulk_in_desc));
  TEST_ASSERT_EQUAL(1, hcd_edpt_open_count);

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  cancel_edpt_open_ok    = true;
  xfer_hook              = open_from_cancel;
  umount_edpt_open_tried = true;
  umount_edpt_open_ok    = true;

  remove_device_tree(RHPORT, HUB_1, 1);

  assert_event(0, EV_XFER, 0xA1);
  TEST_ASSERT_FALSE(cancel_edpt_open_ok);
  TEST_ASSERT_FALSE(umount_edpt_open_ok);
  TEST_ASSERT_EQUAL(1, hcd_edpt_open_count);
  assert_removed(DEV_A);
}

// tuh_edpt_close() from tuh_umount_cb() releases usbh's endpoint state and succeeds without reaching the HCD, which
// already closed the endpoint in hcd_device_close()
void test_remove_edpt_close_from_umount_cb_skips_hcd(void) {
  _usbh_controller_id = RHPORT; // tuh_inited(): endpoint open and close refuse before init
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  get_device(DEV_A)->ep_status[1][TUSB_DIR_IN] = TU_EDPT_STATE_CLAIMED | TU_EDPT_STATE_BUSY;
  umount_edpt_close_tried = true;

  remove_device_tree(RHPORT, HUB_1, 1);

  TEST_ASSERT_TRUE(umount_edpt_close_ok);
  TEST_ASSERT_EQUAL(0, umount_ep_state_after_close);
  TEST_ASSERT_EQUAL(0, hcd_edpt_abort_count);
  assert_removed(DEV_A);
}

// tuh_edpt_abort_xfer() from tuh_umount_cb() on a busy endpoint releases it without reaching the HCD: hcd_device_close()
// already dropped the endpoint and its transfer, and an HCD such as stm32_fsdev asserts on the failed lookup
void test_remove_edpt_abort_from_umount_cb_skips_hcd(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  get_device(DEV_A)->ep_status[1][TUSB_DIR_IN] = TU_EDPT_STATE_CLAIMED | TU_EDPT_STATE_BUSY;
  umount_edpt_abort_tried = true;

  remove_device_tree(RHPORT, HUB_1, 1);

  TEST_ASSERT_TRUE(umount_edpt_abort_ok);
  TEST_ASSERT_EQUAL(0, umount_ep_state_after_abort);
  TEST_ASSERT_EQUAL(0, hcd_edpt_abort_count);
  assert_removed(DEV_A);
}

// A sibling marked for removal but not yet closed in the HCD: tuh_edpt_close() on it from another device's
// tuh_umount_cb() releases usbh's state only, and its own hcd_device_close() follows in the same removal
void test_remove_edpt_close_of_unclosed_sibling_skips_hcd(void) {
  _usbh_controller_id = RHPORT; // tuh_inited(): endpoint open and close refuse before init
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);
  get_device(DEV_B)->ep_status[1][TUSB_DIR_IN] = TU_EDPT_STATE_CLAIMED | TU_EDPT_STATE_BUSY;
  peer_close_daddr = DEV_B;

  remove_device_tree(RHPORT, 0, 0);

  TEST_ASSERT_EQUAL(DEV_A, first_umount_daddr);
  TEST_ASSERT_EQUAL(0, peer_abort_count);
  TEST_ASSERT_EQUAL(0, peer_ep_state_after_close);
  TEST_ASSERT_TRUE(peer_close_ok);
  TEST_ASSERT_EQUAL(1, hcd_device_close_count[DEV_A]);
  TEST_ASSERT_EQUAL(1, hcd_device_close_count[DEV_B]);
  TEST_ASSERT_EQUAL(1, hcd_device_close_count[HUB_1]);
  assert_removed(DEV_A);
  assert_removed(DEV_B);
}

static uint8_t event_func_count_in_stale_cb;

static void drive_task_from_stale_cb(const tuh_xfer_t *xfer) {
  if (xfer->user_data != 0xB1) {
    xfer_hook = drive_task_from_stale_cb; // not the request failed from dispatch yet
    return;
  }
  (void) tuh_task_ext(0, false);
  event_func_count_in_stale_cb = event_func_count;
}

// A queued request of a removing device failed from dispatch, itself reached through another device's
// tuh_umount_cb() driving tuh_task(): its callback driving tuh_task() must process no event
void test_remove_stale_dispatch_callback_drives_task(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);
  queue_func_event();
  _usbh_daq = osal_queue_create(&_usbh_daqdef);
  TEST_ASSERT_NOT_NULL(_usbh_daq);
  event_func_count             = 0;
  event_func_count_in_stale_cb = 0xFF;

  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1)); // queued, failed from dispatch in DEV_A's tuh_umount_cb()
  xfer_hook         = drive_task_from_stale_cb;
  umount_task_tried = true;

  remove_device_tree(RHPORT, 0, 0);
  _usbh_controller_id = TUSB_INDEX_INVALID_8;

  TEST_ASSERT_EQUAL(0, event_func_count_in_stale_cb);
  assert_removed(DEV_A);
  assert_removed(DEV_B);
}

// A device enumerating behind the unplugged hub, its SET_CONFIGURATION status stage completing from a sibling's
// tuh_umount_cb() driving tuh_task(): enumeration must stop there, not configure and mount a device being torn down
void test_remove_enumerating_device_set_config_ack_from_umount_task(void) {
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  attach(DEV_B, HUB_1, 2);
  get_device(DEV_B)->configured = 0;
  get_device(DEV_B)->mounted    = 0;
  _usbh_controller_id          = RHPORT; // tuh_inited(), so tuh_task() would run
  _usbh_q                      = osal_queue_create(&_usbh_qdef);
  TEST_ASSERT_NOT_NULL(_usbh_q);
  _usbh_data.enumerating_daddr = DEV_B;
  _usbh_data.dev0_bus          = (tuh_bus_info_t) {.rhport = RHPORT, .hub_addr = HUB_1, .hub_port = 2};

  // a configuration without interfaces: without the stop, enumeration would complete and mount DEV_B
  static const tusb_desc_configuration_t desc_cfg = {
    .bLength = sizeof(tusb_desc_configuration_t), .bDescriptorType = TUSB_DESC_CONFIGURATION,
    .wTotalLength = sizeof(tusb_desc_configuration_t), .bConfigurationValue = 1};
  memcpy(_usbh_epbuf.ctrl, &desc_cfg, sizeof(desc_cfg));
  static const tusb_control_request_t set_config = {
    .bmRequestType = 0x00, .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1, .wIndex = 0, .wLength = 0};
  _usbh_epbuf.request = set_config;
  usbh_ctrl_xfer_info_t *ctrl_info = &_usbh_data.ctrl_xfer_info;
  ctrl_info->daddr       = DEV_B;
  ctrl_info->stage       = CONTROL_STAGE_ACK;
  ctrl_info->complete_cb = process_enumeration;
  ctrl_info->user_data   = enum_ud(ENUM_CONFIG_DRIVER);
  hcd_event_xfer_complete(DEV_B, 0x80, 0, XFER_RESULT_SUCCESS, false);
  umount_task_tried = true;

  remove_device_tree(RHPORT, HUB_1, 0);
  _usbh_controller_id = TUSB_INDEX_INVALID_8;

  TEST_ASSERT_EQUAL(1, umount_count); // DEV_A only: DEV_B was never mounted
  TEST_ASSERT_EQUAL(DEV_A, first_umount_daddr);
  TEST_ASSERT_FALSE(dev_b_configured_after_task);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, ctrl_info->stage); // the ACK was delivered, not cancelled later
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.enumerating_daddr);
  assert_removed(DEV_A);
  assert_removed(DEV_B);
}

// tuh_deinit() tears its devices down as an unplug does, before hcd_deinit(): umount and class close see a live HCD
void test_deinit_removes_devices_before_hcd_deinit(void) {
  _usbh_controller_id = RHPORT;
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_EQUAL(1, umount_count);
  TEST_ASSERT_EQUAL(1, umount_count_at_hcd_deinit);
  assert_removed(DEV_A);
  assert_removed(HUB_1);
  TEST_ASSERT_FALSE(tuh_inited());
}

// an unmount callback running tuh_task() during tuh_deinit() must not process a queued removal of the same port,
// which would unmount and close again the device being torn down
void test_deinit_umount_task_skips_queued_removal(void) {
  _usbh_controller_id = RHPORT;
  _usbh_q             = osal_queue_create(&_usbh_qdef);
  attach(DEV_A, 0, 0);
  hcd_event_device_remove(RHPORT, false);
  umount_runs_task = true;

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_EQUAL(1, umount_count);
  TEST_ASSERT_FALSE(event_ready_in_umount); // a drain loop on tuh_task_event_ready() must end
  assert_removed(DEV_A);
}

// tuh_deinit() from an unmount callback during tuh_deinit() must not remove the device being torn down again
void test_deinit_from_umount_cb_is_ignored(void) {
  _usbh_controller_id = RHPORT;
  attach(DEV_A, 0, 0);
  umount_runs_deinit = true;

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_EQUAL(1, umount_count);
  TEST_ASSERT_EQUAL(1, umount_count_at_hcd_deinit);
  assert_removed(DEV_A);
}

// an address 0 enumeration on the port goes with it: no control transfer to dev0 may reach the stopped controller
void test_deinit_closes_enumerating_dev0(void) {
  _usbh_controller_id          = RHPORT;
  _usbh_data.enumerating_daddr = 0;
  _usbh_data.dev0_bus.rhport   = RHPORT;

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_FALSE(tuh_connected(0));
}

// an application closing an endpoint of a device tuh_deinit() removed must not reach the stopped controller
void test_edpt_close_after_deinit_is_refused(void) {
  _usbh_controller_id = RHPORT;
  attach(DEV_A, 0, 0);
  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_FALSE(tuh_edpt_close(DEV_A, 0x81));
}

void test_edpt_open_before_init_is_refused(void) {
  _usbh_controller_id = TUSB_INDEX_INVALID_8;
  attach(DEV_A, 0, 0);

  TEST_ASSERT_FALSE(tuh_edpt_open(DEV_A, &bulk_in_desc));
  TEST_ASSERT_EQUAL(0, hcd_edpt_open_count);
}

// an application opening an endpoint after tuh_deinit() must not reach the stopped controller
void test_edpt_open_after_deinit_is_refused(void) {
  _usbh_controller_id = RHPORT;
  attach(DEV_A, 0, 0);
  TEST_ASSERT_TRUE(tuh_edpt_open(DEV_A, &bulk_in_desc));
  TEST_ASSERT_EQUAL(1, hcd_edpt_open_count);
  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_FALSE(tuh_edpt_open(DEV_A, &bulk_in_desc));
  TEST_ASSERT_EQUAL(1, hcd_edpt_open_count);
}

static bool dev0_cb_xfer_ok;
static bool dev0_cb_dev_a_connected;
static bool dev0_cb_hub_connected;

static void dev0_fail_cb_sync_xfer(tuh_xfer_t *xfer) {
  (void) xfer;
  dev0_cb_dev_a_connected = tuh_connected(DEV_A);
  dev0_cb_hub_connected   = tuh_connected(HUB_1);
  dev0_cb_xfer_ok         = sync_set_feature(DEV_A);
}

// dev0's failed control transfer completes during tuh_deinit(): its callback must already see the port's addressed
// devices as unplugged, since a sync transfer to one could never complete while the task loop is skipped
void test_deinit_dev0_cb_sees_port_devices_removing(void) {
  _usbh_controller_id = RHPORT;
  attach(HUB_1, 0, 0);
  attach(DEV_A, HUB_1, 1);
  _usbh_data.enumerating_daddr = 0;
  _usbh_data.dev0_bus = (tuh_bus_info_t) { .rhport = RHPORT, .hub_addr = HUB_1, .hub_port = 2 };
  _usbh_data.ctrl_xfer_info.daddr       = 0;
  _usbh_data.ctrl_xfer_info.stage       = CONTROL_STAGE_DATA;
  _usbh_data.ctrl_xfer_info.complete_cb = dev0_fail_cb_sync_xfer;
  dev0_cb_xfer_ok         = true;
  dev0_cb_dev_a_connected = true;
  dev0_cb_hub_connected   = true;

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_FALSE(dev0_cb_dev_a_connected);
  TEST_ASSERT_FALSE(dev0_cb_hub_connected);
  TEST_ASSERT_FALSE(dev0_cb_xfer_ok);
  TEST_ASSERT_EQUAL(1, hcd_device_close_count[0]);
  TEST_ASSERT_EQUAL(1, hcd_device_close_count[DEV_A]);
  TEST_ASSERT_EQUAL(1, hcd_device_close_count[HUB_1]);
  assert_removed(DEV_A);
  assert_removed(HUB_1);
}

// tuh_deinit() of the last port fails a request a completion loaded into the slot for a device on another port, as it
// does a queued one: its caller, possibly a blocking one, is not stranded
void test_deinit_fails_loaded_xfer_of_other_port(void) {
  _usbh_controller_id = RHPORT;
  attach(DEV_A, 0, 0);
  attach(DEV_B, 0, 0);
  get_device(DEV_B)->bus_info.rhport = RHPORT_OTHER;
  TEST_ASSERT_TRUE(submit(DEV_A, 0xA1)); // in flight
  TEST_ASSERT_TRUE(submit(DEV_B, 0xB1));
  control_xfer_complete(DEV_A, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(USBH_CONTROL_STAGE_LOADED, _usbh_data.ctrl_xfer_info.stage);

  event_count = 0;
  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, events[event_count - 1].result);
  TEST_ASSERT_EQUAL(0xB1, events[event_count - 1].value);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

// a sync transfer from an unmount callback during tuh_deinit() to a device still connected elsewhere could never
// complete, since the task loop it polls is skipped: it must be refused before reaching the controller
void test_deinit_umount_sync_xfer_is_refused(void) {
  _usbh_controller_id = RHPORT;
  attach(DEV_A, 0, 0);
  attach(DEV_B, 0, 0);
  get_device(DEV_B)->bus_info.rhport = RHPORT_OTHER;
  umount_sync_xfer_daddr = DEV_B;
  umount_sync_xfer_ok    = true;

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_EQUAL(1, umount_count);
  TEST_ASSERT_FALSE(umount_sync_xfer_ok);
  TEST_ASSERT_EQUAL(0, setup_send_count);
  assert_removed(DEV_A);
  TEST_ASSERT_TRUE(tuh_connected(DEV_B));
}
