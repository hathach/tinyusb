/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"
#include "portable/wch/ch56x_usbhs/dcd_ch56x.h"

// Treat the host's aligned buffer as RAMX, independent of its address.
#define ch56x_is_dma_capable(buf) (((uintptr_t)(buf) & 15u) == 0)
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

USBSS_TypeDef test_usbss;
static TU_ATTR_ALIGNED(16) uint8_t buffer[5 * 1024 + 1];
static uint8_t limit;

uint8_t usbd_edpt_max_burst(uint8_t ep_addr) {
  (void) ep_addr;
  return limit;
}

void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) { (void) in_isr; }

bool usbd_defer_func(osal_task_func_t func, void* param, bool in_isr) {
  (void) func;
  (void) param;
  (void) in_isr;
  return true;
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_EQUAL(DCD_EVENT_XFER_COMPLETE, event->event_id);
  TEST_ASSERT_EQUAL(5 * 1024, event->xfer_complete.len);
}

void setUp(void) {
  tu_memclr(&test_usbss, sizeof(test_usbss));
  tu_memclr(xfer_status, sizeof(xfer_status));
  _pool_brk = 0;
}

void tearDown(void) {}

static void check_bursts(uint8_t ep_addr, uint8_t* buf, uint8_t packets, const uint8_t* expected, size_t count) {
  const tusb_desc_endpoint_t desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = {.xfer = TUSB_XFER_BULK}, .wMaxPacketSize = 1024
  };
  const bool in = tu_edpt_dir(ep_addr) == TUSB_DIR_IN;
  limit = packets;
  TEST_ASSERT_TRUE(dcd_edpt_open(0, &desc));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(0, ep_addr, buf, 5 * 1024, false));
  limit = 4; // Rearms must retain the endpoint limit captured on submission.
  for (size_t i = 0; i < count; i++) {
    const uint32_t ctrl = in ? USBSS_TX_CTRL(1) : USBSS_RX_CTRL(1);
    TEST_ASSERT_EQUAL_UINT32(expected[i], (ctrl & USBSS_EP_NUMP_MASK) >> USBSS_EP_NUMP_SHIFT);
    TEST_ASSERT_EQUAL_UINT32(expected[i], USBSS->USB_FC_CTRL >> 6); // ERDY NumP
    USBSS->USB_FC_CTRL = 0;
    // Hardware consumed every armed packet, leaving NumP zero and a full final OUT packet.
    if (in) {
      USBSS_TX_CTRL(1) = 0;
      handle_ep_in(0, 1);
    } else {
      USBSS_RX_CTRL(1) = 1024;
      handle_ep_out(0, 1);
    }
  }
  TEST_ASSERT_FALSE(xfer_status[1][tu_edpt_dir(ep_addr)].active);
}

void test_both_directions_limit_each_arm_to_the_endpoint(void) {
  const uint8_t expected[] = {2, 2, 1};
  check_bursts(0x81, buffer, 2, expected, TU_ARRAY_SIZE(expected));
  check_bursts(0x01, buffer, 2, expected, TU_ARRAY_SIZE(expected));
}

void test_both_directions_limit_bounce_to_one_packet(void) {
  const uint8_t expected[] = {1, 1, 1, 1, 1};
  check_bursts(0x81, buffer + 1, 4, expected, TU_ARRAY_SIZE(expected));
  check_bursts(0x01, buffer + 1, 4, expected, TU_ARRAY_SIZE(expected));
}
