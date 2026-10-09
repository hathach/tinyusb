/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself, against RAM registers (test/support/fake_vendor/ch32v20x.h).
#include "../../../../../src/portable/wch/usbfs/dcd_wch_usbfs.c"

enum { RHPORT = 0, EP_OUT = 2, MPS = 64 };

USBFSD_TypeDef test_usbfsd;

static uint8_t buf[MPS];
static unsigned xfer_events;

void NVIC_EnableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void NVIC_DisableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void usbd_critical_enter(bool in_isr) {
  (void) in_isr;
}

void usbd_critical_exit(bool in_isr) {
  (void) in_isr;
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
  }
}

static void open_bulk_out(void) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = EP_OUT,
    .bmAttributes     = {.xfer = TUSB_XFER_BULK},
    .wMaxPacketSize   = MPS,
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, &desc));
}

static void interrupt(uint8_t flag, uint8_t status, uint8_t rx_len) {
  USBOTG_FS->INT_FG = flag;
  USBOTG_FS->INT_ST = status;
  USBOTG_FS->RX_LEN = rx_len;
  dcd_int_handler(RHPORT);
}

static void expect_out_response(uint8_t res) {
  TEST_ASSERT_EQUAL_HEX8(res, USBOTG_FS->UEP2_RX_CTRL & USBFS_EP_R_RES_MASK);
}

static void expect_out_not_armed(void) {
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  expect_out_response(USBFS_EP_R_RES_NAK);
  interrupt(USBFS_INT_FG_TRANSFER, USBFS_INT_ST_TOG_OK | (PID_OUT << 4) | EP_OUT, MPS);
  TEST_ASSERT_EQUAL(0, xfer_events);
}

void setUp(void) {
  memset(&test_usbfsd, 0, sizeof(test_usbfsd));
  memset(&data, 0, sizeof(data));
  xfer_events = 0;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// A receive left armed by a bus reset or by a configuration change: this port has no close, so the endpoint's next open
// must drop it, or a clear-halt lets the host write into its buffer.
//--------------------------------------------------------------------+
void test_open_drops_receive_armed_before_bus_reset(void) {
  open_bulk_out();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  expect_out_response(USBFS_EP_R_RES_ACK);
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0);
  open_bulk_out();
  expect_out_not_armed();
}

void test_open_drops_receive_armed_before_set_configuration(void) {
  open_bulk_out();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  dcd_edpt_close_all(RHPORT);
  open_bulk_out();
  expect_out_not_armed();
}

// a receive armed after the open survives the clear-halt: the class considers it submitted
void test_clear_stall_keeps_receive_armed_after_open(void) {
  open_bulk_out();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  expect_out_response(USBFS_EP_R_RES_ACK);
  interrupt(USBFS_INT_FG_TRANSFER, USBFS_INT_ST_TOG_OK | (PID_OUT << 4) | EP_OUT, MPS);
  TEST_ASSERT_EQUAL(1, xfer_events);
}
