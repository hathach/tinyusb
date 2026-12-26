/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(TUP_USBIP_OHCI)

#ifndef TUP_OHCI_RHPORTS
#error  OHCI is enabled, but TUP_OHCI_RHPORTS is not defined.
#endif

//--------------------------------------------------------------------+
// INCLUDE
//--------------------------------------------------------------------+
#include "osal/osal.h"

#include "host/hcd.h"
#include "host/usbh.h"
#include "ohci.h"

#if defined(TUP_USBIP_OHCI_NXP)
  #include "ohci_nxp.h"
#else
  #error Unsupported OHCI IP
#endif

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF
//--------------------------------------------------------------------+


enum {
  OHCI_CONTROL_FUNCSTATE_RESET = 0,
  OHCI_CONTROL_FUNCSTATE_RESUME,
  OHCI_CONTROL_FUNCSTATE_OPERATIONAL,
  OHCI_CONTROL_FUNCSTATE_SUSPEND
};

enum {
  OHCI_CONTROL_CONTROL_BULK_RATIO           = 3, ///< This specifies the service ratio between Control and Bulk EDs. 0 = 1:1, 3 = 4:1
  OHCI_CONTROL_LIST_PERIODIC_ENABLE_MASK    = TU_BIT(2),
  OHCI_CONTROL_LIST_ISOCHRONOUS_ENABLE_MASK = TU_BIT(3),
  OHCI_CONTROL_LIST_CONTROL_ENABLE_MASK     = TU_BIT(4),
  OHCI_CONTROL_LIST_BULK_ENABLE_MASK        = TU_BIT(5),
};

enum {
  OHCI_FMINTERVAL_FI    = 0x2EDF, // 7.3.1 nominal (reset) value
  OHCI_FMINTERVAL_FSMPS = (6*(OHCI_FMINTERVAL_FI-210)) / 7, // 5.4 calculated based on maximum overhead + bit stuffing
};

enum {
  OHCI_PERIODIC_START = 0x3E67
};

enum {
  OHCI_INT_SCHEDULING_OVERUN_MASK    = TU_BIT(0),
  OHCI_INT_WRITEBACK_DONEHEAD_MASK   = TU_BIT(1),
  OHCI_INT_SOF_MASK                  = TU_BIT(2),
  OHCI_INT_RESUME_DETECTED_MASK      = TU_BIT(3),
  OHCI_INT_UNRECOVERABLE_ERROR_MASK  = TU_BIT(4),
  OHCI_INT_FRAME_OVERFLOW_MASK       = TU_BIT(5),
  OHCI_INT_RHPORT_STATUS_CHANGE_MASK = TU_BIT(6),

  OHCI_INT_OWNERSHIP_CHANGE_MASK     = TU_BIT(30),
  OHCI_INT_MASTER_ENABLE_MASK        = TU_BIT(31),
};

enum {
  RHPORT_CURRENT_CONNECT_STATUS_MASK      = TU_BIT(0),
  RHPORT_PORT_ENABLE_STATUS_MASK          = TU_BIT(1),
  RHPORT_PORT_SUSPEND_STATUS_MASK         = TU_BIT(2),
  RHPORT_PORT_OVER_CURRENT_INDICATOR_MASK = TU_BIT(3),
  RHPORT_PORT_RESET_STATUS_MASK           = TU_BIT(4), ///< write '1' to reset port

  RHPORT_PORT_POWER_STATUS_MASK           = TU_BIT(8),
  RHPORT_LOW_SPEED_DEVICE_ATTACHED_MASK   = TU_BIT(9),

  RHPORT_CONNECT_STATUS_CHANGE_MASK       = TU_BIT(16),
  RHPORT_PORT_ENABLE_CHANGE_MASK          = TU_BIT(17),
  RHPORT_PORT_SUSPEND_CHANGE_MASK         = TU_BIT(18),
  RHPORT_OVER_CURRENT_CHANGE_MASK         = TU_BIT(19),
  RHPORT_PORT_RESET_CHANGE_MASK           = TU_BIT(20),

  RHPORT_ALL_CHANGE_MASK = RHPORT_CONNECT_STATUS_CHANGE_MASK | RHPORT_PORT_ENABLE_CHANGE_MASK |
    RHPORT_PORT_SUSPEND_CHANGE_MASK | RHPORT_OVER_CURRENT_CHANGE_MASK | RHPORT_PORT_RESET_CHANGE_MASK
};

enum {
  OHCI_CCODE_NO_ERROR              = 0,
  OHCI_CCODE_CRC                   = 1,
  OHCI_CCODE_BIT_STUFFING          = 2,
  OHCI_CCODE_DATA_TOGGLE_MISMATCH  = 3,
  OHCI_CCODE_STALL                 = 4,
  OHCI_CCODE_DEVICE_NOT_RESPONDING = 5,
  OHCI_CCODE_PID_CHECK_FAILURE     = 6,
  OHCI_CCODE_UNEXPECTED_PID        = 7,
  OHCI_CCODE_DATA_OVERRUN          = 8,
  OHCI_CCODE_DATA_UNDERRUN         = 9,
  OHCI_CCODE_BUFFER_OVERRUN        = 12,
  OHCI_CCODE_BUFFER_UNDERRUN       = 13,
  OHCI_CCODE_NOT_ACCESSED          = 14,
};

