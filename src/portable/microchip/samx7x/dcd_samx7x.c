/*
 * SPDX-FileCopyrightText: Copyright (c) 2018, Ha Thach (tinyusb.org)
 * SPDX-FileCopyrightText: Copyright (c) 2021, HiFiPhile (Zixun LI)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUD_ENABLED && CFG_TUSB_MCU == OPT_MCU_SAMX7X

  #include "device/dcd.h"
  #include "sam.h"
  #include "samx7x_common.h"
  //--------------------------------------------------------------------+
  // MACRO TYPEDEF CONSTANT ENUM DECLARATION
  //--------------------------------------------------------------------+

  // Dual bank can improve performance, but need 2 times bigger packet buffer
  // As SAM7x has only 4KB packet buffer, use with caution !
  // Enable in FS mode as packets are smaller
  #ifndef USE_DUAL_BANK
    #if TUD_OPT_HIGH_SPEED
      #define USE_DUAL_BANK 0
    #else
      #define USE_DUAL_BANK 1
    #endif
  #endif

  #define EP_GET_FIFO_PTR(ep, scale)                                                            \
    (((TU_XSTRCAT(TU_STRCAT(uint, scale), _t)(*)[0x8000 / ((scale) / 8)]) FIFO_RAM_ADDR)[(ep)])

// Transfer control context
typedef struct {
  uint8_t   *buffer;
  uint16_t   total_len;
  uint16_t   queued_len;
  uint16_t   max_packet_size;
  uint8_t    interval;
  bool       zlp_pending;
  tu_fifo_t *fifo;
} xfer_ctl_t;

static tusb_speed_t get_speed(void);
static void         dcd_transmit_packet(xfer_ctl_t *xfer, uint8_t ep_ix);

static xfer_ctl_t xfer_status[EP_MAX];
static bool       dma_cancelled[EP_MAX]; // the channel can still be active from a cancelled transfer
static bool       toggle_lost[EP_MAX];   // an abort left the data toggle in doubt: no transfer until it is reset

static const tusb_desc_endpoint_t ep0_desc = {
  .bEndpointAddress = 0x00,
  .wMaxPacketSize   = CFG_TUD_ENDPOINT0_SIZE,
};

  #if CFG_TUD_MEM_DCACHE_ENABLE
bool dcd_dcache_clean(const void *addr, uint32_t data_size) {
  TU_VERIFY(addr && data_size);
  return samx7x_dcache_clean(addr, data_size);
}

bool dcd_dcache_invalidate(const void *addr, uint32_t data_size) {
  TU_VERIFY(addr && data_size);
  return samx7x_dcache_invalidate(addr, data_size);
}

bool dcd_dcache_clean_invalidate(const void *addr, uint32_t data_size) {
  TU_VERIFY(addr && data_size);
  return samx7x_dcache_clean_invalidate(addr, data_size);
}
  #endif
//------------------------------------------------------------------
// Device API
//------------------------------------------------------------------

// Initialize controller to device mode
bool dcd_init(uint8_t rhport, const tusb_rhport_init_t *rh_init) {
  (void)rh_init;
  dcd_connect(rhport);
  return true;
}

// Enable device interrupt
void dcd_int_enable(uint8_t rhport) {
  (void)rhport;
  NVIC_EnableIRQ((IRQn_Type)ID_USBHS);
}

// Disable device interrupt
void dcd_int_disable(uint8_t rhport) {
  (void)rhport;
  NVIC_DisableIRQ((IRQn_Type)ID_USBHS);
}

// Receive Set Address request, mcu port must also include status IN response
void dcd_set_address(uint8_t rhport, uint8_t dev_addr) {
  (void)dev_addr;
  // DCD can only set address after status for this request is complete
  // do it at dcd_edpt0_status_complete()

  // Response with zlp status
  dcd_edpt_xfer(rhport, tu_edpt_addr(0, TUSB_DIR_IN), NULL, 0, false);
}

// Wake up host
void dcd_remote_wakeup(uint8_t rhport) {
  (void)rhport;
  USB_REG->DEVCTRL |= DEVCTRL_RMWKUP;
}

// Connect by enabling internal pull-up resistor on D+/D-
void dcd_connect(uint8_t rhport) {
  const uint32_t ie = NVIC_GetEnableIRQ((IRQn_Type)ID_USBHS);
  dcd_int_disable(rhport);
  // Enable the USB controller in device mode
  USB_REG->CTRL = CTRL_UIMOD | CTRL_USBE;
  while (!(USB_REG->SR & SR_CLKUSABLE))
    ;
  #if TUD_OPT_HIGH_SPEED
  USB_REG->DEVCTRL &= ~DEVCTRL_SPDCONF;
  #else
  USB_REG->DEVCTRL |= DEVCTRL_SPDCONF_LOW_POWER;
  #endif
  // Enable the End Of Reset, Suspend & Wakeup interrupts
  USB_REG->DEVIER = (DEVIER_EORSTES | DEVIER_SUSPES | DEVIER_WAKEUPES);
  // Clear the End Of Reset, SOF & Wakeup interrupts
  USB_REG->DEVICR = (DEVICR_EORSTC | DEVICR_SOFC | DEVICR_WAKEUPC);
  // Manually set the Suspend Interrupt
  USB_REG->DEVIFR |= DEVIFR_SUSPS;
  // Ack the Wakeup Interrupt
  USB_REG->DEVICR = DEVICR_WAKEUPC;
  // Attach the device
  USB_REG->DEVCTRL &= ~DEVCTRL_DETACH;
  // Freeze USB clock
  USB_REG->CTRL |= CTRL_FRZCLK;
  if (ie) {
    dcd_int_enable(rhport);
  }
}

// Disconnect by disabling internal pull-up resistor on D+/D-
void dcd_disconnect(uint8_t rhport) {
  // Nothing to do if the USB controller is already disabled, its clock never becomes usable in that state
  if (!(USB_REG->CTRL & CTRL_USBE)) {
    return;
  }
  const uint32_t ie = NVIC_GetEnableIRQ((IRQn_Type)ID_USBHS);
  dcd_int_disable(rhport);
  // Disable all endpoints
  USB_REG->DEVEPT &= ~(0x3FF << DEVEPT_EPEN0_Pos);
  // Unfreeze USB clock
  USB_REG->CTRL &= ~CTRL_FRZCLK;
  while (!(USB_REG->SR & SR_CLKUSABLE))
    ;
  // Clear all the pending interrupts
  USB_REG->DEVICR = DEVICR_Msk;
  // Disable all interrupts
  USB_REG->DEVIDR = DEVIDR_Msk;
  // Detach the device
  USB_REG->DEVCTRL |= DEVCTRL_DETACH;
  // Disable the device address
  USB_REG->DEVCTRL &= ~(DEVCTRL_ADDEN | DEVCTRL_UADD);
  // Disable the USB controller, the datasheet requires this after a detach in high-speed mode
  USB_REG->CTRL &= ~CTRL_USBE;
  if (ie) {
    dcd_int_enable(rhport);
  }
}

void dcd_sof_enable(uint8_t rhport, bool en) {
  (void)rhport;
  if (en) {
    USB_REG->DEVIER = DEVIER_SOFES;
  } else {
    USB_REG->DEVIDR = DEVIDR_SOFEC;
  }
}

static tusb_speed_t get_speed(void) {
  switch (USB_REG->SR & SR_SPEED) {
    case SR_SPEED_FULL_SPEED:
    default:
      return TUSB_SPEED_FULL;
    case SR_SPEED_HIGH_SPEED:
      return TUSB_SPEED_HIGH;
    case SR_SPEED_LOW_SPEED:
      return TUSB_SPEED_LOW;
  }
}

static void edpt_reset(uint8_t epnum) {
  USB_REG->DEVEPT |= 1 << (DEVEPT_EPRST0_Pos + epnum);
  USB_REG->DEVEPT &= ~(1 << (DEVEPT_EPRST0_Pos + epnum));
}

static void dcd_ep_handler(uint8_t ep_ix) {
  uint32_t int_status = USB_REG->DEVEPTISR[ep_ix];
  int_status &= USB_REG->DEVEPTIMR[ep_ix];

  uint16_t    count = (USB_REG->DEVEPTISR[ep_ix] & DEVEPTISR_BYCT) >> DEVEPTISR_BYCT_Pos;
  xfer_ctl_t *xfer  = &xfer_status[ep_ix];

  if (ep_ix == 0U) {
    static uint8_t ctrl_dir;

    if (int_status & DEVEPTISR_CTRL_RXSTPI) {
      ctrl_dir = (USB_REG->DEVEPTISR[0] & DEVEPTISR_CTRL_CTRLDIR) >> DEVEPTISR_CTRL_CTRLDIR_Pos;
      // Setup packet should always be 8 bytes. If not, ignore it, and try again.
      if (count == 8) {
        uint8_t *ptr = EP_GET_FIFO_PTR(0, 8);
        dcd_event_setup_received(0, ptr, true);
      }
      // Ack and disable SETUP interrupt
      USB_REG->DEVEPTICR[0] = DEVEPTICR_CTRL_RXSTPIC;
      USB_REG->DEVEPTIDR[0] = DEVEPTIDR_CTRL_RXSTPEC;
    }
    if (int_status & DEVEPTISR_RXOUTI) {
      uint8_t *ptr = EP_GET_FIFO_PTR(0, 8);

      if (count && xfer->total_len) {
        uint16_t remain = xfer->total_len - xfer->queued_len;
        if (count > remain) {
          count = remain;
        }
        if (xfer->buffer) {
          memcpy(xfer->buffer + xfer->queued_len, ptr, count);
        }
#if CFG_TUD_EDPT_XFER_FIFO
        else {
          tu_hwfifo_read_to_fifo(ptr, xfer->fifo, count, NULL);
        }
#endif
        xfer->queued_len = (uint16_t)(xfer->queued_len + count);
      }
      // Acknowledge the interrupt
      USB_REG->DEVEPTICR[0] = DEVEPTICR_RXOUTIC;
      if ((count < xfer->max_packet_size) || (xfer->queued_len == xfer->total_len)) {
        // RX COMPLETE
        dcd_event_xfer_complete(0, 0, xfer->queued_len, XFER_RESULT_SUCCESS, true);
        // Disable the interrupt
        USB_REG->DEVEPTIDR[0] = DEVEPTIDR_RXOUTEC;
        // Re-enable SETUP interrupt
        if (ctrl_dir == 1) {
          USB_REG->DEVEPTIER[0] = DEVEPTIER_CTRL_RXSTPES;
        }
      }
    }
    if (int_status & DEVEPTISR_TXINI) {
      // Disable the interrupt
      USB_REG->DEVEPTIDR[0] = DEVEPTIDR_TXINEC;
      if ((xfer->total_len != xfer->queued_len)) {
        // TX not complete
        dcd_transmit_packet(xfer, 0);
      } else {
        // TX complete
        dcd_event_xfer_complete(0, 0x80 + 0, xfer->total_len, XFER_RESULT_SUCCESS, true);
        // Re-enable SETUP interrupt
        if (ctrl_dir == 0) {
          USB_REG->DEVEPTIER[0] = DEVEPTIER_CTRL_RXSTPES;
        }
      }
    }
  } else {
    if (int_status & DEVEPTISR_RXOUTI) {
      if (count && xfer->total_len) {
        uint16_t remain = xfer->total_len - xfer->queued_len;
        if (count > remain) {
          count = remain;
        }
        uint8_t *ptr = EP_GET_FIFO_PTR(ep_ix, 8);
        if (xfer->buffer) {
          memcpy(xfer->buffer + xfer->queued_len, ptr, count);
        }
#if CFG_TUD_EDPT_XFER_FIFO
        else {
          tu_hwfifo_read_to_fifo(ptr, xfer->fifo, count, NULL);
        }
#endif
        xfer->queued_len = (uint16_t)(xfer->queued_len + count);
      }
      // Clear the FIFO control flag to receive more data.
      USB_REG->DEVEPTIDR[ep_ix] = DEVEPTIDR_FIFOCONC;
      // Acknowledge the interrupt
      USB_REG->DEVEPTICR[ep_ix] = DEVEPTICR_RXOUTIC;
      if ((count < xfer->max_packet_size) || (xfer->queued_len == xfer->total_len)) {
        // RX COMPLETE
        // Disable the interrupt before the event, which can arm the next transfer
        USB_REG->DEVEPTIDR[ep_ix] = DEVEPTIDR_RXOUTEC;
        // Though the host could still send, we don't know.
        dcd_event_xfer_complete(0, ep_ix, xfer->queued_len, XFER_RESULT_SUCCESS, true);
      }
    }
    if (int_status & DEVEPTISR_TXINI) {
      // Acknowledge the interrupt
      USB_REG->DEVEPTICR[ep_ix] = DEVEPTICR_TXINIC;
      if (xfer->zlp_pending) {
        // TXINI means the bank is free, so validating it now actually sends the ZLP
        xfer->zlp_pending         = false;
        USB_REG->DEVEPTIDR[ep_ix] = DEVEPTIDR_FIFOCONC;
      } else if ((xfer->total_len != xfer->queued_len)) {
        // TX not complete
        dcd_transmit_packet(xfer, ep_ix);
      } else {
        // TX complete
        // Disable the interrupt before the event, which can arm the next transfer
        USB_REG->DEVEPTIDR[ep_ix] = DEVEPTIDR_TXINEC;
        dcd_event_xfer_complete(0, 0x80 + ep_ix, xfer->total_len, XFER_RESULT_SUCCESS, true);
      }
    }
  }
}

static void dcd_dma_handler(uint8_t ep_ix) {
  uint32_t status = USB_REG->DEVDMA[ep_ix - 1].DEVDMASTATUS;
  if (status & DEVDMASTATUS_CHANN_ENB) {
    return; // Ignore EOT_STA interrupt
  }
  // Disable DMA interrupt
  USB_REG->DEVIDR = DEVIDR_DMA_1 << (ep_ix - 1);

  xfer_ctl_t *xfer  = &xfer_status[ep_ix];
  uint16_t    count = xfer->total_len - ((status & DEVDMASTATUS_BUFF_COUNT) >> DEVDMASTATUS_BUFF_COUNT_Pos);
  if (USB_REG->DEVEPTCFG[ep_ix] & DEVEPTCFG_EPDIR) {
    dcd_event_xfer_complete(0, 0x80 + ep_ix, count, XFER_RESULT_SUCCESS, true);
  } else {
    dcd_dcache_invalidate(xfer->buffer, count);
    dcd_event_xfer_complete(0, ep_ix, count, XFER_RESULT_SUCCESS, true);
  }
}

void dcd_int_handler(uint8_t rhport) {
  (void)rhport;
  uint32_t int_status = USB_REG->DEVISR;
  int_status &= USB_REG->DEVIMR;
  // End of reset interrupt
  if (int_status & DEVISR_EORST) {
    // Unfreeze USB clock
    USB_REG->CTRL &= ~CTRL_FRZCLK;
    while (!(USB_REG->SR & SR_CLKUSABLE))
      ;
    // Reset all endpoints
    for (int ep_ix = 1; ep_ix < EP_MAX; ep_ix++) {
      edpt_reset((uint8_t)ep_ix);
    }
    dcd_edpt_open(0, &ep0_desc);
    USB_REG->DEVICR = DEVICR_EORSTC;
    USB_REG->DEVICR = DEVICR_WAKEUPC;
    USB_REG->DEVICR = DEVICR_SUSPC;
    USB_REG->DEVIER = DEVIER_SUSPES;

    dcd_event_bus_reset(rhport, get_speed(), true);
  }
  // End of Wakeup interrupt
  if (int_status & DEVISR_WAKEUP) {
    USB_REG->CTRL &= ~CTRL_FRZCLK;
    while (!(USB_REG->SR & SR_CLKUSABLE))
      ;
    USB_REG->DEVICR = DEVICR_WAKEUPC;
    USB_REG->DEVIDR = DEVIDR_WAKEUPEC;
    USB_REG->DEVIER = DEVIER_SUSPES;

    dcd_event_bus_signal(0, DCD_EVENT_RESUME, true);
  }
  // Suspend interrupt
  if (int_status & DEVISR_SUSP) {
    // Unfreeze USB clock
    USB_REG->CTRL &= ~CTRL_FRZCLK;
    while (!(USB_REG->SR & SR_CLKUSABLE))
      ;
    USB_REG->DEVICR = DEVICR_SUSPC;
    USB_REG->DEVIDR = DEVIDR_SUSPEC;
    USB_REG->DEVIER = DEVIER_WAKEUPES;
    USB_REG->CTRL |= CTRL_FRZCLK;

    dcd_event_bus_signal(0, DCD_EVENT_SUSPEND, true);
  }
  if (int_status & DEVISR_SOF) {
    USB_REG->DEVICR = DEVICR_SOFC;

    dcd_event_bus_signal(0, DCD_EVENT_SOF, true);
  }
  // Endpoints interrupt
  for (int ep_ix = 0; ep_ix < EP_MAX; ep_ix++) {
    if (int_status & (DEVISR_PEP_0 << ep_ix)) {
      dcd_ep_handler(ep_ix);
    }
  }
  // Endpoints DMA interrupt
  for (int ep_ix = 0; ep_ix < EP_MAX; ep_ix++) {
    if (EP_DMA_SUPPORT(ep_ix)) {
      if (int_status & (DEVISR_DMA_1 << (ep_ix - 1))) {
        dcd_dma_handler(ep_ix);
      }
    }
  }
}

//--------------------------------------------------------------------+
// Endpoint API
//--------------------------------------------------------------------+
// Invoked when a control transfer's status stage is complete.
// May help DCD to prepare for next control transfer, this API is optional.
void dcd_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request) {
  (void)rhport;

  if (request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_DEVICE &&
      request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD && request->bRequest == TUSB_REQ_SET_ADDRESS) {
    const uint8_t dev_addr = (uint8_t)request->wValue;

    USB_REG->DEVCTRL |= dev_addr | DEVCTRL_ADDEN;
  }
}

// Configure endpoint's registers according to descriptor
bool dcd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *ep_desc) {
  (void)rhport;
  const uint8_t          epnum               = tu_edpt_number(ep_desc->bEndpointAddress);
  const uint8_t          dir                 = tu_edpt_dir(ep_desc->bEndpointAddress);
  const uint16_t         epMaxPktSize        = tu_edpt_packet_size(ep_desc);
  const tusb_xfer_type_t eptype              = (tusb_xfer_type_t)ep_desc->bmAttributes.xfer;
  uint8_t                fifoSize            = 0; // FIFO size
  uint16_t               defaultEndpointSize = 8; // Default size of Endpoint
  // Find upper 2 power number of epMaxPktSize
  if (epMaxPktSize) {
    while (defaultEndpointSize < epMaxPktSize) {
      fifoSize++;
      defaultEndpointSize <<= 1;
    }
  }
  xfer_status[epnum].max_packet_size = epMaxPktSize;

  edpt_reset(epnum);

  if (epnum == 0) {
    // Enable the control endpoint - Endpoint 0
    USB_REG->DEVEPT |= DEVEPT_EPEN0;
    // Configure the Endpoint 0 configuration register
    USB_REG->DEVEPTCFG[0] = ((fifoSize << DEVEPTCFG_EPSIZE_Pos) | (TUSB_XFER_CONTROL << DEVEPTCFG_EPTYPE_Pos) |
                             (DEVEPTCFG_EPBK_1_BANK << DEVEPTCFG_EPBK_Pos) | DEVEPTCFG_ALLOC);
    USB_REG->DEVEPTIER[0] = DEVEPTIER_RSTDTS;
    USB_REG->DEVEPTIDR[0] = DEVEPTIDR_CTRL_STALLRQC;
    if (DEVEPTISR_CFGOK == (USB_REG->DEVEPTISR[0] & DEVEPTISR_CFGOK)) {
      // Endpoint configuration is successful
      USB_REG->DEVEPTIER[0] = DEVEPTIER_CTRL_RXSTPES;
      // Enable Endpoint 0 Interrupts
      USB_REG->DEVIER = DEVIER_PEP_0;
      return true;
    } else {
      // Endpoint configuration is not successful
      return false;
    }
  } else {
    // Enable the endpoint
    USB_REG->DEVEPT |= ((0x01 << epnum) << DEVEPT_EPEN0_Pos);
    // Set up the maxpacket size, fifo start address fifosize
    // and enable the interrupt. CLear the data toggle.
    // AUTOSW is needed for DMA ack !
    USB_REG->DEVEPTCFG[epnum] =
      ((fifoSize << DEVEPTCFG_EPSIZE_Pos) | (eptype << DEVEPTCFG_EPTYPE_Pos) |
       (DEVEPTCFG_EPBK_1_BANK << DEVEPTCFG_EPBK_Pos) | DEVEPTCFG_AUTOSW | ((dir & 0x01) << DEVEPTCFG_EPDIR_Pos));
    if (eptype == TUSB_XFER_ISOCHRONOUS) {
      USB_REG->DEVEPTCFG[epnum] |= DEVEPTCFG_NBTRANS_1_TRANS;
    }
  #if USE_DUAL_BANK
    if (eptype == TUSB_XFER_ISOCHRONOUS || eptype == TUSB_XFER_BULK) {
      USB_REG->DEVEPTCFG[epnum] |= DEVEPTCFG_EPBK_2_BANK;
    }
  #endif
    USB_REG->DEVEPTCFG[epnum] |= DEVEPTCFG_ALLOC;
    USB_REG->DEVEPTIER[epnum] = DEVEPTIER_RSTDTS;
    USB_REG->DEVEPTIDR[epnum] = DEVEPTIDR_CTRL_STALLRQC;
    toggle_lost[epnum]        = false;
    if (DEVEPTISR_CFGOK == (USB_REG->DEVEPTISR[epnum] & DEVEPTISR_CFGOK)) {
      USB_REG->DEVIER = ((0x01 << epnum) << DEVIER_PEP_0_Pos);
      return true;
    } else {
      // Endpoint configuration is not successful
      return false;
    }
  }
}

void dcd_edpt_close_all(uint8_t rhport) {
  (void)rhport;
  // TODO implement dcd_edpt_close_all()
}

bool dcd_edpt_iso_alloc(uint8_t rhport, uint8_t ep_addr, uint16_t largest_packet_size) {
  (void)rhport;
  (void)ep_addr;
  (void)largest_packet_size;
  return false;
}

bool dcd_edpt_iso_activate(uint8_t rhport, const tusb_desc_endpoint_t *desc_ep) {
  (void)rhport;
  (void)desc_ep;
  return false;
}

static void dcd_transmit_packet(xfer_ctl_t *xfer, uint8_t ep_ix) {
  uint16_t len = (uint16_t)(xfer->total_len - xfer->queued_len);
  if (len) {
    if (len > xfer->max_packet_size) {
      len = xfer->max_packet_size;
    }
    uint8_t *ptr = EP_GET_FIFO_PTR(ep_ix, 8);
    if (xfer->buffer) {
      memcpy(ptr, xfer->buffer + xfer->queued_len, len);
    }
#if CFG_TUD_EDPT_XFER_FIFO
    else {
      tu_hwfifo_write_from_fifo(ptr, xfer->fifo, len, NULL);
    }
#endif
    __DSB();
    __ISB();
    xfer->queued_len = (uint16_t)(xfer->queued_len + len);
  }
  if (ep_ix == 0U) {
    // Control endpoint: clear the interrupt flag to send the data
    USB_REG->DEVEPTICR[0] = DEVEPTICR_TXINIC;
  } else {
    // Other endpoint types: clear the FIFO control flag to send the data
    USB_REG->DEVEPTIDR[ep_ix] = DEVEPTIDR_FIFOCONC;
  }
  USB_REG->DEVEPTIER[ep_ix] = DEVEPTIER_TXINES;
}

// Whether a transfer is armed: its interrupt is enabled until it has completed
static bool edpt_is_armed(uint8_t epnum) {
  return (USB_REG->DEVEPTIMR[epnum] & (DEVEPTIMR_RXOUTE | DEVEPTIMR_TXINE)) ||
         (EP_DMA_SUPPORT(epnum) && (USB_REG->DEVIMR & (DEVIMR_DMA_1 << (epnum - 1))));
}

// Leave the endpoint idle, with its data toggle kept: stop the DMA channel, kill the IN banks that are ready to be
// sent, then empty the FIFO and mask the interrupts by a reset (DS60001527 38.6.2.4 and figure 38-13).
// Return false if a bank could not be killed: the reset empties it too, but can cut a packet on the bus, which leaves
// the toggle in doubt. The endpoint then takes no transfer until a clear stall or an open resets the toggle.
bool dcd_edpt_abort_xfer(uint8_t rhport, uint8_t ep_addr) {
  const uint8_t  epnum = tu_edpt_number(ep_addr);
  const uint32_t ie    = NVIC_GetEnableIRQ((IRQn_Type)ID_USBHS);
  dcd_int_disable(rhport);

  // Registers are read-only while the clock is frozen in suspend
  const uint32_t frozen = USB_REG->CTRL & CTRL_FRZCLK;
  if (frozen) {
    USB_REG->CTRL &= ~CTRL_FRZCLK;
    while (!(USB_REG->SR & SR_CLKUSABLE))
      ;
  }

  if (EP_DMA_SUPPORT(epnum)) {
    if (USB_REG->DEVIMR & (DEVIMR_DMA_1 << (epnum - 1))) {
      USB_REG->DEVDMA[epnum - 1].DEVDMACONTROL = 0;
      while (USB_REG->DEVDMA[epnum - 1].DEVDMASTATUS & DEVDMASTATUS_CHANN_ENB)
        ;
      USB_REG->DEVIDR = DEVIDR_DMA_1 << (epnum - 1);
    }
    dma_cancelled[epnum] = true; // also after a completed buffer, which can leave the channel active
  }

  if (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
    // A kill is refused while the last bank is being sent: ask again until that packet is out. The manual gives no
    // bound, this one is chosen to outlast a full-speed packet.
    uint32_t spin = 10000;
    while ((USB_REG->DEVEPTIMR[epnum] & DEVEPTIMR_KILLBK) || (USB_REG->DEVEPTISR[epnum] & DEVEPTISR_NBUSYBK)) {
      if (--spin == 0) {
        toggle_lost[epnum] = true;
        break;
      }
      if (!(USB_REG->DEVEPTIMR[epnum] & DEVEPTIMR_KILLBK)) {
        USB_REG->DEVEPTIER[epnum] = DEVEPTIER_KILLBKS;
      }
    }
  }

  const uint32_t cfg = USB_REG->DEVEPTCFG[epnum];
  edpt_reset(epnum);
  // 38.6.2.4 does not list AUTOSW and NBTRANS among the fields that survive the reset
  if (USB_REG->DEVEPTCFG[epnum] != cfg) {
    USB_REG->DEVEPTCFG[epnum] = cfg;
  }

  USB_REG->CTRL |= frozen;
  if (ie) {
    dcd_int_enable(rhport);
  }
  return !toggle_lost[epnum];
}

// Submit a transfer, When complete dcd_event_xfer_complete() is invoked to notify the stack
bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  (void)is_isr;
  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir   = tu_edpt_dir(ep_addr);

  // A stall keeps the transfer, and the stack can arm a new one after the clear
  if (epnum != 0 && edpt_is_armed(epnum)) {
    (void)dcd_edpt_abort_xfer(rhport, ep_addr);
  }
  if (toggle_lost[epnum]) {
    return false;
  }

  xfer_ctl_t *xfer = &xfer_status[epnum];

  xfer->buffer      = buffer;
  xfer->total_len   = total_bytes;
  xfer->queued_len  = 0;
  xfer->zlp_pending = false;
  xfer->fifo        = NULL;

  if (EP_DMA_SUPPORT(epnum) && total_bytes != 0) {
    // After a cancel, the channel registers can only be written once both flags read 0 (DS60001527 38.7.29), and the
    // manual does not say that the endpoint reset clears CHANN_ACT. A buffer that ends inside a packet can leave it set
    // too (38.7.30), so a normal transfer is not checked.
    if (dma_cancelled[epnum]) {
      uint32_t spin = 1000;
      while (USB_REG->DEVDMA[epnum - 1].DEVDMASTATUS & (DEVDMASTATUS_CHANN_ENB | DEVDMASTATUS_CHANN_ACT)) {
        if (--spin == 0) {
          return false;
        }
      }
      dma_cancelled[epnum] = false;
    }

    uint32_t udd_dma_ctrl = total_bytes << DEVDMACONTROL_BUFF_LENGTH_Pos;
    if (dir == TUSB_DIR_OUT) {
      udd_dma_ctrl |= DEVDMACONTROL_END_TR_IT | DEVDMACONTROL_END_TR_EN;
      // a dirty line evicted while DMA is active would overwrite the received data
      dcd_dcache_invalidate(xfer->buffer, total_bytes);
    } else {
      udd_dma_ctrl |= DEVDMACONTROL_END_B_EN;
      dcd_dcache_clean(xfer->buffer, total_bytes);
    }
    USB_REG->DEVDMA[epnum - 1].DEVDMAADDRESS = (uint32_t)buffer;
    udd_dma_ctrl |= DEVDMACONTROL_END_BUFFIT | DEVDMACONTROL_CHANN_ENB;
    USB_REG->DEVDMA[epnum - 1].DEVDMACONTROL = udd_dma_ctrl;
    USB_REG->DEVIER                          = DEVIER_DMA_1 << (epnum - 1);
  } else {
    if (dir == TUSB_DIR_OUT) {
      USB_REG->DEVEPTIER[epnum] = DEVEPTIER_RXOUTES;
    } else if (total_bytes == 0 && epnum != 0) {
      // Clearing FIFOCON on a busy bank is a no-op that swallows the ZLP, so the empty bank is validated
      // from the TXINI handler, where it is guaranteed free. TXINI is sticky and every bank freed while it
      // was masked (DMA transfers run with it masked) leaves it set, so acknowledge it first; if a bank is
      // writable already, raise the interrupt by hand like the ASF driver does
      xfer->zlp_pending         = true;
      USB_REG->DEVEPTICR[epnum] = DEVEPTICR_TXINIC;
      if (USB_REG->DEVEPTISR[epnum] & DEVEPTISR_RWALL) {
        USB_REG->DEVEPTIFR[epnum] = DEVEPTIFR_TXINIS;
      }
      USB_REG->DEVEPTIER[epnum] = DEVEPTIER_TXINES;
    } else {
      dcd_transmit_packet(xfer, epnum);
    }
  }
  return true;
}

// The number of bytes has to be given explicitly to allow more flexible control of how many
// bytes should be written and second to keep the return value free to give back a boolean
// success message. If total_bytes is too big, the FIFO will copy only what is available
// into the USB buffer!
bool dcd_edpt_xfer_fifo(uint8_t rhport, uint8_t ep_addr, tu_fifo_t *ff, uint16_t total_bytes, bool is_isr) {
  (void)is_isr;
  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir   = tu_edpt_dir(ep_addr);

  if (epnum != 0 && edpt_is_armed(epnum)) {
    (void)dcd_edpt_abort_xfer(rhport, ep_addr);
  }
  if (toggle_lost[epnum]) {
    return false;
  }

  xfer_ctl_t *xfer = &xfer_status[epnum];

  xfer->buffer      = NULL;
  xfer->total_len   = total_bytes;
  xfer->queued_len  = 0;
  xfer->zlp_pending = false;
  xfer->fifo        = ff;

  if (dir == TUSB_DIR_OUT) {
    USB_REG->DEVEPTIER[epnum] = DEVEPTIER_RXOUTES;
  } else {
    dcd_transmit_packet(xfer, epnum);
  }
  return true;
}

// Stall endpoint
void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  const uint8_t epnum       = tu_edpt_number(ep_addr);
  USB_REG->DEVEPTIER[epnum] = DEVEPTIER_CTRL_STALLRQS;
  // Re-enable SETUP interrupt
  if (epnum == 0) {
    USB_REG->DEVEPTIER[0] = DEVEPTIER_CTRL_RXSTPES;
  }
}

// clear stall, data toggle is also reset to DATA0
void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  const uint8_t epnum       = tu_edpt_number(ep_addr);
  USB_REG->DEVEPTIDR[epnum] = DEVEPTIDR_CTRL_STALLRQC;
  USB_REG->DEVEPTIER[epnum] = DEVEPTIER_RSTDTS;
  toggle_lost[epnum]        = false;
}
#endif
