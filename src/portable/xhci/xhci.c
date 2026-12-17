/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

//--------------------------------------------------------------------+
// INCLUDE
//--------------------------------------------------------------------+
#include "host/hcd.h"
#include "host/usbh.h"
#include "host/usbh_pvt.h"
#include "xhci_common.h"

typedef struct {
  uint8_t *buffer;
  uint32_t buflen;
} hcd_dwc3_endpoint_t;

#define XHCI_DCI_MAX 31
hcd_dwc3_endpoint_t ep_data[XHCI_DCI_MAX + 1]; // indexed by DCI (1..31)

static struct xhci_data xhci_handle TU_ATTR_ALIGNED(64);
static tusb_control_request_t ctrl_req;
static int usb_set_config = 0;
static uint16_t ctrl_xferred = 0; // bytes of the control data stage, reported when the status stage completes
static bool slot_release_failed = false; // Disable Slot failed: the slot is kept but no request may use it
// Ports left with change bits set (bit n: Port ID n, 1..255), handled again in the interrupt handler. Written only
// there and in xhci_error_reset(), which runs with the controller interrupt disabled.
static uint32_t port_rescan_bm[256U / 32U];
uint8_t device_addr = 0;

static void xhci_error_reset(void* param);

static int configure_xhci_max_slots(void) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  uint32_t max_slots =
          (xhci->hcsparams1.value & USB3_HCSPARAMS1_MAXSLOTS_MASK) >>
          USB3_HCSPARAMS1_MAXSLOTS_POS;

  TU_LOG2("MaxSlots is : %x\r\n", max_slots);

  xhci->config.value =
          (xhci->config.value & ~USB3_CONFIG_MAXSLOTSEN_MASK) |
          max_slots;

  if ((xhci->config.value & USB3_CONFIG_MAXSLOTSEN_MASK) == 0U) {
    TU_LOG1("Max Slot Enable Bit Not configurred Correctly\r\n");
    return -1;
  }
  return 0;
}

static void start_xhci_controller(void) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;

  // MFINDEX Wrap events give a periodic interrupt (about every 2 s), so a port left with change bits set is handled
  // again even when no other event arrives (see port_rescan_bm)
  xhci->usbcmd.ewe = 1U;
  xhci->usbcmd.r_s = START_XHCI;
}

/*
 * wait for the xhci controller to be ready
 */
static int wait_for_controller_ready(void) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  volatile uint16_t loop = 100;

  do {
    /* check for CNR flag */
    if (xhci->usbsts.cnr == 0U) {
      break;
    }

    osal_task_delay(10);
    --loop;

  }  while (loop > 0);

  if (loop > 0) {
    TU_LOG3("xHCI Controller Ready\r\n");
    return 0;
  }

  return -1;
}

static int xhci_reset(void) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  volatile uint32_t err_flag = 0U, loop = 1000U;

  /* HCRST must only be set while the controller is halted (xHCI 5.4.1): stop it, and wait for HCH. The controller
   * halts within 16 ms; the time is measured, not counted in polls, as a 1 ms delay can be 0 ticks (it then only
   * yields), and a tick of margin is allowed for the tick-based clock */
  xhci->usbcmd.r_s = 0U;
  const uint32_t halt_start = osal_time_millis();
  while (xhci->usbsts.hch == 0U) {
    if ((osal_time_millis() - halt_start) > 20U) {
      TU_LOG1("xHCI: controller did not halt\r\n");
      return -1;
    }
    osal_task_delay(1);
  }

  /* Reset the Host Controller */
  xhci->usbcmd.hcrst = 1U;

  TU_LOG3("Initiating Controller Reset\r\n");
  do {
    if (xhci->usbcmd.hcrst == 0U) {
      err_flag = 1U;
      break;
    }
    osal_task_delay(10);

    --loop;
  }  while (loop > 0U);

  if (err_flag == 0U) {
    TU_LOG3("Timeout Occurred\r\n");
    return -1;
  }

  TU_LOG3("xHCI controller reset successful\r\n");
  return 0;
}

