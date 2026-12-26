// SPDX-License-Identifier: MIT
// Events one ISR pass captures together with USBRESET (#4061): what the stack is told must fit the state after the reset.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/nordic/nrf5x/dcd_nrf5x.c"

NRF_USBD_Type test_usbd;
SCB_Type      test_scb;
uint32_t      SystemCoreClock = 100000;

static dcd_eventid_t events[8];
static unsigned      event_count;

// A write takes effect at the next register access
void test_hw_step(void) {
  if (test_usbd.INTENCLR) {
    test_usbd.INTEN &= ~test_usbd.INTENCLR;
    test_usbd.INTENCLR = 0;
  }
  if (test_usbd.INTENSET) {
    test_usbd.INTEN |= test_usbd.INTENSET;
    test_usbd.INTENSET = 0;
  }
}

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  (void) in_isr;
  assert(event_count < TU_ARRAY_SIZE(events));
  events[event_count++] = (dcd_eventid_t) event->event_id;
}
bool tud_inited(void) { return true; }
void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) { (void) in_isr; }

static void receive_setup(uint8_t bm_request_type, uint8_t request) {
  test_usbd.BMREQUESTTYPE = bm_request_type;
  test_usbd.BREQUEST      = request;
  test_usbd.EVENTS_EP0SETUP = 1;
}

// One ISR pass on what is latched, returns the events it sent
static unsigned run_isr(void) {
  event_count = 0;
  dcd_int_handler(0);
  test_hw_step();
  return event_count;
}

int main(void) {
  test_usbd.ENABLE = 1;
  bus_reset_isr();
  test_hw_step();

  // without a reset every request reaches the stack, but SET_ADDRESS
  receive_setup(0x00, TUSB_REQ_SET_CONFIGURATION);
  assert(run_isr() == 1 && events[0] == DCD_EVENT_SETUP_RECEIVED);
  receive_setup(0x00, TUSB_REQ_SET_ADDRESS);
  assert(run_isr() == 0);

  // At address 0 no request but GET_DESCRIPTOR can be from after the reset
  static const uint8_t stale[][2] = {
    { 0x00, TUSB_REQ_SET_CONFIGURATION },
    { 0x81, TUSB_REQ_GET_DESCRIPTOR }, // HID report descriptor
    { 0x80, TUSB_REQ_GET_STATUS },
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(stale); i++) {
    test_usbd.EVENTS_USBRESET = 1;
    receive_setup(stale[i][0], stale[i][1]);
    assert(run_isr() == 1 && events[0] == DCD_EVENT_BUS_RESET_END);
    assert(!test_usbd.EVENTS_EP0SETUP);
  }

  // GET_DESCRIPTOR can be from either side: kept, as the host would time out if a new one was dropped
  test_usbd.EVENTS_USBRESET = 1;
  receive_setup(0x80, TUSB_REQ_GET_DESCRIPTOR);
  assert(run_isr() == 2 && events[0] == DCD_EVENT_BUS_RESET_END && events[1] == DCD_EVENT_SETUP_RECEIVED);

  // An address means the controller handled SET_ADDRESS after the reset: any request is from after it
  test_usbd.USBADDR         = 5;
  test_usbd.EVENTS_USBRESET = 1;
  receive_setup(0x00, TUSB_REQ_SET_CONFIGURATION);
  assert(run_isr() == 2 && events[0] == DCD_EVENT_BUS_RESET_END && events[1] == DCD_EVENT_SETUP_RECEIVED);

  // SOF is from before the reset
  dcd_sof_enable(0, true);
  test_hw_step();
  test_usbd.EVENTS_USBRESET = 1;
  test_usbd.EVENTS_SOF      = 1;
  assert(run_isr() == 1 && events[0] == DCD_EVENT_BUS_RESET_END);

  printf("nrf5x reset: ok\n");
  return 0;
}
