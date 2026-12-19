/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("vendor_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

enum { EP_OUT = 0x01, EP_IN = 0x81, EP_ALT_IN = 0x82, ALT_LEN = 9 + 2 * (7 + TUD_SS_EP_COMP_DESC_LEN) };

#define BULK_ALT(_alt, _out_burst, _in_ep, _in_burst) \
  9, TUSB_DESC_INTERFACE, 0, _alt, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0, \
  7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(1024), 0, \
  TUD_SS_EP_COMP_DESCRIPTOR(_out_burst, 0, 0), \
  7, TUSB_DESC_ENDPOINT, _in_ep, TUSB_XFER_BULK, U16_TO_U8S_LE(1024), 0, \
  TUD_SS_EP_COMP_DESCRIPTOR(_in_burst, 0, 0)

static const uint8_t config[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 2 * ALT_LEN, 0, 100),
  BULK_ALT(0, 3, EP_IN, 1),
  BULK_ALT(1, 0, EP_ALT_IN, 2)
};
static const uint8_t* active_config;
static uint8_t armed_burst;

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return active_config; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static bool record_xfer(uint8_t rhport, uint8_t ep, uint8_t* buf, uint16_t len, bool in_isr, int n) {
  if (ep == EP_OUT) {
    armed_burst = usbd_edpt_max_burst(ep);
    return true;
  }
  return ep0_test_edpt_xfer(rhport, ep, buf, len, in_isr, n);
}

static void record_stall(uint8_t rhport, uint8_t ep, int n) {
  if (tu_edpt_number(ep) == 0) {
    ep0_test_edpt_stall(rhport, ep, n);
  }
}

void setUp(void) {
  ep0_test_init();
  dcd_edpt_stall_Stub(record_stall);
  dcd_edpt_clear_stall_Ignore();
  dcd_edpt_xfer_Stub(record_xfer);
  active_config = config;
  armed_burst = 0;
  dcd_event_bus_reset(RHPORT, TUSB_SPEED_SUPER, false);
  tud_task();
}

void tearDown(void) {}

static void check_alt_switch(uint8_t request_type, uint16_t value) {
  host_set_config(1);
  TEST_ASSERT_EQUAL_UINT8(4, armed_burst);
  TEST_ASSERT_EQUAL_UINT8(2, usbd_edpt_max_burst(EP_IN));

  tusb_control_request_t set_alt = { .bmRequestType = request_type, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = value };
  armed_burst = 0;
  host_no_data(&set_alt);
  TEST_ASSERT_EQUAL_UINT8(1, armed_burst);
  TEST_ASSERT_EQUAL_UINT8(1, usbd_edpt_max_burst(EP_IN));
  TEST_ASSERT_EQUAL_UINT8(3, usbd_edpt_max_burst(EP_ALT_IN));

  // The next OUT transfer must also use the new limit after the class callback returns.
  armed_burst = 0;
  dcd_event_xfer_complete(RHPORT, EP_OUT, 0, XFER_RESULT_SUCCESS, false);
  tud_task();
  TEST_ASSERT_EQUAL_UINT8(1, armed_burst);
}

void test_vendor_set_interface_ignores_direction_without_data(void) {
  check_alt_switch(0x81, 1);
}

void test_vendor_set_interface_tracks_low_byte_of_alt(void) {
  check_alt_switch(0x01, 0x0101);
}

static void check_set_interface_with_data(uint8_t request_type) {
  host_set_config(1);
  tusb_control_request_t req = {
    .bmRequestType = request_type, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = 1, .wLength = 1
  };
  armed_burst = 0;
  host_setup_stalled(&req);
  TEST_ASSERT_EQUAL_UINT8(0, tud_vendor_alt());
  TEST_ASSERT_EQUAL_UINT8(0, armed_burst);
  TEST_ASSERT_EQUAL_UINT8(4, usbd_edpt_max_burst(EP_OUT));

  // The standard fallback must not accept a malformed request for alternate zero either.
  req.wValue = 0;
  host_setup_stalled(&req);
}

void test_vendor_set_interface_stalls_with_out_data(void) {
  check_set_interface_with_data(0x01);
}

void test_vendor_set_interface_stalls_with_in_data(void) {
  check_set_interface_with_data(0x81);
}

void test_vendor_alt_updates_burst_before_rearming_bulk_out(void) {
  check_alt_switch(0x01, 1);
  tusb_control_request_t set_alt = { .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = 0 };
  armed_burst = 0;
  host_no_data(&set_alt);
  TEST_ASSERT_EQUAL_UINT8(1, armed_burst); // Until accepted, the transfer must fit both alternates.
  TEST_ASSERT_EQUAL_UINT8(4, usbd_edpt_max_burst(EP_OUT));
  TEST_ASSERT_EQUAL_UINT8(1, usbd_edpt_max_burst(EP_ALT_IN));

  armed_burst = 0;
  dcd_event_xfer_complete(RHPORT, EP_OUT, 0, XFER_RESULT_SUCCESS, false);
  tud_task();
  TEST_ASSERT_EQUAL_UINT8(4, armed_burst); // Vendor resubmits the next OUT with the accepted limit.

  set_alt.wValue = 2;
  host_setup_stalled(&set_alt);
  TEST_ASSERT_EQUAL_UINT8(4, usbd_edpt_max_burst(EP_OUT));
  TEST_ASSERT_EQUAL_UINT8(2, usbd_edpt_max_burst(EP_IN));
}

// An endpoint at the end of the configuration may have no (or only part of a) companion.
static void check_single_packet(uint8_t xfer_type, uint16_t mps, uint8_t companion_bytes, uint8_t type, uint8_t burst) {
  const uint8_t desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 9 + 7 + companion_bytes, 0, 100),
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, xfer_type, U16_TO_U8S_LE(mps), 1,
    TUD_SS_EP_COMP_DESC_LEN, type, burst, 0, 0, 0
  };
  active_config = desc;
  host_set_config(1);
  TEST_ASSERT_EQUAL_UINT8(1, usbd_edpt_max_burst(EP_IN));
  host_set_config(0);
  active_config = config;
}

void test_small_packets_and_invalid_companions_limit_burst_to_one(void) {
  const uint8_t comp = TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION;
  check_single_packet(TUSB_XFER_INTERRUPT, 301, TUD_SS_EP_COMP_DESC_LEN, comp, 3);
  check_single_packet(TUSB_XFER_BULK, 1024, 0, comp, 3);
  check_single_packet(TUSB_XFER_BULK, 1024, 3, comp, 3);
  check_single_packet(TUSB_XFER_BULK, 1024, TUD_SS_EP_COMP_DESC_LEN, TUSB_DESC_CS_ENDPOINT, 3);
  check_single_packet(TUSB_XFER_BULK, 1024, TUD_SS_EP_COMP_DESC_LEN, comp, 16);
}

void test_reset_and_high_speed_default_to_one_packet(void) {
  host_set_config(1);
  TEST_ASSERT_EQUAL_UINT8(4, usbd_edpt_max_burst(EP_OUT));
  dcd_event_bus_reset(RHPORT, TUSB_SPEED_HIGH, false);
  tud_task();
  TEST_ASSERT_EQUAL_UINT8(1, usbd_edpt_max_burst(EP_OUT));
  check_single_packet(TUSB_XFER_BULK, 512, 0, 0, 0);
}
