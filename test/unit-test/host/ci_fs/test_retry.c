// SPDX-License-Identifier: MIT
#include "sie.h"

// The device: it NAKs the tokens whose bit is set in `naks`, and takes an OUT packet only with the data toggle it
// expects. Another toggle means a packet sent again: it is ACKed but ignored (USB 2.0 8.6).
static struct {
  unsigned naks, toggle, taken;
} dev;

static void run_token(unsigned dir, uint8_t const* buf, uint16_t len) {
  buffer_descriptor_t const* bd = &_hcd.bdt[dir][sie.odd[dir]];
  bool const nak = dev.naks & 1;
  dev.naks >>= 1;
  bool const take = !nak && bd->data == dev.toggle;
  if (take) {
    unsigned const size = tu_min32(MPS, len - dev.taken);
    assert(bd->addr == (uint32_t)(uintptr_t)buf + dev.taken && bd->bc == size); // the next packet
    dev.taken += size;
    dev.toggle ^= 1;
  }
  assert(dir == OUT || nak || take); // the controller expects the toggle of the device
  sie_queue(dir, nak ? TOK_PID_NAK : (dir == OUT ? TOK_PID_ACK : TOK_PID_DATA0), 0);
  finish_token();
}

// Whatever tokens are NAKed, the device gets every packet once and in order
static void run_transfer(uint8_t ep_addr, uint8_t* buf, uint16_t len, unsigned naks) {
  unsigned const dir = tu_edpt_dir(ep_addr) ? IN : OUT;
  dev.naks = naks;
  dev.taken = 0;
  events = 0;
  start_xfer(1, ep_addr, buf, len);
  for (unsigned turn = 0; events == 0; turn++) {
    assert(turn < 32);
    while (sie.stat_count < _hcd.tokens) { run_token(dir, buf, len); }
    take_irq();
    if (_hcd.on_bus == 0) { next_frame(); }
  }
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_SUCCESS && event.xfer_complete.ep_addr == ep_addr);
  assert(event.xfer_complete.len == len && dev.taken == len);
  assert_idle();
}

static void test_bulk(uint8_t ep_addr, uint16_t len, unsigned naks) {
  reset();
  open_ep(1, ep_addr, TUSB_XFER_BULK);
  dev.toggle = 0;
  run_transfer(ep_addr, buffer[0], len, naks);
  run_transfer(ep_addr, buffer[0], len, naks); // starts with the toggle and bank the first one left
}

static void test_control(uint8_t data_ep, uint16_t len, unsigned naks) {
  static uint8_t const setup[8];
  reset();
  open_ep(1, 0, TUSB_XFER_CONTROL);
  for (unsigned n = 0; n < 2; n++) {
    assert(hcd_setup_send(0, 1, setup));
    sie_queue(OUT, TOK_PID_ACK, 0);
    finish_token();
    take_irq();
    dev.toggle = 1;
    run_transfer(data_ep, buffer[0], len, naks);
    dev.toggle = 1;
    run_transfer(data_ep ^ 0x80, buffer[1], 0, naks);
  }
}

// A control IN that is NAKed in every frame leaves the bus to another device's bulk IN
static void test_nak_yields(void) {
  reset();
  open_ep(1, 0, TUSB_XFER_CONTROL);
  open_ep(2, 0x81, TUSB_XFER_BULK);
  assert(hcd_edpt_xfer(0, 1, 0x80, buffer[0], MPS));
  for (unsigned n = 1; n <= 3; n++) {
    assert(hcd_edpt_xfer(0, 2, 0x81, buffer[1], MPS));
    next_frame();
    assert(_hcd.on_bus == TU_BIT(find_pipe(1, 0x80)));
    sie_queue(IN, TOK_PID_NAK, 0);
    finish_token();
    take_irq();
    run_waiting(2, 0x81);
    assert(events == n && _hcd.pending == TU_BIT(find_pipe(1, 0x80)));
  }
  next_frame();
  run_waiting(1, 0x80);
  assert_idle();
}

int main(void) {
  for (unsigned naks = 0; naks < 256; naks++) {
    for (uint16_t len = MPS; len <= 3 * MPS; len += MPS) {
      test_bulk(0x01, len, naks);
      test_bulk(0x81, len, naks);
      test_control(0x00, len, naks);
      test_control(0x80, len, naks);
    }
  }
  test_nak_yields();
  puts("ci_fs retry checks passed");
  return 0;
}
