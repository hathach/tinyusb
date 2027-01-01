/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// USB3.0 SuperSpeed device driver for the WCH SS2 controller (CH32H417/CH32H416, @0x40034000), CH32H417RM chapter 27:
// chain-DMA endpoints with hardware sequence numbers and ERDY (SEQ_AUTO/ERDY_AUTO) and per-endpoint halt. The
// init/PHY/LINK/EP0 register sequences follow the WCH EVT USBSS device demo. Transfers ride multi-packet chains,
// OUT ones up to the endpoint companion's bMaxBurst. Buffers may live anywhere in the shared SRAM (all DMA-reachable).
//
// No SOF at SuperSpeed: the only ITP interrupt is host mode's (RB_UIE_ITP/RB_UIF_ITP, RM 27.2.1.1/27.2.1.2), so
// dcd_sof_enable() is a no-op.
//
// With the USB2 fallback this dcd owns both controllers and hands rhport 0 to USBHS v2 (wch_usbhs_v2_*) when
// SuperSpeed training keeps failing (LINK DISABLE/INACTIVE count, TIM12 backstop).

#include "tusb_option.h"

#if CFG_TUD_ENABLED && defined(TUP_USBIP_WCH_SS2) && CFG_TUD_WCH_USBIP_USB30

#if !CFG_TUD_SPEED_SUPER
  #error "wch_ss2 needs CFG_TUD_SPEED_SUPER (a nonzero CFG_TUD_MAX_SPEED turns its default off)"
#endif

#include "device/dcd.h"
#include "device/usbd_pvt.h" // usbd_spin_lock()
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  #include "portable/wch/usbhs_v2/dcd_wch_usbhs_v2.h"
#endif
#include "wch_ss2_reg.h"

#define EP_MAX          TUP_DCD_ENDPOINT_MAX
#define EP0_MAX_SIZE    TUSB_EPSIZE_CTRL_SS

typedef struct {
  uint8_t *buffer;
  uint16_t total_len;
  uint16_t queued_len;
  uint16_t armed_len; // bytes in the IN chain armed last (rewind unit for clear-halt)
  uint16_t max_size;
  uint8_t  max_burst; // packets per OUT chain
  bool     valid;
} xfer_ctl_t;

#define XFER_CTL_BASE(_ep, _dir) (&xfer_status[_ep][_dir])
static xfer_ctl_t xfer_status[EP_MAX][2];

TU_ATTR_ALIGNED(16) static uint8_t ep0_buffer[EP0_MAX_SIZE];

// The RX chain has no receive-length limit: an armed packet writes up to max_size bytes at UEP_RX_DMA, so a user
// buffer shorter than one packet (MSC's 31-byte CBW at 1024-byte MPS) receives through here.
TU_ATTR_ALIGNED(16) static uint8_t rx_bounce[EP_MAX - 1][1024];
// EP0 has no SEQ_AUTO (RM 27.2.2.5/27.2.2.6: the field only auto-clears on SETUP), so software owns the sequence
// numbers. They count over the whole data stage, which usbd hands down in max-packet chunks, so they cannot live in
// the per-chunk xfer state. volatile: armed from both the ISR and task context.
static volatile uint8_t ep0_tx_seq; // EP0 IN sequence number [4:0]
static volatile uint8_t ep0_rx_seq; // EP0 OUT next expected sequence number [4:0]
// volatile: written by dcd_set_address() in task context, read by the ISR at the status stage
static volatile uint8_t pending_addr;
static volatile bool    pending_addr_valid;

static uint8_t retrain_fail;
static volatile bool backoff_armed;
static void link_backoff_arm(void);

// the low-power PHY config is applied (restored on RECOVERY)
static volatile bool link_low_power;

// only a U3 exit is a USB resume; a U1/U2 exit is not
static volatile bool link_suspended;

// a DISABLE/INACTIVE after Port Config is a disconnect; before it, a retrain attempt
static volatile bool link_established;

// UDIF_STATUS fired before usbd queued the status ZLP: the late queue then completes without touching the
// hardware, since a stale EP0 arm would break the next control transfer.
static volatile bool ep0_status_done;

// a zero-length EP0 IN is then the data stage's terminating ZLP, not the status stage
static volatile bool ep0_data_in;

// Bumped by every SETUP and bus reset; while it differs from the tag usbd serves, EP0 arms and stalls belong to a
// superseded request and are dropped. uint8_t wrap accepted.
static volatile uint8_t setup_rcv_tagid;
static uint8_t setup_served_tagid;

// Bumped by every hot/warm reset, and its value when usbd began serving the current request: a status completion
// queued ahead of a reset must not undo the reset's U1/U2 clear. A later SETUP leaves it alone. uint8_t wrap accepted.
static volatile uint8_t link_reset_tagid;
static uint8_t served_reset_tagid;

// Also true for a SETUP latched but not yet serviced (RB_UDIF_SETUP, RW1Z, RM 27.2.1.2): an EP0 IN arm would
// overwrite it in ep0_buffer. Caller excludes the USB ISR.
static bool ep0_superseded(void) {
  return (setup_served_tagid != setup_rcv_tagid) || ((USBSSD->USB_STATUS & USBSS_UDIF_SETUP) != 0);
}

// Unlike the vendor stack, UDIF_SETUP is not held until the response is armed: the controller NRDYs the host's
// data/status requests while EP0 is unarmed and announces the late arm itself.

//--------------------------------------------------------------------+
// Runtime USB2 fallback state
//--------------------------------------------------------------------+
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
enum { FB_USB3_TRAINING, FB_USB3_UP, FB_USB2_ACTIVE };
// volatile: written from the LINK/TIM12 ISR, read by every dcd_* entry point; -flto may otherwise hoist the load
// into tud_task()'s loop
static volatile uint8_t fb_state;
static volatile uint8_t fb_fail_count;
#define FB_FAIL_LIMIT 3

#define USB2_FORWARD(_call)     do { if (fb_state == FB_USB2_ACTIVE) { _call; return; } } while (0)
#define USB2_FORWARD_RET(_call) do { if (fb_state == FB_USB2_ACTIVE) { return _call; } } while (0)

static bool usbss_device_init(bool enable);
static void fallback_timer_start(bool enable);

// TIM12 and the LINK ISR both hand the port to USB2: mask them before choosing a controller by fb_state
static void fallback_irq_mask(void) {
  NVIC_DisableIRQ(TIM12_IRQn);
  NVIC_DisableIRQ(USBSS_IRQn);
  NVIC_DisableIRQ(USBSS_LINK_IRQn);
}

// USBSS torn down or never clocked: USB2 runs off the USBHS PLL (RM Figure 3-2), not the USBSS PLL
static bool usb2_takeover(uint8_t rhport) {
  RCC_UTMIcmd(ENABLE); // usbss_device_init(false) turned the UTMI clock off; the BSP set up the rest
  fb_state = FB_USB2_ACTIVE;
  const tusb_rhport_init_t usb2_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_HIGH};
  TU_ASSERT(wch_usbhs_v2_init(rhport, &usb2_init));
  wch_usbhs_v2_int_enable(rhport);
  return true;
}

// Stop TIM12 first: once FB_USB2_ACTIVE, dcd_int_handler never clears the TIM12 flag, so a running timer would storm
static void fallback_to_usb2(uint8_t rhport) {
  fallback_timer_start(false);
  usbss_device_init(false);
  (void)usb2_takeover(rhport);
}
#else
#define USB2_FORWARD(_call)
#define USB2_FORWARD_RET(_call)
#endif

//--------------------------------------------------------------------+
// PHY / clock / link bring-up (WCH EVT USBSS demo sequence)
//--------------------------------------------------------------------+

