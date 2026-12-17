/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Low level driver implementation for SoC FPGA USB3.1 XHCI controller.
 * Rings sub-module.
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

#include "host/hcd.h"
#include "xhci.h"

//--------------------------------------------------------------------+
// xHCI Rings
//--------------------------------------------------------------------+
/*
 * xHCI rings are implemented with the help of TRB ( Transfer Request Block ). A TRB is the
 * basic data storage unit of the xhci controller. TRB is owned either by the producer/consumer.
 * The producer is responsible for creating a TRB, while consumer is responsible for the
 * consumption of the trb.
 *
 *  xHCI rings are classified as :
 *
 *       -> Command Ring
 *              Command ring is used to send any xHCI specific commands to the controller. Here, the
 *              SW is the producer and xHCI is the consumer.
 *       -> Event Ring
 *              xHCI reports the status of all the events via the event ring. SW is the consumer of
 *              this ring.
 *       -> Transfer Ring
 *              Transfer rings are associated with endpoints to carry out transfers.
 */

//--------------------------------------------------------------------+
// Ring memory
//--------------------------------------------------------------------+
// The rings are statically allocated in cached memory. The CPU writes back
// (hcd_dcache_clean) every TRB it produces before ringing a doorbell, and
// invalidates (hcd_dcache_invalidate) every TRB the controller produces before
// reading it. Each segment is aligned to its own size, so it never crosses a
// 64 KB boundary (xHCI 1.2, table 6-1).
#define XHCI_SEG_ALIGN(trb_len) ((trb_len) * sizeof(xhci_trb_t))

static xcr_command_ring_t _cmd_ring;
CFG_TUH_MEM_SECTION static xhci_trb_t _cmd_ring_seg[XHCI_CR_TRB_LEN]
    TU_ATTR_ALIGNED(XHCI_SEG_ALIGN(XHCI_CR_TRB_LEN));
CFG_TUH_MEM_SECTION static xhci_trb_t _event_ring_seg[XHCI_EVENT_RING_SEG_LENGTH]
    TU_ATTR_ALIGNED(XHCI_SEG_ALIGN(XHCI_EVENT_RING_SEG_LENGTH));
CFG_TUH_MEM_SECTION static xhci_erst_entry_t _erst[XHCI_EVENT_RING_TABLE_SZ] TU_ATTR_ALIGNED(64);

int xhci_crcr_init(xcr_command_ring_t *xcr_ring) {
  volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;

  xcr_ring->xcr_dequeue_ptr = init_ring_segment(_cmd_ring_seg, XHCI_CR_TRB_LEN);

  xcr_ring->xcr_enqueue_ptr = xcr_ring->xcr_dequeue_ptr;
  xcr_ring->xcr_ccs_flag = XHCI_CR_CCS_FLAG;

  xhci->crcr_lo.value =
          (((uint32_t)(uintptr_t)xcr_ring->xcr_dequeue_ptr) &
           USB3_CRCR_LO_CMD_RING_PNTR_MASK) |
          (uint32_t) xcr_ring->xcr_ccs_flag;
  xhci->crcr_hi.value = (uint32_t)((uintptr_t) xcr_ring->xcr_dequeue_ptr >> 32);

  return 0;
}

int init_xhc_event_ring(struct xhci_data *xhci_ptr) {
  uint64_t ring_addr;
  uint64_t erdp_reg_val;
  uint64_t rt_base_addr;

  volatile xhci_runtime_regs_t *runtime;
  xer_event_ring_t *xer_ring;

  xer_ring = &xhci_ptr->xer_ring;

  rt_base_addr = xhci_ptr->op_regs.xhci_runtime_base;
  runtime = (volatile xhci_runtime_regs_t *)(uintptr_t) rt_base_addr;

  runtime->erstsz.value =
          (runtime->erstsz.value & ~(USB3_ERSTSZ_ERS_TABLE_SIZE_MASK)) |
          XHCI_EVENT_RING_TABLE_SZ;

  xer_ring->erst_ptr = _erst;
  tu_memclr(_erst, sizeof(_erst));

  xer_ring->xer_enqueue_ptr = _event_ring_seg;
  tu_memclr(_event_ring_seg, sizeof(_event_ring_seg));

  xer_ring->trb_count = XHCI_EVENT_RING_SEG_LENGTH;
  xer_ring->ccs = 1U;

  xer_ring->erst_ptr->seg_addr = (uint64_t)xer_ring->xer_enqueue_ptr;
  /* number of trbs in the segment */
  xer_ring->erst_ptr->seg_size = XHCI_EVENT_RING_SEG_LENGTH;
  xer_ring->erst_ptr->rsvd = 0U;

  /* write back before programming ERSTBA: the controller fetches the ERST when ERSTBA is written */
  hcd_dcache_clean(_erst, sizeof(_erst));
  hcd_dcache_clean(_event_ring_seg, sizeof(_event_ring_seg));

  /* ERDP first, to the first TRB of the segment, then ERSTBA (xHCI 4.9.4 initialization order) */
  ring_addr = (uint64_t) (xer_ring->xer_enqueue_ptr);
  erdp_reg_val = runtime->erdp_lo.value &
          ~(uint64_t) USB3_ERDP_LO_ERD_PNTR_MASK;
  erdp_reg_val |= ring_addr;
  runtime->erdp_lo.value = (uint32_t) erdp_reg_val;
  runtime->erdp_hi.value = (uint32_t) (ring_addr >> 32);

  ring_addr = (uint64_t)xer_ring->erst_ptr;
  runtime->erstba_lo.value =
          (uint32_t) (ring_addr & ~(0x3fUL));
  runtime->erstba_hi.value = (uint32_t) (ring_addr >> 32);

  TU_LOG3("Event Ring configured successfully\r\n");
  return 0;
}

xhci_trb_t *init_ring_segment(xhci_trb_t *seg, uint32_t trb_len) {
  xhci_trb_t *link_trb = seg + trb_len - 1;

  tu_memclr(seg, trb_len * sizeof(xhci_trb_t));

  /* link trb points to the first trb of the ring, with toggle cycle set */
  link_trb->buffer = (uint64_t)(uintptr_t)seg;
  link_trb->status = 0U;
  link_trb->control = (1U << 1) | ((uint32_t) LINK_TRB << 10);

  hcd_dcache_clean(seg, trb_len * sizeof(xhci_trb_t));

  return seg;
}

xcr_command_ring_t *get_command_ring(void) {
  tu_memclr(&_cmd_ring, sizeof(_cmd_ring));
  return &_cmd_ring;
}

int is_link_trb(xhci_trb_t *ptr) {
  uint32_t trb_id;

  trb_id = (ptr->control & 0xfc00U) >> 10;

  if (trb_id == LINK_TRB) {
    return 1;
  }

  return 0;
}

xhci_trb_t *get_next_trb_segment(xhci_trb_t *ptr, uint8_t *pcs_flag) {
  uint32_t link_ctrl = 0U;
  xhci_trb_t *next_seg_trb_ptr = NULL;

  xhci_trb_t *link_trb = ptr;

  link_ctrl = link_trb->control;
  link_ctrl &= ~(0x00000001U);
  link_ctrl |= (*pcs_flag);

  link_trb->control = link_ctrl;
  hcd_dcache_clean(link_trb, sizeof(xhci_trb_t));

  if ((link_trb->control & 0x00000002U) != 0U) {
    if (*pcs_flag != 0U) {
      *pcs_flag = 0U;
    } else {
      *pcs_flag = 1U;
    }
  }
  next_seg_trb_ptr = (xhci_trb_t *)link_trb->buffer;

  return next_seg_trb_ptr;
}

#endif