// Reset the controller and set up its rings and contexts: at init, and again to recover from a controller error
static bool xhci_controller_setup(void) {
  //clear xHCI data structure members
  tu_memclr(&xhci_handle, sizeof(xhci_handle));

  get_xhc_cap_params(&xhci_handle);

  TU_ASSERT((wait_for_controller_ready() == 0));

  TU_ASSERT((xhci_reset() == 0));

  // no Operational or Runtime register may be written until the reset has completed and CNR is clear again
  TU_ASSERT((wait_for_controller_ready() == 0));

  TU_ASSERT((configure_xhci_max_slots() == 0));

  TU_ASSERT((alloc_xhci_contexts(&xhci_handle) == 0));

  TU_ASSERT((init_xhci_context_params(&xhci_handle) == 0));

  start_xhci_controller();

  return true;
}

bool xhci_init(void) {
  TU_ASSERT((register_usb3_isr() == true));

  TU_ASSERT((init_hcd_params() == 0));

  // the interrupt is unmasked only once the controller and the driver state are set up: a failed init leaves it masked
  if (!xhci_controller_setup() || !usb3_irq_enable()) {
    deinit_hcd_params(); // release the command queue, so a later init creates it again
    return false;
  }
  return true;
}

// Closing a single endpoint (Stop Endpoint and Configure Endpoint with Drop) is not supported yet: report it, so
// tuh_edpt_close() fails while the controller may still own the endpoint's buffer. The endpoints of a device are
// released with its slot in hcd_device_close().
bool hcd_edpt_close(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void)rhport;
  (void)daddr;
  (void)ep_addr;
  return false;
}

static void enable_xhci_interrupts(void) {
  struct xhci_oper_reg_params op_regs;
  volatile xhci_runtime_regs_t *runtime;
  volatile xhci_regs_t *xhci;

  op_regs = get_xhci_op_registers();
  runtime = (volatile xhci_runtime_regs_t *)(uintptr_t) op_regs.xhci_runtime_base;
  xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;

  runtime->iman.ie = 1U;
  xhci->usbcmd.inte = 1U;
}

static void disable_xhci_interrupts(void) {

  struct xhci_oper_reg_params op_regs;
  volatile xhci_runtime_regs_t *runtime;
  volatile xhci_regs_t *xhci;

  op_regs = get_xhci_op_registers();
  runtime = (volatile xhci_runtime_regs_t *)(uintptr_t) op_regs.xhci_runtime_base;
  xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;

  runtime->iman.ie = 0U;
  runtime->iman.ip = 0U;
  xhci->usbcmd.inte = 0U;
}

// The SS and HS rhports share the controller interrupt: either one enables it
void hcd_int_enable(uint8_t rhport) {
  (void) rhport;
  enable_xhci_interrupts();
}

void hcd_int_disable(uint8_t rhport) {
  (void) rhport;
  disable_xhci_interrupts();
}

//--------------------------------------------------------------------+
// Port API
//--------------------------------------------------------------------+
bool hcd_port_connect_status(uint8_t rhport) {
  bool ret;

  ret = xhci_port_status(rhport);

  return ret;
}

void hcd_port_reset(uint8_t rhport) {
  if (rhport == 1)
    reset_xhci_port(rhport);
}

static bool hcd_enable_slot(void) {
  enable_slot_command(xhci_handle.xcr_ring);

  if (wait_for_command_completion_event(&xhci_handle,
          ENABLE_SLOT_CMD) != 0) {
    return false;
  }

  return true;
}

static bool hcd_send_address_cmd(void) {
  int ret;

  update_device_dev_speed(&xhci_handle);

  ret = init_input_device_context(&xhci_handle);
  if (ret != 0) {
    TU_LOG1("XHCI Error %d!!!\r\n", ret);
    return false;
  }

  update_dcbaa_entry(&xhci_handle);

  set_device_address(&xhci_handle);

  if (wait_for_command_completion_event(&xhci_handle,
          ADDRESS_DEVICE_CMD) != 0) {
    return false;
  }

  update_device_address(&xhci_handle);

  if (xhci_handle.dev_data.dev_addr == 0U) {
    return false; /* device address can not be zero after address command is sent */
  }

  display_xhci_device_params(&xhci_handle.dev_data);
  display_ip_context(xhci_handle.ip_ctx);
  display_op_context(xhci_handle.op_ctx);
  display_event_trbs(&xhci_handle);

  return true;
}

