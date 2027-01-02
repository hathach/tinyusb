/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// vendord_open() at SuperSpeed: an endpoint opened once for several alternate settings needs the same burst in each

#include "unity.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("vendor_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

enum { EP_OUT = 0x01, EP_IN = 0x81 };

#define VENDOR_ITF(_alt)          ITF_DESC(0, _alt, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0)
#define EP_DESC(_ep, _xfer, _mps) 7, TUSB_DESC_ENDPOINT, _ep, _xfer, U16_TO_U8S_LE(_mps), 1

EDPT_OPEN_TEST_CALLBACKS

static const tusb_desc_endpoint_t* opened_desc; // the last one

static bool stub_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc_ep, int n) {
  opened_desc = desc_ep;
  return edpt_open_test_open(rhport, desc_ep, n);
}

// selecting an alternate setting stalls its endpoints, which is no answer to a request
static void stub_edpt_stall(uint8_t rhport, uint8_t ep, int n) {
  if (tu_edpt_number(ep) == 0) {
    ep0_test_edpt_stall(rhport, ep, n);
  }
}

void setUp(void) {
  edpt_open_test_init(vendord_open);
  dcd_edpt_open_Stub(stub_edpt_open);
  dcd_edpt_stall_Stub(stub_edpt_stall);
  dcd_edpt_clear_stall_Ignore();
  dcd_edpt_close_Ignore();
  edpt_open_test_reset(TUSB_SPEED_SUPER);
}

void tearDown(void) {}

static uint16_t open_vendor(const uint8_t* desc, uint16_t len, uint16_t max_len) {
  edpt_open_test_reset(tud_speed_get());
  return vendord_open(RHPORT, configure_holding(desc, len), max_len);
}

// alternate setting 1 reuses alternate setting 0's endpoint
static void check_alts(uint8_t ep, uint8_t xfer, uint16_t mps, uint8_t max_burst0, uint8_t max_burst1, bool accepted) {
  const uint8_t desc[] = {
    VENDOR_ITF(0), EP_DESC(ep, xfer, mps), TUD_SS_EP_COMP_DESCRIPTOR(max_burst0, 0, 0),
    VENDOR_ITF(1), EP_DESC(ep, xfer, mps), TUD_SS_EP_COMP_DESCRIPTOR(max_burst1, 0, 0),
  };
  TEST_ASSERT_EQUAL(accepted ? sizeof(desc) : 0, open_vendor(desc, sizeof(desc), sizeof(desc)));
  EXPECT_OPENED(ep);
}

void test_different_bursts(void) {
  check_alts(EP_OUT, TUSB_XFER_BULK, 1024, 3, 0, false);
  check_alts(EP_IN, TUSB_XFER_BULK, 1024, 0, 3, false);
  check_alts(EP_OUT, TUSB_XFER_INTERRUPT, 1024, 0, 1, false);
  check_alts(EP_IN, TUSB_XFER_INTERRUPT, 1024, 1, 0, false);
}

// the descriptors are compared, not the packets the controller sends
void test_different_bursts_above_the_controller(void) {
  TU_VERIFY_STATIC(TUP_DCD_SS_BULK_BURST_PACKETS <= 7, "test configuration");
  check_alts(EP_OUT, TUSB_XFER_BULK, 1024, 7, 15, false);
  check_alts(EP_IN, TUSB_XFER_INTERRUPT, 1024, 15, 7, false);
}

void test_same_burst(void) {
  check_alts(EP_OUT, TUSB_XFER_BULK, 1024, 3, 3, true);
  check_alts(EP_IN, TUSB_XFER_BULK, 1024, 0, 0, true);
  check_alts(EP_OUT, TUSB_XFER_INTERRUPT, 1024, 1, 1, true);
  check_alts(EP_IN, TUSB_XFER_INTERRUPT, 1024, 2, 2, true);
}

