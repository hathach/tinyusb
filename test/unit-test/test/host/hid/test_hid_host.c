/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"
#include "hid_host_test.h"

TEST_SOURCE_FILE("hid_host.c")

enum {
  HID_DEV_ADDR = 1,
  HID_ITF_NUM  = 2, // nonzero, so it differs from the interface index (0)
  HID_EP_IN    = 0x81,
  HID_EP_SIZE  = 8,
};

#define TEST_HID_ITF_DESC                                                                                    \
  9, TUSB_DESC_INTERFACE, HID_ITF_NUM, 0, 1, TUSB_CLASS_HID, HID_SUBCLASS_BOOT, HID_ITF_PROTOCOL_KEYBOARD, 0

#define TEST_HID_DESC       9, HID_DESC_TYPE_HID, U16_TO_U8S_LE(0x0111), 0, 1, HID_DESC_TYPE_REPORT, U16_TO_U8S_LE(63)

#define TEST_HID_EP_IN_DESC 7, TUSB_DESC_ENDPOINT, HID_EP_IN, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(HID_EP_SIZE), 10

// Boot keyboard: interface, HID descriptor and one interrupt IN endpoint
static const uint8_t hid_itf_desc[] = {TEST_HID_ITF_DESC, TEST_HID_DESC, TEST_HID_EP_IN_DESC};

static uint8_t *edpt_xfer_buffer; // buffer the driver queued on the IN endpoint

static uint8_t        report_cb_count;
static uint8_t        report_cb_daddr;
static uint8_t        report_cb_idx;
static const uint8_t *report_cb_report;
static uint16_t       report_cb_len;

static uint8_t       failed_cb_count;
static uint8_t       failed_cb_daddr;
static uint8_t       failed_cb_idx;
static xfer_result_t failed_cb_result;

// last control request the driver queued, to complete it by hand
static tusb_control_request_t ctrl_setup;
static tuh_xfer_cb_t          ctrl_complete_cb;
static uintptr_t              ctrl_user_data;

static uint8_t        mount_cb_count;
static const uint8_t *mount_cb_desc;
static uint16_t       mount_cb_len;

static uint8_t config_complete_count;
static uint8_t config_complete_itf;

static bool ctrl_xfer_reject; // control requests fail to queue, as when usbh's pending queue is full
static uint8_t enum_buf[64];

//--------------------------------------------------------------------+
// Host stack functions called by hid_host.c
//--------------------------------------------------------------------+
bool tuh_edpt_open(uint8_t daddr, const tusb_desc_endpoint_t *desc_ep) {
  (void)daddr;
  (void)desc_ep;
  return true;
}

bool tuh_edpt_abort_xfer(uint8_t daddr, uint8_t ep_addr) {
  (void)daddr;
  (void)ep_addr;
  return true;
}

bool tuh_control_xfer(tuh_xfer_t *xfer) {
  if (ctrl_xfer_reject) {
    return false;
  }
  ctrl_setup       = *xfer->setup;
  ctrl_complete_cb = xfer->complete_cb;
  ctrl_user_data   = xfer->user_data;
  return true;
}

bool tuh_descriptor_get_hid_report(uint8_t daddr, uint8_t itf_num, uint8_t desc_type, uint8_t index, void *buffer,
                                   uint16_t len, tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  TEST_ASSERT_EQUAL(HID_DEV_ADDR, daddr);
  TEST_ASSERT_EQUAL(HID_ITF_NUM, itf_num);
  TEST_ASSERT_EQUAL(0, index);
  TEST_ASSERT_EQUAL_PTR(usbh_get_enum_buf(), buffer);
  if (ctrl_xfer_reject) {
    return false;
  }
  ctrl_setup = (tusb_control_request_t){
    .bmRequestType = 0x81, // IN, standard, interface
    .bRequest      = TUSB_REQ_GET_DESCRIPTOR,
    .wValue        = tu_htole16(TU_U16(desc_type, index)),
    .wIndex        = tu_htole16(itf_num),
    .wLength       = tu_htole16(len)};
  ctrl_complete_cb = complete_cb;
  ctrl_user_data   = user_data;
  return true;
}

uint8_t *usbh_get_enum_buf(void) {
  return enum_buf;
}

