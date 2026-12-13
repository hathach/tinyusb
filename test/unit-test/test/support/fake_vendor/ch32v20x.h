/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the WCH CH32V20x SDK header, used ONLY by test_hcd_wch_usbfs.c (the only
// unit test built with CFG_TUSB_MCU=OPT_MCU_CH32V20X). Declares exactly the surface
// portable/wch/usbfs/hcd_wch_usbfs.c references: the USBFS host registers, as RAM the test
// defines, and the NVIC calls, which the test stubs.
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

void NVIC_EnableIRQ(IRQn_Type IRQn);
void NVIC_DisableIRQ(IRQn_Type IRQn);

#endif
