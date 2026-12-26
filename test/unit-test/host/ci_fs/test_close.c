// SPDX-License-Identifier: MIT
#include "sie.h"

// The token of a closed control transfer is ended whether it is NAKed or completes first. No bank stays with the SIE,
// nothing continues or completes, and the pipe can be used again.
static void test_control(uint8_t daddr, uint8_t ep_addr, uint16_t len, unsigned pid, unsigned delay) {
  unsigned const dir = tu_edpt_dir(ep_addr) ? IN : OUT;
  reset();
  open_ep(daddr, 0, TUSB_XFER_CONTROL);
  for (unsigned round = 0; round < 3; round++) { // both banks
    start_xfer(daddr, ep_addr, buffer[0], len);
    sie_queue(dir, pid, delay);
    if (dir == OUT && len > MPS) { sie_queue(OUT, pid, delay); }
    regs.TOKEN = 0xff;
    polls = 0;
    hcd_device_close(0, daddr);
    assert(irq_enabled && events == 0 && polls < 3 * POLLS_PER_MS);
    assert(regs.TOKEN == 0xff);
    assert_idle();
    assert(buffer[0][0] == (dir == IN && pid != TOK_PID_NAK ? DMA_BYTE : CPU_BYTE));
    assert(buffer[0][MPS] == CPU_BYTE);
    memset(buffer, CPU_BYTE, sizeof(buffer));
    open_ep(daddr, 0, TUSB_XFER_CONTROL);
    assert(find_pipe(daddr, 0) == (daddr ? 2 : 0));
  }
}

// Both tokens of a bulk OUT are waited for, however many ended before the close, and handled or not
static void test_two_tokens(unsigned pid, unsigned ended, bool handled) {
  reset();
  open_ep(1, 0x01, TUSB_XFER_BULK);
  start_xfer(1, 0x01, buffer[0], 2 * MPS);
  sie_queue(OUT, pid, 0);
  sie_queue(OUT, TOK_PID_ACK, 6);
  while (ended-- > 0) { finish_token(); }
  if (handled) { take_irq(); }
  assert(events == 0);
  hcd_device_close(0, 1);
  assert(events == 0);
  assert_idle();
}

// After the first token of an OUT failed, everything waits until the second one ended and was handled: the completion,
// as the buffer is still in use, and another device's pipe. The result of the second token is dropped.
static void test_failed_first_token(void) {
  reset();
  open_ep(1, 0x01, TUSB_XFER_BULK);
  start_xfer(1, 0x01, buffer[0], 2 * MPS);
  open_ep(2, 0, TUSB_XFER_CONTROL);
  assert(hcd_edpt_xfer(0, 2, 0x80, buffer[1], MPS));
  _hcd.pending = 0; // a frame has passed
  sie_queue(OUT, TOK_PID_STALL, 0);
  sie_queue(OUT, TOK_PID_ACK, 0);
  finish_token();
  take_irq();
  assert(events == 0 && _hcd.on_bus == TU_BIT(find_pipe(1, 0x01)) && regs.ADDR == 1);
  finish_token();
  next_frame();
  assert(_hcd.on_bus == TU_BIT(find_pipe(1, 0x01)) && !_hcd.bdt[OUT][0].own && !_hcd.bdt[OUT][1].own);
  take_irq();
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_STALLED && event.xfer_complete.len == 0);
  run_waiting(2, 0x80);
  assert_idle();
}

// The close starts no transfer of another device that waits for its turn. They go on in the next frame, with the retry
// setting of their type.
static void test_next_pipe(uint8_t type, uint8_t ep_addr, bool two_tokens) {
  reset();
  open_ep(1, two_tokens ? 0x01 : 0, two_tokens ? TUSB_XFER_BULK : TUSB_XFER_CONTROL);
  start_xfer(1, two_tokens ? 0x01 : 0x80, buffer[0], two_tokens ? 2 * MPS : MPS);
  open_ep(2, tu_edpt_number(ep_addr) ? ep_addr : 0, type);
  open_ep(3, 0x83, TUSB_XFER_BULK);
  assert(hcd_edpt_xfer(0, 2, ep_addr, buffer[1], MPS));
  assert(hcd_edpt_xfer(0, 3, 0x83, buffer[1], MPS));
  _hcd.pending = 0; // a frame has passed
  if (two_tokens) {
    sie_queue(OUT, TOK_PID_ACK, 0);
    sie_queue(OUT, TOK_PID_NAK, 5);
  } else {
    sie_queue(IN, TOK_PID_NAK, 2);
  }
  uint8_t const token = regs.TOKEN;
  hcd_device_close(0, 1);
  assert(events == 0 && _hcd.on_bus == 0 && regs.TOKEN == token);
  assert_idle();
  next_frame();
  int const num = find_pipe(2, ep_addr);
  assert(num >= 0 && _hcd.on_bus == TU_BIT(num) && events == 0 && sie.count == 0);
  assert(regs.TOKEN == token_of(TOK_PID_IN, ep_addr) && regs.ADDR == 2);
  assert(!!(regs.EP[0].CTL & USB_ENDPT_RETRYDIS_MASK) == (type != TUSB_XFER_CONTROL));
  assert(_hcd.bdt[IN][sie.odd[IN]].own); // the bank the SIE uses next

  run_waiting(2, ep_addr);
  run_waiting(3, 0x83);
  assert_idle();
}

