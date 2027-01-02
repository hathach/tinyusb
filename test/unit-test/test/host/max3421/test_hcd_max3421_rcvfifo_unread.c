/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 IN packets the driver does not keep whole: every byte is read from RCVFIFO before RCVDAVIRQ is acknowledged.

#include "unity.h"
#include "max3421_chip.inc"

static uint8_t pattern[64];
static uint8_t buf[65];

void setUp(void) {
  for (size_t i = 0; i < sizeof(pattern); i++) {
    pattern[i] = (uint8_t) (i + 1);
  }
  memset(buf, 0, sizeof(buf));
  chip_init();
  open_bulk_in(1, 0x81);
}

void tearDown(void) {
  TEST_ASSERT_EQUAL_UINT(1, chip.page);
  TEST_ASSERT_EQUAL_UINT(0, chip.acked_unread);
  TEST_ASSERT_EQUAL_UINT(0, chip.over_read);
}

static void check_overrun(uint8_t packet_len, uint16_t xfer_len) {
  chip_script(pattern, packet_len, 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, xfer_len));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, xfer_len);
  if (xfer_len > 0) {
    TEST_ASSERT_EQUAL_MEMORY(pattern, buf, xfer_len);
  }
  TEST_ASSERT_EACH_EQUAL_HEX8(0, buf + xfer_len, sizeof(buf) - xfer_len);
}

void test_packet_longer_than_the_transfer(void) {
  check_overrun(64, 13);
}

void test_packet_one_byte_longer_than_the_transfer(void) {
  check_overrun(14, 13);
}

void test_packet_for_a_zero_length_transfer(void) {
  check_overrun(8, 0);
}

void test_packet_that_fits(void) {
  check_overrun(64, 64);
}

void test_packet_of_an_aborted_transfer(void) {
  chip_script(pattern, 64, 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, 64));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
  TEST_ASSERT_EACH_EQUAL_HEX8(0, buf, sizeof(buf));
}

void test_packet_of_a_closed_endpoint(void) {
  chip_script(pattern, 7, 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, 64));
  TEST_ASSERT_TRUE(hcd_edpt_close(0, 1, 0x81));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
  TEST_ASSERT_EACH_EQUAL_HEX8(0, buf, sizeof(buf));
}