enum {
  OHCI_INT_ON_COMPLETE_YES = 0,
  OHCI_INT_ON_COMPLETE_NO  = 0x7 // 0b111
};

enum {
  GTD_DT_TOGGLE_CARRY = 0,
  GTD_DT_DATA0 = TU_BIT(1) | 0,
  GTD_DT_DATA1 = TU_BIT(1) | 1,
};

enum {
  PID_SETUP = 0,
  PID_OUT,
  PID_IN,
};

enum {
  PID_FROM_TD = 0,
};

//--------------------------------------------------------------------+
// Support for explicit D-cache operations
//--------------------------------------------------------------------+
TU_ATTR_WEAK bool hcd_dcache_clean(void const* addr, uint32_t data_size) { (void) addr; (void) data_size; return true; }
TU_ATTR_WEAK bool hcd_dcache_invalidate(void const* addr, uint32_t data_size) { (void) addr; (void) data_size; return true; }

// Optional macro to access ED in uncached way
#ifndef hcd_dcache_uncached
#define hcd_dcache_uncached(x) (x)
#endif

//--------------------------------------------------------------------+
// INTERNAL OBJECT & FUNCTION DECLARATION
//--------------------------------------------------------------------+
CFG_TUH_MEM_SECTION TU_ATTR_ALIGNED(256) static ohci_data_t ohci_data;

static ohci_ed_t * const p_ed_head[] = {
    [TUSB_XFER_CONTROL]     = hcd_dcache_uncached(&ohci_data.control[0].ed),
    [TUSB_XFER_BULK   ]     = hcd_dcache_uncached(&ohci_data.bulk_head_ed),
    [TUSB_XFER_INTERRUPT]   = hcd_dcache_uncached(&ohci_data.period_head_ed),
    [TUSB_XFER_ISOCHRONOUS] = NULL // TODO Isochronous
};

static void ed_list_insert(ohci_ed_t * p_pre, ohci_ed_t * p_ed);
static void ed_list_remove_by_addr(ohci_ed_t * p_head, uint8_t dev_addr);
static void ed_reclaim_by_addr(uint8_t dev_addr);
static void done_queue_fetch(void);
static void done_list_drop(uint8_t dev_addr);
static gtd_extra_data_t *gtd_get_extra_data(ohci_gtd_t const * const gtd);
static ohci_ed_t* ed_from_addr(uint8_t dev_addr, uint8_t ep_addr);

TU_ATTR_ALWAYS_INLINE static inline ohci_ed_t* ed_control(uint8_t daddr) {
  return hcd_dcache_uncached(&ohci_data.control[daddr].ed);
}

//--------------------------------------------------------------------+
// USBH-HCD API
//--------------------------------------------------------------------+

// If your system requires separation of virtual and physical memory, implement
// tusb_app_virt_to_phys and tusb_app_virt_to_phys in your application.
TU_ATTR_ALWAYS_INLINE static inline void *_phys_addr(void *virtual_address) {
  return tusb_app_virt_to_phys(virtual_address);
}

TU_ATTR_ALWAYS_INLINE static inline void *_virt_addr(void *physical_address) {
  return tusb_app_phys_to_virt(physical_address);
}

