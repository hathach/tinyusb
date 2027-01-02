/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Unaligned data at full speed, on a host controller that cuts a longer IN packet to the transfer (e.g. ci_fs): the
// endpoint buffer is 64 bytes and every transfer has its exact length. test_msc_host has the whole-packet controller.

#include <string.h>

#include "unity.h"
#include "tusb_option.h"
#include "host/usbh.h"
#include "host/usbh_pvt.h"
#include "class/msc/msc_host.h"

TEST_SOURCE_FILE("msc_host.c")

enum {
  DADDR    = 1,
  EP_OUT   = 0x01,
  EP_IN    = 0x81,
  BULK_MPS = 64,
  DATA_LEN = 150,
};

static const uint16_t chunk_len[] = {64, 64, 22};

static struct {
  uint8_t  ep;
  uint8_t *buf;
  uint16_t len;
} xfer; // the last one submitted
static uint8_t    xfer_count;
static tuh_xfer_t ctrl_xfer;
static uint8_t    complete_count;
static msc_csw_t  complete_csw;

TU_ATTR_ALIGNED(4) static uint8_t enum_buf[64];
TU_ATTR_ALIGNED(4) static uint8_t data[1 + DATA_LEN + 1]; // the data at + 1, a guard byte on each side

const uint8_t *tu_desc_edpt_pair_parse(const uint8_t *p_desc, const uint8_t *desc_end, uint8_t ep_count,
                                       uint8_t xfer_type, const tusb_desc_endpoint_t **ep_out,
                                       const tusb_desc_endpoint_t **ep_in) {
  (void) ep_count;
  (void) xfer_type;
  *ep_out = (const tusb_desc_endpoint_t *) p_desc;
  *ep_in  = (const tusb_desc_endpoint_t *) tu_desc_next(p_desc);
  return desc_end;
}

bool tuh_edpt_open(uint8_t daddr, const tusb_desc_endpoint_t *desc_ep) {
  (void) daddr;
  (void) desc_ep;
  return true;
}

bool tuh_control_xfer(tuh_xfer_t *ctrl) {
  ctrl_xfer = *ctrl;
  return true;
}

bool tuh_connected(uint8_t daddr) {
  (void) daddr;
  return true;
}

uint8_t *usbh_get_enum_buf(void) {
  return enum_buf;
}

uint32_t tusb_time_millis_api(void) {
  return 0;
}

void usbh_driver_set_config_complete(uint8_t dev_addr, uint8_t itf_num) {
  (void) dev_addr;
  (void) itf_num;
}

bool usbh_edpt_clear_stall(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  (void) ep_addr;
  return true;
}

bool usbh_edpt_claim(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  (void) ep_addr;
  return true;
}

bool usbh_edpt_release(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  (void) ep_addr;
  return true;
}

bool usbh_edpt_busy(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  (void) ep_addr;
  return false;
}

bool usbh_edpt_xfer_with_callback(uint8_t dev_addr, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes,
                                  tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  (void) dev_addr;
  (void) complete_cb;
  (void) user_data;
  if (((uintptr_t) buffer & (TUP_HCD_MEM_ALIGN - 1u)) != 0) {
    return false; // as usbh does
  }
  xfer.ep  = ep_addr;
  xfer.buf = buffer;
  xfer.len = total_bytes;
  xfer_count++;
  return true;
}

static bool record_complete(uint8_t daddr, const tuh_msc_complete_data_t *cb_data) {
  (void) daddr;
  complete_count++;
  complete_csw = *cb_data->csw;
  return true;
}

// the last transfer succeeds with all its bytes
static void complete_xfer(void) {
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, xfer.ep, XFER_RESULT_SUCCESS, xfer.len));
}

// the CBW is sent; returns its tag, which the device echoes in the CSW
static uint32_t complete_cbw(void) {
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer.ep);
  TEST_ASSERT_EQUAL(sizeof(msc_cbw_t), xfer.len);
  const uint32_t tag = ((const msc_cbw_t *) xfer.buf)->tag;
  complete_xfer();
  return tag;
}

// the CSW is armed with its own length, not a whole packet
static void complete_csw_passed(uint32_t tag) {
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer.ep);
  TEST_ASSERT_EQUAL(sizeof(msc_csw_t), xfer.len);
  const msc_csw_t csw = {.signature = MSC_CSW_SIGNATURE, .tag = tag, .status = MSC_CSW_STATUS_PASSED};
  memcpy(xfer.buf, &csw, sizeof(csw));
  complete_xfer();
}

