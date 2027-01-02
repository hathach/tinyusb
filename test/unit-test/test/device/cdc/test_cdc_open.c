/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// cdcd_open(): an interface with a single endpoint keeps its slot when the next one opens, and how its data endpoints
// open

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("cdc_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

TU_VERIFY_STATIC(CFG_TUD_CDC == 2, "two interfaces, each needs its own slot");

enum { ITF_LEN = 9, EP_LEN = 7 };

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
static const uint8_t* desc_configuration;
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_configuration; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

void setUp(void) {
  ep0_test_init();
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  host_bus_reset();
}

void tearDown(void) {}

static void open_single_data(uint8_t itf_num, uint8_t ep_addr) {
  const uint8_t desc[] = {
    ITF_LEN, TUSB_DESC_INTERFACE, itf_num, 0, 0, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    ITF_LEN, TUSB_DESC_INTERFACE, itf_num + 1, 0, 1, TUSB_CLASS_CDC_DATA, 0, 0, 0,
    EP_LEN, TUSB_DESC_ENDPOINT, ep_addr, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdcd_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc)));
}

static uint16_t open_notification_only(uint8_t itf_num, uint8_t ep_addr) {
  const uint8_t desc[] = {
    ITF_LEN, TUSB_DESC_INTERFACE, itf_num, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    EP_LEN, TUSB_DESC_ENDPOINT, ep_addr, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 16,
  };
  return cdcd_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc));
}

static void expect_two_slots(uint8_t ep1, uint8_t ep2) {
  TEST_ASSERT_TRUE(cdcd_xfer_cb(RHPORT, ep1, XFER_RESULT_SUCCESS, 4));
  TEST_ASSERT_TRUE(cdcd_xfer_cb(RHPORT, ep2, XFER_RESULT_SUCCESS, 4));
  TEST_ASSERT_EQUAL(0, open_notification_only(4, 0x83)); // both are taken
}

void test_open_two_out_only_interfaces(void) {
  open_single_data(0, 0x01);
  open_single_data(2, 0x02);
  expect_two_slots(0x01, 0x02);
}

void test_open_two_in_only_interfaces(void) {
  open_single_data(0, 0x81);
  open_single_data(2, 0x82);
  expect_two_slots(0x81, 0x82);
}

void test_open_notification_only_interface(void) {
  TEST_ASSERT_EQUAL(ITF_LEN + EP_LEN, open_notification_only(0, 0x81));
  open_single_data(2, 0x02);
  expect_two_slots(0x81, 0x02);
}

void test_bus_reset_frees_the_slots(void) {
  TEST_ASSERT_EQUAL(ITF_LEN + EP_LEN, open_notification_only(0, 0x81));
  open_single_data(2, 0x02);
  host_bus_reset();
  open_single_data(0, 0x82);
  open_single_data(2, 0x01);
  expect_two_slots(0x82, 0x01);
}

// a data interface may have no endpoint
void test_open_data_interface_without_endpoint(void) {
  const uint8_t desc[] = {
    ITF_LEN, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_CDC_DATA, 0, 0, 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdcd_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc)));
}

void test_open_refuses_two_endpoints_of_one_direction(void) {
  const uint8_t desc[] = {
    ITF_LEN, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0,
    EP_LEN, TUSB_DESC_ENDPOINT, 0x01, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
    EP_LEN, TUSB_DESC_ENDPOINT, 0x02, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  };
  TEST_ASSERT_EQUAL(0, cdcd_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc)));
}

// descriptors around the notification endpoint that belong to its interface are skipped
void test_open_skips_descriptors_extending_the_notification_endpoint(void) {
  const uint8_t desc[] = {
    ITF_LEN, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_HEADER, U16_TO_U8S_LE(0x0120),
    EP_LEN, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 16,
    3, TUSB_DESC_CS_ENDPOINT, 0,
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0,
    EP_LEN, TUSB_DESC_ENDPOINT, 0x02, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
    EP_LEN, TUSB_DESC_ENDPOINT, 0x82, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdcd_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc)));
  TEST_ASSERT_TRUE(cdcd_xfer_cb(RHPORT, 0x82, XFER_RESULT_SUCCESS, 4));
}

static void set_config_stalled(const uint8_t* desc) {
  const tusb_control_request_t req = {.bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1};
  desc_configuration = desc;
  host_setup_stalled(&req);
  TEST_ASSERT_FALSE(tud_mounted());
}

// cdcd_open() leaves a descriptor shorter than defined unclaimed, and usbd refuses the configuration at it
void test_short_notification_endpoint_refuses_configuration(void) {
  static const uint8_t desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + 2 * ITF_LEN + EP_LEN - 1, 0, 100),
    ITF_LEN, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    EP_LEN - 1, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8),
    ITF_LEN, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_CDC_DATA, 0, 0, 0,
  };
  set_config_stalled(desc);
}

void test_short_data_interface_refuses_configuration(void) {
  static const uint8_t desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + 2 * ITF_LEN - 1, 0, 100),
    ITF_LEN, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    ITF_LEN - 1, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_CDC_DATA, 0, 0,
  };
  set_config_stalled(desc);
}
