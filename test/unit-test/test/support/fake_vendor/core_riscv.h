/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the CH569 SDK's core header, see CH56xSFR.h
#ifndef CORE_RISCV_H
#define CORE_RISCV_H

typedef enum {
  USBHS_IRQn = 0,
  USBSS_IRQn,
  LINK_IRQn,
  TMR0_IRQn
} IRQn_Type;

#define PFIC_EnableIRQ(_irq)       ((void) (_irq))
#define PFIC_DisableIRQ(_irq)      ((void) (_irq))
#define PFIC_ClearPendingIRQ(_irq) ((void) (_irq))

#endif
