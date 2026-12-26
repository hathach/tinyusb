/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 host data toggle after Clear Feature(ENDPOINT_HALT) and after an endpoint is closed and opened again: the
// device is back at DATA0 then (USB 2.0 9.4.5). The chip complements its toggle bit at each good packet, so the bit
// is 1 after one packet that went as DATA0.

#include "unity.h"
#include "test_watchdog.h"
#include "max3421_chip.inc"

static const uint8_t setup_packet[8] = {0x02, 0x01, 0, 0, 0x81, 0, 0, 0};
static uint8_t device_data[8] = "device";
static uint8_t old_data[5] = "blgKK";
static uint8_t new_data[10] = "abcdefghij";
static uint8_t buf[64];

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned");
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  chip_init();
  open_ep(1, 0x00, TUSB_XFER_CONTROL);
  open_bulk_in(1, 0x81);
  open_ep(1, 0x01, TUSB_XFER_BULK);
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void xfer(uint8_t ep_addr, uint8_t* data, uint16_t len, xfer_result_t result) {
  chip_complete_count = 0;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, data, len));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  TEST_ASSERT_EQUAL_HEX8(ep_addr, chip_complete[0].ep_addr);
  TEST_ASSERT_EQUAL(result, chip_complete[0].result);
}

// One IN packet and the toggle bit it left: set if it was DATA0
static uint8_t receive(void) {
  chip_script(device_data, sizeof(device_data), 0);
  xfer(0x81, buf, sizeof(buf), XFER_RESULT_SUCCESS);
  return chip.tog & HRSL_RCVTOGRD;
}

static uint8_t send(void) {
  xfer(0x01, new_data, sizeof(new_data), XFER_RESULT_SUCCESS);
  return chip.tog & HRSL_SNDTOGRD;
}

static void stall(uint8_t ep_addr) {
  chip.fail_result = HRSL_STALL;
  chip.fail_mask = UINT32_MAX;
  xfer(ep_addr, old_data, sizeof(old_data), XFER_RESULT_STALLED);
  chip.fail_mask = 0;
}

static void control_no_data(void) {
  chip_complete_count = 0;
  TEST_ASSERT_TRUE(hcd_setup_send(0, 1, setup_packet));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  xfer(0x80, NULL, 0, XFER_RESULT_SUCCESS);
}

void test_clear_stall_resets_in(void) {
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
  stall(0x81);
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x81));
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
}

// The packet that met the STALL is still in SNDFIFO: at DATA0 the device would take it for the new one
void test_clear_stall_resets_out(void) {
  TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, send());
  stall(0x01);
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x01));
  TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, send());
  TEST_ASSERT_EQUAL_UINT(2, chip.out_count);
  TEST_ASSERT_EQUAL_UINT8(sizeof(new_data), chip.out[1].len);
  TEST_ASSERT_EQUAL_MEMORY(new_data, chip.out[1].data, sizeof(new_data));
}

void test_clear_stall_leaves_the_other_direction(void) {
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
  TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, send());
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x01));
  TEST_ASSERT_EQUAL_HEX8(0, receive()); // went as DATA1
  TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, send());
}

// Reset Recovery with the last IN aborted in flight: its result, and the toggle it leaves, come before the requests
void test_reset_recovery_after_an_abort(void) {
  TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, send());
  chip.hold_mask = TU_BIT(chip.launched);
  chip_script(device_data, sizeof(device_data), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  TEST_ASSERT_TRUE(hcd_setup_send(0, 1, setup_packet)); // waits for the aborted transaction
  chip_release();
  hcd_int_handler(0, true);
  xfer(0x80, NULL, 0, XFER_RESULT_SUCCESS);

  control_no_data();
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x81));
  control_no_data();
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x01));

  TEST_ASSERT_EQUAL_HEX8(HRSL_SNDTOGRD, send());
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
}

// NAKed out for this frame, so waiting with nothing on the bus
void test_clear_stall_refuses_a_pending_transfer(void) {
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  hcd_int_handler(0, true);
  TEST_ASSERT_FALSE(hcd_edpt_clear_stall(0, 1, 0x81));

  chip_complete_count = 0;
  chip_script(device_data, sizeof(device_data), 0);
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true);
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  TEST_ASSERT_EQUAL_HEX8(0, chip.tog & HRSL_RCVTOGRD); // still went as DATA1
}

void test_clear_stall_refuses_an_aborted_transaction_on_the_bus(void) {
  chip.hold_mask = 0x1;
  chip_script(device_data, sizeof(device_data), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  TEST_ASSERT_FALSE(hcd_edpt_clear_stall(0, 1, 0x81));
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x01)); // idle

  chip_release();
  hcd_int_handler(0, true);
  TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, 0x81));
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
}

void test_clear_stall_needs_an_open_endpoint(void) {
  TEST_ASSERT_FALSE(hcd_edpt_clear_stall(0, 1, 0x82));
  TEST_ASSERT_FALSE(hcd_edpt_clear_stall(0, 2, 0x81));
}

// SET_INTERFACE: the class closes the endpoint and opens it again
void test_reopen_starts_at_data0(void) {
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
  TEST_ASSERT_TRUE(hcd_edpt_close(0, 1, 0x81));
  open_bulk_in(1, 0x81);
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
}

void test_reopen_in_flight_starts_at_data0(void) {
  chip.hold_mask = 0x1;
  chip_script(device_data, sizeof(device_data), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  TEST_ASSERT_TRUE(hcd_edpt_close(0, 1, 0x81));
  open_bulk_in(1, 0x81);
  chip_release();
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
  TEST_ASSERT_EQUAL_HEX8(HRSL_RCVTOGRD, receive());
}