static bool device_connected; // false once usbh starts removing the device, ahead of its class close

bool tuh_connected(uint8_t daddr) {
  (void) daddr;
  return device_connected;
}

void usbh_driver_set_config_complete(uint8_t dev_addr, uint8_t itf_num) {
  TEST_ASSERT_EQUAL(HID_DEV_ADDR, dev_addr);
  config_complete_count++;
  config_complete_itf = itf_num;
}

bool usbh_edpt_claim(uint8_t dev_addr, uint8_t ep_addr) {
  (void)dev_addr;
  (void)ep_addr;
  return true;
}

bool usbh_edpt_release(uint8_t dev_addr, uint8_t ep_addr) {
  (void)dev_addr;
  (void)ep_addr;
  return true;
}

bool usbh_edpt_busy(uint8_t dev_addr, uint8_t ep_addr) {
  (void)dev_addr;
  (void)ep_addr;
  return false;
}

bool usbh_edpt_xfer_with_callback(uint8_t dev_addr, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes,
                                  tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  (void)dev_addr;
  (void)total_bytes;
  (void)complete_cb;
  (void)user_data;
  if (ep_addr == HID_EP_IN) {
    edpt_xfer_buffer = buffer;
  }
  return true;
}

//--------------------------------------------------------------------+
// Application callback
//--------------------------------------------------------------------+
void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t idx, const uint8_t *report_desc, uint16_t desc_len) {
  TEST_ASSERT_EQUAL(HID_DEV_ADDR, dev_addr);
  TEST_ASSERT_EQUAL(0, idx);
  mount_cb_count++;
  mount_cb_desc = report_desc;
  mount_cb_len  = desc_len;
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t idx, const uint8_t *report, uint16_t len) {
  report_cb_count++;
  report_cb_daddr  = dev_addr;
  report_cb_idx    = idx;
  report_cb_report = report;
  report_cb_len    = len;
}

