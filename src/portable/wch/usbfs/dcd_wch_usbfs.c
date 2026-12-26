/*
 * SPDX-FileCopyrightText: Copyright (c) 2024 Matthew Tran
 * SPDX-FileCopyrightText: Copyright (c) 2024 Ha Thach
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUD_ENABLED && defined(TUP_USBIP_WCH_USBFS) && CFG_TUD_WCH_USBIP_USBFS

  #include "device/dcd.h"
  #include "wch_usbfs_reg.h"

  /* private defines */
  #define EP_MAX         (8)

  // EP3 IN buffer size. CH32V20x/V30x/F20x USBFS support full-speed iso packets up to 1023 B on
  // endpoint 3 (every other endpoint is 64 B); those parts set CH32_USBFS_EP3_1023_BUFSIZE in
  // wch_usbfs_reg.h. V103/X035/CH58x cap every endpoint at 64 B. Overridable per project.
  #ifndef CFG_TUD_WCH_USBFS_EP3_BUFSIZE
    #ifdef CH32_USBFS_EP3_1023_BUFSIZE
      #define CFG_TUD_WCH_USBFS_EP3_BUFSIZE 1023
    #else
      #define CFG_TUD_WCH_USBFS_EP3_BUFSIZE 64
    #endif
  #endif

  // Struct-based EP register access (uniform layout). CH58X has a different register map and
  // defines EP_DMA/EP_TX_LEN/EP_CTRL itself in wch_usbfs_reg.h.
  #if CFG_TUSB_MCU == OPT_MCU_CH583
    // CH58X EP registers split into a low block (EP0-4) and a high block (EP5-7). Walk from each
    // block's first slot by the 4-byte slot stride (pointer arithmetic off slot 0, so the unused
    // ternary branch's index can't trip -Warray-bounds). EP4 has no DMA register of its own (it
    // shares EP0's, slot 0) and is never written (see ep_shares_ep0_dma()).
    #define EP_TX_LEN(ep) (*((ep) <= 4u ? &USBOTG_FS->EP_CTRL_0_4[0].T_LEN + (ep) * 4u \
                                        : &USBOTG_FS->EP_CTRL_5_7[0].T_LEN + ((ep) - 5u) * 4u))
    #define EP_CTRL(ep)   (*((ep) <= 4u ? &USBOTG_FS->EP_CTRL_0_4[0].CTRL  + (ep) * 4u \
                                        : &USBOTG_FS->EP_CTRL_5_7[0].CTRL  + ((ep) - 5u) * 4u))
    #define EP_DMA(ep)    (*((ep) <= 3u ? &USBOTG_FS->EP_DMA_0_3[0].DMA + (ep) * 2u \
                             : (ep) == 4u ? &USBOTG_FS->EP_DMA_0_3[0].DMA \
                                          : &USBOTG_FS->EP_DMA_5_7[0].DMA + ((ep) - 5u) * 2u))
  #elif CFG_TUSB_MCU == OPT_MCU_CH32X035
    // EP0-4 and EP5-7 are split, and EP4 has no DMA register
    static inline volatile uint32_t* ch32_usbfs_ep_dma_reg(uint8_t ep) {
      switch (ep) {
        case 0: return &USBOTG_FS->UEP0_DMA;
        case 1: return &USBOTG_FS->UEP1_DMA;
        case 2: return &USBOTG_FS->UEP2_DMA;
        case 3: return &USBOTG_FS->UEP3_DMA;
        case 4: return &USBOTG_FS->UEP0_DMA;
        case 5: return &USBOTG_FS->UEP5_DMA;
        case 6: return &USBOTG_FS->UEP6_DMA;
        default: return &USBOTG_FS->UEP7_DMA;
      }
    }

    // There's a gap between EP4 and EP5 registers.
    #define EP_DMA(ep)     (*ch32_usbfs_ep_dma_reg(ep))
    #define EP_TX_LEN(ep)  ((&USBOTG_FS->UEP0_TX_LEN)[2 * (ep) + ((ep) > 4 ? 24 : 0)])
    #define EP_CTRL(ep)    ((&USBOTG_FS->UEP0_CTRL_H)[2 * (ep) + ((ep) > 4 ? 24 : 0)])
  #else
    #define EP_DMA(ep)     ((&USBOTG_FS->UEP0_DMA)[ep])
    #define EP_TX_LEN(ep)  ((&USBOTG_FS->UEP0_TX_LEN)[2 * ep])
    #define EP_TX_CTRL(ep) ((&USBOTG_FS->UEP0_TX_CTRL)[4 * ep])
    #define EP_RX_CTRL(ep) ((&USBOTG_FS->UEP0_RX_CTRL)[4 * ep])
  #endif

