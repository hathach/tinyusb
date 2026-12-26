/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// EP0 arms and stalls of a control transfer that a newer SETUP superseded are dropped (#4065)

#include <string.h>

#include "unity.h"
#include "test_watchdog.h"

#include "tusb_option.h"
#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "dcd_dwc2_test.h"

TEST_SOURCE_FILE("tusb_fifo.c")

// Pops of the driver's drain loop read plain RAM and cannot be counted: record where the loop starts
static uint32_t drain_start;
static uint32_t round_up_spy(uint32_t v, uint32_t f) {
  drain_start = tu_round_up(v, f);
  return drain_start;
}
#define tu_round_up round_up_spy

// Compile the driver itself, against the registers above.
#include "../../../../../src/portable/synopsys/dwc2/dcd_dwc2.c"

enum {
  RHPORT  = 0,
  ADDRESS = 5
};

static uint8_t           buf[2 * CFG_TUD_ENDPOINT0_SIZE];
static dwc2_dep_t* const epin0  = &test_regs.epin[0];
static dwc2_dep_t* const epout0 = &test_regs.epout[0];

static uint8_t  setup_tagid; // of the last SETUP event
static unsigned setup_events;
static unsigned xfer_events;
static uint32_t xfer_len; // of the last transfer event
static unsigned words_read; // by tu_hwfifo_read()
static unsigned lock_depth;
static void (*other_core)(void); // runs where the ISR does not hold the lock
static bool isr_reads_packet;

static void run_other_core(void) {
  void (*const run)(void) = other_core;
  other_core              = NULL; // it takes the lock itself
  if (run != NULL) {
    run();
    other_core = run;
  }
}

static void fifo_top(uint32_t packet_status) {
  const dwc2_grxstsp_t sts = {.packet_status = packet_status};
  test_regs.grxstsr        = sts.value;
  test_regs.grxstsp        = sts.value;
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_EQUAL(0, lock_depth); // the lock does not nest
  lock_depth++;
}

void usbd_spin_unlock(bool in_isr) {
  TEST_ASSERT_EQUAL(1, lock_depth);
  lock_depth--;
  if (in_isr) {
    run_other_core();
  }
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_SETUP_RECEIVED) {
    setup_events++;
    setup_tagid = event->setup_tagid;
  } else if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
    xfer_len = event->xfer_complete.len;
  }
  run_other_core();
}

bool dcd_dcache_clean(const void* addr, uint32_t data_size) {
  (void) addr;
  (void) data_size;
  return true;
}

bool dcd_dcache_invalidate(const void* addr, uint32_t data_size) {
  (void) addr;
  (void) data_size;
  return true;
}

void tu_hwfifo_write(volatile void* fifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo;
  (void) src;
  (void) len;
  (void) access_mode;
}

void tu_hwfifo_read(const volatile void* fifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo;
  (void) dest;
  (void) access_mode;
  words_read += TU_DIV_CEIL(len, 4);
  isr_reads_packet = true;
  run_other_core();
  isr_reads_packet = false;
}

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("driver waits for a bit the test does not set");
}

static void use_dma(void) {
  dwc2_ghwcfg2_t ghwcfg2 = {.value = test_regs.ghwcfg2};
  ghwcfg2.arch           = GHWCFG2_ARCH_INTERNAL_DMA;
  test_regs.ghwcfg2      = ghwcfg2.value;
  epout0->intr           = 0; // the driver's write of 1 clears a bit in the core, not in RAM
}

// What the core does to EP0 when it receives a SETUP: both directions NAK, no stall
static void ep0_idle(void) {
  epin0->ctl  = EPCTL_USBAEP;
  epout0->ctl = EPCTL_USBAEP;
}

static void latch_setup(void) {
  ep0_idle();
  fifo_top(GRXSTS_PKTSTS_SETUP_RX);
  test_regs.gintsts |= GINTSTS_RXFLVL;
}

static void receive_setup(void) {
  latch_setup();
  setup_events = 0;
  handle_rxflvl_irq(RHPORT);
  fifo_top(GRXSTS_PKTSTS_SETUP_DONE);
  handle_rxflvl_irq(RHPORT);
  // empty again, and GRXSTSR shows an old entry as measured on STM32F407
  test_regs.gintsts &= ~GINTSTS_RXFLVL;
  fifo_top(GRXSTS_PKTSTS_SETUP_RX);
  TEST_ASSERT_EQUAL(1, setup_events);
}

static void serve_setup(void) {
  receive_setup();
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
}

static void stall_ep0(void) {
  dcd_edpt_stall(RHPORT, 0x00);
  dcd_edpt_stall(RHPORT, 0x80);
}

