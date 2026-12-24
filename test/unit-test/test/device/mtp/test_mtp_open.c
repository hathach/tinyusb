/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// mtpd_open(): event, OUT, IN whatever the order of the bulk pair, and a refused interface opens nothing. The
// SuperSpeed template is test_mtp_ss_device's

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("mtp_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

enum { EP_EVENT = 0x81, EP_OUT = 0x02, EP_IN = 0x82, EP_IN2 = 0x83 };

#define MTP_ITF(_eps) ITF_DESC(0, 0, _eps, TUSB_CLASS_IMAGE, MTP_SUBCLASS_STILL_IMAGE, MTP_PROTOCOL_PIMA_15470)

EDPT_OPEN_TEST_CALLBACKS

void setUp(void) {
  edpt_open_test_init(mtpd_open);
}

void tearDown(void) {}

void test_open_out_listed_first(void) {
  const uint8_t desc[] = { TUD_MTP_DESCRIPTOR(0, 0, EP_EVENT, 8, 10, EP_OUT, EP_IN, 64) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_EVENT, EP_OUT, EP_IN);
  EXPECT_LAST_XFER(EP_OUT, CFG_TUD_MTP_EP_BUFSIZE);
}

void test_open_in_listed_first(void) {
  const uint8_t desc[] = { MTP_ITF(3), INTERRUPT_EP(EP_EVENT, 8), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_EVENT, EP_OUT, EP_IN);
  EXPECT_LAST_XFER(EP_OUT, CFG_TUD_MTP_EP_BUFSIZE);
}

void test_open_takes_descriptors_that_extend_an_endpoint(void) {
  const uint8_t desc[] = {
    MTP_ITF(3), INTERRUPT_EP(EP_EVENT, 8), BULK_EP(EP_OUT, 64), CS_EP_DESC, BULK_EP(EP_IN, 64), CS_EP_DESC
  };
  expect_open(desc, sizeof(desc));
}

void test_refuse_bad_bulk_pair(void) {
  const uint8_t same_dir[] = { MTP_ITF(3), INTERRUPT_EP(EP_EVENT, 8), BULK_EP(EP_IN, 64), BULK_EP(EP_IN2, 64) };
  const uint8_t interrupt[] = { MTP_ITF(3), INTERRUPT_EP(EP_EVENT, 8), BULK_EP(EP_OUT, 64), INTERRUPT_EP(EP_IN, 64) };
  const uint8_t good[] = { TUD_MTP_DESCRIPTOR(0, 0, EP_EVENT, 8, 10, EP_OUT, EP_IN, 64) };
  expect_refused(same_dir, sizeof(same_dir));
  expect_refused(interrupt, sizeof(interrupt));
  expect_refused(good, sizeof(good) - 1);
  expect_open(good, sizeof(good));
}

void test_refuse_bad_event_endpoint(void) {
  const uint8_t bulk[] = { MTP_ITF(3), BULK_EP(EP_EVENT, 64), BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 64) };
  const uint8_t two[] = { MTP_ITF(2), INTERRUPT_EP(EP_EVENT, 8), BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 64) };
  const uint8_t truncated[] = { MTP_ITF(3), INTERRUPT_EP(EP_EVENT, 8) };
  expect_refused(bulk, sizeof(bulk));
  expect_refused(two, sizeof(two));
  expect_refused(truncated, sizeof(truncated) - 1);
}