// Initialization according to 5.1.1.4
bool hcd_init(uint8_t rhport, const tusb_rhport_init_t* rh_init) {
  (void) rhport;
  (void) rh_init;

  ohci_phy_init(rhport);

  //------------- Data Structure init -------------//
  tu_memclr(&ohci_data, sizeof(ohci_data_t));
  // assign all interrupt pointers to period head ed
  for(uint8_t i=0; i<32; i++) {
    ohci_data.hcca.interrupt_table[i] = (uint32_t) _phys_addr(&ohci_data.period_head_ed);
  }

  ohci_data.control[0].ed.w0.skip  = 1;
  ohci_data.bulk_head_ed.w0.skip   = 1;
  ohci_data.period_head_ed.w0.skip = 1;

  //If OHCI hardware is in SMM mode, gain ownership (Ref OHCI spec 5.1.1.3.3)
  if (OHCI_REG->control_bit.interrupt_routing == 1) {
    OHCI_REG->command_status_bit.ownership_change_request = 1;
    while (OHCI_REG->control_bit.interrupt_routing == 1) {}
  } else if (OHCI_REG->control_bit.hc_functional_state != OHCI_CONTROL_FUNCSTATE_RESET &&
             OHCI_REG->control_bit.hc_functional_state != OHCI_CONTROL_FUNCSTATE_OPERATIONAL) {
    //If OHCI hardware has come from warm-boot, signal resume (Ref OHCI spec 5.1.1.3.4)
    //Wait 20 ms. (Ref Usb spec 7.1.7.7)
    OHCI_REG->control_bit.hc_functional_state = OHCI_CONTROL_FUNCSTATE_RESUME;
    tusb_time_delay_ms_api(20);
  }

  hcd_dcache_clean(&ohci_data, sizeof(ohci_data));

  // reset controller
  OHCI_REG->command_status_bit.controller_reset = 1;
  while( OHCI_REG->command_status_bit.controller_reset ) {} // should not take longer than 10 us

  //------------- init ohci registers -------------//
  OHCI_REG->control_head_ed = (uint32_t) _phys_addr(&ohci_data.control[0].ed);
  OHCI_REG->bulk_head_ed    = (uint32_t) _phys_addr(&ohci_data.bulk_head_ed);
  OHCI_REG->hcca            = (uint32_t) _phys_addr(&ohci_data.hcca);

  OHCI_REG->interrupt_disable = OHCI_REG->interrupt_enable; // disable all interrupts
  OHCI_REG->interrupt_status  = OHCI_REG->interrupt_status; // clear current set bits
  OHCI_REG->interrupt_enable  = OHCI_INT_WRITEBACK_DONEHEAD_MASK | OHCI_INT_RESUME_DETECTED_MASK |
      OHCI_INT_UNRECOVERABLE_ERROR_MASK | OHCI_INT_FRAME_OVERFLOW_MASK | OHCI_INT_RHPORT_STATUS_CHANGE_MASK |
      OHCI_INT_MASTER_ENABLE_MASK;

  OHCI_REG->control = OHCI_CONTROL_CONTROL_BULK_RATIO | OHCI_CONTROL_LIST_CONTROL_ENABLE_MASK |
       OHCI_CONTROL_LIST_BULK_ENABLE_MASK | OHCI_CONTROL_LIST_PERIODIC_ENABLE_MASK; // TODO Isochronous

  OHCI_REG->frame_interval = (OHCI_FMINTERVAL_FSMPS << 16) | OHCI_FMINTERVAL_FI;
  OHCI_REG->frame_interval ^= (1ul << 31); //Must toggle when frame_interval is updated.
  OHCI_REG->periodic_start = (OHCI_FMINTERVAL_FI * 9) / 10; // Periodic start is 90% of frame interval

  OHCI_REG->control_bit.hc_functional_state = OHCI_CONTROL_FUNCSTATE_OPERATIONAL; // make HC's state to operational state TODO use this to suspend (save power)
  OHCI_REG->rh_status_bit.local_power_status_change = 1; // set global power for ports

  tusb_time_delay_ms_api(OHCI_REG->rh_descriptorA_bit.power_on_to_good_time * 2); // Wait POTG after power up

  // A device attached before this point sets the port's connect status change, but the RHSC
  // interrupt that went with it was cleared above and no new edge will follow. Scan the ports
  // once so an already-connected device is still enumerated.
  for (uint8_t i = 0; i < TUP_OHCI_RHPORTS; i++) {
    if (OHCI_REG->rhport_status_bit[i].current_connect_status) {
      // one write does both: w1c the stale ConnectStatusChange, else the next RHSC reports
      // this device again, and w1s PortReset to reset the port the way the RHSC path does
      OHCI_REG->rhport_status[i] = RHPORT_CONNECT_STATUS_CHANGE_MASK | RHPORT_PORT_RESET_STATUS_MASK;
      hcd_event_device_attach(i, false);
    }
  }

  return true;
}

uint32_t hcd_frame_number(uint8_t rhport)
{
  (void) rhport;
  return (ohci_data.frame_number_hi << 16) | OHCI_REG->frame_number;
}

//--------------------------------------------------------------------+
// PORT API
//--------------------------------------------------------------------+
void hcd_port_reset(uint8_t hostid)
{
  OHCI_REG->rhport_status[hostid] = RHPORT_PORT_RESET_STATUS_MASK;
}

void hcd_port_reset_end(uint8_t rhport)
{
  (void) rhport;
}

bool hcd_port_connect_status(uint8_t hostid)
{
  return OHCI_REG->rhport_status_bit[hostid].current_connect_status;
}

tusb_speed_t hcd_port_speed_get(uint8_t hostid)
{
  return OHCI_REG->rhport_status_bit[hostid].low_speed_device_attached ? TUSB_SPEED_LOW : TUSB_SPEED_FULL;
}

// Wait for the next frame. The controller writes HccaFrameNumber after the last packet of the old frame and before it
// reads an ED for the new one (OHCI 1.0a 4.4.2.2). From then on it no longer uses the TDs and buffers of an ED skipped
// or unlinked before, nor processes a list disabled before (5.2.7.1.2, 5.2.7.1.3, 7.1.2). Clearing and polling
// HcInterruptStatus.SF does not work: on LPC4088 it still reads 1 right after the clear.
// The guard ends it when no frame starts: the controller should then process no list, but nothing here proves it.
static void wait_next_frame(void) {
  TU_MEMORY_BARRIER(); // the ED and list changes reach the controller before the frame number is read
  const uint16_t frame = hcd_dcache_uncached(&ohci_data.hcca)->frame_number;
  for (uint32_t guard = 0; guard < 0x100000u; guard++) {
    if (hcd_dcache_uncached(&ohci_data.hcca)->frame_number != frame) { break; }
  }
}

