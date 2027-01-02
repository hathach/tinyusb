// SPDX-License-Identifier: MIT
#ifndef FSL_DEVICE_REGISTERS_H_
#define FSL_DEVICE_REGISTERS_H_
#include <stdbool.h>
#include <stdint.h>

// Every register access and every interrupt mask change goes through the test
void* hc_access(void);
void irq_set(bool enable);
bool irq_get(void);

#define USB0_BASE hc_access()
#define USB0_IRQn 0
#define NVIC_EnableIRQ(irq) irq_set(true)
#define NVIC_DisableIRQ(irq) irq_set(false)
#define NVIC_GetEnableIRQ(irq) irq_get()
#define NVIC_ClearPendingIRQ(irq) ((void)(irq))
#define __DSB() ((void)0)
#define __NOP() ((void)0)
#define SystemCoreClock 120000u

#define USB_ADDR_LSEN_MASK               0x80U
#define USB_CTL_HOSTMODEEN_MASK          0x8U
#define USB_CTL_JSTATE_MASK              0x80U
#define USB_CTL_ODDRST_MASK              0x2U
#define USB_CTL_RESET_MASK               0x10U
#define USB_CTL_SE0_MASK                 0x40U
#define USB_CTL_TXSUSPENDTOKENBUSY_MASK  0x20U
#define USB_CTL_USBENSOFEN_MASK          0x1U
#define USB_ENDPT_EPCTLDIS_MASK          0x10U
#define USB_ENDPT_EPHSHK_MASK            0x1U
#define USB_ENDPT_EPRXEN_MASK            0x8U
#define USB_ENDPT_EPTXEN_MASK            0x4U
#define USB_ENDPT_HOSTWOHUB_MASK         0x80U
#define USB_ENDPT_RETRYDIS_MASK          0x40U
#define USB_INTEN_ATTACHEN_MASK          0x40U
#define USB_INTEN_ERROREN_MASK           0x2U
#define USB_INTEN_STALLEN_MASK           0x80U
#define USB_INTEN_TOKDNEEN_MASK          0x8U
#define USB_INTEN_USBRSTEN_MASK          0x1U
#define USB_ISTAT_ATTACH_MASK            0x40U
#define USB_ISTAT_ERROR_MASK             0x2U
#define USB_ISTAT_SOFTOK_MASK            0x4U
#define USB_ISTAT_STALL_MASK             0x80U
#define USB_ISTAT_TOKDNE_MASK            0x8U
#define USB_ISTAT_USBRST_MASK            0x1U
#define USB_STAT_ODD_MASK                0x4U
#define USB_STAT_TX_MASK                 0x8U
#define USB_TOKEN_TOKENENDPT_MASK        0xFU
#define USB_TOKEN_TOKENPID_SHIFT         4U
#define USB_USBCTRL_PDE_MASK             0x40U
#define USB_USBCTRL_SUSP_MASK            0x80U
#define USB_USBTRC0_USBRESET_MASK        0x80U
#endif
