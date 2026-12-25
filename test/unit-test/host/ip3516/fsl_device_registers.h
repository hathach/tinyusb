// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: the fixture maps the host registers of the LPC55 to RAM.
#ifndef FSL_DEVICE_REGISTERS_H_
#define FSL_DEVICE_REGISTERS_H_
#include <stdint.h>

typedef struct {
  volatile uint32_t HCSPARAMS, FLADJ_FRINDEX, ATLPTD, ISOPTD, INTPTD, DATAPAYLOAD, USBCMD, USBSTS, USBINTR, PORTSC1,
    ATLPTDD, ATLPTDS, ISOPTDD, ISOPTDS, INTPTDD, INTPTDS, LASTPTD, PORTMODE;
} USBHSH_Type;
USBHSH_Type* test_usbhsh(void); // called for every register access
#define USBHSH test_usbhsh()

#define USBHSH_HCSPARAMS_PPC_MASK           0x10u
#define USBHSH_FLADJ_FRINDEX_FRINDEX_MASK   0x3fff0000u
#define USBHSH_FLADJ_FRINDEX_FRINDEX_SHIFT  16u
#define USBHSH_ATLPTD_ATL_BASE_MASK         0xfffffe00u
#define USBHSH_ISOPTD_ISO_BASE_MASK         0xfffffc00u
#define USBHSH_INTPTD_INT_BASE_MASK         0xfffffc00u
#define USBHSH_DATAPAYLOAD_DAT_BASE_MASK    0xffff0000u
#define USBHSH_USBCMD_RS_MASK               0x1u
#define USBHSH_USBCMD_HCRESET_MASK          0x2u
#define USBHSH_USBCMD_FLS_MASK              0xcu
#define USBHSH_USBCMD_FLS_SHIFT             2u
#define USBHSH_USBCMD_ATL_EN_MASK           0x100u
#define USBHSH_USBCMD_ISO_EN_MASK           0x200u
#define USBHSH_USBCMD_INT_EN_MASK           0x400u
#define USBHSH_USBSTS_PCD_MASK              0x4u
#define USBHSH_USBSTS_FLR_MASK              0x8u
#define USBHSH_USBSTS_ATL_IRQ_MASK          0x10000u
#define USBHSH_USBSTS_ISO_IRQ_MASK          0x20000u
#define USBHSH_USBSTS_INT_IRQ_MASK          0x40000u
#define USBHSH_USBINTR_PCDE_MASK            0x4u
#define USBHSH_USBINTR_FLRE_MASK            0x8u
#define USBHSH_USBINTR_ATL_IRQ_E_MASK       0x10000u
#define USBHSH_USBINTR_ISO_IRQ_E_MASK       0x20000u
#define USBHSH_USBINTR_INT_IRQ_E_MASK       0x40000u
#define USBHSH_PORTSC1_CCS_MASK             0x1u
#define USBHSH_PORTSC1_CSC_MASK             0x2u
#define USBHSH_PORTSC1_PEDC_MASK            0x8u
#define USBHSH_PORTSC1_OCC_MASK             0x20u
#define USBHSH_PORTSC1_PR_MASK              0x100u
#define USBHSH_PORTSC1_PP_MASK              0x1000u
#define USBHSH_PORTSC1_PSPD_MASK            0x300000u
#define USBHSH_PORTSC1_PSPD_SHIFT           20u
#define USBHSH_LASTPTD_ATL_LAST(x)          ((uint32_t) (x))
#define USBHSH_LASTPTD_ISO_LAST(x)          ((uint32_t) (x) << 8)
#define USBHSH_LASTPTD_INT_LAST(x)          ((uint32_t) (x) << 16)
#define USBHSH_PORTMODE_DEV_ENABLE_MASK     0x10000u
#define USBHSH_PORTMODE_SW_CTRL_PDCOM_MASK  0x40000u

#define USB1_IRQn 47
#define NVIC_EnableIRQ(irq)  ((void) (irq))
#define NVIC_DisableIRQ(irq) ((void) (irq))
#endif
