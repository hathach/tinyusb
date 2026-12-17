/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Header file for Doorbell sub-module of SoC FPGA USB3.1 XHCI low level driver
 */

#ifndef TUSB_XHCI_DOORBELL_H_
#define TUSB_XHCI_DOORBELL_H_

#include "xhci.h"

#define XHCI_DB_REG_SIZE         (4U)                           /* !< Doorbell register size */
#define XHCI_DB_EP0_TARGET       (0x1U)                         /* !< doorbell target for endpoint 0 transfers */

#define XHCI_COMMAND_DOORBELL    (0U << USB3_DB_DB_TARGET_POS)  /* !< Doorbell target for command ring */

/*
 * @brief ring the XHCI host controller command doorbell
 */
void ring_xhci_host_db(void);

/*
 * @brief ring the XHCI host controller Endpoint 0 doorbell
 * @param[in] op_regs reference to operation register structure
 * @param[in] slot_id device slot, as returned by Enable Slot
 */
void ring_xhci_ep0_db(xhci_oper_reg_params_t *op_regs, uint8_t slot_id);

/*
 * @brief ring the XHCI host controller doorbell
 * @param[in] op_regs reference to operation register structure
 * @param[in] slot_id device slot, as returned by Enable Slot
 * @param[in] db_target  doorbell target to ring
 */
void ring_xhci_ep_doorbell(xhci_oper_reg_params_t *op_regs, uint8_t slot_id, uint8_t db_target);

#endif  /* TUSB_XHCI_DOORBELL_H_ */