// false if the slot is still enabled: Disable Slot failed, and the slot state is kept
static bool hcd_release_slot(void) {
  const uint32_t slotid = xhci_handle.dev_data.slot_id;

  if (slotid == 0U) {
    return true;
  }

  disable_slot_command(xhci_handle.xcr_ring, slotid);

  if (wait_for_command_completion_event(&xhci_handle,
          DISABLE_SLOT_CMD) != 0) {
    TU_LOG1("xHCI command failed\r\n");
    slot_release_failed = true;
    return false;
  }

  slot_release_failed = false;
  dealloc_usb_port(&xhci_handle);
  device_addr = 0U;
  usb_set_config = 0;
  return true;
}

static void hcd_dwc3_update_device_address(uint8_t daddr) {
  device_addr = daddr;
}

void hcd_port_reset_end(uint8_t rhport) {
  if ((rhport == (uint32_t) SOCFPGA_USB3_HS_PORT) && !is_xhci_port_reset_end(rhport)) {
    return;
  }

  // An enumeration that ended at address 0 (hcd_device_close() keeps the slot for the address 0 handoff) leaves
  // its slot enabled: release it, the commands and doorbells use one slot. If it cannot be released, no replacement
  // is enabled: the two slots would share the one device context.
  if (!hcd_release_slot()) {
    TU_LOG1("xHCI: the previous slot could not be released\r\n");
    return;
  }

  if (!hcd_enable_slot()) {
    TU_LOG1("xHCI: Enable Slot failed\r\n");
    return;
  }

  // Set after Enable Slot, for Address Device: a failed attempt releases the slot and clears rh_port, and a retry
  // has no new attach event to set it. While Enable Slot was pending slot_id was still 0, so an attach on the other
  // port could change rh_port in hcd_int_handler(); from here slot_id is set and the attach path leaves it alone.
  xhci_handle.dev_data.rh_port = rhport;

  // A device that does not complete SET_ADDRESS leaves the slot enabled: release it, since
  // the driver keeps one device slot, and the next attach must get a free one.
  // Its control transfers then fail (no slot) and usbh ends the enumeration.
  if (!hcd_send_address_cmd()) {
    TU_LOG1("xHCI: Address Device failed, releasing the slot\r\n");
    hcd_release_slot();
  }
}

tusb_speed_t hcd_port_speed_get(uint8_t rhport) {
  uint8_t dev_speed;
  tusb_speed_t ret;

  dev_speed = get_xhc_port_speed(rhport);
  switch (dev_speed) {
    case 4:
      ret = TUSB_SPEED_SUPER;
      break;
    case 3:
      ret = TUSB_SPEED_HIGH;
      break;
    case 2:
      ret = TUSB_SPEED_LOW;
      break;
    case 1:
      ret = TUSB_SPEED_FULL;
      break;
    default:
      ret = TUSB_SPEED_INVALID;
      break;
  }
  return ret;
}

void hcd_device_close(uint8_t rhport, uint8_t dev_addr) {
  // Address 0 is closed after SET_ADDRESS (device_addr set), for the handoff to the new address: keep the
  // slot. Closed before it, the enumeration failed: release the slot.
  if (dev_addr == 0) {
    if (device_addr == 0U) {
      hcd_release_slot();
    }
    return;
  }

  (void)dev_addr;

  if (rhport == SOCFPGA_USB3_SS_PORT) {
    /* Issue WR for usb3 ports only */
    xhci_warm_reset(rhport);
  }

  hcd_release_slot();
}

//--------------------------------------------------------------------+
// Endpoints API
//--------------------------------------------------------------------+
bool hcd_setup_send(uint8_t rhport, uint8_t daddr, uint8_t const setup_packet[8]) {
  (void)rhport;
  TU_VERIFY(!xhci_commands_held()); // the controller is halted for a reset
  TU_VERIFY(xhci_handle.dev_data.slot_id != 0U); // no slot: the device was never addressed
  TU_VERIFY(!slot_release_failed); // the slot could not be released: it belongs to no device
  memcpy(&ctrl_req, &setup_packet[0], sizeof(ctrl_req));

  // SET_ADDRESS and SET_CONFIGURATION are standard, host-to-device requests to the device (bmRequestType 0x00):
  // class and vendor requests reuse their bRequest values (e.g. HID SET_REPORT is 0x09)
  const bool std_device_out = (ctrl_req.bmRequestType == 0x00U);

  // From SET_CONFIGURATION on, requests without a data stage are sent to the device
  // (the bulk endpoints are added later, in hcd_edpt_open())
  if (std_device_out && ((tusb_request_code_t) setup_packet[1] == TUSB_REQ_SET_CONFIGURATION)) {
    usb_set_config = 1;
  }

  if (std_device_out && ((tusb_request_code_t) setup_packet[1] == TUSB_REQ_SET_ADDRESS)) {
    hcd_dwc3_update_device_address(ctrl_req.wValue);
  }
  hcd_event_xfer_complete(daddr, 0, 8, XFER_RESULT_SUCCESS, false);

  return true;
}