void tuh_hid_report_failed_cb(uint8_t dev_addr, uint8_t idx, xfer_result_t result) {
  failed_cb_count++;
  failed_cb_daddr  = dev_addr;
  failed_cb_idx    = idx;
  failed_cb_result = result;
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
void setUp(void) {
  device_connected = true;
  edpt_xfer_buffer = NULL;
  report_cb_count  = 0;
  report_cb_daddr  = 0;
  report_cb_idx    = TUSB_INDEX_INVALID_8;
  report_cb_report = NULL;
  report_cb_len    = 0xFFFF;
  failed_cb_count  = 0;
  failed_cb_daddr  = 0;
  failed_cb_idx    = TUSB_INDEX_INVALID_8;
  failed_cb_result = XFER_RESULT_SUCCESS;
  ctrl_complete_cb = NULL;
  ctrl_user_data   = 0;
  mount_cb_count   = 0;
  mount_cb_desc    = NULL;
  mount_cb_len     = 0xFFFF;
  config_complete_count = 0;
  config_complete_itf   = TUSB_INDEX_INVALID_8;
  ctrl_xfer_reject      = false;

  TEST_ASSERT_TRUE(hidh_init());
  TEST_ASSERT_EQUAL(sizeof(hid_itf_desc),
                    hidh_open(0, HID_DEV_ADDR, (const tusb_desc_interface_t *)hid_itf_desc, sizeof(hid_itf_desc)));

  // queue the IN transfer the way an application does
  TEST_ASSERT_TRUE(tuh_hid_receive_report(HID_DEV_ADDR, 0));
  TEST_ASSERT_NOT_NULL(edpt_xfer_buffer);
}

void tearDown(void) {
  hidh_close(HID_DEV_ADDR);
}

void test_hidh_report_received(void) {
  const uint8_t report[HID_EP_SIZE] = {0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
  memcpy(edpt_xfer_buffer, report, sizeof(report)); // what the HCD writes

  TEST_ASSERT_TRUE(hidh_xfer_cb(HID_DEV_ADDR, HID_EP_IN, XFER_RESULT_SUCCESS, sizeof(report)));

  TEST_ASSERT_EQUAL(1, report_cb_count);
  TEST_ASSERT_EQUAL(0, failed_cb_count);
  TEST_ASSERT_EQUAL(HID_DEV_ADDR, report_cb_daddr);
  TEST_ASSERT_EQUAL(0, report_cb_idx);
  TEST_ASSERT_EQUAL_PTR(edpt_xfer_buffer, report_cb_report);
  TEST_ASSERT_EQUAL(sizeof(report), report_cb_len);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(report, report_cb_report, sizeof(report));
}

// Some devices send zero-length reports: a successful transfer of 0 bytes still passes the buffer
void test_hidh_report_received_zero_length(void) {
  TEST_ASSERT_TRUE(hidh_xfer_cb(HID_DEV_ADDR, HID_EP_IN, XFER_RESULT_SUCCESS, 0));

  TEST_ASSERT_EQUAL(1, report_cb_count);
  TEST_ASSERT_EQUAL_PTR(edpt_xfer_buffer, report_cb_report);
  TEST_ASSERT_EQUAL(0, report_cb_len);
}

// A failed transfer is no report: tuh_hid_report_failed_cb() gets its result, tuh_hid_report_received_cb() nothing,
// so neither a stale buffer nor a zero length reaches the application as data
void test_hidh_report_failed(void) {
  const xfer_result_t results[] = {XFER_RESULT_FAILED, XFER_RESULT_STALLED, XFER_RESULT_TIMEOUT, XFER_RESULT_ABORTED};

  for (uint8_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    TEST_ASSERT_TRUE(hidh_xfer_cb(HID_DEV_ADDR, HID_EP_IN, results[i], 0));

    TEST_ASSERT_EQUAL(0, report_cb_count);
    TEST_ASSERT_EQUAL(i + 1, failed_cb_count);
    TEST_ASSERT_EQUAL(HID_DEV_ADDR, failed_cb_daddr);
    TEST_ASSERT_EQUAL(0, failed_cb_idx);
    TEST_ASSERT_EQUAL(results[i], failed_cb_result);
  }
}

// Complete the control request the driver queued last with the given result and data stage length
static void complete_ctrl_xfer_len(xfer_result_t result, uint32_t actual_len) {
  TEST_ASSERT_NOT_NULL(ctrl_complete_cb);
  tuh_xfer_t xfer = {
    .daddr      = HID_DEV_ADDR,
    .ep_addr    = 0,
    .result     = result,
    .setup      = &ctrl_setup,
    .actual_len = actual_len,
    .user_data  = ctrl_user_data,
  };
  ctrl_complete_cb(&xfer);
}

// Complete the control request the driver queued last: a success transfers the whole data stage
static void complete_ctrl_xfer(xfer_result_t result) {
  complete_ctrl_xfer_len(result, (result == XFER_RESULT_SUCCESS) ? tu_le16toh(ctrl_setup.wLength) : 0);
}

// Run set_config through SET_IDLE and SET_PROTOCOL up to the queued report descriptor request
static void set_config_to_report_desc(void) {
  hidh_set_config(HID_DEV_ADDR, HID_ITF_NUM);
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_IDLE, ctrl_setup.bRequest);
  complete_ctrl_xfer(XFER_RESULT_STALLED); // SET_IDLE is optional
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_PROTOCOL, ctrl_setup.bRequest);
  complete_ctrl_xfer(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(TUSB_REQ_GET_DESCRIPTOR, ctrl_setup.bRequest);
  TEST_ASSERT_EQUAL(0, config_complete_count);
}

// Interface mounted without a report descriptor and its enumeration step completed
static void assert_mounted_without_report_desc(void) {
  TEST_ASSERT_EQUAL(1, mount_cb_count);
  TEST_ASSERT_NULL(mount_cb_desc);
  TEST_ASSERT_EQUAL(0, mount_cb_len);
  TEST_ASSERT_EQUAL(1, config_complete_count);
  TEST_ASSERT_EQUAL(HID_ITF_NUM, config_complete_itf);
}

void test_hidh_set_config_report_desc(void) {
  set_config_to_report_desc();
  complete_ctrl_xfer(XFER_RESULT_SUCCESS);

  TEST_ASSERT_EQUAL(1, mount_cb_count);
  TEST_ASSERT_NOT_NULL(mount_cb_desc);
  TEST_ASSERT_EQUAL_PTR(usbh_get_enum_buf(), mount_cb_desc);
  TEST_ASSERT_EQUAL(63, mount_cb_len);
  TEST_ASSERT_EQUAL(1, config_complete_count);
  TEST_ASSERT_EQUAL(HID_ITF_NUM, config_complete_itf);
}

// A device returning less than wReportLength: only the bytes it sent reach the application, not the stale rest of
// the enumeration buffer
void test_hidh_set_config_report_desc_short(void) {
  set_config_to_report_desc();
  TEST_ASSERT_EQUAL(63, tu_le16toh(ctrl_setup.wLength));
  complete_ctrl_xfer_len(XFER_RESULT_SUCCESS, 20);

  TEST_ASSERT_EQUAL(1, mount_cb_count);
  TEST_ASSERT_EQUAL_PTR(usbh_get_enum_buf(), mount_cb_desc);
  TEST_ASSERT_EQUAL(20, mount_cb_len);
  TEST_ASSERT_EQUAL(1, config_complete_count);
}

// A failed report descriptor request mounts the interface without a descriptor, so enumeration still completes
void test_hidh_set_config_report_desc_failed(void) {
  const xfer_result_t results[] = {XFER_RESULT_FAILED, XFER_RESULT_STALLED, XFER_RESULT_TIMEOUT};

  for (uint8_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    set_config_to_report_desc();
    complete_ctrl_xfer(results[i]);

    assert_mounted_without_report_desc();

    mount_cb_count        = 0;
    config_complete_count = 0;
  }
}

// A request that fails to queue gets no completion callback: the interface mounts without a descriptor right away
void test_hidh_set_config_report_desc_rejected(void) {
  hidh_set_config(HID_DEV_ADDR, HID_ITF_NUM);
  complete_ctrl_xfer(XFER_RESULT_STALLED); // SET_IDLE
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_PROTOCOL, ctrl_setup.bRequest);
  ctrl_xfer_reject = true;
  complete_ctrl_xfer(XFER_RESULT_SUCCESS);

  assert_mounted_without_report_desc();
}

