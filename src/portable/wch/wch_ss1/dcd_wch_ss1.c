/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// WCH SS1 (first-generation USBSS) USB3.0 SuperSpeed Gen1 device controller of the CH565/CH569 (USBSS
// @0x40008000). WCH ships USB3 for this chip only as an undocumented binary library: the register model follows
// the hydrausb3 project's reverse engineering (wch-ch56x-lib usb30.c, Apache-2.0) with the TeenyUSB CH56x port
// (MIT) as secondary reference; the LINK layer matches CH32H417RM chapter 27 (same IP).
//
// - Software drives the LTSSM from the LINK interrupt (training, LMP port capability/configuration, warm/hot
//   reset); the stack's bus reset is the link reaching U0 (LINK_IF_RDY after TXEQ).
// - Bulk bursts up to CFG_TUD_WCH_USB30_MAX_BURST packets per arm; 8 fails to configure (the link layer has 4
//   header-packet buffers, NUM_HP_BUF).
// - Isochronous uses the UEP_CFG ISO mode bits (WCH USB30 blob, USB30_ISO_Setendp), armed like bulk with no
//   service-interval scheduling; ITP events are acknowledged and dropped.
// - No SOF: the CH569 map has no bus interval counter to report with ITP (the CH32H417 has R32_USBSS_ITP,
//   RM 27.2.2.1), so dcd_sof_enable() is a no-op.
// - DMA reaches only 16-byte aligned RAMX: other buffers bounce through per-endpoint slots from a RAMX pool.
// - Silicon erratum: EP0 OUT data stages with wLength % 4 == 1 are intermittently dropped (host -EPROTO). WCH's
//   own USB3 stack fails identically, so it is not fixable here; usbtest advertises a ctrl_out skip quirk.

#include "tusb_option.h"

#if CFG_TUD_ENABLED && defined(TUP_USBIP_WCH_SS1) && CFG_TUD_WCH_USBIP_USB30

#include "device/dcd.h"
#include "device/usbd_pvt.h" // usbd_defer_func, usbd_spin_lock
#include "portable/wch/ch56x_usbhs/dcd_ch56x.h"
#include "wch_ss1_reg.h"

#if !CFG_TUD_SPEED_SUPER
  #error "wch_ss1 needs CFG_TUD_SPEED_SUPER (a nonzero CFG_TUD_MAX_SPEED turns its default off)"
#endif

#define EP_MAX        8
#define EP0_MPS       TUSB_EPSIZE_CTRL_SS

// RAMX pool of bounce slots, one per opened endpoint direction
#define BOUNCE_SLOT_SIZE 1024
#ifndef CFG_TUD_WCH_USB30_RAMX_POOL_SIZE
  #define CFG_TUD_WCH_USB30_RAMX_POOL_SIZE (6 * BOUNCE_SLOT_SIZE)
#endif

typedef struct {
  uint8_t *buffer;    // transfer buffer (may be outside RAMX)
  uint8_t *slot;      // RAMX bounce slot for this endpoint direction (NULL until allocated)
  uint16_t total_len;
  uint16_t queued_len;
  uint16_t armed_len; // bytes armed in the current burst
  uint16_t mps;
  bool     bounce;    // current transfer goes through the bounce slot
  volatile bool active;
  volatile bool stalled; // endpoint halted: keep answering STALL until CLEAR_FEATURE
} xfer_ctl_t;

static xfer_ctl_t xfer_status[EP_MAX][2];

// EP0 buffer shared by SETUP/IN/OUT (one UEP0_DMA)
CFG_TUD_WCH_DMA_SECTION TU_ATTR_ALIGNED(16) static uint8_t _ep0_buf[EP0_MPS];
CFG_TUD_WCH_DMA_SECTION TU_ATTR_ALIGNED(16) static uint8_t _ramx_pool[CFG_TUD_WCH_USB30_RAMX_POOL_SIZE];
static uint16_t _pool_brk;
// Set by a bus reset; cleared by pool_claim() once a request served after that reset releases the
// pool or opens an endpoint. While set, SET_ADDRESS releases the slots of the retired configuration.
static volatile bool _pool_retired;

static volatile uint8_t _pending_addr;    // 0x80 | address while SET_ADDRESS status is pending
static volatile uint8_t _ep0_seq;         // EP0 IN packet sequence within a data stage
// EP0 OUT expected DP sequence (UEP0_RX_CTRL [25:21]), kept across the whole data stage: an arm that omits it
// resets it to 0, and an arm expecting 0 mid-stage draws no response (usbtest ctrl_out -EPROTO, wLength > 512)
static volatile uint8_t _ep0_rx_seq;
static volatile tusb_dir_t _ep0_status_dir; // direction usbd queued for the status stage
static volatile bool _ep0_status_pending;  // status stage armed, completion not yet delivered
static volatile uint16_t _ep0_early_len;   // OUT data stage received before usbd armed it (in _ep0_buf)
static volatile bool _ep0_data_in;         // current request has a device-to-host data stage
static volatile bool _lmp_pending;        // send LMP PORT_CAPABILITY at next link-ready
static volatile bool _link_suspended;     // set on GO_U3: only a U3 exit is a USB resume (U1/U2 are link low-power)
// Tag bumped by every SETUP and bus reset, and the tag of the SETUP usbd is serving
// (dcd_edpt0_setup_begin()). While they differ, EP0 arms and stalls belong to a superseded request
// and are dropped; the caller excludes the USB ISR. uint8_t wrap is accepted.
static volatile uint8_t _setup_rcv_tagid;
static uint8_t _setup_served_tagid;

TU_ATTR_ALWAYS_INLINE static inline bool ep0_superseded(void) {
  return _setup_served_tagid != _setup_rcv_tagid;
}

#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
// Runtime USB2 fallback (WCH reference pattern): TMR0 ticks while SuperSpeed trains. Training exhausted shuts
// USB3 down (host sees a disconnect), the next tick brings USB2 up on the same rhport; a trained link stops the
// timer. One way: only a new dcd_init returns to SuperSpeed.
enum { FB_USB3_TRAINING = 0, FB_USB3_OFF, FB_USB3_UP, FB_USB2_ACTIVE };
static volatile uint8_t _fb_state;
static uint8_t _fb_train_ticks;         // training timer expiries; a fresh detect cycle every 2nd tick
static volatile bool _fb_saw_terms;     // far-end RX terminations seen: an SS-capable partner exists
// From dcd_disconnect() until dcd_connect() is done: training ticks are not counted, and dcd_int_enable() unmasks no
// vector, unless it was preempted after its check of this flag
static volatile bool _fb_irq_hold;

static void fallback_timer_stop(void) {
  R8_TMR0_INTER_EN = 0;
  PFIC_DisableIRQ(TMR0_IRQn);
  R8_TMR0_CTRL_MOD = RB_TMR_ALL_CLEAR;
  // W1C a latched expiry: the shared-vector ISR tests it first and would eat the next USBSS/LINK interrupt
  R8_TMR0_INT_FLAG = RB_TMR_IF_CYC_END;
}

static void fallback_timer_start(void) {
  _fb_train_ticks = 0;
  _fb_saw_terms = false;
  R8_TMR0_CTRL_MOD = RB_TMR_ALL_CLEAR;
  // TMR0 counts 26 bits: CNT_END < 2^26. 0.55 s per expiry at 120 MHz
  R32_TMR0_CNT_END = 66000000;
  R8_TMR0_INT_FLAG = RB_TMR_IF_CYC_END;
  R8_TMR0_INTER_EN = RB_TMR_IE_CYC_END;
  R8_TMR0_CTRL_MOD = RB_TMR_COUNT_EN;
  // fallback_timer_stop() masked the vector: behind it the ladder never advances
  PFIC_EnableIRQ(TMR0_IRQn);
}