// Another device's transfer has a token on the bus: the close does not wait for it, and it goes on
static void test_other_device_on_bus(void) {
  reset();
  open_ep(1, 0, TUSB_XFER_CONTROL);
  open_ep(2, 0x81, TUSB_XFER_BULK);
  start_xfer(2, 0x81, buffer[1], 2 * MPS);
  sie_queue(IN, TOK_PID_DATA0, 0);
  finish_token();
  assert(hcd_edpt_xfer(0, 1, 0x80, buffer[0], MPS));
  polls = 0;
  hcd_device_close(0, 1);
  assert(polls == 0 && events == 0);
  take_irq();
  run_waiting(2, 0x81);
  assert(event.xfer_complete.len == 2 * MPS);
  assert_idle();
}

// A token that does not end keeps every transfer waiting until it does, those of a new device on the same pipe included
static void test_timeout(uint8_t daddr) {
  reset();
  open_ep(daddr, 0, TUSB_XFER_CONTROL);
  start_xfer(daddr, 0x80, buffer[0], 2 * MPS);
  sie_queue(IN, TOK_PID_NAK, NEVER);
  hcd_device_close(0, daddr);
  assert(irq_enabled && polls >= 3 * POLLS_PER_MS && polls <= 5 * POLLS_PER_MS);
  assert(_hcd.bdt[IN][sie.odd[IN]].own); // not taken from the SIE

  open_ep(daddr, 0, TUSB_XFER_CONTROL);
  start_xfer(daddr, 0x80, buffer[1], MPS);
  sie.token[0].delay = 0;
  finish_token();
  take_irq();
  assert(events == 0);
  run_waiting(daddr, 0x80);
  assert(event.xfer_complete.len == MPS && buffer[0][0] == CPU_BYTE && buffer[1][0] == DMA_BYTE);
  assert_idle();
}

// The root device detaches with two results queued. Only one is cleared then, the other one belongs to no transfer.
static void test_leftover_result(void) {
  reset();
  open_ep(1, 0x01, TUSB_XFER_BULK);
  start_xfer(1, 0x01, buffer[0], 2 * MPS);
  sie_queue(OUT, TOK_PID_ACK, 0);
  sie_queue(OUT, TOK_PID_ACK, 0);
  finish_token();
  finish_token();
  process_bus_reset(0);
  regs.CTL |= USB_CTL_USBENSOFEN_MASK;
  (void)hc_access();
  assert(sie.stat_count == 1);
  take_irq();
  assert(events == 0);
  assert_idle();
}

// Nothing waits for a transfer that has not started
static void test_not_started(void) {
  reset();
  open_ep(1, 0x81, TUSB_XFER_BULK);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer[0], MPS));
  hcd_device_close(0, 1);
  assert(polls <= 1);
  next_frame();
  assert_idle();
  open_ep(1, 0x81, TUSB_XFER_BULK);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer[0], MPS));
}

int main(void) {
  static uint8_t const daddrs[] = { 0, 1 };
  static unsigned const delays[] = { 0, 2, POLLS_PER_MS }; // the last one waits for the next frame
  for (unsigned i = 0; i < TU_ARRAY_SIZE(daddrs); i++) {
    for (unsigned d = 0; d < TU_ARRAY_SIZE(delays); d++) {
      for (uint16_t len = MPS; len <= 2 * MPS; len += MPS) {
        test_control(daddrs[i], 0x80, len, TOK_PID_NAK, delays[d]);
        test_control(daddrs[i], 0x80, len, TOK_PID_DATA1, delays[d]);
        test_control(daddrs[i], 0x00, len, TOK_PID_NAK, delays[d]);
        test_control(daddrs[i], 0x00, len, TOK_PID_ACK, delays[d]);
      }
    }
    test_timeout(daddrs[i]);
  }
  for (unsigned ended = 0; ended <= 2; ended++) {
    test_two_tokens(TOK_PID_ACK, ended, false);
    test_two_tokens(TOK_PID_NAK, ended, false);
    test_two_tokens(TOK_PID_STALL, ended, false);
  }
  test_two_tokens(TOK_PID_ACK, 1, true);
  test_two_tokens(TOK_PID_NAK, 1, true);
  test_two_tokens(TOK_PID_STALL, 1, true);
  test_failed_first_token();
  for (unsigned two_tokens = 0; two_tokens <= 1; two_tokens++) {
    test_next_pipe(TUSB_XFER_CONTROL, 0x80, two_tokens);
    test_next_pipe(TUSB_XFER_BULK, 0x81, two_tokens);
  }
  test_other_device_on_bus();
  test_leftover_result();
  test_not_started();
  puts("ci_fs device close checks passed");
  return 0;
}
