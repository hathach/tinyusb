/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Low level driver implementation for SoC FPGA USB3.1 XHCI controller.
 * Context sub-module.
 */

/*
 * xHCI are data structures that are associated with a device which stores the state information.
 *
 * Following are the xHCI context structures
 *
 *  -> Device context
 *  -> Slot context
 *  -> Endpoint context
 *  -> Input Context
 *      -> Input Control Context
 *  -> Output Context
 *
 * Each device has its own associated context structures. xHCI implements the DCBAA structure
 * to associate a device slot with the associated device context data structure.
 * The DCBAA structure can be indexed by the device slot ID.
 *
 *           DCBAA
 *       +-----------+
 *       |   Slot 0  |------------------->+------------------+
 *       +-----------+                    |  sractchpad buf  |
 *       |   Slot 1  |                    +------------------+
 *       +-----------+------------------->+------------------+
 *       |    ...    |                    |   Slot Context   |
 *       +-----------+                    +------------------+             +---------------+
 *       |   Slot n  |                    |  Endpoint 0 (bi) |------------>| transfer ring |
 *       +-----------+                    +------------------+             +---------------+
 *                                        | Endpoint 1 (out) |                    .
 *                                        +------------------+                    .
 *                                        | Endpoint 1 (in)  |                    .
 *                                        +------------------+                    .
 *                                        |       ...        |                    .
 *                                        +------------------+             +---------------+
 *                                        | Endpoint 15 (in) |------------>| transfer ring |
 *                                        +------------------+             +---------------+
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

#include "host/hcd.h"
#include "xhci.h"
#include "xhci_endpoints.h"
#include "xhci_context.h"

//--------------------------------------------------------------------+
// Context memory
//--------------------------------------------------------------------+
// Statically allocated in cached memory (xHCI 1.2, table 6-1: 64-byte aligned,
// must not cross a page boundary). Each is aligned to a power of two not
// smaller than its size, so it stays within one 4 KB page.
// - DCBAA and input context: written by the CPU, read by the controller.
//   Written back (hcd_dcache_clean) before the controller uses them.
// - Output context: written by the controller. Invalidated
//   (hcd_dcache_invalidate) before the CPU reads it.
// - EP0 transfer ring: see init_ring_segment() and xhci_endpoints.c.
CFG_TUH_MEM_SECTION static struct xhci_device_context_array _dcbaa TU_ATTR_ALIGNED(2048);
CFG_TUH_MEM_SECTION static xhci_op_device_context_t _op_ctx TU_ATTR_ALIGNED(2048);
CFG_TUH_MEM_SECTION static xhci_ip_device_context_t _ip_ctx TU_ATTR_ALIGNED(4096);
CFG_TUH_MEM_SECTION static xhci_trb_t _ep0_ring[EP_TRB_SEG_LENGTH]
    TU_ATTR_ALIGNED(EP_TRB_SEG_LENGTH * sizeof(xhci_trb_t));

TU_VERIFY_STATIC(sizeof(_dcbaa) <= 2048, "DCBAA must fit its alignment");
TU_VERIFY_STATIC(sizeof(_op_ctx) <= 2048, "output context must fit its alignment");
TU_VERIFY_STATIC(sizeof(_ip_ctx) <= 4096, "input context must fit its alignment");

int alloc_xhci_contexts(struct xhci_data *xhci_ptr) {
  xhci_ptr->xcr_ring = get_command_ring();
  (void) alloc_input_device_context(xhci_ptr);
  (void) alloc_output_device_context(xhci_ptr);

  TU_LOG3("xHCI contexts allocated successfully\r\n");
  return 0;
}

void deallocate_xhci_context(struct xhci_data *xhci_ptr) {
  const uint32_t slotid = xhci_ptr->dev_data.slot_id;

  /* remove the output context address from dcbaa */
  xhci_ptr->dcbaa->dev_context_ptrs[slotid] = 0UL;
  hcd_dcache_clean(&xhci_ptr->dcbaa->dev_context_ptrs[slotid], sizeof(uint64_t));

  /* the transfer rings are static and are re-initialized on next enumeration */
  xhci_ptr->msc_eps.ep_out.ep_tr_enq_ptr = NULL;
  xhci_ptr->msc_eps.ep_in.ep_tr_enq_ptr = NULL;
  xhci_ptr->ep0.ep_tr_enq_ptr = NULL;

  /* clear input and output context data structures */
  tu_memclr(xhci_ptr->op_ctx, sizeof(xhci_op_device_context_t));
  hcd_dcache_clean_invalidate(xhci_ptr->op_ctx, sizeof(xhci_op_device_context_t));
  tu_memclr(xhci_ptr->ip_ctx, sizeof(xhci_ip_device_context_t));
  hcd_dcache_clean(xhci_ptr->ip_ctx, sizeof(xhci_ip_device_context_t));

  xhci_ptr->dev_data.slot_id = 0U;
  xhci_ptr->dev_data.rh_port = 0U;
  TU_LOG3("xHCI contexts deallocated successfully\r\n");
}

