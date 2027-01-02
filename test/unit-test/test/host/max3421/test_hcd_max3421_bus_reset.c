/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 transactions and the bus reset: one that never gets its HXFRDNIRQ must not hold up all later ones.

#include "unity.h"
#include "test_watchdog.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"

static void (*lock_hook)(void); // the task that has the mutex runs before it is taken

static bool test_mutex_lock(osal_mutex_t mutex_hdl, uint32_t msec) {
  if (lock_hook != NULL) {
    lock_hook();
  }
  return (osal_mutex_lock)(mutex_hdl, msec);
}

#define osal_mutex_lock(_hdl, _ms) test_mutex_lock(_hdl, _ms)
#include "max3421_chip.inc"
#undef osal_mutex_lock

static uint8_t setup_packet[8] = {0x80, 0x06, 0, 1, 0, 0, 8, 0};
static uint8_t packet[8] = "device";
static uint8_t buf[2][64];

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned");
}

static void set_max_nak(uint8_t max_nak) {
  const tuh_configure_param_t cfg = {.max3421 = {.max_nak = max_nak}};
  TEST_ASSERT_TRUE(hcd_configure(0, TUH_CFGID_MAX3421, &cfg));
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  memset(buf, 0, sizeof(buf));
  lock_hook = NULL;
  set_max_nak(MAX_NAK_DEFAULT);
  chip_init();
  open_ep(0, 0x00, TUSB_XFER_CONTROL);
  chip_attach_full_speed();
  open_bulk_in(1, 0x81);
  open_ep(1, 0x02, TUSB_XFER_BULK);
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void run_frame(void) {
  chip_sof();
  hcd_int_handler(0, true);
  hcd_int_handler(0, true); // what the first one launched
}

static void send(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, packet, sizeof(packet)));
}

static void assert_sent(unsigned idx) {
  TEST_ASSERT_LESS_THAN_UINT(chip.out_count, idx);
  TEST_ASSERT_EQUAL_UINT8(sizeof(packet), chip.out[idx].len);
  TEST_ASSERT_EQUAL_MEMORY(packet, chip.out[idx].data, sizeof(packet));
}

// Nothing is launched before the reset has ended, then transfer 0x02 is
static void end_reset(unsigned launched) {
  hcd_int_handler(0, true);
  run_frame();
  TEST_ASSERT_EQUAL_UINT(launched, chip.launched);
  TEST_ASSERT_TRUE(chip.bus_reset);

  hcd_port_reset_end(0);
  TEST_ASSERT_FALSE(chip.bus_reset);
  run_frame();
  TEST_ASSERT_EQUAL_UINT(launched + 1, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x02, sizeof(packet));
  assert_sent(chip.out_count - 1);
}

// Cut before its ACK: the packet is still in SNDFIFO
void test_transfer_cut_by_a_port_reset_runs_again(void) {
  chip.hold_mask = 0x1;
  send();
  hcd_port_reset(0);
  end_reset(1);
  TEST_ASSERT_EQUAL_UINT(1, chip.out_count);
}

// ACKed before the reset, which comes before the handler: SNDFIFO is empty and is loaded again
static void check_acked_before_reset(bool handler_runs) {
  chip.hold_mask = 0x1;
  send();
  chip_release();
  hcd_port_reset(0);
  if (handler_runs) {
    hcd_int_handler(0, true);
  }
  hcd_port_reset_end(0);
  run_frame();
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x02, sizeof(packet));
  TEST_ASSERT_EQUAL_UINT(2, chip.out_count);
  assert_sent(0);
  assert_sent(1);
}

void test_transfer_acked_before_a_port_reset_runs_again(void) {
  check_acked_before_reset(true);
}

void test_transfer_acked_and_not_seen_before_the_reset_ends_runs_again(void) {
  check_acked_before_reset(false);
}

void test_result_that_comes_after_the_reset_started_is_dropped(void) {
  chip.hold_mask = 0x1;
  send();
  hcd_port_reset(0);
  chip.hrsl = HRSL_TOG_ERR;
  chip.hirq |= HIRQ_HXFRDN_IRQ;
  end_reset(1);
}