// Sole writer of the fallback state, the training timer and its vector mask: they are one logical state
static void fallback_enter(uint8_t next) {
  _fb_state = next;
  if (next == FB_USB3_TRAINING) {
    fallback_timer_start();
  } else if (next != FB_USB3_OFF) {
    fallback_timer_stop(); // UP and USB2_ACTIVE: the ladder is finished
  }
  // FB_USB3_OFF leaves the timer running: its next expiry brings USB2 up
}

TU_ATTR_ALWAYS_INLINE static inline bool fallback_owns_port(void) {
  return _fb_state == FB_USB3_OFF || _fb_state == FB_USB2_ACTIVE;
}
#else
TU_ATTR_ALWAYS_INLINE static inline bool fallback_owns_port(void) {
  return false;
}
#endif

//--------------------------------------------------------------------+
// Link layer (software LTSSM assist)
//--------------------------------------------------------------------+

static void link_set_power_mode(uint32_t pm) {
  // bounded: BUSY can stick when the link is dead (e.g. during fallback teardown)
  uint32_t timeout = 100000;
  while ((USBSS->LINK_STATUS & USBSS_LINK_STATUS_BUSY) && --timeout) {}
  USBSS->LINK_CTRL = (USBSS->LINK_CTRL & ~USBSS_LINK_CTRL_PM_MASK) | pm;
}

// Bounded busy wait, only used in rare link (re)configuration paths
static void link_delay_us(uint32_t us) {
  // 120 MHz core, roughly 4 cycles per loop iteration
  volatile uint32_t n = us * (120 / 4);
  while (n--) {}
}

static volatile bool _hw_reinit_deferred; // a re-init is owed: any usb30_hw_init() serves it

static bool usb30_hw_init(void) {
  USBSS->LINK_CFG = USBSS_LINK_CFG_INIT;
  USBSS->LINK_CTRL = USBSS_LINK_CTRL_INIT; // per reference init
  // bounded, best effort: BUSY can stick after a teardown; the link interrupts or the fallback timer recover
  uint32_t timeout = 0x4c4b41;
  while ((USBSS->LINK_STATUS & USBSS_LINK_STATUS_BUSY) && --timeout) {}
  for (uint8_t ep = 0; ep < EP_MAX; ep++) {
    USBSS_TX_CTRL(ep) = 0;
    USBSS_RX_CTRL(ep) = 0;
  }
  USBSS->USB_STATUS = USBSS_USB_STATUS_CLEAR_INIT;
  USBSS->USB_CONTROL = USBSS_USB_CTRL_INIT;
  USBSS->UEP_CFG = USBSS_EP_R_EN(0) | USBSS_EP_T_EN(0);
  USBSS->UEP0_DMA = (uint32_t)(uintptr_t)_ep0_buf;
  USBSS->LINK_CFG |= USBSS_LINK_CFG_RX_TERM_EN;
  // Before unmasking, drop the LINK_IF_DISABLE that usb30_hw_deinit()'s GO_DISABLED latched: replayed,
  // handle_link_irq() takes it for a partner rejecting SuperSpeed (or, without fallback, an unplug)
  USBSS->LINK_INT_FLAG = 0xFFFFFFFFu;
  USBSS->LINK_CTRL = 2; // U2, wait for terminations (TERM_PRESENT irq starts polling)
  _hw_reinit_deferred = false; // before the enable: a partner loss from then on needs its own run
  USBSS->LINK_INT_CTRL = USBSS_LINK_INT_EN_INIT; // last: LINK_CTRL written after it could erase the irq's POLLING_EN
  return true;
}

static void usb30_hw_deinit(void) {
  link_set_power_mode(3);
  USBSS->LINK_CFG = USBSS_LINK_CFG_PIPE_RESET | USBSS_LINK_CFG_LFPS_RX_PD;
  USBSS->LINK_CTRL = USBSS_LINK_CTRL_GO_DISABLED | 3;
  USBSS->LINK_INT_CTRL = 0;
  USBSS->USB_CONTROL = USBSS_USB_CTRL_FORCE_RST | USBSS_USB_CTRL_ALL_CLR;
}

static void usb30_bus_reset(void) {
  usb30_hw_deinit();
  link_delay_us(30000);
  usb30_hw_init(); // discards the link flags this teardown latched (see usb30_hw_init)
}

#if OSAL_MUTEX_REQUIRED
// Created once, kept across dcd_deinit(): a queued re-init or another task may still wait on it
static OSAL_MUTEX_DEF(_link_mutexdef);
static osal_mutex_t _link_mutex;
#endif

// The re-init, connect and disconnect write the same registers, vector masks and fallback state from different tasks.
// Task context only; on false the caller must leave the link alone.
static bool link_lock(void) {
#if OSAL_MUTEX_REQUIRED
  TU_VERIFY(_link_mutex != NULL); // no dcd_init() yet: nothing to connect
  TU_ASSERT(osal_mutex_lock(_link_mutex, OSAL_TIMEOUT_WAIT_FOREVER));
#endif
  return true;
}

static void link_unlock(void) {
#if OSAL_MUTEX_REQUIRED
  (void)osal_mutex_unlock(_link_mutex);
#endif
}

// In the re-init task the training-exhausted tick ignores _hw_reinit_deferred and can take the port at any point here
// (including usb30_hw_init()'s ~0.3 s BUSY poll): USB3 must not come back up under it. In a connect _fb_irq_hold keeps
// the ticks out, and only a late-unmasked link interrupt can take it
static void usb30_hw_init_from_task(void) {
  usb30_hw_init();
  if (fallback_owns_port()) {
    usb30_hw_deinit(); // dcd_int_enable() keeps the USBSS/LINK vectors masked in FB_USB3_OFF
  }
}

// Deferred half of a link teardown: the ~30 ms settle and re-init run in usbd task context, not the LINK ISR
static void usb30_hw_reinit_task(void *param) {
  (void)param;
  if (!_hw_reinit_deferred) {
    return; // cancelled (dcd_init re-ran while this was queued), or an earlier copy already ran it
  }
  link_delay_us(30000);
  TU_VERIFY(link_lock(), );
  if (_hw_reinit_deferred && !fallback_owns_port()) { // a disconnect or connect during the settle cancels it
    usb30_hw_init_from_task();
  }
  link_unlock();
}

static void usb30_bus_reset_from_isr(void) {
  usb30_hw_deinit();
  // Latch only if queued (false on a full event queue): a stale latch would block every later re-init
  _hw_reinit_deferred = usbd_defer_func(usb30_hw_reinit_task, NULL, true);
  if (!_hw_reinit_deferred) {
    // Dropped, and nothing else would retry: LINK_INT_CTRL is zeroed and TMR0 is stopped (or absent), so the
    // port would stay off the bus until dcd_init. Pay the ~30 ms settle in the ISR instead.
    link_delay_us(30000);
    usb30_hw_init();
  }
}

// Reset endpoint/transfer bookkeeping when the link (re)trains
static void ep_state_reset(void) {
  for (uint8_t ep = 0; ep < EP_MAX; ep++) {
    xfer_status[ep][0].active = false;
    xfer_status[ep][1].active = false;
    xfer_status[ep][0].stalled = false;
    xfer_status[ep][1].stalled = false;
  }
  _setup_rcv_tagid++; // a reset supersedes any control transfer usbd is still on
  _pool_retired = true;
  _pending_addr = 0;
  _ep0_seq = 0;
  _ep0_rx_seq = 0;
  _ep0_status_pending = false;
  _ep0_early_len = 0;
  _ep0_data_in = false;
}