// Wait until the controller no longer uses the device's EDs, skipped or unlinked before, and free their retired TDs: a
// completion is reported from the ED of its TD, and a control TD has to leave the done queue before it is used again.
// The queue is written to the HCCA at the frame boundary (DelayInterrupt is 0) once WDH is acknowledged (6.4.5.1). The
// ISR cannot be waited for: a preempted task may hold the NVIC interrupt disabled. For the same reason the interrupts
// that use the done list are masked in the controller, not in the NVIC.
static void wait_ed_release(uint8_t dev_addr) {
  const uint32_t done_int = OHCI_INT_WRITEBACK_DONEHEAD_MASK | OHCI_INT_SOF_MASK;
  wait_next_frame();

  OHCI_REG->interrupt_disable = done_int;
  while (OHCI_REG->interrupt_enable & done_int) {}

  // The guard ends it when no frame starts
  for (uint32_t guard = 0; guard < 0x100000u; guard++) {
    const bool is_queued = (OHCI_REG->done_head != 0); // read first: cleared after HccaDoneHead is written (4.4.2.3)
    if (hcd_dcache_uncached(&ohci_data.hcca)->done_head != 0) {
      // WDH is set after HccaDoneHead is written: an acknowledge in between would be lost and block the next queue
      if (OHCI_REG->interrupt_status & OHCI_INT_WRITEBACK_DONEHEAD_MASK) {
        done_queue_fetch();
        OHCI_REG->interrupt_status = OHCI_INT_WRITEBACK_DONEHEAD_MASK;
      }
    } else if (!is_queued) {
      break;
    }
  }

  // usbh fails the closed device's transfers itself. The others' completions are left to the ISR, brought in by SF, set
  // at every frame (6.5.3): queueing an event here could wait forever, as this task is the one that empties the queue.
  done_list_drop(dev_addr);
  OHCI_REG->interrupt_enable = (ohci_data.done_list != 0) ? done_int : OHCI_INT_WRITEBACK_DONEHEAD_MASK;
}

// Called in task context. Waits for the controller to release the device's EDs, so the buffers of their transfers can
// be reused on return, also for a device still attached.
void hcd_device_close(uint8_t rhport, uint8_t dev_addr) {
  (void) rhport;

  // addr0 serves as static head: skip it and drop its TD, which would otherwise run when addr0 is opened again
  if (dev_addr == 0) {
    ohci_ed_t* ed = ed_control(0);
    ed->w0.skip = 1;
    wait_ed_release(0);
    ed->td_head.address = 0;
    return;
  }

  // 5.2.7.1.2 Removing
  const uint32_t list_enable = OHCI_CONTROL_LIST_CONTROL_ENABLE_MASK | OHCI_CONTROL_LIST_BULK_ENABLE_MASK;
  ed_list_remove_by_addr(p_ed_head[TUSB_XFER_CONTROL], dev_addr); // remove control
  ed_list_remove_by_addr(p_ed_head[TUSB_XFER_BULK], dev_addr); // remove bulk
  ed_list_remove_by_addr(p_ed_head[TUSB_XFER_INTERRUPT], dev_addr); // remove interrupt
  // TODO remove ISO
  OHCI_REG->control &= ~list_enable;
  wait_ed_release(dev_addr);

  ed_reclaim_by_addr(dev_addr);

  // The current ED pointers may hold a removed ED. 6.4.2.2: with CurrentED = 0 the HC restarts from the head only if
  // the list's filled bit is set, which the interrupted traversal may have consumed while other EDs have TDs queued.
  OHCI_REG->control_current_ed = 0;
  OHCI_REG->bulk_current_ed = 0;
  OHCI_REG->command_status_bit.control_list_filled = 1;
  OHCI_REG->command_status_bit.bulk_list_filled = 1;
  OHCI_REG->control |= list_enable;
}

//--------------------------------------------------------------------+
// Controller API
//--------------------------------------------------------------------+

//--------------------------------------------------------------------+
// List Helper
//--------------------------------------------------------------------+
static inline tusb_xfer_type_t ed_get_xfer_type(ohci_ed_word0_t w0) {
  return (w0.ep_number == 0   ) ? TUSB_XFER_CONTROL     :
         (w0.is_iso           ) ? TUSB_XFER_ISOCHRONOUS :
         (w0.is_interrupt_xfer) ? TUSB_XFER_INTERRUPT   : TUSB_XFER_BULK;
}

