/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 */

// tu_edpt_validate() wMaxPacketSize rules, the same in every build: zero, above the spec maximum (endpoint buffers are
// sized to it) or non-compliant is rejected, except a fullspeed bulk power of 2 below 8 (e.g. USB-MIDI 4). A periodic
// bInterval outside USB 2.0 Table 9-13, or 1..16 at SuperSpeed (USB 3.2 9.6.6), is rejected too, and so is a reserved
// number of additional transactions.

#include "unity.h"

// Files to test
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "common/tusb_private.h"
#include "usbd.h"
TEST_SOURCE_FILE("tusb.c")

// tusb.c links the device stack (and its default MSC class) against these
#include "mock_dcd.h"
#include "mock_msc_device.h"

uint32_t tusb_time_millis_api(void) {
  return 0;
}

uint8_t const* tud_descriptor_device_cb(void) {
  return NULL;
}

uint8_t const* tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return NULL;
}

uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

//--------------------------------------------------------------------+
// Helper
//--------------------------------------------------------------------+
static tusb_desc_endpoint_t desc_ep;

static void set_endpoint(uint8_t ep_addr, uint8_t xfer, uint16_t max_packet_size) {
  desc_ep.bLength                = sizeof(tusb_desc_endpoint_t);
  desc_ep.bDescriptorType        = TUSB_DESC_ENDPOINT;
  desc_ep.bEndpointAddress       = ep_addr;
  desc_ep.bmAttributes.xfer      = xfer;
  desc_ep.wMaxPacketSize         = tu_htole16(max_packet_size);
  desc_ep.bInterval              = 1;
}

void setUp(void) {
  memset(&desc_ep, 0, sizeof(desc_ep));
}

void tearDown(void) {
}

static bool validate(uint8_t xfer, uint16_t max_packet_size, tusb_speed_t speed) {
  set_endpoint(0x81, xfer, max_packet_size);
  return tu_edpt_validate(&desc_ep, speed);
}

// bits 12..11: 11b is reserved where they have a meaning, i.e. highspeed isochronous and interrupt
void test_reserved_additional_transactions_rejected(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_ISOCHRONOUS, 0x1000 | 1024, TUSB_SPEED_HIGH));
  TEST_ASSERT_TRUE(validate(TUSB_XFER_INTERRUPT, 0x0800 | 1024, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_ISOCHRONOUS, 0x1800 | 1024, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 0x1800 | 64, TUSB_SPEED_HIGH));
}

void test_zero_rejected(void) {
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 0, TUSB_SPEED_FULL));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 0, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 0, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_ISOCHRONOUS, 0, TUSB_SPEED_HIGH));
}

void test_control_rejected(void) {
  TEST_ASSERT_FALSE(validate(TUSB_XFER_CONTROL, 64, TUSB_SPEED_FULL));
}

//--------------------------------------------------------------------+
// Bulk fullspeed
//--------------------------------------------------------------------+

void test_bulk_fullspeed_spec_sizes_accepted(void) {
  const uint16_t sizes[] = {8, 16, 32, 64};
  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    TEST_ASSERT_TRUE_MESSAGE(validate(TUSB_XFER_BULK, sizes[i], TUSB_SPEED_FULL), "spec fullspeed bulk size rejected");
    TEST_ASSERT_EQUAL_UINT16(sizes[i], tu_edpt_packet_size(&desc_ep));
  }
}

// a power of 2 below 8 is non-compliant but accepted, e.g. USB-MIDI bulk 4 (one event packet)
void test_bulk_fullspeed_small_power_of_2_accepted(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_BULK, 1, TUSB_SPEED_FULL));
  TEST_ASSERT_TRUE(validate(TUSB_XFER_BULK, 2, TUSB_SPEED_FULL));
  TEST_ASSERT_TRUE(validate(TUSB_XFER_BULK, 4, TUSB_SPEED_FULL));
}

void test_bulk_fullspeed_noncompliant_rejected(void) {
  const uint16_t sizes[] = {3, 5, 12, 24, 48, 63};
  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    TEST_ASSERT_FALSE_MESSAGE(validate(TUSB_XFER_BULK, sizes[i], TUSB_SPEED_FULL), "fullspeed bulk size accepted");
  }
}

void test_bulk_fullspeed_over_bound_rejected(void) {
  const uint16_t sizes[] = {65, 128, 512};
  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    TEST_ASSERT_FALSE_MESSAGE(validate(TUSB_XFER_BULK, sizes[i], TUSB_SPEED_FULL), "fullspeed bulk over 64 accepted");
  }
}

//--------------------------------------------------------------------+
// Bulk highspeed
//--------------------------------------------------------------------+

void test_bulk_highspeed_512_accepted(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_BULK, 512, TUSB_SPEED_HIGH));
}

void test_bulk_highspeed_noncompliant_rejected(void) {
  const uint16_t sizes[] = {4, 8, 64, 256, 500};
  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    TEST_ASSERT_FALSE_MESSAGE(validate(TUSB_XFER_BULK, sizes[i], TUSB_SPEED_HIGH), "highspeed bulk size accepted");
  }
}

void test_bulk_highspeed_over_bound_rejected(void) {
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 513, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 1024, TUSB_SPEED_HIGH));
}

//--------------------------------------------------------------------+
// Interrupt and isochronous
//--------------------------------------------------------------------+

void test_interrupt_bounded(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_INTERRUPT, 64, TUSB_SPEED_FULL));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 65, TUSB_SPEED_FULL));

  TEST_ASSERT_TRUE(validate(TUSB_XFER_INTERRUPT, 1024, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 1025, TUSB_SPEED_HIGH));
}

