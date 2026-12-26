/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// midi2d_open() with two instances: each interface gets its own slot, and only its own endpoints

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("midi2_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

TU_VERIFY_STATIC(CFG_TUD_MIDI2 == 2, "two interfaces, each needs its own slot");

enum { ITF_LEN = 9, EP_LEN = 7, CS_EP_LEN = 5 };

#define ITF(_num, _alt, _eps, _class, _subclass) \
  ITF_LEN, TUSB_DESC_INTERFACE, _num, _alt, _eps, _class, _subclass, 0, 0
#define MIDI_ITF(_num, _alt, _eps)  ITF(_num, _alt, _eps, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_MIDI_STREAMING)
#define NEXT_ITF                    ITF(2, 0, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0)
#define NEXT_IAD                    8, TUSB_DESC_INTERFACE_ASSOCIATION, 2, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0
#define BULK_EP(_ep)                EP_LEN, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0
#define INT_EP(_ep)                 EP_LEN, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(64), 1
#define CS_EP                       CS_EP_LEN, TUSB_DESC_CS_ENDPOINT, 1, 1, 1

static const uint8_t* desc_configuration;

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_configuration; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static unsigned opened_count;
static unsigned close_all_count;

static bool stub_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc, int n) {
  (void) rhport; (void) desc; (void) n;
  opened_count++;
  return true;
}

static void stub_edpt_close_all(uint8_t rhport, int n) {
  (void) rhport; (void) n;
  close_all_count++;
}

void setUp(void) {
  ep0_test_init();
  dcd_edpt_open_StopIgnore(); // else a test that opens nothing fails: the ignored call counts as expected
  dcd_edpt_open_Stub(stub_edpt_open);
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  host_bus_reset();
  dcd_edpt_close_all_Stub(stub_edpt_close_all);
  opened_count = 0;
  close_all_count = 0;
}

void tearDown(void) {}

static uint16_t open_desc(const uint8_t* desc, uint16_t len) {
  return midi2d_open(RHPORT, (const tusb_desc_interface_t*) desc, len);
}

// refused before any endpoint is opened
static void expect_refused(const uint8_t* desc, uint16_t len) {
  TEST_ASSERT_EQUAL(0, open_desc(desc, len));
  TEST_ASSERT_EQUAL(0, opened_count);
}

static void expect_two_single_direction(uint8_t ep1, uint8_t ep2) {
  const uint8_t desc1[] = { MIDI_ITF(0, 0, 1), BULK_EP(ep1), CS_EP };
  const uint8_t desc2[] = { MIDI_ITF(1, 0, 1), BULK_EP(ep2), CS_EP };
  TEST_ASSERT_EQUAL(sizeof(desc1), open_desc(desc1, sizeof(desc1)));
  TEST_ASSERT_EQUAL(sizeof(desc2), open_desc(desc2, sizeof(desc2)));
  TEST_ASSERT_TRUE(midi2d_xfer_cb(RHPORT, ep1, XFER_RESULT_SUCCESS, 4));
  TEST_ASSERT_TRUE(midi2d_xfer_cb(RHPORT, ep2, XFER_RESULT_SUCCESS, 4));
}

void test_open_two_out_only_interfaces(void) {
  expect_two_single_direction(0x01, 0x02);
}

void test_open_two_in_only_interfaces(void) {
  expect_two_single_direction(0x81, 0x82);
}

void test_bus_reset_frees_the_slots(void) {
  const uint8_t desc[] = { MIDI_ITF(2, 0, 1), BULK_EP(0x03), CS_EP };
  expect_two_single_direction(0x01, 0x82);
  TEST_ASSERT_EQUAL(0, open_desc(desc, sizeof(desc))); // both are taken
  host_bus_reset();
  expect_two_single_direction(0x81, 0x02);
}

// a declared endpoint that is missing fails the open: the next interface's is not taken for it
void test_open_missing_endpoint_leaves_following_interface(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 2), BULK_EP(0x01), CS_EP, NEXT_ITF, BULK_EP(0x82) };
  expect_refused(desc, sizeof(desc));
}

