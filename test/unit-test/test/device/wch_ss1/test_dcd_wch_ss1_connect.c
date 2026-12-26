/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself, against RAM registers (test/support/fake_vendor/CH56xSFR.h).
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

enum { RHPORT = 0, DEV_ADDR = 5 };

static USBSS_TypeDef usbss;

USBSS_TypeDef* test_usbss(void) {
  return &usbss;
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

bool usbd_defer_func(osal_task_func_t func, void* param, bool in_isr) {
  (void) func;
  (void) param;
  (void) in_isr;
  return true;
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
}

void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
}

static void expect_terminations(bool present) {
  TEST_ASSERT_EQUAL(present ? USBSS_LINK_CFG_RX_TERM_EN : 0, USBSS->LINK_CFG & USBSS_LINK_CFG_RX_TERM_EN);
  TEST_ASSERT_EQUAL_HEX32(present ? USBSS_LINK_INT_EN_INIT : 0, USBSS->LINK_INT_CTRL);
}

void setUp(void) {
  memset(&usbss, 0, sizeof(usbss));
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
}

void tearDown(void) {
}

void test_connect_keeps_a_connected_link(void) {
  // trained to U0 and addressed
  USBSS->LINK_CTRL = 0;
  USBSS->USB_CONTROL |= (uint32_t) DEV_ADDR << USBSS_DEV_ADDR_SHIFT;
  const USBSS_TypeDef connected = usbss;
  dcd_connect(RHPORT);
  TEST_ASSERT_EQUAL_MEMORY(&connected, &usbss, sizeof(usbss));
}

void test_connect_after_disconnect(void) {
  dcd_disconnect(RHPORT);
  expect_terminations(false);
  dcd_connect(RHPORT);
  expect_terminations(true);
}
