/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 with max_nak = 0 (unlimited) and a chip so fast, or an SPI so slow, that HXFRDNIRQ is set at every HIRQ read:
// one handler call must end, so that a task can take the handler mutex.

#include "unity.h"
#include "test_watchdog.h"
#define CFG_TUH_MAX3421_ENDPOINT_TOTAL 40 // more than HANDLER_NAK_MAX, as with 8 devices
#include "max3421_chip.inc"

static uint8_t buf[3][64];

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned, or a mutex was taken while held");
}

static void configure(uint8_t max_nak) {
  const tuh_configure_param_t cfg = {.max3421 = {.max_nak = max_nak}};
  TEST_ASSERT_TRUE(hcd_configure(0, TUH_CFGID_MAX3421, &cfg));
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  memset(buf, 0, sizeof(buf));
  _handler_mutex = NULL; // a failed test may have left them taken
  _spi_mutex = NULL;
  configure(0);
  chip_init();
  open_bulk_in(1, 0x81);
  open_bulk_in(1, 0x82);
  open_bulk_in(1, 0x83);
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void next_frame(void) {
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, false); // starts the frame's first transaction, whose HXFRDNIRQ interrupts again
  hcd_int_handler(0, false);
}

void test_abort_gets_through_persistent_naks(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, false);
  TEST_ASSERT_EQUAL_UINT(HANDLER_NAK_MAX, chip.launched);
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq); // nothing is left pending without its interrupt

  // an interrupt latched meanwhile must not take the mutex for another round of NAKs
  hcd_int_handler(0, false);
  TEST_ASSERT_EQUAL_UINT(HANDLER_NAK_MAX, chip.launched);

  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  next_frame();
  TEST_ASSERT_EQUAL_UINT(HANDLER_NAK_MAX, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

void test_retries_go_on_in_the_next_frame(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, false);
  next_frame();
  TEST_ASSERT_EQUAL_UINT(2 * HANDLER_NAK_MAX, chip.launched);

  chip_script("data", 4, 0);
  next_frame();
  TEST_ASSERT_EQUAL_UINT(2 * HANDLER_NAK_MAX + 1, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, 4);
  TEST_ASSERT_EQUAL_MEMORY("data", buf[0], 4);
}

void test_a_new_transfer_starts_before_the_next_frame(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, false);

  chip_script("data", 4, 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x82, buf[1], 64));
  hcd_int_handler(0, false);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x82, 4);
}

static void queue_ep3(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x83, buf[2], 64));
}

// A transfer queued just before the bound still gets its turn in this frame: an isochronous one would lose it
void test_a_transfer_not_launched_yet_starts_before_the_handler_stops(void) {
  chip.fail_result = HRSL_NAK;
  chip.fail_mask = TU_BIT(HANDLER_NAK_MAX - 1) - 1u; // one NAK short of the bound, then 0x81 completes
  chip_script("data", 4, 0);
  chip_complete_hook = queue_ep3;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x82, buf[1], 64));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, false);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, 4);
  TEST_ASSERT_EQUAL_UINT(HANDLER_NAK_MAX + 2, chip.launched); // 0x82 reached the bound, 0x83 came after it
  TEST_ASSERT_EQUAL_HEX8(0x03, chip.hxfr);
}

void test_the_largest_nonzero_max_nak_is_not_cut_short(void) {
  configure(UINT8_MAX);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x82, buf[1], 64));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x83, buf[2], 64));
  hcd_int_handler(0, false);
  TEST_ASSERT_EQUAL_UINT(3 * (EP_STATE_ATTEMPT_MAX - EP_STATE_ATTEMPT_1), chip.launched);
}

void test_every_endpoint_is_asked_in_each_frame_with_more_than_the_bound_pending(void) {
  enum { EP_COUNT = HANDLER_NAK_MAX + 3 };
  TU_VERIFY_STATIC(EP_COUNT < CFG_TUH_MAX3421_ENDPOINT_TOTAL, "the endpoint table is too small");
  static uint8_t data[EP_COUNT][64];
  for (uint8_t i = 0; i < EP_COUNT; i++) {
    const uint8_t daddr = (uint8_t) (2 + i / 15);
    const uint8_t ep_addr = (uint8_t) (0x81 + i % 15);
    open_bulk_in(daddr, ep_addr);
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, daddr, ep_addr, data[i], 64));
  }
  hcd_int_handler(0, false);
  for (unsigned frame = 1; frame <= 3; frame++) {
    TEST_ASSERT_EQUAL_UINT(frame * EP_COUNT, chip.launched);
    for (size_t i = 0; i < CFG_TUH_MAX3421_ENDPOINT_TOTAL; i++) {
      TEST_ASSERT_NOT_EQUAL(EP_STATE_ATTEMPT_1, _hcd_data.ep[i].state); // asked at least once
    }
    next_frame();
  }
}
