// SPDX-License-Identifier: MIT
// PY32 variant of the musb device driver on RAM registers (#4536): the test plays the core, which masks the suspend
// interrupt at a bus reset, and detects a suspend only with its enable bit set.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/mentor/musb/dcd_musb.c"

uint32_t test_usb_regs[24];
uint32_t SystemCoreClock = 1000;
bool test_irq_enabled;

#define REGS ((musb_regs_t *) test_usb_regs)

static unsigned events[DCD_EVENT_COUNT];
static uint32_t xferred;
static bool suspended;
static unsigned resumes; // times tud_resume_cb() would run

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  (void) in_isr;
  events[event->event_id]++;
  // as usbd does: a SOF while suspended counts as a resume
  if (event->event_id == DCD_EVENT_SUSPEND) {
    suspended = true;
  } else if (event->event_id == DCD_EVENT_RESUME || (event->event_id == DCD_EVENT_SOF && suspended)) {
    suspended = false;
    resumes++;
  }
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xferred = event->xfer_complete.len;
  }
}

static void bus_irq(uint8_t status) {
  REGS->intr_usb = status;
  REGS->intr_tx = REGS->intr_rx = 0;
  dcd_int_handler(0);
  REGS->intr_usb = 0;
}

static void bus_reset(void) {
  REGS->power = 0;
  REGS->intr_usben = MUSB_IE_RESET | MUSB_IE_RESUME; // reset value of USB_INTRE bits 3:0
  bus_irq(MUSB_IS_RESET);
}

static void bus_suspend(void) {
  if (REGS->power & MUSB_POWER_ENSUSPEND) {
    bus_irq(MUSB_IS_SUSPEND);
  }
}

static void start(void) {
  memset(&_dcd, 0, sizeof(_dcd));
  memset(test_usb_regs, 0, sizeof(test_usb_regs));
  memset(events, 0, sizeof(events));
  suspended = false;
  resumes = 0;
  const tusb_rhport_init_t init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL};
  assert(dcd_init(0, &init));
  dcd_int_enable(0);
}

static void test_suspend_resume(void) {
  start();
  for (unsigned i = 1; i <= 2; i++) {
    bus_reset();
    bus_suspend();
    assert(events[DCD_EVENT_SUSPEND] == i);
    bus_irq(MUSB_IS_RESUME);
    assert(events[DCD_EVENT_RESUME] == i);
  }
}

// the core raises no RESUME interrupt for a wakeup the device started
static void test_remote_wakeup_ends_with_sof(void) {
  start();
  bus_reset();
  bus_suspend();
  bus_irq(MUSB_IS_SOF);
  assert(events[DCD_EVENT_SOF] == 0);

  dcd_remote_wakeup(0);
  assert(!(REGS->power & MUSB_POWER_RESUME));
  assert(REGS->power & MUSB_POWER_ENSUSPEND);
  bus_irq(MUSB_IS_SOF);
  bus_irq(MUSB_IS_SOF);
  assert(events[DCD_EVENT_SOF] == 1);
  assert(resumes == 1 && !suspended);
  assert(REGS->intr_usben & MUSB_IE_SUSPND);
}

static void test_remote_wakeup_keeps_irq_state(void) {
  start();
  bus_reset();
  bus_suspend();
  dcd_remote_wakeup(0);
  assert(test_irq_enabled);

  dcd_int_disable(0);
  dcd_remote_wakeup(0);
  assert(!test_irq_enabled);
}

// the host resumes the bus as the device wakes it, and the interrupt is served late
static void test_resume_and_sof_together(void) {
  start();
  bus_reset();
  bus_suspend();
  dcd_remote_wakeup(0);
  bus_irq(MUSB_IS_RESUME | MUSB_IS_SOF);
  assert(resumes == 1 && !suspended);

  // a SOF from before the bus went idle does not end the suspend
  dcd_remote_wakeup(0);
  bus_irq(MUSB_IS_SOF | MUSB_IS_SUSPEND);
  assert(resumes == 1 && suspended);
}

// OUTCOUNT is 11 bits wide: a packet of 260 bytes needs both of its bytes
static void test_out_count(void) {
  static uint8_t buf[300];
  start();
  bus_reset();
  const tusb_desc_endpoint_t desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = 0x01,
    .bmAttributes = {.xfer = TUSB_XFER_ISOCHRONOUS}, .wMaxPacketSize = 512, .bInterval = 1};
  assert(dcd_edpt_open(0, &desc));
  assert(dcd_edpt_xfer(0, 0x01, buf, sizeof(buf), false));
  ((volatile uint8_t *) test_usb_regs)[0x1C] = 260 & 0xFF;
  ((volatile uint8_t *) test_usb_regs)[0x1D] = 260 >> 8;
  REGS->indexed_csr.rx_csrl = MUSB_RXCSRL1_RXRDY;
  process_epout_isr(0, REGS, 1, true);
  assert(events[DCD_EVENT_XFER_COMPLETE] == 1 && xferred == 260);
}

int main(void) {
  test_suspend_resume();
  test_remote_wakeup_ends_with_sof();
  test_remote_wakeup_keeps_irq_state();
  test_resume_and_sof_together();
  test_out_count();
  puts("musb py32: OK");
  return 0;
}
