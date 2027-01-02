// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: the fixture maps the register block to RAM and tracks the NVIC enable.
#ifndef MSP_H_
#define MSP_H_
#include <stdbool.h>
#include <stdint.h>

extern uint32_t test_usb_regs[0x350 / 4];
extern bool test_irq_enabled;
extern uint32_t SystemCoreClock;

#define USB0_BASE ((uintptr_t) test_usb_regs)

typedef enum {
  USB0_IRQn = 42
} IRQn_Type;

static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; test_irq_enabled = true; }
static inline void NVIC_DisableIRQ(IRQn_Type irq) { (void) irq; test_irq_enabled = false; }
static inline uint32_t NVIC_GetEnableIRQ(IRQn_Type irq) { (void) irq; return test_irq_enabled; }
static inline void NVIC_ClearPendingIRQ(IRQn_Type irq) { (void) irq; }
static inline void __NOP(void) {}
#endif
