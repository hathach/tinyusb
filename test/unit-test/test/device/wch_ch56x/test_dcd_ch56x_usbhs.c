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

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
    xfer_len = event->xfer_complete.len;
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

enum { RB_USB_IF_FIFOOV = 0x10 };

static void interrupt(uint8_t flag, uint8_t status, uint16_t rx_len) {
  R8_USB_INT_FG  = flag | RB_USB_IF_FIFOOV; // a second pending flag shows the driver wrote exactly the one it served
  R8_USB_INT_ST  = status;
  R16_USB_RX_LEN = rx_len;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_EQUAL_HEX8(flag, R8_USB_INT_FG);
  R8_USB_INT_FG = 0; // write 1 to clear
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

//--------------------------------------------------------------------+
// EP0 OUT packet sequence
//--------------------------------------------------------------------+
enum { EP0_MPS = CFG_TUD_ENDPOINT0_SIZE };

static void setup_received(uint8_t request_type, uint8_t request, uint16_t len) {
  const tusb_control_request_t setup = {.bmRequestType = request_type, .bRequest = request, .wLength = len};
  memcpy(ep0_buffer, &setup, sizeof(setup));
  interrupt(RB_USB_IF_SETUOACT, 0, sizeof(setup));
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_rcv_tagid));
  memset(buf, 0, sizeof(buf));
}

static void setup_out(uint16_t len) {
  setup_received(0x21, 0x09, len);
}

static void setup_in(uint16_t len) {
  setup_received(0xA1, 0x01, len);
}

static void ep0_out(uint8_t fill, uint16_t len, uint8_t status) {
  memset(ep0_buffer, fill, len);
  interrupt(RB_USB_IF_TRANSFER, status | UIS_TOKEN_OUT, len);
}

static void expect_ep0_out(unsigned events, uint8_t ctrl) {
  TEST_ASSERT_EQUAL(events, xfer_events);
  TEST_ASSERT_EQUAL_HEX8(ctrl, EP_RX_CTRL(0));
}

// a retransmission after a lost ACK carries the toggle of the packet already taken: drop it, stay armed
void test_ep0_out_drops_retransmission(void) {
  setup_out(EP0_MPS + 8);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, EP0_MPS, false));
  expect_ep0_out(0, UEP_R_RES_ACK | RB_UEP_R_TOG_1);
  ep0_out(0x11, EP0_MPS, RB_USB_ST_TOGOK);
  expect_ep0_out(1, UEP_R_RES_NAK | RB_UEP_R_TOG_1);

  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf + EP0_MPS, 8, false));
  expect_ep0_out(1, UEP_R_RES_ACK | RB_UEP_R_TOG_0);
  ep0_out(0x11, EP0_MPS, 0);
  expect_ep0_out(1, UEP_R_RES_ACK | RB_UEP_R_TOG_0);
  ep0_out(0x22, 8, RB_USB_ST_TOGOK);
  expect_ep0_out(2, UEP_R_RES_NAK | RB_UEP_R_TOG_0);
  TEST_ASSERT_EQUAL(8, xfer_len);
  TEST_ASSERT_EACH_EQUAL_HEX8(0x11, buf, EP0_MPS);
  TEST_ASSERT_EACH_EQUAL_HEX8(0x22, buf + EP0_MPS, 8);
}

// CFG_TUD_ENDPOINT0_BUFSIZE above the packet size: one transfer spans packets, each expecting the other toggle
void test_ep0_out_multi_packet_transfer(void) {
  setup_out(2 * EP0_MPS + 8);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, 2 * EP0_MPS, false));
  ep0_out(0x11, EP0_MPS, RB_USB_ST_TOGOK);
  expect_ep0_out(0, UEP_R_RES_ACK | RB_UEP_R_TOG_0);
  ep0_out(0x11, EP0_MPS, 0);
  expect_ep0_out(0, UEP_R_RES_ACK | RB_UEP_R_TOG_0);
  ep0_out(0x22, EP0_MPS, RB_USB_ST_TOGOK);
  expect_ep0_out(1, UEP_R_RES_NAK | RB_UEP_R_TOG_0);
  TEST_ASSERT_EQUAL(2 * EP0_MPS, xfer_len);
  TEST_ASSERT_EACH_EQUAL_HEX8(0x11, buf, EP0_MPS);
  TEST_ASSERT_EACH_EQUAL_HEX8(0x22, buf + EP0_MPS, EP0_MPS);

  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, 8, false));
  expect_ep0_out(1, UEP_R_RES_ACK | RB_UEP_R_TOG_1);
}

// usbd arms a zero-length OUT when the class buffer fills before wLength: still the data stage, so the toggle goes on
void test_ep0_out_zero_length_in_data_stage(void) {
  setup_out(2 * EP0_MPS);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, EP0_MPS, false));
  ep0_out(0x11, EP0_MPS, RB_USB_ST_TOGOK);
  expect_ep0_out(1, UEP_R_RES_NAK | RB_UEP_R_TOG_1);

  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, NULL, 0, false));
  expect_ep0_out(1, UEP_R_RES_ACK | RB_UEP_R_TOG_0);
  ep0_out(0x22, EP0_MPS, RB_USB_ST_TOGOK);
  expect_ep0_out(2, UEP_R_RES_NAK | RB_UEP_R_TOG_0);
  TEST_ASSERT_EQUAL(0, xfer_len);
}

// the status stage is DATA1 whatever toggle the previous request's data stage ended on
void test_ep0_out_status_is_data1(void) {
  setup_out(EP0_MPS);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, EP0_MPS, false));
  ep0_out(0x11, EP0_MPS, RB_USB_ST_TOGOK);

  setup_in(8);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
  interrupt(RB_USB_IF_TRANSFER, UIS_TOKEN_IN, 0);
  expect_ep0_out(2, UEP_R_RES_NAK | RB_UEP_R_TOG_0);

  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, NULL, 0, false));
  expect_ep0_out(2, UEP_R_RES_ACK | RB_UEP_R_TOG_1);
  ep0_out(0, 0, RB_USB_ST_TOGOK);
  expect_ep0_out(3, UEP_R_RES_NAK | RB_UEP_R_TOG_1);
}

// a SETUP can overtake the SET_CONFIGURATION usbd is still serving: closing its endpoints must not touch EP0's toggle
void test_close_all_keeps_ep0_toggle(void) {
  setup_out(8);
  dcd_edpt_close_all(RHPORT);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, 8, false));
  expect_ep0_out(0, UEP_R_RES_ACK | RB_UEP_R_TOG_1);
}