static void latch_out_packet(uint32_t packet_status, uint16_t byte_count) {
  const dwc2_grxstsp_t sts = {.ep_ch_num = 1, .byte_count = byte_count, .packet_status = packet_status};
  test_regs.grxstsr        = sts.value;
  test_regs.grxstsp        = sts.value;
  test_regs.gintsts |= GINTSTS_RXFLVL;
}

static void expect_late_answers_dropped(void) {
  stall_ep0();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, NULL, 0, false));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x00, NULL, 0, false));
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP, epin0->ctl);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP, epout0->ctl);
}

void setUp(void) {
  memset(&test_regs, 0, sizeof(test_regs));
  memset(xfer_status, 0, sizeof(xfer_status));
  memset(&_dcd_data, 0, sizeof(_dcd_data));
  xfer_status[0][TUSB_DIR_OUT].max_size = CFG_TUD_ENDPOINT0_SIZE;
  xfer_status[0][TUSB_DIR_IN].max_size  = CFG_TUD_ENDPOINT0_SIZE;
  test_regs.gintmsk                     = GINTMSK_RXFLVLM | GINTMSK_IEPINT | GINTMSK_OEPINT;
  lock_depth                            = 0;
  xfer_events                           = 0;
  words_read                            = 0;
  other_core                            = NULL;
  test_watchdog_arm(spin_watchdog, 5);
}

void tearDown(void) {
  test_watchdog_disarm();
}

void test_current_setup_is_stalled(void) {
  serve_setup();
  stall_ep0();
  TEST_ASSERT_BITS_HIGH(EPCTL_STALL, epin0->ctl);
  TEST_ASSERT_BITS_HIGH(EPCTL_STALL, epout0->ctl);
}

void test_current_setup_stalls_an_armed_in(void) {
  serve_setup();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
  epin0->intr = DIEPINT_INEPNE | DIEPINT_EPDISD; // the core answers both waits at once
  dcd_edpt_stall(RHPORT, 0x80);
  TEST_ASSERT_BITS_HIGH(EPCTL_STALL | EPCTL_EPDIS, epin0->ctl);
}

void test_current_setup_is_armed(void) {
  serve_setup();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA | EPCTL_CNAK, epin0->ctl);
}

void test_answers_after_newer_setup_are_dropped(void) {
  serve_setup();
  receive_setup();
  expect_late_answers_dropped();
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  stall_ep0();
  TEST_ASSERT_BITS_HIGH(EPCTL_STALL, epin0->ctl);
}

void test_answers_with_setup_on_top_of_fifo_are_dropped(void) {
  serve_setup();
  latch_setup();
  expect_late_answers_dropped();
}

static void answer_until_setup_is_popped(void) {
  expect_late_answers_dropped();
  if (_dcd_data.setup_rcv_tagid != _dcd_data.setup_served_tagid) {
    test_regs.gintsts &= ~GINTSTS_RXFLVL; // ends the ISR's loop
  }
}

void test_answers_from_other_core_while_isr_pops_setup_are_dropped(void) {
  serve_setup();
  latch_setup();
  other_core = answer_until_setup_is_popped;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_NOT_EQUAL(_dcd_data.setup_served_tagid, _dcd_data.setup_rcv_tagid);
}

static void answer_with_setup_behind_popped_entry(void) {
  if (xfer_events == 0) {
    return;
  }
  if (_dcd_data.setup_rcv_tagid == _dcd_data.setup_served_tagid) {
    latch_setup();
  }
  answer_until_setup_is_popped();
}

void test_answers_from_other_core_between_pops_are_dropped(void) {
  serve_setup();
  latch_out_packet(GRXSTS_PKTSTS_RX_COMPLETE, 0);
  other_core = answer_with_setup_behind_popped_entry;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_NOT_EQUAL(_dcd_data.setup_served_tagid, _dcd_data.setup_rcv_tagid);
}

static void arm_while_isr_reads_packet(void) {
  if (isr_reads_packet) {
    fifo_top(GRXSTS_PKTSTS_SETUP_RX);
    TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
    test_regs.gintsts &= ~GINTSTS_RXFLVL;
  }
}

// while the ISR reads a packet, the top of the FIFO can be data that looks like a SETUP status
void test_fifo_data_is_not_taken_as_setup(void) {
  serve_setup();
  xfer_ctl_t* const xfer = XFER_CTL_BASE(1, TUSB_DIR_OUT);
  xfer->buffer           = buf;
  xfer->max_size         = CFG_TUD_ENDPOINT0_SIZE;
  xfer->rx_remaining     = CFG_TUD_ENDPOINT0_SIZE;
  latch_out_packet(GRXSTS_PKTSTS_RX_DATA, CFG_TUD_ENDPOINT0_SIZE);
  other_core = arm_while_isr_reads_packet;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA, epin0->ctl);
}

