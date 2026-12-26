/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// btd_open(): event, ACL OUT, ACL IN whatever the order of the bulk pair, then the isochronous settings. A refused pair
// opens nothing

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("bth_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

enum { EP_EVENT = 0x81, EP_IN = 0x82, EP_OUT = 0x02, EP_IN2 = 0x83, EP_ISO_IN = 0x83, EP_ISO_OUT = 0x03 };

#define BT_ITF(_num, _alt, _eps) \
  ITF_DESC(_num, _alt, _eps, TUD_BT_APP_CLASS, TUD_BT_APP_SUBCLASS, TUD_BT_PROTOCOL_PRIMARY_CONTROLLER)
#define ISO_EP(_ep, _size) 7, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_ISOCHRONOUS, U16_TO_U8S_LE(_size), 1
#define ISO_EP9(_ep, _size) 9, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_ISOCHRONOUS, U16_TO_U8S_LE(_size), 1, 0, 0
#define HCI_HEAD BT_ITF(0, 0, 3), INTERRUPT_EP(EP_EVENT, 16)
#define ACL_PAIR BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64)
#define ISO_ITF BT_ITF(1, 0, 2), ISO_EP(EP_ISO_IN, 0), ISO_EP(EP_ISO_OUT, 0)

EDPT_OPEN_TEST_CALLBACKS

void setUp(void) {
  edpt_open_test_init(btd_open);
}

void tearDown(void) {}

void test_open_template(void) {
  const uint8_t desc[] = { TUD_BTH_DESCRIPTOR(0, 0, EP_EVENT, 16, 1, EP_IN, EP_OUT, 64, 0, 9) };
  expect_open(desc + IAD_LEN, sizeof(desc) - IAD_LEN);
  EXPECT_OPENED(EP_EVENT, EP_OUT, EP_IN);
  EXPECT_LAST_XFER(EP_OUT, CFG_TUD_BTH_DATA_EPSIZE);
}

// an ACL IN transfer of whole packets ends with a zero-length one, whichever endpoint is listed first
static void check_zlp_follows_the_in_packet_size(const uint8_t* desc, uint16_t len) {
  expect_open(desc, len);
  EXPECT_OPENED(EP_EVENT, EP_OUT, EP_IN);
  TEST_ASSERT_TRUE(btd_xfer_cb(RHPORT, EP_IN, XFER_RESULT_SUCCESS, 32));
  EXPECT_LAST_XFER(EP_IN, 0);
}

void test_zlp_in_listed_first(void) {
  const uint8_t desc[] = { HCI_HEAD, BULK_EP(EP_IN, 32), BULK_EP(EP_OUT, 64), ISO_ITF };
  check_zlp_follows_the_in_packet_size(desc, sizeof(desc));
}

void test_zlp_out_listed_first(void) {
  const uint8_t desc[] = { HCI_HEAD, BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 32), ISO_ITF };
  check_zlp_follows_the_in_packet_size(desc, sizeof(desc));
}

void test_open_takes_descriptors_that_extend_an_endpoint(void) {
  const uint8_t desc[] = { HCI_HEAD, BULK_EP(EP_IN, 64), CS_EP_DESC, BULK_EP(EP_OUT, 64), CS_EP_DESC, ISO_ITF };
  expect_open(desc, sizeof(desc));
}

void test_open_takes_long_iso_endpoints(void) {
  const uint8_t desc[] = { HCI_HEAD, ACL_PAIR,
                           BT_ITF(1, 0, 2), ISO_EP9(EP_ISO_IN, 0), ISO_EP9(EP_ISO_OUT, 0),
                           BT_ITF(1, 1, 2), ISO_EP9(EP_ISO_IN, 9), ISO_EP9(EP_ISO_OUT, 9) };
  expect_open(desc, sizeof(desc));
}

void test_open_takes_descriptors_that_extend_an_iso_endpoint(void) {
  const uint8_t desc[] = { HCI_HEAD, ACL_PAIR,
                           BT_ITF(1, 0, 2), ISO_EP(EP_ISO_IN, 0), CS_EP_DESC, ISO_EP(EP_ISO_OUT, 0), CS_EP_DESC,
                           BT_ITF(1, 1, 2), ISO_EP(EP_ISO_IN, 9), CS_EP_DESC, ISO_EP(EP_ISO_OUT, 9), CS_EP_DESC };
  expect_open(desc, sizeof(desc));
}

void test_refuse_bad_iso_setting(void) {
  const uint8_t other_ep[] = { HCI_HEAD, ACL_PAIR, ISO_ITF, BT_ITF(1, 1, 2), ISO_EP(0x84, 9), ISO_EP(EP_ISO_OUT, 9) };
  const uint8_t truncated[] = { HCI_HEAD, ACL_PAIR, ISO_ITF, BT_ITF(1, 1, 2), ISO_EP9(EP_ISO_IN, 9),
                                ISO_EP9(EP_ISO_OUT, 9) };
  expect_refused(other_ep, sizeof(other_ep));
  expect_refused(truncated, sizeof(truncated) - 1);
}

void test_refuse_bad_bulk_pair(void) {
  const uint8_t same_dir[] = { HCI_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_IN2, 64), ISO_ITF };
  const uint8_t interrupt[] = { HCI_HEAD, BULK_EP(EP_IN, 64), INTERRUPT_EP(EP_OUT, 64), ISO_ITF };
  const uint8_t truncated[] = { HCI_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_refused(same_dir, sizeof(same_dir));
  expect_refused(interrupt, sizeof(interrupt));
  expect_refused(truncated, sizeof(truncated) - 1);
}

void test_refuse_bulk_event_endpoint(void) {
  const uint8_t desc[] = { BT_ITF(0, 0, 3), BULK_EP(EP_EVENT, 64), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64), ISO_ITF };
  expect_refused(desc, sizeof(desc));
}

// the bulk pair, extended or not, ends the descriptor
void test_refuse_missing_iso_interface(void) {
  const uint8_t desc[] = { HCI_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64), CS_EP_DESC, CS_EP_DESC };
  expect_refused(desc, sizeof(desc) - 10);
  expect_refused(desc, sizeof(desc));
}

// at high speed an ACL packet is larger than the default buffer
void test_refuse_out_packet_over_the_buffer(void) {
  const uint8_t desc[] = { HCI_HEAD, BULK_EP(EP_IN, 512), BULK_EP(EP_OUT, 512), ISO_ITF };
  edpt_open_test_reset(TUSB_SPEED_HIGH);
  expect_refused(desc, sizeof(desc));
}