static void ed_init(ohci_ed_t *p_ed, uint8_t dev_addr, uint16_t ep_size, uint8_t ep_addr, uint8_t xfer_type, uint8_t interval) {
  (void) interval;

  // address 0 is used as async head, which always on the list --> cannot be cleared
  if (dev_addr != 0) {
    p_ed->td_tail = 0;
    p_ed->td_head.address = 0;
    p_ed->next = 0;
  }

  tuh_bus_info_t bus_info;
  tuh_bus_info_get(dev_addr, &bus_info);

  ohci_ed_word0_t w0 = {.value = 0};
  w0.dev_addr          = dev_addr;
  w0.ep_number         = ep_addr & 0x0F;
  w0.pid               = (xfer_type == TUSB_XFER_CONTROL) ? PID_FROM_TD : (tu_edpt_dir(ep_addr) ? PID_IN : PID_OUT);
  w0.speed             = bus_info.speed;
  w0.is_iso            = (xfer_type == TUSB_XFER_ISOCHRONOUS) ? 1 : 0;
  w0.max_packet_size   = ep_size;

  w0.used              = 1;
  w0.is_interrupt_xfer = (xfer_type == TUSB_XFER_INTERRUPT ? 1 : 0);
  p_ed->w0 = w0;
}

static void gtd_init(ohci_gtd_t *p_td, uint8_t *data_ptr, uint16_t total_bytes) {
  tu_memclr(p_td, sizeof(ohci_gtd_t));

  p_td->used = 1;
  gtd_get_extra_data(p_td)->expected_bytes = total_bytes;

  p_td->buffer_rounding = 1; // less than queued length is not a error
  p_td->delay_interrupt = OHCI_INT_ON_COMPLETE_NO;
  p_td->condition_code = OHCI_CCODE_NOT_ACCESSED;

  uint8_t *cbp = (uint8_t *) _phys_addr(data_ptr);

  p_td->current_buffer_pointer = cbp;
  if ( total_bytes ) {
    p_td->buffer_end = _phys_addr(data_ptr + total_bytes - 1);
  } else {
    p_td->buffer_end = cbp;
  }
}

static ohci_ed_t* ed_from_addr(uint8_t dev_addr, uint8_t ep_addr) {
  if (tu_edpt_number(ep_addr) == 0) {
    return ed_control(dev_addr);
  }

  ohci_ed_t* ed_pool = ohci_data.ed_pool;
  for (size_t i = 0; i < ED_MAX; i++) {
    ohci_ed_t* qhd = hcd_dcache_uncached(&ed_pool[i]);
    if ((qhd->w0.dev_addr == dev_addr) &&
        ep_addr == tu_edpt_addr(qhd->w0.ep_number, qhd->w0.pid == PID_IN)) {
      return qhd;
    }
  }

  return NULL;
}

static ohci_ed_t* ed_find_free(void) {
  ohci_ed_t* ed_pool = ohci_data.ed_pool;
  for (size_t i = 0; i < ED_MAX; i++) {
    ohci_ed_t* qhd = hcd_dcache_uncached(&ed_pool[i]);
    if (!qhd->w0.used) {
      return qhd;
    }
  }
  return NULL;
}

static void ed_list_insert(ohci_ed_t * p_pre, ohci_ed_t * p_ed) {
  p_ed->next = p_pre->next;
  p_pre->next = (uint32_t) _phys_addr(p_ed);
}

static void ed_list_remove_by_addr(ohci_ed_t * p_head, uint8_t dev_addr) {
  ohci_ed_t* p_prev = p_head;

  while (p_prev->next) {
    ohci_ed_t* ed = hcd_dcache_uncached((ohci_ed_t*)_virt_addr((void*)p_prev->next));

    if (ed->w0.dev_addr == dev_addr) {
      // Prevent Host Controller from processing this ED while we remove it
      ed->w0.skip = 1;

      // unlink ed, will also move up p_prev
      p_prev->next = ed->next;
    } else {
      p_prev = ed;
    }
  }
}

// Free the EDs removed from the lists and their TDs, once the controller no longer uses them
static void ed_reclaim_by_addr(uint8_t dev_addr) {
  ed_control(dev_addr)->w0.used = 0;

  for (size_t i = 0; i < ED_MAX; i++) {
    ohci_ed_t* ed = hcd_dcache_uncached(&ohci_data.ed_pool[i]);
    if (!ed->w0.used || ed->w0.dev_addr != dev_addr) {
      continue;
    }

    uint32_t td_addr = ed->td_head.address & ~0x0Fu;
    while (td_addr) {
      ohci_gtd_t* gtd = (ohci_gtd_t*)_virt_addr((void*)(uintptr_t)td_addr); // TODO: ITD once implemented
      td_addr = (td_addr == ed->td_tail) ? 0 : gtd->next;
      gtd->used = 0; // last: a higher priority task may take the TD at once
    }

    ed->w0.used = 0;
  }
}

static ohci_gtd_t* gtd_find_free(void) {
  for (uint8_t i = 0; i < GTD_MAX; i++) {
    ohci_gtd_t* gtd = &ohci_data.gtd_pool[i];
    if (!gtd->used) {
      gtd->used = 1;
      gtd->condition_code = OHCI_CCODE_NOT_ACCESSED; // not retired: see done_queue_fetch()
      hcd_dcache_clean(gtd, sizeof(ohci_gtd_t));
      return gtd;
    }
  }
  return NULL;
}

