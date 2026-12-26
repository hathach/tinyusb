/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("hid_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

enum { EP_HID_IN = 0x81 };
enum { REPORT_ID = 3 };

static const uint8_t desc_report[] = { TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(REPORT_ID)) };

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN)
static const uint8_t desc_config[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, CONFIG_TOTAL_LEN, 0, 100),
  TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, sizeof(desc_report), EP_HID_IN, CFG_TUD_HID_EP_BUFSIZE, 10)
};

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_config; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }
const uint8_t* tud_hid_descriptor_report_cb(uint8_t instance) { (void) instance; return desc_report; }

static const uint8_t report_payload[] = { 0x11, 0x22, 0x33, 0x44 };
static uint16_t get_report_ret;
static uint8_t get_report_id;
static uint16_t get_report_reqlen;

static uint8_t in_report[CFG_TUD_HID_EP_BUFSIZE]; // last report queued on the IN endpoint
static uint16_t in_report_len;

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t* buffer,
                               uint16_t reqlen) {
  (void) instance; (void) report_type;
  get_report_id = report_id;
  get_report_reqlen = reqlen;
  memcpy(buffer, report_payload, get_report_ret);
  return get_report_ret;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const* buffer,
                           uint16_t bufsize) {
  (void) instance; (void) report_id; (void) report_type; (void) buffer; (void) bufsize;
}

static const tusb_control_request_t req_get_report = {
  .bmRequestType = 0xA1, .bRequest = HID_REQ_CONTROL_GET_REPORT,
  .wValue = (HID_REPORT_TYPE_INPUT << 8) | REPORT_ID, .wIndex = 0, .wLength = 16 };

void setUp(void) {
  ep0_test_init();
  get_report_ret = 0;
  get_report_id = 0;
  get_report_reqlen = 0;
  in_report_len = 0;
  host_bus_reset();
  host_set_config(1);
}

void tearDown(void) {}

//--------------------------------------------------------------------+
// FIFO transfer default (project.yml leaves CFG_TUD_EDPT_XFER_FIFO unset)
//--------------------------------------------------------------------+

// HID (and MSC) move linear buffers only: with a dedicated hardware FIFO the default leaves FIFO transfers and the
// tu_fifo <-> hardware FIFO copies out, while the linear hardware FIFO API stays
void test_edpt_xfer_fifo_default_off_without_fifo_class(void) {
  TEST_ASSERT_EQUAL(0, CFG_TUD_MSC);
  TEST_ASSERT_EQUAL(1, CFG_TUD_EDPT_DEDICATED_HWFIFO);
  TEST_ASSERT_EQUAL(0, CFG_TUD_EDPT_XFER_FIFO);
  TEST_ASSERT_EQUAL(0, CFG_TUSB_FIFO_HWFIFO_XFER);
  TEST_ASSERT_EQUAL(1, CFG_TUSB_FIFO_HWFIFO_API);
}

// with FIFO transfers compiled out usbd_edpt_xfer_fifo() refuses: the DCD is never reached (the mock fails on an
// unexpected dcd_edpt_xfer_fifo() call), the endpoint is not left busy and the FIFO keeps its data
void test_edpt_xfer_fifo_refused_when_compiled_out(void) {
  TU_FIFO_DEF(ff, 16, false);
  const uint8_t data[] = { 0x01, 0x02, 0x03, 0x04 };
  TEST_ASSERT_EQUAL(sizeof(data), tu_fifo_write_n(&ff, data, sizeof(data)));

  TEST_ASSERT_FALSE(usbd_edpt_busy(0, EP_HID_IN));
  TEST_ASSERT_FALSE(usbd_edpt_xfer_fifo(0, EP_HID_IN, &ff, sizeof(data), false));
  TEST_ASSERT_FALSE(usbd_edpt_busy(0, EP_HID_IN));
  TEST_ASSERT_EQUAL(sizeof(data), tu_fifo_count(&ff));
}

