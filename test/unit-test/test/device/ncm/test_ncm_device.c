/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// NTB placement checks of the NCM OUT path: an NTB is received through netd_xfer_cb() and its datagrams reach
// tud_network_recv_cb() only when its NTH16, NDP16 and datagram pointers pass validation (NCM 1.0 3.2-3.3).

#include <string.h>

#include "unity.h"

#define NCM_DEVICE_TEST_FIXTURE
#include "ncm_device_test.h"

TEST_SOURCE_FILE("ncm_device.c")

enum {
  NTH16_LEN   = sizeof(nth16_t),
  NDP16_INDEX = 0x0C,                                       // right after the NTH16
  NDP16_LEN   = sizeof(ndp16_t) + 2 * sizeof(ndp16_datagram_t), // one datagram and the terminating null entry
  DG_INDEX    = 0x20,                                       // past the NDP16, 4-byte aligned
  DG_LEN      = 60,
  NTB_LEN     = DG_INDEX + DG_LEN,
};

static uint16_t recv_count;
static const uint8_t *recv_src;
static uint16_t recv_size;

//--------------------------------------------------------------------+
// application stubs
//--------------------------------------------------------------------+
bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
  recv_count++;
  recv_src  = src;
  recv_size = size;
  return true;
}

//--------------------------------------------------------------------+
// helpers
//--------------------------------------------------------------------+
static void put_u16(uint16_t offset, uint16_t value) {
  out_buf[offset]     = TU_U16_LOW(value);
  out_buf[offset + 1] = TU_U16_HIGH(value);
}

static void put_u32(uint16_t offset, uint32_t value) {
  put_u16(offset, (uint16_t) value);
  put_u16(offset + 2, (uint16_t) (value >> 16));
}

static void set_datagram(uint16_t index, uint16_t length) {
  put_u16(NDP16_INDEX + sizeof(ndp16_t), index);
  put_u16(NDP16_INDEX + sizeof(ndp16_t) + 2, length);
}

// point the NTH16 at an NDP16 of ndp_len bytes at ndp_index whose only datagram is dg_index/dg_len
static void put_ndp16(uint16_t ndp_index, uint16_t ndp_len, uint16_t dg_index, uint16_t dg_len) {
  put_u16(10, ndp_index);
  memset(out_buf + ndp_index, 0, ndp_len);
  put_u32(ndp_index, NDP16_SIGNATURE_NCM0);
  put_u16(ndp_index + 4, ndp_len);
  put_u16(ndp_index + sizeof(ndp16_t), dg_index);
  put_u16(ndp_index + sizeof(ndp16_t) + 2, dg_len);
}

// a valid NTB of NTB_LEN bytes: NTH16, NDP16 at NDP16_INDEX, one datagram at DG_INDEX
static void build_ntb(void) {
  memset(out_buf, 0, NTB_LEN);
  put_u32(0, NTH16_SIGNATURE);
  put_u16(4, NTH16_LEN);
  put_u16(8, NTB_LEN); // wBlockLength
  put_ndp16(NDP16_INDEX, NDP16_LEN, DG_INDEX, DG_LEN);
}

static void set_block_length(uint16_t value) {
  put_u16(8, value);
}

static void receive(uint32_t len) {
  TEST_ASSERT_TRUE(netd_xfer_cb(0, EP_OUT, XFER_RESULT_SUCCESS, len));
}

//--------------------------------------------------------------------+
// setup
//--------------------------------------------------------------------+
void setUp(void) {
  out_buf    = NULL;
  in_count   = 0;
  recv_count = 0;
  recv_src   = NULL;
  recv_size  = 0;
  netd_init();

  activate();
  TEST_ASSERT_NOT_NULL(out_buf);
  build_ntb();
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// tests
//--------------------------------------------------------------------+
void test_valid_ntb_accepted(void) {
  const uint8_t *ntb = out_buf;
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(1, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb + DG_INDEX, recv_src);
  TEST_ASSERT_EQUAL(DG_LEN, recv_size);
}

void test_datagram_inside_nth16_rejected(void) {
  // the NDP16 moves to DG_INDEX so that the datagram at [4,18) overlaps only the NTH16
  put_ndp16(DG_INDEX, NDP16_LEN, 4, 14);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(0, recv_count);
}

void test_datagram_overlapping_ndp16_rejected(void) {
  set_datagram(NDP16_INDEX + 4, DG_LEN);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(0, recv_count);
}

void test_datagram_past_block_length_rejected(void) {
  // the transfer carries the whole datagram, but the NTB ends before it
  set_block_length(NTB_LEN - 4);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(0, recv_count);
}

void test_ndp16_past_block_length_rejected(void) {
  // a 24-byte NDP16 (two trailing null entries) at 28 ends at 52, past a 44-byte NTB but within the transfer; the
  // datagram at [12,26) fits the NTB
  put_ndp16(28, 24, NTH16_LEN, 14);
  set_block_length(44);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(0, recv_count);
}

void test_zero_block_length_bounded_by_transfer(void) {
  set_block_length(0);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(1, recv_count);
  TEST_ASSERT_EQUAL(DG_LEN, recv_size);
}

void test_zero_block_length_datagram_past_transfer_rejected(void) {
  set_block_length(0);
  receive(NTB_LEN - 4);
  TEST_ASSERT_EQUAL(0, recv_count);
}

void test_runt_datagram_rejected(void) {
  set_datagram(DG_INDEX, 13);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(0, recv_count);
}

void test_minimum_ethernet_datagram_accepted(void) {
  set_datagram(DG_INDEX, 14);
  receive(NTB_LEN);
  TEST_ASSERT_EQUAL(1, recv_count);
  TEST_ASSERT_EQUAL(14, recv_size);
}

void test_rejected_ntb_rearms_reception(void) {
  set_datagram(DG_INDEX, 13);
  out_buf = NULL;
  receive(NTB_LEN);
  TEST_ASSERT_NOT_NULL(out_buf);
}

// the host lowers dwNtbInMaxSize to a multiple of the 512-byte wMaxPacketSize
static void set_ntb_input_size(uint32_t size) {
  const tusb_control_request_t request = {
    .bmRequestType_bit = {.recipient = TUSB_REQ_RCPT_INTERFACE, .type = TUSB_REQ_TYPE_CLASS, .direction = TUSB_DIR_OUT},
    .bRequest          = NCM_SET_NTB_INPUT_SIZE,
    .wValue            = 0,
    .wIndex            = ITF_NUM,
    .wLength           = 4,
  };
  TEST_ASSERT_TRUE(netd_control_xfer_cb(0, CONTROL_STAGE_SETUP, &request));
  memcpy(control_buf, &size, sizeof(size));
  TEST_ASSERT_TRUE(netd_control_xfer_cb(0, CONTROL_STAGE_DATA, &request));
}

static void complete_in(uint32_t len) {
  TEST_ASSERT_TRUE(netd_xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, len));
}

void test_in_ntb_of_whole_packets_ends_with_zlp(void) {
  complete_in(1536);
  TEST_ASSERT_EQUAL(1, in_count);
  TEST_ASSERT_EQUAL(0, in_len);
}

void test_in_ntb_of_max_size_has_no_zlp(void) {
  set_ntb_input_size(2048);
  complete_in(2048);
  TEST_ASSERT_EQUAL(0, in_count);
}

void test_short_or_empty_in_transfer_has_no_zlp(void) {
  complete_in(1535);
  TEST_ASSERT_EQUAL(0, in_count);
  complete_in(0);
  TEST_ASSERT_EQUAL(0, in_count);
}