static bool usbss_rcc_init(bool enable) {
  if (enable) {
    RCC->CTLR |= (uint32_t)RCC_USBSS_PLLON;
    // bounded: a PLL that never locks (e.g. bad HSE) must not hang the core
    uint32_t timeout = 1000000;
    while (((RCC->CTLR & (uint32_t)RCC_USBSS_PLLRDY) != (uint32_t)RCC_USBSS_PLLRDY) && --timeout) {}
    if (timeout == 0) {
      RCC->CTLR &= ~(uint32_t)RCC_USBSS_PLLON; // RM 3.3.4: no USBSS_PLL clock reaches the block before PLLRDY
      return false;
    }
    RCC_HBPeriphClockCmd(RCC_HBPeriph_USBSS, ENABLE);
    RCC_PIPECmd(ENABLE);
    RCC_UTMIcmd(ENABLE);
  } else {
    RCC_HBPeriphClockCmd(RCC_HBPeriph_USBSS, DISABLE);
    RCC_UTMIcmd(DISABLE);
    RCC_PIPECmd(DISABLE);
    RCC->CTLR &= ~(uint32_t)RCC_USBSS_PLLON;
  }
  return true;
}

static void usbss_phy_cfg(uint8_t addr, uint16_t data) {
  USBSS_PHY_CFG_CR = (1u << 23) | ((uint32_t)addr << 16) | data;
  USBSS_PHY_CFG_DAT = 0x01;
  (void)USBSS_PHY_CFG_DAT; // read-back strobe; the returned value is not used
}

static void usbss_cfg_mod(void) {
  usbss_phy_cfg(0x03, 0x7C12);
  usbss_phy_cfg(0x0D, 0x79AA);
  usbss_phy_cfg(0x15, 0x4430);
  usbss_phy_cfg(0x13, 0x0010);
  USBSS_PHY_MISC_REG = 0xB0054000;
}

static void ep_chain_init(void) {
  // RM 27.2.1.1 RB_USB_CLR_ALL, pulsed after HOT/WARM_RESET: otherwise a latched UDIF_SETUP survives the reset and
  // replays the stale ep0_buffer. Restore the snapshot, not a read-back: the bit also resets USB_CONTROL itself.
  const uint32_t usb_control = USBSSD->USB_CONTROL;
  USBSSD->USB_CONTROL = usb_control | USBSS_USB_CLR_ALL;
  USBSSD->USB_CONTROL = usb_control & ~(uint32_t)USBSS_USB_CLR_ALL;

  USBSSD->UEP0_TX_CTRL = 0;
  USBSSD->UEP0_RX_CTRL = 0;
  USBSSD->UEP0_TX_DMA = (uint32_t)(uintptr_t)ep0_buffer;
  USBSSD->UEP0_RX_DMA = (uint32_t)(uintptr_t)ep0_buffer;
}

// USBSS clocks gated (dcd_disconnect/dcd_deinit). dcd_int_enable() honours it: usbd re-enables the interrupt on
// every tud_task() (OS-NONE queue lock), and the aliased TIM12 vector would then read clock-gated USBSSD registers.
static volatile bool usbss_clocks_off;

static bool usbss_device_init(bool enable) {
  if (enable) {
    TU_LOG2("usbss: rcc/pll init\r\n");
    if (!usbss_rcc_init(true)) {
      usbss_clocks_off = true; // every USBSSD access is gated on this
      TU_LOG1("usbss: pll lock timeout\r\n");
      return false;
    }
    usbss_clocks_off = false;
    TU_LOG2("usbss: pll locked\r\n");

    // both TX DEEMPH bits, as the WCH EVT init literal
    USBSSD->LINK_CFG = LINK_RX_EQ_EN | LINK_TX_DEEMPH_MASK | LINK_PHY_RESET;
    USBSSD->LINK_CTRL = LINK_P2_MODE | LINK_GO_DISABLED;
    USBSSD->LINK_CFG = LINK_RX_EQ_EN | LINK_TX_DEEMPH_MASK | LINK_LTSSM_MODE | LINK_TOUT_MODE;
    // an upstream port in U1 sends Ping.LFPS (USB 3.2 7.5.7.1), without it the host port enters Rx.Detect in 300 ms
    USBSSD->LINK_CFG |= LINK_U1_PING_EN;
    USBSSD->LINK_LPM_CR |= LINK_LPM_EN;
    USBSSD->LINK_CFG |= LINK_RX_TERM_EN;
    USBSSD->LINK_INT_CTRL = LINK_IE_TX_LMP | LINK_IE_RX_LMP | LINK_IE_RX_LMP_TOUT | LINK_IE_STATE_CHG |
                            LINK_IE_WARM_RST | LINK_IE_TERM_PRES;
    USBSSD->LINK_CTRL = LINK_P2_MODE;
    USBSSD->LINK_U1_WKUP_TMR = 120;
    USBSSD->LINK_U1_WKUP_FILTER = 50;
    USBSSD->LINK_U2_WKUP_FILTER = 0;
    USBSSD->LINK_U3_WKUP_FILTER = 0;

    USBSSD->USB_CONTROL |= USBSS_FORCE_RST;
    USBSSD->USB_STATUS = USBSS_UIF_TRANSFER;
    USBSSD->USB_CONTROL = USBSS_DEVICE_CTRL_INIT;

    usbss_cfg_mod();

    USBSSD->UEP_TX_EN = 0;
    USBSSD->UEP_RX_EN = 0;
    ep_chain_init();

    NVIC_EnableIRQ(USBSS_IRQn);
    NVIC_EnableIRQ(USBSS_LINK_IRQn);
    TU_LOG2("usbss: init done LINK_STATUS=%08lx LINK_CFG=%08lx\r\n",
            (unsigned long)USBSSD->LINK_STATUS, (unsigned long)USBSSD->LINK_CFG);
  } else {
    usbss_clocks_off = true; // before the teardown starts, not after
    NVIC_DisableIRQ(USBSS_LINK_IRQn);
    NVIC_DisableIRQ(USBSS_IRQn);
    USBSSD->USB_CONTROL = USBSS_FORCE_RST;
    USBSSD->LINK_CFG |= LINK_PHY_RESET | U3_LINK_RESET;
    for (volatile int i = 0; i < 2000; i++) {}
    USBSSD->USB_CONTROL &= ~USBSS_FORCE_RST;
    USBSSD->LINK_CFG &= ~(LINK_PHY_RESET | U3_LINK_RESET);
    usbss_rcc_init(false);
  }
  return true;
}

// A bus reset flushes armed chains, whose completions would otherwise reach usbd after it wiped the ep->driver map,
// and a later clear-halt would re-arm a previous session's buffer. Only the flags: a class may re-arm right after,
// and a wiped max_size divides by zero in arm_in_chain.
static void xfer_invalidate_all(void) {
  for (uint8_t ep = 0; ep < EP_MAX; ep++) {
    xfer_status[ep][TUSB_DIR_OUT].valid = false;
    xfer_status[ep][TUSB_DIR_IN].valid = false;
  }
}

// re-init the endpoint engine after a warm/hot reset (keeps the link up)
static void usbss_reset_init(void) {
  USBSSD->USB_CONTROL |= USBSS_FORCE_RST;
  USBSSD->USB_STATUS = USBSS_UIF_TRANSFER;
  USBSSD->USB_CONTROL = USBSS_DEVICE_CTRL_INIT;
  ep_chain_init();
  setup_rcv_tagid++; // a reset supersedes any control transfer usbd is still on
  link_reset_tagid++;
  ep0_status_done = false;
  ep0_tx_seq = 0; // a bus reset resets the EP0 packet sequences
  ep0_rx_seq = 0;
  // USB 3.2 Table 9-10: a hot/warm reset clears U1/U2 Enable, so deny link low-power again
  USBSSD->LINK_CFG &= ~(LINK_U1_ALLOW | LINK_U2_ALLOW);
  xfer_invalidate_all();
}