void test_hidh_set_config_set_protocol_rejected(void) {
  hidh_set_config(HID_DEV_ADDR, HID_ITF_NUM);
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_IDLE, ctrl_setup.bRequest);
  ctrl_xfer_reject = true;
  complete_ctrl_xfer(XFER_RESULT_STALLED); // SET_IDLE completes, SET_PROTOCOL fails to queue

  assert_mounted_without_report_desc();
}

void test_hidh_set_config_set_idle_rejected(void) {
  ctrl_xfer_reject = true;
  hidh_set_config(HID_DEV_ADDR, HID_ITF_NUM);

  assert_mounted_without_report_desc();
}

// SET_IDLE accepted, then FAILED (usbh reports a request the HCD refused this way): enumeration goes on to SET_PROTOCOL
void test_hidh_set_config_set_idle_failed_continues(void) {
  hidh_set_config(HID_DEV_ADDR, HID_ITF_NUM);
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_IDLE, ctrl_setup.bRequest);
  complete_ctrl_xfer(XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_PROTOCOL, ctrl_setup.bRequest);
  complete_ctrl_xfer(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(TUSB_REQ_GET_DESCRIPTOR, ctrl_setup.bRequest);

  complete_ctrl_xfer(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, mount_cb_count);
  TEST_ASSERT_EQUAL_PTR(usbh_get_enum_buf(), mount_cb_desc);
  TEST_ASSERT_EQUAL(63, mount_cb_len);
  TEST_ASSERT_EQUAL(1, config_complete_count);
  TEST_ASSERT_EQUAL(HID_ITF_NUM, config_complete_itf);
}

