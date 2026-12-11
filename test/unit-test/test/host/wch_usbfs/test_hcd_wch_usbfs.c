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

// usbh and OS hooks the driver links against; the endpoint-open tests reach none of them
void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) event;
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

// #4596: with the default table (one device, no hub) a device opens its control endpoint and four
// data endpoints, e.g. CDC-ACM (notification IN, bulk IN and OUT) plus a HID IN.
void test_default_table_fits_control_and_four_data_endpoints(void) {
  TEST_ASSERT_EQUAL(1, CFG_TUH_DEVICE_MAX);
  TEST_ASSERT_EQUAL(0, CFG_TUH_HUB);

  TEST_ASSERT_TRUE(open_ep(1, 0x00, TUSB_XFER_CONTROL, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 16));
  TEST_ASSERT_TRUE(open_ep(1, 0x82, TUSB_XFER_BULK, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x02, TUSB_XFER_BULK, 64, 0));
  TEST_ASSERT_TRUE(open_ep(1, 0x83, TUSB_XFER_INTERRUPT, 8, 10));

  // the table is full now
  TEST_ASSERT_FALSE(open_ep(1, 0x04, TUSB_XFER_BULK, 64, 0));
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

// #4597: USB 2.0 9.6.6 allows bInterval 1..16 for a full-speed isochronous endpoint. Periods
// longer than 128 frames are polled every 128 frames, which the spec allows (p. 75: an endpoint
// "must be prepared to handle poll rates faster than the one specified").
void test_iso_interval_9_to_16_is_accepted_and_polled_every_128_frames(void) {
  for (uint8_t i = 9; i <= 16; i++) {
    setUp();
    TEST_ASSERT_TRUE_MESSAGE(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 64, i), "bInterval 9..16 is valid");
    TEST_ASSERT_NOT_NULL(iso_in_ep());
    TEST_ASSERT_EQUAL_UINT8(128, iso_in_ep()->interval);
  }
}

void test_iso_interval_out_of_range_is_rejected(void) {
  TEST_ASSERT_FALSE(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 64, 0));
  TEST_ASSERT_FALSE(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 64, 17));
  TEST_ASSERT_NULL(iso_in_ep());
}
