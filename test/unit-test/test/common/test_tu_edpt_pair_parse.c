/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// tu_edpt_pair_parse(): ep_count endpoints of one transfer type, one per direction, each with its extending descriptors
// tu_edpt_pair_find(): the first endpoint of one transfer type in each direction among ep_count endpoints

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
enum {
  EP_OUT  = 0x01,
  EP_IN   = 0x82,
  EP_SIZE = 64,
};

#define EP_DESC(_addr, _xfer) 7, TUSB_DESC_ENDPOINT, _addr, _xfer, U16_TO_U8S_LE(EP_SIZE), 0
#define ITF_DESC              9, TUSB_DESC_INTERFACE, 1, 0, 0, 0, 0, 0, 0

static const tusb_desc_endpoint_t *out_desc;
static const tusb_desc_endpoint_t *in_desc;
static uint8_t                     breakpoint_count; // TU_BREAKPOINT() hits, see CFG_TUSB_DEBUG_BREAKPOINT in project.yml

void pair_parse_breakpoint_hook(void) {
  breakpoint_count++;
}

static const uint8_t *parse(const uint8_t *desc, size_t len, uint8_t ep_count, uint8_t xfer_type) {
  return tu_edpt_pair_parse(desc, desc + len, ep_count, xfer_type, &out_desc, &in_desc);
}

static const uint8_t *find(const uint8_t *desc, size_t len, uint8_t ep_count, uint8_t xfer_type) {
  return tu_edpt_pair_find(desc, desc + len, ep_count, xfer_type, &out_desc, &in_desc);
}

// msch_open() passes uninitialized outputs: start them non-NULL so the NULL checks see tu_edpt_pair_find() clear them
static const tusb_desc_endpoint_t stale_desc;

void setUp(void) {
  out_desc         = &stale_desc;
  in_desc          = &stale_desc;
  breakpoint_count = 0;
}

// the descriptors are a device's: a malformed one is refused, never asserted (tusb_verify.h)
void tearDown(void) {
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
void test_pair_by_direction(void) {
  const uint8_t desc[] = {EP_DESC(EP_IN, TUSB_XFER_BULK), EP_DESC(EP_OUT, TUSB_XFER_BULK)};
  TEST_ASSERT_EQUAL_PTR(desc + sizeof(desc), parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL_PTR(desc, in_desc);
  TEST_ASSERT_EQUAL_PTR(desc + 7, out_desc);
}

void test_walks_extended_descriptor_by_blength(void) {
  const uint8_t desc[] = {9, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(EP_SIZE), 0, 0xAA, 0xBB,
                          EP_DESC(EP_IN, TUSB_XFER_INTERRUPT)};
  TEST_ASSERT_EQUAL_PTR(desc + sizeof(desc), parse(desc, sizeof(desc), 2, TUSB_XFER_INTERRUPT));
  TEST_ASSERT_EQUAL_PTR(desc, out_desc);
  TEST_ASSERT_EQUAL_PTR(desc + 9, in_desc);
}

// a class-specific endpoint descriptor and a SuperSpeed companion belong to the endpoint before them
void test_skips_descriptors_extending_each_endpoint(void) {
  const uint8_t desc[] = {
    EP_DESC(EP_OUT, TUSB_XFER_BULK), 4, TUSB_DESC_CS_ENDPOINT, 0x01, 0x00,
    EP_DESC(EP_IN, TUSB_XFER_BULK), 6, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, 0, 0, 0, 0,
    ITF_DESC,
  };
  TEST_ASSERT_EQUAL_PTR(desc + 7 + 4 + 7 + 6, parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL_PTR(desc, out_desc);
  TEST_ASSERT_EQUAL_PTR(desc + 7 + 4, in_desc);
}

// a single endpoint (HID with only an IN endpoint) leaves the other direction NULL and stops at the next interface
void test_single_endpoint(void) {
  const uint8_t desc[] = {EP_DESC(EP_IN, TUSB_XFER_INTERRUPT), ITF_DESC};
  TEST_ASSERT_EQUAL_PTR(desc + 7, parse(desc, sizeof(desc), 1, TUSB_XFER_INTERRUPT));
  TEST_ASSERT_EQUAL_PTR(desc, in_desc);
  TEST_ASSERT_NULL(out_desc);
}

void test_single_endpoint_before_association(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), 8, TUSB_DESC_INTERFACE_ASSOCIATION, 0, 2, 0, 0, 0, 0};
  TEST_ASSERT_EQUAL_PTR(desc + 7, parse(desc, sizeof(desc), 1, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL_PTR(desc, out_desc);
  TEST_ASSERT_NULL(in_desc);
}

// an interface with more endpoints than the pair (CH34x: bulk pair, then interrupt): the walk stops at the third
void test_stops_after_ep_count(void) {
  const uint8_t desc[] = {EP_DESC(EP_IN, TUSB_XFER_BULK), EP_DESC(EP_OUT, TUSB_XFER_BULK),
                          EP_DESC(0x83, TUSB_XFER_INTERRUPT)};
  TEST_ASSERT_EQUAL_PTR(desc + 14, parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

// once ep_count endpoints are found, a malformed descriptor after them ends the walk there: the caller claims up to it
void test_malformed_descriptor_after_last_endpoint(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK), 0, 0};
  TEST_ASSERT_EQUAL_PTR(desc + 14, parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_malformed_descriptor_between_endpoints(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), 0, 0, EP_DESC(EP_IN, TUSB_XFER_BULK)};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_missing_second_endpoint(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), ITF_DESC};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_truncated_second_endpoint(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK)};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc) - 1, 2, TUSB_XFER_BULK));
}

