/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "portable/wch/ch56x_usbhs/dcd_ch56x.h"

// Treat the host's aligned buffer as RAMX, independent of its address.
#define ch56x_is_dma_capable(buf) (((uintptr_t)(buf) & 15u) == 0)
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

enum { RHPORT = 0, EP = 1, EP_OUT = EP, EP_IN = 0x80 | EP, MPS = 1024 };

USBSS_TypeDef test_usbss;
static TU_ATTR_ALIGNED(16) uint8_t buffer[5 * MPS + 1];
static unsigned xfer_events;
static uint32_t xfer_len;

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
  xfer_events++;
  xfer_len = event->xfer_complete.len;
}

void setUp(void) {
  tu_memclr(&test_usbss, sizeof(test_usbss));
  tu_memclr(xfer_status, sizeof(xfer_status));
  _pool_brk = 0;
  xfer_events = 0;
  for (size_t i = 0; i < sizeof(buffer); i++) {
    buffer[i] = (uint8_t) (i * 7 + i / 256);
  }
}

void tearDown(void) {}

static void open_ep(uint8_t ep_addr, uint8_t xfer, uint16_t mps, uint8_t max_burst) {
  const uint8_t desc[] = {
    7, TUSB_DESC_ENDPOINT, ep_addr, xfer, U16_TO_U8S_LE(mps), 1,
    6, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, max_burst, 0, 0, 0
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, (const tusb_desc_endpoint_t*) desc));
}

static void submit(uint8_t ep_addr, uint8_t* buf, uint16_t len) {
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, ep_addr, buf, len, false));
}

// the endpoint and its ERDY offer `nump` packets, from or to `buf`, or the bounce slot if NULL
static void expect_arm(uint8_t ep_addr, uint8_t nump, const uint8_t* buf) {
  const uint8_t dir = tu_edpt_dir(ep_addr);
  const uint32_t ctrl = (dir == TUSB_DIR_IN) ? USBSS_TX_CTRL(EP) : USBSS_RX_CTRL(EP);
  const uint32_t dma = (dir == TUSB_DIR_IN) ? *usbss_tx_dma(EP) : *usbss_rx_dma(EP);
  TEST_ASSERT_EQUAL(0, xfer_events);
  TEST_ASSERT_EQUAL_HEX32(USBSS_EP_RES_ACK, ctrl & (3u << 26));
  TEST_ASSERT_EQUAL_UINT32(nump, (ctrl & USBSS_EP_NUMP_MASK) >> USBSS_EP_NUMP_SHIFT);
  TEST_ASSERT_EQUAL_UINT32(nump, USBSS->USB_FC_CTRL >> 6);
  TEST_ASSERT_EQUAL_HEX32((uint32_t) (uintptr_t) (buf ? buf : xfer_status[EP][dir].slot), dma);
  USBSS->USB_FC_CTRL = 0;
}

static void expect_complete(uint32_t len) {
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL_UINT32(len, xfer_len);
  xfer_events = 0;
}

// the host takes the whole armed burst, whose last packet is `last_len` long
static void host_reads(uint16_t last_len) {
  TEST_ASSERT_EQUAL_UINT32(last_len, USBSS_TX_CTRL(EP) & USBSS_EP_TX_LEN_MASK);
  USBSS_TX_CTRL(EP) = 0;
  handle_ep_in(RHPORT, EP);
}

// the host fills the whole armed burst, its last packet with `last_len` bytes
static void host_writes(uint16_t last_len) {
  USBSS_RX_CTRL(EP) = last_len;
  handle_ep_out(RHPORT, EP);
}

// five full packets per transfer: `expected` lists the packets of each arm
static void check_bursts(uint8_t ep_addr, uint8_t* buf, uint8_t max_burst, const uint8_t* expected, size_t count) {
  open_ep(ep_addr, TUSB_XFER_BULK, MPS, max_burst);
  submit(ep_addr, buf, 5 * MPS);
  uint16_t done = 0;
  for (size_t i = 0; i < count; i++) {
    expect_arm(ep_addr, expected[i], ch56x_is_dma_capable(buf) ? buf + done : NULL);
    done += expected[i] * MPS;
    if (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
      host_reads(MPS);
    } else {
      host_writes(MPS);
    }
  }
  expect_complete(5 * MPS);
}

