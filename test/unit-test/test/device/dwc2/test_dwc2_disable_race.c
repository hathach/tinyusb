/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "test_watchdog.h"

#include "tusb_option.h"
#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "dcd_dwc2_test.h"

// The global OUT NAK is lifted: what the endpoint would answer from here on
static uint32_t ctl_at_cgonak;
static uint32_t lift_gonak(void);
#undef DCTL_CGONAK
#define DCTL_CGONAK lift_gonak()

// Compile the driver itself, against the registers above.
#include "../../../../../src/portable/synopsys/dwc2/dcd_dwc2.c"

enum {
  RHPORT = 0,
  EPNUM  = 1,
  MPS    = 64
};

static uint8_t           buf[4 * MPS];
static dwc2_dep_t* const epin  = &test_regs.epin[EPNUM];
static dwc2_dep_t* const epout = &test_regs.epout[EPNUM];

static uint32_t lift_gonak(void) {
  ctl_at_cgonak = epout->ctl;
  return DCTL_CGONAK_Msk;
}

static unsigned xfer_events;

void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) { (void) in_isr; }

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
  }
}

bool dcd_dcache_clean(const void* addr, uint32_t data_size) {
  (void) addr; (void) data_size;
  return true;
}
bool dcd_dcache_invalidate(const void* addr, uint32_t data_size) {
  (void) addr; (void) data_size;
  return true;
}

void tu_hwfifo_write(volatile void* fifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo; (void) src; (void) len; (void) access_mode;
}
void tu_hwfifo_read(const volatile void* fifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo; (void) dest; (void) len; (void) access_mode;
}

static void use_dma(void) {
  const dwc2_ghwcfg2_t ghwcfg2 = {.num_dev_ep = DWC2_EP_MAX - 1, .arch = GHWCFG2_ARCH_INTERNAL_DMA};
  test_regs.ghwcfg2 = ghwcfg2.value;
}

static void arm(uint8_t ep_addr) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = TUSB_XFER_BULK},
    .wMaxPacketSize   = MPS
  };
  edpt_activate(RHPORT, &desc);
  _dcd_data.tx_allocated |= TU_BIT(EPNUM);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, ep_addr, buf, sizeof(buf), false));
}

// An endpoint interrupt with these bits set in the core. The register clears a bit by a write of 1, RAM does not
static void ep_irq(uint8_t dir, uint32_t latched) {
  dwc2_dep_t* dep = (dir == TUSB_DIR_IN) ? epin : epout;
  test_regs.daint = TU_BIT(EPNUM + DAINT_SHIFT(dir));
  dep->intr       = latched;
  handle_ep_irq(RHPORT, dir);
  dep->intr       = latched & ~dep->intr;
  test_regs.daint = 0;
}

void setUp(void) {
  memset(&test_regs, 0, sizeof(test_regs));
  memset(&_dcd_data, 0, sizeof(_dcd_data));
  memset(xfer_status, 0, sizeof(xfer_status));
  const dwc2_ghwcfg2_t ghwcfg2 = {.num_dev_ep = DWC2_EP_MAX - 1};
  test_regs.ghwcfg2 = ghwcfg2.value;
  xfer_events       = 0;
  ctl_at_cgonak     = 0;
}

void tearDown(void) {
  test_watchdog_disarm();
}

// edpt_disable() polls INEPNE: an interrupt between its SNAK and its read must leave it latched
static void check_inepne_stays(void) {
  arm(EPNUM | TUSB_DIR_IN_MASK);
  ep_irq(TUSB_DIR_IN, DIEPINT_XFRC | DIEPINT_TOC | DIEPINT_INEPNE);
  TEST_ASSERT_EQUAL_HEX32(DIEPINT_INEPNE, epin->intr);
  TEST_ASSERT_EQUAL(1, xfer_events);
}

void test_in_irq_leaves_inepne_slave(void) {
  check_inepne_stays();
}

void test_in_irq_leaves_inepne_dma(void) {
  use_dma();
  check_inepne_stays();
}

// Only DMA mode uses the OUT endpoint interrupt. Bit 6 is Back2BackSETup there, not INEPNE
void test_out_irq_clears_all_dma(void) {
  use_dma();
  arm(EPNUM);
  ep_irq(TUSB_DIR_OUT, DOEPINT_XFRC | DOEPINT_B2BSTUP);
  TEST_ASSERT_EQUAL_HEX32(0, epout->intr);
  TEST_ASSERT_EQUAL(1, xfer_events);
}

#ifndef _WIN32
// SIGALRM is the core, and the USB interrupt that hits edpt_disable() in a wait
typedef enum {
  XFER_COMPLETES, // the last packet is acknowledged before the NAK takes effect
  XFER_COMPLETES_NO_INEPNE,
  XFER_GOES_ON,   // TXFE: the endpoint stays enabled until the EPDIS
} core_mode_t;