void test_interrupt_lowspeed_over_8_rejected(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_INTERRUPT, 8, TUSB_SPEED_LOW));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 9, TUSB_SPEED_LOW));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 64, TUSB_SPEED_LOW));
}

void test_isochronous_bounded(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_ISOCHRONOUS, 1023, TUSB_SPEED_FULL));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_ISOCHRONOUS, 1024, TUSB_SPEED_FULL));

  TEST_ASSERT_TRUE(validate(TUSB_XFER_ISOCHRONOUS, 1024, TUSB_SPEED_HIGH));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_ISOCHRONOUS, 1025, TUSB_SPEED_HIGH));
}

// highspeed high-bandwidth: bits 12..11 are additional transactions, the bound applies to bits 10..0
void test_high_bandwidth_bits_not_counted(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_INTERRUPT, (uint16_t) ((2u << 11) | 1024u), TUSB_SPEED_HIGH));
  TEST_ASSERT_TRUE(validate(TUSB_XFER_ISOCHRONOUS, (uint16_t) ((2u << 11) | 1024u), TUSB_SPEED_HIGH));
}

//--------------------------------------------------------------------+
// SuperSpeed
//--------------------------------------------------------------------+

// SuperSpeed bulk must be exactly 1024: a smaller size is non-compliant and rejected
void test_bulk_superspeed_bounded(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_BULK, 1024, TUSB_SPEED_SUPER));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 512, TUSB_SPEED_SUPER));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 1025, TUSB_SPEED_SUPER));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_BULK, 1024, TUSB_SPEED_HIGH));
}

void test_interrupt_isochronous_superspeed_bounded(void) {
  TEST_ASSERT_TRUE(validate(TUSB_XFER_INTERRUPT, 1024, TUSB_SPEED_SUPER));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_INTERRUPT, 1025, TUSB_SPEED_SUPER));
  TEST_ASSERT_TRUE(validate(TUSB_XFER_ISOCHRONOUS, 1024, TUSB_SPEED_SUPER));
  TEST_ASSERT_FALSE(validate(TUSB_XFER_ISOCHRONOUS, 1025, TUSB_SPEED_SUPER));
}

//--------------------------------------------------------------------+
// bInterval
//--------------------------------------------------------------------+

// a zero fullspeed interrupt interval reached a modulo by zero in dwc2's periodic_xfer_countdown()
void test_periodic_interval(void) {
  const struct {
    tusb_speed_t speed;
    uint8_t      xfer, binterval;
    bool         ok;
  } cases[] = {
      {TUSB_SPEED_FULL, TUSB_XFER_INTERRUPT, 0, false},     {TUSB_SPEED_FULL, TUSB_XFER_INTERRUPT, 1, true},
      {TUSB_SPEED_FULL, TUSB_XFER_INTERRUPT, 255, true},    {TUSB_SPEED_HIGH, TUSB_XFER_INTERRUPT, 0, false},
      {TUSB_SPEED_HIGH, TUSB_XFER_INTERRUPT, 1, true},      {TUSB_SPEED_HIGH, TUSB_XFER_INTERRUPT, 16, true},
      {TUSB_SPEED_HIGH, TUSB_XFER_INTERRUPT, 17, false},    {TUSB_SPEED_FULL, TUSB_XFER_ISOCHRONOUS, 0, false},
      {TUSB_SPEED_FULL, TUSB_XFER_ISOCHRONOUS, 1, true},    {TUSB_SPEED_FULL, TUSB_XFER_ISOCHRONOUS, 17, false},
      {TUSB_SPEED_HIGH, TUSB_XFER_ISOCHRONOUS, 0, false},   {TUSB_SPEED_HIGH, TUSB_XFER_ISOCHRONOUS, 16, true},
      {TUSB_SPEED_HIGH, TUSB_XFER_ISOCHRONOUS, 255, false}, {TUSB_SPEED_LOW, TUSB_XFER_ISOCHRONOUS, 1, false},
      {TUSB_SPEED_LOW, TUSB_XFER_ISOCHRONOUS, 4, false},    {TUSB_SPEED_LOW, TUSB_XFER_INTERRUPT, 0, false},
      {TUSB_SPEED_LOW, TUSB_XFER_INTERRUPT, 1, true},       {TUSB_SPEED_LOW, TUSB_XFER_INTERRUPT, 255, true},
      {TUSB_SPEED_SUPER, TUSB_XFER_INTERRUPT, 0, false},    {TUSB_SPEED_SUPER, TUSB_XFER_INTERRUPT, 1, true},
      {TUSB_SPEED_SUPER, TUSB_XFER_INTERRUPT, 16, true},    {TUSB_SPEED_SUPER, TUSB_XFER_INTERRUPT, 17, false},
      {TUSB_SPEED_SUPER, TUSB_XFER_INTERRUPT, 255, false},  {TUSB_SPEED_SUPER, TUSB_XFER_ISOCHRONOUS, 0, false},
      {TUSB_SPEED_SUPER, TUSB_XFER_ISOCHRONOUS, 1, true},   {TUSB_SPEED_SUPER, TUSB_XFER_ISOCHRONOUS, 16, true},
      {TUSB_SPEED_SUPER, TUSB_XFER_ISOCHRONOUS, 17, false}, {TUSB_SPEED_SUPER, TUSB_XFER_ISOCHRONOUS, 255, false},
      {TUSB_SPEED_FULL, TUSB_XFER_BULK, 0, true},
  };
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    set_endpoint(0x81, cases[i].xfer, cases[i].speed == TUSB_SPEED_LOW ? 8 : 64);
    desc_ep.bInterval = cases[i].binterval;
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].ok, tu_edpt_validate(&desc_ep, cases[i].speed), "bInterval verdict");
  }
}