//--------------------------------------------------------------------+
// Endpoint API
//--------------------------------------------------------------------+
bool hcd_edpt_open(uint8_t rhport, uint8_t dev_addr, tusb_desc_endpoint_t const* ep_desc) {
  (void)rhport;

  // TODO iso support
  TU_ASSERT(ep_desc->bmAttributes.xfer != TUSB_XFER_ISOCHRONOUS);

  //------------- Prepare Queue Head -------------//
  ohci_ed_t* p_ed;
  if (ep_desc->bEndpointAddress == 0) {
    p_ed = ed_control(dev_addr);
  } else {
    p_ed = ed_find_free();
  }
  TU_ASSERT(p_ed);

  ed_init(p_ed, dev_addr, tu_edpt_packet_size(ep_desc), ep_desc->bEndpointAddress,
          ep_desc->bmAttributes.xfer, ep_desc->bInterval);

  // control of dev0 is used as static async head
  if (dev_addr == 0) {
    p_ed->w0.skip = 0; // only need to clear skip bit
    return true;
  }

  if (tu_edpt_number(ep_desc->bEndpointAddress) != 0) {
    // Get an empty TD and use it as the end-of-list marker.
    // This marker TD will be used when a transfer is made on this EP
    // (and a new, empty TD will be allocated for the next-next transfer).
    ohci_gtd_t* gtd = gtd_find_free();
    TU_ASSERT(gtd);
    p_ed->td_head.address = (uint32_t)_phys_addr(gtd);
    p_ed->td_tail = (uint32_t)_phys_addr(gtd);
  }

  ed_list_insert(p_ed_head[ep_desc->bmAttributes.xfer], p_ed);
  return true;
}

bool hcd_edpt_close(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport; (void) daddr; (void) ep_addr;
  return false; // TODO not implemented yet
}

bool hcd_setup_send(uint8_t rhport, uint8_t dev_addr, uint8_t const setup_packet[8]) {
  (void) rhport;

  ohci_ed_t* ed   = ed_control(dev_addr);
  ohci_gtd_t *qtd = &ohci_data.control[dev_addr].gtd;

  hcd_dcache_clean(setup_packet, 8);

  gtd_init(qtd, (uint8_t*)(uintptr_t) setup_packet, 8);
  qtd->index           = dev_addr;
  qtd->pid             = PID_SETUP;
  qtd->data_toggle     = GTD_DT_DATA0;
  qtd->delay_interrupt = OHCI_INT_ON_COMPLETE_YES;
  hcd_dcache_clean(qtd, sizeof(ohci_gtd_t));

  //------------- Attach TDs list to Control Endpoint -------------//
  ed->td_head.address = (uint32_t) _phys_addr(qtd);

  OHCI_REG->command_status_bit.control_list_filled = 1;

  return true;
}

bool hcd_edpt_xfer(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr, uint8_t * buffer, uint16_t buflen) {
  (void) rhport;

  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir   = tu_edpt_dir(ep_addr);

  // IN transfer: invalidate buffer, OUT transfer: clean buffer
  if (dir) {
    hcd_dcache_invalidate(buffer, buflen);
  } else {
    hcd_dcache_clean(buffer, buflen);
  }

  ohci_ed_t * ed = ed_from_addr(dev_addr, ep_addr);
  TU_ASSERT(ed);
  if (epnum == 0) {
    ohci_gtd_t* gtd = &ohci_data.control[dev_addr].gtd;
    gtd_init(gtd, buffer, buflen);
    gtd->index           = dev_addr;
    gtd->pid = dir ? PID_IN : PID_OUT;
    gtd->data_toggle = GTD_DT_DATA1; // Both Data and Ack stage start with DATA1
    gtd->delay_interrupt = OHCI_INT_ON_COMPLETE_YES;
    hcd_dcache_clean(gtd, sizeof(ohci_gtd_t));

    ed->td_head.address = (uint32_t)_phys_addr(gtd);

    OHCI_REG->command_status_bit.control_list_filled = 1;
  } else {
    tusb_xfer_type_t xfer_type = ed_get_xfer_type(ed->w0);
    ohci_gtd_t* gtd = (ohci_gtd_t*)_virt_addr((void*)ed->td_tail);

    gtd_init(gtd, buffer, buflen);
    gtd->index = ed-ohci_data.ed_pool;
    gtd->delay_interrupt = OHCI_INT_ON_COMPLETE_YES;

    // Insert a new, empty TD at the tail, to be used by the next transfer
    ohci_gtd_t* new_gtd = gtd_find_free();
    TU_ASSERT(new_gtd);

    gtd->next = (uint32_t)_phys_addr(new_gtd);
    hcd_dcache_clean(gtd, sizeof(ohci_gtd_t));

    ed->td_tail = (uint32_t)_phys_addr(new_gtd);

    if (TUSB_XFER_BULK == xfer_type) {
      OHCI_REG->command_status_bit.bulk_list_filled = 1;
    }
  }

  return true;
}

