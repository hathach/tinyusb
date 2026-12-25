// SPDX-License-Identifier: MIT
// Each register access of the host fixture goes through test_usb_base().
#ifndef STM32G0XX_H_
#define STM32G0XX_H_
#include <stdint.h>

extern uint32_t test_pma[2048 / 4];
uintptr_t test_usb_base(void);

#define USB_DRD_BASE    test_usb_base()
#define USB_DRD_PMAADDR ((uintptr_t) test_pma)
#define USB_BCDR_DPPU   0x8000u

typedef enum {
  USB_UCPD1_2_IRQn = 8
} IRQn_Type;

void test_irq_set(int enabled);
static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; test_irq_set(1); }
static inline void NVIC_DisableIRQ(IRQn_Type irq) { (void) irq; test_irq_set(0); }
static inline void __DSB(void) {}
static inline void __ISB(void) {}
#endif
