/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

#include "host/usbh.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("usbh_test_hcd_stubs.c")

enum { DADDR = 1 };

bool hcd_setup_send(uint8_t rhport, uint8_t daddr, const uint8_t setup_packet[8]) {
  (void) rhport;
  (void) daddr;
  (void) setup_packet;
  return true;
}

void setUp(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  tu_memclr(_usbh_devices, sizeof(_usbh_devices));
  _usbh_data.ctrl_abort_daddr  = TUSB_INDEX_INVALID_8; // no EP0 abort recorded
  _usbh_data.enumerating_daddr = DADDR;
  _usbh_controller_id          = 0;
  tu_fifo_clear(&_usbh_pending_ctrl_q);

  usbh_device_t *dev             = get_device(DADDR);
  dev->connected                 = 1;
  dev->addressed                 = 1;
  dev->desc_device.iManufacturer = 1;
  dev->desc_device.iProduct      = 2;
  dev->desc_device.iSerialNumber = 3;
}

void tearDown(void) {
}

// A string longer than the enumeration buffer is read up to the buffer's size
static void assert_read_is_limited(uint8_t state, uint8_t str_len, uint16_t expected_len) {
  static const tusb_control_request_t length_request = {.bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_DESCRIPTOR};
  _usbh_epbuf.ctrl[0] = str_len;
  tuh_xfer_t xfer = {
    .daddr = DADDR, .result = XFER_RESULT_SUCCESS, .setup = &length_request, .buffer = _usbh_epbuf.ctrl,
    .user_data = enum_user_data(state)};
  process_enumeration(&xfer);
  control_xfer_start_next();
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(TUSB_DESC_STRING, tu_le16toh(_usbh_epbuf.request.wValue) >> 8);
  TEST_ASSERT_EQUAL(expected_len, tu_le16toh(_usbh_epbuf.request.wLength));
  _usbh_data.ctrl_xfer_info.stage = CONTROL_STAGE_IDLE;
}

void test_string_reads_stay_in_the_buffer(void) {
  static const uint8_t states[] = {ENUM_GET_STRING_LANGUAGE_ID, ENUM_GET_STRING_MANUFACTURER, ENUM_GET_STRING_PRODUCT,
                                   ENUM_GET_STRING_SERIAL};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(states); i++) {
    assert_read_is_limited(states[i], 255, CFG_TUH_ENUMERATION_BUFSIZE);
    assert_read_is_limited(states[i], 20, 20);
  }
}