static void check_selected(uint8_t alt, uint16_t ep_pos, uint8_t max_burst) {
  const tusb_control_request_t req = { .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = alt };
  opened_count = 0;
  host_setup_ok(&req);
  TEST_ASSERT_EQUAL(alt, tud_vendor_alt());
  EXPECT_OPENED(EP_IN);
  TEST_ASSERT_EQUAL_PTR(desc_config_holding + ep_pos, opened_desc);
  const tusb_desc_ss_ep_companion_t* comp = (const tusb_desc_ss_ep_companion_t*) tu_desc_next(opened_desc);
  TEST_ASSERT_EQUAL_HEX8(TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, comp->bDescriptorType);
  TEST_ASSERT_EQUAL(max_burst, comp->bMaxBurst);
}

// an isochronous endpoint is opened again on selection: each alternate setting has its own burst
void test_isochronous_with_different_bursts(void) {
  enum { ALT_LEN = 9 + 7 + TUD_SS_EP_COMP_DESC_LEN, EP_POS = TUD_CONFIG_DESC_LEN + 9 };
  const uint8_t desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 2 * ALT_LEN, 0, 100),
    VENDOR_ITF(0), EP_DESC(EP_IN, TUSB_XFER_ISOCHRONOUS, 1024), TUD_SS_EP_COMP_DESCRIPTOR(0, 0, 0),
    VENDOR_ITF(1), EP_DESC(EP_IN, TUSB_XFER_ISOCHRONOUS, 1024), TUD_SS_EP_COMP_DESCRIPTOR(2, 0, 0),
  };
  // configured through usbd, which then hands SET_INTERFACE to the class
  const tusb_control_request_t set_config = { .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1 };
  memcpy(desc_config_holding, desc, sizeof(desc));
  host_setup_ok(&set_config);
  TEST_ASSERT_TRUE(tud_mounted());

  check_selected(1, EP_POS + ALT_LEN, 2);
  check_selected(0, EP_POS, 0);
}

void test_reuse_on_a_high_speed_link(void) {
  const uint8_t desc[] = {
    VENDOR_ITF(0), EP_DESC(EP_IN, TUSB_XFER_BULK, 512),
    VENDOR_ITF(1), EP_DESC(EP_IN, TUSB_XFER_BULK, 512),
  };
  edpt_open_test_reset(TUSB_SPEED_HIGH);
  TEST_ASSERT_EQUAL(sizeof(desc), open_vendor(desc, sizeof(desc), sizeof(desc)));
  EXPECT_OPENED(EP_IN);
}

static void check_reuse_without_companion(uint8_t max_burst, bool accepted) {
  const uint8_t desc[] = {
    VENDOR_ITF(0), EP_DESC(EP_IN, TUSB_XFER_BULK, 1024), TUD_SS_EP_COMP_DESCRIPTOR(max_burst, 0, 0),
    VENDOR_ITF(1), EP_DESC(EP_IN, TUSB_XFER_BULK, 1024), 6, TUSB_DESC_CS_ENDPOINT, 3, 0, 0, 0,
  };
  TEST_ASSERT_EQUAL(accepted ? sizeof(desc) : 0, open_vendor(desc, sizeof(desc), sizeof(desc)));
}

void test_reuse_without_companion_is_no_burst(void) {
  check_reuse_without_companion(0, true);
  check_reuse_without_companion(3, false);
}

// the bytes cut off are still there: reading past the end finds a companion with another burst
void test_companion_past_the_end_is_not_read(void) {
  const uint8_t desc[] = {
    VENDOR_ITF(0), EP_DESC(EP_IN, TUSB_XFER_BULK, 1024), TUD_SS_EP_COMP_DESCRIPTOR(0, 0, 0),
    VENDOR_ITF(1), EP_DESC(EP_IN, TUSB_XFER_BULK, 1024), TUD_SS_EP_COMP_DESCRIPTOR(3, 0, 0),
  };
  for (uint8_t cut = 1; cut <= TUD_SS_EP_COMP_DESC_LEN; cut++) {
    const uint16_t max_len = (uint16_t) (sizeof(desc) - cut);
    TEST_ASSERT_EQUAL(sizeof(desc) - TUD_SS_EP_COMP_DESC_LEN, open_vendor(desc, sizeof(desc), max_len));
  }
}
