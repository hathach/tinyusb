/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the Allwinner F1C100s SDK header, used ONLY by the sunxi driver test (built with
// CFG_TUSB_MCU=OPT_MCU_F1C100S): the interrupt controller calls of dcd_sunxi_musb.c, which the test stubs.
#ifndef F1C100S_IRQ_H
#define F1C100S_IRQ_H

#include <stdint.h>

#define F1C100S_IRQ_USBOTG 26

typedef void (*IRQHandleTypeDef)(void);

void f1c100s_intc_set_isr(uint8_t nIRQ, IRQHandleTypeDef handle);
void f1c100s_intc_enable_irq(uint8_t nIRQ);
void f1c100s_intc_disable_irq(uint8_t nIRQ);
void f1c100s_intc_unmask_irq(uint8_t nIRQ);
void f1c100s_intc_mask_irq(uint8_t nIRQ);
void f1c100s_intc_clear_pend(uint8_t nIRQ);

#endif