// SET_PROTOCOL accepted, then FAILED: enumeration goes on to the report descriptor, the protocol left as it was
void test_hidh_set_config_set_protocol_failed_continues(void) {
  hidh_set_config(HID_DEV_ADDR, HID_ITF_NUM);
  complete_ctrl_xfer(XFER_RESULT_STALLED); // SET_IDLE
  TEST_ASSERT_EQUAL(HID_REQ_CONTROL_SET_PROTOCOL, ctrl_setup.bRequest);
  TEST_ASSERT_EQUAL(HID_PROTOCOL_BOOT, tu_le16toh(ctrl_setup.wValue));
  complete_ctrl_xfer(XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(TUSB_REQ_GET_DESCRIPTOR, ctrl_setup.bRequest);
  TEST_ASSERT_EQUAL(HID_PROTOCOL_REPORT, tuh_hid_get_protocol(HID_DEV_ADDR, 0));

  complete_ctrl_xfer(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, mount_cb_count);
  TEST_ASSERT_EQUAL_PTR(usbh_get_enum_buf(), mount_cb_desc);
  TEST_ASSERT_EQUAL(63, mount_cb_len);
  TEST_ASSERT_EQUAL(1, config_complete_count);
  TEST_ASSERT_EQUAL(HID_ITF_NUM, config_complete_itf);
  TEST_ASSERT_EQUAL(HID_PROTOCOL_REPORT, tuh_hid_get_protocol(HID_DEV_ADDR, 0));
}

// An END_COLLECTION without a matching COLLECTION must be ignored, not wrap the depth counter
void test_hid_parse_report_descriptor_unbalanced_end_collection(void) {
  static const uint8_t desc[] = {
    0xC0,       // END_COLLECTION, stray: depth is already 0
    0x05, 0x01, // USAGE_PAGE (Generic Desktop)
    0x09, 0x02, // USAGE (Mouse)
    0xA1, 0x01, // COLLECTION (Application)
    0x85, 0x01, //   REPORT_ID (1)
    0xC0,       // END_COLLECTION
  };
  tuh_hid_report_info_t info[2];

  TEST_ASSERT_EQUAL_UINT8(1, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_UINT8(1, info[0].report_id);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_DESKTOP_MOUSE, info[0].usage);
}

// A long item is skipped whole: its data must not be parsed as items
void test_hid_parse_report_descriptor_long_item(void) {
  static const uint8_t desc[] = {
    0xFE, 0x02, 0xF0, // long item, bDataSize 2, bLongItemTag 0xF0
    0xA1, 0x01,       //   its data, reads as COLLECTION (Application) if parsed as an item
    0x05, 0x01,       // USAGE_PAGE (Generic Desktop)
    0x09, 0x02,       // USAGE (Mouse)
    0xA1, 0x01,       // COLLECTION (Application)
    0x85, 0x01,       //   REPORT_ID (1)
    0xC0,             // END_COLLECTION
  };
  tuh_hid_report_info_t info[2];

  TEST_ASSERT_EQUAL_UINT8(1, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_UINT8(1, info[0].report_id);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_DESKTOP_MOUSE, info[0].usage);
}

// A long item whose data runs past the descriptor ends parsing without reading beyond it
void test_hid_parse_report_descriptor_long_item_truncated(void) {
  static const uint8_t desc[] = {
    0xFE, 0x10, 0xF0, // long item claiming 16 data bytes, only 2 follow
    0xA1, 0x01,
  };
  tuh_hid_report_info_t info[2];

  TEST_ASSERT_EQUAL_UINT8(0, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
}

// 256 nested collections keep their full depth: the counter neither wraps to 0 nor closes the report one level early
void test_hid_parse_report_descriptor_collection_depth_overflow(void) {
  enum { NEST = 256 };
  static uint8_t desc[4 + 2 * NEST + 2 + 3 + (NEST - 1) + 2 + 1 + 1];
  uint16_t       n = 0;

  desc[n++] = 0x05; desc[n++] = 0x01; // USAGE_PAGE (Generic Desktop)
  desc[n++] = 0x09; desc[n++] = 0x02; // USAGE (Mouse)
  for (uint16_t i = 0; i < NEST; i++) {
    desc[n++] = 0xA1; desc[n++] = 0x00; // COLLECTION (Physical)
  }
  desc[n++] = 0x85; desc[n++] = 0x01;                   // REPORT_ID (1)
  desc[n++] = 0x06; desc[n++] = 0x00; desc[n++] = 0xFF; // USAGE_PAGE (Vendor 0xFF00), nested: too late for this report
  for (uint16_t i = 0; i < NEST - 1; i++) {
    desc[n++] = 0xC0; // END_COLLECTION, the outermost collection stays open
  }
  desc[n++] = 0xA1; desc[n++] = 0x00; // COLLECTION (Physical), a child of the still-open outermost collection
  desc[n++] = 0xC0;                   // END_COLLECTION, the child
  desc[n++] = 0xC0;                   // END_COLLECTION, the outermost
  TEST_ASSERT_EQUAL(sizeof(desc), n);

  tuh_hid_report_info_t info[2];
  TEST_ASSERT_EQUAL_UINT8(1, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, n));
  TEST_ASSERT_EQUAL_UINT8(1, info[0].report_id);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_DESKTOP_MOUSE, info[0].usage);
}

