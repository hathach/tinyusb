/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 OUT packets the device did not ACK: they stay in the double-buffered SNDFIFO and must not go out in place of
// a later packet.

#include "unity.h"
#include "test_watchdog.h"
#include "max3421_chip.inc"

static uint8_t old_data[5] = "blgKK";
static uint8_t new_data[10] = "abcdefghij";
static uint8_t last_data[10] = "KLMNOPQRST";

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned");
}

static void start(uint8_t revision) {
  chip_init_revision(revision);
  open_ep(0, 0x00, TUSB_XFER_CONTROL);
  open_ep(1, 0x02, TUSB_XFER_BULK);
  open_ep(1, 0x03, TUSB_XFER_BULK);
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  start(0x13);
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void send(uint8_t ep_addr, uint8_t* data, uint16_t len) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, data, len));
  hcd_int_handler(0, true);
}

static void next_frame(void) {
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true);
  hcd_int_handler(0, true);
}

static void assert_out(unsigned idx, uint8_t ep_num, void const* data, uint8_t len) {
  TEST_ASSERT_GREATER_THAN_UINT(idx, chip.out_count);
  TEST_ASSERT_EQUAL_UINT8(ep_num, chip.out[idx].ep_num);
  TEST_ASSERT_EQUAL_UINT8(len, chip.out[idx].len);
  TEST_ASSERT_EQUAL_MEMORY(data, chip.out[idx].data, len);
}

// Two further transfers send their own data, from packet idx on
static void check_in_step(unsigned idx) {
  send(0x02, new_data, sizeof(new_data));
  send(0x02, last_data, sizeof(last_data));
  assert_out(idx, 2, new_data, sizeof(new_data));
  assert_out(idx + 1, 2, last_data, sizeof(last_data));
  TEST_ASSERT_EQUAL_UINT(idx + 2, chip.out_count);
}

static void check_failed(uint8_t hresult, uint32_t fail_mask, xfer_result_t result) {
  chip.fail_result = hresult;
  chip.fail_mask = fail_mask;
  send(0x03, old_data, sizeof(old_data));
  assert_result(0, 0x03, result, 0);
  chip.fail_mask = 0;
  check_in_step(0);
}

void test_failed_packet_is_not_sent_later(void) {
  check_failed(HRSL_PKT_ERR, UINT32_MAX, XFER_RESULT_FAILED);
}

void test_stalled_packet_is_not_sent_later(void) {
  check_failed(HRSL_STALL, UINT32_MAX, XFER_RESULT_STALLED);
}

// Isochronous has no handshake: its packet is gone whatever the result, so taking it back would lose the step
void test_isochronous_error_leaves_nothing_behind(void) {
  open_ep(1, 0x04, TUSB_XFER_ISOCHRONOUS);
  chip.fail_result = HRSL_TOG_ERR; // under-run
  chip.fail_mask = 0x1;
  send(0x04, old_data, sizeof(old_data));
  assert_result(0, 0x04, XFER_RESULT_FAILED, 0);
  check_in_step(0);
  TEST_ASSERT_EQUAL_UINT(3, chip.sndbc_writes);
}

static void check_naked_then_dropped(bool close) {
  chip.fail_result = HRSL_NAK;
  chip.fail_mask = 0x1;
  send(0x03, old_data, sizeof(old_data));
  TEST_ASSERT_TRUE(close ? hcd_edpt_close(0, 1, 0x03) : hcd_edpt_abort_xfer(0, 1, 0x03));
  check_in_step(0);
}

void test_packet_aborted_after_a_nak_is_not_sent_later(void) {
  check_naked_then_dropped(false);
}

void test_packet_closed_after_a_nak_is_not_sent_later(void) {
  check_naked_then_dropped(true);
}

static void check_aborted_in_flight(uint8_t result) {
  chip.fail_result = result;
  chip.fail_mask = (result == HRSL_SUCCESS) ? 0 : 0x1;
  chip.hold_mask = 0x1;
  send(0x02, old_data, sizeof(old_data));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x02));
  chip_release();
}

void test_packet_aborted_in_flight_is_not_sent_later(void) {
  check_aborted_in_flight(HRSL_NAK);
  check_in_step(0);
}

void test_packet_acked_after_its_abort_leaves_nothing_behind(void) {
  check_aborted_in_flight(HRSL_SUCCESS);
  check_in_step(1);
  TEST_ASSERT_EQUAL_UINT(3, chip.sndbc_writes);
}