static core_mode_t core_mode;
static uint8_t     core_dir;
static unsigned    core_ticks;
static uint32_t    disable_ctl; // at the disable

static void core_interrupt(int sig) {
  (void) sig;
  dwc2_dep_t* dep = (core_dir == TUSB_DIR_IN) ? epin : epout;
  alarm(1);
  switch (core_ticks++) {
    case 0: { // NAK in effect
      test_regs.gintsts = GINTSTS_BOUTNAKEFF;
      uint32_t latched = 0;
      if (core_dir == TUSB_DIR_IN && core_mode != XFER_COMPLETES_NO_INEPNE) {
        latched |= DIEPINT_INEPNE;
      }
      if (core_mode != XFER_GOES_ON) {
        dep->ctl &= ~EPCTL_EPENA;
        latched |= DIEPINT_XFRC;
      }
      ep_irq(core_dir, latched);
      break;
    }

    case 1: // endpoint disabled, and an interrupt that clears EPDISD
      TEST_ASSERT_BITS_HIGH_MESSAGE(EPCTL_EPDIS, dep->ctl, "edpt_disable() waits for a bit that never comes");
      TEST_ASSERT_EQUAL(XFER_GOES_ON, core_mode);
      disable_ctl = dep->ctl;
      dep->ctl &= ~(EPCTL_EPENA | EPCTL_EPDIS);
      dep->intr = 0;
      break;

    default: TEST_FAIL_MESSAGE("edpt_disable() waits for a bit that never comes"); break;
  }
}

static void check_disable(uint8_t dir, core_mode_t mode, bool stall) {
  const uint8_t ep_addr = tu_edpt_addr(EPNUM, dir);
  dwc2_dep_t*   dep     = (dir == TUSB_DIR_IN) ? epin : epout;
  arm(ep_addr);
  dep->intr  = 0;
  core_mode  = mode;
  core_dir   = dir;
  core_ticks = 0;
  test_watchdog_arm(core_interrupt, 1);

  edpt_disable(RHPORT, ep_addr, stall, false);
  TEST_ASSERT_EQUAL(mode == XFER_GOES_ON ? 2 : 1, core_ticks);
  TEST_ASSERT_BITS_LOW(EPCTL_EPENA | EPCTL_EPDIS, dep->ctl);
  if (stall) {
    TEST_ASSERT_BITS_HIGH(EPCTL_STALL, dep->ctl);
  } else {
    TEST_ASSERT_BITS_LOW(EPCTL_STALL | EPCTL_USBAEP, dep->ctl);
  }
}

void test_disable_in_when_the_transfer_completes_first(void) {
  check_disable(TUSB_DIR_IN, XFER_COMPLETES, false);
}

void test_stall_in_when_the_transfer_completes_first(void) {
  check_disable(TUSB_DIR_IN, XFER_COMPLETES, true);
}

void test_stall_in_when_the_transfer_completes_without_inepne_dma(void) {
  use_dma();
  check_disable(TUSB_DIR_IN, XFER_COMPLETES_NO_INEPNE, true);
}

void test_stall_in_when_the_transfer_goes_on(void) {
  check_disable(TUSB_DIR_IN, XFER_GOES_ON, true);
}

void test_disable_out_when_the_transfer_completes_first_dma(void) {
  use_dma();
  check_disable(TUSB_DIR_OUT, XFER_COMPLETES, false);
}

void test_stall_out_when_the_transfer_goes_on_dma(void) {
  use_dma();
  check_disable(TUSB_DIR_OUT, XFER_GOES_ON, true);
}

// Programming Guide v4.20a 7.5.2: STALL instead of SNAK in the disable. Without the NAK, the core takes a packet once
// the stall is cleared. In DMA mode nothing drains it from the RX FIFO, and it blocks the next SETUP
void test_cleared_stall_leaves_the_nak_of_an_out_endpoint_dma(void) {
  use_dma();
  check_disable(TUSB_DIR_OUT, XFER_GOES_ON, true);
  TEST_ASSERT_BITS_HIGH(EPCTL_STALL, disable_ctl);
  TEST_ASSERT_BITS_LOW(EPCTL_SNAK, disable_ctl);
  TEST_ASSERT_BITS_HIGH(EPCTL_STALL | EPCTL_SNAK, ctl_at_cgonak);

  dcd_edpt_clear_stall(RHPORT, EPNUM);
  TEST_ASSERT_BITS_HIGH(EPCTL_SNAK | EPCTL_USBAEP, epout->ctl);
  TEST_ASSERT_BITS_LOW(EPCTL_STALL | EPCTL_EPENA, epout->ctl);
}
#endif