void test_short_blength(void) {
  uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK)};
  desc[7] = 6; // second endpoint shorter than its struct
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_wrong_descriptor_type(void) {
  const uint8_t desc[] = {ITF_DESC, EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK)};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_wrong_transfer_type(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_INTERRUPT)};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_same_direction(void) {
  const uint8_t desc[] = {EP_DESC(0x81, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK)};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 2, TUSB_XFER_BULK));
}

void test_invalid_ep_count(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK),
                          EP_DESC(0x83, TUSB_XFER_BULK)};
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 0, TUSB_XFER_BULK));
  TEST_ASSERT_NULL(parse(desc, sizeof(desc), 3, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL(2, breakpoint_count); // ep_count is the caller's: its bug asserts
  breakpoint_count = 0;
}

//--------------------------------------------------------------------+
// tu_edpt_pair_find()
//--------------------------------------------------------------------+

// MSC BOT 4: additional endpoints are allowed, the host uses the first Bulk-In and Bulk-Out
void test_find_first_of_each_direction(void) {
  const uint8_t desc[] = {EP_DESC(0x83, TUSB_XFER_INTERRUPT), EP_DESC(EP_OUT, TUSB_XFER_BULK),
                          EP_DESC(EP_IN, TUSB_XFER_BULK),     EP_DESC(0x02, TUSB_XFER_BULK),
                          EP_DESC(0x84, TUSB_XFER_BULK),      ITF_DESC};
  TEST_ASSERT_EQUAL_PTR(desc + 5 * 7, find(desc, sizeof(desc), 5, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL_PTR(desc + 7, out_desc);
  TEST_ASSERT_EQUAL_PTR(desc + 14, in_desc);
}

// a passed-over endpoint still takes the descriptors extending it
void test_find_skips_extensions_of_passed_endpoint(void) {
  const uint8_t desc[] = {
    EP_DESC(0x83, TUSB_XFER_ISOCHRONOUS), 4, TUSB_DESC_CS_ENDPOINT, 0x01, 0x00,
    EP_DESC(EP_IN, TUSB_XFER_BULK),       EP_DESC(EP_OUT, TUSB_XFER_BULK),
    ITF_DESC,
  };
  TEST_ASSERT_EQUAL_PTR(desc + 7 + 4 + 2 * 7, find(desc, sizeof(desc), 3, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL_PTR(desc + 7 + 4, in_desc);
  TEST_ASSERT_EQUAL_PTR(desc + 7 + 4 + 7, out_desc);
}

// a direction without an endpoint of the type is NULL, the walk still succeeds: the caller decides what it needs
void test_find_missing_direction(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_INTERRUPT)};
  TEST_ASSERT_EQUAL_PTR(desc + sizeof(desc), find(desc, sizeof(desc), 2, TUSB_XFER_BULK));
  TEST_ASSERT_EQUAL_PTR(desc, out_desc);
  TEST_ASSERT_NULL(in_desc);
}

void test_find_no_endpoint(void) {
  const uint8_t desc[] = {ITF_DESC};
  TEST_ASSERT_EQUAL_PTR(desc, find(desc, sizeof(desc), 0, TUSB_XFER_BULK));
  TEST_ASSERT_NULL(out_desc);
  TEST_ASSERT_NULL(in_desc);
}

// every advertised endpoint is checked, also after both directions are taken
void test_find_malformed_extra_endpoint(void) {
  uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK), EP_DESC(0x83, TUSB_XFER_BULK)};
  TEST_ASSERT_NULL(find(desc, sizeof(desc) - 1, 3, TUSB_XFER_BULK)); // truncated
  desc[14] = 6; // shorter than its struct
  TEST_ASSERT_NULL(find(desc, sizeof(desc), 3, TUSB_XFER_BULK));
}

// bNumEndpoints larger than the endpoints present: the walk reaches the next interface and refuses it as an endpoint
void test_find_fewer_endpoints_than_count(void) {
  const uint8_t desc[] = {EP_DESC(EP_OUT, TUSB_XFER_BULK), EP_DESC(EP_IN, TUSB_XFER_BULK), ITF_DESC};
  TEST_ASSERT_NULL(find(desc, sizeof(desc), 3, TUSB_XFER_BULK));
}
