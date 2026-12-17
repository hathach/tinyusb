/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Low level driver implementation for SoC FPGA USB3.1 XHCI controller.
 * Events sub-module
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

#include "host/hcd.h"
#include "xhci_events.h"

static void erdp_register_update(xer_event_ring_t *xer_ring,
        volatile xhci_runtime_regs_t *runtime);

void display_event_trbs(struct xhci_data *xhci) {
  hcd_dcache_invalidate(xhci->xer_ring.xer_enqueue_ptr,
          (size_t) (XHCI_EVENT_RING_SEG_LENGTH * sizeof(xhci_trb_t)));
  for (int i = 0; i < 10; i++) {
    TU_LOG3(" ID --> %d\r\n", i);
    TU_LOG3(" Address : %p\r\n", &xhci->xer_ring.xer_enqueue_ptr[i]);
    TU_LOG3(" Buffer : %lx\r\n", xhci->xer_ring.xer_enqueue_ptr[i].buffer);
    TU_LOG3(" Status : %x\r\n", xhci->xer_ring.xer_enqueue_ptr[i].status);
    TU_LOG3(" Control : %x\r\n", xhci->xer_ring.xer_enqueue_ptr[i].control);
    TU_LOG3(" TRB Value is : %d\r\n",
            ((xhci->xer_ring.xer_enqueue_ptr[i].control) & 0xfc00U) >> 10);
  }
}

void update_device_rh_params(struct xhci_data *xhci_ptr,
        xhci_psceg_params_t rh_params) {
  xhci_ptr->dev_data.rh_port = (uint8_t) rh_params.rhport;
}

void update_device_dev_speed(struct xhci_data *xhci_ptr) {
  xhci_ptr->dev_data.dev_speed = get_xhc_port_speed(
          xhci_ptr->dev_data.rh_port);
}

uint8_t get_xhc_port_speed(uint8_t rhport) {
  xhci_oper_reg_params_t op_reg = get_xhci_op_registers();
  volatile xhci_portsc_20_t *portsc =
          (volatile xhci_portsc_20_t *)(uintptr_t)
          (op_reg.xhci_op_base + PORTSC_REG_OFFSET +
           (0x10U * ((uint64_t) rhport - 1UL)));

  return (uint8_t) ((portsc->value & USB3_PORTSC_20_PORTSPEED_MASK) >>
          USB3_PORTSC_20_PORTSPEED_POS);
}

/*
 * @note : Bit 0 of PORTSC register returns the device connect/disconnect
 * status
 */
bool xhci_port_status(uint8_t rhport) {
  xhci_oper_reg_params_t op_reg = get_xhci_op_registers();
  volatile xhci_portsc_20_t *portsc =
          (volatile xhci_portsc_20_t *)(uintptr_t)
          (op_reg.xhci_op_base + PORTSC_REG_OFFSET +
           (0x10U * ((uint64_t) rhport - 1UL)));

  /*Bit 0 gives attach/detach status */
  if ((portsc->value & USB3_PORTSC_20_CCS_MASK) != 0U) {
    return true;
  }
  return false;
}

/* reset the RH port */
void reset_xhci_port(uint8_t rhport) {
  xhci_oper_reg_params_t op_reg = get_xhci_op_registers();
  volatile xhci_portsc_20_t *portsc =
          (volatile xhci_portsc_20_t *)(uintptr_t)
          (op_reg.xhci_op_base + PORTSC_REG_OFFSET +
           (0x10U * ((uint64_t) rhport - 1UL)));

  /* neutral value: writing back the RW1C change bits or PED would clear or disable them */
  portsc->value = (portsc->value & ~PORTSC_CLEAR_FLAGS) | USB3_PORTSC_20_PR_MASK;
  TU_LOG3("xHCI port reset initiated on port : %d\r\n", rhport);
}