bool hcd_edpt_abort_xfer(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr) {
  (void) rhport;
  (void) dev_addr;
  (void) ep_addr;
  // TODO not implemented yet
  return false;
}

bool hcd_edpt_clear_stall(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr) {
  (void) rhport;
  ohci_ed_t * const p_ed = ed_from_addr(dev_addr, ep_addr);
  TU_ASSERT(p_ed);

  // OHCI 1.0a §4.2.3: HeadP, toggleCarry and Halted may only be written while the ED is halted, skipped or unlinked
  if (!p_ed->td_head.halted) {
    p_ed->w0.skip = 1;
    wait_next_frame();
  }
  ohci_ed_word2_t td_head = p_ed->td_head;
  td_head.toggle = 0; // reset data toggle
  td_head.halted = 0;
  p_ed->td_head = td_head;
  p_ed->w0.skip = 0;

  if (TUSB_XFER_BULK == ed_get_xfer_type(p_ed->w0)) {
    OHCI_REG->command_status_bit.bulk_list_filled = 1;
  }

  return true;
}


//--------------------------------------------------------------------+
// OHCI Interrupt Handler
//--------------------------------------------------------------------+
TU_ATTR_ALWAYS_INLINE static inline bool is_itd(ohci_td_item_t* item) {
  (void) item;
  return false; // ISO not supported yet
}

static ohci_td_item_t* list_reverse(ohci_td_item_t* td_head) {
  ohci_td_item_t* td_reverse_head = NULL;
  while(td_head != NULL) {
    td_head = _virt_addr(td_head);
    const uint32_t next = td_head->next;

    // make current's item become reverse's first item
    td_head->next = (uint32_t) td_reverse_head;
    td_reverse_head  = _phys_addr(td_head);

    td_head = (ohci_td_item_t*) next; // advance to next item
  }

  return _virt_addr(td_reverse_head);
}

TU_ATTR_ALWAYS_INLINE static inline bool gtd_is_control(ohci_gtd_t const * const p_qtd) {
  return ((uint32_t) p_qtd) < ((uint32_t) ohci_data.gtd_pool); // check ohci_data_t for memory layout
}

TU_ATTR_ALWAYS_INLINE static inline ohci_ed_t* gtd_get_ed(ohci_gtd_t const* const p_qtd) {
  ohci_ed_t* ed;
  if (gtd_is_control(p_qtd)) {
    ed = &ohci_data.control[p_qtd->index].ed;
  } else {
    ed = &ohci_data.ed_pool[p_qtd->index];
  }
  return hcd_dcache_uncached(ed);
}

static gtd_extra_data_t *gtd_get_extra_data(ohci_gtd_t const * const gtd) {
  if (gtd_is_control(gtd)) {
    uint8_t idx = ((uintptr_t)gtd - (uintptr_t)&ohci_data.control->gtd) / sizeof(ohci_data.control[0]);
    return &ohci_data.gtd_extra_control[idx];
  }else {
    return &ohci_data.gtd_extra[gtd - ohci_data.gtd_pool];
  }
}

TU_ATTR_ALWAYS_INLINE static inline uint32_t gtd_xfer_byte_left(uint32_t buffer_end, uint32_t current_buffer) {
  // 5.2.9 OHCI sample code
  // CBP is 0 mean all data is transferred
  if (current_buffer == 0) {
    return 0;
  }

  return (tu_align4k(buffer_end ^ current_buffer) ? 0x1000 : 0) +
         tu_offset4k(buffer_end) - tu_offset4k(current_buffer) + 1;
}

// Move the retired TDs from HccaDoneHead to the done list. Both have the last completed TD first. Called by the ISR, or
// by a task that masked the interrupts for the done list.
static void done_queue_fetch(void) {
  ohci_hcca_t* const hcca = hcd_dcache_uncached(&ohci_data.hcca);
  uint32_t head = tu_align16(hcca->done_head);
  volatile uint32_t* p_next = &head;

  while (*p_next != 0) {
    ohci_td_item_t* item = (ohci_td_item_t*)_virt_addr((void*)(uintptr_t)*p_next);
    hcd_dcache_invalidate(item, is_itd(item) ? sizeof(ohci_itd_t) : sizeof(ohci_gtd_t));
    ohci_gtd_t* gtd = (ohci_gtd_t*)item; // TODO: ITD once implemented
    // LPC546xx errata USB.5: NextTD of a failed TD is not updated. It may lead to the TD at the tail of its endpoint, not
    // retired as its condition code shows (OHCI 1.0a 4.3.1.3.3), or to a TD already on the list, which would loop.
    if (gtd->done || gtd->condition_code == OHCI_CCODE_NOT_ACCESSED) {
      break;
    }
    gtd->done = 1;
    p_next = &gtd->next;
  }

  *p_next = ohci_data.done_list;
  ohci_data.done_list = head;
  hcca->done_head = 0;
}

