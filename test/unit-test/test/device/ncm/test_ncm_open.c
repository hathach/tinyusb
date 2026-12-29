/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// netd_open() of the NCM driver: notification, OUT, IN whatever the order of the bulk pair, and a refused pair opens
// nothing

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("ncm_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

#include "class/net/ncm.h"
#include "class/net/net_device.h"

enum { EP_NOTIF = 0x81, EP_OUT = 0x02, EP_IN = 0x82, EP_IN2 = 0x83 };

// the control interface, its functional descriptors and the notification endpoint
#define NCM_CONTROL \
  ITF_DESC(0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_NETWORK_CONTROL_MODEL, 0), \
  6, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_NCM, U16_TO_U8S_LE(0x0100), 0, \
  INTERRUPT_EP(EP_NOTIF, 64)
#define DATA_ITF(_alt, _eps) \
  ITF_DESC(1, _alt, _eps, TUSB_CLASS_CDC_DATA, 0, NCM_DATA_PROTOCOL_NETWORK_TRANSFER_BLOCK)
#define NCM_HEAD NCM_CONTROL, DATA_ITF(0, 0), DATA_ITF(1, 2)

EDPT_OPEN_TEST_CALLBACKS
uint8_t tud_network_mac_address[6];
bool tud_network_recv_cb(const uint8_t* src, uint16_t size) { (void) src; (void) size; return true; }
uint16_t tud_network_xmit_cb(uint8_t* dst, void* ref, uint16_t arg) { (void) dst; (void) ref; return arg; }

void setUp(void) {
  edpt_open_test_init(netd_open);
}

void tearDown(void) {}

static void set_data_alternate(uint8_t alt) {
  const tusb_control_request_t req = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = alt, .wIndex = 1
  };
  TEST_ASSERT_TRUE(netd_control_xfer_cb(RHPORT, CONTROL_STAGE_SETUP, &req));
}

void test_open_template(void) {
  const uint8_t desc[] = { TUD_CDC_NCM_DESCRIPTOR(0, 0, 0, EP_NOTIF, 64, EP_OUT, EP_IN, 64, CFG_TUD_NET_MTU, 1, 0) };
  expect_open(desc + IAD_LEN, sizeof(desc) - IAD_LEN);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
}

void test_open_superspeed_template(void) {
  const uint8_t desc[] = { TUD_CDC_NCM_SS_DESCRIPTOR(0, 0, 0, EP_NOTIF, 64, EP_OUT, EP_IN, CFG_TUD_NET_MTU, 1, 0, 0) };
  edpt_open_test_reset(TUSB_SPEED_SUPER);
  expect_open(desc + IAD_LEN, sizeof(desc) - IAD_LEN);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
}

// a transfer of whole IN packets ends with a zero-length one, whichever endpoint is listed first
static void check_zlp_follows_the_in_packet_size(const uint8_t* desc, uint16_t len) {
  expect_open(desc, len);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  set_data_alternate(1);
  TEST_ASSERT_TRUE(netd_xfer_cb(RHPORT, EP_IN, XFER_RESULT_SUCCESS, 32));
  EXPECT_LAST_XFER(EP_IN, 0);
}

void test_zlp_in_listed_first(void) {
  const uint8_t desc[] = { NCM_HEAD, BULK_EP(EP_IN, 32), BULK_EP(EP_OUT, 64) };
  check_zlp_follows_the_in_packet_size(desc, sizeof(desc));
}

void test_zlp_out_listed_first(void) {
  const uint8_t desc[] = { NCM_HEAD, BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 32) };
  check_zlp_follows_the_in_packet_size(desc, sizeof(desc));
}

void test_open_takes_descriptors_that_extend_an_endpoint(void) {
  const uint8_t desc[] = { NCM_HEAD, BULK_EP(EP_IN, 64), CS_EP_DESC, BULK_EP(EP_OUT, 64), CS_EP_DESC };
  expect_open(desc, sizeof(desc));
}

// each data setting may have functional descriptors (NCM 1.0 7.4)
void test_open_takes_functional_descriptors_of_data_interface(void) {
  const uint8_t desc[] = {
    NCM_CONTROL, DATA_ITF(0, 0), 3, TUSB_DESC_CS_INTERFACE, 0xFE, DATA_ITF(1, 2), 3, TUSB_DESC_CS_INTERFACE, 0xFE,
    BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64)
  };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
}

// alternate 0 has no endpoints and alternate 1 has the bulk pair (NCM 1.0 5.3)
void test_refuse_wrong_data_alternates(void) {
  const uint8_t none[]       = { NCM_CONTROL, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  const uint8_t alt0_only[]  = { NCM_CONTROL, DATA_ITF(0, 2), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  const uint8_t alt1_only[]  = { NCM_CONTROL, DATA_ITF(1, 2), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  const uint8_t alt0_twice[] = { NCM_CONTROL, DATA_ITF(0, 0), DATA_ITF(0, 2), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_refused(none, sizeof(none));
  expect_refused(alt0_only, sizeof(alt0_only));
  expect_refused(alt1_only, sizeof(alt1_only));
  expect_refused(alt0_twice, sizeof(alt0_twice));
}

void test_refuse_alternate_1_short_or_of_another_class(void) {
  const uint8_t too_short[] = {
    NCM_CONTROL, DATA_ITF(0, 0), 8, TUSB_DESC_INTERFACE, 1, 1, 2, TUSB_CLASS_CDC_DATA, 0, 1,
    BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64)
  };
  const uint8_t vendor[] = {
    NCM_CONTROL, DATA_ITF(0, 0), ITF_DESC(1, 1, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0),
    BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64)
  };
  expect_refused(too_short, sizeof(too_short));
  expect_refused(vendor, sizeof(vendor));
}

// the descriptor ends before the data interface, or inside either setting
void test_refuse_truncated_data_interface(void) {
  const uint8_t desc[] = { NCM_HEAD };
  expect_refused(desc, sizeof(desc) - 18);
  expect_refused(desc, sizeof(desc) - 10);
  expect_refused(desc, sizeof(desc) - 9);
  expect_refused(desc, sizeof(desc) - 1);
  expect_refused(desc, sizeof(desc));
}

// a functional descriptor holds at least its subtype (CDC 1.2 5.2.3)
void test_refuse_functional_descriptor_without_subtype(void) {
  const uint8_t desc[] = {
    ITF_DESC(0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_NETWORK_CONTROL_MODEL, 0),
    2, TUSB_DESC_CS_INTERFACE,
    INTERRUPT_EP(EP_NOTIF, 64),
    DATA_ITF(0, 0), DATA_ITF(1, 2),
    BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64)
  };
  expect_refused(desc, sizeof(desc));
}

// the notification endpoint marks the driver as taken, so opening it for a refused interface would refuse the next too
void test_refuse_bad_bulk_pair_then_open(void) {
  const uint8_t same_dir[] = { NCM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_IN2, 64) };
  const uint8_t interrupt[] = { NCM_HEAD, BULK_EP(EP_IN, 64), INTERRUPT_EP(EP_OUT, 64) };
  const uint8_t good[] = { NCM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_refused(same_dir, sizeof(same_dir));
  expect_refused(interrupt, sizeof(interrupt));
  expect_refused(good, sizeof(good) - 1);
  expect_open(good, sizeof(good));
}