int init_xhci_context_params(struct xhci_data *xhci_ptr) {
  /* Initialize all device parameters to 0 */
  xhci_ptr->dev_data.slot_id = 0U;
  xhci_ptr->dev_data.dev_addr = 0U;
  xhci_ptr->dev_data.dev_speed = 0U;
  xhci_ptr->dev_data.rh_port = 0U;

  if (alloc_dcbaa(xhci_ptr) != 0) {
    return -1;
  }

  if (xhci_crcr_init(xhci_ptr->xcr_ring) != 0) {
    return -1;
  }

  if (init_xhc_event_ring(xhci_ptr) != 0) {
    return -1;
  }

  return 0;
}

/**
 * @brief function to set up the input context and initialize it to 0
 */
int alloc_input_device_context(struct xhci_data *xhci_ptr) {
  xhci_ptr->ip_ctx = &_ip_ctx;
  tu_memclr(&_ip_ctx, sizeof(_ip_ctx));
  hcd_dcache_clean(&_ip_ctx, sizeof(_ip_ctx));
  return 0;
}

int init_input_device_context(struct xhci_data *xhci_ptr) {
  xhci_ip_device_context_t *input_ctx = xhci_ptr->ip_ctx;

  uint64_t ep0_max_pkt_size = 0UL;
  uint8_t dev_speed;
  uint8_t rh_port;
  uint8_t context_entries;
  uint64_t add_flags = 0UL;
  int ret = 0;
  xhci_trb_t *xep0_tr_ptr;

  /*
   * Input Control Context
   * Select A0, A1 flags
   */
  add_flags = (DCI_SLOT_CONTEXT << SLOT_CONTEXT_POS);
  add_flags |= (EP0_DCI <<  EP0_DCI_POS);
  input_ctx->xi_context.xic_context_flags = ((uint64_t)add_flags << 32);

  /*
   * Slot contexts
   * Context Entries -> 1
   * Speed -> 3 ( from PORTSC PLS bits )
   * RH port number -> 1
   */
  dev_speed = xhci_ptr->dev_data.dev_speed;
  rh_port = xhci_ptr->dev_data.rh_port;

  switch (dev_speed) {
    case 4:
      TU_LOG1("xHCI - SS device attached\r\n");
      ep0_max_pkt_size = EP0_MAX_PKT_SIZE_SS;
      break;
    case 3:
      TU_LOG1("xHCI - HS device attached\r\n");
      ep0_max_pkt_size = EP0_MAX_PKT_SIZE_HS;
      break;
    case 2:
      TU_LOG1("xHCI - LS device attached\r\n");
      ep0_max_pkt_size = EP0_MAX_PKT_SIZE_FS;
      break;
    case 1:
      TU_LOG1("xHCI - FS device attached\r\n");
      ep0_max_pkt_size = EP0_MAX_PKT_SIZE_LS;
      break;
    default:
      /* resource unavalable, try again */
      TU_LOG1("XHCI - Device enumeration failed\r\n");
      ret = -1;
      break;
  }

  if (ret != 0) {
    return ret;
  }

  /* Update the slot context fields */

  /*get the context entry field for the control endpoint */
  context_entries = get_ep_dci(0U);

  input_ctx->xs_context.xsc_info1 = ((uint64_t)dev_speed << 20);
  input_ctx->xs_context.xsc_info1 |= ((uint64_t)context_entries << 27);
  input_ctx->xs_context.xsc_info1 |= ((uint64_t)rh_port << 48);

  /*
   * Endpoint Contexts
   * EP Type -> 4 ( Control )
   * Max Packet Size -> 8 ( for LS )
   * Cerr -> 3
   * TR Dequeue pointer
   * DCS -> 1
   * Avg. TRB Length -> 8
   */
  xep0_tr_ptr = init_ring_segment(_ep0_ring, EP_TRB_SEG_LENGTH);

  input_ctx->xe_context[0].xec_info = ((uint64_t)CONTROL << 35);
  input_ctx->xe_context[0].xec_info |= ((uint64_t)ep0_max_pkt_size <<
          EP_CTX_MAX_PKT_SIZE_POS);
  input_ctx->xe_context[0].xec_info |= ((uint64_t)3U << 33);

  input_ctx->xe_context[0].xec_dequeue = (uint64_t)xep0_tr_ptr;
  input_ctx->xe_context[0].xec_dequeue |= EP0_CCS_FLAG;

  input_ctx->xe_context[0].xec_info2 = EP_DEFAULT_TRB_LEN;

  xhci_ptr->ep0.ep_addr = 0x00U;
  xhci_ptr->ep0.ep_index = 1U;
  xhci_ptr->ep0.pcs_flag = 1U;
  xhci_ptr->ep0.ep_type = CONTROL;
  xhci_ptr->ep0.ep_tr_enq_ptr = xep0_tr_ptr;

  return 0;
}

