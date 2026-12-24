/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef TUSB_DCD_CH56X_H_
#define TUSB_DCD_CH56X_H_

#include "common/tusb_common.h"
#include "device/dcd.h"

// CH565/CH569 USB2.0 and USB3.0 controllers DMA only from/to RAMX (CH569 datasheet 2.2.2 Note 2), 16-byte
// aligned. The BSP linker script places the NOLOAD ".dmadata" section in RAMX.
#define CH56X_RAMX_ADDR   0x20020000UL
#define CH56X_RAMX_END    0x20038000UL // of the largest configuration, 96 KB

#ifndef CFG_TUD_WCH_DMA_SECTION
  #define CFG_TUD_WCH_DMA_SECTION TU_ATTR_SECTION(".dmadata")
#endif

TU_ATTR_ALWAYS_INLINE static inline bool ch56x_is_dma_capable(const void *buf) {
  const uint32_t addr = (uint32_t)(uintptr_t)buf;
  return (addr >= CH56X_RAMX_ADDR) && (addr < CH56X_RAMX_END) && ((addr & 15u) == 0);
}

// With TUP_USBIP_WCH_USBHS_CH56X_FALLBACK the USB3 dcd (wch_ss1) owns the dcd_* API and hands rhport 0 to the
// USB2 controller when SuperSpeed does not train, so dcd_ch56x_usbhs.c builds its dcd_* entry points under these names.
bool ch56x_usb2_init(uint8_t rhport, const tusb_rhport_init_t *rh_init);
bool ch56x_usb2_deinit(uint8_t rhport);
void ch56x_usb2_int_handler(uint8_t rhport);
void ch56x_usb2_int_enable(uint8_t rhport);
void ch56x_usb2_int_disable(uint8_t rhport);
void ch56x_usb2_set_address(uint8_t rhport, uint8_t dev_addr);
void ch56x_usb2_remote_wakeup(uint8_t rhport);
void ch56x_usb2_connect(uint8_t rhport);
void ch56x_usb2_disconnect(uint8_t rhport);
void ch56x_usb2_sof_enable(uint8_t rhport, bool en);
bool ch56x_usb2_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid);
void ch56x_usb2_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request);
bool ch56x_usb2_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_edpt);
void ch56x_usb2_edpt_close(uint8_t rhport, uint8_t ep_addr);
void ch56x_usb2_edpt_close_all(uint8_t rhport);
bool ch56x_usb2_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr);
void ch56x_usb2_edpt_stall(uint8_t rhport, uint8_t ep_addr);
void ch56x_usb2_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr);

#endif // TUSB_DCD_CH56X_H_
