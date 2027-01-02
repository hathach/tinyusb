// SPDX-License-Identifier: MIT
// The fsdev device driver on a RAM register block and PMA. Include once per test, after any NVIC override.
#ifndef FSDEV_TEST_H_
#define FSDEV_TEST_H_
#include <assert.h>
#include <string.h>

#include "portable/st/stm32_fsdev/fsdev_common.c"
#include "portable/st/stm32_fsdev/dcd_stm32_fsdev.c"

uint32_t test_usb_regs[0x60 / 4];
uint32_t test_pma[1024 / 4];

void tu_hwfifo_write(volatile void *hwfifo, const uint8_t *src, uint16_t len, const tu_hwfifo_access_t *access_mode) {
  (void) access_mode;
  memcpy((void *) (uintptr_t) hwfifo, src, len);
}

// Only endpoints transferring through a tu_fifo use these; the tests have none
uint16_t tu_fifo_read_n_access_mode(tu_fifo_t *f, void *buffer, uint16_t n, const tu_hwfifo_access_t *access_mode) {
  (void) f;
  (void) buffer;
  (void) access_mode;
  assert(false);
  return n;
}

uint16_t tu_fifo_write_n_access_mode(tu_fifo_t *f, const void *data, uint16_t n,
                                     const tu_hwfifo_access_t *access_mode) {
  (void) f;
  (void) data;
  (void) access_mode;
  assert(false);
  return n;
}
#endif
