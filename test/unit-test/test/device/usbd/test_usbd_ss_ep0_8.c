/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// A SuperSpeed build with an 8-byte USB2 EP0 (project.yml sets CFG_TUD_ENDPOINT0_SIZE=8): the first, unaddressed
// GET_DESCRIPTOR(Device) is cut to one EP0 packet only on a USB2 link; a SuperSpeed link (EP0 512) gets all 18 bytes.

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")

#include "mock_dcd.h"
#include "mock_msc_device.h"

#if !CFG_TUD_SPEED_SUPER || CFG_TUD_ENDPOINT0_SIZE != 8
#error "test_usbd_ss_ep0_8 needs a SuperSpeed build with CFG_TUD_ENDPOINT0_SIZE=8 (project.yml :defines:)"
#endif

enum { EDPT_CTRL_OUT = 0x00, EDPT_CTRL_IN = 0x80 };

static const uint8_t rhport = 0;

static const tusb_desc_device_t desc_device_ss = {
  .bLength = sizeof(tusb_desc_device_t),
  .bDescriptorType = TUSB_DESC_DEVICE,
  .bcdUSB = 0x0320,
  .bMaxPacketSize0 = 9, // exponent: 2^9 = 512
  .idVendor = 0xCafe,
  .idProduct = 0xCafe,
  .bNumConfigurations = 1
};

static const tusb_desc_device_t desc_device_fs = {
  .bLength = sizeof(tusb_desc_device_t),
  .bDescriptorType = TUSB_DESC_DEVICE,
  .bcdUSB = 0x0200,
  .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
  .idVendor = 0xCafe,
  .idProduct = 0xCafe,
  .bNumConfigurations = 1
};

static const tusb_control_request_t req_get_desc_device = {
  .bmRequestType = 0x80,
  .bRequest = TUSB_REQ_GET_DESCRIPTOR,
  .wValue = (TUSB_DESC_DEVICE << 8),
  .wIndex = 0x0000,
  .wLength = 64
};

uint32_t tusb_time_millis_api(void) {
  return 0;
}

uint8_t const* tud_descriptor_device_cb(void) {
  return (uint8_t const*) (tud_speed_get() == TUSB_SPEED_SUPER ? &desc_device_ss : &desc_device_fs);
}

uint8_t const* tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return NULL;
}

uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

void setUp(void) {
  dcd_int_disable_Ignore();
  dcd_int_enable_Ignore();
  dcd_edpt0_setup_begin_IgnoreAndReturn(true);

  if (!tud_inited()) {
    tusb_rhport_init_t dev_init = { .role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO };
    mscd_init_Expect();
    dcd_init_ExpectAndReturn(0, &dev_init, true);
    tusb_init(0, &dev_init);
  }
}

void tearDown(void) {}

static void bus_reset(tusb_speed_t speed) {
  mscd_reset_Expect(0);
  dcd_event_bus_reset(rhport, speed, false);
  tud_task();
}

static void get_device_descriptor(const tusb_desc_device_t* desc, uint16_t data_len) {
  dcd_event_setup_received(rhport, (uint8_t const*) &req_get_desc_device, false);

  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, (uint8_t*) (uintptr_t) desc, data_len, data_len, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, data_len, 0, false);

  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  // the one-packet reply rewrites the request's wLength to the packet size
  tusb_control_request_t status_req = req_get_desc_device;
  if (data_len < sizeof(tusb_desc_device_t)) {
    status_req.wLength = data_len;
  }
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &status_req, 1);

  tud_task();
}

void test_superspeed_link_returns_whole_device_descriptor(void) {
  bus_reset(TUSB_SPEED_SUPER);
  get_device_descriptor(&desc_device_ss, sizeof(tusb_desc_device_t));
}

void test_usb2_link_returns_one_ep0_packet(void) {
  bus_reset(TUSB_SPEED_FULL); // 8-byte EP0 is full-speed only
  get_device_descriptor(&desc_device_fs, CFG_TUD_ENDPOINT0_SIZE);
}
