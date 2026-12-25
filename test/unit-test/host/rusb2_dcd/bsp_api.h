// SPDX-License-Identifier: MIT
#ifndef BSP_API_H_
#define BSP_API_H_
#include <stdbool.h>
#include <stdint.h>

typedef int IRQn_Type;
#define NVIC_EnableIRQ(irq) ((void)(irq))
#define NVIC_DisableIRQ(irq) ((void)(irq))

typedef struct { volatile uint32_t MSTPCRB; } R_MSTP_Type;
extern R_MSTP_Type mstp;
#define R_MSTP (&mstp)
#define BSP_DELAY_UNITS_MICROSECONDS 1
void bsp_delay(void);
#define R_BSP_SoftwareDelay(delay, unit) ((void)(delay), (void)(unit), bsp_delay())
#endif
