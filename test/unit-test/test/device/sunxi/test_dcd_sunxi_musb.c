/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself against RAM registers. The EP0 FIFO register is read through setup_words, since one RAM
// location cannot return two different words.
#include "../../../../../src/portable/sunxi/musb_def.h"
static uint8_t test_usbc[0x1000] __attribute__((aligned(8)));
static uint32_t setup_words[2];
static unsigned setup_idx;
#undef USBC0_BASE
#define USBC0_BASE ((uintptr_t) test_usbc)
#undef USBC_Readl
#define USBC_Readl(_reg) ((void) (_reg), setup_words[setup_idx++ & 1])
#include "../../../../../src/portable/sunxi/dcd_sunxi_musb.c"

enum { RHPORT = 0, EP_CTRL_OUT = 0x00, EP_CTRL_IN = 0x80 };
enum { TX_LAST = USB_CSRL0_TXRDY | USB_CSRL0_DATAEND };

static uint8_t buf[64] TU_ATTR_ALIGNED(8);
static unsigned setup_events;
static unsigned xfer_events;
static dcd_event_t last_xfer;

void f1c100s_intc_set_isr(uint8_t nIRQ, IRQHandleTypeDef handle) { (void) nIRQ; (void) handle; }
void f1c100s_intc_enable_irq(uint8_t nIRQ) { (void) nIRQ; }
void f1c100s_intc_disable_irq(uint8_t nIRQ) { (void) nIRQ; }
void f1c100s_intc_unmask_irq(uint8_t nIRQ) { (void) nIRQ; }
void f1c100s_intc_mask_irq(uint8_t nIRQ) { (void) nIRQ; }
void f1c100s_intc_clear_pend(uint8_t nIRQ) { (void) nIRQ; }
void tusb_time_delay_ms_api(uint32_t ms) { (void) ms; }

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_SETUP_RECEIVED) {
    setup_events++;
  } else if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
    last_xfer = *event;
  }
}

static void ep0_interrupt(uint16_t csr) {
  USBC_Writew(csr, USBC_REG_CSR0(USBC0_BASE));
  USBC_Writew(1, USBC_REG_INTTxE(USBC0_BASE));
  USBC_Writew(1, USBC_REG_INTTx(USBC0_BASE));
  dcd_int_handler(RHPORT);
}

static void host_get_descriptor(uint16_t len) {
  const tusb_control_request_t req = { .bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_DESCRIPTOR, .wLength = len };
  memcpy(setup_words, &req, sizeof(req));
  setup_idx = 0;
  USBC_Writew(sizeof(req), USBC_REG_COUNT0(USBC0_BASE));
  const unsigned count = setup_events;
  ep0_interrupt(USB_CSRL0_RXRDY);
  TEST_ASSERT_EQUAL(count + 1, setup_events);
}

// `csr` is what queueing `len` bytes must write to CSR0
static void queue_in(uint8_t* data, uint16_t len, uint16_t csr) {
  USBC_Writew(0, USBC_REG_CSR0(USBC0_BASE));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_CTRL_IN, data, len, false));
  TEST_ASSERT_EQUAL_HEX16(csr, USBC_Readw(USBC_REG_CSR0(USBC0_BASE)));
}

static void expect_complete(unsigned count, uint8_t ep, uint32_t len) {
  TEST_ASSERT_EQUAL(count, xfer_events);
  TEST_ASSERT_EQUAL_HEX8(ep, last_xfer.xfer_complete.ep_addr);
  TEST_ASSERT_EQUAL(len, last_xfer.xfer_complete.len);
}

void setUp(void) {
  memset(test_usbc, 0, sizeof(test_usbc));
  memset(&_dcd, 0, sizeof(_dcd));
  process_bus_reset(RHPORT);
  setup_events = xfer_events = 0;
}

void tearDown(void) {}

// A descriptor of exactly one packet, shorter than wLength, ends with a zero-length packet, which usbd queues with a
// NULL buffer (#2226)
void test_ep0_in_zlp_completes(void) {
  host_get_descriptor(255);
  queue_in(buf, 64, USB_CSRL0_TXRDY);
  ep0_interrupt(0);
  expect_complete(1, EP_CTRL_IN, 64);

  queue_in(NULL, 0, TX_LAST);
  ep0_interrupt(0);
  expect_complete(2, EP_CTRL_IN, 0);

  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_CTRL_OUT, NULL, 0, false));
  expect_complete(3, EP_CTRL_OUT, 0);
  ep0_interrupt(0); // status stage done, already reported
  TEST_ASSERT_EQUAL(3, xfer_events);

  host_get_descriptor(5);
  queue_in(buf, 5, TX_LAST);
}

// The next SETUP is seen in the same interrupt as the end of the last IN packet: that packet is never reported, so no
// status stage follows from usbd and the new data stage must be sent
void test_ep0_setup_supersedes_unreported_last_packet(void) {
  host_get_descriptor(18);
  queue_in(buf, 18, TX_LAST);
  host_get_descriptor(5);
  TEST_ASSERT_EQUAL(0, xfer_events);
  queue_in(buf, 5, TX_LAST);
}

// The last IN packet is reported but the next SETUP arrives before usbd queues the status stage, which must be dropped
void test_ep0_late_status_after_next_setup_is_dropped(void) {
  host_get_descriptor(18);
  queue_in(buf, 18, TX_LAST);
  ep0_interrupt(0);
  expect_complete(1, EP_CTRL_IN, 18);
  host_get_descriptor(5);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_CTRL_OUT, NULL, 0, false));
  TEST_ASSERT_EQUAL(1, xfer_events);
  queue_in(buf, 5, TX_LAST);
}

// A zero-length packet on another IN endpoint is sent, and reported once it went out
void test_bulk_in_zlp_completes(void) {
  USBC_Writew(0, USBC_REG_TXCSR(USBC0_BASE));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x81, NULL, 0, false));
  TEST_ASSERT_BITS_HIGH(TU_BIT(USBC_BP_TXCSR_D_TX_READY), USBC_Readw(USBC_REG_TXCSR(USBC0_BASE)));
  TEST_ASSERT_EQUAL(0, xfer_events);

  USBC_Writew(0, USBC_REG_TXCSR(USBC0_BASE));
  process_edpt_n(RHPORT, 0x81);
  expect_complete(1, 0x81, 0);
}
