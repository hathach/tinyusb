// SPDX-License-Identifier: MIT
#ifndef BSP_API_H_
#define BSP_API_H_
#include <stdbool.h>
#include <stdint.h>

typedef int IRQn_Type;
void irq_set(bool enable);
#define NVIC_EnableIRQ(irq) irq_set((irq) >= 0)
#define NVIC_DisableIRQ(irq) irq_set((irq) < 0)

typedef struct { volatile uint32_t MSTPCRB; } R_MSTP_Type;
extern R_MSTP_Type mstp;
#define R_MSTP (&mstp)
#define BSP_DELAY_UNITS_MICROSECONDS 1
#define R_BSP_SoftwareDelay(delay, unit) ((void)(delay), (void)(unit))
#endif