//--------------------------------------------------------------------+
// Endpoint arming
//--------------------------------------------------------------------+

// one-shot STALL response, packet sequence kept
static void ep_arm_stall(volatile uint32_t *ctrl) {
  *ctrl = (*ctrl & USBSS_EP_SEQ_MASK) | (1u << USBSS_EP_NUMP_SHIFT) | USBSS_EP_RES_STALL;
}

static void xfer_in_arm(uint8_t ep) {
  xfer_ctl_t *xfer = &xfer_status[ep][TUSB_DIR_IN];
  const uint16_t remaining = xfer->total_len - xfer->queued_len;
  // integer arithmetic: a ZLP may come with a NULL buffer (MTP), and NULL + offset is undefined
  uint32_t src = (uint32_t)((uintptr_t)xfer->buffer + xfer->queued_len);
  // per burst, like the OUT side: a partial drain or an mps that is not a multiple of 16 moves
  // the source off the 16-byte DMA alignment mid-transfer
  xfer->bounce = (remaining != 0) && !ch56x_is_dma_capable((const void *)(uintptr_t)src);
  uint16_t burst_max = (uint16_t)(xfer->mps * CFG_TUD_WCH_USB30_MAX_BURST);
  if (xfer->bounce) {
    // whole packets only: a short packet mid-transfer would end the host's read early
    burst_max = TU_MIN(burst_max, (uint16_t)((BOUNCE_SLOT_SIZE / xfer->mps) * xfer->mps));
  }
  const uint16_t chunk = TU_MIN(remaining, burst_max);
  const uint8_t nump = (chunk == 0) ? 1 : (uint8_t)TU_DIV_CEIL(chunk, xfer->mps);
  // length field holds the length of the last packet of the burst
  const uint16_t last_pkt = (chunk == 0) ? 0 : (uint16_t)(chunk - (nump - 1) * xfer->mps);

  if (xfer->bounce) {
    memcpy(xfer->slot, xfer->buffer + xfer->queued_len, chunk); // bounce implies remaining != 0
    src = (uint32_t)(uintptr_t)xfer->slot;
  }
  *usbss_tx_dma(ep) = src; // DMA address auto-increments: rewrite every burst
  xfer->armed_len = chunk;
  USBSS_TX_CTRL(ep) = (USBSS_TX_CTRL(ep) & USBSS_EP_SEQ_MASK) | ((uint32_t)nump << USBSS_EP_NUMP_SHIFT) |
                      USBSS_EP_RES_ACK | USBSS_EP_LPF | last_pkt;
  usbss_send_erdy(ep, true, nump);
}

static void xfer_out_arm(uint8_t ep) {
  xfer_ctl_t *xfer = &xfer_status[ep][TUSB_DIR_OUT];
  const uint16_t remaining = xfer->total_len - xfer->queued_len;
  uint8_t nump = (uint8_t)TU_MAX(1u, TU_MIN((uint32_t)TU_DIV_CEIL(remaining, xfer->mps),
                                            (uint32_t)CFG_TUD_WCH_USB30_MAX_BURST));
  // The receiver has no byte limit: an armed packet may write up to mps bytes. Bounce whenever
  // the remaining user buffer cannot hold the armed burst; bounced bursts fit one slot.
  xfer->bounce = ((uint32_t)remaining < (uint32_t)nump * xfer->mps) ||
                 !ch56x_is_dma_capable(xfer->buffer + xfer->queued_len);
  if (xfer->bounce) {
    nump = (uint8_t)TU_MAX(1u, TU_MIN((uint32_t)nump, (uint32_t)(BOUNCE_SLOT_SIZE / xfer->mps)));
  }
  uint8_t *dst = xfer->bounce ? xfer->slot : (xfer->buffer + xfer->queued_len);
  *usbss_rx_dma(ep) = (uint32_t)(uintptr_t)dst;
  xfer->armed_len = (uint16_t)(nump * xfer->mps);
  USBSS_RX_CTRL(ep) = (USBSS_RX_CTRL(ep) & USBSS_EP_SEQ_MASK) | ((uint32_t)nump << USBSS_EP_NUMP_SHIFT) |
                      USBSS_EP_RES_ACK;
  usbss_send_erdy(ep, false, nump);
}

//--------------------------------------------------------------------+
// EP0 control endpoint
//--------------------------------------------------------------------+

TU_ATTR_ALWAYS_INLINE static inline void ep0_rx_arm(uint32_t res) {
  USBSS->UEP0_RX_CTRL = ((uint32_t)_ep0_rx_seq << 21) | res;
}

static void ep0_arm_status(void) {
  // The STATUS TP arrives as an EP0 RX event with the status-stage flag. Both directions must be armed: RX
  // acknowledges the TP, TX supplies the zero-length response (RX unarmed: SET_ADDRESS times out)
  _ep0_status_pending = true;
  USBSS->UEP0_RX_CTRL = USBSS_UEP0_RX_ARM;
  USBSS->UEP0_TX_CTRL = USBSS_UEP0_TX_ARM;
  usbss_send_erdy(0, false, 1);
}

// Surfaces as a TX event for an IN status and as an RX status-flag event for an OUT status
static void ep0_status_complete(uint8_t rhport) {
  _ep0_status_pending = false;
  if (_pending_addr) {
    USBSS->USB_CONTROL = (USBSS->USB_CONTROL & 0x00FFFFFFu) |
                         ((uint32_t)(_pending_addr & 0x7Fu) << USBSS_DEV_ADDR_SHIFT);
    _pending_addr = 0;
  }
  USBSS->UEP0_RX_CTRL = USBSS_UEP0_RX_ARM;
  USBSS->UEP0_TX_CTRL = 0;
  dcd_event_xfer_complete(rhport, tu_edpt_addr(0, _ep0_status_dir), 0, XFER_RESULT_SUCCESS, true);
}

static void ep0_in_arm(void) {
  xfer_ctl_t *xfer = &xfer_status[0][TUSB_DIR_IN];
  const uint16_t chunk = TU_MIN((uint16_t)(xfer->total_len - xfer->queued_len), (uint16_t)EP0_MPS);
  if (chunk) { // a terminating data-stage ZLP arms with no buffer at all
    memcpy(_ep0_buf, xfer->buffer + xfer->queued_len, chunk);
  }
  xfer->armed_len = chunk;
  USBSS->UEP0_TX_CTRL = ((uint32_t)_ep0_seq << 21) | USBSS_UEP0_TX_ARM | chunk;
  usbss_send_erdy(0, true, 1);
}

