/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "class/usbtmc/usbtmc_device.h"

TEST_SOURCE_FILE("usbtmc_device.c")

enum { EP_OUT = 0x01, EP_IN = 0x81, EP_SIZE = 64, HEADER_LEN = 12 };

static const uint8_t itf_desc[] = {TUD_USBTMC_IF_DESCRIPTOR(0, 2, 0, TUD_USBTMC_PROTOCOL_STD),
                                   TUD_USBTMC_BULK_DESCRIPTORS(EP_OUT, EP_IN, EP_SIZE)};

static const usbtmc_response_capabilities_t capabilities = {.USBTMC_status = USBTMC_STATUS_SUCCESS};

static bool     in_busy, out_busy;
static bool     refuse_in; // the dcd refuses transfers on EP_IN
static unsigned in_count;  // transfers queued on EP_IN
static uint16_t in_len;    // length of the last one
static uint8_t *out_buf;
static uint8_t  ctrl_rsp[24];
static unsigned check_clear_calls;
static uint8_t  check_clear_status;

//--------------------------------------------------------------------+
// Device stack functions called by usbtmc_device.c
//--------------------------------------------------------------------+
bool usbd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_ep) {
  (void)rhport;
  (void)desc_ep;
  return true;
}

bool usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  (void)rhport;
  (void)is_isr;
  if (ep_addr == EP_OUT) {
    out_buf  = buffer;
    out_busy = true;
    return true;
  }
  TEST_ASSERT_EQUAL_HEX8(EP_IN, ep_addr);
  TEST_ASSERT_FALSE_MESSAGE(in_busy, "transfer queued on a busy endpoint");
  if (refuse_in) {
    return false;
  }
  in_busy = true;
  in_len  = total_bytes;
  in_count++;
  return true;
}

bool usbd_edpt_busy(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  return (ep_addr == EP_IN) ? in_busy : out_busy;
}

bool usbd_edpt_claim(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  (void)ep_addr;
  return true;
}

bool usbd_edpt_release(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  (void)ep_addr;
  return true;
}

void usbd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  if (ep_addr == EP_IN) {
    in_busy = false;
  } else {
    out_busy = false;
  }
}

void usbd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  (void)ep_addr;
}

bool tud_control_xfer(uint8_t rhport, const tusb_control_request_t *request, void *buffer, uint16_t len) {
  (void)rhport;
  TEST_ASSERT_LESS_OR_EQUAL(sizeof(ctrl_rsp), len);
  TEST_ASSERT_EQUAL(request->wLength, len);
  memcpy(ctrl_rsp, buffer, len);
  return true;
}

//--------------------------------------------------------------------+
// Application callbacks
//--------------------------------------------------------------------+
const usbtmc_response_capabilities_t *tud_usbtmc_get_capabilities_cb(void) { return &capabilities; }
void tud_usbtmc_open_cb(uint8_t interface_id) {
  (void)interface_id;
  TEST_ASSERT_TRUE(tud_usbtmc_start_bus_read());
}
bool tud_usbtmc_msgBulkOut_start_cb(const usbtmc_msg_request_dev_dep_out *msg) { (void)msg; return true; }
bool tud_usbtmc_msg_data_cb(void *data, size_t len, bool complete) {
  (void)data;
  (void)len;
  (void)complete;
  return true;
}
void tud_usbtmc_bulkOut_clearFeature_cb(void) { (void)tud_usbtmc_start_bus_read(); }
bool tud_usbtmc_msgBulkIn_request_cb(const usbtmc_msg_request_dev_dep_in *request) { (void)request; return true; }
bool tud_usbtmc_msgBulkIn_complete_cb(void) { return tud_usbtmc_start_bus_read(); }
void tud_usbtmc_bulkIn_clearFeature_cb(void) {}
bool tud_usbtmc_initiate_abort_bulk_in_cb(uint8_t *status) { (void)status; return true; }
bool tud_usbtmc_initiate_abort_bulk_out_cb(uint8_t *status) { (void)status; return true; }
bool tud_usbtmc_initiate_clear_cb(uint8_t *status) { *status = USBTMC_STATUS_SUCCESS; return true; }
bool tud_usbtmc_check_abort_bulk_in_cb(usbtmc_check_abort_bulk_rsp_t *rsp) { (void)rsp; return true; }
bool tud_usbtmc_check_abort_bulk_out_cb(usbtmc_check_abort_bulk_rsp_t *rsp) { (void)rsp; return true; }
bool tud_usbtmc_check_clear_cb(usbtmc_get_clear_status_rsp_t *rsp) {
  check_clear_calls++;
  rsp->USBTMC_status = check_clear_status;
  return true;
}

