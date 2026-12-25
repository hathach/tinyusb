// SPDX-License-Identifier: MIT
// Interrupt sources of the MM32F327x device driver on a RAM register block. INT_STAT is not write-1-to-clear here: the
// fixture sets it for each interrupt. No transfer runs, the buffer descriptors are not the hardware's on a 64-bit host.
#include <assert.h>
#include <stdio.h>

#include "tusb_option.h"
#include "device/dcd.h"

// the driver checks that a buffer descriptor has a 32-bit pointer
#undef TU_VERIFY_STATIC
#define TU_VERIFY_STATIC(...)
#include "portable/mindmotion/mm32/dcd_mm32f327x_otg.c"

USB_OTG_FS_TypeDef test_usb_regs;
bool               test_nvic_enabled;
u32                SystemCoreClock = 96000000;

static unsigned suspend_events, resume_events, reset_events;

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  (void) in_isr;
  switch (event->event_id) {
    case DCD_EVENT_SUSPEND: suspend_events++; break;
    case DCD_EVENT_RESUME: resume_events++; break;
    case DCD_EVENT_BUS_RESET: reset_events++; break;
    default: assert(false);
  }
}

// Raised only if the source is enabled in INT_ENB and the NVIC lets it through
static void interrupt(uint32_t source) {
  if (test_nvic_enabled && (test_usb_regs.INT_ENB & source)) {
    test_usb_regs.INT_STAT = source;
    dcd_int_handler(0);
  }
}

// What usbd_int_set() does around each access to the event queue without an RTOS
static void queue_access(void) {
  const uint32_t enabled = test_usb_regs.INT_ENB;
  dcd_int_disable(0);
  assert(!test_nvic_enabled);
  dcd_int_enable(0);
  assert(test_nvic_enabled);
  assert(test_usb_regs.INT_ENB == enabled);
}

int main(void) {
  const uint32_t active = USB_INTEN_USBRSTEN_MASK | USB_INTEN_TOKDNEEN_MASK | USB_INTEN_SLEEPEN_MASK |
                          USB_INTEN_ERROREN_MASK | USB_INTEN_STALLEN_MASK;
  const uint32_t suspended = (active & ~USB_INTEN_SLEEPEN_MASK) | USB_INTEN_RESUMEEN_MASK;

  test_nvic_enabled = false;
  assert(dcd_init(0, NULL));
  assert(!test_nvic_enabled);
  dcd_int_enable(0);
  assert(test_usb_regs.INT_ENB == active);

  interrupt(USB_ISTAT_USBRST_MASK);
  assert(reset_events == 1);
  queue_access();

  interrupt(USB_ISTAT_SLEEP_MASK);
  assert(suspend_events == 1 && test_usb_regs.INT_ENB == suspended);
  queue_access(); // the device task takes the suspend event
  interrupt(USB_ISTAT_RESUME_MASK);
  assert(resume_events == 1 && test_usb_regs.INT_ENB == active);
  queue_access();

  // a bus reset ends the suspend too
  interrupt(USB_ISTAT_SLEEP_MASK);
  queue_access();
  interrupt(USB_ISTAT_USBRST_MASK);
  assert(reset_events == 2 && test_usb_regs.INT_ENB == active);

  // stopped while suspended, then started again
  interrupt(USB_ISTAT_SLEEP_MASK);
  dcd_int_disable(0);
  dcd_disconnect(0);
  assert(dcd_init(0, NULL));
  dcd_int_enable(0);
  assert(test_usb_regs.INT_ENB == active);

  puts("mm32 interrupt sources: ok");
  return 0;
}
