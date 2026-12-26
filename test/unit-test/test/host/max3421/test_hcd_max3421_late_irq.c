/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 interrupts that arrive while hcd_int_handler() works on completed transactions: each is handled, once, before
// it returns. The edge of one left pending can be lost: Espressif drops it while INT is masked for an SPI access.

#include "unity.h"
#include "test_watchdog.h"
#include "max3421_chip.inc"

static uint8_t packet[8] = "device";
static uint8_t buf[64];

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("the handler never returned");
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  chip_init();
  chip_attach_full_speed();
  open_bulk_in(1, 0x81);
  open_ep(1, 0x02, TUSB_XFER_BULK);
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void frame_starts(void) {
  chip.hirq |= HIRQ_FRAME_IRQ;
  chip_launch_hook = NULL;
}

static void device_unplugged(void) {
  chip.jk = 0;
  chip.hirq |= HIRQ_CONDET_IRQ;
  chip_launch_hook = NULL;
}

static void reset_ends_after_hxfrdn_is_read(void) {
  if (chip.hirq & HIRQ_HXFRDN_IRQ) {
    chip.hirq |= HIRQ_BUSEVENT_IRQ | HIRQ_CONDET_IRQ;
    chip_hirq_read_hook = NULL;
  }
}

static void condet_of_a_reset(void) {
  chip.hirq |= HIRQ_CONDET_IRQ;
  chip_launch_hook = NULL;
}

static void queue_until_naked(void) {
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, sizeof(buf)));
  hcd_int_handler(0, true); // out of NAKs, waits for a frame
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

// Two OUT transfers queued, so that the handler launches the second one
static void two_transfers(void (*hook)(void)) {
  chip.hold_mask = TU_BIT(chip.launched);
  const unsigned launched = chip.launched;
  open_ep(1, 0x03, TUSB_XFER_BULK);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, packet, sizeof(packet)));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x03, packet, sizeof(packet)));
  chip_launch_hook = hook;
  chip_release();
  hcd_int_handler(0, true);
  TEST_ASSERT_GREATER_OR_EQUAL_UINT(launched + 2, chip.launched);
  assert_complete(0, 0x02, sizeof(packet));
}

void test_frame_in_the_handler_is_counted(void) {
  two_transfers(frame_starts);
  assert_complete(1, 0x03, sizeof(packet));
  TEST_ASSERT_EQUAL_UINT32(1, hcd_frame_number(0));
}

void test_frame_before_the_handler_is_counted_once(void) {
  chip.hirq |= HIRQ_FRAME_IRQ;
  two_transfers(NULL);
  TEST_ASSERT_EQUAL_UINT32(1, hcd_frame_number(0));
}

void test_frame_in_the_handler_restarts_a_naked_endpoint(void) {
  queue_until_naked();
  chip_script(packet, sizeof(packet), 0);
  two_transfers(frame_starts);
  assert_complete(2, 0x81, sizeof(packet));
}

void test_unplug_in_the_handler_is_reported(void) {
  two_transfers(device_unplugged);
  TEST_ASSERT_EQUAL_UINT(1, chip_remove_count);
  TEST_ASSERT_FALSE(hcd_port_connect_status(0));
}

// The end of the driver's bus reset after an unplug may latch CONDETIRQ on the empty port too
void test_unplug_is_reported_once_and_the_next_device_attaches(void) {
  device_unplugged();
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_remove_count);
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq);
  TEST_ASSERT_FALSE(hcd_port_connect_status(0));

  chip_attach_full_speed();
  TEST_ASSERT_TRUE(hcd_port_connect_status(0));
  TEST_ASSERT_EQUAL_UINT(1, chip_remove_count);
}

static void unplugged_after_the_frame(void) {
  if (hcd_frame_number(0) > 0) {
    device_unplugged();
  }
}

static void frame_then_unplug(void) {
  chip_complete_hook = NULL;
  chip.hirq |= HIRQ_FRAME_IRQ;
  chip_launch_hook = unplugged_after_the_frame;
}

// The frame restarts the NAKed endpoint, and the unplug comes during that transaction
void test_unplug_after_a_frame_in_the_handler_is_reported(void) {
  queue_until_naked();
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, packet, sizeof(packet)));
  chip_complete_hook = frame_then_unplug;
  hcd_int_handler(0, true);
  assert_complete(0, 0x02, sizeof(packet));
  TEST_ASSERT_EQUAL_UINT32(1, hcd_frame_number(0));
  TEST_ASSERT_EQUAL_UINT(1, chip_remove_count);
}

void test_transfer_restarted_by_the_first_interrupt_completes(void) {
  queue_until_naked();
  chip_script(packet, sizeof(packet), 0);
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true);
  assert_complete(0, 0x81, sizeof(packet));
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq);
}

void test_unplug_after_a_frame_as_the_first_interrupt_is_reported(void) {
  queue_until_naked();
  chip_launch_hook = device_unplugged;
  chip.hirq |= HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_remove_count);
}

// The handler takes longer than a frame: it must neither stay for the frames nor leave a transaction unserved
void test_frame_at_every_access_does_not_hold_the_handler(void) {
  queue_until_naked();
  chip.frame_always = true;
  two_transfers(NULL);
  assert_complete(1, 0x03, sizeof(packet));
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq & (uint8_t) ~HIRQ_FRAME_IRQ);
  TEST_ASSERT_FALSE(_hcd_data.xact_busy);
  TEST_ASSERT_GREATER_THAN_UINT32(1, hcd_frame_number(0));

  const unsigned launched = chip.launched;
  hcd_int_handler(0, true); // the next call asks the NAKed endpoint again, once
  TEST_ASSERT_EQUAL_UINT(launched + 1, chip.launched);
}