static void check_both_directions(uint8_t* buf, uint8_t max_burst, const uint8_t* expected, size_t count) {
  check_bursts(EP_IN, buf, max_burst, expected, count);
  check_bursts(EP_OUT, buf, max_burst, expected, count);
}

void test_no_burst_sends_single_packets(void) {
  const uint8_t expected[] = {1, 1, 1, 1, 1};
  check_both_directions(buffer, 0, expected, TU_ARRAY_SIZE(expected));
}

void test_burst_limit_below_the_controller(void) {
  const uint8_t expected[] = {2, 2, 1};
  check_both_directions(buffer, 1, expected, TU_ARRAY_SIZE(expected));
}

void test_burst_limit_of_the_controller(void) {
  const uint8_t expected[] = {4, 1};
  check_both_directions(buffer, 3, expected, TU_ARRAY_SIZE(expected));
}

void test_burst_limit_above_the_controller_is_capped(void) {
  const uint8_t expected[] = {4, 1};
  check_both_directions(buffer, 4, expected, TU_ARRAY_SIZE(expected));
  check_both_directions(buffer, 15, expected, TU_ARRAY_SIZE(expected));
  check_both_directions(buffer, 255, expected, TU_ARRAY_SIZE(expected)); // out of range, but usbd does not check it
}

void test_bounced_arm_is_one_packet(void) {
  const uint8_t expected[] = {1, 1, 1, 1, 1};
  check_both_directions(buffer + 1, 3, expected, TU_ARRAY_SIZE(expected));
}

// #4386: 301-byte packets leave the 16-byte DMA alignment after the first one, so the rest bounce
void test_interrupt_in_301_bytes_without_burst(void) {
  open_ep(EP_IN, TUSB_XFER_INTERRUPT, 301, 0);
  submit(EP_IN, buffer, 1505);
  for (unsigned i = 0; i < 5; i++) {
    expect_arm(EP_IN, 1, i == 0 ? buffer : NULL);
    if (i > 0) {
      TEST_ASSERT_EQUAL_UINT8_ARRAY(buffer + i * 301, xfer_status[EP][TUSB_DIR_IN].slot, 301);
    }
    host_reads(301);
  }
  expect_complete(1505);
}

void test_interrupt_out_301_bytes_without_burst(void) {
  uint8_t sent[1505];
  memcpy(sent, buffer, sizeof(sent));
  open_ep(EP_OUT, TUSB_XFER_INTERRUPT, 301, 0);
  submit(EP_OUT, buffer, sizeof(sent));
  memset(buffer + 301, 0, sizeof(sent) - 301);
  for (unsigned i = 0; i < 5; i++) {
    expect_arm(EP_OUT, 1, i == 0 ? buffer : NULL);
    if (i > 0) {
      memcpy(xfer_status[EP][TUSB_DIR_OUT].slot, sent + i * 301, 301);
    }
    host_writes(301);
  }
  expect_complete(sizeof(sent));
  TEST_ASSERT_EQUAL_UINT8_ARRAY(sent, buffer, sizeof(sent));
}

// USB 3.2 Table 9-25: an endpoint that bursts has 1024-byte packets
void test_packet_size_below_1024_does_not_burst(void) {
  open_ep(EP_IN, TUSB_XFER_INTERRUPT, 512, 3);
  submit(EP_IN, buffer, 4 * 512);
  expect_arm(EP_IN, 1, buffer);
  open_ep(EP_OUT, TUSB_XFER_INTERRUPT, 512, 3);
  submit(EP_OUT, buffer, 4 * 512);
  expect_arm(EP_OUT, 1, buffer);
}

void test_interrupt_with_1024_byte_packets_bursts(void) {
  open_ep(EP_IN, TUSB_XFER_INTERRUPT, MPS, 1);
  submit(EP_IN, buffer, 5 * MPS);
  expect_arm(EP_IN, 2, buffer);
}

