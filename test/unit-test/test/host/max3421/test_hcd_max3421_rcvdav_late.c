/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 IN transfers whose HXFRDNIRQ is seen before RCVDAVIRQ: the received packet must be read before the next launch,
// and a CONDETIRQ latched meanwhile must still be handled.

#include "unity.h"
#include "test_watchdog.h"
#include "max3421_chip.inc"

static uint8_t pattern[128];
static uint8_t buf[2][192];

// RCVDAVIRQ with HXFRDNIRQ, a little after it, and at the end of a full-speed and of a low-speed ACK
static const uint32_t lags_ns[] = {0, 1000, 1500, 2300, 17700};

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

static void start(void) {
  memset(buf, 0, sizeof(buf));
  chip_init();
  open_bulk_in(1, 0x81);
  open_bulk_in(1, 0x82);
}

void test_short_packet_completes_its_own_transfer(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(lags_ns); i++) {
    start();
    chip_script("016:", 4, lags_ns[i]);
    chip_script("Q7#DEF-VWXYZ", 12, lags_ns[i]);

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_complete(0, 0x81, 4);
    TEST_ASSERT_EQUAL_MEMORY("016:", buf[0], 4);
    TEST_ASSERT_EQUAL_UINT(1, chip.launched);

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[1], 64));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(2, chip_complete_count);
    assert_complete(1, 0x81, 12);
    TEST_ASSERT_EQUAL_MEMORY("Q7#DEF-VWXYZ", buf[1], 12);
    TEST_ASSERT_EQUAL_UINT(0, chip.launched_over_page);
  }
}

void test_full_packet_is_read_before_the_next_launch(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(lags_ns); i++) {
    start();
    chip_script(pattern, 64, lags_ns[i]);
    chip_script(pattern + 64, 12, lags_ns[i]);

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 128));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(0, chip.launched_over_page);
    TEST_ASSERT_EQUAL_UINT(2, chip.launched);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_complete(0, 0x81, 76);
    TEST_ASSERT_EQUAL_MEMORY(pattern, buf[0], 76);
  }
}

void test_zero_length_packet_ends_the_transfer(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(lags_ns); i++) {
    start();
    chip_script(pattern, 64, lags_ns[i]);
    chip_script(NULL, 0, lags_ns[i]);

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 128));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(0, chip.launched_over_page);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_complete(0, 0x81, 64);
    TEST_ASSERT_EQUAL_UINT(0, chip.over_read);
  }
}

static void check_dropped_packet_stays_off_the_next_endpoint(bool close) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(lags_ns); i++) {
    start();
    chip_script("dropped", 7, lags_ns[i]);
    chip_script("kept", 4, lags_ns[i]);

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x82, buf[1], 64));
    TEST_ASSERT_TRUE(close ? hcd_edpt_close(0, 1, 0x81) : hcd_edpt_abort_xfer(0, 1, 0x81));
    hcd_int_handler(0, true);
    TEST_ASSERT_EQUAL_UINT(0, chip.launched_over_page);
    TEST_ASSERT_EQUAL_UINT(1, chip_complete_count);
    assert_complete(0, 0x82, 4);
    TEST_ASSERT_EQUAL_MEMORY("kept", buf[1], 4);
    TEST_ASSERT_EACH_EQUAL_HEX8(0, buf[0], sizeof(buf[0]));
  }
}

void test_aborted_packet_stays_off_the_next_endpoint(void) {
  check_dropped_packet_stays_off_the_next_endpoint(false);
}

void test_closed_packet_stays_off_the_next_endpoint(void) {
  check_dropped_packet_stays_off_the_next_endpoint(true);
}

// A NAK has no data to wait for: HIRQ, HRSL, HXFRDN acknowledge, HIRQ
void test_nak_adds_no_spi_traffic(void) {
  start();
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  const uint32_t start_ns = chip.now_ns;
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT32(4 * 2 * CHIP_NS_PER_BYTE, chip.now_ns - start_ns);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

void test_missing_rcvdav_does_not_hang_the_handler(void) {
  start();
  chip_script("lost", 4, CHIP_NEVER);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
}

// An aborted IN of a connected device, whose handler is in the late RCVDAV poll from 2 us on
static void start_aborted_in(void) {
  memset(buf, 0, sizeof(buf));
  chip_init();
  chip_connect();
  open_bulk_in(1, 0x81);
  chip_script("dropped", 7, 17700);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf[0], 64));
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
}

static void assert_port_events(unsigned attach, unsigned remove) {
  TEST_ASSERT_EQUAL_UINT(attach, chip_attach_count);
  TEST_ASSERT_EQUAL_UINT(remove, chip_remove_count);
  TEST_ASSERT_EQUAL_HEX8(0, chip.hirq & HIRQ_CONDET_IRQ);
}

void test_disconnect_in_the_rcvdav_poll_is_reported_once(void) {
  start_aborted_in();
  chip_bus_change(0, HIRQ_CONDET_IRQ, 5000);
  hcd_int_handler(0, true);
  assert_port_events(0, 1);
  TEST_ASSERT_FALSE(hcd_port_connect_status(0));
  TEST_ASSERT_EQUAL_UINT(0, chip_complete_count);
  hcd_int_handler(0, true);
  assert_port_events(0, 1);
}

// Its own BUSRST must not make the handler report the disconnect again, or loop on it
void test_disconnect_whose_bus_reset_latches_condet_is_reported_once(void) {
  start_aborted_in();
  chip.busrst_condet = true;
  chip_bus_change(0, HIRQ_CONDET_IRQ, 5000);
  hcd_int_handler(0, true);
  assert_port_events(0, 1);

  chip_bus_change(HRSL_JSTATUS, HIRQ_CONDET_IRQ, 0);
  hcd_int_handler(0, true);
  assert_port_events(1, 1);
}

// The end of a port reset latches BUSEVENTIRQ and CONDETIRQ with the device still there
void test_port_reset_end_in_the_rcvdav_poll_is_not_an_attach(void) {
  start_aborted_in();
  chip_bus_change(HRSL_JSTATUS, HIRQ_CONDET_IRQ | HIRQ_BUSEVENT_IRQ, 5000);
  hcd_int_handler(0, true);
  assert_port_events(0, 0);
  TEST_ASSERT_TRUE(hcd_port_connect_status(0));
}

// Reconnected between the disconnect's status read and the handler's exit
void test_reconnect_while_a_disconnect_is_handled_is_reported(void) {
  chip_init();
  chip_connect();
  chip_bus_change(0, HIRQ_CONDET_IRQ, 0);
  chip_update();
  chip_bus_change(HRSL_JSTATUS, HIRQ_CONDET_IRQ, 10 * CHIP_NS_PER_BYTE);
  hcd_int_handler(0, true);
  assert_port_events(1, 1);
  TEST_ASSERT_TRUE(hcd_port_connect_status(0));
}