//--------------------------------------------------------------------+
// Host actions
//--------------------------------------------------------------------+
static uint8_t class_request(uint8_t request, uint16_t len) {
  const tusb_control_request_t req = {.bmRequestType = 0xA1, .bRequest = request, .wLength = len};
  TEST_ASSERT_TRUE(usbtmcd_control_xfer_cb(0, CONTROL_STAGE_SETUP, &req));
  return ctrl_rsp[0];
}

static void expect_check_clear(uint8_t status, uint8_t fifo_bytes) {
  TEST_ASSERT_EQUAL_HEX8(status, class_request(USBTMC_bREQUEST_CHECK_CLEAR_STATUS, 2));
  TEST_ASSERT_EQUAL_HEX8(fifo_bytes, ctrl_rsp[1]);
}

static void host_reads_in(void) {
  TEST_ASSERT_TRUE_MESSAGE(in_busy, "nothing queued for the host to read");
  in_busy = false;
  (void)usbtmcd_xfer_cb(0, EP_IN, XFER_RESULT_SUCCESS, in_len);
}

static void host_requests_reply(void) {
  const usbtmc_msg_request_dev_dep_in msg = {
    .header = {.MsgID = USBTMC_MSGID_DEV_DEP_MSG_IN, .bTag = 1, .bTagInverse = 0xFE}, .TransferSize = 2 * EP_SIZE};
  TEST_ASSERT_TRUE(out_busy);
  memcpy(out_buf, &msg, sizeof(msg));
  out_busy = false;
  TEST_ASSERT_TRUE(usbtmcd_xfer_cb(0, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msg)));
}

// A reply longer than one packet, cleared while its first, full packet is queued. The short packet that ends the
// transfer is due once the host has read that one.
static void clear_during_reply(void) {
  static const uint8_t data[2 * EP_SIZE];
  host_requests_reply();
  TEST_ASSERT_TRUE(tud_usbtmc_transmit_dev_msg_data(data, sizeof(data), true, false));
  TEST_ASSERT_EQUAL(EP_SIZE, in_len);
  TEST_ASSERT_EQUAL_HEX8(USBTMC_STATUS_SUCCESS, class_request(USBTMC_bREQUEST_INITIATE_CLEAR, 1));
  expect_check_clear(USBTMC_STATUS_PENDING, 1);
}

void setUp(void) {
  in_busy = out_busy = refuse_in = false;
  in_count           = 0;
  check_clear_calls  = 0;
  check_clear_status = USBTMC_STATUS_SUCCESS;
  usbtmcd_init_cb();
  usbtmcd_reset_cb(0);
  TEST_ASSERT_EQUAL(sizeof(itf_desc),
                    usbtmcd_open_cb(0, (const tusb_desc_interface_t *)itf_desc, sizeof(itf_desc)));
}

void tearDown(void) { (void)usbtmcd_deinit(); }

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
void test_clear_ends_reply_with_short_packet(void) {
  clear_during_reply();
  host_reads_in();
  TEST_ASSERT_EQUAL(2, in_count);
  TEST_ASSERT_EQUAL(0, in_len);
  expect_check_clear(USBTMC_STATUS_PENDING, 1);
  host_reads_in();
  expect_check_clear(USBTMC_STATUS_SUCCESS, 0);
  TEST_ASSERT_EQUAL(2, in_count);
}

// No SUCCESS while the short packet is still to be sent (USBTMC 1.0 Tables 32, 34; #4525 item 4)
void test_refused_clear_short_packet_is_retried_by_check(void) {
  clear_during_reply();
  refuse_in = true;
  host_reads_in();
  expect_check_clear(USBTMC_STATUS_PENDING, 0); // refused again: nothing for the host to read yet
  TEST_ASSERT_EQUAL(0, check_clear_calls);
  refuse_in = false;
  expect_check_clear(USBTMC_STATUS_PENDING, 1);
  TEST_ASSERT_EQUAL(2, in_count);
  TEST_ASSERT_EQUAL(0, in_len);
  expect_check_clear(USBTMC_STATUS_PENDING, 1); // queued once only
  TEST_ASSERT_EQUAL(2, in_count);
  host_reads_in();
  expect_check_clear(USBTMC_STATUS_SUCCESS, 0);
  TEST_ASSERT_EQUAL(1, check_clear_calls);
}