//--------------------------------------------------------------------+
// LINK layer (LTSSM), state-change driven as in the demo
//--------------------------------------------------------------------+

static void handle_link_irq(uint8_t rhport) {
  uint32_t link_int = USBSSD->LINK_INT_FLAG;
  uint32_t link_state = USBSSD->LINK_STATUS & LINK_STATE_MASK;

  // no logging here: the LMP exchange after U0 has a ~us deadline that a blocking UART print breaks

  if (link_int & LINK_IF_STATE_CHG) {
    USBSSD->LINK_INT_FLAG = LINK_IF_STATE_CHG;

    switch (link_state) {
      case LINK_STATE_DISABLE:
        if (retrain_fail < 0xFF) {
          retrain_fail++;
        }
        if (retrain_fail >= 3) {
          link_backoff_arm(); // hold DISABLED; the timer releases GO_DISABLED in ~20 ms
        } else {
          USBSSD->LINK_CTRL &= ~LINK_GO_DISABLED;
        }
        TU_ATTR_FALLTHROUGH; // DISABLE and INACTIVE both count as a failed training attempt
      case LINK_STATE_INACTIVE:
        if (link_established) {
          link_established = false;
          link_suspended = false; // no stale RESUME after an unplug
          link_low_power = false;
          dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, true);
        }
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
        if (fb_state == FB_USB3_TRAINING && ++fb_fail_count >= FB_FAIL_LIMIT) {
          fallback_to_usb2(rhport); // host has no SuperSpeed port
        }
#endif
        break;

      case LINK_STATE_HOTRST:
        usbss_reset_init();
        link_suspended = false;
        link_low_power = false;
        dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, true);
        USBSSD->LINK_CTRL &= ~LINK_HOT_RESET;
        break;

      case LINK_STATE_U3:
        link_suspended = true;
        dcd_event_bus_signal(rhport, DCD_EVENT_SUSPEND, true);
        TU_ATTR_FALLTHROUGH;
      case LINK_STATE_U1:
      case LINK_STATE_U2:
        // vendor demo's low-power PHY reconfig: without it the link cannot exit its first U1/U2/U3 and the device
        // drops off the bus
        link_low_power = true;
        usbss_phy_cfg(0x12, 0x67C8 & (uint16_t)~(1u << 9));
        break;

      case LINK_STATE_RECOVERY:
        if (link_low_power) {
          link_low_power = false;
          // ~100 us settle before restoring the PHY (vendor: Delay_Us(100))
          for (volatile uint32_t i = 0; i < 2500; i++) {}
          usbss_phy_cfg(0x12, 0x67C8);
        }
        if (link_suspended) {
          link_suspended = false;
          dcd_event_bus_signal(rhport, DCD_EVENT_RESUME, true);
        }
        break;

      case LINK_STATE_U0:
      case LINK_STATE_POLLING:
      case LINK_STATE_RXDET:
      default:
        break;
    }
  } else if (link_int & LINK_IF_TERM_PRES) {
    USBSSD->LINK_INT_FLAG = LINK_IF_TERM_PRES;
  } else if (link_int & LINK_IF_RX_LMP_TOUT) {
    USBSSD->LINK_INT_FLAG = LINK_IF_RX_LMP_TOUT;
    USBSSD->LINK_CTRL |= LINK_GO_DISABLED;
    USBSSD->LINK_CTRL |= LINK_GO_RX_DET;
  } else if (link_int & LINK_IF_TX_LMP) {
    USBSSD->LINK_INT_FLAG = LINK_IF_TX_LMP;
    USBSSD->LINK_LMP_TX_DATA0 = LMP_LINK_SPEED | LMP_PORT_CAP | LMP_HP;
    USBSSD->LINK_LMP_TX_DATA1 = LMP_UP_STREAM | LMP_NUM_HP_BUF;
    USBSSD->LINK_LMP_TX_DATA2 = 0;
  } else if (link_int & LINK_IF_RX_LMP) {
    USBSSD->LINK_INT_FLAG = LINK_IF_RX_LMP;
    uint32_t rx0 = USBSSD->LINK_LMP_RX_DATA0;
    if ((rx0 & LMP_SUBTYPE_MASK) == LMP_PORT_CFG) {
      // Port Config Response completes SuperSpeed training
      USBSSD->LINK_LMP_TX_DATA0 = LMP_LINK_SPEED | LMP_PORT_CFG_RES | LMP_HP;
      USBSSD->LINK_LMP_TX_DATA1 = 0;
      USBSSD->LINK_LMP_TX_DATA2 = 0;
      USBSSD->LINK_LMP_PORT_CAP |= LINK_LMP_TX_CAP_VLD;
      retrain_fail = 0;
      link_established = true;
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
      fallback_timer_start(false);
      fb_state = FB_USB3_UP;
      fb_fail_count = 0;
#endif
      setup_rcv_tagid++; // a reset supersedes any control transfer usbd is still on
      xfer_invalidate_all(); // a retrain after unplug or dcd_connect() has no hot reset to do it
      dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, true);
    } else if ((rx0 & LMP_SUBTYPE_MASK) == LMP_U2_INACT_TOUT) {
      USBSSD->LINK_U2_INACT_TIMER = (rx0 >> 9) & 0xFF;
    }
  } else if (link_int & LINK_IF_WARM_RST) {
    USBSSD->LINK_INT_FLAG = LINK_IF_WARM_RST;
    if (USBSSD->LINK_STATUS & LINK_RX_WARM_RST) {
      usbss_reset_init();
      link_suspended = false;
      link_low_power = false;
      USBSSD->LINK_CTRL |= LINK_GO_DISABLED;
      __NOP(); __NOP(); __NOP(); __NOP();
      USBSSD->LINK_CTRL &= ~LINK_GO_DISABLED;
      dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, true);
    }
  }
}

//--------------------------------------------------------------------+
// EP0 control
//--------------------------------------------------------------------+

static void ep0_arm_in(uint16_t len) {
  USBSSD->UEP0_TX_CTRL = 0; // a set ACT flag write-locks the register
  // One store, not the vendor's write-then-OR-in-ERDY, which races the ISR (task and ISR both arm); ERDY in the same
  // store still latches DPH/len first (hardware-checked).
  USBSSD->UEP0_TX_CTRL = USBSS_EP0_TX_DPH | len | ((uint32_t)ep0_tx_seq << 16) | USBSS_EP0_TX_ERDY;
  ep0_tx_seq = (uint8_t)((ep0_tx_seq + 1u) & 0x1Fu);
}

static void ep0_arm_out(void) {
  // A set RB_UIF_EP0_RX_ACT (bit31) write-locks the register, so clear first. The clear also zeroes RB_EP0_RX_SEQ,
  // and an arm expecting the wrong sequence gets no response from the engine at all (host transaction error).
  USBSSD->UEP0_RX_CTRL = 0;
  USBSSD->UEP0_RX_CTRL = USBSS_EP0_RX_ERDY | USBSS_EP0_RX_ACK | ((uint32_t)ep0_rx_seq << 16);
}

// Status stage done: latch a pending SET_ADDRESS, then park both EP0 registers - their ACT completion flags (bit 31)
// write-lock all later arms.
static void ep0_status_finish(void) {
  if (pending_addr_valid) {
    USBSSD->USB_CONTROL = (USBSSD->USB_CONTROL & 0x00FFFFFF) | ((uint32_t)pending_addr << 24);
    pending_addr_valid = false;
  }
  USBSSD->UEP0_TX_CTRL = 0;
  USBSSD->UEP0_RX_CTRL = 0;
}