static void handle_ep0_in(uint8_t rhport) {
  xfer_ctl_t *xfer = &xfer_status[0][TUSB_DIR_IN];
  if (!xfer->active) {
    USBSS->UEP0_TX_CTRL = 0;
    return;
  }
  _ep0_seq = (_ep0_seq + 1) & 0x1F;
  xfer->queued_len += xfer->armed_len;

  if (xfer->queued_len < xfer->total_len) {
    ep0_in_arm();
  } else {
    xfer->active = false;
    USBSS->UEP0_TX_CTRL = 0;
    dcd_event_xfer_complete(rhport, 0x80, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  }
}

static void handle_ep0_rx(uint8_t rhport) {
  const uint32_t rx_ctrl = USBSS->UEP0_RX_CTRL;

  // Status before a SETUP latched in the same pass: SETUP first would drop the previous transfer's completion
  if (rx_ctrl & USBSS_EP_RX_STATUS_STAGE) {
    if (_ep0_status_pending) {
      ep0_status_complete(rhport);
    } else {
      // Unsolicited status (retransmitted, or for a finished transfer): keep EP0 armed. At NUMP=0 it answers
      // nothing, not even the next SETUP, and the device goes silent until a port reset.
      USBSS->UEP0_RX_CTRL = USBSS_UEP0_RX_ARM;
    }
    if (0 == (rx_ctrl & USBSS_EP_RX_SETUP)) {
      return;
    }
  }

  if (rx_ctrl & USBSS_EP_RX_SETUP) {
    // Snapshot before re-arming: the data DP the early ERDY below solicits lands in _ep0_buf within microseconds
    uint8_t setup_pkt[8];
    memcpy(setup_pkt, (const void *)_ep0_buf, 8);
    _ep0_early_len = 0;
    // device-to-host with a data stage: tells a zero-length IN data arm from the status stage in dcd_edpt_xfer
    _ep0_data_in = ((setup_pkt[0] & 0x80u) != 0) && (setup_pkt[6] || setup_pkt[7]);
    _ep0_seq = 0;
    _ep0_rx_seq = 0;
    ep0_rx_arm(USBSS_UEP0_RX_ARM);
    USBSS->UEP0_TX_CTRL = 0;
    // A new SETUP aborts the transfer in flight, status stage and pending address included: a control-OUT whose
    // data stage was lost to the ctrl-OUT erratum would otherwise take the next transfer's status completion.
    // _ep0_status_dir needs no reset: ep0_arm_status() writes it before _ep0_status_pending is set again.
    xfer_status[0][TUSB_DIR_OUT].active = false;
    xfer_status[0][TUSB_DIR_IN].active = false;
    _ep0_status_pending = false;
    _pending_addr = 0;
    // Host-to-device data stage: ERDY here, like the reference flow; from task context (~100 us later) the DP
    // intermittently vanished (usbtest ctrl_out). It is held in _ep0_buf (_ep0_early_len) until usbd asks.
    if (((setup_pkt[0] & 0x80u) == 0) && (setup_pkt[6] || setup_pkt[7])) {
      // Drain the posted RX arm first: the ERDY takes another path, and a DP at a not-yet-armed EP0 is dropped
      (void)USBSS->UEP0_RX_CTRL;
      usbss_send_erdy(0, false, 1);
    }
    _setup_rcv_tagid++;
    dcd_event_setup_received_tagid(rhport, setup_pkt, _setup_rcv_tagid, true);
    return;
  }

  // OUT data stage
  xfer_ctl_t *xfer = &xfer_status[0][TUSB_DIR_OUT];
  _ep0_rx_seq = (uint8_t)((_ep0_rx_seq + 1u) & 0x1Fu);
  if (!xfer->active) {
    // data stage arrived before usbd armed it (the SETUP branch's early ERDY): hold it
    const uint16_t early = (uint16_t)(rx_ctrl & USBSS_EP_RX_LEN_MASK);
    if (early) {
      _ep0_early_len = early;
    }
    // NRDY until dcd_edpt_xfer() drains it: the host may resume without an ERDY (USB 3.2 §8.10.1) and overwrite it
    ep0_rx_arm(early ? USBSS_UEP0_RX_NRDY : USBSS_UEP0_RX_ARM);
    return;
  }
  uint16_t len = (uint16_t)(rx_ctrl & USBSS_EP_RX_LEN_MASK);
  len = TU_MIN(len, (uint16_t)(xfer->total_len - xfer->queued_len));
  memcpy(xfer->buffer + xfer->queued_len, _ep0_buf, len);
  xfer->queued_len += len;

  if ((xfer->queued_len == xfer->total_len) || (len < EP0_MPS)) {
    xfer->active = false;
    ep0_rx_arm(USBSS_UEP0_RX_NRDY);
    dcd_event_xfer_complete(rhport, 0x00, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  } else {
    ep0_rx_arm(USBSS_UEP0_RX_ARM);
    usbss_send_erdy(0, false, 1);
  }
}

//--------------------------------------------------------------------+
// Data endpoints
//--------------------------------------------------------------------+

// Bytes of the armed burst that left the endpoint, from the NUMP (packets left) of a TX_CTRL snapshot
static uint16_t in_burst_sent(const xfer_ctl_t *xfer, uint32_t ctrl) {
  const uint8_t nump_left = (uint8_t)((ctrl & USBSS_EP_NUMP_MASK) >> USBSS_EP_NUMP_SHIFT);
  if (nump_left == 0) {
    return xfer->armed_len;
  }
  const uint8_t nump_armed = (uint8_t)TU_DIV_CEIL(xfer->armed_len, xfer->mps);
  // NUMP at/above what was armed: nothing left the endpoint (the difference would wrap)
  return (nump_left >= nump_armed) ? 0 : (uint16_t)((nump_armed - nump_left) * xfer->mps);
}

static void handle_ep_in(uint8_t rhport, uint8_t ep) {
  xfer_ctl_t *xfer = &xfer_status[ep][TUSB_DIR_IN];
  const uint32_t ctrl = USBSS_TX_CTRL(ep);
  USBSS_TX_CTRL(ep) &= USBSS_EP_SEQ_MASK; // clear event, NRDY, keep packet sequence
  if (xfer->stalled) {
    // halted while a burst was in flight: keep answering STALL, do not advance or re-arm
    ep_arm_stall(&USBSS_TX_CTRL(ep));
    return;
  }
  if (!xfer->active) {
    return;
  }

  // the host may drain only part of the burst
  const uint16_t sent = in_burst_sent(xfer, ctrl);
  xfer->queued_len += TU_MIN(sent, (uint16_t)(xfer->total_len - xfer->queued_len));

  if (xfer->queued_len >= xfer->total_len) {
    xfer->active = false;
    dcd_event_xfer_complete(rhport, ep | TUSB_DIR_IN_MASK, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  } else {
    xfer_in_arm(ep);
  }
}

// Account the packets of the armed burst from an RX_CTRL snapshot, then complete the transfer or re-arm
static void out_burst_done(uint8_t rhport, uint8_t ep, uint32_t ctrl, bool in_isr) {
  xfer_ctl_t *xfer = &xfer_status[ep][TUSB_DIR_OUT];
  const uint16_t last_len = (uint16_t)(ctrl & USBSS_EP_RX_LEN_MASK);
  const uint8_t nump_left = (uint8_t)((ctrl & USBSS_EP_NUMP_MASK) >> USBSS_EP_NUMP_SHIFT);
  const uint8_t nump_armed = (uint8_t)TU_DIV_CEIL(xfer->armed_len, xfer->mps);
  if (nump_left >= nump_armed) {
    // Nothing consumed: the length field still holds the previous packet's, completing would deliver a stale
    // short packet (a 0-length CBW to MSC). Re-arm instead.
    xfer_out_arm(ep);
    return;
  }
  const uint8_t got = (uint8_t)(nump_armed - nump_left);
  uint16_t rx_bytes = (uint16_t)((got - 1) * xfer->mps + last_len);
  // hardware-reported fields: bound by armed_len (<= BOUNCE_SLOT_SIZE when bounced) and the user buffer
  rx_bytes = TU_MIN(rx_bytes, xfer->armed_len);
  rx_bytes = TU_MIN(rx_bytes, (uint16_t)(xfer->total_len - xfer->queued_len));

  if (xfer->bounce && rx_bytes) {
    memcpy(xfer->buffer + xfer->queued_len, xfer->slot, rx_bytes);
  }
  xfer->queued_len += rx_bytes;

  const bool short_packet = (last_len < xfer->mps);
  if (short_packet || (xfer->queued_len >= xfer->total_len)) {
    xfer->active = false;
    dcd_event_xfer_complete(rhport, ep, xfer->queued_len, XFER_RESULT_SUCCESS, in_isr);
  } else {
    xfer_out_arm(ep);
  }
}

static void handle_ep_out(uint8_t rhport, uint8_t ep) {
  xfer_ctl_t *xfer = &xfer_status[ep][TUSB_DIR_OUT];
  const uint32_t ctrl = USBSS_RX_CTRL(ep);
  USBSS_RX_CTRL(ep) &= USBSS_EP_SEQ_MASK; // clear event, NRDY while processing
  if (xfer->stalled) {
    // halted while a receive was armed: keep answering STALL, do not advance or re-arm
    ep_arm_stall(&USBSS_RX_CTRL(ep));
    return;
  }
  if (xfer->active) {
    out_burst_done(rhport, ep, ctrl, true);
  }
}

//--------------------------------------------------------------------+
// USB2 fallback
//--------------------------------------------------------------------+

#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  // USB2 owns the port: hand the call to dcd_ch56x_usbhs.c. _fb_state is volatile, read on every call.
  #define USB2_FORWARD(_call)     do { if (_fb_state == FB_USB2_ACTIVE) { _call; return; } } while (0)
  #define USB2_FORWARD_RET(_call) do { if (_fb_state == FB_USB2_ACTIVE) { return _call; } } while (0)

static void usb3_shutdown(void) {
  PFIC_DisableIRQ(USBSS_IRQn);
  PFIC_DisableIRQ(LINK_IRQn);
  usb30_hw_deinit();
}

static void usb2_takeover(uint8_t rhport) {
  fallback_enter(FB_USB2_ACTIVE);
  USBSS->LINK_INT_FLAG = 0xFFFFFFFFu;
  PFIC_ClearPendingIRQ(USBSS_IRQn);
  PFIC_ClearPendingIRQ(LINK_IRQn);
  PFIC_ClearPendingIRQ(TMR0_IRQn);
  TU_ASSERT(ch56x_usb2_init(rhport, NULL), );
  ch56x_usb2_int_enable(rhport);
}
#else
  #define USB2_FORWARD(_call)
  #define USB2_FORWARD_RET(_call)
#endif

//--------------------------------------------------------------------+
// Interrupt handlers
//--------------------------------------------------------------------+

static void handle_link_irq(uint8_t rhport) {
  const uint32_t flag = USBSS->LINK_INT_FLAG;

  if (flag & USBSS_LINK_IF_UX_EXIT) {
    USBSS->LINK_CFG = USBSS_LINK_CFG_RX_EQ_EN | USBSS_LINK_CFG_TX_DEEMPH | USBSS_LINK_CFG_RX_TERM_EN;
    link_set_power_mode(0);
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_UX_EXIT;
    if (_link_suspended) { // only a U3 exit pairs with the SUSPEND we reported (not U1/U2 exits)
      _link_suspended = false;
      dcd_event_bus_signal(rhport, DCD_EVENT_RESUME, true);
    }
  }
  // TXEQ (polling handshake done) precedes READY (U0): latched together, READY must see _lmp_pending
  if (flag & USBSS_LINK_IF_TXEQ) {
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
    _fb_saw_terms = true;
#endif
    _lmp_pending = true;
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_TXEQ;
    link_set_power_mode(0);
  }
  if (flag & USBSS_LINK_IF_RDY) {
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_RDY;
    if (_lmp_pending) {
      // link trained to U0: exchange port capability, then the host enumerates
      USBSS->LMP_TX_DATA0 = USBSS_LMP_TX_PORT_CAP_DATA0;
      USBSS->LMP_TX_DATA1 = USBSS_LMP_TX_PORT_CAP_DATA1;
      USBSS->LMP_TX_DATA2 = 0;
      _lmp_pending = false;
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
      fallback_enter(FB_USB3_UP);
#endif
      ep_state_reset();
      _link_suspended = false; // a (re)trained link starts un-suspended
      dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, true);
    }
  }
  if (flag & USBSS_LINK_IF_INACT) {
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_INACT;
    link_set_power_mode(2);
  }
  if (flag & USBSS_LINK_IF_DISABLE) {
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_DISABLE;
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
    if (_fb_state == FB_USB3_UP) {
      // A trained link reaching Disabled is an unplug, not a SuperSpeed rejection: rebuild the SS link as the
      // TERM_PRESENT-lost path does. FB_USB2_ACTIVE has no exit short of dcd_init.
      dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, true);
      USBSS->LINK_INT_CTRL = 0;
      usb30_bus_reset_from_isr();
      return; // the link is torn down: the remaining flags are stale
    }
    // Still training: SuperSpeed rejected by the link partner, switch to USB2 right away
    usb3_shutdown();
    usb2_takeover(rhport);
    return; // rhport now belongs to the USB2 controller: the remaining flags are stale USB3 state
#else
    // No SuperSpeed host (or link lost): retry SS training (teardown now, re-init deferred)
    dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, true);
    usb30_bus_reset_from_isr();
    return; // the link is torn down: the remaining flags are stale
#endif
  }
  if (flag & USBSS_LINK_IF_RX_DET) {
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_RX_DET;
    link_set_power_mode(2);
  }
  if (flag & USBSS_LINK_IF_TERM_PRESENT) {
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
    _fb_saw_terms = true;
#endif
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_TERM_PRESENT;
    if (USBSS->LINK_STATUS & USBSS_LINK_STATUS_PRESENT) {
      link_set_power_mode(2);
      USBSS->LINK_CTRL |= USBSS_LINK_CTRL_POLLING_EN;
    } else {
      // Partner gone: teardown now, settle + re-init deferred. The fallback ladder is NOT re-armed: it runs on a
      // timer, so with nothing attached it would hand the port to USB2 for good, and a replug into the same
      // SuperSpeed host would come back at 480 Mbps. Accepted cost: a replug into a USB2-only host stays dead.
      USBSS->LINK_INT_CTRL = 0;
      dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, true);
      usb30_bus_reset_from_isr();
      return; // the link is torn down: the remaining flags are stale
    }
  }
  if (flag & USBSS_LINK_IF_WARM_RESET) {
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_WARM_RESET;
    link_set_power_mode(2);
    // inline, not deferred: the host's warm reset window is ~100 ms, and the handshake below needs the
    // re-initialised controller
    usb30_bus_reset();
    USBSS->USB_CONTROL &= 0x00FFFFFFu; // address 0
    USBSS->LINK_CTRL |= USBSS_LINK_CTRL_TX_WARM_RST;
    uint32_t timeout = 1000000;
    while ((USBSS->LINK_STATUS & USBSS_LINK_STATUS_RX_WARM) && --timeout) {}
    USBSS->LINK_CTRL &= ~USBSS_LINK_CTRL_TX_WARM_RST;
    link_delay_us(2);
    // a warm reset returns the device to Default state, like a hot reset
    ep_state_reset();
    dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, true);
  }
  if (flag & USBSS_LINK_IF_HOT_RESET) {
    // hot reset: link stays up, reset protocol state and re-enumerate
    USBSS->USB_CONTROL |= USBSS_USB_CTRL_HOT_RST_ACK;
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_HOT_RESET;
    USBSS->UEP0_TX_CTRL = 0;
    for (uint8_t ep = 1; ep < EP_MAX; ep++) {
      USBSS_TX_CTRL(ep) = 0;
      USBSS_RX_CTRL(ep) = 0;
    }
    USBSS->USB_CONTROL &= 0x00FFFFFFu; // address 0
    USBSS->LINK_CTRL &= ~USBSS_LINK_CTRL_TX_HOT_RST;
    ep_state_reset();
    // Re-arm EP0 for SETUP: left at NRDY the host's SET_ADDRESS goes unanswered and every error-recovery hot
    // reset escalates into a disconnect
    USBSS->UEP0_RX_CTRL = USBSS_UEP0_RX_ARM;
    dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, true);
  }
  if (flag & USBSS_LINK_IF_GO_U1) {
    link_set_power_mode(1);
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_GO_U1;
  }
  if (flag & USBSS_LINK_IF_GO_U2) {
    link_set_power_mode(2);
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_GO_U2;
  }
  if (flag & USBSS_LINK_IF_GO_U3) {
    link_set_power_mode(2);
    USBSS->LINK_INT_FLAG = USBSS_LINK_IF_GO_U3;
    _link_suspended = true;
    dcd_event_bus_signal(rhport, DCD_EVENT_SUSPEND, true);
  }
}

