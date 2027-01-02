/*
 * SPDX-FileCopyrightText: Copyright (c) 2022 Greg Davill
 * SPDX-FileCopyrightText: Copyright (c) 2023 Denis Krasutski
 * SPDX-FileCopyrightText: Copyright (c) 2022 Ha Thach (tinyusb.org)
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// CH565/CH569 USB2.0 high-speed device controller (USBHS @0x40009000). Endpoint control bits match the
// CH32V307 USBHS (usbhs_v1/dcd_wch_usbhs_v1.c, which this driver is ported from); the register layout is
// CH56x-specific: R8_UEPn_MOD enables, own DMA/MAX_LEN/control offsets, shared EP0 RX/TX DMA, 8 endpoints.
// Buffers outside RAMX (dcd_ch56x.h) are bounced through per-endpoint slots.

#include "tusb_option.h"

#if CFG_TUD_ENABLED && defined(TUP_USBIP_WCH_USBHS_CH56X)

// before the renames below: its ch56x_usb2_* prototypes declare the renamed entry points
#include "dcd_ch56x.h"

// the USB3 dcd owns dcd_*: build the entry points under the names dcd_ch56x.h declares
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  #define dcd_init                  ch56x_usb2_init
  #define dcd_deinit                ch56x_usb2_deinit
  #define dcd_int_handler           ch56x_usb2_int_handler
  #define dcd_int_enable            ch56x_usb2_int_enable
  #define dcd_int_disable           ch56x_usb2_int_disable
  #define dcd_set_address           ch56x_usb2_set_address
  #define dcd_remote_wakeup         ch56x_usb2_remote_wakeup
  #define dcd_connect               ch56x_usb2_connect
  #define dcd_disconnect            ch56x_usb2_disconnect
  #define dcd_sof_enable            ch56x_usb2_sof_enable
  #define dcd_edpt0_setup_begin     ch56x_usb2_edpt0_setup_begin
  #define dcd_edpt0_status_complete ch56x_usb2_edpt0_status_complete
  #define dcd_edpt_open             ch56x_usb2_edpt_open
  #define dcd_edpt_close            ch56x_usb2_edpt_close
  #define dcd_edpt_close_all        ch56x_usb2_edpt_close_all
  #define dcd_edpt_xfer             ch56x_usb2_edpt_xfer
  #define dcd_edpt_stall            ch56x_usb2_edpt_stall
  #define dcd_edpt_clear_stall      ch56x_usb2_edpt_clear_stall
#endif

#include "device/usbd_pvt.h" // usbd_spin_lock()

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#include <CH56xSFR.h>
#include <core_riscv.h>
#pragma GCC diagnostic pop

#if !TUD_OPT_HIGH_SPEED
  #error OPT_MODE_FULL_SPEED not currently supported on CH56x USBHS
#endif

// Max number of bi-directional endpoints including EP0
#define EP_MAX          8

// One bulk max packet: edpt_xfer_start() asserts max_size <= this on a bounced transfer, so endpoints above 512 (HS
// interrupt/iso, FS iso) need zero-copy: RAMX, 16-byte aligned, and multi-packet only if max_size is a 16-multiple
#define BOUNCE_BUF_SIZE 512

typedef struct {
  uint8_t *buffer;
  uint16_t total_len;
  uint16_t queued_len;
  uint16_t max_size;
  bool     is_iso;
  bool     bounce;
  bool     valid;
} xfer_ctl_t;

#define XFER_CTL_BASE(_ep, _dir) &xfer_status[_ep][_dir]
static xfer_ctl_t xfer_status[EP_MAX][2];

#define EP_TX_LEN(ep)      (*((volatile uint16_t*)(USB_BASE_ADDR + 0x70 + 4 * (ep))))
#define EP_TX_CTRL(ep)     (*((volatile uint8_t*)(USB_BASE_ADDR + 0x72 + 4 * (ep))))
#define EP_RX_CTRL(ep)     (*((volatile uint8_t*)(USB_BASE_ADDR + 0x73 + 4 * (ep))))
#define EP_MAX_LEN(ep)     (*((volatile uint16_t*)(USB_BASE_ADDR + 0x50 + 4 * (ep))))
#define EP_RX_DMA_ADDR(ep) (*((volatile uint32_t*)(USB_BASE_ADDR + 0x18 + 4 * ((ep) - 1))))
#define EP_TX_DMA_ADDR(ep) (*((volatile uint32_t*)(USB_BASE_ADDR + 0x34 + 4 * ((ep) - 1))))

// R8_UEPn_MOD enable bits: register offset from USB_BASE_ADDR, high nibble (TX 0x40 / RX 0x80) or low (0x04 / 0x08)
static const struct {
  uint8_t reg_ofs;
  uint8_t hi_nibble;
} ep_mod[EP_MAX] = {
  {0x00, 0}, // EP0: no mode register
  {0x10, 1}, // EP1 in R8_UEP4_1_MOD high nibble
  {0x11, 0}, // EP2 in R8_UEP2_3_MOD low nibble
  {0x11, 1}, // EP3 in R8_UEP2_3_MOD high nibble
  {0x10, 0}, // EP4 in R8_UEP4_1_MOD low nibble
  {0x12, 0}, // EP5 in R8_UEP5_6_MOD low nibble
  {0x12, 1}, // EP6 in R8_UEP5_6_MOD high nibble
  {0x13, 0}, // EP7 in R8_UEP7_MOD low nibble
};

static void ep_mode_set(uint8_t ep_num, tusb_dir_t dir, bool en) {
  volatile uint8_t* reg = (volatile uint8_t*)(USB_BASE_ADDR + ep_mod[ep_num].reg_ofs);
  uint8_t bit = (dir == TUSB_DIR_IN) ? (ep_mod[ep_num].hi_nibble ? 0x40 : 0x04)
                                     : (ep_mod[ep_num].hi_nibble ? 0x80 : 0x08);
  if (en) {
    *reg |= bit;
  } else {
    *reg &= (uint8_t)~bit;
  }
}

// Usable endpoint numbers 0..CFG_TUD_WCH_USBHS_EP_MAX-1: lower it to reclaim RAMX (1 KB of bounce per data endpoint)
#ifndef CFG_TUD_WCH_USBHS_EP_MAX
  #define CFG_TUD_WCH_USBHS_EP_MAX EP_MAX
#endif
TU_VERIFY_STATIC(CFG_TUD_WCH_USBHS_EP_MAX >= 2 && CFG_TUD_WCH_USBHS_EP_MAX <= EP_MAX, "invalid CFG_TUD_WCH_USBHS_EP_MAX");

CFG_TUD_WCH_DMA_SECTION TU_ATTR_ALIGNED(16) static uint8_t ep0_buffer[CFG_TUD_ENDPOINT0_SIZE];
CFG_TUD_WCH_DMA_SECTION TU_ATTR_ALIGNED(16) static uint8_t bounce_buffer[CFG_TUD_WCH_USBHS_EP_MAX - 1][2][BOUNCE_BUF_SIZE];
// Written by both the ISR (SETUP, bus reset) and task context (arming a transfer)
static volatile bool ep0_tog;
// EP0 OUT expected toggle: an EP_RX_CTRL(0) read-modify-write in task context could restore stale bits over the
// write of a SETUP ISR landing mid-RMW; a plain write sourced from this flag is race-free
static volatile bool ep0_rx_tog;
static volatile bool ep_data_tog[EP_MAX][2];
static bool bus_reset_pending; // bus reset seen, its end is reported once the speed is known

// Tag bumped by every SETUP and bus reset, and the tag of the SETUP usbd is serving
// (dcd_edpt0_setup_begin()). While they differ, EP0 arms and stalls belong to a superseded request
// and are dropped. uint8_t wrap (256 SETUPs while one is served) is accepted.
static volatile uint8_t setup_rcv_tagid;
static uint8_t setup_served_tagid;

// Also true for a SETUP latched but not yet serviced by the ISR (RB_USB_IF_SETUOACT, RW1): an EP0
// IN arm would memcpy over it in ep0_buffer. Caller excludes the USB ISR.
static bool ep0_superseded(void) {
  return (setup_served_tagid != setup_rcv_tagid) || ((R8_USB_INT_FG & RB_USB_IF_SETUOACT) != 0);
}

static void set_ep_toggle(uint8_t ep_num, tusb_dir_t ep_dir, bool data1) {
  if (ep_dir == TUSB_DIR_IN) {
    EP_TX_CTRL(ep_num) = (EP_TX_CTRL(ep_num) & ~(RB_UEP_T_TOG_MASK)) |
                         (data1 ? RB_UEP_T_TOG_1 : RB_UEP_T_TOG_0);
  } else {
    EP_RX_CTRL(ep_num) = (EP_RX_CTRL(ep_num) & ~(RB_UEP_R_TOG_MASK)) |
                         (data1 ? RB_UEP_R_TOG_1 : RB_UEP_R_TOG_0);
  }
}

static void queue_in_packet(uint8_t ep_num, xfer_ctl_t *xfer) {
  uint16_t remaining = xfer->total_len - xfer->queued_len;
  uint16_t tx_len = TU_MIN(remaining, xfer->max_size);

  // a ZLP may come with a NULL buffer (set_address status): neither index nor memcpy it
  if (ep_num == 0) {
    if (tx_len) {
      memcpy(ep0_buffer, &xfer->buffer[xfer->queued_len], tx_len);
    }
  } else if (xfer->bounce) {
    if (tx_len) {
      memcpy(bounce_buffer[ep_num - 1][TUSB_DIR_IN], &xfer->buffer[xfer->queued_len], tx_len);
    }
    EP_TX_DMA_ADDR(ep_num) = (uint32_t)(uintptr_t)bounce_buffer[ep_num - 1][TUSB_DIR_IN];
  } else {
    EP_TX_DMA_ADDR(ep_num) = (uint32_t)((uintptr_t)xfer->buffer + xfer->queued_len);
  }

  EP_TX_LEN(ep_num) = tx_len;
  xfer->queued_len += tx_len;

  if (ep_num == 0) {
    EP_TX_CTRL(0) = UEP_T_RES_ACK | (ep0_tog ? RB_UEP_T_TOG_1 : RB_UEP_T_TOG_0);
    ep0_tog = !ep0_tog;
  } else if (xfer->is_iso) {
    // isochronous: no handshake expected
    EP_TX_CTRL(ep_num) = (EP_TX_CTRL(ep_num) & ~(RB_UEP_TRES_MASK)) | RB_UEP_TRES_NO | UEP_T_RES_ACK;
  } else {
    set_ep_toggle(ep_num, TUSB_DIR_IN, ep_data_tog[ep_num][TUSB_DIR_IN]);
    EP_TX_CTRL(ep_num) = (EP_TX_CTRL(ep_num) & ~(RB_UEP_TRES_MASK)) | UEP_T_RES_ACK;
  }
}

static void queue_out_packet(uint8_t ep_num, xfer_ctl_t *xfer) {
  uint16_t remaining = xfer->total_len - xfer->queued_len;
  uint16_t rx_len = TU_MIN(remaining, xfer->max_size);

  if (ep_num > 0) {
    if (xfer->bounce) {
      EP_RX_DMA_ADDR(ep_num) = (uint32_t)(uintptr_t)bounce_buffer[ep_num - 1][TUSB_DIR_OUT];
    } else {
      EP_RX_DMA_ADDR(ep_num) = (uint32_t)((uintptr_t)xfer->buffer + xfer->queued_len); // NULL for a ZLP
    }
    EP_MAX_LEN(ep_num) = rx_len;
  }

  if (ep_num == 0) {
    EP_RX_CTRL(0) = UEP_R_RES_ACK | (ep0_rx_tog ? RB_UEP_R_TOG_1 : 0);
  } else if (xfer->is_iso) {
    EP_RX_CTRL(ep_num) = (EP_RX_CTRL(ep_num) & ~(RB_UEP_RRES_MASK)) | RB_UEP_RRES_NO | UEP_R_RES_ACK;
  } else {
    set_ep_toggle(ep_num, TUSB_DIR_OUT, ep_data_tog[ep_num][TUSB_DIR_OUT]);
    EP_RX_CTRL(ep_num) = (EP_RX_CTRL(ep_num) & ~(RB_UEP_RRES_MASK)) | UEP_R_RES_ACK;
  }
}

static void update_in(uint8_t rhport, uint8_t ep_num) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_IN);
  if (!xfer->valid) {
    return;
  }

  if (ep_num != 0 && !xfer->is_iso) {
    ep_data_tog[ep_num][TUSB_DIR_IN] = !ep_data_tog[ep_num][TUSB_DIR_IN];
  }

  if (xfer->total_len > xfer->queued_len) {
    queue_in_packet(ep_num, xfer);
  } else {
    xfer->valid = false;
    if (ep_num == 0) {
      EP_TX_CTRL(0) = UEP_T_RES_NAK | (ep0_tog ? RB_UEP_T_TOG_1 : RB_UEP_T_TOG_0);
    } else {
      // clear RB_UEP_TRES_NO (set by an iso arm) together with the RES field: while it is set the
      // hardware ignores RES and keeps re-sending the last EP_TX_LEN bytes on every IN token
      EP_TX_CTRL(ep_num) = (EP_TX_CTRL(ep_num) & ~(RB_UEP_TRES_NO | RB_UEP_TRES_MASK)) | UEP_T_RES_NAK;
    }
    dcd_event_xfer_complete(rhport, ep_num | TUSB_DIR_IN_MASK, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  }
}

static void update_out(uint8_t rhport, uint8_t ep_num, uint16_t rx_len) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_OUT);
  if (!xfer->valid) {
    return;
  }

  uint16_t remaining = xfer->total_len - xfer->queued_len;
  uint16_t len = TU_MIN(rx_len, TU_MIN(remaining, xfer->max_size));

  if (len == 0) {
    // a ZLP (status stage) may have a NULL buffer: nothing to copy
  } else if (ep_num == 0) {
    memcpy(&xfer->buffer[xfer->queued_len], ep0_buffer, len);
  } else if (xfer->bounce) {
    memcpy(&xfer->buffer[xfer->queued_len], bounce_buffer[ep_num - 1][TUSB_DIR_OUT], len);
  }

  xfer->queued_len += len;

  if (ep_num != 0 && !xfer->is_iso) {
    ep_data_tog[ep_num][TUSB_DIR_OUT] = !ep_data_tog[ep_num][TUSB_DIR_OUT];
  }

  if ((xfer->queued_len == xfer->total_len) || (len < xfer->max_size)) {
    xfer->valid = false;
    if (ep_num == 0) {
      EP_RX_CTRL(0) = (EP_RX_CTRL(0) & ~(RB_UEP_RRES_MASK)) | UEP_R_RES_NAK;
    } else if (xfer->is_iso) {
      // RB_UEP_RRES_NO makes the SIE ignore RES and keep receiving (CH569DS1 R8_UEPn_RX_CTRL), so
      // park the DMA on the bounce slot, bounded by MAX_LEN: a further packet must not overwrite
      // the completed buffer before the class consumes it. The next arm retargets it.
      EP_RX_DMA_ADDR(ep_num) = (uint32_t)(uintptr_t)bounce_buffer[ep_num - 1][TUSB_DIR_OUT];
      EP_MAX_LEN(ep_num) = TU_MIN(xfer->max_size, BOUNCE_BUF_SIZE);
    } else {
      EP_RX_CTRL(ep_num) = (EP_RX_CTRL(ep_num) & ~(RB_UEP_RRES_NO | RB_UEP_RRES_MASK)) | UEP_R_RES_NAK;
    }
    dcd_event_xfer_complete(rhport, ep_num, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  } else if (ep_num != 0) {
    queue_out_packet(ep_num, xfer);
  }
}

//--------------------------------------------------------------------+
// Device API
//--------------------------------------------------------------------+

bool dcd_init(uint8_t rhport, const tusb_rhport_init_t *rh_init) {
  (void)rhport;
  (void)rh_init;

  memset(&xfer_status, 0, sizeof(xfer_status));
  memset((void *)ep_data_tog, 0, sizeof(ep_data_tog));
  ep0_tog = true;
  ep0_rx_tog = false; // matches R8_UEP0_RX_CTRL = 0 below

  R8_USB_CTRL = 0;
  R8_USB_CTRL = UCST_HS | RB_DEV_PU_EN | RB_USB_INT_BUSY | RB_USB_DMA_EN;
  R8_USB_INT_EN = RB_USB_IE_SETUPACT | RB_USB_IE_TRANS | RB_USB_IE_SUSPEND | RB_USB_IE_BUSRST;

  R8_UEP4_1_MOD = RB_UEP1_RX_EN | RB_UEP1_TX_EN | RB_UEP4_RX_EN | RB_UEP4_TX_EN;
  R8_UEP2_3_MOD = RB_UEP2_RX_EN | RB_UEP2_TX_EN | RB_UEP3_RX_EN | RB_UEP3_TX_EN;
  R8_UEP5_6_MOD = RB_UEP5_RX_EN | RB_UEP5_TX_EN | RB_UEP6_RX_EN | RB_UEP6_TX_EN;
  R8_UEP7_MOD   = RB_UEP7_RX_EN | RB_UEP7_TX_EN;

  R16_UEP0_MAX_LEN = CFG_TUD_ENDPOINT0_SIZE;
  R32_UEP0_RT_DMA = (uint32_t)(uintptr_t)ep0_buffer;
  R16_UEP0_T_LEN = 0;
  R8_UEP0_TX_CTRL = 0;
  R8_UEP0_RX_CTRL = 0;

  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    EP_TX_LEN(ep)  = 0;
    EP_TX_CTRL(ep) = UEP_T_RES_NAK | RB_UEP_T_TOG_0;
    EP_RX_CTRL(ep) = UEP_R_RES_NAK | RB_UEP_R_TOG_0;
    EP_MAX_LEN(ep) = 0;
  }

  xfer_status[0][TUSB_DIR_OUT].max_size = CFG_TUD_ENDPOINT0_SIZE;
  xfer_status[0][TUSB_DIR_IN].max_size  = CFG_TUD_ENDPOINT0_SIZE;

  R8_USB_DEV_AD = 0;
  bus_reset_pending = false;

  return true;
}

bool dcd_deinit(uint8_t rhport) {
  (void)rhport;
  PFIC_DisableIRQ(USBHS_IRQn);
  R8_USB_INT_EN = 0;
  R8_USB_CTRL = RB_USB_CLR_ALL | RB_USB_RESET_SIE; // reset SIE, disconnect pull-up
  return true;
}

void dcd_connect(uint8_t rhport) {
  (void)rhport;
  R8_USB_CTRL |= RB_DEV_PU_EN;
}

void dcd_disconnect(uint8_t rhport) {
  (void)rhport;
  R8_USB_CTRL &= (uint8_t)~RB_DEV_PU_EN;
}

void dcd_remote_wakeup(uint8_t rhport) {
  (void)rhport;
  // R8_USB_SUSPEND: "pull RB_DEV_WAKEUP up and then down"; K lasts while it is set, USB 2.0 needs 1..15 ms
  R8_USB_SUSPEND |= RB_DEV_WAKEUP;
  tusb_time_delay_ms_api(2);
  R8_USB_SUSPEND &= (uint8_t)~RB_DEV_WAKEUP;
}

void dcd_int_enable(uint8_t rhport) {
  (void)rhport;
  PFIC_EnableIRQ(USBHS_IRQn);
}

void dcd_int_disable(uint8_t rhport) {
  (void)rhport;
  PFIC_DisableIRQ(USBHS_IRQn);
}

void dcd_edpt_close_all(uint8_t rhport) {
  (void)rhport;

  memset((void *)ep_data_tog, 0, sizeof(ep_data_tog));

  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    EP_TX_LEN(ep)  = 0;
    EP_TX_CTRL(ep) = UEP_T_RES_NAK | RB_UEP_T_TOG_0;
    EP_RX_CTRL(ep) = UEP_R_RES_NAK | RB_UEP_R_TOG_0;
    EP_MAX_LEN(ep) = 0;
    // a later clear-halt must not DMA into the dropped transfer's buffer
    xfer_status[ep][TUSB_DIR_OUT].valid = false;
    xfer_status[ep][TUSB_DIR_IN].valid  = false;
  }

  R8_UEP4_1_MOD = 0;
  R8_UEP2_3_MOD = 0;
  R8_UEP5_6_MOD = 0;
  R8_UEP7_MOD   = 0;
}

void dcd_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request) {
  (void)rhport;
  if (request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_DEVICE &&
      request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD && request->bRequest == TUSB_REQ_SET_ADDRESS) {
    // a bus reset since this request left the device at address 0 (USB 2.0 7.1.7.5): keep it there
    usbd_spin_lock(false);
    if (!ep0_superseded()) {
      R8_USB_DEV_AD = (uint8_t)request->wValue;
    }
    usbd_spin_unlock(false);
  }
}

bool dcd_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid) {
  (void)rhport;
  setup_served_tagid = setup_tagid;
  return !ep0_superseded();
}

bool dcd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_edpt) {
  (void)rhport;

  const uint8_t    ep_num = tu_edpt_number(desc_edpt->bEndpointAddress);
  const tusb_dir_t dir    = tu_edpt_dir(desc_edpt->bEndpointAddress);

  TU_ASSERT(ep_num < CFG_TUD_WCH_USBHS_EP_MAX);

  if (ep_num == 0) {
    return true;
  }

  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, dir);
  xfer->max_size = tu_edpt_packet_size(desc_edpt);
  xfer->valid = false; // a stale completion may have made the class re-arm after the bus reset dropped every transfer
  ep_data_tog[ep_num][dir] = false;

  xfer->is_iso = (desc_edpt->bmAttributes.xfer == TUSB_XFER_ISOCHRONOUS);
  ep_mode_set(ep_num, dir, true);
  if (dir == TUSB_DIR_OUT) {
    EP_RX_CTRL(ep_num) = UEP_R_RES_NAK | RB_UEP_R_TOG_0;
    EP_MAX_LEN(ep_num) = xfer->max_size;
  } else {
    EP_TX_LEN(ep_num)  = 0;
    EP_TX_CTRL(ep_num) = UEP_T_RES_NAK | RB_UEP_T_TOG_0;
  }

  return true;
}

void dcd_edpt_close(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;

  const uint8_t    ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir    = tu_edpt_dir(ep_addr);

  // an id past the register window would overrun ep_mod[]; ep_mod[0] resolves to R8_USB_CTRL
  TU_ASSERT(ep_num < CFG_TUD_WCH_USBHS_EP_MAX, );

  if (ep_num == 0) {
    return;
  }

  ep_mode_set(ep_num, dir, false);
  if (dir == TUSB_DIR_OUT) {
    EP_RX_CTRL(ep_num) = UEP_R_RES_NAK | RB_UEP_R_TOG_0;
    EP_MAX_LEN(ep_num) = 0;
    ep_data_tog[ep_num][TUSB_DIR_OUT] = false;
  } else { // TUSB_DIR_IN
    EP_TX_CTRL(ep_num) = UEP_T_RES_NAK | RB_UEP_T_TOG_0;
    EP_TX_LEN(ep_num)  = 0;
    ep_data_tog[ep_num][TUSB_DIR_IN] = false;
  }
  // a later clear-halt must not DMA into the dropped transfer's buffer
  xfer_status[ep_num][dir].valid = false;
}

void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;

  const uint8_t    ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir    = tu_edpt_dir(ep_addr);
  // guards only the register window and xfer_status (EP_MAX); usbd rejects a larger id first
  TU_ASSERT(ep_num < EP_MAX, );

  // a stall for an abandoned control transfer must not stall the newer one
  usbd_spin_lock(false);
  if (ep_num != 0 || !ep0_superseded()) {
    // a halt cancels the transfer (dcd.h): clear-halt must not re-arm a buffer the class reused
    xfer_status[ep_num][dir].valid = false;
    if (dir == TUSB_DIR_OUT) {
      EP_RX_CTRL(ep_num) = UEP_R_RES_STALL;
    } else {
      EP_TX_LEN(ep_num) = 0;
      EP_TX_CTRL(ep_num) = UEP_T_RES_STALL;
    }
  }
  usbd_spin_unlock(false);
}

void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;

  const uint8_t    ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir    = tu_edpt_dir(ep_addr);
  // guards only the register window and xfer_status (EP_MAX); usbd rejects a larger id first
  TU_ASSERT(ep_num < EP_MAX, );

  // a completion ISR between the valid check and the re-arm would re-arm a finished transfer with ACK
  usbd_spin_lock(false);
  if (dir == TUSB_DIR_OUT) {
    ep_data_tog[ep_num][TUSB_DIR_OUT] = false; // clear-halt resets the toggle to DATA0
    xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_OUT);
    if (xfer->valid) {
      // the class will not resubmit an armed receive: re-queue it or the endpoint NAKs forever (usbtest 29)
      queue_out_packet(ep_num, xfer);
    } else {
      EP_RX_CTRL(ep_num) = UEP_R_RES_NAK | RB_UEP_R_TOG_0;
    }
  } else {
    ep_data_tog[ep_num][TUSB_DIR_IN] = false; // clear-halt resets the toggle to DATA0
    xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_IN);
    if (xfer->valid) {
      // the class will not resubmit an armed transmit: re-queue it (usbtest 13). queued_len counts ARMED bytes
      // and the stall discarded exactly the one armed packet: rewind only it, not packets the host ACKed
      uint16_t rearm = (uint16_t)(xfer->queued_len % xfer->max_size);
      if (rearm == 0 && xfer->queued_len != 0) {
        rearm = xfer->max_size;
      }
      xfer->queued_len -= rearm;
      queue_in_packet(ep_num, xfer);
    } else {
      EP_TX_CTRL(ep_num) = UEP_T_RES_NAK | RB_UEP_T_TOG_0;
    }
  }
  usbd_spin_unlock(false);
}

static bool edpt_xfer_start(uint8_t ep_num, tusb_dir_t dir, uint8_t *buffer, uint16_t total_bytes) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, dir);
  xfer->buffer     = buffer;
  xfer->total_len  = total_bytes;
  xfer->queued_len = 0;
  // zero-copy only if every re-arm stays DMA-capable: re-arms advance by max_size, so a multi-packet transfer
  // also needs max_size to be a 16-byte multiple
  xfer->bounce     = (total_bytes != 0) &&
                     (!ch56x_is_dma_capable(buffer) ||
                      ((total_bytes > xfer->max_size) && (xfer->max_size & 15u) != 0u));
  if (xfer->bounce && ep_num != 0) {
    TU_ASSERT(xfer->max_size <= BOUNCE_BUF_SIZE);
  }
  xfer->valid = true;

  if (ep_num == 0 && dir == TUSB_DIR_OUT) {
    // Status-OUT and the first data-OUT packet start DATA1; each further chunk flips. queue_out_packet() applies it
    ep0_rx_tog = (total_bytes == 0) || !ep0_rx_tog;
  }

  if (dir == TUSB_DIR_IN) {
    queue_in_packet(ep_num, xfer);
  } else {
    queue_out_packet(ep_num, xfer);
  }

  return true;
}

bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  (void)rhport;
  (void)is_isr;
  const uint8_t    ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir    = tu_edpt_dir(ep_addr);

  if (ep_num != 0) {
    return edpt_xfer_start(ep_num, dir, buffer, total_bytes);
  }

  // the SETUP ISR must not land between the check and the arm; a superseded stage is dropped, not
  // refused: the newer SETUP resets EP0 in usbd
  bool ret = true;
  usbd_spin_lock(false);
  if (!ep0_superseded()) {
    ret = edpt_xfer_start(ep_num, dir, buffer, total_bytes);
  }
  usbd_spin_unlock(false);
  return ret;
}

void dcd_set_address(uint8_t rhport, uint8_t dev_addr) {
  (void)dev_addr;
  // Response with zlp status; address is applied in dcd_edpt0_status_complete()
  dcd_edpt_xfer(rhport, 0x80, NULL, 0, false);
}

void dcd_sof_enable(uint8_t rhport, bool en) {
  (void)rhport;
  if (en) {
    R8_USB_INT_EN |= RB_USB_IE_SOF;
  } else {
    R8_USB_INT_EN &= (uint8_t)~(RB_USB_IE_SOF);
  }
}

// The speed in use, valid once the reset has ended: the controller runs UCST_HS and falls back to full speed behind a
// full-speed host or hub (CH569DS1 13.3)
static tusb_speed_t link_speed(void) {
  return ((R8_USB_SPD_TYPE & RB_USBSPEED_MASK) == UST_HS) ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL;
}

void dcd_int_handler(uint8_t rhport) {
  uint8_t int_flag   = R8_USB_INT_FG;
  uint8_t int_status = R8_USB_INT_ST;

  if (int_flag & RB_USB_IF_TRANSFER) {
    const uint8_t token  = int_status & RB_DEV_TOKEN_MASK;
    const uint8_t ep_num = int_status & RB_DEV_ENDP_MASK;
    const uint16_t len   = R16_USB_RX_LEN;

    if (token == UIS_TOKEN_SOF) {
      // CH569DS1 R16_USB_FRAME_NO: frame [10:0], microframe [15:13]; usbd counts microframes at high speed
      const uint16_t frame_no    = R16_USB_FRAME_NO;
      uint32_t       frame_count = frame_no & 0x7FF;
      if (link_speed() == TUSB_SPEED_HIGH) {
        frame_count = (frame_count << 3) | (frame_no >> 13);
      }
      dcd_event_sof(rhport, frame_count, true);
    } else if (ep_num >= EP_MAX) {
      // RB_DEV_ENDP_MASK is 4-bit but only 8 endpoints exist: discard a reserved id
    } else if (token == UIS_TOKEN_OUT) {
      // A toggle mismatch is a retransmission after a lost ACK, stored and flagged anyway; the datasheet requires
      // software to discard it, leaving the endpoint armed. Only data endpoints are gated: EP0 derives its toggle from
      // the control stages and iso runs without toggle.
      if ((ep_num == 0) || xfer_status[ep_num][TUSB_DIR_OUT].is_iso || (int_status & RB_USB_ST_TOGOK)) {
        update_out(rhport, ep_num, len);
      }
    } else if (token == UIS_TOKEN_IN) {
      update_in(rhport, ep_num);
    }
    R8_USB_INT_FG = RB_USB_IF_TRANSFER;
  } else if (int_flag & RB_USB_IF_SETUOACT) {
    const tusb_control_request_t *setup = (const tusb_control_request_t *)(uintptr_t)ep0_buffer;
    if (bus_reset_pending) {
      // no interrupt marks the end of the reset, but a SETUP came at the negotiated speed
      bus_reset_pending = false;
      dcd_event_bus_reset(rhport, link_speed(), true);
    }
    setup_rcv_tagid++;
    ep0_tog = true;
    ep0_rx_tog = false; // matches the implicit TOG_0 the write below leaves in EP_RX_CTRL(0)
    // a new SETUP aborts the previous transfer (USB 2.0 8.5.3): its stale completion must not reach the new request
    xfer_status[0][TUSB_DIR_OUT].valid = false;
    xfer_status[0][TUSB_DIR_IN].valid = false;
    EP_RX_CTRL(0) = (setup->wLength == 0) ? UEP_R_RES_ACK : UEP_R_RES_NAK;
    EP_TX_CTRL(0) = UEP_T_RES_NAK;

    dcd_event_setup_received_tagid(rhport, ep0_buffer, setup_rcv_tagid, true);

    R8_USB_INT_FG = RB_USB_IF_SETUOACT;
  } else if (int_flag & RB_USB_IF_BUSRST) {
    bus_reset_pending = true;
    dcd_event_bus_signal(rhport, DCD_EVENT_BUS_RESET_START, true);

    setup_rcv_tagid++; // a reset supersedes any control transfer usbd is still on
    R8_USB_DEV_AD = 0;
    memset((void *)ep_data_tog, 0, sizeof(ep_data_tog));
    // usbd closes endpoints only on a configuration change: a later clear-halt must not re-arm a pre-reset buffer
    for (uint8_t ep = 0; ep < EP_MAX; ep++) {
      xfer_status[ep][TUSB_DIR_OUT].valid = false;
      xfer_status[ep][TUSB_DIR_IN].valid = false;
    }
    ep0_tog = true;
    ep0_rx_tog = false;
    EP_RX_CTRL(0) = UEP_R_RES_ACK | RB_UEP_R_TOG_0;
    EP_TX_CTRL(0) = UEP_T_RES_NAK | RB_UEP_T_TOG_0;

    R8_USB_INT_FG = RB_USB_IF_BUSRST;
  } else if (int_flag & RB_USB_IF_SUSPEND) {
    // one interrupt for suspend and resume: the live status bit tells them apart (as usbfs/dcd_wch_usbfs.c)
    dcd_event_bus_signal(rhport, (R8_USB_MIS_ST & RB_USBBUS_SUSPEND) ? DCD_EVENT_SUSPEND : DCD_EVENT_RESUME, true);

    R8_USB_INT_FG = RB_USB_IF_SUSPEND;
  } else {
    R8_USB_INT_FG = int_flag; // unhandled: clear all
  }
}

#endif
