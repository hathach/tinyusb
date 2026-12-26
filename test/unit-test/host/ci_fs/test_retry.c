// SPDX-License-Identifier: MIT
#include "sie.h"

// What happens to a token. LOST: the device sees nothing valid. REPLY_LOST: the host sees nothing valid. ACK_LOST: the
// device misses the host's ACK of an IN packet, or as REPLY_LOST for an OUT.
enum { GOOD, NAKED, LOST, REPLY_LOST, ACK_LOST, FATES };

// The device: `fates` holds what happens to the next tokens, in base FATES. A packet sent again because its ACK was
// lost has the toggle of the last one: the receiver ACKs but ignores it (USB 2.0 8.6). For an IN, the controller is
// assumed to report that as a data error, as a comment in the driver says. The manual does not tell.
static struct {
  unsigned fates, toggle, taken;
  bool repeats;
} dev;
static unsigned errors, errors_in_a_row;

static void run_token(unsigned dir, uint8_t const* buf, uint16_t len) {
  buffer_descriptor_t const* bd = &_hcd.bdt[dir][sie.odd[dir]];
  unsigned const fate = dev.fates % FATES;
  dev.fates /= FATES;
  bool const expected = bd->data == dev.toggle;
  bool const passed = fate == GOOD || fate == ACK_LOST || (fate == REPLY_LOST && dir == OUT); // the packet arrived
  assert(dir == OUT || expected != dev.repeats);
  if (passed && expected) {
    unsigned const size = tu_min32(MPS, len - dev.taken);
    assert(bd->addr == (uint32_t)(uintptr_t)buf + dev.taken && bd->bc == size); // the next packet
    dev.taken += size;
  }

  unsigned pid;
  if (fate == NAKED) {
    pid = TOK_PID_NAK;
  } else if (dir == OUT) {
    pid = fate == GOOD ? TOK_PID_ACK : TOK_PID_BUSTO;
    if (passed && expected) { dev.toggle ^= 1; }
  } else {
    pid = fate == LOST ? TOK_PID_BUSTO : !passed || !expected ? TOK_PID_ERR : bd->data ? TOK_PID_DATA1 : TOK_PID_DATA0;
    if (passed) { dev.repeats = fate == ACK_LOST; }
    if (fate == GOOD) { dev.toggle ^= 1; }
  }
  bool const error = pid == TOK_PID_BUSTO || pid == TOK_PID_ERR;
  errors += error;
  errors_in_a_row = error ? errors_in_a_row + 1 : 0;
  sie_queue(dir, pid, 0);
  finish_token();
}

// Whatever happens to the tokens, the device gets every packet once and in order, or the transfer fails. With one token
// at a time that takes three errors in a row, else an error is enough.
static bool run_transfer(uint8_t ep_addr, uint8_t* buf, uint16_t len, unsigned fates) {
  unsigned const dir = tu_edpt_dir(ep_addr) ? IN : OUT;
  dev.fates = fates;
  dev.taken = 0;
  events = errors = errors_in_a_row = 0;
  start_xfer(1, ep_addr, buf, len);
  for (unsigned turn = 0; events == 0; turn++) {
    assert(turn < 32);
    while (sie.stat_count < _hcd.tokens) { run_token(dir, buf, len); }
    take_irq();
    if (_hcd.on_bus == 0) { next_frame(); }
  }
  bool const failed = event.xfer_complete.result != XFER_RESULT_SUCCESS;
  assert(events == 1 && event.xfer_complete.ep_addr == ep_addr);
  if (dir == OUT && len > MPS) {
    assert(!failed || errors > 0);
  } else {
    assert(failed == (errors_in_a_row == 3));
  }
  assert(failed ? event.xfer_complete.len <= dev.taken : (event.xfer_complete.len == len && dev.taken == len));
  assert_idle();
  return !failed;
}

static void test_bulk(uint8_t ep_addr, uint16_t len, unsigned fates) {
  reset();
  open_ep(1, ep_addr, TUSB_XFER_BULK);
  dev.toggle = 0;
  dev.repeats = false;
  if (run_transfer(ep_addr, buffer[0], len, fates)) {
    run_transfer(ep_addr, buffer[0], len, fates); // starts with the toggle and bank the first one left
  }
}

static void test_control(uint8_t data_ep, uint16_t len, unsigned fates) {
  static uint8_t const setup[8];
  reset();
  open_ep(1, 0, TUSB_XFER_CONTROL);
  for (unsigned n = 0; n < 2; n++) {
    events = 0;
    assert(hcd_setup_send(0, 1, setup));
    for (unsigned lost = 0; lost <= n; lost++) {
      assert(regs.TOKEN == token_of(TOK_PID_SETUP, 0) && !_hcd.bdt[OUT][sie.odd[OUT]].data);
      sie_queue(OUT, lost < n ? TOK_PID_BUSTO : TOK_PID_ACK, 0);
      regs.TOKEN = 0;
      finish_token();
      take_irq();
      next_frame();
    }
    assert(events == 1 && event.xfer_complete.result == XFER_RESULT_SUCCESS && event.xfer_complete.len == 8);
    dev.toggle = 1;
    dev.repeats = false;
    if (!run_transfer(data_ep, buffer[0], len, fates)) { return; }
    dev.toggle = 1;
    dev.repeats = false;
    if (!run_transfer(data_ep ^ 0x80, buffer[1], 0, fates)) { return; }
  }
}

// An isochronous packet is sent once
static void test_isochronous(void) {
  reset();
  open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS);
  start_xfer(1, 0x81, buffer[0], MPS);
  sie_queue(IN, TOK_PID_ERR, 0);
  finish_token();
  take_irq();
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert_idle();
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
  for (unsigned fates = 0; fates < FATES * FATES * FATES * FATES * FATES * FATES; fates++) { // of 6 tokens
    for (uint16_t len = MPS; len <= 3 * MPS; len += MPS) {
      test_bulk(0x01, len, fates);
      test_bulk(0x81, len, fates);
      test_control(0x00, len, fates);
      test_control(0x80, len, fates);
    }
  }
  test_isochronous();
  test_nak_yields();
  puts("ci_fs retry checks passed");
  return 0;
}
