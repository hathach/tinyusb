/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the WCH CH569 SDK header, used ONLY by test_dcd_ch56x_usbhs.c and test_dcd_wch_ss1_*.c.
// Declares exactly the surface portable/wch/ch56x_usbhs/dcd_ch56x_usbhs.c and portable/wch/wch_ss1/dcd_wch_ss1.c
// reference, with the SDK's offsets and bit values: the USB2 and USB3 device registers and the USB2 fallback's TMR0, as
// RAM the test defines.
#ifndef CH56XSFR_H
#define CH56XSFR_H

#include <stdint.h>

extern uint32_t test_usb_regs[0x90 / 4];
#define USB_BASE_ADDR ((uintptr_t) test_usb_regs)

#define R8_USB_CTRL      (*(volatile uint8_t*) (USB_BASE_ADDR + 0x00))
#define R8_USB_INT_EN    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x02))
#define R8_USB_DEV_AD    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x03))
#define R16_USB_FRAME_NO (*(volatile uint16_t*) (USB_BASE_ADDR + 0x04))
#define R8_USB_SUSPEND   (*(volatile uint8_t*) (USB_BASE_ADDR + 0x06))
#define R8_USB_MIS_ST    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x09))
#define R8_USB_INT_FG    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x0a))
#define R8_USB_INT_ST    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x0b))
#define R16_USB_RX_LEN   (*(volatile uint16_t*) (USB_BASE_ADDR + 0x0c))
#define R8_UEP4_1_MOD    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x10))
#define R8_UEP2_3_MOD    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x11))
#define R8_UEP5_6_MOD    (*(volatile uint8_t*) (USB_BASE_ADDR + 0x12))
#define R8_UEP7_MOD      (*(volatile uint8_t*) (USB_BASE_ADDR + 0x13))
#define R32_UEP0_RT_DMA  (*(volatile uint32_t*) (USB_BASE_ADDR + 0x14))
#define R16_UEP0_MAX_LEN (*(volatile uint16_t*) (USB_BASE_ADDR + 0x50))
#define R16_UEP0_T_LEN   (*(volatile uint16_t*) (USB_BASE_ADDR + 0x70))
#define R8_UEP0_TX_CTRL  (*(volatile uint8_t*) (USB_BASE_ADDR + 0x72))
#define R8_UEP0_RX_CTRL  (*(volatile uint8_t*) (USB_BASE_ADDR + 0x73))

#define RB_DEV_ENDP_MASK   0x0F
#define RB_DEV_PU_EN       0x10
#define RB_DEV_TOKEN_MASK  0x30
#define RB_DEV_WAKEUP      0x02
#define RB_UEP1_RX_EN      0x80
#define RB_UEP1_TX_EN      0x40
#define RB_UEP2_RX_EN      0x08
#define RB_UEP2_TX_EN      0x04
#define RB_UEP3_RX_EN      0x80
#define RB_UEP3_TX_EN      0x40
#define RB_UEP4_RX_EN      0x08
#define RB_UEP4_TX_EN      0x04
#define RB_UEP5_RX_EN      0x08
#define RB_UEP5_TX_EN      0x04
#define RB_UEP6_RX_EN      0x80
#define RB_UEP6_TX_EN      0x40
#define RB_UEP7_RX_EN      0x08
#define RB_UEP7_TX_EN      0x04
#define RB_UEP_RRES_MASK   0x03
#define RB_UEP_RRES_NO     0x04
#define RB_UEP_R_TOG_0     (0 << 3)
#define RB_UEP_R_TOG_1     (1 << 3)
#define RB_UEP_R_TOG_MASK  0x18
#define RB_UEP_TRES_MASK   0x03
#define RB_UEP_TRES_NO     0x04
#define RB_UEP_T_TOG_0     (0 << 3)
#define RB_UEP_T_TOG_1     (1 << 3)
#define RB_UEP_T_TOG_MASK  0x18
#define RB_USBBUS_SUSPEND  0x04
#define RB_USB_CLR_ALL     0x02
#define RB_USB_DMA_EN      0x01
#define RB_USB_IE_BUSRST   0x01
#define RB_USB_IE_SETUPACT 0x20
#define RB_USB_IE_SOF      0x08
#define RB_USB_IE_SUSPEND  0x04
#define RB_USB_IE_TRANS    0x02
#define RB_USB_IF_BUSRST   0x01
#define RB_USB_IF_SETUOACT 0x20
#define RB_USB_IF_SUSPEND  0x04
#define RB_USB_IF_TRANSFER 0x02
#define RB_USB_INT_BUSY    0x08
#define RB_USB_RESET_SIE   0x04
#define RB_USB_ST_TOGOK    0x40
#define UCST_HS            0x20
#define UEP_R_RES_ACK      0x00
#define UEP_R_RES_NAK      0x02
#define UEP_R_RES_STALL    0x03
#define UEP_T_RES_ACK      0x00
#define UEP_T_RES_NAK      0x02
#define UEP_T_RES_STALL    0x03
#define UIS_TOKEN_IN       0x20
#define UIS_TOKEN_OUT      0x00
#define UIS_TOKEN_SOF      0x10

