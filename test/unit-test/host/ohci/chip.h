// SPDX-License-Identifier: MIT
#ifndef CHIP_H_
#define CHIP_H_
// Every register access goes through the simulated controller
void* hc_access(void);
#define LPC_USB_BASE hc_access()
#define USB_IRQn 0
#define NVIC_EnableIRQ(irq) ((void)(irq))
#define NVIC_DisableIRQ(irq) ((void)(irq))
#endif
