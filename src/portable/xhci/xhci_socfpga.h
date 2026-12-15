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

  static void usb3_isr(void *arg) {
    (void) arg;
    tusb_int_handler(1, true);
  }

  TU_ATTR_ALWAYS_INLINE static inline bool register_usb3_isr(void) {
    int err;

    err = interrupt_register_isr(USB3_IRQn, usb3_isr, NULL);
    if (err != 0) {
      return false;
    }

    err = interrupt_enable(USB3_IRQn, GIC_INTERRUPT_PRIORITY_USB3);
    if (err != 0) {
      return false;
    }

    return true;
  }
#endif // CFG_TUSB_MCU == OPT_MCU_SOCFPGA

#ifdef __cplusplus
}
#endif

#endif