// Map generic TX/RX control values to split or combined endpoint control registers.
// Combined: V103/CH58X/X035
// Split: V20x/V307
#ifdef CH32_USBFS_EP_CTRL_COMBINED
  #ifndef EP_CTRL // parts with a custom register map (CH58X) define EP_CTRL directly in reg.h
  #define EP_CTRL(ep) EP_TX_CTRL(ep) // UEPn_TX_CTRL field aliases the combined UEPn_CTRL register
  #endif

  static inline uint8_t ep_tx_to_comb(uint8_t v) {
    uint8_t c = v & USBFS_EP_T_RES_MASK; // IN response: bits [1:0] in both encodings
    if (v & USBFS_EP_T_TOG)      { c |= USBFS_EPC_T_TOG; }
    if (v & USBFS_EP_T_AUTO_TOG) { c |= USBFS_EPC_AUTO_TOG; }
    return c;
  }
  static inline uint8_t ep_rx_to_comb(uint8_t v) {
    uint8_t c = (uint8_t) ((v & USBFS_EP_R_RES_MASK) << USBFS_EPC_R_RES_SHIFT); // OUT response -> bits [3:2]
    if (v & USBFS_EP_R_TOG)      { c |= USBFS_EPC_R_TOG; }
    if (v & USBFS_EP_R_AUTO_TOG) { c |= USBFS_EPC_AUTO_TOG; }
    return c;
  }
  // Set IN side (response/toggle/auto-tog), preserving the OUT response + OUT toggle.
  static inline void ep_tx_ctrl_set(uint8_t ep, uint8_t v) {
    EP_CTRL(ep) = (uint8_t) ((EP_CTRL(ep) & (USBFS_EPC_R_RES_MASK | USBFS_EPC_R_TOG)) | ep_tx_to_comb(v));
  }
  // Set OUT side, preserving the IN response + IN toggle.
  static inline void ep_rx_ctrl_set(uint8_t ep, uint8_t v) {
    EP_CTRL(ep) = (uint8_t) ((EP_CTRL(ep) & (USBFS_EPC_T_RES_MASK | USBFS_EPC_T_TOG)) | ep_rx_to_comb(v));
  }
  static inline void ep_tx_set_response(uint8_t ep, uint8_t res) {
    EP_CTRL(ep) = (uint8_t) ((EP_CTRL(ep) & ~USBFS_EPC_T_RES_MASK) | (res & USBFS_EP_T_RES_MASK));
  }
  static inline uint8_t ep_tx_get_response(uint8_t ep) {
    return (uint8_t) (EP_CTRL(ep) & USBFS_EPC_T_RES_MASK);
  }
  static inline void ep_rx_set_response(uint8_t ep, uint8_t res) {
    EP_CTRL(ep) = (uint8_t) ((EP_CTRL(ep) & ~USBFS_EPC_R_RES_MASK) | ((res & USBFS_EP_R_RES_MASK) << USBFS_EPC_R_RES_SHIFT));
  }
#else
  static inline void ep_tx_ctrl_set(uint8_t ep, uint8_t v) { EP_TX_CTRL(ep) = v; }
  static inline void ep_rx_ctrl_set(uint8_t ep, uint8_t v) { EP_RX_CTRL(ep) = v; }
  static inline void ep_tx_set_response(uint8_t ep, uint8_t res) {
    EP_TX_CTRL(ep) = (uint8_t) ((EP_TX_CTRL(ep) & ~USBFS_EP_T_RES_MASK) | res);
  }
  static inline uint8_t ep_tx_get_response(uint8_t ep) {
    return (uint8_t) (EP_TX_CTRL(ep) & USBFS_EP_T_RES_MASK);
  }
  static inline void ep_rx_set_response(uint8_t ep, uint8_t res) {
    EP_RX_CTRL(ep) = (uint8_t) ((EP_RX_CTRL(ep) & ~USBFS_EP_R_RES_MASK) | res);
  }
#endif

/* private data */
struct usb_xfer {
  bool     valid;
  uint8_t *buffer;
  size_t   len;
  size_t   processed_len;
  size_t   max_size;
};

static struct {
  bool            ep0_tog;
  uint8_t         ep0_status_dir;
  // Tag bumped by every SETUP and bus reset, and the tag of the SETUP usbd is serving (dcd_edpt0_setup_begin()).
  // While they differ, EP0 arms and stalls belong to a superseded request and are dropped. A uint8_t wrap (256 SETUPs
  // while one is served) is accepted.
  volatile uint8_t setup_rcv_tagid;
  uint8_t          setup_served_tagid;
#ifdef CH32_USBFS_H2D_IN_HOLD
  bool            in_hold;   // non-EP0 IN endpoints held at NAK for a host-to-device control transfer
  uint8_t         in_parked; // bit n: IN endpoint n was NAKed by the hold and is re-armed on release
#endif
  bool            isochronous[EP_MAX][2]; // per [ep][dir]: an ep number may be iso in one direction
  struct usb_xfer xfer[EP_MAX][2];
#ifdef CH32_USBFS_EP4_SHARES_EP0
  // CH58X/X035 buffers laid out by hand so EP0/EP4 don't burn two unused buffer[] slots. EP0 and EP4
  // share one contiguous 192-byte DMA region (EP4 has no DMA register of its own):
  // EP0 [0:63] (half-duplex OUT+IN) + EP4 OUT [64:127] + EP4 IN [128:191]. Every other endpoint
  // gets a plain 128-byte OUT+IN buffer.
  TU_ATTR_ALIGNED(4) union {
    uint8_t ep0_ep4_buffer[3 * 64];
    struct {
      uint8_t ep0_buffer[64];
      uint8_t ep4_buffer[2][64];
    };
  };
  TU_ATTR_ALIGNED(4) uint8_t buffer[6][2][64];
#else
  #if CFG_TUD_WCH_USBFS_EP3_BUFSIZE > 64
  // EP3 uses the enlarged buffer below, so omit its regular 128-byte slot.
  TU_ATTR_ALIGNED(4) uint8_t buffer[EP_MAX - 1][2][64];
  // EP3 supports full-speed iso packets up to 1023 B on CH32V20x/V30x/F20x. Its IN buffer is
  // enlarged; OUT stays 64 B, so an OUT transfer over 64 B would overwrite queued IN data.
  TU_ATTR_ALIGNED(4) struct {
    uint8_t out[64];
    uint8_t in[CFG_TUD_WCH_USBFS_EP3_BUFSIZE];
    uint8_t pad;
  } ep3_buffer;
  #else
  TU_ATTR_ALIGNED(4) uint8_t buffer[EP_MAX][2][64];
  #endif
#endif
} data;

