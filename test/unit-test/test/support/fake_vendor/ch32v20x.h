/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the WCH CH32V20x SDK header, used ONLY by the USBFS driver tests (built with
// CFG_TUSB_MCU=OPT_MCU_CH32V20X). Declares exactly the surface portable/wch/usbfs/{dcd,hcd}_wch_usbfs.c
// reference: the USBFS registers, as RAM the test defines, and the NVIC calls, which the test stubs.
#ifndef CH32V20X_H
#define CH32V20X_H

#include <stdint.h>

#define __IO volatile

typedef enum {
  USBFS_IRQn = 0
} IRQn_Type;

#define USBHD_IRQn USBFS_IRQn

// Same layout as the SDK's USBFSH_TypeDef
typedef struct {
  __IO uint8_t  BASE_CTRL;
  __IO uint8_t  HOST_CTRL;
  __IO uint8_t  INT_EN;
  __IO uint8_t  DEV_ADDR;
  __IO uint8_t  Reserve0;
  __IO uint8_t  MIS_ST;
  __IO uint8_t  INT_FG;
  __IO uint8_t  INT_ST;
  __IO uint16_t RX_LEN;
  __IO uint16_t Reserve1;
  __IO uint8_t  Reserve2;
  __IO uint8_t  HOST_EP_MOD;
  __IO uint16_t Reserve3;
  __IO uint32_t Reserve4;
  __IO uint32_t Reserve5;
  __IO uint32_t HOST_RX_DMA;
  __IO uint32_t HOST_TX_DMA;
  __IO uint32_t Reserve6;
  __IO uint32_t Reserve7;
  __IO uint32_t Reserve8;
  __IO uint32_t Reserve9;
  __IO uint32_t Reserve10;
  __IO uint16_t Reserve11;
  __IO uint16_t HOST_SETUP;
  __IO uint8_t  HOST_EP_PID;
  __IO uint8_t  Reserve12;
  __IO uint8_t  Reserve13;
  __IO uint8_t  HOST_RX_CTRL;
  __IO uint16_t HOST_TX_LEN;
  __IO uint8_t  HOST_TX_CTRL;
  __IO uint8_t  Reserve14;
  __IO uint32_t Reserve15;
  __IO uint32_t Reserve16;
  __IO uint32_t Reserve17;
  __IO uint32_t Reserve18;
  __IO uint32_t Reserve19;
  __IO uint32_t OTG_CR;
  __IO uint32_t OTG_SR;
} USBFSH_TypeDef;

extern USBFSH_TypeDef test_usbfsh;
#define USBFSH (&test_usbfsh)

// Same layout as the SDK's USBFSD_TypeDef
typedef struct {
  __IO uint8_t  BASE_CTRL;
  __IO uint8_t  UDEV_CTRL;
  __IO uint8_t  INT_EN;
  __IO uint8_t  DEV_ADDR;
  __IO uint8_t  Reserve0;
  __IO uint8_t  MIS_ST;
  __IO uint8_t  INT_FG;
  __IO uint8_t  INT_ST;
  __IO uint32_t RX_LEN;
  __IO uint8_t  UEP4_1_MOD;
  __IO uint8_t  UEP2_3_MOD;
  __IO uint8_t  UEP5_6_MOD;
  __IO uint8_t  UEP7_MOD;
  __IO uint32_t UEP0_DMA;
  __IO uint32_t UEP1_DMA;
  __IO uint32_t UEP2_DMA;
  __IO uint32_t UEP3_DMA;
  __IO uint32_t UEP4_DMA;
  __IO uint32_t UEP5_DMA;
  __IO uint32_t UEP6_DMA;
  __IO uint32_t UEP7_DMA;
  __IO uint16_t UEP0_TX_LEN;
  __IO uint8_t  UEP0_TX_CTRL;
  __IO uint8_t  UEP0_RX_CTRL;
  __IO uint16_t UEP1_TX_LEN;
  __IO uint8_t  UEP1_TX_CTRL;
  __IO uint8_t  UEP1_RX_CTRL;
  __IO uint16_t UEP2_TX_LEN;
  __IO uint8_t  UEP2_TX_CTRL;
  __IO uint8_t  UEP2_RX_CTRL;
  __IO uint16_t UEP3_TX_LEN;
  __IO uint8_t  UEP3_TX_CTRL;
  __IO uint8_t  UEP3_RX_CTRL;
  __IO uint16_t UEP4_TX_LEN;
  __IO uint8_t  UEP4_TX_CTRL;
  __IO uint8_t  UEP4_RX_CTRL;
  __IO uint16_t UEP5_TX_LEN;
  __IO uint8_t  UEP5_TX_CTRL;
  __IO uint8_t  UEP5_RX_CTRL;
  __IO uint16_t UEP6_TX_LEN;
  __IO uint8_t  UEP6_TX_CTRL;
  __IO uint8_t  UEP6_RX_CTRL;
  __IO uint16_t UEP7_TX_LEN;
  __IO uint8_t  UEP7_TX_CTRL;
  __IO uint8_t  UEP7_RX_CTRL;
  __IO uint32_t Reserve1;
  __IO uint32_t OTG_CR;
  __IO uint32_t OTG_SR;
} USBFSD_TypeDef;

extern USBFSD_TypeDef test_usbfsd;
#define USBOTG_FS (&test_usbfsd)

void NVIC_EnableIRQ(IRQn_Type IRQn);
void NVIC_DisableIRQ(IRQn_Type IRQn);

#endif