void setUp(void) {
  const struct TU_ATTR_PACKED {
    tusb_desc_interface_t itf;
    tusb_desc_endpoint_t  ep[2];
  } desc = {
    .itf = {sizeof(tusb_desc_interface_t), TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI,
            MSC_PROTOCOL_BOT, 0},
    .ep = {{sizeof(tusb_desc_endpoint_t), TUSB_DESC_ENDPOINT, EP_OUT, {.xfer = TUSB_XFER_BULK}, BULK_MPS, 0},
           {sizeof(tusb_desc_endpoint_t), TUSB_DESC_ENDPOINT, EP_IN, {.xfer = TUSB_XFER_BULK}, BULK_MPS, 0}},
  };
  TEST_ASSERT_EQUAL(BULK_MPS, TUH_EPSIZE_BULK_MAX);
  msch_init();
  TEST_ASSERT_EQUAL(sizeof(desc), msch_open(0, DADDR, &desc.itf, sizeof(desc)));
  TEST_ASSERT_TRUE(msch_set_config(DADDR, 0));

  // enumerate: Get Max LUN, Test Unit Ready, Read Capacity (zeroes)
  memset(enum_buf, 0, sizeof(enum_buf));
  ctrl_xfer.result = XFER_RESULT_SUCCESS;
  ctrl_xfer.complete_cb(&ctrl_xfer);
  complete_csw_passed(complete_cbw());
  const uint32_t tag = complete_cbw();
  complete_xfer();
  complete_csw_passed(tag);
  TEST_ASSERT_TRUE(tuh_msc_mounted(DADDR));

  xfer_count     = 0;
  complete_count = 0;
}

void tearDown(void) {}

static uint8_t pattern(uint32_t i) {
  return (uint8_t) (i * 7 + 1);
}

// run a command on data + 1: on_chunk() plays the device for each data transfer
static void run_unaligned(uint8_t dir, void (*on_chunk)(uint32_t offset)) {
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x1234, .total_bytes = DATA_LEN, .dir = dir};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, data + 1, record_complete, 0));
  const uint8_t *epbuf = xfer.buf; // the CBW is sent from the endpoint buffer
  const uint32_t tag   = complete_cbw();

  uint32_t offset = 0;
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(chunk_len); i++) {
    TEST_ASSERT_EQUAL(2 + i, xfer_count);
    TEST_ASSERT_EQUAL_HEX8(dir == TUSB_DIR_OUT ? EP_OUT : EP_IN, xfer.ep);
    TEST_ASSERT_EQUAL_PTR(epbuf, xfer.buf);
    TEST_ASSERT_EQUAL(chunk_len[i], xfer.len);
    on_chunk(offset);
    offset += chunk_len[i];
    complete_xfer();
  }

  TEST_ASSERT_EQUAL(2 + TU_ARRAY_SIZE(chunk_len), xfer_count);
  TEST_ASSERT_EQUAL(0, complete_count);
  complete_csw_passed(tag);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PASSED, complete_csw.status);
  TEST_ASSERT_EQUAL(0, complete_csw.data_residue);
}

static void assert_data_and_guards(void) {
  TEST_ASSERT_EQUAL_HEX8(0xA5, data[0]);
  for (uint32_t i = 0; i < DATA_LEN; i++) {
    TEST_ASSERT_EQUAL_HEX8(pattern(i), data[1 + i]);
  }
  TEST_ASSERT_EQUAL_HEX8(0xA5, data[1 + DATA_LEN]);
}

static void device_sends(uint32_t offset) {
  for (uint32_t i = 0; i < xfer.len; i++) {
    xfer.buf[i] = pattern(offset + i);
  }
}

static void device_receives(uint32_t offset) {
  TEST_ASSERT_EQUAL_HEX8_ARRAY(data + 1 + offset, xfer.buf, xfer.len);
  memset(xfer.buf, 0, xfer.len); // nothing is copied back
}

void test_msch_unaligned_fs_data_in(void) {
  memset(data, 0xA5, sizeof(data));
  run_unaligned(TUSB_DIR_IN_MASK, device_sends);
  assert_data_and_guards();
}

void test_msch_unaligned_fs_data_out(void) {
  memset(data, 0xA5, sizeof(data));
  for (uint32_t i = 0; i < DATA_LEN; i++) {
    data[1 + i] = pattern(i);
  }
  run_unaligned(TUSB_DIR_OUT, device_receives);
  assert_data_and_guards();
}