// Called by the class drivers (e.g. msch_open() via tuh_edpt_open()) for each endpoint of
// the configuration. Adds the endpoint to the device slot with a Configure Endpoint command.
bool hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const *ep_desc) {
  (void) rhport;
  (void) daddr;
  TU_VERIFY(!slot_release_failed); // the slot could not be released: no command may be issued for it

  const uint8_t ep_addr = ep_desc->bEndpointAddress;
  usb_endpoint_descriptor_t xhci_ep_desc;

  // Endpoint number 0 is the control endpoint: a descriptor that gives it another transfer type (e.g. a bulk endpoint
  // at 0x00 or 0x80 from a misbehaving device) is refused, as its transfers would otherwise take the EP0 path
  if ((tu_edpt_number(ep_addr) == 0) && (ep_desc->bmAttributes.xfer != TUSB_XFER_CONTROL)) {
    TU_LOG1("xHCI: endpoint 0x%02x: endpoint 0 must be a control endpoint\r\n", ep_addr);
    return false;
  }

  // EP0 is set up by the Address Device command with the default size of the device speed. Only a full-speed
  // device can advertise another size (8, 16, 32 or 64): update it with an Evaluate Context command.
  if (tu_edpt_number(ep_addr) == 0) {
    xhci_ip_device_context_t *ip_ctx = xhci_handle.ip_ctx;
    const uint64_t mps = tu_edpt_packet_size(ep_desc);
    if ((xhci_handle.dev_data.slot_id == 0U) || (xhci_handle.dev_data.dev_speed != 1U) ||
        (((ip_ctx->xe_context[0].xec_info >> EP_CTX_MAX_PKT_SIZE_POS) & 0xFFFFU) == mps)) {
      return true;
    }
    // bMaxPacketSize0 comes from the device: a full-speed EP0 is 8, 16, 32 or 64 bytes
    if ((mps != 8U) && (mps != 16U) && (mps != 32U) && (mps != 64U)) {
      TU_LOG1("xHCI: invalid full-speed EP0 size %u\r\n", (unsigned) mps);
      return false;
    }
    // the input context keeps the size the controller applied: restored if Evaluate Context fails, so a later open
    // with the same new size is not taken as already applied
    const uint64_t applied_info = ip_ctx->xe_context[0].xec_info;
    ip_ctx->xi_context.xic_context_flags = ((uint64_t) (EP0_DCI << EP0_DCI_POS) << 32);
    ip_ctx->xe_context[0].xec_info &= ~((uint64_t) 0xFFFFU << EP_CTX_MAX_PKT_SIZE_POS);
    ip_ctx->xe_context[0].xec_info |= (mps << EP_CTX_MAX_PKT_SIZE_POS);
    evaluate_endpoint(&xhci_handle);
    if (wait_for_command_completion_event(&xhci_handle, EVALUATE_CONTEXT_CMD) != 0) {
      ip_ctx->xe_context[0].xec_info = applied_info;
      return false;
    }
    return true;
  }

  // only bulk endpoints (mass storage) are supported
  if (ep_desc->bmAttributes.xfer != TUSB_XFER_BULK) {
    TU_LOG1("xHCI: endpoint 0x%02x: only bulk endpoints are supported\r\n", ep_addr);
    return false;
  }

  // one bulk IN and one bulk OUT endpoint, each with its own state and ring (msc_eps), released with the slot.
  // An open endpoint is left as it is: reopening it succeeds without touching its ring, a second endpoint in the
  // same direction is refused.
  const struct ep_priv *ep = (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) ? &xhci_handle.msc_eps.ep_in
                                                                    : &xhci_handle.msc_eps.ep_out;
  if (ep->ep_tr_enq_ptr != NULL) {
    if (ep->ep_addr == ep_addr) {
      return true;
    }
    TU_LOG1("xHCI: endpoint 0x%02x: only one bulk endpoint per direction is supported\r\n", ep_addr);
    return false;
  }

  xhci_ep_desc.bLength = ep_desc->bLength;
  xhci_ep_desc.bDescriptorType = ep_desc->bDescriptorType;
  xhci_ep_desc.bEndpointAddress = ep_addr;
  (void) memcpy(&xhci_ep_desc.bmAttributes, &ep_desc->bmAttributes, sizeof(xhci_ep_desc.bmAttributes));
  xhci_ep_desc.wMaxPacketSize = tu_edpt_packet_size(ep_desc);
  xhci_ep_desc.bInterval = ep_desc->bInterval;

  // set up the endpoint state and its transfer ring
  TU_VERIFY(xhci_parse_endpoint_descriptor(&xhci_handle, &xhci_ep_desc) == 0);

  // SuperSpeed: the endpoint companion descriptor that follows the endpoint gives the Max Burst Size. It is read
  // only when it lies whole in the configuration descriptor, which starts the enumeration buffer while the class
  // drivers open their endpoints: bounded by its wTotalLength (usbh checked it against the buffer size), as the
  // bytes after it are stale. The positions are compared as integers before a pointer to the companion is formed;
  // an endpoint not taken from that buffer keeps a Max Burst of 0.
  struct ep_priv *ep_state = (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) ? &xhci_handle.msc_eps.ep_in
                                                                    : &xhci_handle.msc_eps.ep_out;
  ep_state->max_burst = 0U;
  if (xhci_handle.dev_data.dev_speed == 4U) {
    const uint8_t  *cfg       = usbh_get_enum_buf();
    const uint16_t  total_len = tu_le16toh(tu_unaligned_read16(cfg + offsetof(tusb_desc_configuration_t, wTotalLength)));
    const uintptr_t cfg_start = (uintptr_t) cfg;
    const uintptr_t cfg_end   = cfg_start + tu_min16(total_len, CFG_TUH_ENUMERATION_BUFSIZE);
    const uintptr_t ep_pos    = (uintptr_t) ep_desc;
    if ((ep_pos >= cfg_start) && (ep_pos < cfg_end)) {
      const uintptr_t comp_pos = ep_pos + tu_desc_len(ep_desc);
      if (comp_pos + 6U <= cfg_end) {
        const uint8_t *comp = (const uint8_t *) comp_pos;
        if ((tu_desc_type(comp) == TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION) && (tu_desc_len(comp) >= 6U)) {
          ep_state->max_burst = (uint8_t) (comp[2] & 0x0FU); // bMaxBurst: 0..15
        }
      }
    }
  }

  update_xhc_slot_context(&xhci_handle, get_ep_dci(ep_addr));
  init_xhc_endpoint_context(&xhci_handle, (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) ? BULK_IN : BULK_OUT);
  configure_endpoint(&xhci_handle);

  if (wait_for_command_completion_event(&xhci_handle, CONFIGURE_ENDPOINT_CMD) != 0) {
    // the controller did not add the endpoint: release the state and ring claimed above, so the direction is free
    ep_state->ep_tr_enq_ptr = NULL;
    ep_state->ep_addr = 0U;
    ep_state->max_burst = 0U;
    return false;
  }
  return true;
}

