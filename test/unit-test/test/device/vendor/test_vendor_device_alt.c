/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// test_vendor_device's tests on the CFG_TUD_VENDOR_ALT_SETTINGS open path. That file, built into this executable,
// supplies the fixture; the runner generated from this file runs the tests declared here.

#include "unity.h"
#include "device/usbd_pvt.h"
#include "class/vendor/vendor_device.h"
TEST_SOURCE_FILE("vendor_device.c")
TEST_SOURCE_FILE("test_vendor_device.c")

TU_VERIFY_STATIC(CFG_TUD_VENDOR_ALT_SETTINGS, "test configuration");

void setUp(void);
void tearDown(void);
void test_vendor_open_rejects_out_mps_over_rx_buffer(void);
void test_vendor_open_accepts_out_mps_within_rx_buffer(void);

extern uint8_t abort_out_count;

// SET_INTERFACE cancels through usbd_edpt_abort(): a DCD can keep a receive over a stall and clear-stall
void test_vendor_set_interface_aborts_receive(void) {
  static const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
    7, TUSB_DESC_ENDPOINT, 0x01, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  };
  tusb_control_request_t const request = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = 0, .wIndex = 0, .wLength = 0
  };
  TEST_ASSERT_EQUAL(sizeof(desc), vendord_open(0, (const tusb_desc_interface_t*) desc, sizeof(desc)));
  abort_out_count = 0;
  TEST_ASSERT_TRUE(vendord_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  TEST_ASSERT_NOT_EQUAL(0, abort_out_count);
}