// Receive a short packet into a software FIFO that already holds some bytes and takes only what it has free
static void receive_to_fifo_holding(uint16_t held) {
  enum { PACKET = CFG_TUD_ENDPOINT0_SIZE - 2 };
  uint8_t   ff_buf[CFG_TUD_ENDPOINT0_SIZE];
  tu_fifo_t ff;
  TEST_ASSERT_TRUE(tu_fifo_config(&ff, ff_buf, sizeof(ff_buf), false));
  tu_fifo_write_n(&ff, buf, 22); // the packet wraps around in the middle of a word
  tu_fifo_read_n(&ff, buf, 22);
  tu_fifo_write_n(&ff, buf, held);

  XFER_CTL_BASE(1, TUSB_DIR_OUT)->max_size = CFG_TUD_ENDPOINT0_SIZE;
  TEST_ASSERT_TRUE(dcd_edpt_xfer_fifo(RHPORT, 0x01, &ff, CFG_TUD_ENDPOINT0_SIZE, false));

  words_read  = 0;
  drain_start = UINT32_MAX;
  latch_out_packet(GRXSTS_PKTSTS_RX_DATA, PACKET);
  handle_rxflvl_irq(RHPORT);
  TEST_ASSERT_EQUAL(tu_min16(held + PACKET, sizeof(ff_buf)), tu_fifo_count(&ff));
  TEST_ASSERT_EQUAL_MESSAGE(4 * words_read, drain_start, "drain does not start behind the last word read");
  TEST_ASSERT_FALSE(_dcd_data.rx_data_pending);

  // the length is what the host sent, dropped bytes included
  latch_out_packet(GRXSTS_PKTSTS_RX_COMPLETE, 0);
  handle_rxflvl_irq(RHPORT);
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL(PACKET, xfer_len);
}

void test_packet_that_fits_software_fifo_is_not_drained(void) {
  receive_to_fifo_holding(0);
  TEST_ASSERT_EQUAL(CFG_TUD_ENDPOINT0_SIZE, drain_start);
}

void test_rest_of_packet_is_drained_when_software_fifo_is_short(void) {
  receive_to_fifo_holding(11);
}

void test_whole_packet_is_drained_when_software_fifo_is_full(void) {
  receive_to_fifo_holding(CFG_TUD_ENDPOINT0_SIZE);
}

void test_other_packet_on_top_of_fifo_is_not_taken_as_setup(void) {
  serve_setup();
  latch_setup();
  fifo_top(GRXSTS_PKTSTS_RX_COMPLETE);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA, epin0->ctl);
}

void test_dma_answers_with_setup_latched_are_dropped(void) {
  serve_setup();
  use_dma();
  ep0_idle();
  epout0->intr = DOEPINT_SETUP;
  expect_late_answers_dropped();
}

void test_next_packet_of_old_data_stage_is_dropped(void) {
  serve_setup();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, sizeof(buf), false));
  latch_setup();
  const dwc2_diepint_t intr = {.value = DIEPINT_XFRC};
  handle_epin_slave(RHPORT, 0, intr);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP, epin0->ctl);
}

void test_dma_next_packet_of_old_data_stage_is_dropped(void) {
  serve_setup();
  use_dma();
  const dwc2_diepint_t intr = {.value = DIEPINT_XFRC};
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, sizeof(buf), false));
  epin0->ctl = EPCTL_USBAEP;
  handle_epin_dma(RHPORT, 0, intr);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA, epin0->ctl);

  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, sizeof(buf), false));
  ep0_idle();
  epout0->intr = DOEPINT_SETUP;
  handle_epin_dma(RHPORT, 0, intr);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP, epin0->ctl);
}

void test_old_set_address_is_dropped(void) {
  serve_setup();
  dcd_set_address(RHPORT, ADDRESS);
  TEST_ASSERT_EQUAL_HEX32(ADDRESS << DCFG_DAD_Pos, test_regs.dcfg);

  test_regs.dcfg = 0;
  serve_setup();
  latch_setup();
  dcd_set_address(RHPORT, ADDRESS);
  TEST_ASSERT_EQUAL_HEX32(0, test_regs.dcfg);
}

void test_setup_before_bus_reset_is_not_served(void) {
  receive_setup();
  test_regs.gintmsk |= GINTMSK_USBRST;
  test_regs.gintsts = GINTSTS_USBRST;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_FALSE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
}
