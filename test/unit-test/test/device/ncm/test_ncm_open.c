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

// the control interface, its functional descriptors, the notification endpoint and the two data settings
#define NCM_HEAD \
  ITF_DESC(0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_NETWORK_CONTROL_MODEL, 0), \
  6, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_NCM, U16_TO_U8S_LE(0x0100), 0, \
  INTERRUPT_EP(EP_NOTIF, 64), \
  ITF_DESC(1, 0, 0, TUSB_CLASS_CDC_DATA, 0, NCM_DATA_PROTOCOL_NETWORK_TRANSFER_BLOCK), \
  ITF_DESC(1, 1, 2, TUSB_CLASS_CDC_DATA, 0, NCM_DATA_PROTOCOL_NETWORK_TRANSFER_BLOCK)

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