// Free the device's TDs on the done list without reporting them. Called by a task that masked the interrupts for it.
static void done_list_drop(uint8_t dev_addr) {
  volatile uint32_t* p_next = &ohci_data.done_list;
  while (*p_next != 0) {
    ohci_gtd_t* gtd = (ohci_gtd_t*)_virt_addr((void*)(uintptr_t)*p_next);
    if (gtd_get_ed(gtd)->w0.dev_addr == dev_addr) {
      *p_next = gtd->next;
      gtd->used = 0; // last: a higher priority task may take the TD at once
    } else {
      p_next = &gtd->next;
    }
  }
}

// Report and free the TDs on the done list. Called by the ISR only: no task can take a TD between its free and the
// reads after it.
static void done_list_report(void) {
  // the list is in reversed order of completion
  ohci_td_item_t* td_head = list_reverse((ohci_td_item_t*)(uintptr_t)ohci_data.done_list);
  ohci_data.done_list = 0;

  while (td_head != NULL) {
    // TODO check if td_head is iso td
    //------------- Non ISO transfer -------------//
    ohci_gtd_t* const qtd = (ohci_gtd_t*) td_head;
    xfer_result_t const event = (qtd->condition_code == OHCI_CCODE_NO_ERROR) ? XFER_RESULT_SUCCESS :
                                (qtd->condition_code == OHCI_CCODE_STALL) ? XFER_RESULT_STALLED : XFER_RESULT_FAILED;
    qtd->used = 0; // free TD
    if ((qtd->delay_interrupt == OHCI_INT_ON_COMPLETE_YES) || (event != XFER_RESULT_SUCCESS)) {
      const ohci_ed_t* ed = gtd_get_ed(qtd);
      const ohci_ed_word0_t ed_w0 = ed->w0;
      const uint32_t xferred_bytes = gtd_get_extra_data(qtd)->expected_bytes - gtd_xfer_byte_left((uint32_t)qtd->buffer_end, (uint32_t)qtd->current_buffer_pointer);
      uint8_t dir = (ed_w0.ep_number == 0) ? (qtd->pid == PID_IN) : (ed_w0.pid == PID_IN);
      const uint8_t ep_addr = tu_edpt_addr(ed_w0.ep_number, dir);
      hcd_event_xfer_complete(ed_w0.dev_addr, ep_addr, xferred_bytes, event, true);
    }

    td_head = (ohci_td_item_t*)_virt_addr((void*)td_head->next);
  }
}

void hcd_int_handler(uint8_t hostid, bool in_isr) {
  (void)hostid;
  (void)in_isr;
  uint32_t const int_en = OHCI_REG->interrupt_enable;
  uint32_t const int_status = OHCI_REG->interrupt_status & int_en;

  if (int_status == 0) {
    return;
  }

  // Disable MIE as per OHCI spec 5.3, and SF, which wait_ed_release() enables for one interrupt
  OHCI_REG->interrupt_disable = OHCI_INT_MASTER_ENABLE_MASK | (int_status & OHCI_INT_SOF_MASK);

  // Frame number overflow
  if (int_status & OHCI_INT_FRAME_OVERFLOW_MASK) {
    ohci_data.frame_number_hi++;
  }

  //------------- RootHub status -------------//
  if (int_status & OHCI_INT_RHPORT_STATUS_CHANGE_MASK) {
    for (int i = 0; i < TUP_OHCI_RHPORTS; i++) {
      uint32_t const rhport_status = OHCI_REG->rhport_status[i] & RHPORT_ALL_CHANGE_MASK;
      if (rhport_status & RHPORT_CONNECT_STATUS_CHANGE_MASK) {
        // TODO check if remote wake-up
        if (OHCI_REG->rhport_status_bit[i].current_connect_status) {
          // TODO reset port immediately, without this controller will got 2-3 (debouncing connection status change)
          OHCI_REG->rhport_status[i] = RHPORT_PORT_RESET_STATUS_MASK;
          hcd_event_device_attach(i, true);
        } else {
          hcd_event_device_remove(i, true);
        }
      }

      if (rhport_status & RHPORT_PORT_SUSPEND_CHANGE_MASK) {
      }

      OHCI_REG->rhport_status[i] = rhport_status; // acknowledge all interrupt
    }
  }

  //------------- Transfer Complete -------------//
  if (int_status & OHCI_INT_WRITEBACK_DONEHEAD_MASK) {
    done_queue_fetch();
  }
  if (int_status & (OHCI_INT_WRITEBACK_DONEHEAD_MASK | OHCI_INT_SOF_MASK)) {
    done_list_report();
  }

  OHCI_REG->interrupt_status = int_status; // Acknowledge handled interrupt
  OHCI_REG->interrupt_enable = OHCI_INT_MASTER_ENABLE_MASK; // Enable MIE
}
//--------------------------------------------------------------------+
// HELPER
//--------------------------------------------------------------------+


#endif
