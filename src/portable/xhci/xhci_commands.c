/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Low level driver implementation for SoC FPGA USB3.1 XHCI controller.
 * Commands sub-module.
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

#include "host/hcd.h"
#include "xhci_commands.h"
#include "xhci_doorbell.h"

xhci_trb_t *get_cmdring_enq_ptr(xcr_command_ring_t *cmd_ring) {
  xhci_trb_t *enq_ptr = cmd_ring->xcr_enqueue_ptr;
  if ((enq_ptr == NULL) || (cmd_ring == NULL)) {
    return NULL;
  }
  volatile uint32_t c_bit;

  while (true) {
    if (is_link_trb(enq_ptr) == 1) {
      enq_ptr = get_next_trb_segment(enq_ptr, &cmd_ring->xcr_ccs_flag);
    }
    c_bit = (enq_ptr->control & 0x00000001U);
    if (c_bit == cmd_ring->xcr_ccs_flag) {
      enq_ptr = enq_ptr + 1;
    } else {
      break;
    }
  }

  cmd_ring->xcr_cmd_trb = enq_ptr;
  return enq_ptr;
}

void set_device_address(struct xhci_data *xhci_ptr) {
  uint32_t cmd_ctrl_flags;
  xhci_trb_t *enq_ptr;

  enq_ptr = get_cmdring_enq_ptr(xhci_ptr->xcr_ring);
  if (enq_ptr == NULL) {
    return;
  }

  enq_ptr->buffer = (uint64_t)xhci_ptr->ip_ctx;
  enq_ptr->status = 0U;

  cmd_ctrl_flags = ((uint32_t) xhci_ptr->dev_data.slot_id << SLOT_ID_FIELD);
  cmd_ctrl_flags |= (ADDRESS_DEVICE_CMD << TRB_FIELD);
  cmd_ctrl_flags |= xhci_ptr->xcr_ring->xcr_ccs_flag;
  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xhci_ptr->xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  /* the controller reads the input context when it executes the command */
  hcd_dcache_clean(xhci_ptr->ip_ctx, sizeof(xhci_ip_device_context_t));

  ring_xhci_host_db();
}

void reset_command_ring(xcr_command_ring_t *xcr_ring) {
  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  uint32_t crcr_addr;

  /* first stop the command ring operation */
  xhci->crcr_lo.cs = 1U;

  crcr_addr = ((uint32_t)(uintptr_t) xcr_ring->xcr_dequeue_ptr &
          0xffffffffU);
  xhci->crcr_lo.value = crcr_addr;
  xhci->crcr_hi.value =
          (uint32_t) ((uintptr_t) xcr_ring->xcr_dequeue_ptr >> 32);
}

void enable_slot_command(xcr_command_ring_t *xcr_ring) {
  xhci_trb_t *enq_ptr;
  uint32_t cmd_ctrl_flags;

  enq_ptr = get_cmdring_enq_ptr(xcr_ring);
  if (enq_ptr == NULL) {
    return;
  }

  cmd_ctrl_flags = ((uint32_t) ENABLE_SLOT_CMD << TRB_FIELD);
  cmd_ctrl_flags |= xcr_ring->xcr_ccs_flag;

  /* no parameters: clear what an earlier command in this ring slot left there */
  enq_ptr->buffer = 0U;
  enq_ptr->status = 0U;
  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  /* call doorbell register */
  ring_xhci_host_db();

}
void disable_slot_command(xcr_command_ring_t *xcr_ring, uint32_t slotid) {
  xhci_trb_t *enq_ptr;
  uint32_t cmd_ctrl_flags;

  enq_ptr = get_cmdring_enq_ptr(xcr_ring);
  if (enq_ptr == NULL) {
    return;
  }

  cmd_ctrl_flags = ((uint32_t) DISABLE_SLOT_CMD << TRB_FIELD);
  cmd_ctrl_flags |= (slotid << SLOTID_FIELD);
  cmd_ctrl_flags |= xcr_ring->xcr_ccs_flag;

  /* no parameters: clear what an earlier command in this ring slot left there */
  enq_ptr->buffer = 0U;
  enq_ptr->status = 0U;
  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  /* call doorbell register */
  ring_xhci_host_db();
}

