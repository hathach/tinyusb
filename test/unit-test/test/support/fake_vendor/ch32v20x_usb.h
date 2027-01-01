/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for the WCH CH32V20x SDK USB header, used ONLY by test_hcd_wch_usbfs.c.
// Defines exactly the constants portable/wch/usbfs/hcd_wch_usbfs.c references, with the values of
// EVT/EXAM/SRC/Peripheral/inc/ch32v20x_usb.h in openwch/ch32v20x b375bbbc (tools/get_deps.py).
#ifndef CH32V20X_USB_H
#define CH32V20X_USB_H

#include "ch32v20x.h"

#define MAX_PACKET_SIZE      64
#define USBFS_CR_CHARGE_VBUS 0x02
#define USBFS_UC_LOW_SPEED   0x40
#define USBFS_UDA_GP_BIT     0x80
#define USBFS_UH_BUS_RESET   0x02
#define USBFS_UH_EP_RX_EN    0x08
#define USBFS_UH_EP_TX_EN    0x40
#define USBFS_UH_LOW_SPEED   0x04
#define USBFS_UH_PORT_EN     0x01
#define USBFS_UH_PRE_PID_EN  0x0400
#define USBFS_UH_R_AUTO_TOG  0x08
#define USBFS_UH_R_RES       0x01
#define USBFS_UH_R_TOG       0x04
#define USBFS_UH_SOF_EN      0x0004
#define USBFS_UH_T_AUTO_TOG  0x08
#define USBFS_UH_T_RES       0x01
#define USBFS_UH_T_TOG       0x04
#define USBFS_UIF_DETECT     0x01
#define USBFS_UIF_HST_SOF    0x08
#define USBFS_UIF_TRANSFER   0x02
#define USBFS_UIS_H_RES_MASK 0x0F
#define USBFS_UIS_TOG_OK     0x40
#define USBFS_UMS_DEV_ATTACH 0x01
#define USBFS_UMS_DM_LEVEL   0x02
#define USBFS_UMS_SIE_FREE   0x20
#define USBFS_UMS_SOF_PRES   0x80
#define USBFS_USB_ADDR_MASK  0x7F
#define USB_PID_DATA0        0x03
#define USB_PID_DATA1        0x0B
#define USB_PID_IN           0x09
#define USB_PID_NAK          0x0A
#define USB_PID_NULL         0x00
#define USB_PID_OUT          0x01
#define USB_PID_SETUP        0x0D
#define USB_PID_STALL        0x0E

#endif
