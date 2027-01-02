/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself, against RAM registers (test/support/fake_vendor/CH56xSFR.h).
#include "../../../../../src/portable/wch/ch56x_usbhs/dcd_ch56x_usbhs.c"

enum { RHPORT = 0, EP = 2, EP_OUT = EP, EP_IN = 0x80 | EP, MPS = 512 };

uint32_t test_usb_regs[0x90 / 4];

static uint8_t buf[2 * MPS + 8];
static unsigned xfer_events;
static uint32_t xfer_len;
static dcd_event_t bus_events[4]; // everything but transfer completions
static unsigned bus_event_count;

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
    xfer_len = event->xfer_complete.len;
  } else {
    TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(bus_events), bus_event_count);
    bus_events[bus_event_count++] = *event;
  }
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
}

void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
}

void tusb_time_delay_ms_api(uint32_t ms) {
  (void) ms;
}

static void open_ep(uint8_t ep_addr, uint8_t xfer) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = xfer},
    .wMaxPacketSize   = MPS,
    .bInterval        = 1,
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, &desc));
}

static void interrupt(uint8_t flag, uint8_t status, uint16_t rx_len) {
  R8_USB_INT_FG  = flag;
  R8_USB_INT_ST  = status;
  R16_USB_RX_LEN = rx_len;
  dcd_int_handler(RHPORT);
}

static void host_took_in(void) {
  interrupt(RB_USB_IF_TRANSFER, UIS_TOKEN_IN | EP, 0);
}

static void expect_in_armed(uint16_t len, uint8_t ctrl) {
  TEST_ASSERT_EQUAL(len, EP_TX_LEN(EP));
  TEST_ASSERT_EQUAL_HEX8(ctrl, EP_TX_CTRL(EP));
  TEST_ASSERT_EQUAL(0, xfer_events);
}

static void expect_in_complete(uint32_t len) {
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL(len, xfer_len);
  TEST_ASSERT_EQUAL_HEX8(UEP_T_RES_NAK, EP_TX_CTRL(EP) & (RB_UEP_TRES_MASK | RB_UEP_TRES_NO));
}

void setUp(void) {
  memset(test_usb_regs, 0, sizeof(test_usb_regs));
  xfer_events = 0;
  xfer_len    = 0;
  bus_event_count = 0;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// DMA-capable memory: RAMX, 0x20020000..0x20037FFF, 16-byte aligned (CH569DS1 2.2.2)
//--------------------------------------------------------------------+
static bool dma_capable(uint32_t addr) {
  return ch56x_is_dma_capable((const void*) (uintptr_t) addr);
}

void test_dma_capable_is_ramx_only(void) {
  TEST_ASSERT_TRUE(dma_capable(0x20020000));
  TEST_ASSERT_TRUE(dma_capable(0x20037FF0));
  TEST_ASSERT_FALSE(dma_capable(0x20020008)); // unaligned

  TEST_ASSERT_FALSE(dma_capable(0x20000000)); // RAMS
  TEST_ASSERT_FALSE(dma_capable(0x2001FFF0));
  TEST_ASSERT_FALSE(dma_capable(0x20038000)); // reserved
  TEST_ASSERT_FALSE(dma_capable(0x80000000)); // BUS8
}

//--------------------------------------------------------------------+
// A transfer armed between a bus reset and the endpoint's next open
//--------------------------------------------------------------------+

// A completion queued ahead of the reset has the class re-arm after the reset dropped every transfer; the endpoint's
// next open must drop that one, or a clear-halt re-arms its buffer.
static void rearm_across_reset(uint8_t ep_addr) {
  open_ep(ep_addr, TUSB_XFER_BULK);
  interrupt(RB_USB_IF_BUSRST, 0, 0);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, ep_addr, buf, MPS, false));
  open_ep(ep_addr, TUSB_XFER_BULK);
  dcd_edpt_clear_stall(RHPORT, ep_addr);
}

void test_open_drops_stale_in_transfer(void) {
  rearm_across_reset(EP_IN);
  TEST_ASSERT_EQUAL_HEX8(UEP_T_RES_NAK, EP_TX_CTRL(EP));
  host_took_in();
  TEST_ASSERT_EQUAL(0, xfer_events);
}