void configure_endpoint(struct xhci_data *xhci_ptr) {
  uint32_t cmd_ctrl_flags;
  xhci_trb_t *enq_ptr;

  enq_ptr = get_cmdring_enq_ptr(xhci_ptr->xcr_ring);
  if ((enq_ptr == NULL) || (xhci_ptr == NULL)) {
    return;
  }

  enq_ptr->buffer = (uint64_t)xhci_ptr->ip_ctx;
  enq_ptr->status = 0U;

  cmd_ctrl_flags = 0;
  cmd_ctrl_flags |= ((uint32_t) xhci_ptr->dev_data.slot_id << SLOT_ID_FIELD);
  cmd_ctrl_flags |= ((uint32_t) CONFIGURE_ENDPOINT_CMD << TRB_FIELD);
  cmd_ctrl_flags |= xhci_ptr->xcr_ring->xcr_ccs_flag;

  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xhci_ptr->xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  /* the controller reads the input context when it executes the command */
  hcd_dcache_clean(xhci_ptr->ip_ctx, sizeof(xhci_ip_device_context_t));

  ring_xhci_host_db();
}

static void stop_endpoint_command(xcr_command_ring_t *xcr_ring, uint8_t slot_id) {
  uint32_t cmd_ctrl_flags;
  xhci_trb_t *enq_ptr;

  enq_ptr = get_cmdring_enq_ptr(xcr_ring);
  if (enq_ptr == NULL) {
    return;
  }

  enq_ptr->buffer = 0U;
  enq_ptr->status = 0U;

  cmd_ctrl_flags = 0;
  cmd_ctrl_flags |= ((uint32_t) slot_id << SLOT_ID_FIELD);
  cmd_ctrl_flags |= ((uint32_t) 1U << SP_BIT_FIELD);
  cmd_ctrl_flags |= ((uint32_t) 1U << ENDPOINT_ID_FIELD);
  cmd_ctrl_flags |= ((uint32_t) STOP_ENDPOINT_CMD << TRB_FIELD);
  cmd_ctrl_flags |= xcr_ring->xcr_ccs_flag;

  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  ring_xhci_host_db();
}

void update_ep_transfer_ring(xcr_command_ring_t *xcr_ring, uint8_t slot_id, xhci_trb_t *xtr_ring) {
  uint32_t cmd_ctrl_flags;
  xhci_trb_t *enq_ptr;
  if (xtr_ring == NULL) {
    return;
  }
  /*
   * first stop the endpoint using stop endpoint command xhci_trb_t
   * Then update the TR pointer
   */
  stop_endpoint_command(xcr_ring, slot_id);

  enq_ptr = get_cmdring_enq_ptr(xcr_ring);

  enq_ptr->buffer = (uint64_t)xtr_ring;
  enq_ptr->status = 0U;

  cmd_ctrl_flags = 0;
  cmd_ctrl_flags |= ((uint32_t) slot_id << SLOT_ID_FIELD);
  cmd_ctrl_flags |= ((uint32_t) 1U << ENDPOINT_ID_FIELD);
  cmd_ctrl_flags |= ((uint32_t) SET_TR_DEQUEUE_PTR_CMD << TRB_FIELD);
  cmd_ctrl_flags |= xcr_ring->xcr_ccs_flag;

  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  ring_xhci_host_db();
}

void evaluate_endpoint(struct xhci_data *xhci_ptr) {
  uint32_t cmd_ctrl_flags = 0U;
  const uint8_t slotid = xhci_ptr->dev_data.slot_id;
  xhci_trb_t *enq_ptr;

  if (xhci_ptr == NULL) {
    return;
  }

  enq_ptr = get_cmdring_enq_ptr(xhci_ptr->xcr_ring);

  enq_ptr->buffer = (uint64_t)xhci_ptr->ip_ctx;
  enq_ptr->status = 0U;

  cmd_ctrl_flags |= ((uint32_t) slotid << SLOT_ID_FIELD);
  cmd_ctrl_flags |= ((uint32_t) EVALUATE_CONTEXT_CMD << TRB_FIELD);
  cmd_ctrl_flags |= xhci_ptr->xcr_ring->xcr_ccs_flag;
  enq_ptr->control = cmd_ctrl_flags;

  hcd_dcache_clean(xhci_ptr->xcr_ring->xcr_enqueue_ptr,
          (uint32_t) XHCI_CR_TRB_LEN * sizeof(xhci_trb_t));

  /* the controller reads the input context when it executes the command */
  hcd_dcache_clean(xhci_ptr->ip_ctx, sizeof(xhci_ip_device_context_t));

  ring_xhci_host_db();
}

#endif