// DMA / copy buffer pointers per endpoint. The WCH USBFS buffer holds OUT (RX) at offset 0 and
// IN (TX) at +64; EP0 is half-duplex and reuses its OUT chunk for IN. On CH58X/X035, EP0/EP4 share
// ep0_ep4_buffer and the regular endpoints use their own named buffer (see the struct above).
#ifdef CH32_USBFS_EP4_SHARES_EP0
static inline uint8_t* ep_buffer(uint8_t ep, uint8_t dir) {
  switch (ep) {
    case 1:  return data.buffer[0][dir];
    case 2:  return data.buffer[1][dir];
    case 3:  return data.buffer[2][dir];
    case 4:  return data.ep4_buffer[dir];
    case 5:  return data.buffer[3][dir];
    case 6:  return data.buffer[4][dir];
    default: return data.buffer[5][dir]; // ep == 7
  }
}

static inline uint32_t ep_dma_addr(uint8_t ep) {
  if (ep == 0 || ep == 4) { return (uint32_t) data.ep0_ep4_buffer; } // EP4 shares EP0's DMA
  return (uint32_t) ep_buffer(ep, TUSB_DIR_OUT);
}

static inline uint8_t* ep_out_buf(uint8_t ep) {
  if (ep == 0) { return data.ep0_buffer; }
  return ep_buffer(ep, TUSB_DIR_OUT);
}

static inline uint8_t* ep_in_buf(uint8_t ep) {
  if (ep == 0) { return data.ep0_buffer; } // EP0 half-duplex: IN reuses OUT chunk
  return ep_buffer(ep, TUSB_DIR_IN);
}

// EP4 on CH58X/X035 has no DMA register (shares EP0's); skip its EP_DMA() write.
static inline bool ep_shares_ep0_dma(uint8_t ep) {
  return ep == 4;
}
#else
static inline uint8_t* ep_buffer(uint8_t ep, uint8_t dir) {
  #if CFG_TUD_WCH_USBFS_EP3_BUFSIZE > 64
  if (ep == 3) { return dir == TUSB_DIR_IN ? data.ep3_buffer.in : data.ep3_buffer.out; }
  if (ep > 3) { return data.buffer[ep - 1][dir]; }
  #endif
  return data.buffer[ep][dir];
}

static inline uint32_t ep_dma_addr(uint8_t ep) {
  return (uint32_t) ep_buffer(ep, TUSB_DIR_OUT);
}

static inline uint8_t* ep_out_buf(uint8_t ep) {
  return ep_buffer(ep, TUSB_DIR_OUT);
}

static inline uint8_t* ep_in_buf(uint8_t ep) {
  if (ep == 0) { return ep_buffer(0, TUSB_DIR_OUT); } // EP0 half-duplex: IN reuses OUT chunk
  return ep_buffer(ep, TUSB_DIR_IN);
}

static inline bool ep_shares_ep0_dma(uint8_t ep) {
  (void) ep;
  return false;
}
#endif

/* private helpers */

#ifdef CH32_USBFS_H2D_IN_HOLD
// During a host-to-device control transfer the SIE takes an IN transaction completed on any other
// endpoint as the status stage, then ignores EP0 tokens (no handshake at all) until the next SETUP:
// the host times out the data or status stage (seen on CH32V203 with bulk IN streaming alongside
// CDC SET_LINE_CODING / SET_CONTROL_LINE_STATE). Hold the non-iso IN endpoints at NAK from such a
// SETUP until its status stage completes. OUT traffic and device-to-host transfers are unaffected.
// The release re-arms only the endpoints the hold itself parked: a clear-halt NAKs an endpoint whose
// transfer stays marked valid, and re-arming that would resend a stale packet.
static inline bool ep_in_held(void) {
  return data.in_hold;
}