bool hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t * buffer, uint16_t buflen) {
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const unsigned dir = (uint32_t) tu_edpt_dir(ep_addr);
  const uint8_t ep_dci = get_ep_dci(ep_addr);

  (void)rhport;
  TU_VERIFY(!xhci_commands_held()); // the controller is halted for a reset
  TU_VERIFY(xhci_handle.dev_data.slot_id != 0U); // no slot: the device was never addressed
  TU_VERIFY(!slot_release_failed); // the slot could not be released: it belongs to no device
  // There is no separate data stage for xHCI controller. Hence skip the tinyusb enumeration step for data stage.
  // A request with a data stage already ran whole (setup, data, status) from its data stage, and SET_ADDRESS was
  // carried out by the Address Device command: their status stage only completes, the request is not sent again.
  // Every other request without a data stage is sent to the device below, so its result reaches the caller.
  const bool std_set_address = (ctrl_req.bmRequestType == 0x00U) && (ctrl_req.bRequest == TUSB_REQ_SET_ADDRESS);
  if ((ep_num == 0) && (buffer == NULL) && (buflen == 0) && ((ctrl_req.wLength != 0) || std_set_address)) {
    hcd_event_xfer_complete(daddr, ep_num, 8, XFER_RESULT_SUCCESS, false);
    return true;
  }

  // Refuse a transfer the controller cannot carry out, before the buffer is recorded or its cache maintained
  if (ep_num == 0) {
    // the data stage TRB is sized by the SETUP wLength: the buffer must be exactly that long
    TU_VERIFY((buffer == NULL) ? (buflen == 0U) : (buflen == ctrl_req.wLength));
  } else {
    // only the open bulk endpoint of that direction has a ring: another address would ring the doorbell of an
    // endpoint the controller does not have, and the transfer would never complete
    const struct ep_priv *ep = (dir == TUSB_DIR_IN) ? &xhci_handle.msc_eps.ep_in : &xhci_handle.msc_eps.ep_out;
    TU_VERIFY((ep->ep_tr_enq_ptr != NULL) && (ep->ep_addr == ep_addr));
  }

  ep_data[ep_dci].buffer = buffer;
  ep_data[ep_dci].buflen = buflen;

#if CFG_TUH_MEM_DCACHE_ENABLE
  // without the data cache, the weak hcd_dcache_*() defaults do nothing and return false
  if (buflen != 0) {
    if (dir == TUSB_DIR_IN) {
      // write back first: a plain invalidate would discard dirty data sharing a cache line
      // with an unaligned buffer (e.g. FatFs fields next to fs->win)
      TU_ASSERT(hcd_dcache_clean_invalidate(buffer, buflen));
    } else {
      TU_ASSERT(hcd_dcache_clean(buffer, buflen));
    }
  }
#endif

  if (ep_num == 0) {
    ctrl_xferred = buflen; // the whole data stage, unless a Short Packet event reports less
    configure_setup_stage(&xhci_handle, buffer, (usb_control_request_t *)&ctrl_req);
    ring_xhci_ep0_db(&xhci_handle.op_regs, xhci_handle.dev_data.slot_id);
  } else {
    TU_ASSERT(endpoint_transfer(&xhci_handle, (int) ep_num, (uint8_t) dir, buffer, buflen));
  }

  return true;
}