static void handle_setup(uint8_t rhport) {
  TU_LOG2("SU: %02x %02x %02x%02x %02x%02x %02x%02x\r\n", ep0_buffer[0], ep0_buffer[1], ep0_buffer[3],
          ep0_buffer[2], ep0_buffer[5], ep0_buffer[4], ep0_buffer[7], ep0_buffer[6]);
  ep0_tx_seq = 0;
  ep0_rx_seq = 0;
  pending_addr_valid = false;
  ep0_status_done = false;
  xfer_status[0][TUSB_DIR_IN].valid = false;
  xfer_status[0][TUSB_DIR_OUT].valid = false;
  const tusb_control_request_t *setup = (const tusb_control_request_t *)(uintptr_t)ep0_buffer;
  ep0_data_in = (setup->bmRequestType_bit.direction == TUSB_DIR_IN) && (setup->wLength != 0);
  setup_rcv_tagid++;
  dcd_event_setup_received_tagid(rhport, ep0_buffer, setup_rcv_tagid, true);
}

static void handle_ep0_in(uint8_t rhport) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(0, TUSB_DIR_IN);
  if (!xfer->valid || (xfer->total_len == 0 && !ep0_data_in)) {
    // UDIF_STATUS completes a status IN, but its DP still sets RB_UIF_EP0_TX_ACT, which keeps UIF_TRANSFER (the OR
    // of the endpoint flags) re-entering this ISR: park the endpoint
    USBSSD->UEP0_TX_CTRL = 0;
    return;
  }
  uint16_t remaining = xfer->total_len - xfer->queued_len;
  if (remaining == 0) {
    xfer->valid = false;
    USBSSD->UEP0_TX_CTRL = 0;
    // Ready the status OUT here, before usbd sees the completion (the vendor's "ready status step"): RX idles at NRDY
    // and a status DP NRDYed with no ERDY to revive it times the control transfer out.
    ep0_arm_out();
    dcd_event_xfer_complete(rhport, 0x80, xfer->queued_len, XFER_RESULT_SUCCESS, true);
    return;
  }
  uint16_t len = TU_MIN(remaining, (uint16_t)EP0_MAX_SIZE);
  memcpy(ep0_buffer, &xfer->buffer[xfer->queued_len], len);
  xfer->queued_len += len;
  ep0_arm_in(len);
}

static void handle_ep0_out(uint8_t rhport) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(0, TUSB_DIR_OUT);
  if (!xfer->valid) {
    // control-IN status ZLP (pre-armed in handle_ep0_in) before usbd queued it: the late queue completes at once
    if ((USBSSD->UEP0_RX_CTRL & USBSS_EP0_RX_LEN_MASK) == 0) {
      USBSSD->UEP0_RX_CTRL = 0;
      ep0_status_done = true;
    }
    return;
  }
  uint16_t rx_len = USBSSD->UEP0_RX_CTRL & USBSS_EP0_RX_LEN_MASK;
  ep0_rx_seq = (uint8_t)((ep0_rx_seq + 1u) & 0x1Fu);
  uint16_t remaining = xfer->total_len - xfer->queued_len;
  uint16_t len = TU_MIN(rx_len, remaining);
  memcpy(&xfer->buffer[xfer->queued_len], ep0_buffer, len);
  xfer->queued_len += len;

  if (xfer->queued_len >= xfer->total_len || len < EP0_MAX_SIZE) {
    xfer->valid = false;
    USBSSD->UEP0_RX_CTRL = 0; // clear RX_ACT so it cannot write-lock the next arm
    dcd_event_xfer_complete(rhport, 0x00, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  } else {
    ep0_arm_out();
  }
}

//--------------------------------------------------------------------+
// Data endpoints - multi-packet chains
//--------------------------------------------------------------------+

// as the vendor demos; EXP_NUMP is 8-bit, but 16 is what silicon has proven
#define TX_CHAIN_MAX_PKTS 16

// Endpoint-wide reset (RB_EP_TX_CLR, all state but UEP_CFG), then the ERDY window. TX window = chain depth (the
// vendor keeps the 0x10 reset): a 1-packet window costs an ERDY TP per DP, which two streaming IN endpoints overrun.
static void ep_tx_reset(volatile USBSS_EP_TX_TypeDef *tx) {
  tx->UEP_TX_CR = (uint8_t)(USBSS_EP_TX_CLR | USBSS_EP_TX_CHAIN_CLR);
  tx->UEP_TX_CR = TX_CHAIN_MAX_PKTS;
}

static void ep_rx_reset(volatile USBSS_EP_RX_TypeDef *rx) {
  rx->UEP_RX_CR = (uint8_t)(USBSS_EP_RX_CLR | USBSS_EP_RX_CHAIN_CLR);
  rx->UEP_RX_CR = 1; // arm_out_chain() sets the endpoint's own window
}

static void arm_in_chain(uint8_t ep_num, xfer_ctl_t *xfer) {
  const uint16_t remaining = xfer->total_len - xfer->queued_len;
  volatile USBSS_EP_TX_TypeDef *tx = usbss_ep_tx(ep_num);

  // DMA_OFS is the full-packet stride, CHAIN_LEN the last packet's length, EXP_NUMP the packet count (the arming
  // latch). A multi-packet transfer rides one chain so the burst closes at the chain boundary: with 1-DP chains the
  // burst stayed open across re-arms and a DP from another IN endpoint emitted into it came out corrupt (host
  // EPROTO). No CHAIN_ST.EOB_LPF latch and no software SEQ: written before EXP_NUMP it is discarded, after it races
  // the departing DP.
  uint16_t npkt;
  uint16_t last_len;
  if (remaining == 0) {
    npkt = 1; // ZLP
    last_len = 0;
  } else {
    npkt = (uint16_t)TU_DIV_CEIL(remaining, xfer->max_size);
    if (npkt > TX_CHAIN_MAX_PKTS) {
      npkt = TX_CHAIN_MAX_PKTS;
      last_len = xfer->max_size;
    } else {
      last_len = (uint16_t)(remaining - (uint16_t)(npkt - 1) * xfer->max_size);
    }
  }
  // integer arithmetic: a ZLP may come with a NULL buffer (MTP), and NULL + offset is undefined
  tx->UEP_TX_DMA = (uint32_t)((uintptr_t)xfer->buffer + xfer->queued_len);
  tx->UEP_TX_DMA_OFS = xfer->max_size;
  tx->UEP_TX_CHAIN_LEN = last_len;
  // publish progress before arming: the completion ISR can run right after the EXP_NUMP write
  xfer->armed_len = (uint16_t)((uint16_t)(npkt - 1) * xfer->max_size + last_len);
  xfer->queued_len += xfer->armed_len;
  __asm__ volatile("" ::: "memory"); // keep those stores ahead of the arming write
  tx->UEP_TX_CHAIN_EXP_NUMP = (uint8_t)npkt; // arms the chain (latches the staged configuration)
  tx->UEP_TX_ST = USBSS_EP_TX_FC_ST; // clear a latched NRDY so ERDY_AUTO announces this arm
}

// DPs the in-flight chain has sent. The per-chain registers otherwise show the slot being configured (CUR_CFG) and
// read NUMP 0 mid-chain: FORCE_RET with RET_SEL = CUR_USE returns the running chain's (RM 27.2.3.5, 27.2.3.9).
static uint8_t tx_chain_sent_pkts(volatile USBSS_EP_TX_TypeDef *tx) {
  const uint8_t cur_use = (uint8_t)((tx->UEP_TX_CHAIN_CR & USBSS_EP_TX_CUR_USE) >> 6);
  tx->UEP_TX_CHAIN_CR = (uint8_t)(USBSS_EP_TX_FORCE_RET | cur_use);
  const uint8_t sent = tx->UEP_TX_CHAIN_NUMP;
  tx->UEP_TX_CHAIN_CR = 0;
  return sent;
}