static void handle_usb_irq(uint8_t rhport) {
  const uint32_t status = USBSS->USB_STATUS;

  if ((status & USBSS_USB_STATUS_EP_EVT) == 0) {
    if (status & USBSS_USB_STATUS_LMP_EVT) {
      // answer LMP port configuration in software (timing critical)
      if ((USBSS->LMP_RX_DATA0 & USBSS_LMP_SUBTYPE_MASK) == USBSS_LMP_PORT_CFG) {
        USBSS->LMP_TX_DATA0 = USBSS_LMP_PORT_CFG_RES;
        USBSS->LMP_TX_DATA1 = 0;
        USBSS->LMP_TX_DATA2 = 0;
      }
      USBSS->USB_STATUS = USBSS_USB_STATUS_LMP_EVT;
      return;
    }
    if (status & USBSS_USB_STATUS_ITP_EVT) {
      USBSS->USB_STATUS = USBSS_USB_STATUS_ITP_EVT;
    }
    return;
  }

  const uint8_t ep = (uint8_t)USBSS_STATUS_EP_NUM(status);
  const bool is_in = USBSS_STATUS_EP_IS_IN(status);

  if (ep == 0) {
    if (is_in) {
      handle_ep0_in(rhport);
    } else {
      handle_ep0_rx(rhport);
    }
  } else {
    if (is_in) {
      handle_ep_in(rhport, ep);
    } else {
      handle_ep_out(rhport, ep);
    }
  }
}

