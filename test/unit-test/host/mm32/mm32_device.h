// SPDX-License-Identifier: MIT
#ifndef MM32_DEVICE_H_
#define MM32_DEVICE_H_
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t u32;
typedef enum {
  USB_FS_IRQn = 67
} IRQn_Type;

extern bool test_nvic_enabled;

static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; test_nvic_enabled = true; }
static inline void NVIC_DisableIRQ(IRQn_Type irq) { (void) irq; test_nvic_enabled = false; }
static inline void NVIC_ClearPendingIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_SetPriority(IRQn_Type irq, uint32_t priority) { (void) irq; (void) priority; }
static inline void __DSB(void) {}
static inline void __NOP(void) {}
#endif
