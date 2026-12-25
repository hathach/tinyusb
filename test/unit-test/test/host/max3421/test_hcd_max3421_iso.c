/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 isochronous packets launched too late in the frame: they must still end, or nothing else is ever launched.

#include "unity.h"
#include "test_watchdog.h"
#include "max3421_chip.inc"

static uint8_t iso_data[48] = "isochronous";
static uint8_t bulk_data[8] = "bulk";
static uint8_t buf[64];

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned");
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  chip_init();
  chip_attach_full_speed();
  open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS);
  open_ep(1, 0x02, TUSB_XFER_ISOCHRONOUS);
  open_ep(1, 0x03, TUSB_XFER_BULK);
}

void tearDown(void) {
  test_watchdog_disarm();
}

// The isochronous launch meets the SOF while a bulk OUT waits for its turn
static void check_late_launch(uint8_t ep_addr, uint8_t* data) {
  chip.sof_mask = 0x1;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, data, sizeof(iso_data)));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x03, bulk_data, sizeof(bulk_data)));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
  const unsigned packets_before_sof = chip.sent + chip.out_count;

  chip_sof();
  hcd_int_handler(0, true);
  assert_complete(0, ep_addr, sizeof(iso_data));
  assert_complete(1, 0x03, sizeof(bulk_data));
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, packets_before_sof);
}

void test_late_iso_out_ends_in_the_next_frame(void) {
  check_late_launch(0x02, iso_data);
  TEST_ASSERT_EQUAL_MEMORY(iso_data, chip.out[0].data, sizeof(iso_data));
}

void test_late_iso_in_ends_in_the_next_frame(void) {
  chip_script(iso_data, sizeof(iso_data), 0);
  check_late_launch(0x81, buf);
  TEST_ASSERT_EQUAL_MEMORY(iso_data, buf, sizeof(iso_data));
}
