// SPDX-License-Identifier: MIT
#include "sie.h"

enum { PADDING_BYTE = 0xee, NO_NAK = 1000 };

static uint8_t data_byte(unsigned i) { return (uint8_t)(i % 83); } // differs between packets, and from CPU_BYTE

// A read of `len` bytes gets the `count` bytes the device has, and leaves everything behind the buffer alone. If the
// last packet took the way through the driver's buffer, the unused part of the caller's buffer is unchanged too.
// Packet `nak_at` has to be read again.
static void test_read(uint8_t ep_addr, uint8_t type, uint16_t mps, uint16_t len, uint16_t count, unsigned nak_at) {
  reset();
  open_ep(1, tu_edpt_number(ep_addr) ? ep_addr : 0, type);
  _hcd.pipe[find_pipe(1, ep_addr)].max_packet_size = mps;
  start_xfer(1, ep_addr, buffer[0], len);
  unsigned done = 0, untouched = 0;
  for (unsigned packet = 0; events == 0;) {
    bool const nak = packet == nak_at;
    buffer_descriptor_t* bd = &_hcd.bdt[IN][sie.odd[IN]];
    assert(bd->bc == tu_min32(mps, len - done));
    sie_queue(IN, nak ? TOK_PID_NAK : TOK_PID_DATA0, 0);
    finish_token();
    if (nak) {
      nak_at = NO_NAK;
    } else {
      unsigned const size = tu_min32(mps, count - done);
      uint8_t* dma = (uint8_t*)(uintptr_t)bd->addr;
      untouched = dma == (uint8_t*)_hcd.in_packet ? done + size : done + bd->bc;
      for (unsigned i = 0; i < size; i++) { dma[i] = data_byte(done + i); }
      if (dma == (uint8_t*)_hcd.in_packet) { memset(dma + size, PADDING_BYTE, sizeof(_hcd.in_packet) - size); }
      bd->bc = size;
      done += size;
      packet++;
    }
    take_irq();
    if (_hcd.on_bus == 0) { next_frame(); }
  }
  assert(event.xfer_complete.result == XFER_RESULT_SUCCESS && event.xfer_complete.len == count && done == count);
  for (unsigned i = 0; i < count; i++) { assert(buffer[0][i] == data_byte(i)); }
  for (unsigned i = untouched; i < sizeof(buffer); i++) { assert(((uint8_t*)buffer)[i] == CPU_BYTE); }
  assert_idle();
}

static void test_lengths(uint8_t ep_addr, uint8_t type, uint16_t mps, uint16_t max_len) {
  for (uint16_t len = 1; len <= max_len; len++) {
    for (uint16_t count = 0; count <= len; count++) {
      test_read(ep_addr, type, mps, len, count, NO_NAK);
      for (unsigned nak_at = 0; nak_at <= count / mps && nak_at * mps < len; nak_at++) {
        test_read(ep_addr, type, mps, len, count, nak_at);
      }
    }
  }
}

int main(void) {
  test_lengths(0x80, TUSB_XFER_CONTROL, MPS, 3 * MPS);
  test_lengths(0x81, TUSB_XFER_BULK, MPS, 3 * MPS);
  test_lengths(0x82, TUSB_XFER_INTERRUPT, MPS, 3 * MPS);
  test_lengths(0x82, TUSB_XFER_INTERRUPT, 5, 6 * 5); // every full packet goes through the driver's buffer
  puts("ci_fs short read checks passed");
  return 0;
}