void test_in_burst_ends_with_a_short_packet(void) {
  open_ep(EP_IN, TUSB_XFER_BULK, MPS, 3);
  submit(EP_IN, buffer, 2 * MPS + 10);
  expect_arm(EP_IN, 3, buffer);
  host_reads(10);
  expect_complete(2 * MPS + 10);
}

void test_in_zero_length_packet(void) {
  open_ep(EP_IN, TUSB_XFER_BULK, MPS, 3);
  submit(EP_IN, NULL, 0);
  TEST_ASSERT_EQUAL_UINT32(1, (USBSS_TX_CTRL(EP) & USBSS_EP_NUMP_MASK) >> USBSS_EP_NUMP_SHIFT);
  TEST_ASSERT_EQUAL_UINT32(1, USBSS->USB_FC_CTRL >> 6);
  host_reads(0);
  expect_complete(0);
}

void test_out_burst_ended_by_a_short_packet(void) {
  open_ep(EP_OUT, TUSB_XFER_BULK, MPS, 3);
  submit(EP_OUT, buffer, 4 * MPS);
  expect_arm(EP_OUT, 4, buffer);
  // two packets of the armed four arrive, the second short
  USBSS_RX_CTRL(EP) = (2u << USBSS_EP_NUMP_SHIFT) | 10;
  handle_ep_out(RHPORT, EP);
  expect_complete(MPS + 10);
}

void test_out_zero_length_packet(void) {
  open_ep(EP_OUT, TUSB_XFER_BULK, MPS, 3);
  submit(EP_OUT, buffer, 4 * MPS);
  expect_arm(EP_OUT, 4, buffer);
  USBSS_RX_CTRL(EP) = 3u << USBSS_EP_NUMP_SHIFT;
  handle_ep_out(RHPORT, EP);
  expect_complete(0);
}

// a packet may carry up to its maximum size: whatever does not fit in the buffer is received in the slot
void test_out_buffer_ending_within_a_packet(void) {
  open_ep(EP_OUT, TUSB_XFER_BULK, MPS, 1);
  submit(EP_OUT, buffer, 2 * MPS + 100);
  expect_arm(EP_OUT, 2, buffer);
  host_writes(MPS);
  expect_arm(EP_OUT, 1, NULL);
  memset(xfer_status[EP][TUSB_DIR_OUT].slot, 0xA5, 100);
  host_writes(100);
  expect_complete(2 * MPS + 100);
  TEST_ASSERT_EACH_EQUAL_UINT8(0xA5, buffer + 2 * MPS, 100);
}

static void check_reopen(uint8_t ep_addr) {
  static const uint8_t limits[] = {3, 0, 1, 15};
  static const uint8_t expected[] = {4, 1, 2, 4};
  for (size_t i = 0; i < TU_ARRAY_SIZE(limits); i++) {
    open_ep(ep_addr, TUSB_XFER_BULK, MPS, limits[i]);
    submit(ep_addr, buffer, 5 * MPS); // left in flight: the next open drops it
    expect_arm(ep_addr, expected[i], buffer);
  }
}

void test_reopen_takes_the_new_limit(void) {
  check_reopen(EP_IN);
  check_reopen(EP_OUT);
}

void test_isochronous_reopen_takes_the_new_limit(void) {
  open_ep(EP_IN, TUSB_XFER_ISOCHRONOUS, MPS, 2);
  submit(EP_IN, buffer, 3 * MPS);
  expect_arm(EP_IN, 3, buffer);
  dcd_edpt_close(RHPORT, EP_IN);
  open_ep(EP_IN, TUSB_XFER_ISOCHRONOUS, 512, 0);
  submit(EP_IN, buffer, 2 * 512);
  expect_arm(EP_IN, 1, buffer);
}

// clearing a halt re-arms what is left of the transfer
void test_clear_stall_rearms_within_the_limit(void) {
  open_ep(EP_IN, TUSB_XFER_BULK, MPS, 1);
  submit(EP_IN, buffer, 5 * MPS);
  expect_arm(EP_IN, 2, buffer);
  USBSS_TX_CTRL(EP) = 1u << USBSS_EP_NUMP_SHIFT; // one of the two packets left
  dcd_edpt_clear_stall(RHPORT, EP_IN);
  expect_arm(EP_IN, 2, buffer + MPS);
}
