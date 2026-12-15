/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Header file for Rings sub-module of SoC FPGA USB3.1 XHCI low level driver
 */

#ifndef TUSB_XHCI_RINGS_H_
#define TUSB_XHCI_RINGS_H_

#include <stdio.h>
#include <stdint.h>
#include "tusb_compiler.h"

#define XHCI_EVENT_RING_TABLE_SZ    1U

/*
 * @struct  xhci_trb_t
 * @brief   basic transfer request block for xhci controller
 * @note    refer to section 4.11.11 of xhci document
 */
typedef struct TU_ATTR_PACKED {
  uint64_t buffer;        /*!< Bits 0-63: TRB-specific parameters (e.g., buffer pointer, device address, etc.) */
  uint32_t status;        /*!< Bits 64-95: Status information (e.g., transfer length, completion code, etc.)*/
  uint32_t control;       /*!< Bits 96-127: TRB type, flags, and Cycle Bit */
} xhci_trb_t;

/*
 *@struct  xhci_event_segment_t
 *@brief   Event ring segment table
 */
typedef struct TU_ATTR_PACKED {
  uint64_t xes_addr;          /*!< store the address of event ring segment */
  uint16_t xes_size;          /*!< number of TRB supported by the ring */
  uint16_t xes_rsvd0;
  uint32_t xes_rsvd1;
} xhci_event_segment_t;

/*
 *@struct  xcr_command_ring_t
 *@brief   Command Ring for xhci
 */
typedef struct TU_ATTR_PACKED {
  xhci_trb_t *xcr_enqueue_ptr;    /* !< xhci command ring enqueue pointer*/
  xhci_trb_t *xcr_dequeue_ptr;    /* !< xhci command ring dequeue pointer*/
  uint8_t xcr_ccs_flag;           /* !< xhci command ring consumer cycle state flag*/
  xhci_trb_t *xcr_cmd_trb;        /* !< TRB of the last command issued, matched by its completion */

} xcr_command_ring_t;

/*
 * @struct  xhci_erst_entry_t
 * @brief   Event Ring Segment table Entry ( ERST)
 */
typedef struct TU_ATTR_PACKED {
  uint64_t seg_addr;      /* !< xhci event ring segment address*/
  uint32_t seg_size;      /* !< xhci event ring segment size */
  uint32_t rsvd;          /* reserved */
} xhci_erst_entry_t;

/*
 * @struct  xer_event_ring_t
 * @brief   xhci event ring
 */
typedef struct TU_ATTR_PACKED {
  uint32_t trb_count;         /*!< Number of trbs in the event ring */
  xhci_trb_t *xer_enqueue_ptr;    /*!< xhci event ring enqueue pointer*/
  xhci_erst_entry_t *erst_ptr;      /* !< reference to xhci event ring segment table */
  uint8_t ccs;                /*!< consumer cycle state: cycle bit of a valid event TRB */

} xer_event_ring_t;


/* XHCI operational register APIS */

/**
 * @brief  initialize XHCI command ring
 * @params[in] xcr_ring reference to XHCI command ring structure
 * @return
 *  0 on successful command ring initialisation
 *  -1 on failure
 */
int xhci_crcr_init(xcr_command_ring_t *xcr_ring);

/**
 * @brief  initialize a statically allocated ring segment for command/transfer
 *         rings: clear it, set the link trb back to the first trb and write
 *         the segment back from the data cache
 * @param[in] seg ring segment memory
 * @param[in] trb_len number of trbs in the segment
 * @return
 *  xhci_trb_t* reference to the first trb of the segment
 */
xhci_trb_t *init_ring_segment(xhci_trb_t *seg, uint32_t trb_len);

/**
 * @brief  get the cleared xhci command ring structure
 * @return
 *  xcr_command_ring_t* reference to command ring structure
 */
xcr_command_ring_t *get_command_ring(void);

/**
 * @brief  check whether the trb is a link trb or not
 * @params[in]  ptr reference to a trb structure
 * @return
 *   1 - if it is a link trb
 *   0 - if it is not a link trb
 */
int is_link_trb(xhci_trb_t *ptr);

/**
 * @brief  find the next segment of the transfer ring/command ring
 * @param[in] ptr reference to current trb segment
 * @param[in] pcs_flag reference to current segment pcs flag
 * @return xhci_trb_t* reference to new trb segment
 */
xhci_trb_t *get_next_trb_segment(xhci_trb_t *ptr, uint8_t *pcs_flag);

#endif /* TUSB_XHCI_RINGS_H_ */