// the linear hardware FIFO copies still work with FIFO transfers compiled out
void test_hwfifo_linear_copies_without_fifo_xfer(void) {
  static const tu_hwfifo_access_t access_32 = { .data_stride = 4, .param = 0 };
  static const tu_hwfifo_access_t access_16 = { .data_stride = 2, .param = 0 };
  const uint8_t src[] = { 0x11, 0x22, 0x33, 0x44, 0x55 };

  // fixed address register: each word lands on the same register, the odd tail is zero padded
  volatile uint32_t reg32 = 0;
  tu_hwfifo_write(&reg32, src, 4, &access_32);
  TEST_ASSERT_EQUAL_HEX32(tu_unaligned_read32(src), reg32);
  tu_hwfifo_write(&reg32, src, 5, &access_32);
  const uint8_t tail32[4] = { 0x55, 0, 0, 0 };
  TEST_ASSERT_EQUAL_HEX32(tu_unaligned_read32(tail32), reg32);

  volatile uint16_t reg16 = 0;
  tu_hwfifo_write(&reg16, src, 3, &access_16);
  const uint8_t tail16[2] = { 0x33, 0 };
  TEST_ASSERT_EQUAL_HEX16(tu_unaligned_read16(tail16), reg16);

  // reads repeat the register, the odd tail takes its low-address bytes
  uint8_t dest[7];
  memset(dest, 0xEE, sizeof(dest));
  reg32 = tu_unaligned_read32(src);
  tu_hwfifo_read(&reg32, dest, 6, &access_32);
  const uint8_t expect32[7] = { 0x11, 0x22, 0x33, 0x44, 0x11, 0x22, 0xEE };
  TEST_ASSERT_EQUAL_HEX8_ARRAY(expect32, dest, sizeof(dest));

  memset(dest, 0xEE, sizeof(dest));
  reg16 = tu_unaligned_read16(src + 2);
  tu_hwfifo_read(&reg16, dest, 3, &access_16);
  const uint8_t expect16[7] = { 0x33, 0x44, 0x33, 0xEE, 0xEE, 0xEE, 0xEE };
  TEST_ASSERT_EQUAL_HEX8_ARRAY(expect16, dest, sizeof(dest));
}

// a zero-length report stalls rather than send the report ID byte alone
void test_get_report_zero_length_stalls(void) {
  get_report_ret = 0;
  const unsigned queued = ep0_count;
  host_setup_stalled(&req_get_report);
  TEST_ASSERT_EQUAL(REPORT_ID, get_report_id);
  TEST_ASSERT_EQUAL(queued, ep0_count); // no data stage
}

void test_get_report_prefixes_report_id(void) {
  get_report_ret = sizeof(report_payload);
  host_setup_ok(&req_get_report);
  TEST_ASSERT_EQUAL(REPORT_ID, get_report_id);
  TEST_ASSERT_EQUAL(req_get_report.wLength - 1, get_report_reqlen);

  const ep0_xfer_t* x = host_complete_ep0(EP_CTRL_IN, 1 + sizeof(report_payload));
  TEST_ASSERT_EQUAL_HEX8(REPORT_ID, x->data[0]);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(report_payload, x->data + 1, sizeof(report_payload));
  host_complete_ep0(EP_CTRL_OUT, 0);
}

//--------------------------------------------------------------------+
// tud_hid_n_report()
//--------------------------------------------------------------------+
static bool hid_in_xfer(uint8_t rhport, uint8_t ep, uint8_t* buf, uint16_t len, bool is_isr, int n) {
  (void) rhport; (void) is_isr; (void) n;
  TEST_ASSERT_EQUAL_HEX8(EP_HID_IN, ep);
  TEST_ASSERT_LESS_OR_EQUAL(sizeof(in_report), len);
  memcpy(in_report, buf, len);
  in_report_len = len;
  return true;
}

// a report that does not fit, or is NULL with a nonzero length, is refused and leaves the IN endpoint free for the
// next one (#2087)
void test_refused_report_leaves_endpoint_free(void) {
  static const uint8_t report[CFG_TUD_HID_EP_BUFSIZE + 1] = { 0x5A, 0xA5 };
  dcd_edpt_xfer_Stub(hid_in_xfer);

  TEST_ASSERT_FALSE(tud_hid_report(0, report, sizeof(report)));
  TEST_ASSERT_FALSE(tud_hid_report(REPORT_ID, report, CFG_TUD_HID_EP_BUFSIZE)); // no room for the report ID
  TEST_ASSERT_FALSE(tud_hid_report(REPORT_ID, report, UINT16_MAX)); // length + report ID must not wrap
  TEST_ASSERT_FALSE(tud_hid_report(0, NULL, 1));
  TEST_ASSERT_EQUAL(0, in_report_len);

  TEST_ASSERT_TRUE(tud_hid_report(REPORT_ID, report, CFG_TUD_HID_EP_BUFSIZE - 1));
  TEST_ASSERT_EQUAL(CFG_TUD_HID_EP_BUFSIZE, in_report_len);
  TEST_ASSERT_EQUAL_HEX8(REPORT_ID, in_report[0]);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(report, in_report + 1, CFG_TUD_HID_EP_BUFSIZE - 1);
}

// before the interface is opened its endpoint address is 0, which is EP0 OUT (#249)
void test_report_before_mount_leaves_ep0_alone(void) {
  host_bus_reset();
  const unsigned queued = ep0_count;
  TEST_ASSERT_FALSE(tud_hid_report(0, report_payload, sizeof(report_payload)));
  TEST_ASSERT_EQUAL(queued, ep0_count);
  TEST_ASSERT_TRUE(usbd_edpt_claim(0, EP_CTRL_OUT)); // not left claimed
}