// EP0: usbh aborts a control transfer that timed out and then completes it, so the next request reuses EP0 and the
// control buffer. Stopping EP0 alone (Stop Endpoint, Set TR Dequeue Pointer) is not supported yet: the controller is
// halted, which ends the DMA, and reset (xhci_controller_recover()), so the device is enumerated again. Aborting a
// bulk transfer is not supported yet.
bool hcd_edpt_abort_xfer(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr) {
  (void) rhport;
  (void) dev_addr;

  if (tu_edpt_number(ep_addr) == 0) {
    xhci_controller_recover();
    return true;
  }
  return false;
}

// Halt recovery (Reset Endpoint and Set TR Dequeue Pointer commands) is not supported yet: a stalled endpoint
// stays halted
bool hcd_edpt_clear_stall(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr) {
  (void) rhport;
  (void) dev_addr;
  (void) ep_addr;

  return false;
}

static void handle_endpoint_transfer(uint8_t ep_dci, uint8_t ep_addr) {
  uint8_t *buffer = ep_data[ep_dci].buffer;
  uint32_t buflen = ep_data[ep_dci].buflen;
  const unsigned dir = (uint32_t) tu_edpt_dir(ep_addr);
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const bool data_in = (ep_num == 0) ?
          ((ctrl_req.bmRequestType & TUSB_DIR_IN_MASK) != 0U) :
          (dir == TUSB_DIR_IN);

  if (buflen != 0 && data_in) {
    (void) hcd_dcache_invalidate(buffer, buflen);
  }

}

//--------------------------------------------------------------------
// HCD Event Handler
//--------------------------------------------------------------------

