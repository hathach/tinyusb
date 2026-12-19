/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// RAM-backed USBSS registers for test_dcd_wch_ss1. wch_ss1_reg.h checks the offsets.
#pragma once

#include <stdint.h>

typedef struct {
  volatile uint32_t LINK_CFG, LINK_CTRL, LINK_INT_CTRL, LINK_INT_FLAG, LINK_STATUS, reserved0[3];
  volatile uint32_t USB_CONTROL, USB_STATUS, reserved1[7], USB_FC_CTRL;
  volatile uint32_t LMP_TX_DATA0, LMP_TX_DATA1, LMP_TX_DATA2, reserved2, LMP_RX_DATA0, reserved3[5];
  volatile uint32_t UEP_CFG, UEP0_DMA, ep[30];
} USBSS_TypeDef;

// The driver indexes control and DMA registers with a stride of four words.
#define UEP0_RX_CTRL ep[0]
#define UEP0_TX_CTRL ep[1]
#define UEP1_TX_DMA  ep[2]
#define UEP1_RX_DMA  ep[3]
#define UEP2_RX_DMA  ep[6]
#define UEP2_TX_DMA  ep[7]
#define UEP7_TX_CTRL ep[29]

extern USBSS_TypeDef test_usbss;
#define USBSS (&test_usbss)