int alloc_output_device_context(struct xhci_data *xhci_ptr) {
  xhci_ptr->op_ctx = &_op_ctx;
  tu_memclr(&_op_ctx, sizeof(_op_ctx));
  /* no dirty lines may remain: their eviction would overwrite controller data */
  hcd_dcache_clean_invalidate(&_op_ctx, sizeof(_op_ctx));

  return 0;
}

void init_xhc_endpoint_context(struct xhci_data *xhci, xhci_ep_type_t ep_type) {
  usb_endpoint_descriptor_t *ep_desc;
  xhci_trb_t *tr_ptr;
  uint8_t pcs_flag;
  uint8_t ep_index;

  if (ep_type == BULK_OUT) {
    ep_desc = &xhci->msc_eps.ep_out.ep_desc;
    pcs_flag = xhci->msc_eps.ep_out.pcs_flag;
    ep_index = xhci->msc_eps.ep_out.ep_index;
    tr_ptr = xhci->msc_eps.ep_out.ep_tr_enq_ptr;
  }

  /* ep_type = BULK_IN */
  else {
    ep_desc = &xhci->msc_eps.ep_in.ep_desc;
    pcs_flag = xhci->msc_eps.ep_in.pcs_flag;
    ep_index = xhci->msc_eps.ep_in.ep_index;
    tr_ptr = xhci->msc_eps.ep_in.ep_tr_enq_ptr;
  }

  if (ep_desc == NULL) {
    return;
  }

  xhci->ip_ctx->xe_context[ep_index].xec_info = ((uint64_t)ep_type << 35);
  xhci->ip_ctx->xe_context[ep_index].xec_dequeue = (uint64_t)tr_ptr;
  xhci->ip_ctx->xe_context[ep_index].xec_dequeue |= pcs_flag;

  /* packet size */
  xhci->ip_ctx->xe_context[ep_index].xec_info |=
          ((uint64_t)ep_desc->wMaxPacketSize << EP_CTX_MAX_PKT_SIZE_POS);

  /* Max Burst Size: the SuperSpeed endpoint companion bMaxBurst, 0 for other speeds */
  xhci->ip_ctx->xe_context[ep_index].xec_info |= ((uint64_t)
          ((ep_type == BULK_OUT) ? xhci->msc_eps.ep_out.max_burst : xhci->msc_eps.ep_in.max_burst) <<
          EP_CTX_MAX_BURST_POS);

  /* Cerr = 3 */
  xhci->ip_ctx->xe_context[ep_index].xec_info |= ((uint64_t)3U << 33);
}