// DPs the armed chain has taken, last_len the last one's length. A finished chain (CHAIN_IF pending) reads as in
// handle_ep_out(); a running one, all its DPs full, only through FORCE_RET, as in tx_chain_sent_pkts().
static uint8_t rx_chain_received_pkts(volatile USBSS_EP_RX_TypeDef *rx, uint16_t max_size, uint16_t *last_len) {
  if (rx->UEP_RX_ST & USBSS_EP_RX_INT_FLAG) {
    *last_len = rx->UEP_RX_CHAIN_LEN;
    return rx->UEP_RX_CHAIN_NUMP;
  }
  const uint8_t cur_use = (uint8_t)((rx->UEP_RX_CHAIN_CR & USBSS_EP_RX_CUR_USE) >> 6);
  rx->UEP_RX_CHAIN_CR = (uint8_t)(USBSS_EP_RX_FORCE_RET | cur_use);
  const uint8_t received = rx->UEP_RX_CHAIN_NUMP;
  rx->UEP_RX_CHAIN_CR = 0;
  *last_len = max_size;
  return received;
}

static void arm_out_chain(uint8_t ep_num, xfer_ctl_t *xfer) {
  volatile USBSS_EP_RX_TypeDef *rx = usbss_ep_rx(ep_num);
  const uint16_t remaining = xfer->total_len - xfer->queued_len;
  const bool bounce = remaining < xfer->max_size; // see rx_bounce
  // whole packets only: the chain writes max_size bytes for each one, the tail goes through the bounce buffer
  const uint8_t npkt = bounce ? 1 : (uint8_t)TU_MIN(remaining / xfer->max_size, xfer->max_burst);
  // the ERDY sent for this arm must not announce more packets than the chain takes
  rx->UEP_RX_CR = (uint8_t)((rx->UEP_RX_CR & USBSS_EP_RX_HALT) | npkt);
  rx->UEP_RX_DMA = bounce ? (uint32_t)(uintptr_t)rx_bounce[ep_num - 1]
                          : (uint32_t)(uintptr_t)&xfer->buffer[xfer->queued_len];
  rx->UEP_RX_DMA_OFS = xfer->max_size;
  __asm__ volatile("" ::: "memory"); // keep the xfer_ctl stores ahead of the arming write, as in arm_in_chain
  rx->UEP_RX_CHAIN_MAX_NUMP = npkt; // arms the chain (latches the staged DMA/OFS into a chain slot)
  // A host request while nothing was armed got NRDY and latched FC_ST, and ERDY_AUTO does not announce the new arm
  // while it is set: the endpoint deadlocks until the host gives up. Write-1-to-clear.
  rx->UEP_RX_ST = USBSS_EP_RX_FC_ST;
}

static void handle_ep_in(uint8_t rhport, uint8_t ep_num) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_IN);
  volatile USBSS_EP_TX_TypeDef *tx = usbss_ep_tx(ep_num);
  // pure store: CHAIN_IF is WO, and |= would re-assert stale RW bits such as EOB_LPF
  tx->UEP_TX_CHAIN_ST = USBSS_EP_TX_CHAIN_IF;

  if (!xfer->valid) {
    return;
  }
  if (xfer->queued_len >= xfer->total_len) {
    xfer->valid = false;
    dcd_event_xfer_complete(rhport, ep_num | TUSB_DIR_IN_MASK, xfer->queued_len, XFER_RESULT_SUCCESS, true);
  } else {
    arm_in_chain(ep_num, xfer);
  }
}

// Credits npkt received packets, the last of last_len bytes, then completes the transfer or arms its rest. A chain can
// end early on a full packet (PP = 0, RM 27.2.4.6).
static void advance_out(uint8_t rhport, uint8_t ep_num, uint8_t npkt, uint16_t last_len, bool in_isr) {
  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_OUT);
  const uint16_t remaining = xfer->total_len - xfer->queued_len;
  const uint32_t rx_len = (npkt ? npkt - 1u : 0u) * xfer->max_size + last_len;
  const uint16_t len = (uint16_t)TU_MIN(rx_len, remaining);
  if (remaining < xfer->max_size) { // arm_out_chain's bounce test, on the same queued_len
    memcpy(&xfer->buffer[xfer->queued_len], rx_bounce[ep_num - 1], len);
  }
  xfer->queued_len += len;

  if (xfer->queued_len >= xfer->total_len || last_len < xfer->max_size) {
    xfer->valid = false;
    dcd_event_xfer_complete(rhport, ep_num, xfer->queued_len, XFER_RESULT_SUCCESS, in_isr);
  } else {
    arm_out_chain(ep_num, xfer);
  }
}

static void handle_ep_out(uint8_t rhport, uint8_t ep_num) {
  volatile USBSS_EP_RX_TypeDef *rx = usbss_ep_rx(ep_num);
  const uint8_t npkt = rx->UEP_RX_CHAIN_NUMP;
  const uint16_t last_len = rx->UEP_RX_CHAIN_LEN;
  rx->UEP_RX_CHAIN_ST = USBSS_EP_RX_CHAIN_IF; // pure store, as in handle_ep_in

  if (XFER_CTL_BASE(ep_num, TUSB_DIR_OUT)->valid) {
    advance_out(rhport, ep_num, npkt, last_len, true);
  }
}

//--------------------------------------------------------------------+
// USB (transfer) interrupt dispatch
//--------------------------------------------------------------------+

static void handle_usb_irq(uint8_t rhport) {
  uint32_t status = USBSSD->USB_STATUS;

  if ((status & USBSS_UDIF_SETUP) && !(status & USBSS_UDIF_STATUS)) {
    USBSSD->USB_STATUS = USBSS_UDIF_SETUP;
    handle_setup(rhport);
  } else if (status & USBSS_UDIF_STATUS) {
    TU_LOG2("ST\r\n");
    USBSSD->USB_STATUS = USBSS_UDIF_STATUS;
    ep0_status_finish();
    // the status ZLP raises no UIF_TRANSFER: complete the queued status transfer here, or flag it for a late queue
    bool completed = false;
    for (uint8_t dir = 0; dir < 2; dir++) {
      xfer_ctl_t *x = &xfer_status[0][dir];
      if (x->valid && x->total_len == 0) {
        x->valid = false;
        completed = true;
        dcd_event_xfer_complete(rhport, (dir == TUSB_DIR_IN) ? 0x80 : 0x00, 0, XFER_RESULT_SUCCESS, true);
      }
    }
    if (!completed) {
      ep0_status_done = true;
    }
  } else if (status & USBSS_UIF_TRANSFER) {
    uint8_t ep_num = USBSS_STATUS_EP_NUM(status);
    bool is_in = USBSS_STATUS_EP_IN(status);
    if (ep_num == 0) {
      if (is_in) { handle_ep0_in(rhport); } else { handle_ep0_out(rhport); }
    } else if (is_in) {
      handle_ep_in(rhport, ep_num);
    } else {
      handle_ep_out(rhport, ep_num);
    }
  }
}

//--------------------------------------------------------------------+
// TIM12 retrain-backoff / fallback backstop timer
//--------------------------------------------------------------------+
// TIM12's bus clock is off out of reset (RM 3.4.8 RCC_HB2PCENR.TIM12EN = 0) until tim12_program(): every other TIM12
// access is gated on this, or the shared IRQ path touches an unclocked peripheral on every USBSS/LINK interrupt.
static volatile bool tim12_clocked;