void dcd_int_handler(uint8_t rhport) {
  USB2_FORWARD(ch56x_usb2_int_handler(rhport));
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  // Fallback timer tick: SuperSpeed training has not succeeded yet
  if (R8_TMR0_INT_FLAG & RB_TMR_IF_CYC_END) {
    R8_TMR0_INT_FLAG = RB_TMR_IF_CYC_END;
    if (_fb_irq_hold) {
      return; // the link cannot train while a connect holds its vectors masked
    }
    if (_fb_state == FB_USB3_TRAINING) {
      // Retry with a fresh detect cycle: some hubs (Renesas uPD720201) only train on a re-attempt. Seen
      // terminations mean an SS-capable partner: retry longer; none (USB2-only host): fall back quickly
      _fb_train_ticks++;
      if (_fb_train_ticks < (_fb_saw_terms ? 8 : 4)) {
        if (((_fb_train_ticks & 1u) == 0) && !_hw_reinit_deferred) {
          // unless a deferred re-init is queued: it runs one itself and this would race its settle
          usb30_hw_deinit();
          usb30_hw_init();
        }
        return;
      }
      // training window exhausted: shut USB3 down so the host sees a disconnect
      usb3_shutdown();
      fallback_enter(FB_USB3_OFF);
    } else if (_fb_state == FB_USB3_OFF) {
      usb2_takeover(rhport);
    }
    return;
  }
#endif

  // Both the USBSS and LINK vectors forward here; dispatch on the flag registers
  if (USBSS->LINK_INT_FLAG & USBSS->LINK_INT_CTRL) {
    handle_link_irq(rhport);
    // USB_STATUS keeps a latched endpoint event (W1C only in usb30_hw_init): after a takeover or teardown it
    // is stale USB3 state
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
    if (_fb_state == FB_USB2_ACTIVE) {
      return;
    }
#endif
  }
  // Not nested in the dispatch test above: the teardown that defers the re-init also zeroes LINK_INT_CTRL
  if (_hw_reinit_deferred) {
    return; // link torn down, re-init pending in task context
  }
  if (USBSS->USB_STATUS & (USBSS_USB_STATUS_EP_EVT | USBSS_USB_STATUS_LMP_EVT | USBSS_USB_STATUS_ITP_EVT)) {
    handle_usb_irq(rhport);
  }
}

//--------------------------------------------------------------------+
// Device API
//--------------------------------------------------------------------+

bool dcd_init(uint8_t rhport, const tusb_rhport_init_t *rh_init) {
  (void)rhport;
  (void)rh_init;

  memset(xfer_status, 0, sizeof(xfer_status));
  _pool_brk = 0;
  _lmp_pending = false;
  // a re-init after dcd_deinit() must not inherit the previous session's EP0 bookkeeping
  ep_state_reset();
  _ep0_status_dir = TUSB_DIR_OUT;
  _link_suspended = false;
  xfer_status[0][TUSB_DIR_OUT].mps = EP0_MPS;
  xfer_status[0][TUSB_DIR_IN].mps = EP0_MPS;

  _hw_reinit_deferred = false; // cancel any reinit queued before this re-init
#if OSAL_MUTEX_REQUIRED
  if (_link_mutex == NULL) {
    _link_mutex = osal_mutex_create(&_link_mutexdef);
    TU_ASSERT(_link_mutex != NULL);
  }
#endif
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  _fb_irq_hold = false;
  TU_ASSERT(ch56x_usb2_deinit(rhport)); // keep the USB2 controller quiescent while SS trains
  fallback_enter(FB_USB3_TRAINING);
#endif

  return usb30_hw_init();
}

bool dcd_deinit(uint8_t rhport) {
  USB2_FORWARD_RET(ch56x_usb2_deinit(rhport));
  (void)rhport;
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  fallback_timer_stop();
#endif
  dcd_int_disable(rhport); // masks USBSS/LINK (and TMR0 + USB2 vectors when FALLBACK)
  _hw_reinit_deferred = false; // cancel any deferred re-init queued before deinit
  usb30_hw_deinit();
  return true;
}

void dcd_int_enable(uint8_t rhport) {
  USB2_FORWARD(ch56x_usb2_int_enable(rhport));
  (void)rhport;
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  if (_fb_irq_hold) {
    return; // e.g. ThreadX: another task's usbd_spin_unlock()
  }
#endif
  if (!fallback_owns_port()) { // else USB3 is torn down for the disconnect window: keep its vectors off
    PFIC_EnableIRQ(USBSS_IRQn);
    PFIC_EnableIRQ(LINK_IRQn);
  }
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  PFIC_EnableIRQ(TMR0_IRQn); // last: its tick masks USBSS and LINK, which must not be unmasked after it
#endif
}

void dcd_int_disable(uint8_t rhport) {
  (void)rhport;
  PFIC_DisableIRQ(USBSS_IRQn);
  PFIC_DisableIRQ(LINK_IRQn);
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  PFIC_DisableIRQ(TMR0_IRQn);
  ch56x_usb2_int_disable(rhport);
#endif
}

