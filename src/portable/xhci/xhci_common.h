/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Header file for xHCI implementation
 */

#ifndef TUSB_XHCI_COMMON_H_
#define TUSB_XHCI_COMMON_H_

#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_types.h"
#include "xhci_socfpga.h"
#include "xhci.h"
#include "xhci_events.h"

#define XHCI_SPEED_SS    (4)
#define XHCI_QUEUE_SZ    (10U)

/*
 * @brief  deallocate all the usb3 port memory
 * @param[in] handle usb3 port reference handle
 */
void dealloc_usb_port(struct xhci_data *xhci_handle);

/*
 * @brief api to check whether the reset process has completed or not
 * @param[in] rhport portid of the correspondinf port
 * @return
 *  - true, if operation is successful,
 *  - false, if the operation fails
 */
bool usb_port_reset_end(uint8_t rhport);

/*
 * @brief  common usb api to reset the port
 * @param[in] rhport RH port number
 */
void reset_usb_port(uint8_t rhport);

/*
 * @brief  initialize the HCD queue
 * @return
 *  0, if initialization is successful,
 *  -1, in case of any failure
 */
int init_hcd_params(void);

/*
 * @brief release the command completion queue created by init_hcd_params()
 */
void deinit_hcd_params(void);

/*
 * @brief halt the controller and reset it from the usbh task, when a command or a control transfer could not be
 * stopped (defined in xhci.c)
 */
void xhci_controller_recover(void);

/*
 * @brief refuse (hold true) or accept again (hold false) commands and transfers, around a controller recovery
 */
void xhci_commands_hold(bool hold);
bool xhci_commands_held(void);

/*
 * @brief wait for the command completio event
 * @param[in] xhci_ptr reference to xhci context data structure
 * @param[in[ type to specify the type of command completed by xHCI
 * @return
 *  - NO_ERROR, if command is executed succssfully
 *  - -1, if command completion event reports failure or the command did not complete in time
 */
int wait_for_command_completion_event(struct xhci_data *xhci_ptr, int type);

/*
 * @brief  notify about the completion of command ring operation
 * @param[in] command completion event params
 */
void xhci_command_event_complete(xcc_event_t event);

#endif  /* TUSB_XHCI_COMMON_H_ */