// Controller error recovery, deferred from hcd_int_handler() to the usbh task. The reset loses the rings, the
// contexts and the device slot: report the device removed, so usbh closes it and enumerates it again once the
// restarted controller reports it attached, then set the controller up again and re-enable its interrupt.
static void xhci_error_reset(void* param) {
  (void) param;
  const uint8_t rh_port = xhci_handle.dev_data.rh_port;
  if (rh_port != 0U) {
    hcd_event_device_remove(rh_port, false);
  }
  device_addr = 0U;
  usb_set_config = 0;
  slot_release_failed = false; // the reset releases every slot
  tu_memclr(port_rescan_bm, sizeof(port_rescan_bm)); // and clears the port change bits
  xhci_commands_hold(false); // and rebuilds the command ring

  if (!xhci_controller_setup()) {
    TU_LOG1("xHCI: recovery after a controller error failed\r\n");
    return;
  }
  enable_xhci_interrupts();
}

// A command or a control transfer the controller may still carry out (a command abort that was not confirmed, an EP0
// transfer that timed out): halt the controller, so it stops its DMA and neither the rings nor the contexts are used
// again, then reset it from the usbh task as after a controller error. No command or transfer is accepted until then,
// and no late event of the old transfer can arrive: the reset rebuilds the event ring. Called in the usbh task.
void xhci_controller_recover(void) {
  volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  if (xhci_commands_held()) {
    return; // already recovering
  }
  xhci_commands_hold(true);
  disable_xhci_interrupts();
  xhci->usbcmd.r_s = 0U;
  // the controller halts within 16 ms (xHCI 5.4.1); a tick of margin for the tick-based clock
  const uint32_t halt_start = osal_time_millis();
  while ((xhci->usbsts.hch == 0U) && ((osal_time_millis() - halt_start) <= 20U)) {
    osal_task_delay(1);
  }
  hcd_event_t event = {.rhport = SOCFPGA_USB3_SS_PORT, .event_id = USBH_EVENT_FUNC_CALL};
  event.func_call.func = xhci_error_reset;
  event.func_call.param = NULL;
  hcd_event_handler(&event, false);
}

// Report a port's attach or removal to usbh. A port left with change bits set would not report another change: it is
// recorded in port_rescan_bm and handled again at the end of the interrupt handler, which stays bounded.
static void xhci_port_change_report(xhci_psceg_params_t rh_params, bool in_isr) {
  /* RH port id should be always less than maximum supported port */
  if ((rh_params.rhport < 1U) || (rh_params.rhport > xhci_handle.xhc_cap_ptr->hcsparams1_params.max_ports)) {
    return;
  }
  if (rh_params.dev_attach_flag == 1) {
    hcd_event_device_attach(rh_params.rhport, in_isr);
    // rh_port belongs to the device holding the slot: an attach on the other port while it is live must not
    // overwrite it (hcd_port_reset_end() sets it when that device is enumerated)
    if (xhci_handle.dev_data.slot_id == 0U) {
      update_device_rh_params(&xhci_handle, rh_params);
    }
  } else if (rh_params.dev_attach_flag == -1) {
    hcd_event_device_remove(rh_params.rhport, in_isr);
  } else {
    /* Nothing to be handled for tinyusb stack */
  }
  if (rh_params.rescan) {
    port_rescan_bm[rh_params.rhport / 32U] |= TU_BIT(rh_params.rhport % 32U);
  }
}

