/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef TUSB_XHCI_SOCFPGA_H_
#define TUSB_XHCI_SOCFPGA_H_

#include "tusb_option.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CFG_TUSB_MCU == OPT_MCU_SOCFPGA
  #define USB3_IRQn               126 // IRQ num for USB1 = 126
  #include "tusb.h"
  #include "socfpga_interrupt.h"
  #include "socfpga_interrupt_priority.h"
  #include "xhci_events.h"
  #include "xhci_commands.h"
  #include "xhci_endpoints.h"
  #include "xhci_doorbell.h"

  // One interrupt for the controller shared by the SS and HS rhports: call the xHCI handler directly, whichever
  // rhports are initialized. Events carry their own rhport (attach/detach) or device address (transfers).
  static void usb3_isr(void *arg) {
    (void) arg;
    hcd_int_handler(SOCFPGA_USB3_SS_PORT, true);
  }

  // Registers the handler only: the interrupt stays masked until usb3_irq_enable(), once the controller and the
  // driver state are set up
  TU_ATTR_ALWAYS_INLINE static inline bool register_usb3_isr(void) {
    return interrupt_register_isr(USB3_IRQn, usb3_isr, NULL) == 0;
  }

  // Unmasks the controller interrupt, after a successful xhci_init()
  TU_ATTR_ALWAYS_INLINE static inline bool usb3_irq_enable(void) {
    return interrupt_enable(USB3_IRQn, GIC_INTERRUPT_PRIORITY_USB3) == 0;
  }
#endif // CFG_TUSB_MCU == OPT_MCU_SOCFPGA

#ifdef __cplusplus
}
#endif

#endif
