/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// hidd_open(): Interrupt IN is required, OUT is optional, and a refused interface opens nothing

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("hid_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

enum { EP_OUT = 0x01, EP_IN = 0x81, EP_IN2 = 0x82 };

#define HID_ITF(_eps)     ITF_DESC(0, 0, _eps, TUSB_CLASS_HID, 0, 0)
#define HID_DESC          9, HID_DESC_TYPE_HID, U16_TO_U8S_LE(0x0111), 0, 1, HID_DESC_TYPE_REPORT, U16_TO_U8S_LE(63)

EDPT_OPEN_TEST_CALLBACKS
const uint8_t* tud_hid_descriptor_report_cb(uint8_t instance) { (void) instance; return NULL; }
uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t* buffer,
                               uint16_t reqlen) {
  (void) instance; (void) report_id; (void) report_type; (void) buffer; (void) reqlen;
  return 0;
}
void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const* buffer,
                           uint16_t bufsize) {
  (void) instance; (void) report_id; (void) report_type; (void) buffer; (void) bufsize;
}

void setUp(void) {
  edpt_open_test_init(hidd_open);
}

void tearDown(void) {}

void test_open_in_only(void) {
  const uint8_t desc[] = { TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, 63, EP_IN, 64, 10) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_IN);
  TEST_ASSERT_EQUAL_HEX8(0, last_xfer.ep); // nothing to receive
}

void test_open_out_then_in(void) {
  const uint8_t desc[] = { TUD_HID_INOUT_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, 63, EP_OUT, EP_IN, 64, 10) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_OUT, EP_IN);
  EXPECT_LAST_XFER(EP_OUT, CFG_TUD_HID_EP_BUFSIZE);
}

void test_open_in_listed_first(void) {
  const uint8_t desc[] = { HID_ITF(2), HID_DESC, INTERRUPT_EP(EP_IN, 64), INTERRUPT_EP(EP_OUT, 64) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_OUT, EP_IN);
}

void test_open_takes_descriptors_that_extend_an_endpoint(void) {
  const uint8_t desc[] = {
    HID_ITF(2), HID_DESC, INTERRUPT_EP(EP_IN, 64), CS_EP_DESC, INTERRUPT_EP(EP_OUT, 64), CS_EP_DESC
  };
  expect_open(desc, sizeof(desc));
}

void test_open_superspeed(void) {
  const uint8_t desc_in[] = { TUD_HID_SS_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, 63, EP_IN, 64, 10) };
  const uint8_t desc_inout[] = { TUD_HID_INOUT_SS_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, 63, EP_OUT, EP_IN, 64, 10) };
  edpt_open_test_reset(TUSB_SPEED_SUPER);
  expect_open(desc_in, sizeof(desc_in));
  edpt_open_test_reset(TUSB_SPEED_SUPER);
  expect_open(desc_inout, sizeof(desc_inout));
  EXPECT_OPENED(EP_OUT, EP_IN);
}

void test_refuse_without_interrupt_in(void) {
  const uint8_t desc_none[] = { HID_ITF(0), HID_DESC };
  const uint8_t desc_out[] = { HID_ITF(1), HID_DESC, INTERRUPT_EP(EP_OUT, 64) };
  expect_refused(desc_none, sizeof(desc_none));
  expect_refused(desc_out, sizeof(desc_out));
}

void test_refuse_more_than_one_pair(void) {
  const uint8_t desc[] = {
    HID_ITF(3), HID_DESC, INTERRUPT_EP(EP_OUT, 64), INTERRUPT_EP(EP_IN, 64), INTERRUPT_EP(EP_IN2, 64)
  };
  expect_refused(desc, sizeof(desc));
}

void test_refuse_bad_second_endpoint(void) {
  const uint8_t same_dir[] = { HID_ITF(2), HID_DESC, INTERRUPT_EP(EP_IN, 64), INTERRUPT_EP(EP_IN2, 64) };
  const uint8_t bulk[] = { HID_ITF(2), HID_DESC, INTERRUPT_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  const uint8_t good[] = { HID_ITF(2), HID_DESC, INTERRUPT_EP(EP_IN, 64), INTERRUPT_EP(EP_OUT, 64) };
  expect_refused(same_dir, sizeof(same_dir));
  expect_refused(bulk, sizeof(bulk));
  expect_refused(good, sizeof(good) - 1);
}

void test_refuse_truncated_hid_descriptor(void) {
  const uint8_t desc[] = { HID_ITF(1), HID_DESC };
  const uint8_t too_short[] = { HID_ITF(1), 2, HID_DESC_TYPE_HID, INTERRUPT_EP(EP_IN, 64) };
  expect_refused(desc, sizeof(desc) - 1);
  expect_refused(too_short, sizeof(too_short));
}

// at high speed an OUT packet may be larger than the buffer
void test_refuse_out_packet_over_the_buffer(void) {
  const uint8_t desc[] = { HID_ITF(2), HID_DESC, INTERRUPT_EP(EP_IN, 64), INTERRUPT_EP(EP_OUT, 512) };
  edpt_open_test_reset(TUSB_SPEED_HIGH);
  expect_refused(desc, sizeof(desc));
}