// The pool now belongs to the current configuration. A request superseded by a reset (or a newer
// SETUP) must not clear the reset's mark: its slots are already retired.
static void pool_claim(void) {
  usbd_spin_lock(false);
  if (!ep0_superseded()) {
    _pool_retired = false;
  }
  usbd_spin_unlock(false);
}

// Task context only: the allocation in dcd_edpt_open must never race it
static void pool_release(void) {
  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    xfer_status[ep][0].slot = NULL;
    xfer_status[ep][1].slot = NULL;
  }
  _pool_brk = 0;
  pool_claim();
}

void dcd_set_address(uint8_t rhport, uint8_t dev_addr) {
  USB2_FORWARD(ch56x_usb2_set_address(rhport, dev_addr));
  (void)rhport;
  // usbd's bus reset never calls dcd_edpt_close_all(), and the host must SET_ADDRESS after every reset before it
  // configures: release the previous configuration's slots here
  if (_pool_retired) {
    pool_release();
  }
  // Applied at the status stage (handle_ep0_rx); respond with the status transaction
  usbd_spin_lock(false);
  if (!ep0_superseded()) {
    _pending_addr = 0x80u | dev_addr;
    _ep0_status_dir = TUSB_DIR_IN;
    ep0_arm_status();
  }
  usbd_spin_unlock(false);
}

void dcd_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request) {
  USB2_FORWARD(ch56x_usb2_edpt0_status_complete(rhport, request));
  (void)rhport;
  (void)request; // address is applied in the status-stage event
}

bool dcd_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid) {
  USB2_FORWARD_RET(ch56x_usb2_edpt0_setup_begin(rhport, setup_tagid));
  (void)rhport;
  _setup_served_tagid = setup_tagid;
  return !ep0_superseded();
}

void dcd_remote_wakeup(uint8_t rhport) {
  USB2_FORWARD(ch56x_usb2_remote_wakeup(rhport));
  (void)rhport;
  USBSS->LINK_CTRL |= USBSS_LINK_CTRL_TX_UX_EXIT; // best effort U-state exit
}

// The fallback tick and the LINK ISR re-init the link or hand the port to USB2: stop both before choosing a controller
// by _fb_state. At their sources too, since a preempted dcd_int_enable() may still unmask the vectors.
static void link_quiesce(void) {
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  _fb_irq_hold = true;
  fallback_timer_stop();
  PFIC_DisableIRQ(USBSS_IRQn);
  PFIC_DisableIRQ(LINK_IRQn);
#endif
  USBSS->LINK_INT_CTRL = 0; // last: a tick or link interrupt taken until here may have re-enabled it
}

static void link_disconnect(uint8_t rhport) {
  link_quiesce(); // before clearing the flag below: the ISR of a lost partner sets it
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  USB2_FORWARD(ch56x_usb2_disconnect(rhport));
#endif
  (void)rhport;
  _hw_reinit_deferred = false; // a pending deferred re-init would also re-attach
  usb30_hw_deinit(); // drop RX terminations: the host sees a SuperSpeed disconnect
}

static void link_connect(uint8_t rhport) {
  link_quiesce(); // connected already: the init latches LINK_IF_DISABLE, whose ISR would tear the link down under it
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  USB2_FORWARD(ch56x_usb2_connect(rhport));
  _hw_reinit_deferred = true; // the init below serves it: a late-unmasked vector must not serve an endpoint under it
  // restart the training/fallback ladder (unmasks TMR0) before a link interrupt can advance it
  fallback_enter(FB_USB3_TRAINING);
#endif
  (void)rhport;
  // It drops the flags latched before its clear; with FALLBACK, later ones wait for a dcd_int_enable()
  usb30_hw_init_from_task(); // restore terminations and restart link detection
#ifdef TUP_USBIP_WCH_USBHS_CH56X_FALLBACK
  // The ladder masked both vectors when it gave up on SuperSpeed, and usbd does not call dcd_int_enable()
  // after tud_connect()
  _fb_irq_hold = false;
  dcd_int_enable(rhport);
#endif
}

void dcd_disconnect(uint8_t rhport) {
  TU_VERIFY(link_lock(), );
  link_disconnect(rhport);
  link_unlock();
}

void dcd_connect(uint8_t rhport) {
  TU_VERIFY(link_lock(), );
  link_connect(rhport);
  link_unlock();
}

void dcd_sof_enable(uint8_t rhport, bool en) {
  USB2_FORWARD(ch56x_usb2_sof_enable(rhport, en));
  (void)rhport;
  (void)en; // no frame interrupt at SuperSpeed (ITP is ignored)
}

bool dcd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_edpt) {
  USB2_FORWARD_RET(ch56x_usb2_edpt_open(rhport, desc_edpt));
  (void)rhport;

  const uint8_t ep_num = tu_edpt_number(desc_edpt->bEndpointAddress);
  const tusb_dir_t dir = tu_edpt_dir(desc_edpt->bEndpointAddress);

  TU_ASSERT(ep_num < EP_MAX);

  if (ep_num == 0) {
    return true;
  }
  pool_claim(); // a SET_CONFIGURATION before SET_ADDRESS must not leave its slots releasable

  xfer_ctl_t *xfer = &xfer_status[ep_num][dir];
  xfer->mps = tu_edpt_packet_size(desc_edpt);
  TU_ASSERT(xfer->mps <= BOUNCE_SLOT_SIZE); // RX chain has no length limit: an oversize mps would overrun the slot
  xfer->active = false;
  xfer->stalled = false; // (re)configuring the endpoint clears any prior halt (USB 2.0 §9.4.5)

  // One slot per endpoint direction, reused on re-open; released by dcd_edpt_close_all and by SET_ADDRESS while
  // retired. More than 6 directions need a larger CFG_TUD_WCH_USB30_RAMX_POOL_SIZE (RAMX is 32 KB).
  if (xfer->slot == NULL) {
    TU_ASSERT(_pool_brk + BOUNCE_SLOT_SIZE <= CFG_TUD_WCH_USB30_RAMX_POOL_SIZE);
    xfer->slot = &_ramx_pool[_pool_brk];
    _pool_brk += BOUNCE_SLOT_SIZE;
  }

  const bool is_iso = (desc_edpt->bmAttributes.xfer == TUSB_XFER_ISOCHRONOUS);
  if (dir == TUSB_DIR_IN) {
    USBSS_TX_CTRL(ep_num) = 0;
    USBSS->UEP_CFG = (USBSS->UEP_CFG & ~USBSS_EP_ISO_TX(ep_num)) | USBSS_EP_T_EN(ep_num) |
                     (is_iso ? USBSS_EP_ISO_TX(ep_num) : 0u);
  } else {
    USBSS_RX_CTRL(ep_num) = 0;
    USBSS->UEP_CFG = (USBSS->UEP_CFG & ~USBSS_EP_ISO_RX(ep_num)) | USBSS_EP_R_EN(ep_num) |
                     (is_iso ? USBSS_EP_ISO_RX(ep_num) : 0u);
  }
  return true;
}