void test_late_result_does_not_end_the_next_transfer(void) {
  chip.hold_mask = 0x3;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  hcd_port_reset(0);
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  chip.hrsl = HRSL_TOG_ERR;
  chip.hirq |= HIRQ_HXFRDN_IRQ; // not handled before the reset ends
  hcd_port_reset_end(0);
  send();
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(2, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

static void reset_port(void) {
  chip_complete_hook = NULL;
  hcd_port_reset(0);
}

// With the handler in a task, usbh may reset the port while the handler posts a completion
void test_port_reset_while_a_completion_is_posted(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  chip_script(packet, sizeof(packet), 0);
  chip_complete_hook = reset_port;
  send();
  chip.hrsl = HRSL_STALL; // ends 0x81, with 0x02 queued behind it
  hcd_int_handler(0, true);
  chip_complete_count = 0;
  end_reset(1);
}

static void run_handler_that_has_the_lock(void) {
  lock_hook = NULL;
  hcd_int_handler(0, true);
}

static void answer_third_launch(void) {
  if (chip.launched == 3) {
    chip_script(packet, sizeof(packet), 0);
  }
}

// The NAKed IN whose retries were stopped goes on at the next frame
static void check_nak_retries_resume(void) {
  TEST_ASSERT_EQUAL_UINT(1, chip.launched);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
  chip_launch_hook = answer_third_launch;
  run_frame(); // retries at once again
  TEST_ASSERT_EQUAL_UINT(3, chip.launched);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, sizeof(packet));
  TEST_ASSERT_EQUAL_MEMORY(packet, buf[0], sizeof(packet));
}

// With the handler in a task and max_nak = 0, hcd_port_reset() waits for a handler that retries a NAKed IN
void test_port_reset_stops_endless_nak_retries(void) {
  set_max_nak(0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  lock_hook = run_handler_that_has_the_lock;
  hcd_port_reset(0);
  TEST_ASSERT_NULL(lock_hook);
  TEST_ASSERT_TRUE(chip.bus_reset);

  hcd_port_reset_end(0);
  check_nak_retries_resume();
}

// So does hcd_port_reset_end(), with no reset active
void test_reset_end_without_a_reset_stops_endless_nak_retries(void) {
  set_max_nak(0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  lock_hook = run_handler_that_has_the_lock;
  hcd_port_reset_end(0);
  TEST_ASSERT_NULL(lock_hook);
  check_nak_retries_resume();
}

void test_reset_end_without_a_reset_keeps_a_received_packet(void) {
  chip_script(packet, sizeof(packet), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  hcd_port_reset_end(0);
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x81, sizeof(packet));
  TEST_ASSERT_EQUAL_MEMORY(packet, buf[0], sizeof(packet));
  TEST_ASSERT_EQUAL_UINT(0, chip.acked_unread);
}

void test_transfer_queued_during_a_port_reset_waits(void) {
  hcd_port_reset(0);
  send();
  end_reset(0);
}

// Its data is in, only the HXFRDNIRQ is missing
void test_received_packet_cut_by_a_port_reset(void) {
  chip.hold_mask = 0x1;
  chip_script(packet, sizeof(packet), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_MEMORY(packet, buf[0], sizeof(packet));

  hcd_port_reset(0);
  hcd_port_reset_end(0);
  chip.fail_result = HRSL_J_ERR; // the device no longer answers at this address
  chip.fail_mask = UINT32_MAX;
  run_frame();
  assert_result(0, 0x81, XFER_RESULT_FAILED, sizeof(packet));
}

// Both RCVFIFO pages are full when the reset ends
void test_unread_packets_do_not_reach_the_next_transfer(void) {
  static const uint8_t setup_sent[8] = {0x80, 0x06, 0, 1, 0, 0, 8, 0};
  chip.hold_mask = 0x1;
  chip_script(packet, sizeof(packet), 0);
  chip_script(packet, sizeof(packet), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  TEST_ASSERT_TRUE(chip_in_received());
  hcd_port_reset(0);
  hcd_device_close(0, 1);
  hcd_port_reset_end(0);

  TEST_ASSERT_TRUE(hcd_setup_send(0, 0, setup_packet));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x00, sizeof(setup_packet));
  TEST_ASSERT_EQUAL_MEMORY(setup_sent, setup_packet, sizeof(setup_packet));
  TEST_ASSERT_EACH_EQUAL_HEX8(0, buf[0], sizeof(buf[0]));
  TEST_ASSERT_EQUAL_UINT(2, chip.page);
  TEST_ASSERT_EQUAL_UINT(0, chip.acked_unread);
}

void test_transfer_aborted_before_a_port_reset_stays_aborted(void) {
  chip.hold_mask = 0x1;
  chip_script(packet, sizeof(packet), 0);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], sizeof(buf[0])));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  hcd_port_reset(0);
  send();
  end_reset(1);
  TEST_ASSERT_EACH_EQUAL_HEX8(0, buf[0], sizeof(buf[0]));
}

static void enumerate_after_unplug(void) {
  hcd_device_close(0, 1);
  chip_attach_full_speed();
  hcd_port_reset(0);
  hcd_port_reset_end(0);
  hcd_int_handler(0, true);

  chip_complete_count = 0;
  TEST_ASSERT_TRUE(hcd_setup_send(0, 0, setup_packet));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
  assert_complete(0, 0x00, sizeof(setup_packet));
}

void test_unplug_with_a_transfer_in_flight(void) {
  chip.hold_mask = 0x1;
  send();
  chip_detach();
  enumerate_after_unplug();
}

// With the handler in a task, another task may submit before the handler ends the reset it does on an unplug
void test_transfer_queued_during_the_unplug_reset(void) {
  chip_remove_hook = send;
  chip_detach();
  TEST_ASSERT_EQUAL_UINT(0, chip.launched);
  enumerate_after_unplug();
}
