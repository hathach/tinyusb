/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself, against RAM registers (test/support/fake_vendor/ch32v20x.h).
#include "../../../../../src/portable/wch/usbfs/hcd_wch_usbfs.c"

USBFSH_TypeDef test_usbfsh;

void NVIC_EnableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void NVIC_DisableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

// usbh and OS hooks the driver links against
static unsigned event_count;

void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) event;
  event_count++;
  (void) in_isr;
}

bool tuh_bus_info_get(uint8_t daddr, tuh_bus_info_t* bus_info) {
  (void) daddr;
  (void) bus_info;
  return false;
}

void tusb_time_delay_ms_api(uint32_t ms) {
  (void) ms;
}

void setUp(void) {
  memset(&test_usbfsh, 0, sizeof(test_usbfsh));
  memset(&_hcd, 0, sizeof(_hcd));
  _hcd.cur_idx = -1;
  event_count  = 0;
}

void tearDown(void) {
}

static bool open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t xfer, uint16_t mps, uint8_t interval) {
  tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = xfer},
    .wMaxPacketSize   = mps,
    .bInterval        = interval,
  };
  return hcd_edpt_open(0, daddr, &desc);
}

//--------------------------------------------------------------------+
// Endpoint table
//--------------------------------------------------------------------+

// #4596: with the default table (one device, no hub) a device opens its control endpoint and six
// data endpoints, as with max3421, e.g. CDC-ACM (notification IN, bulk IN and OUT), a HID IN and
// MSC (bulk IN and OUT).
void test_default_table_fits_control_and_six_data_endpoints(void) {
  TEST_ASSERT_EQUAL(1, CFG_TUH_DEVICE_MAX);
  TEST_ASSERT_EQUAL(0, CFG_TUH_HUB);

  TEST_ASSERT_TRUE(open_ep(1, 0x00, TUSB_XFER_CONTROL, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 16));
  TEST_ASSERT_TRUE(open_ep(1, 0x82, TUSB_XFER_BULK, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x02, TUSB_XFER_BULK, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x83, TUSB_XFER_INTERRUPT, 8, 10));
  TEST_ASSERT_TRUE(open_ep(1, 0x84, TUSB_XFER_BULK, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x04, TUSB_XFER_BULK, 64, 0));

  // the table is full now
  TEST_ASSERT_FALSE(open_ep(1, 0x05, TUSB_XFER_BULK, 64, 0));
}

//--------------------------------------------------------------------+
// Isochronous bInterval
//--------------------------------------------------------------------+

static hcd_ep_t *iso_in_ep(void) {
  return ep_find(1, 1, TUSB_DIR_IN);
}

void test_iso_interval_1_to_8_is_exponent(void) {
  for (uint8_t i = 1; i <= 8; i++) {
    setUp();
    TEST_ASSERT_TRUE(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 64, i));
    TEST_ASSERT_NOT_NULL(iso_in_ep());
    TEST_ASSERT_EQUAL_UINT8(1u << (i - 1), iso_in_ep()->interval);
  }
}

// By design (#4597): a period above 128 frames does not fit the driver's interval, and clamping
// it would poll the endpoint faster than its descriptor declares, so bInterval 9..16 is refused
// like an invalid 0 or 17.
void test_iso_interval_0_or_above_8_is_rejected(void) {
  uint8_t const rejected[] = {0, 9, 16, 17};
  for (size_t i = 0; i < TU_ARRAY_SIZE(rejected); i++) {
    setUp();
    TEST_ASSERT_FALSE(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 64, rejected[i]));
    TEST_ASSERT_NULL(iso_in_ep());
  }
}

//--------------------------------------------------------------------+
// Abort
//--------------------------------------------------------------------+

// #4178: only a transfer the driver still has is aborted. The event of a completed one is already queued, and usbh must
// not release the endpoint before it.
void test_abort_reports_whether_a_transfer_was_active(void) {
  static uint8_t buf[8];
  TEST_ASSERT_TRUE(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 1));
  TEST_ASSERT_FALSE(hcd_edpt_abort_xfer(0, 1, 0x81)); // nothing submitted yet

  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  TEST_ASSERT_FALSE(hcd_edpt_abort_xfer(0, 1, 0x81)); // already aborted
  TEST_ASSERT_EQUAL(0, event_count);

  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  xfer_complete((int8_t) (ep_find(1, 1, TUSB_DIR_IN) - _hcd.ep), XFER_RESULT_SUCCESS, true);
  TEST_ASSERT_EQUAL(1, event_count);
  TEST_ASSERT_FALSE(hcd_edpt_abort_xfer(0, 1, 0x81));
}
