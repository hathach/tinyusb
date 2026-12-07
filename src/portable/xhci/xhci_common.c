/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Sourav Raj K K (sourav.raj@neurealm.com)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * HAL implementation for USB3
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include <common/tusb_types.h>
#include "tusb_config.h"
#include "xhci_commands.h"
#include "xhci_events.h"
#include "xhci_common.h"
#include "host/hcd.h"

#define XHCI_SPEED_SS    (4)
#define XHCI_QUEUE_SZ    (10U)

/* tinyusb specific queue initialization method */
OSAL_QUEUE_DEF(usbh_int_set, xhci_event_params, XHCI_QUEUE_SZ, xcc_event_t);

static QueueHandle_t xhci_queue;

void dealloc_usb_port(struct xhci_data *xhci_handle) {
  deallocate_xhci_context(xhci_handle);
}

int init_hcd_params(void) {
  xhci_queue = osal_queue_create(&xhci_event_params);
  if (xhci_queue == NULL) {
    TU_LOG1("Error in creating queue !!!\r\n");
    return -ENOMEM;
  }
  return 0;
}

int wait_for_command_completion_event(struct xhci_data *xhci_ptr, int type) {
  xcc_event_t event = {0};
  while (true) {
    if (osal_queue_receive(xhci_queue, &event, UINT32_MAX) == pdTRUE) {
      TU_LOG2("CC event values are\r\n");
      TU_LOG2("pointer   : %lx\r\n", event.cmd_trb_ptr);
      TU_LOG2("Status field  : %x\r\n", event.status_field);
      TU_LOG2("Control fields : %x\r\n", event.control_field);
      break;
    }
  }

  if (((event.status_field & 0xff000000U) >> 24) != 1U) {
    return -1;
  }

  switch (type) {
    case ENABLE_SLOT_CMD:
      /* Get slot id from the CC event trb */
      update_device_slot_id(&xhci_ptr->dev_data,
              (uint8_t) ((event.control_field & 0xff000000U) >> 24));
      break;

    default: /*do nothing*/
      break;
  }

  xhci_ptr->xcr_ring->xcr_dequeue_ptr = (xhci_trb_t*) (event.cmd_trb_ptr);

  return 0;
}

void xhci_command_event_complete(xcc_event_t event) {
  // isr flag is 0
  (void) osal_queue_send(xhci_queue, &event, 1);
}

#endif
