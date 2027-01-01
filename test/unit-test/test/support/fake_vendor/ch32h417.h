/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the WCH CH32H417 SDK header, used ONLY by test_dcd_wch_ss2.c. Declares exactly the surface
// portable/wch/wch_ss2/dcd_wch_ss2.c references (USB bits in ch32h417_usb.h): the USBSS device registers, with the
// SDK's layout, RCC and TIM12, as RAM the test defines, and the RCC and NVIC calls, which the test stubs.
#ifndef CH32H417_H
#define CH32H417_H

#include <stdint.h>

#define __IO volatile
#define __NOP() ((void) 0)

typedef enum {
  USBSS_IRQn      = 62,
  USBSS_LINK_IRQn = 63,
  TIM12_IRQn      = 93
} IRQn_Type;

typedef enum {
  DISABLE = 0,
  ENABLE  = !DISABLE
} FunctionalState;

typedef struct {
  __IO uint8_t  UEP_TX_CFG;
  __IO uint8_t  UEP_TX_CR;
  __IO uint8_t  UEP_TX_SEQ;
  __IO uint8_t  UEP_TX_ST;
  __IO uint8_t  UEP_TX_CHAIN_CR;
  __IO uint8_t  UEP_TX_CHAIN_ST;
  __IO uint16_t UEP_TX_CHAIN_LEN;
  __IO uint8_t  UEP_TX_CHAIN_EXP_NUMP;
  __IO uint8_t  UEP_TX_CHAIN_NUMP;
  __IO uint16_t UEP_TX_DMA_OFS;
  __IO uint32_t UEP_TX_DMA;
} USBSS_EP_TX_TypeDef;

typedef struct {
  __IO uint8_t  UEP_RX_CFG;
  __IO uint8_t  UEP_RX_CR;
  __IO uint8_t  UEP_RX_SEQ;
  __IO uint8_t  UEP_RX_ST;
  __IO uint8_t  UEP_RX_CHAIN_CR;
  __IO uint8_t  UEP_RX_CHAIN_ST;
  __IO uint16_t UEP_RX_CHAIN_LEN;
  __IO uint8_t  UEP_RX_CHAIN_MAX_NUMP;
  __IO uint8_t  UEP_RX_CHAIN_NUMP;
  __IO uint16_t UEP_RX_DMA_OFS;
  __IO uint32_t UEP_RX_DMA;
} USBSS_EP_RX_TypeDef;

typedef struct {
  __IO uint32_t LINK_CFG;
  __IO uint32_t LINK_CTRL;
  __IO uint32_t LINK_INT_CTRL;
  __IO uint32_t LINK_INT_FLAG;
  __IO uint32_t LINK_STATUS;
  uint8_t       Reserved0[3];
  __IO uint8_t  LINK_ITP_PRE;
  uint8_t       Reserved1[5];
  __IO uint8_t  LINK_U2_INACT_TIMER;
  uint8_t       Reserved2[10];
  __IO uint8_t  LINK_U1_WKUP_FILTER;
  uint8_t       Reserved3[1];
  __IO uint16_t LINK_U1_WKUP_TMR;
  __IO uint8_t  LINK_U2_WKUP_FILTER;
  uint8_t       Reserved4[3];
  __IO uint8_t  LINK_U3_WKUP_FILTER;
  uint8_t       Reserved5[1];
  __IO uint16_t LINK_U3_WKUP_TMR;
  uint8_t       Reserved6[12];
  __IO uint16_t LINK_ISO_DLY;
  uint8_t       Reserved7[14];
  __IO uint16_t LINK_LPM_CR;
  uint8_t       Reserved8[2];
  __IO uint32_t LINK_LMP_PORT_CAP;
  __IO uint32_t LINK_LMP_RX_DATA0;
  __IO uint32_t LINK_LMP_RX_DATA1;
  __IO uint32_t LINK_LMP_RX_DATA2;
  __IO uint32_t LINK_LMP_TX_DATA0;
  __IO uint32_t LINK_LMP_TX_DATA1;
  __IO uint32_t LINK_LMP_TX_DATA2;
  __IO uint32_t USB_CONTROL;
  __IO uint32_t USB_STATUS;
  __IO uint32_t USB_ITP;
  __IO uint32_t USB_ITP_ADJ;
  __IO uint16_t UEP_TX_EN;
  __IO uint16_t UEP_RX_EN;
  __IO uint32_t UEP0_TX_CTRL;
  __IO uint32_t UEP0_RX_CTRL;
  __IO uint32_t UEP0_TX_DMA;
  __IO uint32_t UEP0_RX_DMA;
  __IO uint32_t UEP0_TX_DMA_OFS;
  __IO uint32_t UEP0_RX_DMA_OFS;
  uint8_t       Reserved9[36];
  __IO USBSS_EP_TX_TypeDef EP1_TX;
  __IO USBSS_EP_RX_TypeDef EP1_RX;
  __IO USBSS_EP_TX_TypeDef EP2_TX;
  __IO USBSS_EP_RX_TypeDef EP2_RX;
  __IO USBSS_EP_TX_TypeDef EP3_TX;
  __IO USBSS_EP_RX_TypeDef EP3_RX;
  __IO USBSS_EP_TX_TypeDef EP4_TX;
  __IO USBSS_EP_RX_TypeDef EP4_RX;
  __IO USBSS_EP_TX_TypeDef EP5_TX;
  __IO USBSS_EP_RX_TypeDef EP5_RX;
  __IO USBSS_EP_TX_TypeDef EP6_TX;
  __IO USBSS_EP_RX_TypeDef EP6_RX;
  __IO USBSS_EP_TX_TypeDef EP7_TX;
  __IO USBSS_EP_RX_TypeDef EP7_RX;
} USBSSD_TypeDef;

extern USBSSD_TypeDef test_usbssd;
#define USBSSD (&test_usbssd)

// only the registers the driver uses, not the SDK's layout
typedef struct {
  __IO uint32_t CTLR;
} RCC_TypeDef;

extern RCC_TypeDef test_rcc;
#define RCC (&test_rcc)

#define RCC_USBSS_PLLON     ((uint32_t) 0x00400000)
#define RCC_USBSS_PLLRDY    ((uint32_t) 0x00800000)
#define RCC_HBPeriph_USBSS  ((uint32_t) 0x00001000)
#define RCC_HB2Periph_TIM12 ((uint32_t) 0x00400000)

typedef struct {
  uint32_t HCLK_Frequency;
} RCC_ClocksTypeDef;

void RCC_GetClocksFreq(RCC_ClocksTypeDef* RCC_Clocks);
void RCC_HBPeriphClockCmd(uint32_t RCC_HBPeriph, FunctionalState NewState);
void RCC_HB2PeriphClockCmd(uint32_t RCC_HB2Periph, FunctionalState NewState);
void RCC_PIPECmd(FunctionalState NewState);
void RCC_UTMIcmd(FunctionalState NewState);

// only the registers the driver uses, not the SDK's layout
typedef struct {
  __IO uint16_t CTLR1;
  __IO uint16_t DMAINTENR;
  __IO uint16_t INTFR;
  __IO uint16_t SWEVGR;
  __IO uint32_t CNT_32;
  __IO uint16_t PSC;
  __IO uint32_t ATRLR_32;
} TIM_TypeDef;

extern TIM_TypeDef test_tim12;
#define TIM12 (&test_tim12)

#define TIM_CEN ((uint16_t) 0x0001)
#define TIM_UG  ((uint8_t) 0x01)

void NVIC_EnableIRQ(IRQn_Type IRQn);
void NVIC_DisableIRQ(IRQn_Type IRQn);

#endif
