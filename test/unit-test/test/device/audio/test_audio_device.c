/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Mete Balci
 * SPDX-License-Identifier: MIT
 */
#define AUDIO_DEVICE_TEST_FIXTURE
#include "audio_device_test.h"

TEST_SOURCE_FILE("audio_device.c")
TEST_SOURCE_FILE("tusb_fifo.c")

void setUp(void) {
  audio_test_setup();
}

void tearDown(void) {
  audio_test_teardown();
}

void test_audio_out_zero_length_packet_rearms_endpoint(void) {
  check_zero_length_packet_rearms_endpoint();
}

void test_audio_out_zero_length_packet_invokes_rx_done(void) {
  check_zero_length_packet_invokes_rx_done();
}

// alternate setting 1 lacks its endpoint: selecting it fails instead of taking the one of setting 2
void test_audio_missing_endpoint_is_not_taken_from_next_setting(void) {
  typedef struct TU_ATTR_PACKED {
    uint8_t               head[offsetof(audio_fixture_t, ep_out)];
    tusb_desc_interface_t as_alt2;
    tusb_desc_endpoint_t  ep_out;
  } missing_ep_fixture_t;

  static missing_ep_fixture_t desc;
  memcpy(desc.head, &descriptor, sizeof(desc.head));
  desc.as_alt2                   = descriptor.as_alt1;
  desc.as_alt2.bAlternateSetting = 2;
  desc.ep_out                    = descriptor.ep_out;

  audiod_reset(0);
  TEST_ASSERT_EQUAL(sizeof(desc), audiod_open(0, (const tusb_desc_interface_t*) &desc, sizeof(desc)));

  tusb_control_request_t request = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = 1, .wIndex = 1};
  out_submitted = 0;
  TEST_ASSERT_FALSE(audiod_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  TEST_ASSERT_EQUAL(0, out_submitted);

  request.wValue = 2;
  TEST_ASSERT_TRUE(audiod_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  TEST_ASSERT_EQUAL(1, out_submitted);
}

// the function ends at the first interface that is not audio streaming, or at an association
void test_audio_open_leaves_next_function(void) {
  typedef struct TU_ATTR_PACKED {
    audio_fixture_t audio;
    uint8_t         next[9];
  } two_functions_t;
  static two_functions_t desc = {
    .next = {9, TUSB_DESC_INTERFACE, 2, 0, 0, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_CONTROL, 0, 0}
  };
  desc.audio = descriptor;

  audiod_reset(0);
  TEST_ASSERT_EQUAL(sizeof(desc.audio), audiod_open(0, (const tusb_desc_interface_t*) &desc, sizeof(desc)));

  desc.next[1] = TUSB_DESC_INTERFACE_ASSOCIATION;
  audiod_reset(0);
  TEST_ASSERT_EQUAL(sizeof(desc.audio), audiod_open(0, (const tusb_desc_interface_t*) &desc, sizeof(desc)));
}
