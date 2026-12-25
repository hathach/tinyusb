// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: the register block is RAM.
#ifndef PY32F0XX_H_
#define PY32F0XX_H_
#include <stdint.h>

extern uint32_t test_usb_regs[24];
extern uint32_t SystemCoreClock;

#define USBD_BASE ((uintptr_t) test_usb_regs)

typedef enum {
  USB_IRQn = 31
} IRQn_Type;

static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_DisableIRQ(IRQn_Type irq) { (void) irq; }
static inline uint32_t NVIC_GetEnableIRQ(IRQn_Type irq) { (void) irq; return 1; }
static inline void NVIC_ClearPendingIRQ(IRQn_Type irq) { (void) irq; }
static inline void __NOP(void) {}
#endif