static inline void ep_in_park(uint8_t ep) {
  ep_tx_set_response(ep, USBFS_EP_T_RES_NAK);
  data.in_parked |= (uint8_t) TU_BIT(ep);
}

static void ep_in_hold(bool hold) {
  data.in_hold = hold;
  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    if (data.isochronous[ep][TUSB_DIR_IN]) { continue; }
    const uint8_t res = ep_tx_get_response(ep);
    if (hold) {
      if (res == USBFS_EP_T_RES_ACK) { ep_in_park(ep); }
    } else if ((data.in_parked & TU_BIT(ep)) && res == USBFS_EP_T_RES_NAK && data.xfer[ep][TUSB_DIR_IN].valid) {
      ep_tx_set_response(ep, USBFS_EP_T_RES_ACK);
    }
  }
  if (!hold) { data.in_parked = 0; }
}

// Open, stall and clear-stall take an IN endpoint's response over from the hold. Call with the IRQ masked, until their
// write is done, so neither a SETUP nor a status stage can interleave with it.
static inline void ep_in_unpark(uint8_t ep) {
  data.in_parked &= (uint8_t) ~TU_BIT(ep);
}
#else
static inline bool ep_in_held(void) {
  return false;
}

static inline void ep_in_park(uint8_t ep) {
  (void) ep;
}

static inline void ep_in_hold(bool hold) {
  (void) hold;
}

static inline void ep_in_unpark(uint8_t ep) {
  (void) ep;
}
#endif

// Whether an EP0 arm or stall now would belong to a SETUP that a newer one superseded, including one received but
// not yet handled by the ISR. The caller keeps the IRQ masked. Not for use from the SETUP event itself: the ISR clears
// the flag of a SETUP after its event, so that SETUP would count as a newer one.
static bool ep0_superseded(void) {
  return (data.setup_served_tagid != data.setup_rcv_tagid) ||
         ((USBOTG_FS->INT_FG & USBFS_INT_FG_TRANSFER) && USBFS_INT_ST_MASK_UIS_TOKEN(USBOTG_FS->INT_ST) == PID_SETUP);
}

static void update_in(uint8_t rhport, uint8_t ep, bool force) {
  struct usb_xfer *xfer = &data.xfer[ep][TUSB_DIR_IN];
  if (xfer->valid) {
    if (force || xfer->len) {
      size_t len = TU_MIN(xfer->max_size, xfer->len);
#if CFG_TUSB_MCU == OPT_MCU_CH583 || CFG_TUSB_MCU == OPT_MCU_CH32X035
      // Every CH58x/X035 endpoint buffer is 64 bytes; cap the copy so a bad iso mps cannot write
      // past the buffer into a neighbouring endpoint's.
      len = TU_MIN(len, 64u);
#endif
      memcpy(ep_in_buf(ep), xfer->buffer, len);
      xfer->buffer += len;
      xfer->len -= len;
      xfer->processed_len += len;

      EP_TX_LEN(ep) = len;
      if (ep == 0) {
        ep_tx_ctrl_set(0, USBFS_EP_T_RES_ACK | (data.ep0_tog ? USBFS_EP_T_TOG : 0));
      } else if (data.isochronous[ep][TUSB_DIR_IN]) {
        ep_tx_set_response(ep, USBFS_EP_T_RES_NYET);
      } else {
        if (ep_in_held()) {
          ep_in_park(ep); // armed during a host-to-device control transfer: sent after its status stage
        } else {
          ep_tx_set_response(ep, USBFS_EP_T_RES_ACK);
        }
      }
    } else {
      xfer->valid = false;
      if (ep == 0) {
        ep_tx_ctrl_set(0, USBFS_EP_T_RES_NAK | (data.ep0_tog ? USBFS_EP_T_TOG : 0));
        // the only EP0 IN of a host-to-device transfer is its status stage: release the hold
        if (ep_in_held()) { ep_in_hold(false); }
      } else if (!data.isochronous[ep][TUSB_DIR_IN]) {
        ep_tx_set_response(ep, USBFS_EP_T_RES_NAK);
      }
      dcd_event_xfer_complete(rhport, ep | TUSB_DIR_IN_MASK, xfer->processed_len, XFER_RESULT_SUCCESS, true);
    }
  }
}

static void update_out(uint8_t rhport, uint8_t ep, size_t rx_len) {
  struct usb_xfer *xfer = &data.xfer[ep][TUSB_DIR_OUT];
  if (xfer->valid) {
    size_t len = TU_MIN(xfer->max_size, TU_MIN(xfer->len, rx_len));
#if CFG_TUSB_MCU == OPT_MCU_CH583 || CFG_TUSB_MCU == OPT_MCU_CH32X035
    len = TU_MIN(len, 64u); // cap to the 64-byte EP buffer (see update_in)
#endif
    memcpy(xfer->buffer, ep_out_buf(ep), len);
    xfer->buffer += len;
    xfer->len -= len;
    xfer->processed_len += len;

    if (xfer->len == 0 || len < xfer->max_size) {
      xfer->valid = false;
      dcd_event_xfer_complete(rhport, ep, xfer->processed_len, XFER_RESULT_SUCCESS, true);
    }

    if (ep == 0) {
      ep_rx_ctrl_set(0, USBFS_EP_R_RES_NAK | (data.ep0_tog ? USBFS_EP_R_TOG : 0));
    } else {
      uint8_t rx_res =
        data.isochronous[ep][TUSB_DIR_OUT] ? USBFS_EP_R_RES_NYET : (xfer->valid ? USBFS_EP_R_RES_ACK : USBFS_EP_R_RES_NAK);
      ep_rx_set_response(ep, rx_res);
    }
  }
}