bool is_xhci_port_reset_end(uint8_t rhport) {
  volatile xhci_portsc_20_t *portsc;
  uint32_t loop = 100U;

  xhci_oper_reg_params_t op_reg = get_xhci_op_registers();
  portsc = (volatile xhci_portsc_20_t *)(uintptr_t)
          (op_reg.xhci_op_base + PORTSC_REG_OFFSET +
           (0x10U * ((uint64_t) rhport - 1UL)));
  do {
    if ((portsc->value & USB3_PORTSC_20_PR_MASK) == 0U) {
      break;
    }

    loop--;
    osal_task_delay(10);
  }  while (loop > 0U);

  if (loop == 0U) {
    TU_LOG1("usb3 port reset failure\r\n");
    return false;
  }

  TU_LOG3("xHCI port reset completede on port : %d\r\n", rhport);
  return true;
}

bool xhc_event_pending(struct xhci_data *xhci_ptr) {
  volatile xhci_runtime_regs_t *runtime = (volatile xhci_runtime_regs_t *)(uintptr_t)
          xhci_ptr->op_regs.xhci_runtime_base;
  uint64_t erdp_addr = (((uint64_t) runtime->erdp_hi.value << 32) |
          runtime->erdp_lo.value) & ~UINT64_C(0xf);
  xhci_trb_t *event_trb = (xhci_trb_t *)(uint64_t)erdp_addr;

  hcd_dcache_invalidate(event_trb, sizeof(xhci_trb_t));
  return (event_trb->control & 0x1U) == xhci_ptr->xer_ring.ccs;
}

xhci_event_trb_t get_xhc_event(struct xhci_data *xhci_ptr) {
  uint64_t erdp_addr;
  volatile xhci_runtime_regs_t *runtime;
  xhci_event_trb_type_t trb_id;
  xhci_event_trb_t event = {0};

  /* decrement the event ring trb count */
  xhci_ptr->xer_ring.trb_count -= 1U;

  runtime = (volatile xhci_runtime_regs_t *)(uintptr_t)
          xhci_ptr->op_regs.xhci_runtime_base;
  erdp_addr = ((uint64_t) runtime->erdp_hi.value << 32) |
          runtime->erdp_lo.value;
  erdp_addr &= ~UINT64_C(0xf);

  hcd_dcache_invalidate((void *) erdp_addr, sizeof(xhci_trb_t));

  xhci_trb_t *event_trb = (xhci_trb_t *)(uint64_t)erdp_addr;

  trb_id = (xhci_event_trb_type_t)((event_trb->control & 0xfc00U) >> 10);

  if (trb_id == TRANSFER_EVENT) {
    event.tr_event.tr_trb_ptr = event_trb->buffer;
    event.tr_event.status_field = event_trb->status;
    event.tr_event.control_field = event_trb->control;
  } else if (trb_id == COMMAND_COMPLETION_EVENT) {
    event.cc_event.cmd_trb_ptr = event_trb->buffer;
    event.cc_event.status_field = event_trb->status;
    event.cc_event.control_field = event_trb->control;
  } else if (trb_id == PORT_STATUS_CHANGE_EVENT) {
    event.psc_event.buf = event_trb->buffer;
    event.psc_event.status_field = event_trb->status;
    event.psc_event.control_field = event_trb->control;
  } else if (trb_id == MFINDEX_WRAP_EVENT) {
    /* only the interrupt it raises is used (pending port changes are handled at the end of the interrupt handler) */
  } else {
    /* an event type the driver does not handle: skipped */
    TU_LOG2("xHCI: event TRB type %u ignored\r\n", (unsigned) trb_id);
  }
  erdp_register_update(&xhci_ptr->xer_ring, runtime);
  return event;
}

