// SPDX-License-Identifier: MIT
#include "sie.h"

static uint8_t const setup[8];

// The SETUP to device 2 is on the bus with the settings of a control transfer, and completes
static void run_setup(void) {
  assert(regs.TOKEN == token_of(TOK_PID_SETUP, 0) && regs.ADDR == 2);
  assert(!(regs.EP[0].CTL & (USB_ENDPT_EPCTLDIS_MASK | USB_ENDPT_RETRYDIS_MASK)));
  buffer_descriptor_t const* bd = &_hcd.bdt[OUT][sie.odd[OUT]];
  assert(bd->own && bd->bc == 8 && bd->data == 0);
  unsigned const count = events;
  sie_queue(OUT, TOK_PID_ACK, 0);
  finish_token();
  take_irq();
  assert(events == count + 1 && event.dev_addr == 2 && event.xfer_complete.ep_addr == 0);
}

static void open_both(uint8_t ep_addr) {
  reset();
  open_ep(2, 0, TUSB_XFER_CONTROL);
  open_ep(1, ep_addr, TUSB_XFER_BULK);
}

// A SETUP is sent during a bulk IN that is NAKed: it waits for the end of the token, and hcd_setup_send() does not
static void test_setup_during_nak(void) {
  open_both(0x81);
  start_xfer(1, 0x81, buffer[0], MPS);
  sie_queue(IN, TOK_PID_NAK, 2);
  assert(hcd_setup_send(0, 2, setup));
  assert(irq_enabled && regs.TOKEN == token_of(TOK_PID_IN, 0x81));
  next_frame();
  finish_token();
  take_irq();
  run_setup();
  next_frame();
  run_waiting(1, 0x81);
  assert_idle();
}

// A SETUP is sent before the end of a packet is handled: the bulk IN goes on with its own token, then the SETUP starts
static void test_setup_during_transfer(unsigned packets) {
  open_both(0x81);
  start_xfer(1, 0x81, buffer[0], (uint16_t)(packets * MPS));
  for (unsigned n = 1; n <= packets; n++) {
    assert(regs.TOKEN == token_of(TOK_PID_IN, 0x81) && regs.ADDR == 1);
    sie_queue(IN, TOK_PID_DATA0, 0);
    finish_token();
    if (n == 1) { assert(hcd_setup_send(0, 2, setup)); }
    take_irq();
  }
  assert(events == 1 && event.dev_addr == 1 && event.xfer_complete.ep_addr == 0x81);
  assert(event.xfer_complete.len == packets * MPS);
  run_setup();
  assert_idle();
}

// The second token of a bulk OUT still runs after the first one was NAKed
static void test_setup_during_second_token(void) {
  open_both(0x01);
  start_xfer(1, 0x01, buffer[0], 2 * MPS);
  sie_queue(OUT, TOK_PID_NAK, 0);
  sie_queue(OUT, TOK_PID_NAK, 2);
  finish_token();
  take_irq();
  assert(hcd_setup_send(0, 2, setup));
  assert(irq_enabled && regs.TOKEN == token_of(TOK_PID_OUT, 0x01));
  finish_token();
  take_irq();
  if (_hcd.on_bus == 0) { next_frame(); }
  run_setup();
}

// A frame starts while a token runs: the pipe waiting for it starts after the token
static void test_frame_during_token(void) {
  open_both(0x81);
  start_xfer(2, 0x80, buffer[0], MPS);
  sie_queue(IN, TOK_PID_DATA1, 2);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer[1], MPS));
  next_frame();
  finish_token();
  take_irq();
  assert(events == 1 && event.dev_addr == 2);
  run_waiting(1, 0x81);
  assert_idle();
}

int main(void) {
  test_setup_during_nak();
  for (unsigned packets = 1; packets <= 3; packets++) { test_setup_during_transfer(packets); }
  test_setup_during_second_token();
  test_frame_during_token();
  puts("ci_fs overlap checks passed");
  return 0;
}