void test_naked_endpoint_keeps_its_data_from_another(void) {
  chip.fail_result = HRSL_NAK;
  chip.fail_mask = 0x1;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, old_data, sizeof(old_data)));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x03, new_data, sizeof(new_data)));
  hcd_int_handler(0, true);
  next_frame();
  assert_out(0, 3, new_data, sizeof(new_data));
  assert_out(1, 2, old_data, sizeof(old_data));
  check_in_step(2);
}

void test_setup_between_retries_leaves_the_packet_loaded(void) {
  static const uint8_t setup[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
  chip.fail_result = HRSL_NAK;
  chip.fail_mask = 0x1;
  send(0x02, old_data, sizeof(old_data));
  TEST_ASSERT_TRUE(hcd_setup_send(0, 0, setup));
  hcd_int_handler(0, true);
  next_frame();
  assert_out(0, 2, old_data, sizeof(old_data));
  TEST_ASSERT_EQUAL_UINT(1, chip.sndbc_writes);
  check_in_step(1);
}

void test_nak_retry_does_not_reload_the_packet(void) {
  chip.fail_result = HRSL_NAK;
  chip.fail_mask = 0x1;
  send(0x02, old_data, sizeof(old_data));
  next_frame();
  assert_out(0, 2, old_data, sizeof(old_data));
  TEST_ASSERT_EQUAL_UINT(1, chip.sndbc_writes);
}

static const uint8_t revisions[] = {0x01, 0x12, 0x13};

// SNDBC writes of a packet sent with this many repeats: only revisions 1 and 2 take it back for its first byte
static unsigned sndbc_writes(uint8_t revision, unsigned repeats) {
  return 1 + ((revision < 0x13) ? 2 * repeats : 0);
}

void test_nak_retry_in_the_same_frame_sends_the_first_byte(void) {
  const tuh_configure_max3421_t saved = _tuh_cfg;
  _tuh_cfg.max_nak = 4;
  for (size_t i = 0; i < TU_ARRAY_SIZE(revisions); i++) {
    start(revisions[i]);
    chip.fail_result = HRSL_NAK;
    chip.fail_mask = 0x3;
    send(0x02, old_data, sizeof(old_data));
    assert_out(0, 2, old_data, sizeof(old_data));
    TEST_ASSERT_EQUAL_UINT(sndbc_writes(revisions[i], 2), chip.sndbc_writes);
    check_in_step(1);
  }
  _tuh_cfg = saved;
}

void test_nak_retry_in_the_next_frame_sends_the_first_byte(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(revisions); i++) {
    start(revisions[i]);
    chip.fail_result = HRSL_NAK;
    chip.fail_mask = 0x1;
    send(0x02, old_data, sizeof(old_data));
    next_frame();
    assert_out(0, 2, old_data, sizeof(old_data));
    TEST_ASSERT_EQUAL_UINT(sndbc_writes(revisions[i], 1), chip.sndbc_writes);
    check_in_step(1);
  }
}

// The second packet's first byte comes from the middle of the transfer buffer
void test_retry_of_a_later_packet_sends_its_first_byte(void) {
  static uint8_t data[64 + 7];
  for (size_t i = 0; i < sizeof(data); i++) {
    data[i] = (uint8_t) (i + 1);
  }
  for (size_t i = 0; i < TU_ARRAY_SIZE(revisions); i++) {
    start(revisions[i]);
    chip.fail_result = HRSL_NAK;
    chip.fail_mask = 0x2;
    send(0x02, data, sizeof(data));
    next_frame();
    assert_out(0, 2, data, 64);
    assert_out(1, 2, data + 64, 7);
    assert_complete(0, 0x02, sizeof(data));
    check_in_step(2);
  }
}

void test_retry_of_a_zero_length_packet_writes_no_byte(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(revisions); i++) {
    start(revisions[i]);
    chip.fail_result = HRSL_NAK;
    chip.fail_mask = 0x1;
    send(0x02, NULL, 0);
    next_frame();
    TEST_ASSERT_EQUAL_UINT(1, chip.out_count);
    TEST_ASSERT_EQUAL_UINT8(0, chip.out[0].len);
    TEST_ASSERT_EQUAL_UINT(1, chip.sndbc_writes);
    check_in_step(1);
  }
}