// Usage Page is a global item (HID 1.11 6.2.2.7): a later top-level collection that does not repeat it uses the
// one in effect, including one set inside the previous collection
void test_parse_report_descriptor_usage_page_persists(void) {
  const uint8_t desc[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x09, 0xC0, // Desktop keyboard, id 1, Usage Page (Button)
    0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0xC0,                         // no Usage Page: Button persists
    0x06, 0x00, 0xFF, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, 0xC0,       // a new 2-byte page replaces it
  };

  tuh_hid_report_info_t info[3];
  TEST_ASSERT_EQUAL_UINT8(3, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_BUTTON, info[1].usage_page);
  TEST_ASSERT_EQUAL_UINT8(2, info[1].report_id);
  TEST_ASSERT_EQUAL_UINT16(0xFF00, info[2].usage_page);
}

// PUSH/POP save and restore the global items (HID 1.11 6.2.2.7), the Usage Page included: a page changed between
// them does not leak into the next collection. An unbalanced POP is ignored.
void test_parse_report_descriptor_usage_page_push_pop(void) {
  const uint8_t desc[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, // Desktop mouse, id 1
    0xA4, 0x05, 0x09, 0xB4,                         // PUSH, Usage Page (Button), POP: Desktop again
    0xC0,
    0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0xC0,       // no Usage Page: Desktop from the POP
    0xB4, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x03, 0xC0, // unbalanced POP: ignored, still Desktop
  };

  tuh_hid_report_info_t info[3];
  TEST_ASSERT_EQUAL_UINT8(3, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(info); i++) {
    TEST_ASSERT_EQUAL_UINT8(i + 1, info[i].report_id);
    TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[i].usage_page);
  }
}

// The PUSH count is not capped: 256 nested PUSH items and 255 POPs leave one open, so the outer saved page
// (Button) is not restored
void test_parse_report_descriptor_usage_page_deep_push(void) {
  enum { PUSHES = 256 };
  uint8_t desc[2 + 1 + 2 + PUSHES + (PUSHES - 1) + 6];
  uint16_t n = 0;
  desc[n++] = 0x05; desc[n++] = 0x09;                    // Usage Page (Button)
  desc[n++] = 0xA4;                                      // PUSH: saves Button
  desc[n++] = 0x05; desc[n++] = 0x01;                    // Usage Page (Desktop)
  for (uint16_t i = 0; i < PUSHES - 1; i++) desc[n++] = 0xA4; // 255 more, all saving Desktop
  for (uint16_t i = 0; i < PUSHES - 1; i++) desc[n++] = 0xB4; // 255 POPs: the outer PUSH is still open
  desc[n++] = 0x09; desc[n++] = 0x02; desc[n++] = 0xA1; desc[n++] = 0x01; desc[n++] = 0x85; desc[n++] = 0x01;
  desc[n++] = 0xC0;
  TEST_ASSERT_EQUAL(sizeof(desc), n);

  tuh_hid_report_info_t info[1];
  TEST_ASSERT_EQUAL_UINT8(1, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, n));
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[0].usage_page);
}