int alloc_dcbaa(struct xhci_data *xhci_ptr) {
  xhci_ptr->dcbaa = &_dcbaa;
  tu_memclr(&_dcbaa, sizeof(_dcbaa));
  hcd_dcache_clean(&_dcbaa, sizeof(_dcbaa));

  volatile xhci_regs_t *xhci =
          (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  const uint64_t dcbaa = (uint64_t)(uintptr_t) xhci_ptr->dcbaa;

  xhci->dcbaap_lo.value = (uint32_t) dcbaa;
  xhci->dcbaap_hi.value = (uint32_t) (dcbaa >> 32);
  TU_LOG2("xHCI DCBAA register updated\r\n");

  return 0;
}

void update_dcbaa_entry(struct xhci_data *xhci_ptr) {
  const uint32_t slotid = xhci_ptr->dev_data.slot_id;
  xhci_ptr->dcbaa->dev_context_ptrs[slotid] = (uint64_t)xhci_ptr->op_ctx;
  hcd_dcache_clean(&xhci_ptr->dcbaa->dev_context_ptrs[slotid], sizeof(uint64_t));
}

void update_xhc_slot_context(struct xhci_data *xhci_ptr, uint8_t ep_dci) {
  /* Context Entries: index of the last valid endpoint context in the slot */
  const uint8_t cur_entries = (uint8_t) ((xhci_ptr->ip_ctx->xs_context.xsc_info1 >>
          SLOT_CONTEXT_ENTRIES_POS) & 0x1FU);
  const uint8_t context_entry_val = (ep_dci > cur_entries) ? ep_dci : cur_entries;
  uint64_t add_flags = 0UL;

  /* add the slot context and only the endpoint being opened */
  add_flags |= (DCI_SLOT_CONTEXT << SLOT_CONTEXT_POS);
  add_flags |= (uint64_t)1UL << ep_dci;

  xhci_ptr->ip_ctx->xi_context.xic_context_flags = (add_flags << 32);

  xhci_ptr->ip_ctx->xs_context.xsc_info1 &= SLOT_CONTEXT_ENTRIES_MSK;
  xhci_ptr->ip_ctx->xs_context.xsc_info1 |= ((uint64_t)context_entry_val <<
          SLOT_CONTEXT_ENTRIES_POS);
}

void display_xhci_device_params(struct xhci_device_data *dev_data) {
  char const *dev_speed[] = {"Null", "Full Speed", "Low Speed", "High Speed", "Super Speed"};

  TU_LOG2("Device address : %d\r\n", dev_data->dev_addr);
  TU_LOG2("Device Slot: %d\r\n", dev_data->slot_id);
  TU_LOG2("Device rh port: %d\r\n", dev_data->rh_port);
  TU_LOG2("Device speed : %s\r\n", (dev_data->dev_speed < TU_ARRAY_SIZE(dev_speed)) ?
          dev_speed[dev_data->dev_speed] : "Unknown");

  /* Suppressing unused variable warning when not using TU_LOG2 logs. */
  (void)dev_data;
  (void)dev_speed;
}

void update_device_slot_id(struct xhci_device_data *dev_data, uint8_t slot_id) {
  dev_data->slot_id = slot_id;
}

void update_device_address(struct xhci_data *xhci_ptr) {
  xhci_ptr->dev_data.dev_addr = get_xhc_device_address(xhci_ptr);
}

uint8_t get_xhc_device_address(struct xhci_data *xhci_ptr) {
  uint8_t daddr = 0;

  /* written by the controller on the address device command */
  hcd_dcache_invalidate(&xhci_ptr->op_ctx->slot_context, sizeof(xhci_slot_context_t));

  daddr = (uint8_t) ((xhci_ptr->op_ctx->slot_context.xsc_info2 >>
          DEV_ADDRESS_FIELD) & XHC_DEV_ADDR_MSK);

  return daddr;
}

void update_endpoint_packetsize(xhci_ip_device_context_t *ip_ctx,
        uint16_t max_pkt_size) {
  ip_ctx->xe_context[0].xec_info &= EP_CTX_MAX_PKT_SIZE_MSK;
  ip_ctx->xe_context[0].xec_info |= ((uint64_t)max_pkt_size <<
          EP_CTX_MAX_PKT_SIZE_POS);
}

void display_ip_context(xhci_ip_device_context_t *ip_ctx) {
  TU_LOG2(" Input control Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", ip_ctx->xi_context.xic_context_flags);

  TU_LOG2(" Slot Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", ip_ctx->xs_context.xsc_info1);
  TU_LOG2(" Field 2 : %lx\r\n", ip_ctx->xs_context.xsc_info2);

  TU_LOG2(" Endpoint 0  Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", ip_ctx->xe_context[0].xec_info);
  TU_LOG2(" Field 2 : %lx\r\n", ip_ctx->xe_context[0].xec_dequeue);
  TU_LOG2(" Field 3 : %lx\r\n", ip_ctx->xe_context[0].xec_info2);

  (void)ip_ctx;
}

void display_op_context(xhci_op_device_context_t *op_ctx) {
  hcd_dcache_invalidate(op_ctx, sizeof(xhci_op_device_context_t));

  TU_LOG2(" Slot Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", op_ctx->slot_context.xsc_info1);
  TU_LOG2(" Field 2 : %lx\r\n", op_ctx->slot_context.xsc_info2);

  TU_LOG2(" Endpoint 0  Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", op_ctx->EP_0.xec_info);
  TU_LOG2(" Field 2 : %lx\r\n", op_ctx->EP_0.xec_dequeue);
  TU_LOG2(" Field 3 : %lx\r\n", op_ctx->EP_0.xec_info2);

  TU_LOG2(" Endpoint 1 OUT  Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", op_ctx->EP[0].xec_info);
  TU_LOG2(" Field 2 : %lx\r\n", op_ctx->EP[0].xec_dequeue);
  TU_LOG2(" Field 3 : %lx\r\n", op_ctx->EP[0].xec_info2);

  TU_LOG2(" Endpoint 2 IN Contexts \r\n");
  TU_LOG2(" Field 1 : %lx\r\n", op_ctx->EP[3].xec_info);
  TU_LOG2(" Field 2 : %lx\r\n", op_ctx->EP[3].xec_dequeue);
  TU_LOG2(" Field 3 : %lx \r\n", op_ctx->EP[3].xec_info2);

  (void)op_ctx;
}

#endif
