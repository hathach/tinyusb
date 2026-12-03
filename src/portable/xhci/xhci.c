/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2021 Koji Kitayama
 * Portions copyrighted (c) 2021 Roland Winistoerfer
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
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

#include <math.h>
#include "tusb.h"
#include "tusb_private.h"
#include "xhci_common.h"

typedef struct {
  uint8_t *buffer;
  uint32_t buflen;
} hcd_dwc3_endpoint_t;

#define XHCI_DCI_MAX 31
hcd_dwc3_endpoint_t ep_data[XHCI_DCI_MAX];

static struct xhci_data xhci_handle TU_ATTR_ALIGNED(64);
static tusb_control_request_t ctrl_req;
static int usb_set_config = 0;
uint8_t device_addr = 0;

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
    return -EIO;
  }
  return 0;
}

static void start_xhci_controller(void) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;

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

  return -ETIMEDOUT;
}

static int xhci_reset(void) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  volatile uint32_t err_flag = 0U, loop = 1000U;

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
    return -ETIMEDOUT;
  }

  TU_LOG3("xHCI controller reset successful\r\n");
  return 0;
}

bool xhci_init(void) {
  int ret;

  TU_ASSERT((register_usb3ISR() == true));

  TU_ASSERT((init_hcd_params() == 0));

  //clear xHCI data structure members
  tu_memclr(&xhci_handle, sizeof(xhci_handle));

  get_xhc_cap_params(&xhci_handle);

  TU_ASSERT((wait_for_controller_ready() == 0));

  TU_ASSERT((xhci_reset() == 0));

  configure_xhci_max_slots();

  alloc_xhci_contexts(&xhci_handle);

  init_xhci_context_params(&xhci_handle);

  start_xhci_controller();

  return true;
}

bool hcd_edpt_close(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void)rhport;
  (void)daddr;
  (void)ep_addr;
  return true;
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

void hcd_int_enable(uint8_t rhport) {
  if (rhport  == 1)
    enable_xhci_interrupts();
}

void hcd_int_disable(uint8_t rhport) {
  (void) rhport;
  /* disable_xhci_interrupts(); */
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
    TU_LOG1("XHCI Error -%d!!!\r\n", ret);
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

static void hcd_dwc3_update_device_address(uint8_t daddr) {
  device_addr = daddr;
}

void hcd_port_reset_end(uint8_t rhport) {
  if (rhport == (uint32_t) SOCFPGA_USB3_HS_PORT) {
    is_xhci_port_reset_end(rhport);
  }

  hcd_enable_slot();

  hcd_send_address_cmd();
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
      ret = TUSB_SPEED_FULL;
      break;
    case 1:
      ret = TUSB_SPEED_LOW;
      break;
    default:
      ret = TUSB_SPEED_INVALID;
      break;
  }
  return ret;
}

void hcd_device_close(uint8_t rhport, uint8_t dev_addr) {
  if (dev_addr == 0)
    return;

  (void)dev_addr;
  uint32_t slotid;

  if (rhport == SOCFPGA_USB3_SS_PORT) {
    /* Issue WR for usb3 ports only */
    xhci_warm_reset(rhport);
  }

  slotid = xhci_handle.dev_data.slot_id;

  if (slotid != 0U) {
    disable_slot_command(xhci_handle.xcr_ring, slotid);

    if (wait_for_command_completion_event(&xhci_handle,
            DISABLE_SLOT_CMD) != 0) {
      TU_LOG1("xHCI command failed\r\n");
      return;
    }

    dealloc_usb_port(&xhci_handle);
    device_addr = 0U;
    usb_set_config = 0;
  }
}

//--------------------------------------------------------------------+
// Endpoints API
//--------------------------------------------------------------------+
bool hcd_setup_send(uint8_t rhport, uint8_t daddr, uint8_t const setup_packet[8]) {
  (void)rhport;
  memcpy(&ctrl_req, &setup_packet[0], sizeof(ctrl_req));

  // From SET_CONFIGURATION on, requests without a data stage are sent to the device
  // (the bulk endpoints are added later, in hcd_edpt_open())
  if ((tusb_request_code_t) setup_packet[1] == TUSB_REQ_SET_CONFIGURATION) {
    usb_set_config = 1;
  }

  if ((tusb_request_code_t) setup_packet[1] == TUSB_REQ_SET_ADDRESS) {
    hcd_dwc3_update_device_address(ctrl_req.wValue);
  }
  hcd_event_xfer_complete(daddr, 0, 8, XFER_RESULT_SUCCESS, true);

  return true;
}

