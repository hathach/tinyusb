/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// EP0 arms and stalls of a control transfer that a newer SETUP superseded are dropped (#4065)

#include <stdint.h>
#include <string.h>
#ifndef _WIN32
  #include <sys/mman.h>
#endif

#include "unity.h"
#include "test_watchdog.h"

#include "tusb_option.h"
#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "dcd_dwc2_test.h"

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
static unsigned status_events; // completed EP0 OUT transfers of 0 bytes
static unsigned lock_depth;
static uint32_t setup_dma_end; // DOEPDMA0 after the core has written a SETUP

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
  (void) in_isr;
  TEST_ASSERT_EQUAL(1, lock_depth);
  lock_depth--;
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_SETUP_RECEIVED) {
    setup_events++;
    setup_tagid = event->setup_tagid;
  } else if (event->event_id == DCD_EVENT_XFER_COMPLETE && event->xfer_complete.ep_addr == 0x00 &&
             event->xfer_complete.len == 0) {
    status_events++;
  }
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
  (void) len;
  (void) access_mode;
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
  status_events                         = 0;
  lock_depth                            = 0;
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

// while the ISR reads the FIFO, its top can be data that looks like a SETUP status
void test_fifo_data_is_not_taken_as_setup(void) {
  serve_setup();
  latch_setup();
  test_regs.gintmsk &= ~GINTMSK_RXFLVLM;
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA, epin0->ctl);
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

// The core has written a SETUP to memory and disabled EP0 OUT. The driver reads the SETUP through the 32-bit DOEPDMA0:
// ask for memory below 4 GB. A host that has none there skips the test.
static void dma_receive_setup(uint8_t request_type, uint16_t length) {
  static tusb_control_request_t* setup = NULL;
#ifndef _WIN32
  if (setup == NULL) {
    void* const low = (void*) (uintptr_t) 0x10000000u;
    setup           = mmap(low, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT_TRUE(setup != MAP_FAILED);
  }
#endif
  if (setup == NULL || (uintptr_t) (setup + 1) > UINT32_MAX) {
    TEST_IGNORE_MESSAGE("no memory below 4 GB");
  }
  setup->bmRequestType = request_type;
  setup->wLength       = length;

  use_dma();
  ep0_idle();
  test_regs.epout[0].doeptsiz = 0;
  setup_dma_end               = (uint32_t) (uintptr_t) (setup + 1);
  epout0->doepdma             = setup_dma_end;
  const dwc2_doepint_t intr   = {.value = DOEPINT_SETUP};
  handle_epout_dma(RHPORT, 0, intr);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
}

static void expect_ready_for_setup(uint32_t packet_count) {
  TEST_ASSERT_EQUAL_HEX32((3u << DOEPTSIZ_STUPCNT_Pos) | (packet_count << DOEPTSIZ_PKTCNT_Pos), epout0->doeptsiz);
  TEST_ASSERT_EQUAL_HEX32((uint32_t) (uintptr_t) setup_buffer_data, epout0->doepdma);
}

// a newer SETUP must reach memory while the data stage is late
void test_dma_control_read_leaves_ep0_out_ready_for_setup(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  expect_ready_for_setup(1);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP | EPCTL_EPENA, epout0->ctl); // status packet still held off by the NAK

  // status stage: DOEPTSIZ0 and DOEPDMA0 are the core's while the endpoint is enabled
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 18, false));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x00, NULL, 0, false));
  expect_ready_for_setup(1);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP | EPCTL_CNAK, epout0->ctl);

  ep0_idle();
  const dwc2_doepint_t done = {.value = DOEPINT_XFRC};
  handle_epout_dma(RHPORT, 0, done);
  TEST_ASSERT_EQUAL(1, status_events);
  expect_ready_for_setup(0);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA, epout0->ctl);
}

static void ep0_out_interrupt(uint32_t doepint) {
  test_regs.daint = 1u << DAINT_OEPINT_Pos;
  epout0->intr    = doepint;
  handle_ep_irq(RHPORT, TUSB_DIR_OUT);
  epout0->intr = 0;
}

// Setup phase done: the core has disabled EP0 OUT, DOEPDMA0 is behind the SETUP. The driver tells usbd.
static void setup_phase_done(uint32_t doepint) {
  ep0_idle();
  epout0->doepdma = setup_dma_end;
  setup_events    = 0;
  ep0_out_interrupt(doepint | DOEPINT_SETUP);
  TEST_ASSERT_EQUAL(1, setup_events);
  TEST_ASSERT_EQUAL(_dcd_data.setup_rcv_tagid, setup_tagid);
}

