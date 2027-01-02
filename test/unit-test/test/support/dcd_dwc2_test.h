/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef DCD_DWC2_TEST_H_
#define DCD_DWC2_TEST_H_

#include "device/dcd.h"
#include "portable/synopsys/dwc2/dwc2_type.h"

// Supply the controller port with RAM registers; no vendor SDK or physical MMIO. Include dcd_dwc2.c after this.
#define TUSB_DWC2_COMMON_H
#define DWC2_EP_MAX 8
static dwc2_regs_t test_regs;
static const dwc2_controller_t _dwc2_controller[] = {
  {.reg_base = (uintptr_t) &test_regs, .ep_count = DWC2_EP_MAX, .otg_dfifo_depth = 1024}
};
#define DWC2_REG(rhport) ((void) (rhport), &test_regs)

static void dwc2_remote_wakeup_delay(void) {}

static void dfifo_flush_tx(dwc2_regs_t* dwc2, uint8_t fnum) {
  (void) dwc2;
  (void) fnum;
}

static void dfifo_flush_rx(dwc2_regs_t* dwc2) {
  (void) dwc2;
}

static unsigned words_discarded; // by dfifo_discard_word()
static void dfifo_discard_word(dwc2_regs_t* dwc2) {
  (void) dwc2;
  words_discarded++;
}

static bool dwc2_clock_init(uint8_t rhport, tusb_role_t role) {
  (void) rhport;
  (void) role;
  return true;
}

static void dwc2_int_set(uint8_t rhport, tusb_role_t role, bool enabled) {
  (void) rhport;
  (void) role;
  (void) enabled;
}

static bool dwc2_core_is_highspeed_phy(dwc2_regs_t* dwc2, bool prefer_hs_phy) {
  (void) dwc2;
  return prefer_hs_phy;
}

static bool dwc2_core_init(uint8_t rhport, bool is_hs_phy, bool is_dma) {
  (void) rhport;
  (void) is_hs_phy;
  (void) is_dma;
  return true;
}

static void dwc2_core_deinit(uint8_t rhport) {
  (void) rhport;
}

#endif