// Called by the class drivers (e.g. msch_open() via tuh_edpt_open()) for each endpoint of
// the configuration. Adds the endpoint to the device slot with a Configure Endpoint command.
bool hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const *ep_desc) {
  (void) rhport;
  (void) daddr;

  const uint8_t ep_addr = ep_desc->bEndpointAddress;
  usb_endpoint_descriptor_t xhci_ep_desc;

  // EP0 is set up by the Address Device command
  if (tu_edpt_number(ep_addr) == 0) {
    return true;
  }

  // only bulk endpoints (mass storage) are supported
  if (ep_desc->bmAttributes.xfer != TUSB_XFER_BULK) {
    TU_LOG1("xHCI: endpoint 0x%02x: only bulk endpoints are supported\r\n", ep_addr);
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

  update_xhc_slot_context(&xhci_handle, get_ep_dci(ep_addr));
  init_xhc_endpoint_context(&xhci_handle, (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) ? BULK_IN : BULK_OUT);
  configure_endpoint(&xhci_handle);

  return wait_for_command_completion_event(&xhci_handle, CONFIGURE_ENDPOINT_CMD) == 0;
}

bool hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t * buffer, uint16_t buflen) {
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const unsigned dir = (uint32_t) tu_edpt_dir(ep_addr);
  const uint8_t ep_dci = get_ep_dci(ep_addr);

  (void)rhport;
  // There is no separate data stage for xHCI controller. Hence skip the tinyusb enumeration step for data stage
  if (buffer == NULL && (buflen == 0) && (usb_set_config == 0)) {
    if (usb_set_config == 1) {
      usb_set_config = 0;
    }
    hcd_event_xfer_complete(daddr, ep_num, 8, XFER_RESULT_SUCCESS, true);
    return true;
  }

  ep_data[ep_dci].buffer = buffer;
  ep_data[ep_dci].buflen = buflen;

  if (buflen != 0) {
    if (dir == TUSB_DIR_IN) {
      // write back first: a plain invalidate would discard dirty data sharing a cache line
      // with an unaligned buffer (e.g. FatFs fields next to fs->win)
      (void) hcd_dcache_clean_invalidate(buffer, buflen);
    } else {
      (void) hcd_dcache_clean(buffer, buflen);
    }
  }

  if (ep_num == 0) {
    configure_setup_stage(&xhci_handle, buffer, (usb_control_request_t *)&ctrl_req);
    ring_xhci_ep0_db(&xhci_handle.op_regs);
  } else {
    endpoint_transfer(&xhci_handle, (int) ep_num, (uint8_t) dir, buffer, buflen);
  }

  return true;
}

bool hcd_edpt_abort_xfer(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr) {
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

void hcd_int_handler(uint8_t rhport, bool in_isr) {
  (void) rhport;
  /*
   * array to convert XHCI DCI to corresponding endpoint address for the
   * tinyusb stack
   */
  const uint8_t DCI2EP[30] = {
    0x00, 0x01, 0x81, 0x02, 0x82, 0x3, 0x83,
    0x04, 0x84, 0x05, 0x85, 0x06, 0x86
  };
  uint8_t ep_num;
  int ep_dci;

  xhci_event_trb_type_t trb_id;

  xpsc_event_t psc_event;
  xtc_event_t tr_event;
  xcc_event_t cc_event;
  xhci_psceg_params_t rh_params;

  xhci_event_trb_t event_data;

  volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  struct xhci_oper_reg_params op_regs = get_xhci_op_registers();
  volatile xhci_runtime_regs_t *runtime = (volatile xhci_runtime_regs_t *)(uintptr_t) op_regs.xhci_runtime_base;

  if ((xhci->usbsts.hse != 0U) || (xhci->usbsts.hce != 0U)) {
    (void) xhci_reset();
    start_xhci_controller();
    return;
  }

  // clear interrupt flags
  xhci->usbsts.eint = 1U;
  runtime->iman.ip = 1U;

  event_data = get_xhc_event(&xhci_handle);

  trb_id =
          (xhci_event_trb_type_t) event_data.event_trb.trb_control_field.
          trb_type;

  switch (trb_id) {
    case TRANSFER_EVENT:
      tr_event = event_data.tr_event;
      // Short Packet: the device sent less than requested, e.g. a 13-byte MSC CSW read with a
      // full-packet buffer. The transfer ends with an Event Data TRB, so transfer_len is the
      // number of bytes received.
      if ((tr_event.tc_status_params.compl_code == (uint32_t)EVENT_SUCCESS) ||
          (tr_event.tc_status_params.compl_code == (uint32_t)EVENT_SHORT_PACKET)) {
        uint32_t xfer_bytes = tr_event.tc_status_params.transfer_len;
        ep_dci = (int) event_data.tr_event.tc_ctrl_params.ep_dci;
        ep_num = DCI2EP[ep_dci - 1];
        handle_endpoint_transfer(ep_dci, ep_num);
        hcd_event_xfer_complete(device_addr, ep_num, xfer_bytes, XFER_RESULT_SUCCESS,
                true);
      }
      break;

    case PORT_STATUS_CHANGE_EVENT:
      psc_event = event_data.psc_event;
      rh_params = handle_psceg_event(psc_event);

      /* RH port id should be always less than maximum supported port */
      if ((rh_params.rhport < 1U) || (rh_params.rhport >
              xhci_handle.xhc_cap_ptr->hcsparams1_params.max_ports)) {
        break;
      }
      if (rh_params.dev_attach_flag == 1) {
        hcd_event_device_attach(rh_params.rhport, in_isr);
        update_device_rh_params(&xhci_handle, rh_params);
      } else if (rh_params.dev_attach_flag == -1) {
        hcd_event_device_remove(rh_params.rhport, in_isr);
      } else {
        /* Nothing to be handled for tinyusb stack */
      }
      break;

    case COMMAND_COMPLETION_EVENT:
      cc_event = event_data.cc_event;
      xhci_command_event_complete(cc_event);
      break;

    default: /* do nothing */
      break;
  }

}

#endif