static inline void drop_xfers(uint8_t ep) {
  data.xfer[ep][TUSB_DIR_OUT].valid = false;
  data.xfer[ep][TUSB_DIR_IN].valid  = false;
}

static void reset_ep_ctrls(void) {
  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    if (!ep_shares_ep0_dma(ep)) { EP_DMA(ep) = ep_dma_addr(ep); }
    EP_TX_LEN(ep)  = 0;
    ep_tx_ctrl_set(ep, USBFS_EP_T_AUTO_TOG | USBFS_EP_T_RES_NYET);
    ep_rx_ctrl_set(ep, USBFS_EP_R_AUTO_TOG | USBFS_EP_R_RES_NYET);
  }
}

/* public functions */
bool dcd_init(uint8_t rhport, const tusb_rhport_init_t *rh_init) {
  (void)rh_init;
  // init registers
  USBOTG_FS->BASE_CTRL = USBFS_CTRL_SYS_CTRL | USBFS_CTRL_INT_BUSY | USBFS_CTRL_DMA_EN;
  USBOTG_FS->UDEV_CTRL = USBFS_UDEV_CTRL_PD_DIS | USBFS_UDEV_CTRL_PORT_EN;
  USBOTG_FS->DEV_ADDR  = 0x00;

  USBOTG_FS->INT_FG = 0xFF;
  USBOTG_FS->INT_EN = USBFS_INT_EN_BUS_RST | USBFS_INT_EN_TRANSFER | USBFS_INT_EN_SUSPEND;

  // setup endpoint 0 (also backs EP4's buffer on CH58X via the shared DMA region)
  EP_DMA(0)     = ep_dma_addr(0);
  EP_TX_LEN(0)  = 0;
  ep_tx_ctrl_set(0, USBFS_EP_T_RES_NAK);
  ep_rx_ctrl_set(0, USBFS_EP_R_RES_ACK);

  // enable other endpoints but NAK everything
  USBOTG_FS->UEP4_1_MOD = 0xCC;
  USBOTG_FS->UEP2_3_MOD = 0xCC;
#if CFG_TUSB_MCU == OPT_MCU_CH583 || CFG_TUSB_MCU == OPT_MCU_CH32X035
  // CH58X: a single mode register enables EP5/6/7 RX+TX (different bit layout than CH32).
  USBOTG_FS->UEP567_MOD = 0x3F;
#else
  USBOTG_FS->UEP5_6_MOD = 0xCC;
  USBOTG_FS->UEP7_MOD   = 0x0C;
#endif

  reset_ep_ctrls();

  dcd_connect(rhport);

  return true;
}