static void tim12_program(uint16_t ticks_100us) {
  RCC_HB2PeriphClockCmd(RCC_HB2Periph_TIM12, ENABLE);
  tim12_clocked = true;
  RCC_ClocksTypeDef clk;
  RCC_GetClocksFreq(&clk);
  TIM12->CTLR1 &= (uint16_t)~TIM_CEN;
  TIM12->DMAINTENR &= (uint16_t)~TIM_IT_Update;
  TIM12->PSC = (uint16_t)(clk.HCLK_Frequency / 10000 - 1); // 10 kHz tick
  // full-width accesses for TIM12's 32-bit counter and reload (RM Table 15-10)
  TIM12->ATRLR_32 = (uint32_t)ticks_100us - 1u;
  TIM12->CNT_32 = 0;
  TIM12->SWEVGR = TIM_UG; // PSC is buffered until an update event (RM 15.2.4)
  TIM12->INTFR = 0;
  TIM12->DMAINTENR |= TIM_IT_Update;
  TIM12->CTLR1 |= TIM_CEN;
  NVIC_EnableIRQ(TIM12_IRQn);
}

static void tim12_stop(void) {
  NVIC_DisableIRQ(TIM12_IRQn);
  if (!tim12_clocked) {
    return;
  }
  TIM12->CTLR1 &= (uint16_t)~TIM_CEN;
  TIM12->DMAINTENR &= (uint16_t)~TIM_IT_Update;
}

// Hold the link DISABLED ~20 ms after repeated training failures: an LTSSM looping DISABLE->RxDetect->Polling at
// hardware speed against an unresponsive far end storms interrupts and starves the SDI debug interface.
static void link_backoff_arm(void) {
  backoff_armed = true;
  tim12_program(200); // 20 ms
}

#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
static void fallback_timer_start(bool enable) {
  if (enable) {
    tim12_program(5000); // 0.5 s
  } else {
    tim12_stop();
  }
}
#endif

static void handle_timer_irq(uint8_t rhport) {
  (void)rhport;
  if (!tim12_clocked || !(TIM12->INTFR & TIM_IT_Update)) {
    return;
  }
  TIM12->INTFR = (uint16_t)~TIM_IT_Update;
  if (backoff_armed) {
    backoff_armed = false;
    USBSSD->LINK_CTRL &= ~LINK_GO_DISABLED; // LTSSM re-enters RxDetect
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
    fallback_timer_start(fb_state == FB_USB3_TRAINING); // restore the fallback cadence
#else
    tim12_stop();
#endif
    return;
  }
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  if (fb_state == FB_USB3_TRAINING && ++fb_fail_count >= FB_FAIL_LIMIT) {
    fallback_to_usb2(rhport);
  }
#endif
}

//--------------------------------------------------------------------+
// dcd API
//--------------------------------------------------------------------+

// a latch left from a link torn down by dcd_disconnect would report a spurious unplug/resume or early backoff
static void link_state_reset(void) {
  retrain_fail = 0;
  link_low_power = false;
  link_suspended = false;
  link_established = false;
}

// Mask the vectors before the teardown: the aliased TIM12 IRQ would otherwise read clock-gated USBSSD registers,
// and a LINK event or timer expiry mid-teardown would bring USB2 up on a port being shut down.
static void usbss_stop(uint8_t rhport) {
  dcd_int_disable(rhport);
  if (usbss_clocks_off) {
    return; // already stopped (tud_deinit() runs dcd_disconnect() then dcd_deinit()): USBSSD is clock-gated
  }
  // ep0_superseded() then short-circuits before reading the clock-gated USB_STATUS
  setup_rcv_tagid++;
  backoff_armed = false;
  tim12_stop();
  usbss_device_init(false); // the dropped RX terminations are what the host sees as a disconnect
}

static bool usbss_start(uint8_t rhport) {
  (void)rhport;
  link_state_reset();
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  fb_state = FB_USB3_TRAINING;
  fb_fail_count = 0;
#endif
  if (!usbss_device_init(true)) {
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
    return usb2_takeover(rhport); // the unready USBSS block stays untouched
#else
    return false;
#endif
  }
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  fallback_timer_start(true);
#endif
  return true;
}

bool dcd_init(uint8_t rhport, const tusb_rhport_init_t *rh_init) {
  (void)rhport;
  (void)rh_init;
  TU_LOG2("dcd_init: wch ss2\r\n");
  memset(&xfer_status, 0, sizeof(xfer_status));
  ep0_tx_seq = 0;
  ep0_rx_seq = 0;
  pending_addr_valid = false;
  ep0_status_done = false;
  ep0_data_in = false;
  backoff_armed = false;
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  TU_ASSERT(wch_usbhs_v2_deinit(rhport)); // quiesce a USB2 controller a prior fallback may have left up
#endif
  TU_ASSERT(usbss_start(rhport));
  return true;
}

bool dcd_deinit(uint8_t rhport) {
  (void)rhport;
  USB2_FORWARD_RET(wch_usbhs_v2_deinit(rhport));
  usbss_stop(rhport);
  return true;
}

void dcd_int_handler(uint8_t rhport) {
  USB2_FORWARD(wch_usbhs_v2_int_handler(rhport));
  handle_timer_irq(rhport);
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  if (fb_state == FB_USB2_ACTIVE) {
    return; // fell back to USB2: the USBSS clocks are gated
  }
#endif
  if (USBSSD->LINK_INT_FLAG & USBSSD->LINK_INT_CTRL) {
    handle_link_irq(rhport);
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
    if (fb_state == FB_USB2_ACTIVE) {
      return;
    }
#endif
  }
  if (USBSSD->USB_STATUS & (USBSS_UIF_TRANSFER | USBSS_UDIF_SETUP | USBSS_UDIF_STATUS)) {
    handle_usb_irq(rhport);
  }
}

void dcd_int_enable(uint8_t rhport) {
  USB2_FORWARD(wch_usbhs_v2_int_enable(rhport));
  (void)rhport;
  if (usbss_clocks_off) {
    return; // dcd_connect() re-enables them
  }
  NVIC_EnableIRQ(USBSS_IRQn);
  NVIC_EnableIRQ(USBSS_LINK_IRQn);
  NVIC_EnableIRQ(TIM12_IRQn);
}

void dcd_int_disable(uint8_t rhport) {
  USB2_FORWARD(wch_usbhs_v2_int_disable(rhport));
  (void)rhport;
  NVIC_DisableIRQ(USBSS_IRQn);
  NVIC_DisableIRQ(USBSS_LINK_IRQn);
  NVIC_DisableIRQ(TIM12_IRQn);
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  // TIM12 or the LINK ISR may have handed the port to USB2 between the test above and the masks
  if (fb_state == FB_USB2_ACTIVE) {
    wch_usbhs_v2_int_disable(rhport);
  }
#endif
}

void dcd_set_address(uint8_t rhport, uint8_t dev_addr) {
  (void)dev_addr;
  USB2_FORWARD(wch_usbhs_v2_set_address(rhport, dev_addr));
  // applied at the status stage (USBSS_UDIF_STATUS)
  usbd_spin_lock(false);
  if (!ep0_superseded()) {
    pending_addr = dev_addr;
    pending_addr_valid = true;
    dcd_edpt_xfer(rhport, 0x80, NULL, 0, false); // ZLP status
  }
  usbd_spin_unlock(false);
}

void dcd_remote_wakeup(uint8_t rhport) {
  USB2_FORWARD(wch_usbhs_v2_remote_wakeup(rhport));
  (void)rhport;
  USBSSD->LINK_CTRL |= LINK_TX_UX_EXIT; // best effort U-state exit
}

void dcd_disconnect(uint8_t rhport) {
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  // a takeover after the state test would have usbss_stop() cut the USB2 controller's interrupt and UTMI clock
  fallback_irq_mask();
#endif
  USB2_FORWARD(wch_usbhs_v2_disconnect(rhport));
  usbss_stop(rhport);
}

