/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// usbd_edpt_ss_burst_packets(), and the vendor class's alternate settings, on a SuperSpeed DCD that bursts and closes
// endpoints, like the CH569's

#include "unity.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("vendor_device.c")

#include "mock_dcd.h"
#define SS_BURST_TEST_FIXTURE
#include "ss_burst_test.h"

#if !CFG_TUD_SPEED_SUPER || TUP_DCD_SS_BULK_BURST_PACKETS <= 1
#error "test_ss_burst needs a bursting SuperSpeed build"
#endif

// configuration of one interface with one endpoint, the companion last
enum { EP_POS = TUD_CONFIG_DESC_LEN + ITF_LEN, COMP_POS = EP_POS + EP_LEN, ONE_EP_LEN = COMP_POS + COMP_LEN };
static uint8_t one_ep[ONE_EP_LEN];

void setUp(void) {
  const uint8_t desc[] = {
    CONFIG(ITF_LEN + SS_EP_LEN), VENDOR_ITF(0, 1), SS_EP(EP_IN, TUSB_XFER_BULK, 1024, 3)
  };
  memcpy(one_ep, desc, sizeof(desc));
  ss_burst_test_init(TUSB_SPEED_SUPER);
}

void tearDown(void) {}

static uint8_t burst_at(const uint8_t* desc) {
  return usbd_edpt_ss_burst_packets((const tusb_desc_endpoint_t*) desc);
}

static void configure_one_ep(void) {
  set_config(one_ep, true);
  TEST_ASSERT_EQUAL(4, burst_at(one_ep + EP_POS));
}

//--------------------------------------------------------------------+
// Companion lookup
//--------------------------------------------------------------------+
static void check_one_ep(uint8_t packets) {
  set_config(one_ep, true);
  TEST_ASSERT_EQUAL(1, opened_count);
  TEST_ASSERT_EQUAL(packets, opened[0].burst);
}

void test_burst_range(void) {
  static const uint8_t max_burst[] = {0, 3, 15, 16, 255};
  static const uint8_t packets[] = {1, 4, 16, 1, 1};
  for (size_t i = 0; i < TU_ARRAY_SIZE(max_burst); i++) {
    one_ep[COMP_POS + 2] = max_burst[i];
    check_one_ep(packets[i]);
  }
}

void test_companion_of_another_type_or_length(void) {
  one_ep[COMP_POS + 1] = TUSB_DESC_CS_ENDPOINT;
  check_one_ep(1);
  one_ep[COMP_POS + 1] = TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION;
  one_ep[COMP_POS] = COMP_LEN - 1;
  one_ep[2]--;
  check_one_ep(1);
}

void test_overlong_companion(void) {
  const uint8_t desc[] = {
    CONFIG(ITF_LEN + SS_EP_LEN + 1), VENDOR_ITF(0, 1),
    EP_LEN, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(1024), 0,
    COMP_LEN + 1, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, 3, 0, 0, 0, 0
  };
  set_config(desc, true);
  TEST_ASSERT_EQUAL(1, opened[0].burst);
}

// the bytes cut off by wTotalLength are still there: reading past the end finds a valid companion
void test_companion_past_the_end_of_the_configuration(void) {
  for (uint8_t cut = 1; cut <= COMP_LEN; cut++) {
    one_ep[2] = ONE_EP_LEN - cut;
    check_one_ep(1);
  }
}

void test_companion_must_follow_directly(void) {
  const uint8_t desc[] = {
    CONFIG(ITF_LEN + SS_EP_LEN + 3), VENDOR_ITF(0, 1),
    EP_LEN, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(1024), 0,
    3, TUSB_DESC_CS_ENDPOINT, 0,
    COMP(3)
  };
  set_config(desc, true);
  TEST_ASSERT_EQUAL(1, opened[0].burst);
}

// USB 3.2 Table 9-25: only an endpoint with 1024-byte packets may burst
void test_packet_size_below_1024(void) {
  one_ep[EP_POS + 3] = TUSB_XFER_INTERRUPT;
  check_one_ep(4);
  one_ep[EP_POS + 4] = tu_u16_low(301);
  one_ep[EP_POS + 5] = tu_u16_high(301);
  check_one_ep(1);
}

void test_endpoint_outside_the_configuration(void) {
  uint8_t copy[SS_EP_LEN];
  configure_one_ep();
  memcpy(copy, one_ep + EP_POS, sizeof(copy));
  TEST_ASSERT_EQUAL(1, burst_at(copy));
  TEST_ASSERT_EQUAL(1, burst_at((const uint8_t*) (uintptr_t) 1)); // compared, never read
}

void test_pointer_into_a_descriptor(void) {
  static const uint8_t desc[] = {
    CONFIG(ITF_LEN + 2 + SS_EP_LEN), VENDOR_ITF(0, 0),
    2 + SS_EP_LEN, TUSB_DESC_CS_INTERFACE, SS_EP(EP_IN, TUSB_XFER_BULK, 1024, 3)
  };
  set_config(desc, true);
  TEST_ASSERT_EQUAL(1, burst_at(desc + sizeof(desc) - SS_EP_LEN));
  TEST_ASSERT_EQUAL(1, burst_at(desc + sizeof(desc))); // the end is no endpoint either
}