void test_open_drops_stale_out_transfer(void) {
  rearm_across_reset(EP_OUT);
  TEST_ASSERT_EQUAL_HEX8(UEP_R_RES_NAK, EP_RX_CTRL(EP));
  interrupt(RB_USB_IF_TRANSFER, RB_USB_ST_TOGOK | UIS_TOKEN_OUT | EP, 0);
  TEST_ASSERT_EQUAL(0, xfer_events);
}

//--------------------------------------------------------------------+
// Negotiated speed
//--------------------------------------------------------------------+

// The speed is only known once the reset has ended: R8_USB_SPD_TYPE can still hold the previous link's at the reset
// interrupt. It is reported once per reset, ahead of the first SETUP.
static void reset_reports(uint8_t old_type, uint8_t new_type, tusb_speed_t speed) {
  bus_event_count = 0;
  R8_USB_SPD_TYPE = old_type;
  interrupt(RB_USB_IF_BUSRST, 0, 0);
  TEST_ASSERT_EQUAL(1, bus_event_count);
  TEST_ASSERT_EQUAL(DCD_EVENT_BUS_RESET_START, bus_events[0].event_id);

  R8_USB_SPD_TYPE = new_type;
  interrupt(RB_USB_IF_SETUOACT, 0, 8);
  interrupt(RB_USB_IF_SETUOACT, 0, 8);
  TEST_ASSERT_EQUAL(4, bus_event_count);
  TEST_ASSERT_EQUAL(DCD_EVENT_BUS_RESET_END, bus_events[1].event_id);
  TEST_ASSERT_EQUAL(speed, bus_events[1].bus_reset.speed);
  TEST_ASSERT_EQUAL(DCD_EVENT_SETUP_RECEIVED, bus_events[2].event_id);
  TEST_ASSERT_EQUAL(DCD_EVENT_SETUP_RECEIVED, bus_events[3].event_id);
}

void test_reset_reports_negotiated_speed(void) {
  reset_reports(UST_FS, UST_HS, TUSB_SPEED_HIGH);
  reset_reports(UST_HS, UST_FS, TUSB_SPEED_FULL);
}

// frames at full speed, microframes at high speed
void test_sof_count_follows_speed(void) {
  R16_USB_FRAME_NO = (3u << 13) | 0x123;
  R8_USB_SPD_TYPE = UST_HS;
  interrupt(RB_USB_IF_TRANSFER, UIS_TOKEN_SOF, 0);
  R16_USB_FRAME_NO = 0x123;
  R8_USB_SPD_TYPE = UST_FS;
  interrupt(RB_USB_IF_TRANSFER, UIS_TOKEN_SOF, 0);
  TEST_ASSERT_EQUAL(2, bus_event_count);
  TEST_ASSERT_EQUAL_HEX32((0x123 << 3) | 3, bus_events[0].sof.frame_count);
  TEST_ASSERT_EQUAL_HEX32(0x123, bus_events[1].sof.frame_count);
}

//--------------------------------------------------------------------+
// IN packet sequence
//--------------------------------------------------------------------+
void test_in_zlp(void) {
  open_ep(EP_IN, TUSB_XFER_BULK);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, NULL, 0, false));
  expect_in_armed(0, UEP_T_RES_ACK | RB_UEP_T_TOG_0);
  host_took_in();
  expect_in_complete(0);
}

// the toggle flips once per packet the host took, across packets and transfers
void test_in_toggle_per_packet(void) {
  open_ep(EP_IN, TUSB_XFER_BULK);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, sizeof(buf), false));
  expect_in_armed(MPS, UEP_T_RES_ACK | RB_UEP_T_TOG_0);
  host_took_in();
  expect_in_armed(MPS, UEP_T_RES_ACK | RB_UEP_T_TOG_1);
  host_took_in();
  expect_in_armed(8, UEP_T_RES_ACK | RB_UEP_T_TOG_0);
  host_took_in();
  expect_in_complete(sizeof(buf));

  xfer_events = 0;
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, 8, false));
  expect_in_armed(8, UEP_T_RES_ACK | RB_UEP_T_TOG_1);
  host_took_in();
  expect_in_complete(8);
}

void test_in_iso_has_no_toggle(void) {
  open_ep(EP_IN, TUSB_XFER_ISOCHRONOUS);
  for (unsigned i = 0; i < 2; i++) {
    xfer_events = 0;
    TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, MPS, false));
    expect_in_armed(MPS, UEP_T_RES_ACK | RB_UEP_TRES_NO | RB_UEP_T_TOG_0);
    host_took_in();
    expect_in_complete(MPS);
  }
}