static void erdp_register_update(xer_event_ring_t *xer_ring,
        volatile xhci_runtime_regs_t *runtime) {
  uint32_t trb_count;
  uint64_t erdp_addr;

  trb_count = xer_ring->trb_count;

  if (trb_count == 0U) {
    erdp_addr = (uint64_t)xer_ring->xer_enqueue_ptr;
    /* reload the event ring trb count to initial value of EP_TRB_SEG_LENGTH */
    xer_ring->trb_count = XHCI_EVENT_RING_SEG_LENGTH;
    /* the controller flips the cycle bit it writes on every pass of the ring */
    xer_ring->ccs ^= 1U;
  } else {
    erdp_addr = ((uint64_t) runtime->erdp_hi.value << 32) |
            runtime->erdp_lo.value;
    erdp_addr += 0x10U;
  }
  /* EHB flag (write-1-to-clear): set on every update so the interrupter can assert again */
  erdp_addr |= 8UL;
  runtime->erdp_lo.value = (uint32_t) erdp_addr;
  runtime->erdp_hi.value = (uint32_t) (erdp_addr >> 32);
}

xhci_psceg_params_t handle_psceg_event(xpsc_event_t psc_event) {
  xhci_psceg_params_t port_params = { 0 };
  volatile xhci_portsc_20_t *portsc;

  uint8_t rhport = (uint8_t) ((psc_event.buf & 0xff000000UL) >> 24);

  // The Port ID comes from the controller: check it against the number of ports before its PORTSC is accessed.
  // An invalid one is reported as rhport 0, which the caller ignores.
  volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  if ((rhport < 1U) || (rhport > xhci->hcsparams1.maxports)) {
    return port_params;
  }

  xhci_oper_reg_params_t op_reg = get_xhci_op_registers();
  portsc = (volatile xhci_portsc_20_t *)(uintptr_t)
          (op_reg.xhci_op_base + PORTSC_REG_OFFSET +
           (0x10U * ((uint64_t) rhport - 1UL)));

  // Handle the port from one PORTSC snapshot and acknowledge only the change bits (CSC, PEC, WRC, OCC, PRC, PLC,
  // CEC) in it, then read it again for changes that arrived meanwhile: the port reports a new status change only
  // when a change bit is set with none left set, so one left set would hide the later attach and removal events.
  // The latest connect status is reported; the passes are bounded, as this runs in the interrupt handler.
  for (uint32_t pass = 0U; pass < 4U; pass++) {
    const uint32_t portsc_val = portsc->value;
    const uint32_t changes = portsc_val & PORTSC_CHANGE_FLAGS;
    if (changes == 0U) {
      break;
    }
    if ((changes & USB3_PORTSC_20_CSC_MASK) != 0U) {
      port_params.rhport = rhport;
      port_params.dev_attach_flag = ((portsc_val & USB3_PORTSC_20_CCS_MASK) != 0U) ? 1 : -1;
    }
    // neutral value with only the snapshot's change bits set: writing back PED or other RW1C bits would clear them
    portsc->value = (portsc_val & ~PORTSC_CLEAR_FLAGS) | changes;
  }

  // A connect change between a snapshot and its acknowledgement sets CSC again just before the acknowledgement clears
  // it: the change is then only visible in CCS. Report the connect status read after the acknowledgements, so a
  // removal (or attach) in that window is not lost.
  if (port_params.dev_attach_flag != 0) {
    port_params.dev_attach_flag = ((portsc->value & USB3_PORTSC_20_CCS_MASK) != 0U) ? 1 : -1;
  }

  // a change bit still set would keep the port from reporting new changes: the caller handles the port again
  if ((portsc->value & PORTSC_CHANGE_FLAGS) != 0U) {
    port_params.rhport = rhport;
    port_params.rescan = true;
  }

  return port_params;
}

void xhci_warm_reset(uint8_t rhport) {
  xhci_oper_reg_params_t op_reg = get_xhci_op_registers();
  volatile xhci_portsc_30_t *portsc;

  portsc = (volatile xhci_portsc_30_t *)(uintptr_t)
          (op_reg.xhci_op_base + PORTSC_REG_OFFSET +
           (0x10U * ((uint64_t) rhport - 1UL)));

  /* neutral value: writing back the RW1C change bits or PED would clear or disable them */
  portsc->value = (portsc->value & ~PORTSC_CLEAR_FLAGS) | USB3_PORTSC_30_WPR_MASK;
}

#endif