// A POP past the kept depth restores global items the parser no longer has: they are reported as 0, not as the current
// ones (#4606)
void test_parse_report_descriptor_lost_by_deep_push(void) {
  const uint8_t desc[] = {
    0x05, 0x01, 0x85, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0, // Desktop keyboard, id 1
    0xA4, 0xA4, 0xA4, 0xA4, 0xA4,                         // 5 PUSHes save them, one more than are kept
    0x05, 0x02, 0x85, 0x02, 0xB4,                         // Usage Page (Simulation), id 2, POP: Desktop, id 1 again
    0x09, 0x02, 0xA1, 0x01, 0xC0,                         // mouse
  };

  tuh_hid_report_info_t info[3];
  TEST_ASSERT_EQUAL_UINT8(2, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(0, info[1].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_DESKTOP_MOUSE, info[1].usage);
  TEST_ASSERT_EQUAL_UINT8(0, info[1].report_id);
}

// After such a POP the page is known again from a Usage Page item, an extended Usage or a POP of a kept page
void test_parse_report_descriptor_usage_page_known_after_deep_push(void) {
  const uint8_t desc[] = {
    0x05, 0x01, 0xA4, 0xA4, 0xA4, 0xA4, 0xA4, 0x05, 0x02, 0xB4, // Desktop, as above up to the POP
    0x0B, 0x01, 0x00, 0x0C, 0x00, 0xA1, 0x01, 0xC0,             // extended Usage: Consumer
    0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01, 0xC0,                   // Usage Page (Digitizer)
    0xB4, 0x09, 0x02, 0xA1, 0x01, 0xC0,                         // POP of the 4th PUSH: Desktop
  };

  tuh_hid_report_info_t info[4];
  TEST_ASSERT_EQUAL_UINT8(3, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_CONSUMER, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DIGITIZER, info[1].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[2].usage_page);
}

// The Report ID lost by such a POP is not known again from a page: 0 would read as reports without an ID, so the page
// stays 0 until an explicit Report ID (#4606)
void test_parse_report_descriptor_report_id_unknown_after_deep_push(void) {
  const uint8_t desc[] = {
    0x85, 0x01, 0xA4, 0xA4, 0xA4, 0xA4, 0xA4, 0x85, 0x02, 0xB4, // id 1, 5 PUSHes, id 2, POP: id 1 again
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0,                   // Usage Page (Desktop), keyboard
    0x0B, 0x01, 0x00, 0x0C, 0x00, 0xA1, 0x01, 0xC0,             // extended Usage: Consumer Control
    0x09, 0x02, 0xA1, 0x01, 0x85, 0x03, 0xC0,                   // mouse, id 3 inside
    0x09, 0x02, 0xA1, 0x01, 0xC0,                               // mouse, still id 3
  };
  static const uint8_t report_id[] = {0, 0, 3, 3};

  tuh_hid_report_info_t info[4];
  TEST_ASSERT_EQUAL_UINT8(4, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  for (uint8_t i = 0; i < 4; i++) {
    TEST_ASSERT_EQUAL_UINT8(report_id[i], info[i].report_id);
    TEST_ASSERT_EQUAL_UINT16(report_id[i] ? HID_USAGE_PAGE_DESKTOP : 0, info[i].usage_page);
  }
}

// A Usage ID has up to 16 bits; a shorter item after a longer one leaves none of its high byte (#4606)
void test_parse_report_descriptor_usage_width(void) {
  const uint8_t desc[] = {
    0x05, 0x0C, 0x0A, 0x38, 0x02, 0xA1, 0x01, 0xC0,             // Consumer, AC Pan 0x0238
    0x09, 0x01, 0xA1, 0x01, 0xC0,                               // one byte
    0x0A, 0x38, 0x02, 0x09, 0x01, 0xA1, 0x01, 0xC0,             // both: the last one counts
    0x0B, 0x34, 0x12, 0x00, 0xFF, 0xA1, 0x01, 0xC0,             // extended: page 0xFF00, id 0x1234
  };
  static const uint16_t usage[] = {0x0238, 0x01, 0x01, 0x1234};

  tuh_hid_report_info_t info[4];
  TEST_ASSERT_EQUAL_UINT8(4, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  for (uint8_t i = 0; i < 4; i++) {
    TEST_ASSERT_EQUAL_UINT16(usage[i], info[i].usage);
    TEST_ASSERT_EQUAL_UINT16(i == 3 ? 0xFF00 : HID_USAGE_PAGE_CONSUMER, info[i].usage_page);
  }
}

// A 4-byte Usage carries its own page in the high 16 bits (HID 1.11 6.2.2.8), for that usage only (#4606)
void test_parse_report_descriptor_extended_usage(void) {
  const uint8_t desc[] = {
    0x05, 0x01,                                                 // Usage Page (Desktop)
    0x0B, 0x01, 0x00, 0x0C, 0x00, 0xA1, 0x01, 0x85, 0x01, 0xC0, // extended Usage: Consumer Control, id 1
    0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0xC0,                   // mouse: Desktop is still in effect
    0x0B, 0x01, 0x00, 0x00, 0xFF, 0x09, 0x06, 0xA1, 0x01, 0xC0, // the last Usage counts: keyboard on Desktop
    0x0B, 0x01, 0x00, 0x00, 0xFF, 0x05, 0x0C, 0xA1, 0x01, 0xC0, // a later Usage Page does not change it: 0xFF00
    0xA1, 0x01, 0xC0,                                           // no Usage: the page in effect, Consumer
  };

  tuh_hid_report_info_t info[5];
  TEST_ASSERT_EQUAL_UINT8(5, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_CONSUMER, info[0].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_CONSUMER_CONTROL, info[0].usage);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[1].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_DESKTOP_MOUSE, info[1].usage);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[2].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_DESKTOP_KEYBOARD, info[2].usage);
  TEST_ASSERT_EQUAL_UINT16(0xFF00, info[3].usage_page);
  TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_CONSUMER, info[4].usage_page);
}