void hcd_int_handler(uint8_t rhport, bool in_isr) {
  /*
   * array to convert XHCI DCI to corresponding endpoint address for the
   * tinyusb stack
   */
  const uint8_t DCI2EP[XHCI_DCI_MAX] = {
    0x00, 0x01, 0x81, 0x02, 0x82, 0x03, 0x83, 0x04, 0x84, 0x05, 0x85,
    0x06, 0x86, 0x07, 0x87, 0x08, 0x88, 0x09, 0x89, 0x0A, 0x8A,
    0x0B, 0x8B, 0x0C, 0x8C, 0x0D, 0x8D, 0x0E, 0x8E, 0x0F, 0x8F
  };
  uint8_t ep_num;
  int ep_dci;
  xfer_result_t xfer_result;

  xhci_event_trb_type_t trb_id;

  xpsc_event_t psc_event;
  xtc_event_t tr_event;
  xcc_event_t cc_event;

  xhci_event_trb_t event_data;

  volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  struct xhci_oper_reg_params op_regs = get_xhci_op_registers();
  volatile xhci_runtime_regs_t *runtime = (volatile xhci_runtime_regs_t *)(uintptr_t) op_regs.xhci_runtime_base;

  if ((xhci->usbsts.hse != 0U) || (xhci->usbsts.hce != 0U)) {
    // the reset waits with osal_task_delay(): run it in the usbh task, not here
    disable_xhci_interrupts();
    hcd_event_t event = {.rhport = rhport, .event_id = USBH_EVENT_FUNC_CALL};
    event.func_call.func = xhci_error_reset;
    event.func_call.param = NULL;
    hcd_event_handler(&event, in_isr);
    return;
  }

  // clear interrupt flags
  xhci->usbsts.eint = 1U;
  runtime->iman.ip = 1U;

  // drain every pending event: one interrupt can cover several (e.g. a completion and a detach)
  while (xhc_event_pending(&xhci_handle)) {
    event_data = get_xhc_event(&xhci_handle);

    trb_id =
            (xhci_event_trb_type_t) event_data.event_trb.trb_control_field.
            trb_type;

    switch (trb_id) {
      case TRANSFER_EVENT:
        tr_event = event_data.tr_event;
        // Bulk: the transfer ends with an Event Data TRB, so transfer_len is the number of bytes received, also on a
        // Short Packet (the device sent less than requested, e.g. a 13-byte MSC CSW read with a full-packet buffer).
        // Control (EP0): there is no Event Data TRB. transfer_len of the Status Stage event is not the data length:
        // the data stage length is kept in ctrl_xferred and reported when the Status Stage completes, see below.
        // Stalls and transfer errors are reported too, so the pending request does not wait forever.
        xfer_result = xhci_xfer_result(tr_event.tc_status_params.compl_code);
        ep_dci = (int) event_data.tr_event.tc_ctrl_params.ep_dci;
        // Endpoint ID is 1..31 for a transfer event (xHCI 6.4.2.1): ignore any other value from the controller
        if ((ep_dci < 1) || (ep_dci > XHCI_DCI_MAX)) {
          break;
        }
        ep_num = DCI2EP[ep_dci - 1];
        if (ep_num == 0) {
          // A control transfer completes on its status stage TRB, whose event length is not the data length.
          // A short IN data stage reports the bytes not received first, then the status stage completes.
          if (tr_event.tc_status_params.compl_code == EVENT_SHORT_PACKET) {
            ctrl_xferred = (uint16_t) (ctrl_req.wLength - tr_event.tc_status_params.transfer_len);
            break;
          }
          tr_event.tc_status_params.transfer_len = ctrl_xferred;
        }
        if (xfer_result == XFER_RESULT_SUCCESS) {
          handle_endpoint_transfer(ep_dci, ep_num);
        }
        hcd_event_xfer_complete(device_addr, ep_num,
                (xfer_result == XFER_RESULT_SUCCESS) ? tr_event.tc_status_params.transfer_len : 0U,
                xfer_result, true);
        break;

      case PORT_STATUS_CHANGE_EVENT:
        psc_event = event_data.psc_event;
        xhci_port_change_report(handle_psceg_event(psc_event), in_isr);
        break;

      case COMMAND_COMPLETION_EVENT:
        cc_event = event_data.cc_event;
        xhci_command_event_complete(cc_event);
        break;

      default: /* do nothing: e.g. MFINDEX Wrap, which only gives the periodic interrupt */
        break;
    }
  }

  // Ports left with change bits set: handle them again on every interrupt until none is left. The record is kept by
  // the driver, not queued, and the MFINDEX Wrap interrupt brings the handler back even when no other event arrives.
  // Each port is handled at most once per interrupt (and handle_psceg_event() is bounded), so this stays bounded.
  const uint32_t max_ports = xhci_handle.xhc_cap_ptr->hcsparams1_params.max_ports;
  for (uint32_t port = 1U; port <= max_ports; port++) {
    const uint32_t bit = TU_BIT(port % 32U);
    if ((port_rescan_bm[port / 32U] & bit) != 0U) {
      port_rescan_bm[port / 32U] &= ~bit; // set again by xhci_port_change_report() if change bits are still left
      psc_event = (xpsc_event_t) {0};
      psc_event.buf = (uint64_t) port << 24; // Port ID field
      xhci_port_change_report(handle_psceg_event(psc_event), in_isr);
    }
  }
}

#endif
