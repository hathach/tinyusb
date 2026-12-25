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

// Compile the driver itself, against the registers above.
#include "../../../../../src/portable/synopsys/dwc2/dcd_dwc2.c"

enum {
  RHPORT = 0,
  EPNUM  = 1,
  MPS    = 196
};

static uint8_t           buf[MPS];
static dwc2_dep_t* const epout = &test_regs.epout[EPNUM];

void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) { (void) in_isr; }

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

void tu_hwfifo_write(volatile void* fifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo; (void) src; (void) len; (void) access_mode;
}
void tu_hwfifo_read(const volatile void* fifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo; (void) dest; (void) len; (void) access_mode;
}

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("driver waits for a disable the core was not asked for");
}

static tusb_desc_endpoint_t edpt_desc(uint8_t xfer_type) {
  return (tusb_desc_endpoint_t) {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = EPNUM,
    .bmAttributes     = {.xfer = xfer_type},
    .wMaxPacketSize   = MPS,
    .bInterval        = 1
  };
}

static void arm(uint8_t xfer_type) {
  const tusb_desc_endpoint_t desc = edpt_desc(xfer_type);
  edpt_activate(RHPORT, &desc);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EPNUM, buf, MPS, false));
  TEST_ASSERT_TRUE(edpt_is_enabled(epout));
}

// The core answers both waits at once: only the requests written are checked
static void core_ready(void) {
  test_regs.gintsts = GINTSTS_BOUTNAKEFF;
  epout->intr       = DOEPINT_EPDISD;
}

void setUp(void) {
  memset(&test_regs, 0, sizeof(test_regs));
  memset(xfer_status, 0, sizeof(xfer_status));
  test_watchdog_arm(spin_watchdog, 5);
}

void tearDown(void) {
  test_watchdog_disarm();
}

// Programming Guide v4.20a 7.5.1
void test_disable_armed_iso_out_sets_its_nak(void) {
  arm(TUSB_XFER_ISOCHRONOUS);
  core_ready();
  edpt_disable(RHPORT, EPNUM, false, false);
  TEST_ASSERT_BITS_HIGH(DCTL_SGONAK | DCTL_CGONAK, test_regs.dctl);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPDIS | EPCTL_SNAK, epout->ctl);
  TEST_ASSERT_BITS_LOW(EPCTL_STALL | EPCTL_USBAEP, epout->ctl);
}

// Programming Guide v4.20a 7.5.2: STALL instead of SNAK
void test_stall_armed_out_sets_stall_and_no_nak(void) {
  arm(TUSB_XFER_BULK);
  core_ready();
  dcd_edpt_stall(RHPORT, EPNUM);
  TEST_ASSERT_BITS_HIGH(EPCTL_EPDIS | EPCTL_STALL | EPCTL_USBAEP, epout->ctl);
  TEST_ASSERT_BITS_LOW(EPCTL_SNAK, epout->ctl);
}

// The sequence is for an endpoint that is enabled: without one, no global NAK and no wait
void test_activate_iso_out_not_enabled_does_not_wait(void) {
  const tusb_desc_endpoint_t desc = edpt_desc(TUSB_XFER_ISOCHRONOUS);
  TEST_ASSERT_TRUE(dcd_edpt_iso_activate(RHPORT, &desc));
  TEST_ASSERT_EQUAL_HEX32(0, test_regs.dctl);
  TEST_ASSERT_BITS_LOW(EPCTL_EPDIS, epout->ctl);
  TEST_ASSERT_BITS_HIGH(EPCTL_USBAEP, epout->ctl);
}

void test_reactivate_armed_iso_out_disables_it_first(void) {
  const tusb_desc_endpoint_t desc = edpt_desc(TUSB_XFER_ISOCHRONOUS);
  arm(TUSB_XFER_ISOCHRONOUS);
  core_ready();
  TEST_ASSERT_TRUE(dcd_edpt_iso_activate(RHPORT, &desc));
  TEST_ASSERT_BITS_HIGH(DCTL_SGONAK | DCTL_CGONAK, test_regs.dctl);
  TEST_ASSERT_FALSE(edpt_is_enabled(epout));
  TEST_ASSERT_BITS_HIGH(EPCTL_USBAEP, epout->ctl);
}
