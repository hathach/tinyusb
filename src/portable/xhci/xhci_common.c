/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * HAL implementation for USB3
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_XHCI)

#include <stdint.h>
#include "host/hcd.h"
#include "xhci_commands.h"
#include "xhci_events.h"
#include "xhci_common.h"

#define XHCI_SPEED_SS    (4)
#define XHCI_QUEUE_SZ    (10U)

/* xHCI gives commands no time bound; 5 s is the Linux xHCI driver's default command timeout */
#define XHCI_CMD_TIMEOUT_MS  (5000U)
/* wait for the Command Ring Stopped completion that follows an abort */
#define XHCI_CMD_STOP_TIMEOUT_MS  (100U)

/* tinyusb specific queue initialization method */
OSAL_QUEUE_DEF(usbh_int_set, xhci_event_params, XHCI_QUEUE_SZ, xcc_event_t);

static osal_queue_t xhci_queue;
// The controller is halted for a reset (xhci_controller_recover()): no command or transfer is accepted until then
static bool cmd_ring_lost = false;

void dealloc_usb_port(struct xhci_data *xhci_handle) {
  deallocate_xhci_context(xhci_handle);
}

int init_hcd_params(void) {
  xhci_queue = osal_queue_create(&xhci_event_params);
  if (xhci_queue == NULL) {
    TU_LOG1("Error in creating queue !!!\r\n");
    return -1;
  }
  return 0;
}

// Releases the command completion queue created by init_hcd_params(), so a later init creates it again
void deinit_hcd_params(void) {
  if (xhci_queue != NULL) {
    (void) osal_queue_delete(xhci_queue);
    xhci_queue = NULL;
  }
}

static inline uint32_t cc_event_code(xcc_event_t const *event) {
  return (event->status_field & 0xff000000U) >> 24;
}

/*
 * Abort the command the controller is still running (xHCI 4.6.1.2), so it cannot complete later
 * and interfere with the next command. The controller completes it as Command Aborted, stops the
 * ring at the next TRB and posts Command Ring Stopped; both completions are consumed here. The
 * next command restarts the ring with its doorbell.
 * Returns true only if the command is confirmed not to have taken effect: its own completion reported a failure
 * (Command Aborted or a rejection) before the ring stopped. A command that succeeded meanwhile, was never started (the
 * ring would run it on the next doorbell) or whose completion did not arrive leaves the controller state unknown.
 */
static bool abort_command(struct xhci_data *xhci_ptr, uint64_t cmd_trb) {
  volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;
  xcc_event_t event;

  // the time is measured, not counted in polls: a 1 ms delay can be 0 ticks, and then only yields
  xhci->crcr_lo.ca = 1U;
  const uint32_t abort_start = osal_time_millis();
  while (xhci->crcr_lo.crr != 0U) {
    if ((osal_time_millis() - abort_start) > XHCI_CMD_TIMEOUT_MS) {
      TU_LOG1("xHCI: command ring did not stop\r\n");
      return false;
    }
    osal_task_delay(1);
  }

  bool rejected = false;
  while (osal_queue_receive(xhci_queue, &event, XHCI_CMD_STOP_TIMEOUT_MS)) {
    if (event.cmd_trb_ptr == cmd_trb) {
      rejected = (cc_event_code(&event) != (uint32_t) EVENT_SUCCESS);
    } else if (cc_event_code(&event) == (uint32_t) COMMAND_RING_STOPPED) {
      xhci_ptr->xcr_ring->xcr_dequeue_ptr = (xhci_trb_t*) (event.cmd_trb_ptr);
      return rejected;
    } else {
      /* a stale completion of an earlier command: skip it */
    }
  }
  TU_LOG1("xHCI: no Command Ring Stopped completion\r\n");
  return false;
}

void xhci_commands_hold(bool hold) {
  cmd_ring_lost = hold;
}

bool xhci_commands_held(void) {
  return cmd_ring_lost;
}

int wait_for_command_completion_event(struct xhci_data *xhci_ptr, int type) {
  xcc_event_t event = {0};
  uint32_t cc;

  /*
   * Some commands complete only when the device answers: Address Device (BSR clear) runs
   * SET_ADDRESS on the wire. Bound the wait so a device that never completes the handshake
   * cannot block the usbh task.
   */
  /*
   * A command that timed out can still complete later. Its completion must not be taken for
   * this command's: skip completions of any other command TRB.
   */
  /*
   * A timed-out command whose abort is confirmed failed without effect: its caller rolls its state back. Otherwise the
   * controller may still carry it out: it is halted and reset (xhci_controller_recover()), so neither the ring nor the
   * contexts are used again before they are rebuilt, and every command fails until then.
   */
  if (cmd_ring_lost) {
    return -1;
  }
  const uint64_t cmd_trb = (uint64_t) (uintptr_t) xhci_ptr->xcr_ring->xcr_cmd_trb;
  do {
    if (!osal_queue_receive(xhci_queue, &event, XHCI_CMD_TIMEOUT_MS)) {
      TU_LOG1("xHCI: command %d timed out, aborting it\r\n", type);
      if (!abort_command(xhci_ptr, cmd_trb)) {
        TU_LOG1("xHCI: the command may still take effect, resetting the controller\r\n");
        xhci_controller_recover();
      }
      return -1;
    }
    if (event.cmd_trb_ptr != cmd_trb) {
      TU_LOG1("xHCI: dropping a stale command completion\r\n");
    }
  } while (event.cmd_trb_ptr != cmd_trb);
  TU_LOG2("CC event values are\r\n");
  TU_LOG2("pointer   : %lx\r\n", event.cmd_trb_ptr);
  TU_LOG2("Status field  : %x\r\n", event.status_field);
  TU_LOG2("Control fields : %x\r\n", event.control_field);
  cc = cc_event_code(&event);

  if (cc != EVENT_SUCCESS) {
    return -1;
  }

  switch (type) {
    case ENABLE_SLOT_CMD: {
      /* Get slot id from the CC event trb. It comes from the controller: 1..MaxSlots, as it indexes the DCBAA and the
       * doorbells (entry 0 is the scratchpad array and the host controller doorbell) */
      volatile xhci_regs_t *xhci = (volatile xhci_regs_t *)(uintptr_t) USBBASE;
      const uint8_t slot_id = (uint8_t) ((event.control_field & 0xff000000U) >> 24);
      const uint32_t max_slots = (xhci->hcsparams1.value & USB3_HCSPARAMS1_MAXSLOTS_MASK) >> USB3_HCSPARAMS1_MAXSLOTS_POS;
      if ((slot_id < 1U) || (slot_id > max_slots)) {
        TU_LOG1("xHCI: Enable Slot returned an invalid slot id %u\r\n", (unsigned) slot_id);
        return -1;
      }
      update_device_slot_id(&xhci_ptr->dev_data, slot_id);
      break;
    }

    default: /*do nothing*/
      break;
  }

  xhci_ptr->xcr_ring->xcr_dequeue_ptr = (xhci_trb_t*) (event.cmd_trb_ptr);

  return 0;
}

// called from hcd_int_handler(), in interrupt context. A completion the full queue cannot take is lost: the
// waiting command then times out and is aborted (wait_for_command_completion_event()).
void xhci_command_event_complete(xcc_event_t event) {
  TU_ASSERT(osal_queue_send(xhci_queue, &event, true), );
}

#endif