void dcd_int_handler(uint8_t rhport) {
  (void)rhport;
  uint8_t status = USBOTG_FS->INT_FG;
  if (status & USBFS_INT_FG_TRANSFER) {
    uint8_t  int_st   = USBOTG_FS->INT_ST;
    uint8_t  ep       = USBFS_INT_ST_MASK_UIS_ENDP(int_st);
    uint8_t  token    = USBFS_INT_ST_MASK_UIS_TOKEN(int_st);
    uint16_t rx_len   = USBOTG_FS->RX_LEN;

    switch (token) {
      case PID_OUT: {
        // A lost ACK makes the host retry the previous DATA PID. Drop the duplicate before it
        // reaches the transfer state and before advancing the expected toggle. EP0 owns its
        // toggle in ep0_tog on every variant; isochronous endpoints are DATA0-only (no toggle).
        if (!data.isochronous[ep][TUSB_DIR_OUT] && !(int_st & USBFS_INT_ST_TOG_OK)) { break; }
        if (ep == 0) { data.ep0_tog = !data.ep0_tog; }
#ifdef CH32_USBFS_EP4_MANUAL_TOG
        // Advance the expected EP4 RX toggle after each accepted packet; iso endpoints are DATA0-only.
        if (ep == 4 && data.xfer[ep][TUSB_DIR_OUT].valid && !data.isochronous[ep][TUSB_DIR_OUT]) {
          EP_CTRL(ep) ^= USBFS_EPC_R_TOG;
        }
#endif
        update_out(rhport, ep, rx_len);
        break;
      }

      case PID_IN:
        if (ep == 0) { data.ep0_tog = !data.ep0_tog; }
#ifdef CH32_USBFS_EP4_MANUAL_TOG
        // Manual toggle: flip the TX toggle after each ACK'd IN packet for EP4.
        // Isochronous transfers are DATA0-only (no toggle), so leave iso endpoints alone. A completion
        // pending across a close must not flip the toggle the close cleared.
        if (ep == 4 && data.xfer[ep][TUSB_DIR_IN].valid && !data.isochronous[ep][TUSB_DIR_IN]) {
          EP_CTRL(ep) ^= USBFS_EPC_T_TOG;
        }
#endif
        update_in(rhport, ep, false);
        break;

      case PID_SETUP:
        // setup clears stall
        data.setup_rcv_tagid++;
        data.ep0_tog  = true;
        ep_tx_ctrl_set(0, USBFS_EP_T_RES_NAK | USBFS_EP_T_TOG);
        // A new SETUP supersedes any control transfer still in flight; drop its stale EP0 state so a
        // spurious EP0 IN/OUT can't run update_in()/update_out() against the previous request.
        drop_xfers(0);

        uint8_t *ep0_out = ep_out_buf(0);
        const tusb_control_request_t *setup = (const tusb_control_request_t *)ep0_out;
        data.ep0_status_dir = (setup->wLength && setup->bmRequestType_bit.direction == TUSB_DIR_IN) ? TUSB_DIR_OUT
                                                                                                    : TUSB_DIR_IN;
        // Done before INT_FG is cleared below: INT_BUSY NAKs every token until then (see ep_in_hold)
        ep_in_hold(setup->bmRequestType_bit.direction == TUSB_DIR_OUT);
        // The first transaction of either the data or status stage always uses DATA1.
        ep_rx_ctrl_set(0, ((setup->wLength == 0) ? USBFS_EP_R_RES_ACK : USBFS_EP_R_RES_NAK) | USBFS_EP_R_TOG);

        dcd_event_setup_received_tagid(rhport, ep0_out, data.setup_rcv_tagid, true);
        break;
    }

    USBOTG_FS->INT_FG = USBFS_INT_FG_TRANSFER;
  } else if (status & USBFS_INT_FG_BUS_RST) {
    data.setup_rcv_tagid++; // a reset supersedes any control transfer usbd is still on
    // Before the hold is released below, or it would re-arm a parked transfer. The DMA buffers are left alone: the next
    // SETUP can arrive before this handler ends.
    tu_memclr(data.xfer, sizeof(data.xfer));
    tu_memclr(data.isochronous, sizeof(data.isochronous));
    data.ep0_tog                        = true;
    data.xfer[0][TUSB_DIR_OUT].max_size = 64;
    data.xfer[0][TUSB_DIR_IN].max_size  = 64;

    // dcd_event_bus_reset(rhport, (USBOTG_FS->BASE_CTRL & USBFS_CTRL_LOW_SPEED) ? TUSB_SPEED_LOW : TUSB_SPEED_FULL,
    // true);
    dcd_event_bus_reset(rhport, (USBOTG_FS->UDEV_CTRL & USBFS_UDEV_CTRL_LOW_SPEED) ? TUSB_SPEED_LOW : TUSB_SPEED_FULL,
                        true);

    USBOTG_FS->DEV_ADDR = 0x00;
    ep_rx_ctrl_set(0, USBFS_EP_R_RES_ACK);

    if (ep_in_held()) { ep_in_hold(false); } // drop the hold; reset_ep_ctrls() resets every response
    reset_ep_ctrls();

    USBOTG_FS->INT_FG = USBFS_INT_FG_BUS_RST;
  } else if (status & USBFS_INT_FG_SUSPEND) {
    // One interrupt for both suspend and resume: MIS_ST's suspend bit tells them apart
    dcd_event_t event = {.rhport = rhport,
                         .event_id = (USBOTG_FS->MIS_ST & USBFS_MIS_ST_SUSPEND) ? DCD_EVENT_SUSPEND : DCD_EVENT_RESUME};
    dcd_event_handler(&event, true);
    USBOTG_FS->INT_FG = USBFS_INT_FG_SUSPEND;
  }
}

void dcd_int_enable(uint8_t rhport) {
  (void)rhport;
  NVIC_EnableIRQ(USBHD_IRQn);
}

void dcd_int_disable(uint8_t rhport) {
  (void)rhport;
  NVIC_DisableIRQ(USBHD_IRQn);
}

void dcd_set_address(uint8_t rhport, uint8_t dev_addr) {
  (void)dev_addr;
  dcd_edpt_xfer(rhport, 0x80, NULL, 0, false); // zlp status response
}

void dcd_remote_wakeup(uint8_t rhport) {
  (void)rhport;
  // TODO optional
}

void dcd_connect(uint8_t rhport) {
  (void)rhport;
  USBOTG_FS->BASE_CTRL |= USBFS_CTRL_DEV_PUEN;
}

void dcd_disconnect(uint8_t rhport) {
  (void)rhport;
  USBOTG_FS->BASE_CTRL &= ~USBFS_CTRL_DEV_PUEN;
}

void dcd_sof_enable(uint8_t rhport, bool en) {
  (void)rhport;
  (void)en;

  // TODO implement later
}

