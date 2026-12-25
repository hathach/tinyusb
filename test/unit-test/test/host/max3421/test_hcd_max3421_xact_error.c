/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 transactions ended by a bus error: resent up to three attempts, as USB 2.0 10.2.6 has it.

#include "unity.h"
#include "test_watchdog.h"
#include "max3421_chip.inc"

static uint8_t pattern[128];
static uint8_t buf[2][128];

static const uint8_t bus_errors[] = {HRSL_WRONG_PID, HRSL_PID_ERR, HRSL_PKT_ERR, HRSL_CRC_ERR,
                                     HRSL_K_ERR,     HRSL_J_ERR,   HRSL_TIMEOUT};

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned");
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  for (size_t i = 0; i < sizeof(pattern); i++) {
    pattern[i] = (uint8_t) (i + 1);
  }
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void start(uint8_t fail_result, uint32_t fail_mask) {
  memset(buf, 0, sizeof(buf));
  chip_init();
  chip.fail_result = fail_result;
  chip.fail_mask = fail_mask;
  open_ep(0, 0x00, TUSB_XFER_CONTROL);
  open_bulk_in(1, 0x81);
  open_ep(1, 0x02, TUSB_XFER_BULK);
}

void test_in_error_is_retried(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(bus_errors); i++) {
    start(bus_errors[i], 0x1);
    chip_script(pattern, 12, 0);

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(2, chip.launched);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_complete(0, 0x81, 12);
    TEST_ASSERT_EQUAL_MEMORY(pattern, buf[0], 12);
    TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, chip.tog);
  }
}

void test_three_errors_fail_the_transfer_once(void) {
  start(HRSL_PKT_ERR, 0x7);
  chip_script(pattern, 12, 0);

  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(3, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_result(0, 0x81, XFER_RESULT_FAILED, 0);

  // the next transfer has its own three attempts, on the unchanged toggle
  chip.fail_mask = 0x3u << 3;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(6, chip.launched);
  TEST_ASSERT_EQUAL_UINT(2, chip_complete_count);
  assert_complete(1, 0x81, 12);
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, chip.tog);
}

void test_a_received_packet_clears_the_count(void) {
  start(HRSL_PKT_ERR, 0x1b); // two errors before each packet
  chip_script(pattern, 64, 0);
  chip_script(pattern + 64, 12, 0);

  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 128));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(6, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, 76);
  TEST_ASSERT_EQUAL_MEMORY(pattern, buf[0], 76);
}

void test_a_nak_clears_the_count(void) {
  start(HRSL_CRC_ERR, 0x1b); // two errors before each NAK
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(3, chip.launched);
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true); // starts the frame's first transaction, whose HXFRDNIRQ interrupts again
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(6, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

// Revisions 1 and 2 take the packet back at each retry to write its first byte again
void test_out_error_resends_the_loaded_packet(void) {
  static const uint8_t revisions[] = {0x01, 0x12, 0x13};
  for (size_t i = 0; i < TU_ARRAY_SIZE(revisions); i++) {
    start(HRSL_TIMEOUT, 0x3);
    chip_revision = _hcd_data.revision = revisions[i];
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, pattern, 12));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(3, chip.launched);
    TEST_ASSERT_EQUAL_UINT((revisions[i] < 0x13) ? 5 : 1, chip.sndbc_writes);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_complete(0, 0x02, 12);
    TEST_ASSERT_EQUAL_UINT8(12, chip.out[0].len);
    TEST_ASSERT_EQUAL_MEMORY(pattern, chip.out[0].data, 12);
    TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, chip.tog);
  }
}

static void next_frame(void) {
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true); // starts the frame's first transaction, whose HXFRDNIRQ interrupts again
  hcd_int_handler(0, true);
}

// A duplicate is a transaction without an error: two errors, a duplicate and two more errors do not add up to three
void test_a_duplicate_packet_clears_the_count(void) {
  start(HRSL_CRC_ERR, 0x1f);
  chip.hold_mask = 0x2;
  chip_script(pattern, 12, 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);

  chip.fail_result = HRSL_TOG_ERR;
  chip_release();
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(3, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);

  chip.fail_result = HRSL_CRC_ERR;
  next_frame();
  TEST_ASSERT_EQUAL_UINT(6, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, 12);
  TEST_ASSERT_EQUAL_MEMORY(pattern, buf[0], 12);
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, chip.tog);
}

// Like NAKs: max_nak per frame, for as long as the transfer is wanted
void test_endless_duplicates_are_paced_and_can_be_aborted(void) {
  start(HRSL_TOG_ERR, UINT32_MAX);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip.launched);
  for (unsigned frame = 1; frame <= 10; frame++) {
    next_frame();
    TEST_ASSERT_EQUAL_UINT(1 + frame, chip.launched);
  }
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);

  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  next_frame();
  TEST_ASSERT_EQUAL_UINT(11, chip.launched);
}

void test_out_toggle_error_is_not_retried(void) {
  start(HRSL_TOG_ERR, 0x1);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, pattern, 12));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip.launched);
  assert_result(0, 0x02, XFER_RESULT_FAILED, 0);
}

void test_status_stage_error_is_retried(void) {
  start(HRSL_PKT_ERR, 0x1);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 0, 0x80, NULL, 0));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  TEST_ASSERT_EQUAL_HEX8(HXFR_HS, chip.hxfr);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x80, 0);
}

void test_abort_during_a_retry_drops_it(void) {
  start(HRSL_PKT_ERR, 0x3);
  chip.hold_mask = 0x2; // the retry stays in flight
  chip_script(pattern, 12, 0);

  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));

  // a new transfer waits for the retry's result, and starts with no error counted
  chip.fail_mask |= 0x3u << 2;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[1], 64));
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  chip_release();
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(5, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, 12);
  TEST_ASSERT_EQUAL_MEMORY(pattern, buf[1], 12);
  TEST_ASSERT_EACH_EQUAL_HEX8(0, buf[0], sizeof(buf[0]));
}

void test_close_during_a_retry_ends_it(void) {
  start(HRSL_PKT_ERR, 0x3);
  chip.hold_mask = 0x2;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_TRUE(hcd_edpt_close(0, 1, 0x81));
  chip_release();
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

void test_setup_and_isochronous_errors_fail_at_once(void) {
  static const uint8_t setup[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
  start(HRSL_PKT_ERR, 0x3);
  open_ep(1, 0x83, TUSB_XFER_ISOCHRONOUS);

  TEST_ASSERT_TRUE(hcd_setup_send(0, 0, setup));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip.launched);
  assert_result(0, 0x00, XFER_RESULT_FAILED, 0);

  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x83, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  assert_result(1, 0x83, XFER_RESULT_FAILED, 0);
  TEST_ASSERT_EQUAL_UINT(2, chip_complete_count);
}

void test_other_results_are_not_retried(void) {
  static const uint8_t results[] = {HRSL_STALL, HRSL_BAD_BYTECOUNT, HRSL_BABBLE};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    start(results[i], 0x1);
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(1, chip.launched);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_result(0, 0x81, (results[i] == HRSL_STALL) ? XFER_RESULT_STALLED : XFER_RESULT_FAILED, 0);
  }
}