void test_open_missing_endpoint_leaves_following_association(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 2), BULK_EP(0x01), CS_EP, NEXT_IAD, BULK_EP(0x82) };
  expect_refused(desc, sizeof(desc));
}

void test_open_missing_endpoint_at_the_end(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 2), BULK_EP(0x01), CS_EP };
  expect_refused(desc, sizeof(desc));
}

void test_open_refuses_two_endpoints_of_one_direction(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 2), BULK_EP(0x01), CS_EP, BULK_EP(0x02), CS_EP };
  expect_refused(desc, sizeof(desc));
}

void test_open_refuses_interrupt_at_setting_0(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 2), BULK_EP(0x01), CS_EP, INT_EP(0x81), CS_EP };
  expect_refused(desc, sizeof(desc));
}

void test_open_in_before_out(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 2), BULK_EP(0x81), CS_EP, BULK_EP(0x01), CS_EP };
  TEST_ASSERT_EQUAL(sizeof(desc), open_desc(desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(2, opened_count);
  TEST_ASSERT_TRUE(midi2d_xfer_cb(RHPORT, 0x81, XFER_RESULT_SUCCESS, 4));
  TEST_ASSERT_TRUE(midi2d_xfer_cb(RHPORT, 0x01, XFER_RESULT_SUCCESS, 4));
}

void test_open_claims_own_alternate_setting(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 1), BULK_EP(0x01), CS_EP, MIDI_ITF(0, 1, 1), BULK_EP(0x01), CS_EP, NEXT_ITF };
  TEST_ASSERT_EQUAL(sizeof(desc) - ITF_LEN, open_desc(desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(1, opened_count);
}

// too short to hold the bInterfaceNumber that would make it an alternate setting: not claimed
void test_open_leaves_cut_interface_descriptor(void) {
  const uint8_t desc[] = { MIDI_ITF(0, 0, 1), BULK_EP(0x01), CS_EP, 2, TUSB_DESC_INTERFACE, /* past its end */ 0 };
  TEST_ASSERT_EQUAL(sizeof(desc) - 3, open_desc(desc, sizeof(desc) - 1));
}

#define CONFIG(_itfs, _len)  TUD_CONFIG_DESCRIPTOR(1, _itfs, 0, TUD_CONFIG_DESC_LEN + (_len), 0x00, 100)

// a refused configuration gives back what it opened: once per slot, the next one still finds both slots and endpoints
void test_refused_configuration_frees_the_slots(void) {
  static const tusb_control_request_t req = { .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1 };
  // the first interface opens, the second misses an endpoint
  static const uint8_t desc_cut[] = {
    CONFIG(2, 2 * (ITF_LEN + EP_LEN + CS_EP_LEN)),
    MIDI_ITF(0, 0, 1), BULK_EP(0x01), CS_EP,
    MIDI_ITF(1, 0, 2), BULK_EP(0x02), CS_EP,
  };
  static const uint8_t desc_valid[] = {
    CONFIG(2, 2 * (ITF_LEN + EP_LEN + CS_EP_LEN)),
    MIDI_ITF(0, 0, 1), BULK_EP(0x02), CS_EP,
    MIDI_ITF(1, 0, 1), BULK_EP(0x01), CS_EP,
  };

  desc_configuration = desc_cut;
  for (unsigned i = 1; i <= CFG_TUD_MIDI2; i++) {
    host_setup_stalled(&req);
    TEST_ASSERT_EQUAL(i, close_all_count);
    TEST_ASSERT_FALSE(tud_mounted());
  }

  desc_configuration = desc_valid;
  host_set_config(1);
  TEST_ASSERT_TRUE(tud_mounted());
  TEST_ASSERT_TRUE(midi2d_xfer_cb(RHPORT, 0x02, XFER_RESULT_SUCCESS, 4));
  TEST_ASSERT_TRUE(midi2d_xfer_cb(RHPORT, 0x01, XFER_RESULT_SUCCESS, 4));
}