void dcd_connect(uint8_t rhport) {
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
  // a takeover after the state test would have usbss_start() re-init USB3 under USB2
  fallback_irq_mask();
#endif
  USB2_FORWARD(wch_usbhs_v2_connect(rhport));
  (void)rhport;
  if (!usbss_clocks_off) {
#ifdef TUP_USBIP_WCH_USBHS_V2_FALLBACK
    dcd_int_enable(rhport); // undo the mask above
#endif
    return; // already connected: re-running the init would drop and retrain a live link
  }
  TU_ASSERT(usbss_start(rhport), );
}

void dcd_sof_enable(uint8_t rhport, bool en) {
  USB2_FORWARD(wch_usbhs_v2_sof_enable(rhport, en));
  (void)rhport;
  (void)en; // no device-mode ITP interrupt
}

bool dcd_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid) {
  USB2_FORWARD_RET(wch_usbhs_v2_edpt0_setup_begin(rhport, setup_tagid));
  (void)rhport;
  setup_served_tagid = setup_tagid;
  // before the superseded test: a reset landing between the two supersedes this request anyway
  served_reset_tagid = link_reset_tagid;
  return !ep0_superseded();
}

// At the status stage, i.e. only for requests usbd accepted. The LTSSM answers LGO_U1/LGO_U2 with LXU (deny) unless
// the matching ALLOW bit is set (RM 27.2.6.2, reset 0), so track the host's U1/U2 enable here.
static void ep0_status_apply(const tusb_control_request_t *request) {
  // not bmRequestType == 0: with wLength 0 the direction bit is ignored (USB 3.2 9.3.1)
  if (request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_DEVICE ||
      request->bmRequestType_bit.type != TUSB_REQ_TYPE_STANDARD) {
    return;
  }
  if (request->bRequest == TUSB_REQ_SET_ISOCH_DELAY) {
    // the engine times iso DPs off LINK_ISO_DLY (RM 27.2.6.11: ns units, lower 3 bits ignored, reset 40 ns)
    USBSSD->LINK_ISO_DLY = request->wValue;
  } else if (request->bRequest == TUSB_REQ_SET_FEATURE || request->bRequest == TUSB_REQ_CLEAR_FEATURE) {
    uint32_t allow = 0;
    if (request->wValue == TUSB_REQ_FEATURE_U1_ENABLE) {
      allow = LINK_U1_ALLOW;
    } else if (request->wValue == TUSB_REQ_FEATURE_U2_ENABLE) {
      allow = LINK_U2_ALLOW;
    }
    if (allow) {
      if (request->bRequest == TUSB_REQ_SET_FEATURE) {
        USBSSD->LINK_CFG |= allow;
      } else {
        USBSSD->LINK_CFG &= ~allow;
      }
    }
  }
}

void dcd_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request) {
  USB2_FORWARD(wch_usbhs_v2_edpt0_status_complete(rhport, request));
  (void)rhport;
  // the lock also keeps usbss_reset_init()'s LINK_CFG RMW out of ep0_status_apply()'s
  usbd_spin_lock(false);
  if (link_reset_tagid == served_reset_tagid) {
    ep0_status_apply(request);
  }
  usbd_spin_unlock(false);
}

// Packets per burst. usbd accepts 1024-byte bulk only at SuperSpeed, where it has checked the endpoint companion
static uint8_t edpt_max_burst(const tusb_desc_endpoint_t *desc_edpt) {
  if (desc_edpt->bmAttributes.xfer != TUSB_XFER_BULK || tu_edpt_packet_size(desc_edpt) != TUSB_EPSIZE_BULK_SS) {
    return 1;
  }
  const uint8_t max_burst = ((const tusb_desc_ss_ep_companion_t *)tu_desc_next(desc_edpt))->bMaxBurst;
  return (uint8_t)TU_MIN(max_burst + 1u, (unsigned)CFG_TUD_WCH_USB30_MAX_BURST);
}

bool dcd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_edpt) {
  USB2_FORWARD_RET(wch_usbhs_v2_edpt_open(rhport, desc_edpt));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(desc_edpt->bEndpointAddress);
  const tusb_dir_t dir = tu_edpt_dir(desc_edpt->bEndpointAddress);
  TU_ASSERT(ep_num < EP_MAX);
  if (ep_num == 0) {
    return true;
  }

  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, dir);
  xfer->max_size = tu_edpt_packet_size(desc_edpt);
  xfer->valid = false; // a stale completion may have made the class re-arm after the bus reset dropped every transfer
  TU_ASSERT(xfer->max_size <= 1024); // rx_bounce rows are 1024 B (SS caps wMaxPacketSize at 1024)
  const bool is_iso = (desc_edpt->bmAttributes.xfer == TUSB_XFER_ISOCHRONOUS);

  if (dir == TUSB_DIR_IN) {
    volatile USBSS_EP_TX_TypeDef *tx = usbss_ep_tx(ep_num);
    // EOB_MODE=1 (RM 27.2.3.1 bit3): the RM text reads inverted; on silicon the reset default (0) puts no EOB/LPF on
    // a short DP, leaving only a CHAIN_ST.EOB_LPF latch that races the departing DP. With 1 hardware tags it.
    // Not for iso: with 1 the host fails every full-size DP of a wMaxPacketSize below 1024 (Linux EOVERFLOW, #4693).
    tx->UEP_TX_CFG = USBSS_EP_TX_CHAIN_AUTO | USBSS_EP_TX_ERDY_AUTO | USBSS_EP_TX_SEQ_AUTO |
                     (is_iso ? USBSS_EP_TX_ISO_MODE : USBSS_EP_TX_EOB_MODE);
    ep_tx_reset(tx);
    USBSSD->UEP_TX_EN |= (uint16_t)(1u << ep_num);
  } else {
    volatile USBSS_EP_RX_TypeDef *rx = usbss_ep_rx(ep_num);
    xfer->max_burst = edpt_max_burst(desc_edpt);
    rx->UEP_RX_CFG = USBSS_EP_RX_CHAIN_AUTO | USBSS_EP_RX_ERDY_AUTO | USBSS_EP_RX_SEQ_AUTO |
                     (is_iso ? USBSS_EP_RX_ISO_MODE : 0);
    ep_rx_reset(rx);
    USBSSD->UEP_RX_EN |= (uint16_t)(1u << ep_num);
  }
  return true;
}

void dcd_edpt_close(uint8_t rhport, uint8_t ep_addr) {
  USB2_FORWARD(wch_usbhs_v2_edpt_close(rhport, ep_addr));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);
  if (ep_num == 0) {
    return; // EP0 has no bank: usbss_ep_tx(0)/usbss_ep_rx(0) would index before EP1's
  }
  if (dir == TUSB_DIR_IN) {
    usbss_ep_tx(ep_num)->UEP_TX_CR = (uint8_t)(USBSS_EP_TX_CLR | USBSS_EP_TX_CHAIN_CLR);
    USBSSD->UEP_TX_EN &= (uint16_t)~(1u << ep_num);
  } else {
    usbss_ep_rx(ep_num)->UEP_RX_CR = (uint8_t)(USBSS_EP_RX_CLR | USBSS_EP_RX_CHAIN_CLR);
    USBSSD->UEP_RX_EN &= (uint16_t)~(1u << ep_num);
  }
  XFER_CTL_BASE(ep_num, dir)->valid = false;
}

void dcd_edpt_close_all(uint8_t rhport) {
  USB2_FORWARD(wch_usbhs_v2_edpt_close_all(rhport));
  (void)rhport;
  for (uint8_t ep = 1; ep < EP_MAX; ep++) {
    usbss_ep_tx(ep)->UEP_TX_CR = (uint8_t)(USBSS_EP_TX_CLR | USBSS_EP_TX_CHAIN_CLR);
    usbss_ep_rx(ep)->UEP_RX_CR = (uint8_t)(USBSS_EP_RX_CLR | USBSS_EP_RX_CHAIN_CLR);
    xfer_status[ep][0].valid = false;
    xfer_status[ep][1].valid = false;
  }
  USBSSD->UEP_TX_EN = 0;
  USBSSD->UEP_RX_EN = 0;
}

bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  USB2_FORWARD_RET(wch_usbhs_v2_edpt_xfer(rhport, ep_addr, buffer, total_bytes, is_isr));
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);

  xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, dir);
  if (ep_num == 0) {
    // the SETUP ISR must not land between the check and the arm; a superseded stage is dropped, not refused: the
    // newer SETUP resets EP0 in usbd
    usbd_spin_lock(is_isr);
    if (ep0_superseded()) {
      usbd_spin_unlock(is_isr);
      return true;
    }
  }
  xfer->buffer = buffer;
  xfer->total_len = total_bytes;
  xfer->queued_len = 0;
  xfer->valid = true;

  if (ep_num == 0) {
    TU_LOG2("X0: %c%u\r\n", dir == TUSB_DIR_IN ? 'I' : 'O', total_bytes);
    if (total_bytes == 0 && dir == TUSB_DIR_IN && ep0_data_in) {
      // terminating ZLP of a control-IN data stage, completed by its UIF_TRANSFER in handle_ep0_in
      ep0_arm_in(0);
    } else if (total_bytes == 0) {
      // status ZLP, either direction (see ep0_status_done)
      if (ep0_status_done) {
        ep0_status_done = false;
        ep0_status_finish(); // a SET_ADDRESS whose status stage already ran is latched here
        xfer->valid = false;
        dcd_event_xfer_complete(rhport, ep_addr, 0, XFER_RESULT_SUCCESS, is_isr);
      } else if (dir == TUSB_DIR_IN) {
        // control-OUT/no-data status, completed by UDIF_STATUS
        ep0_arm_in(0);
        ep0_arm_out();
      } else {
        // control-IN status: pre-armed in handle_ep0_in, and the controller accepts the ZLP with no completion
        // interrupt (neither UDIF_STATUS nor UIF_TRANSFER), so complete it now
        xfer->valid = false;
        dcd_event_xfer_complete(rhport, ep_addr, 0, XFER_RESULT_SUCCESS, is_isr);
      }
    } else if (dir == TUSB_DIR_IN) {
      handle_ep0_in(rhport);
    } else {
      ep0_arm_out(); // control-OUT data stage
    }
    // synchronous completions above are posted under the lock: a SETUP queued ahead would take them
    usbd_spin_unlock(is_isr);
  } else if (dir == TUSB_DIR_IN) {
    arm_in_chain(ep_num, xfer);
  } else {
    arm_out_chain(ep_num, xfer);
  }
  return true;
}

void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  USB2_FORWARD(wch_usbhs_v2_edpt_stall(rhport, ep_addr));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);
  if (ep_num == 0) {
    // a stall for an abandoned control transfer must not stall the newer one
    usbd_spin_lock(false);
    if (!ep0_superseded()) {
      USBSSD->UEP0_TX_CTRL = 0; // clear the ACT write-locks first
      USBSSD->UEP0_RX_CTRL = 0;
      USBSSD->UEP0_TX_CTRL = USBSS_EP0_TX_STALL;
      USBSSD->UEP0_RX_CTRL = USBSS_EP0_RX_ERDY | USBSS_EP0_RX_STALL;
    }
    usbd_spin_unlock(false);
    return;
  }
  // a halt cancels the transfer (dcd.h): left valid, clear_stall would re-arm a buffer the class has reused
  XFER_CTL_BASE(ep_num, dir)->valid = false;
  if (dir == TUSB_DIR_IN) {
    volatile USBSS_EP_TX_TypeDef *tx = usbss_ep_tx(ep_num);
    // Clear only the armed chain, never RB_EP_TX_CLR (endpoint-wide reset, RM 27.2.3.2): a TX_CLR'd endpoint stops
    // emitting a valid STALL TP and the host sees transaction errors instead. Keep ERDY_NUMP across both writes.
    tx->UEP_TX_CR = (uint8_t)(USBSS_EP_TX_CHAIN_CLR | TX_CHAIN_MAX_PKTS);
    tx->UEP_TX_CR = (uint8_t)(USBSS_EP_TX_HALT | TX_CHAIN_MAX_PKTS);
  } else {
    volatile USBSS_EP_RX_TypeDef *rx = usbss_ep_rx(ep_num);
    // as TX: never RB_EP_RX_CLR (endpoint-wide reset, RM 27.2.3.5), or OUT DPs get transaction errors, not STALL
    rx->UEP_RX_CR = (uint8_t)(USBSS_EP_RX_CHAIN_CLR | 1);
    rx->UEP_RX_CR = (uint8_t)(USBSS_EP_RX_HALT | 1);
    // An OUT NRDYed while nothing was armed (FC_ST) waits for an ERDY that HALT alone never sends, so the host never
    // sees the STALL. The RM documents ERDY_REQ for non-ERDY_AUTO mode only: requesting it here is an observed
    // workaround. Pure store: FC_ST is RW1Z.
    if (rx->UEP_RX_ST & USBSS_EP_RX_FC_ST) {
      rx->UEP_RX_ST = USBSS_EP_RX_ERDY_REQ;
    }
  }
}

void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  USB2_FORWARD(wch_usbhs_v2_edpt_clear_stall(rhport, ep_addr));
  (void)rhport;
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const tusb_dir_t dir = tu_edpt_dir(ep_addr);
  if (ep_num == 0) {
    return;
  }
  if (dir == TUSB_DIR_IN) {
    volatile USBSS_EP_TX_TypeDef *tx = usbss_ep_tx(ep_num);
    xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_IN);
    // the completion ISR re-arms (new armed_len and chain): keep it out until the re-arm below
    usbd_spin_lock(false);
    const uint8_t sent_pkts = tx_chain_sent_pkts(tx);
    ep_tx_reset(tx);
    if (xfer->valid) {
      // queued_len counts armed bytes and TX_CLR discarded the chain in flight: rewind by its unsent DPs only. A
      // clear on a non-halted endpoint (sequence reset, USB 3.2 9.4.5) must neither replay sent DPs nor skip the rest.
      const uint16_t chain_pkts = xfer->armed_len ? (uint16_t)TU_DIV_CEIL(xfer->armed_len, xfer->max_size) : 1;
      if (sent_pkts < chain_pkts) {
        xfer->queued_len -= (uint16_t)(xfer->armed_len - sent_pkts * xfer->max_size);
        arm_in_chain(ep_num, xfer);
      } else if (xfer->queued_len < xfer->total_len) {
        arm_in_chain(ep_num, xfer); // chain done, its CHAIN_IF dropped by TX_CLR
      } else {
        xfer->valid = false;
        dcd_event_xfer_complete(rhport, ep_addr, xfer->queued_len, XFER_RESULT_SUCCESS, false);
      }
    }
    usbd_spin_unlock(false);
  } else {
    volatile USBSS_EP_RX_TypeDef *rx = usbss_ep_rx(ep_num);
    xfer_ctl_t *xfer = XFER_CTL_BASE(ep_num, TUSB_DIR_OUT);
    // the completion ISR re-arms too: keep it out until the re-arm below
    usbd_spin_lock(false);
    // the reset drops the chain in flight, or its pending CHAIN_IF: keep the packets it already took
    uint16_t last_len;
    const uint8_t npkt = rx_chain_received_pkts(rx, xfer->max_size, &last_len);
    ep_rx_reset(rx);
    if (xfer->valid) {
      if (npkt > 0) {
        advance_out(rhport, ep_num, npkt, last_len, false);
      } else {
        arm_out_chain(ep_num, xfer);
      }
    }
    usbd_spin_unlock(false);
  }
}

#endif