extern uint32_t test_tmr0_regs[0x10 / 4];
#define TMR0_BASE_ADDR ((uintptr_t) test_tmr0_regs)

#define R8_TMR0_CTRL_MOD (*(volatile uint8_t*) (TMR0_BASE_ADDR + 0x00))
#define R8_TMR0_INTER_EN (*(volatile uint8_t*) (TMR0_BASE_ADDR + 0x02))
#define R8_TMR0_INT_FLAG (*(volatile uint8_t*) (TMR0_BASE_ADDR + 0x06))
#define R32_TMR0_CNT_END (*(volatile uint32_t*) (TMR0_BASE_ADDR + 0x0c))

#define RB_TMR_ALL_CLEAR  0x02
#define RB_TMR_COUNT_EN   0x04
#define RB_TMR_IE_CYC_END 0x01
#define RB_TMR_IF_CYC_END 0x01

typedef struct {
  volatile uint32_t LINK_CFG, LINK_CTRL, LINK_INT_CTRL, LINK_INT_FLAG, LINK_STATUS, LINK_HP_BUF_CTRL, LINK_ERR_STATUS,
    LINK_ERR_CNT, USB_CONTROL, USB_STATUS, HOST_STATUS, USB_RX_LEN, USB_ITP, USB_ITP_ADJ, LINK_ISO_DLY, LINK_STREAM_ID,
    LINK_ROUTE_STRING, USB_FC_CTRL, LMP_TX_DATA0, LMP_TX_DATA1, LMP_TX_DATA2, LMP_PORT_CAP, LMP_RX_DATA0, LMP_RX_DATA1,
    LMP_RX_DATA2, TP_RX_DATA0, TP_RX_DATA1, TP_RX_DATA2, UEP_CFG, UEP0_DMA, UEP0_RX_CTRL, UEP0_TX_CTRL;
  volatile uint32_t UEP1_TX_DMA, UEP1_RX_DMA, UEP1_RX_CTRL, UEP1_TX_CTRL;
  volatile uint32_t UEP2_RX_DMA, UEP2_TX_DMA, UEP2_RX_CTRL, UEP2_TX_CTRL;
  volatile uint32_t UEP3_TX_DMA, UEP3_RX_DMA, UEP3_RX_CTRL, UEP3_TX_CTRL;
  volatile uint32_t UEP4_TX_DMA, UEP4_RX_DMA, UEP4_RX_CTRL, UEP4_TX_CTRL;
  volatile uint32_t UEP5_TX_DMA, UEP5_RX_DMA, UEP5_RX_CTRL, UEP5_TX_CTRL;
  volatile uint32_t UEP6_TX_DMA, UEP6_RX_DMA, UEP6_RX_CTRL, UEP6_TX_CTRL;
  volatile uint32_t UEP7_TX_DMA, UEP7_RX_DMA, UEP7_RX_CTRL, UEP7_TX_CTRL;
  volatile uint32_t UX_EXIT_TIMER;
} USBSS_TypeDef;

// a call per register access, for a test to act between two of them
USBSS_TypeDef* test_usbss(void);
#define USBSS test_usbss()

#endif
