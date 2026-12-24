/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// mscd_open(): the bulk pair opens OUT then IN whatever the descriptor order, and a refused one opens nothing

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("msc_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

enum { EP_OUT = 0x01, EP_IN = 0x81, EP_IN2 = 0x82 };

#define MSC_ITF ITF_DESC(0, 0, 2, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT)

EDPT_OPEN_TEST_CALLBACKS

uint32_t tud_msc_inquiry2_cb(uint8_t lun, scsi_inquiry_resp_t* resp, uint32_t bufsize) {
  (void) lun; (void) resp; (void) bufsize;
  return 0;
}
bool tud_msc_test_unit_ready_cb(uint8_t lun) { (void) lun; return true; }
void tud_msc_capacity_cb(uint8_t lun, uint32_t* block_count, uint16_t* block_size) {
  (void) lun;
  *block_count = 16;
  *block_size  = 512;
}
int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
  (void) lun; (void) lba; (void) offset; (void) buffer;
  return (int32_t) bufsize;
}
int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
  (void) lun; (void) lba; (void) offset; (void) buffer;
  return (int32_t) bufsize;
}
int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void* buffer, uint16_t bufsize) {
  (void) lun; (void) scsi_cmd; (void) buffer; (void) bufsize;
  return -1;
}

void setUp(void) {
  edpt_open_test_init(mscd_open);
}

void tearDown(void) {}

// the CBW is armed as one packet of the OUT endpoint, in either order
void test_open_out_listed_first(void) {
  const uint8_t desc[] = { MSC_ITF, BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 32) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_OUT, EP_IN);
  EXPECT_LAST_XFER(EP_OUT, 64);
}

void test_open_in_listed_first(void) {
  const uint8_t desc[] = { MSC_ITF, BULK_EP(EP_IN, 32), BULK_EP(EP_OUT, 64) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_OUT, EP_IN);
  EXPECT_LAST_XFER(EP_OUT, 64);
}

void test_open_takes_descriptors_that_extend_an_endpoint(void) {
  const uint8_t desc[] = { MSC_ITF, BULK_EP(EP_OUT, 64), CS_EP_DESC, BULK_EP(EP_IN, 64), CS_EP_DESC };
  expect_open(desc, sizeof(desc));
}

void test_refuse_bad_second_endpoint(void) {
  const uint8_t same_dir[] = { MSC_ITF, BULK_EP(EP_IN, 64), BULK_EP(EP_IN2, 64) };
  const uint8_t interrupt[] = { MSC_ITF, BULK_EP(EP_OUT, 64), INTERRUPT_EP(EP_IN, 64) };
  const uint8_t good[] = { TUD_MSC_DESCRIPTOR(0, 0, EP_OUT, EP_IN, 64) };
  expect_refused(same_dir, sizeof(same_dir));
  expect_refused(interrupt, sizeof(interrupt));
  expect_refused(good, sizeof(good) - 1);
  expect_open(good, sizeof(good));
}

// the buffer must be whole packets of either endpoint
void test_refuse_buffer_not_whole_packets(void) {
  const uint8_t in[] = { MSC_ITF, BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 48) };
  const uint8_t out[] = { MSC_ITF, BULK_EP(EP_OUT, 48), BULK_EP(EP_IN, 64) };
  expect_refused(in, sizeof(in));
  expect_refused(out, sizeof(out));
}

void test_open_superspeed_template(void) {
  const uint8_t desc[] = { TUD_MSC_SS_DESCRIPTOR(0, 0, EP_OUT, EP_IN, 0) };
  edpt_open_test_reset(TUSB_SPEED_SUPER);
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_OUT, EP_IN);
}