void dcd_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request) {
  if (request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_DEVICE &&
      request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD && request->bRequest == TUSB_REQ_SET_ADDRESS) {
    dcd_int_disable(rhport);
    if (!ep0_superseded()) { // a bus reset since this request left the device at address 0: keep it there
#if CFG_TUSB_MCU == OPT_MCU_CH583
      // On CH58x R8_USB_DEV_AD bit 7 is a user general-purpose flag; only bits [6:0] are the address.
      USBOTG_FS->DEV_ADDR = (uint8_t)((USBOTG_FS->DEV_ADDR & 0x80u) | (request->wValue & 0x7Fu));
#else
      USBOTG_FS->DEV_ADDR = (uint8_t)request->wValue;
#endif
    }
    dcd_int_enable(rhport);
  }
}

bool dcd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_ep) {
  uint8_t ep  = tu_edpt_number(desc_ep->bEndpointAddress);
  uint8_t dir = tu_edpt_dir(desc_ep->bEndpointAddress);
  TU_ASSERT(ep < EP_MAX);

  // Masked: a transfer still armed must not complete with the new mode or packet size, and the ISR updates the other
  // direction in a combined control register
  dcd_int_disable(rhport);
  data.isochronous[ep][dir]   = false; // (re)opening as a non-iso endpoint clears any stale iso flag
  data.xfer[ep][dir].max_size = tu_edpt_packet_size(desc_ep);

  if (ep != 0) {
    // a class can arm a transfer between a bus reset or close and this open: drop it, or a clear-halt re-arms its buffer
    data.xfer[ep][dir].valid = false;
    // Opening clears the toggle to DATA0 (ep_*_ctrl_set writes the toggle bit clear since v has no
    // R/T_TOG); a CH32_USBFS_EP4_MANUAL_TOG EP4 has no AUTO_TOG, so the ISR owns its toggling.
    if (dir == TUSB_DIR_OUT) {
      ep_rx_ctrl_set(ep, USBFS_EP_R_AUTO_TOG | USBFS_EP_R_RES_NAK);
    } else {
      ep_in_unpark(ep);
      ep_tx_ctrl_set(ep, USBFS_EP_T_AUTO_TOG | USBFS_EP_T_RES_NAK);
    }
  }
  dcd_int_enable(rhport);
  return true;
}

void dcd_edpt_close_all(uint8_t rhport) {
  // Masked so a completion cannot use a transfer being dropped, nor interleave with the control register writes. EP0
  // stays up: this runs within SET_CONFIGURATION, whose status stage also releases ep_in_hold.
  dcd_int_disable(rhport);
  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    drop_xfers(ep);
    ep_tx_ctrl_set(ep, USBFS_EP_T_AUTO_TOG | USBFS_EP_T_RES_NAK);
    ep_rx_ctrl_set(ep, USBFS_EP_R_AUTO_TOG | USBFS_EP_R_RES_NAK);
  }
  dcd_int_enable(rhport);
}

bool dcd_edpt_iso_alloc(uint8_t rhport, uint8_t ep_addr, uint16_t largest_packet_size) {
  (void)rhport;
  uint8_t ep  = tu_edpt_number(ep_addr);
  uint8_t dir = tu_edpt_dir(ep_addr);
  TU_ASSERT(ep < EP_MAX);

  // Endpoint buffers are 64 B, except EP3 IN which is enlarged for full-speed iso on the parts that
  // support 1023-byte EP3 packets (CH32V20x/V30x/F20x; CFG_TUD_WCH_USBFS_EP3_BUFSIZE). Reject a
  // larger mps rather than running off the end into the neighbouring endpoint's memory.
  uint16_t max_packet = 64;
#if CFG_TUD_WCH_USBFS_EP3_BUFSIZE > 64
  if (ep == 3 && dir == TUSB_DIR_IN) { max_packet = CFG_TUD_WCH_USBFS_EP3_BUFSIZE; }
#endif
  TU_VERIFY(largest_packet_size <= max_packet);

  data.isochronous[ep][dir]   = true;
  data.xfer[ep][dir].max_size = largest_packet_size;
  return true;
}

bool dcd_edpt_iso_activate(uint8_t rhport, const tusb_desc_endpoint_t *desc_ep) {
  const uint8_t ep = tu_edpt_number(desc_ep->bEndpointAddress);
  const uint8_t dir = tu_edpt_dir(desc_ep->bEndpointAddress);

  // a transfer armed before SET_INTERFACE survives to here: drop the stale descriptor and NAK the
  // endpoint so the ISR can't complete it against the old buffer
  dcd_int_disable(rhport);
  data.xfer[ep][dir].valid = false;
  if (dir == TUSB_DIR_IN) {
    ep_tx_set_response(ep, USBFS_EP_T_RES_NAK);
  } else {
    ep_rx_set_response(ep, USBFS_EP_R_RES_NAK);
  }
  dcd_int_enable(rhport);
  return true;
}

bool dcd_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid) {
  dcd_int_disable(rhport);
  data.setup_served_tagid = setup_tagid;
  const bool current = !ep0_superseded();
  dcd_int_enable(rhport);
  return current;
}

bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  (void)is_isr;
  (void)rhport;
  uint8_t ep  = tu_edpt_number(ep_addr);
  uint8_t dir = tu_edpt_dir(ep_addr);

  struct usb_xfer *xfer = &data.xfer[ep][dir];
  // Keep the IRQ masked across the whole arming sequence: update_in()/ep_rx_set_response() do a
  // read-modify-write of the (combined) EP control register, which the ISR also RMWs to flip the
  // manual data toggle; re-enabling before they run lets a transfer IRQ clobber that toggle.
  dcd_int_disable(rhport);
  if (ep == 0 && ep0_superseded()) {
    dcd_int_enable(rhport);
    return true; // dropped, not refused: the newer SETUP resets EP0 in usbd
  }
  // The status stage is opposite the data direction (or IN when there is no data) and always
  // uses DATA1. A zero-length data packet remains in the data direction and keeps its sequence.
  if (ep == 0 && total_bytes == 0 && dir == data.ep0_status_dir) { data.ep0_tog = true; }

  xfer->valid         = true;
  xfer->buffer        = buffer;
  xfer->len           = total_bytes;
  xfer->processed_len = 0;

  if (dir == TUSB_DIR_IN) {
    update_in(rhport, ep, true);
  } else {
    uint8_t rx_res = data.isochronous[ep][TUSB_DIR_OUT] ? USBFS_EP_R_RES_NYET : USBFS_EP_R_RES_ACK;
    if (ep == 0) {
      ep_rx_ctrl_set(0, rx_res | (data.ep0_tog ? USBFS_EP_R_TOG : 0));
    } else {
      ep_rx_set_response(ep, rx_res);
    }
  }
  dcd_int_enable(rhport);
  return true;
}

void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  uint8_t ep  = tu_edpt_number(ep_addr);
  uint8_t dir = tu_edpt_dir(ep_addr);
  if (ep == 0) {
    dcd_int_disable(rhport);
    if (!ep0_superseded()) { // a stall for an abandoned control transfer must not stall the newer one
      if (dir == TUSB_DIR_OUT) {
        ep_rx_ctrl_set(0, USBFS_EP_R_RES_STALL);
      } else {
        EP_TX_LEN(0) = 0;
        ep_tx_ctrl_set(0, USBFS_EP_T_RES_STALL);
        // A stalled control transfer has no status stage to release the IN hold. usbd stalls EP0 OUT
        // first: release only once EP0 IN is set to STALL, or a parked IN completing in between would be
        // taken as the status stage.
        if (ep_in_held()) { ep_in_hold(false); }
      }
    }
    dcd_int_enable(rhport);
  } else {
    // Stalling drops the queued transfer: invalidate it so neither the ISR nor a clear-stall re-arms it
    if (dir == TUSB_DIR_OUT) {
      dcd_int_disable(rhport);
      data.xfer[ep][TUSB_DIR_OUT].valid = false;
      ep_rx_set_response(ep, USBFS_EP_R_RES_STALL);
      dcd_int_enable(rhport);
    } else {
      dcd_int_disable(rhport);
      ep_in_unpark(ep);
      data.xfer[ep][TUSB_DIR_IN].valid = false;
      ep_tx_set_response(ep, USBFS_EP_T_RES_STALL);
      dcd_int_enable(rhport);
    }
  }
}

void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  uint8_t ep  = tu_edpt_number(ep_addr);
  uint8_t dir = tu_edpt_dir(ep_addr);
  if (ep == 0) {
    if (dir == TUSB_DIR_OUT) {
      ep_rx_ctrl_set(0, USBFS_EP_R_RES_ACK);
    }
  } else {
    // clear-stall resets the toggle to DATA0 (USB spec); manual-toggle parts then re-sync via ISR.
    // Preserve an in-flight receive: if a read is still armed (the class driver considers it
    // submitted and won't re-arm), fall back to ACK, not NAK, or the endpoint NAKs forever and the
    // host times out (usbtest toggle test 29 clears the halt between bulk writes on an armed EP).
    if (dir == TUSB_DIR_OUT) {
      // Masked so a pending completion cannot retire the receive between the check and the re-arm
      dcd_int_disable(rhport);
      uint8_t res = data.xfer[ep][TUSB_DIR_OUT].valid
                    ? (data.isochronous[ep][TUSB_DIR_OUT] ? USBFS_EP_R_RES_NYET : USBFS_EP_R_RES_ACK)
                    : USBFS_EP_R_RES_NAK;
#ifdef CH32_USBFS_EP4_MANUAL_TOG
      ep_rx_ctrl_set(ep, res);
#endif
      ep_rx_ctrl_set(ep, USBFS_EP_R_AUTO_TOG | res);
      dcd_int_enable(rhport);
    } else {
      dcd_int_disable(rhport);
      ep_in_unpark(ep);
#ifdef CH32_USBFS_EP4_MANUAL_TOG
      ep_tx_ctrl_set(ep, USBFS_EP_T_RES_NAK);
#endif
      ep_tx_ctrl_set(ep, USBFS_EP_T_AUTO_TOG | USBFS_EP_T_RES_NAK);
      dcd_int_enable(rhport);
    }
  }
}
#endif
