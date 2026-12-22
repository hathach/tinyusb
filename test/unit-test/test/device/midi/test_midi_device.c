/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// midid_open() on descriptors whose endpoints lack the class-specific endpoint descriptor: it claims what it parsed,
// without reading past the end or taking the next interface as the missing one.

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("midi_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

#if !CFG_TUD_SPEED_SUPER
#error "test_midi_device covers endpoint companions: set CFG_TUD_SPEED_SUPER=1 in project.yml :defines:"
#endif

enum { EP_OUT = 0x01, EP_IN = 0x81 };

enum {
  AUDIO_EP_LEN = 9, // the audio 1.0 standard endpoint descriptor
  CS_EP_LEN    = 5,
  ITF_LEN      = 9,
};

#define MIDI_HEAD     TUD_MIDI_DESC_HEAD(0, 0, 1), TUD_MIDI_DESC_JACK_DESC(1, 0)
#define AUDIO_EP(_ep, _size) AUDIO_EP_LEN, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_BULK, U16_TO_U8S_LE(_size), 0, 0, 0
#define CS_EP(_jack)  CS_EP_LEN, TUSB_DESC_CS_ENDPOINT, MIDI_CS_ENDPOINT_GENERAL, 1, _jack
#define PAST_END      0xFF // a byte after max_len: a driver that reads it as a bLength claims too much
#define NEXT_ITF      ITF_LEN, TUSB_DESC_INTERFACE, 2, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return NULL; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static unsigned opened_count;

static bool stub_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc, int n) {
  (void) rhport; (void) desc; (void) n;
  opened_count++;
  return true;
}

void setUp(void) {
  ep0_test_init();
  dcd_edpt_open_Stub(stub_edpt_open);
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  opened_count = 0;
}

void tearDown(void) {}

// both endpoints open and the driver claims exactly claimed_len
static void expect_open(tusb_speed_t speed, const uint8_t* desc, uint16_t max_len, uint16_t claimed_len) {
  dcd_event_bus_reset(RHPORT, speed, false);
  tud_task();
  TEST_ASSERT_EQUAL(claimed_len, midid_open(RHPORT, (const tusb_desc_interface_t*) desc, max_len));
  TEST_ASSERT_EQUAL(2, opened_count);
}

void test_open_claims_whole_descriptor(void) {
  static const uint8_t desc[] = { TUD_MIDI_DESCRIPTOR(0, 0, EP_OUT, EP_IN, 64), NEXT_ITF };
  expect_open(TUSB_SPEED_FULL, desc, sizeof(desc), TUD_MIDI_DESC_LEN);
}

void test_open_superspeed_claims_whole_descriptor(void) {
  static const uint8_t desc[] = { TUD_MIDI_SS_DESCRIPTOR(0, 0, EP_OUT, EP_IN, 0), NEXT_ITF };
  expect_open(TUSB_SPEED_SUPER, desc, sizeof(desc), TUD_MIDI_SS_DESC_LEN);
}

void test_open_endpoint_at_tail(void) {
  static const uint8_t desc[] = { MIDI_HEAD, AUDIO_EP(EP_OUT, 64), CS_EP(1), AUDIO_EP(EP_IN, 64), PAST_END };
  expect_open(TUSB_SPEED_FULL, desc, sizeof(desc) - 1, sizeof(desc) - 1);
}

// a class-specific endpoint descriptor longer than what is left is not claimed: usbd's walk stops at that remainder,
// as at any unwalkable tail, and still completes SET_CONFIGURATION
void test_open_cut_cs_endpoint_at_tail(void) {
  static const uint8_t desc[] = { MIDI_HEAD, AUDIO_EP(EP_OUT, 64), CS_EP(1), AUDIO_EP(EP_IN, 64), CS_EP_LEN,
                                  TUSB_DESC_CS_ENDPOINT };
  expect_open(TUSB_SPEED_FULL, desc, sizeof(desc), sizeof(desc) - 2);
}

void test_open_companion_at_tail(void) {
  static const uint8_t desc[] = { MIDI_HEAD, AUDIO_EP(EP_OUT, 1024), TUD_SS_EP_COMP_DESCRIPTOR(0, 0, 0), CS_EP(1),
                                  AUDIO_EP(EP_IN, 1024), TUD_SS_EP_COMP_DESCRIPTOR(0, 0, 0), PAST_END };
  expect_open(TUSB_SPEED_SUPER, desc, sizeof(desc) - 1, sizeof(desc) - 1);
}

void test_open_leaves_following_interface(void) {
  static const uint8_t desc[] = { MIDI_HEAD, AUDIO_EP(EP_OUT, 64), CS_EP(1), AUDIO_EP(EP_IN, 64), NEXT_ITF };
  expect_open(TUSB_SPEED_FULL, desc, sizeof(desc), sizeof(desc) - ITF_LEN);
}

// the endpoint after one without a class-specific descriptor is opened, not skipped as that descriptor
void test_open_endpoint_without_cs_endpoint_keeps_next_endpoint(void) {
  static const uint8_t desc[] = { MIDI_HEAD, AUDIO_EP(EP_OUT, 64), AUDIO_EP(EP_IN, 64), CS_EP(3) };
  expect_open(TUSB_SPEED_FULL, desc, sizeof(desc), sizeof(desc));
}

void test_open_single_direction(void) {
  uint8_t desc[] = { MIDI_HEAD, AUDIO_EP(EP_IN, 64), CS_EP(3), NEXT_ITF };
  tusb_desc_interface_t* desc_midi = (tusb_desc_interface_t*) &desc[2 * ITF_LEN]; // after the audio control interface
  TEST_ASSERT_EQUAL(AUDIO_SUBCLASS_MIDI_STREAMING, desc_midi->bInterfaceSubClass);
  desc_midi->bNumEndpoints = 1;
  dcd_event_bus_reset(RHPORT, TUSB_SPEED_FULL, false);
  tud_task();
  TEST_ASSERT_EQUAL(sizeof(desc) - ITF_LEN, midid_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(1, opened_count);
}
