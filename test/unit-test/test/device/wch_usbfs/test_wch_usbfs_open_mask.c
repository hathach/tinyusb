/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Opening, stalling or clearing an endpoint rewrites its control register with the USB interrupt masked: on V103, X035
// and CH58x the ISR updates the other direction in the same register. Built for CH32V307, which has no IN hold.

#include <string.h>

#include "unity.h"

#include "../../../../../src/portable/wch/usbfs/dcd_wch_usbfs.c"

#ifdef CH32_USBFS_H2D_IN_HOLD
#error "build this test for a part without the IN hold"
#endif

enum { RHPORT = 0, EP_OUT = 2, EP_IN = 0x82 };

USBFSD_TypeDef test_usbfsd;

static bool     masked;
static unsigned mask_count;

void NVIC_EnableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
  masked = false;
}

void NVIC_DisableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
  TEST_ASSERT_FALSE(masked); // a nested mask would end at the inner enable
  masked = true;
  mask_count++;
}

void usbd_critical_enter(bool in_isr) {
  (void) in_isr;
}

void usbd_critical_exit(bool in_isr) {
  (void) in_isr;
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

void setUp(void) {
  memset(&test_usbfsd, 0, sizeof(test_usbfsd));
  memset(&data, 0, sizeof(data));
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  masked = false;
  mask_count = 0;
}

void tearDown(void) {}

static void expect_masked_once(void) {
  TEST_ASSERT_EQUAL(1, mask_count);
  TEST_ASSERT_FALSE(masked);
  mask_count = 0;
}

static void check_endpoint(uint8_t ep_addr) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = TUSB_XFER_BULK},
    .wMaxPacketSize   = 64,
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, &desc));
  expect_masked_once();
  dcd_edpt_stall(RHPORT, ep_addr);
  expect_masked_once();
  dcd_edpt_clear_stall(RHPORT, ep_addr);
  expect_masked_once();
  TEST_ASSERT_TRUE(dcd_edpt_iso_activate(RHPORT, &desc));
  expect_masked_once();
}

void test_out_endpoint(void) {
  check_endpoint(EP_OUT);
}

void test_in_endpoint(void) {
  check_endpoint(EP_IN);
}

void test_close_all(void) {
  dcd_edpt_close_all(RHPORT);
  expect_masked_once();
}