void dcd_edpt_close(uint8_t rhport, uint8_t ep_addr) {
  USB2_FORWARD(ch56x_usb2_edpt_close(rhport, ep_addr));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);

  if (ep_num == 0) {
    return; // EP0 stays open for the life of the device: clearing its UEP_CFG enables kills control
  }

  xfer_status[ep_num][dir].active = false;
  xfer_status[ep_num][dir].stalled = false;
  if (dir == TUSB_DIR_IN) {
    USBSS_TX_CTRL(ep_num) = 0;
    USBSS->UEP_CFG &= ~(USBSS_EP_T_EN(ep_num) | USBSS_EP_ISO_TX(ep_num));
  } else {
    USBSS_RX_CTRL(ep_num) = 0;
    USBSS->UEP_CFG &= ~(USBSS_EP_R_EN(ep_num) | USBSS_EP_ISO_RX(ep_num));
  }
}

void dcd_edpt_close_all(uint8_t rhport) {
  USB2_FORWARD(ch56x_usb2_edpt_close_all(rhport));
  (void)rhport;
  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    USBSS_TX_CTRL(ep) = 0;
    USBSS_RX_CTRL(ep) = 0;
    xfer_status[ep][0].active = false;
    xfer_status[ep][1].active = false;
    xfer_status[ep][0].stalled = false;
    xfer_status[ep][1].stalled = false;
  }
  USBSS->UEP_CFG = USBSS_EP_R_EN(0) | USBSS_EP_T_EN(0);
  pool_release();
}

bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  USB2_FORWARD_RET(ch56x_usb2_edpt_xfer(rhport, ep_addr, buffer, total_bytes, is_isr));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);

  xfer_ctl_t *xfer = &xfer_status[ep_num][dir];
  // slots released without a re-open (e.g. a lost bus-reset event): refuse rather than DMA via NULL
  TU_VERIFY(ep_num == 0 || xfer->slot != NULL);
  if (ep_num == 0) {
    // the SETUP ISR must not land between the check and the arm; a superseded stage is dropped, not
    // refused: the newer SETUP resets EP0 in usbd
    usbd_spin_lock(is_isr);
    if (ep0_superseded()) {
      usbd_spin_unlock(is_isr);
      return true;
    }
  }
  xfer->buffer = buffer;
  xfer->total_len = total_bytes;
  xfer->queued_len = 0;
  xfer->armed_len = 0;
  xfer->active = true;

  if (ep_num == 0) {
    if (total_bytes == 0 && dir == TUSB_DIR_IN && _ep0_data_in) {
      // terminating ZLP of a control-IN data stage: a data DP with the advanced sequence, not the status stage
      ep0_in_arm();
    } else if (total_bytes == 0) {
      // status stage
      xfer->active = false;
      _ep0_status_dir = dir;
      ep0_arm_status();
    } else if (dir == TUSB_DIR_IN) {
      ep0_in_arm();
    } else {
      if (_ep0_early_len) {
        // the host already delivered the first data stage packet into _ep0_buf
        const uint16_t early = _ep0_early_len;
        uint16_t len = TU_MIN(early, total_bytes);
        _ep0_early_len = 0;
        memcpy(buffer, _ep0_buf, len);
        xfer->queued_len = len;
        if (len == total_bytes || early != EP0_MPS) {
          xfer->active = false;
          // posted under the lock, as the last step: a SETUP queued ahead of it would take this completion
          dcd_event_xfer_complete(rhport, 0x00, len, XFER_RESULT_SUCCESS, is_isr);
          usbd_spin_unlock(is_isr);
          return true;
        }
        // a full packet and room for more: the ISR collects the rest of this arm
      }
      ep0_rx_arm(USBSS_UEP0_RX_ARM);
      usbss_send_erdy(0, false, 1);
    }
    usbd_spin_unlock(is_isr);
    return true;
  }

  // the arm ends in usbss_send_erdy(): keep the ISR's ERDYs out of its mailbox drain window
  usbd_spin_lock(is_isr);
  if (dir == TUSB_DIR_IN) {
    xfer_in_arm(ep_num);
  } else {
    xfer_out_arm(ep_num);
  }
  usbd_spin_unlock(is_isr);
  return true;
}

void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  USB2_FORWARD(ch56x_usb2_edpt_stall(rhport, ep_addr));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);

  if (ep_num == 0) {
    // cleared automatically at the next SETUP; a stall for an abandoned control transfer must not
    // stall the newer one
    usbd_spin_lock(false);
    if (!ep0_superseded()) {
      USBSS->UEP0_TX_CTRL = USBSS_UEP0_STALL;
      USBSS->UEP0_RX_CTRL = USBSS_UEP0_STALL;
      usbss_send_erdy(0, dir == TUSB_DIR_IN, 1);
    }
    usbd_spin_unlock(false);
    return;
  }

  // as dcd_edpt_xfer(): the ERDY below must not share its drain window with the ISR's
  usbd_spin_lock(false);
  xfer_status[ep_num][dir].stalled = true;
  // a halt cancels the transfer (dcd.h): clear-halt must not re-arm a buffer the class reused
  xfer_status[ep_num][dir].active = false;
  // Silicon limitation (usbtest 13): a halted data endpoint answers exactly ONE probe with a STALL TP, later
  // probes until CLEAR_FEATURE get no valid response; no re-arm revives it, no event fires for the STALL TP,
  // and WCH's own USB30 blob writes one-shot responses too
  if (dir == TUSB_DIR_IN) {
    ep_arm_stall(&USBSS_TX_CTRL(ep_num));
  } else {
    ep_arm_stall(&USBSS_RX_CTRL(ep_num));
  }
  usbss_send_erdy(ep_num, dir == TUSB_DIR_IN, 1);
  usbd_spin_unlock(false);
}

void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  USB2_FORWARD(ch56x_usb2_edpt_clear_stall(rhport, ep_addr));
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);

  if (ep_num == 0) {
    // EP0 halt clears at the next SETUP; usbss_tx_dma(0)/usbss_rx_dma(0) would index UEP_CFG / UEP0_DMA
    return;
  }

  // CLEAR_FEATURE(ENDPOINT_HALT) resets the packet sequence. A transfer still armed on a non-halted endpoint is
  // not resubmitted by the class: account what the burst already moved, then complete or re-arm it, or the endpoint
  // never answers again (usbtest 29).
  // The completion ISR shares the xfer state and re-arms: keep it out until the re-arm is done.
  xfer_ctl_t *xfer = &xfer_status[ep_num][dir];
  usbd_spin_lock(false);
  xfer->stalled = false;
  if (dir == TUSB_DIR_IN) {
    const uint32_t ctrl = USBSS_TX_CTRL(ep_num);
    USBSS_TX_CTRL(ep_num) = 0;
    if (xfer->active) {
      // queued_len advances only at burst completion: count what this burst already sent, or it goes out twice
      const uint16_t sent = in_burst_sent(xfer, ctrl);
      xfer->queued_len += TU_MIN(sent, (uint16_t)(xfer->total_len - xfer->queued_len));
      // an armed ZLP (armed_len 0) is sent only once NUMP reaches 0
      const bool zlp_pending = (xfer->armed_len == 0) && ((ctrl & USBSS_EP_NUMP_MASK) != 0);
      if (xfer->queued_len >= xfer->total_len && !zlp_pending) {
        xfer->active = false;
        dcd_event_xfer_complete(rhport, ep_addr, xfer->queued_len, XFER_RESULT_SUCCESS, false);
      } else {
        xfer_in_arm(ep_num);
      }
    }
  } else {
    const uint32_t ctrl = USBSS_RX_CTRL(ep_num);
    USBSS_RX_CTRL(ep_num) = 0;
    if (xfer->active) {
      // keep the packets this burst already ACKed: a re-arm at the unadvanced queued_len would overwrite them
      out_burst_done(rhport, ep_num, ctrl, false);
    }
  }
  usbd_spin_unlock(false);
}

#endif
