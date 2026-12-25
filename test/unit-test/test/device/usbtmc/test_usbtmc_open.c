/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// usbtmcd_open_cb(): the endpoints come from its own interface only, and the claimed length covers what extends them

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("usbtmc_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

enum { ITF_LEN = 9, EP_LEN = 7 };

#define ITF_USBTMC(_num, _eps) ITF_LEN, TUSB_DESC_INTERFACE, _num, 0, _eps, TUD_USBTMC_APP_CLASS, TUD_USBTMC_APP_SUBCLASS, 0, 0
#define EP_BULK(_addr)         EP_LEN, TUSB_DESC_ENDPOINT, _addr, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0
#define EP_INT(_addr)          EP_LEN, TUSB_DESC_ENDPOINT, _addr, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 1

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return NULL; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

const usbtmc_response_capabilities_t* tud_usbtmc_get_capabilities_cb(void) {
  static const usbtmc_response_capabilities_t capabilities = {.USBTMC_status = USBTMC_STATUS_SUCCESS};
  return &capabilities;
}
void tud_usbtmc_open_cb(uint8_t interface_id) { (void) interface_id; }
bool tud_usbtmc_msgBulkOut_start_cb(const usbtmc_msg_request_dev_dep_out* header) { (void) header; return true; }
bool tud_usbtmc_msg_data_cb(void* data, size_t len, bool complete) { (void) data; (void) len; (void) complete; return true; }
void tud_usbtmc_bulkOut_clearFeature_cb(void) {}
bool tud_usbtmc_msgBulkIn_request_cb(const usbtmc_msg_request_dev_dep_in* request) { (void) request; return true; }
bool tud_usbtmc_msgBulkIn_complete_cb(void) { return true; }
void tud_usbtmc_bulkIn_clearFeature_cb(void) {}
bool tud_usbtmc_initiate_abort_bulk_in_cb(uint8_t* result) { (void) result; return true; }
bool tud_usbtmc_initiate_abort_bulk_out_cb(uint8_t* result) { (void) result; return true; }
bool tud_usbtmc_initiate_clear_cb(uint8_t* result) { (void) result; return true; }
bool tud_usbtmc_check_abort_bulk_in_cb(usbtmc_check_abort_bulk_rsp_t* rsp) { (void) rsp; return true; }
bool tud_usbtmc_check_abort_bulk_out_cb(usbtmc_check_abort_bulk_rsp_t* rsp) { (void) rsp; return true; }
bool tud_usbtmc_check_clear_cb(usbtmc_get_clear_status_rsp_t* rsp) { (void) rsp; return true; }
bool tud_usbtmc_notification_complete_cb(void) { return true; }
bool tud_usbtmc_indicator_pulse_cb(const tusb_control_request_t* msg, uint8_t* result) { (void) msg; (void) result; return true; }

void setUp(void) {
  ep0_test_init();
  host_bus_reset();
}

void tearDown(void) {}

static uint16_t open_desc(const uint8_t* desc, uint16_t len) {
  return usbtmcd_open_cb(RHPORT, (const tusb_desc_interface_t*) desc, len);
}

void test_open_with_interrupt_endpoint(void) {
  const uint8_t desc[] = {ITF_USBTMC(0, 3), EP_BULK(0x81), EP_BULK(0x01), EP_INT(0x82)};
  TEST_ASSERT_EQUAL(sizeof(desc), open_desc(desc, sizeof(desc)));
}

// a class-specific descriptor before an endpoint and a companion after each are part of the interface
void test_open_claims_descriptors_extending_the_endpoints(void) {
  const uint8_t desc[] = {
    ITF_USBTMC(0, 2), 3, TUSB_DESC_CS_INTERFACE, 0,
    EP_BULK(0x81), 6, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, 0, 0, 0, 0,
    EP_BULK(0x01), 6, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, 0, 0, 0, 0,
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc) - ITF_LEN, open_desc(desc, sizeof(desc)));
}

// a missing endpoint is not taken from the next interface
void test_open_missing_endpoint_leaves_following_interface(void) {
  const uint8_t desc[] = {
    ITF_USBTMC(0, 2), EP_BULK(0x81),
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0, EP_BULK(0x01),
  };
  TEST_ASSERT_EQUAL(0, open_desc(desc, sizeof(desc)));
}

void test_open_missing_endpoint_at_the_end(void) {
  const uint8_t desc[] = {ITF_USBTMC(0, 2), EP_BULK(0x81)};
  TEST_ASSERT_EQUAL(0, open_desc(desc, sizeof(desc)));
}