static void expect_status_cnak(bool cleared) {
  epout0->ctl &= ~EPCTL_CNAK;
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x00, NULL, 0, false));
  TEST_ASSERT_EQUAL_HEX32(cleared ? EPCTL_CNAK : 0, epout0->ctl & EPCTL_CNAK);
}

// A SETUP is in memory, its setup phase is not done yet. No event for usbd, but the status stage of the control read
// before it must not clear the NAK that this SETUP has set.
void test_dma_status_after_setup_reached_memory_is_dropped(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  epout0->intr = DOEPINT_XFRC | DOEPINT_STPKTRX;
  expect_status_cnak(false); // latched

  setup_events = 0;
  ep0_out_interrupt(DOEPINT_XFRC | DOEPINT_STPKTRX);
  TEST_ASSERT_EQUAL(0, setup_events);
  TEST_ASSERT_EQUAL(0, status_events);
  expect_status_cnak(false); // handled by the ISR
}

void test_dma_setup_is_served_after_its_phase_is_done(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  ep0_out_interrupt(DOEPINT_XFRC | DOEPINT_STPKTRX);
  setup_phase_done(0);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  expect_status_cnak(true);
}

void test_dma_setup_received_and_done_in_one_interrupt(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  const uint8_t old_tagid = _dcd_data.setup_rcv_tagid;
  setup_phase_done(DOEPINT_XFRC | DOEPINT_STPKTRX);
  TEST_ASSERT_EQUAL_UINT8(old_tagid + 1, setup_tagid);
  TEST_ASSERT_EQUAL(0, status_events);
  expect_status_cnak(false); // of the old control read
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  expect_status_cnak(true);
}

// XMC4500: bit 15 of DOEPINT0 reads zero
void test_dma_setup_done_supersedes_without_received_bit(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_2_92a;
  dma_receive_setup(0x80, 18);
  setup_phase_done(0);
  expect_status_cnak(false);
}

void test_dma_setup_tag_rolls_over(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  _dcd_data.setup_rcv_tagid    = UINT8_MAX;
  _dcd_data.setup_served_tagid = UINT8_MAX;
  expect_status_cnak(true);

  ep0_out_interrupt(DOEPINT_XFRC | DOEPINT_STPKTRX);
  TEST_ASSERT_EQUAL_UINT8(0, _dcd_data.setup_rcv_tagid);
  expect_status_cnak(false);
  setup_phase_done(0);
  expect_status_cnak(false); // usbd has not begun the new one
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  expect_status_cnak(true);
}

void test_dma_control_read_stall_keeps_ep0_out_ready_for_setup(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  stall_ep0();
  expect_ready_for_setup(1);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA | EPCTL_STALL, epout0->ctl);
}

void test_dma_bus_reset_in_control_read_keeps_ep0_out_ready_for_setup(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x80, 18);
  test_regs.gintmsk |= GINTMSK_USBRST;
  test_regs.gintsts = GINTSTS_USBRST;
  dcd_int_handler(RHPORT);
  expect_ready_for_setup(1);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA | DOEPCTL_SNAK, epout0->ctl);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x00, NULL, 0, false)); // the late status stage
  TEST_ASSERT_BITS_LOW(EPCTL_CNAK, epout0->ctl);
}

void test_dma_control_write_leaves_ep0_out_to_its_data_stage(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_10a;
  dma_receive_setup(0x00, 8);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP, epout0->ctl);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x00, buf, 8, false));
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA | EPCTL_CNAK, epout0->ctl);
  TEST_ASSERT_EQUAL_HEX32((uint32_t) (uintptr_t) buf, epout0->doepdma);
}

void test_dma_control_read_on_older_core_enables_ep0_out_for_status(void) {
  test_regs.gsnpsid = DWC2_CORE_REV_3_00a;
  dma_receive_setup(0x80, 18);
  TEST_ASSERT_EQUAL_HEX32(EPCTL_USBAEP, epout0->ctl);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x00, NULL, 0, false));
  TEST_ASSERT_BITS_HIGH(EPCTL_EPENA | EPCTL_CNAK, epout0->ctl);
  TEST_ASSERT_EQUAL_HEX32(1u << DOEPTSIZ_PKTCNT_Pos, epout0->doeptsiz);
}
