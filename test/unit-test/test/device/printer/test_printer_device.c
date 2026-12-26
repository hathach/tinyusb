/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// printerd_open(): an interface with only a Bulk OUT keeps its slot when the next one opens, one without it is refused

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("printer_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

TU_VERIFY_STATIC(CFG_TUD_PRINTER == 2, "two interfaces, each needs its own slot");

enum { ITF_LEN = 9, EP_LEN = 7, DESC_LEN = ITF_LEN + EP_LEN };

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return NULL; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

void setUp(void) {
  ep0_test_init();
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  host_bus_reset();
}

void tearDown(void) {}

static uint16_t open_single(uint8_t itf_num, uint8_t ep_addr) {
  const uint8_t desc[DESC_LEN] = {
    ITF_LEN, TUSB_DESC_INTERFACE, itf_num, 0, 1, TUSB_CLASS_PRINTER, 1, 1, 0,
    EP_LEN, TUSB_DESC_ENDPOINT, ep_addr, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  };
  return printerd_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc));
}

static void expect_two_out_only(uint8_t ep1, uint8_t ep2) {
  TEST_ASSERT_EQUAL(DESC_LEN, open_single(0, ep1));
  TEST_ASSERT_EQUAL(DESC_LEN, open_single(1, ep2));
  TEST_ASSERT_TRUE(printerd_xfer_cb(RHPORT, ep1, XFER_RESULT_SUCCESS, 4));
  TEST_ASSERT_TRUE(printerd_xfer_cb(RHPORT, ep2, XFER_RESULT_SUCCESS, 4));
}

void test_open_two_out_only_interfaces(void) {
  expect_two_out_only(0x01, 0x02);
}

void test_bus_reset_frees_the_slots(void) {
  expect_two_out_only(0x01, 0x02);
  TEST_ASSERT_EQUAL(0, open_single(2, 0x03)); // both are taken
  host_bus_reset();
  expect_two_out_only(0x03, 0x04);
}

// Bulk OUT is mandatory
void test_open_refuses_in_only_interface(void) {
  TEST_ASSERT_EQUAL(0, open_single(0, 0x81));
}
