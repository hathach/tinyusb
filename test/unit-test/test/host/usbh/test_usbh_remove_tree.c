/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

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

extern uint8_t hcd_edpt_open_count;

static const tusb_desc_endpoint_t bulk_in_desc = {
  .bLength          = sizeof(tusb_desc_endpoint_t),
  .bDescriptorType  = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = 0x81,
  .bmAttributes     = { .xfer = TUSB_XFER_BULK },
  .wMaxPacketSize   = 64,
};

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

// tuh_umount_cb() is where an application may drive tuh_task(): snapshot what it would see there
void remove_tree_umount_observer(uint8_t daddr) {
  if (umount_count == 0) {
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
  _app_driver       = NULL;
  _app_driver_count = 0;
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
  hcd_edpt_open_count        = 0;
  tu_memclr(connected_at_first_umount, sizeof(connected_at_first_umount));
}

void tearDown(void) {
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
  assert_removed(DEV_A);
  assert_removed(HUB_1);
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