// handle_connect_irq() knows the CONDET of a port reset by BUSEVENT, which must outlast a frame
void test_frame_leaves_busevent_pending(void) {
  chip.hirq |= HIRQ_BUSEVENT_IRQ | HIRQ_FRAME_IRQ;
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_HEX8(HIRQ_BUSEVENT_IRQ, chip.hirq);
}

void test_transfer_keeps_busevent_until_its_condet(void) {
  chip.hirq |= HIRQ_BUSEVENT_IRQ;
  two_transfers(NULL);
  TEST_ASSERT_EQUAL_HEX8(HIRQ_BUSEVENT_IRQ, chip.hirq);

  chip.hirq |= HIRQ_CONDET_IRQ;
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq);
  TEST_ASSERT_EQUAL_UINT(1, chip_attach_count); // that of setUp()

  chip_attach_full_speed(); // not of a reset: no BUSEVENT left to hide it
  TEST_ASSERT_EQUAL_UINT(2, chip_attach_count);
}

static void assert_reset_kept_the_device(void) {
  assert_complete(1, 0x03, sizeof(packet));
  TEST_ASSERT_EQUAL_UINT(1, chip_attach_count); // that of setUp()
  TEST_ASSERT_EQUAL_UINT(0, chip_remove_count);
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq);
}

void test_reset_that_ends_before_the_transfer_is_acknowledged_is_no_attach(void) {
  chip_hirq_read_hook = reset_ends_after_hxfrdn_is_read;
  two_transfers(NULL);
  assert_reset_kept_the_device();
}

// CONDETIRQ takes 25 us of J or K after the reset (Programming Guide p22), BUSEVENTIRQ comes at its end
void test_condet_after_the_transfer_that_saw_busevent_is_no_attach(void) {
  chip.hirq |= HIRQ_BUSEVENT_IRQ;
  two_transfers(condet_of_a_reset);
  assert_reset_kept_the_device();
}

static void port_reset(uint32_t condet_lag_ns) {
  chip.condet_lag_ns = condet_lag_ns;
  hcd_port_reset(0);
  hcd_port_reset_end(0);
}

static void assert_next_attach_is_reported(void) {
  TEST_ASSERT_TRUE(hcd_port_connect_status(0)); // no unplug seen
  TEST_ASSERT_EQUAL_UINT(1, chip_attach_count); // that of setUp()
  chip_attach_full_speed();
  TEST_ASSERT_EQUAL_UINT(2, chip_attach_count);
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq);
}

void test_attach_after_the_device_left_during_a_reset_is_reported(void) {
  chip.jk = 0;
  port_reset(CHIP_NEVER);
  assert_next_attach_is_reported();
}

// The device outlives a reset without CONDET, then is replaced before the handler runs: J, never SE0
void test_replug_after_a_reset_without_condet_is_reported(void) {
  port_reset(CHIP_NEVER);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x02, packet, sizeof(packet)));
  hcd_int_handler(0, true);
  assert_complete(0, 0x02, sizeof(packet));
  assert_next_attach_is_reported();
}

void test_attach_after_a_reset_the_chip_ended_is_reported(void) {
  chip.condet_lag_ns = CHIP_NEVER;
  hcd_port_reset(0);
  chip_end_bus_reset();
  hcd_port_reset_end(0);
  assert_next_attach_is_reported();
}

static bool handler_in_isr;

static void handler_runs_if_int_is_active(void) {
  chip_update();
  if ((chip.hirq & _hcd_data.hien) && _handler_mutex->count > 0 && _spi_mutex->count > 0) {
    chip_mutex_unlock_hook = NULL;
    hcd_int_handler(0, handler_in_isr);
    chip_mutex_unlock_hook = handler_runs_if_int_is_active;
  }
}

static void condet_while_the_reset_ends(uint32_t condet_lag_ns, bool in_isr) {
  handler_in_isr = in_isr;
  chip_mutex_unlock_hook = handler_runs_if_int_is_active;
  port_reset(condet_lag_ns);
  chip.now_ns += condet_lag_ns; // a driver that does not wait gets its CONDET now
  handler_runs_if_int_is_active();
  chip_mutex_unlock_hook = NULL;
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq);
  TEST_ASSERT_EQUAL_UINT(0, chip_remove_count);
  assert_next_attach_is_reported();
}

// 4.1 us is the longest measured on revision 0x13, 25 us what the Programming Guide p22 asks for
void test_condet_4us_after_busevent_is_no_attach_in_isr(void) {
  condet_while_the_reset_ends(4100, true);
}

void test_condet_4us_after_busevent_is_no_attach_in_task(void) {
  condet_while_the_reset_ends(4100, false);
}

void test_condet_25us_after_busevent_is_no_attach_in_isr(void) {
  condet_while_the_reset_ends(25000, true);
}

void test_condet_25us_after_busevent_is_no_attach_in_task(void) {
  condet_while_the_reset_ends(25000, false);
}

void test_condet_latched_before_a_late_handler_keeps_its_busevent(void) {
  port_reset(4100);
  chip.now_ns += 4100;
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(0, chip_remove_count);
  assert_next_attach_is_reported();
}