// Local items end at every Main item (HID 1.11 6.2.2.8), a stray one included: the next collection has no Usage (#4606)
void test_parse_report_descriptor_usage_ends_at_main_item(void) {
  const uint8_t desc[] = {
    0x05, 0x01,                                           // Usage Page (Desktop)
    0x0B, 0x01, 0x00, 0x0C, 0x00, 0xC0, 0xA1, 0x01, 0xC0, // extended Usage, stray END_COLLECTION, collection
    0x09, 0x02, 0x81, 0x02, 0xA1, 0x01, 0xC0,             // mouse, stray INPUT, collection
  };

  tuh_hid_report_info_t info[2];
  TEST_ASSERT_EQUAL_UINT8(2, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(info); i++) {
    TEST_ASSERT_EQUAL_UINT16(HID_USAGE_PAGE_DESKTOP, info[i].usage_page);
    TEST_ASSERT_EQUAL_UINT16(0, info[i].usage);
  }
}

// Report ID is a global item (HID 1.11 6.2.2.7) as well: it persists across collections and is restored by POP
void test_parse_report_descriptor_report_id_persists(void) {
  const uint8_t desc[] = {
    0x05, 0x01, 0x85, 0x01, 0x09, 0x06, 0xA1, 0x01, 0xC0, // Desktop keyboard, id 1
    0x09, 0x02, 0xA1, 0x01, 0xC0,                         // mouse, still id 1
    0x09, 0x02, 0xA1, 0x01, 0xA4, 0x85, 0x02, 0xB4, 0xC0, // PUSH, id 2, POP: id 2 is in this collection
    0x09, 0x02, 0xA1, 0x01, 0xC0,                         // id 1 from the POP
    0xA4, 0x85, 0x03, 0xB4, 0x09, 0x02, 0xA1, 0x01, 0xC0, // the same before the collection: id 1
  };
  static const uint8_t report_id[] = {1, 1, 2, 1, 1};

  tuh_hid_report_info_t info[5];
  TEST_ASSERT_EQUAL_UINT8(5, tuh_hid_parse_report_descriptor(info, TU_ARRAY_SIZE(info), desc, sizeof(desc)));
  for (uint8_t i = 0; i < 5; i++) {
    TEST_ASSERT_EQUAL_UINT8(report_id[i], info[i].report_id);
  }
}

// usbh fails the in-flight report descriptor request on unplug before closing the driver: no mount
void test_hidh_set_config_unplug_does_not_mount(void) {
  set_config_to_report_desc();
  device_connected = false;
  complete_ctrl_xfer(XFER_RESULT_FAILED);

  TEST_ASSERT_EQUAL(0, mount_cb_count);
  TEST_ASSERT_EQUAL(0, config_complete_count);
}