void test_high_speed_link(void) {
  connect(TUSB_SPEED_HIGH);
  one_ep[EP_POS + 3] = TUSB_XFER_INTERRUPT; // may have 1024-byte packets at high speed too
  check_one_ep(1);
}

void test_no_burst_once_the_configuration_ended(void) {
  static const tusb_control_request_t set_config_1 = { .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1 };

  configure_one_ep();
  host_set_config(0);
  TEST_ASSERT_EQUAL(1, burst_at(one_ep + EP_POS));

  configure_one_ep();
  connect(TUSB_SPEED_SUPER);
  TEST_ASSERT_EQUAL(1, burst_at(one_ep + EP_POS));

  // no driver takes the second interface: the configuration fails after the first one's endpoint is opened
  const uint8_t refused[] = {
    CONFIG(2 * ITF_LEN + SS_EP_LEN), VENDOR_ITF(0, 1), SS_EP(EP_IN, TUSB_XFER_BULK, 1024, 3),
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_HUB, 0, 0, 0
  };
  active_config = refused;
  opened_count = 0;
  host_setup_stalled(&set_config_1);
  TEST_ASSERT_EQUAL(1, opened_count);
  TEST_ASSERT_EQUAL(4, opened[0].burst);
  TEST_ASSERT_EQUAL(1, burst_at(refused + EP_POS));
}

//--------------------------------------------------------------------+
// Alternate settings
//--------------------------------------------------------------------+
void test_alternates_with_different_bursts_are_refused(void) {
  check_alts_with_different_bursts(1024, false);
}

void test_bursts_are_compared_before_the_dcd_caps_them(void) {
  check_vendor_alt(EP_OUT, TUSB_XFER_BULK, 1024, 7, 15, false);
}

void test_alternates_with_the_same_burst(void) {
  check_vendor_alt(EP_OUT, TUSB_XFER_BULK, 1024, 3, 3, true);
  TEST_ASSERT_EQUAL(4, opened[0].burst);
  check_vendor_alt(EP_IN, TUSB_XFER_INTERRUPT, 1024, 1, 1, true);
  TEST_ASSERT_EQUAL(2, opened[0].burst);
}

// a USB2 link ignores companions, on a bursting DCD too. Interrupt: 1024-byte packets are valid at high speed
void test_alternates_on_a_high_speed_link(void) {
  connect(TUSB_SPEED_HIGH);
  check_alts_with_different_bursts(512, true);
}

static void set_interface(uint8_t alt) {
  const tusb_control_request_t req = { .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = alt };
  host_no_data(&req);
  TEST_ASSERT_EQUAL(alt, tud_vendor_alt());
}

static void check_opened(unsigned idx, uint8_t ep_addr, uint8_t packets) {
  TEST_ASSERT_LESS_THAN(opened_count, idx);
  TEST_ASSERT_EQUAL_HEX8(ep_addr, opened[idx].ep_addr);
  TEST_ASSERT_EQUAL(packets, opened[idx].burst);
}

// an endpoint only a later alternate setting has is opened with its own burst, before the host selects that setting
void test_endpoint_of_an_unselected_alternate(void) {
  static const uint8_t desc[] = {
    CONFIG(2 * (ITF_LEN + 2 * SS_EP_LEN)),
    VENDOR_ITF(0, 2), SS_EP(EP_OUT, TUSB_XFER_BULK, 1024, 3), SS_EP(0x81, TUSB_XFER_BULK, 1024, 1),
    VENDOR_ITF(1, 2), SS_EP(EP_OUT, TUSB_XFER_BULK, 1024, 3), SS_EP(0x82, TUSB_XFER_BULK, 1024, 2),
  };
  set_config(desc, true);
  TEST_ASSERT_EQUAL(3, opened_count);
  check_opened(0, EP_OUT, 4);
  check_opened(1, 0x81, 2);
  check_opened(2, 0x82, 3);

  set_interface(1);
  set_interface(0);
  TEST_ASSERT_EQUAL(3, opened_count);
  TEST_ASSERT_EQUAL(1, config_cb_count);
}

// an isochronous endpoint is opened again on selection: each alternate setting has its own burst
void test_isochronous_alternates_may_have_different_bursts(void) {
  static const uint8_t desc[] = {
    CONFIG(3 * ITF_LEN + 2 * SS_EP_LEN),
    VENDOR_ITF(0, 0),
    VENDOR_ITF(1, 1), SS_EP(EP_IN, TUSB_XFER_ISOCHRONOUS, 1024, 0),
    VENDOR_ITF(2, 1), SS_EP(EP_IN, TUSB_XFER_ISOCHRONOUS, 1024, 2),
  };
  set_config(desc, true);
  opened_count = 0;
  set_interface(2);
  set_interface(1);
  TEST_ASSERT_EQUAL(2, opened_count);
  check_opened(0, EP_IN, 3);
  check_opened(1, EP_IN, 1);
  TEST_ASSERT_EQUAL(1, config_cb_count);
}