// Another class request must not end the split while the short packet is owed
void test_refused_clear_short_packet_keeps_split_in_progress(void) {
  clear_during_reply();
  refuse_in = true;
  host_reads_in();
  const uint16_t cap_len = sizeof(usbtmc_response_capabilities_t);
  TEST_ASSERT_EQUAL_HEX8(USBTMC_STATUS_SPLIT_IN_PROGRESS, class_request(USBTMC_bREQUEST_GET_CAPABILITIES, cap_len));
  refuse_in = false;
  TEST_ASSERT_EQUAL_HEX8(USBTMC_STATUS_SPLIT_IN_PROGRESS, class_request(USBTMC_bREQUEST_GET_CAPABILITIES, cap_len));
  TEST_ASSERT_EQUAL(2, in_count);
  host_reads_in();
  TEST_ASSERT_EQUAL_HEX8(USBTMC_STATUS_SUCCESS, class_request(USBTMC_bREQUEST_GET_CAPABILITIES, cap_len));
  TEST_ASSERT_EQUAL(1, check_clear_calls);
}

static void host_clears_bulk_in_halt(void) {
  const tusb_control_request_t req = {
    .bmRequestType = 0x02, .bRequest = TUSB_REQ_CLEAR_FEATURE, .wValue = TUSB_REQ_FEATURE_EDPT_HALT, .wIndex = EP_IN};
  TEST_ASSERT_TRUE(usbtmcd_control_xfer_cb(0, CONTROL_STAGE_SETUP, &req));
  TEST_ASSERT_FALSE(in_busy);
}

// CLEAR_FEATURE(Bulk-IN) removes the full packet before the host reads it: nothing to terminate (Table 32 step 4)
void test_clear_feature_removes_unread_full_packet(void) {
  clear_during_reply();
  host_clears_bulk_in_halt();
  expect_check_clear(USBTMC_STATUS_SUCCESS, 0);
  TEST_ASSERT_EQUAL(1, in_count);
}

// The host has read the full packet: the clear still ends with a short one, though CLEAR_FEATURE(Bulk-IN) comes when
// that was refused or not read yet (Tables 17, 32 step 4b)
static void check_clear_feature_keeps_short_packet(bool refused) {
  clear_during_reply();
  refuse_in = refused;
  host_reads_in();
  refuse_in = false;
  TEST_ASSERT_EQUAL(!refused, in_busy);
  host_clears_bulk_in_halt();
  in_count = 0;
  expect_check_clear(USBTMC_STATUS_PENDING, 1);
  TEST_ASSERT_EQUAL(1, in_count);
  TEST_ASSERT_EQUAL(0, in_len);
  host_reads_in();
  expect_check_clear(USBTMC_STATUS_SUCCESS, 0);
  TEST_ASSERT_EQUAL(1, in_count);
}

void test_clear_feature_keeps_refused_short_packet(void) { check_clear_feature_keeps_short_packet(true); }
void test_clear_feature_keeps_unread_short_packet(void) { check_clear_feature_keeps_short_packet(false); }

// A bus reset owes nothing
void test_refused_clear_short_packet_is_dropped_by_bus_reset(void) {
  clear_during_reply();
  refuse_in = true;
  host_reads_in();
  refuse_in = out_busy = false;
  usbtmcd_reset_cb(0);
  TEST_ASSERT_EQUAL(sizeof(itf_desc),
                    usbtmcd_open_cb(0, (const tusb_desc_interface_t *)itf_desc, sizeof(itf_desc)));
  TEST_ASSERT_EQUAL_HEX8(USBTMC_STATUS_SUCCESS, class_request(USBTMC_bREQUEST_INITIATE_CLEAR, 1));
  expect_check_clear(USBTMC_STATUS_SUCCESS, 0);
  TEST_ASSERT_EQUAL(1, in_count);
}
