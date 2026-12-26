/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// netd_open() of the ECM/RNDIS driver: RNDIS opens its data endpoints at SET_CONFIGURATION, ECM at SET_INTERFACE, and
// a bad pair refuses the configuration of both

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("ecm_rndis_device.c")

#include "mock_dcd.h"
#include "edpt_open_test.h"

#include "class/net/net_device.h"

enum { EP_NOTIF = 0x81, EP_OUT = 0x02, EP_IN = 0x82, EP_IN2 = 0x83, EP_OUT2 = 0x04 };

#define ECM_ITF(_eps) ITF_DESC(0, 0, _eps, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ETHERNET_CONTROL_MODEL, 0)
#define DATA_ITF(_alt, _eps) ITF_DESC(1, _alt, _eps, TUSB_CLASS_CDC_DATA, 0, 0)
#define ECM_HEAD ECM_ITF(1), INTERRUPT_EP(EP_NOTIF, 64), DATA_ITF(0, 0), DATA_ITF(1, 2)
#define RNDIS_ITF(_eps) ITF_DESC(0, 0, _eps, TUD_RNDIS_ITF_CLASS, TUD_RNDIS_ITF_SUBCLASS, TUD_RNDIS_ITF_PROTOCOL)

EDPT_OPEN_TEST_CALLBACKS
uint8_t tud_network_mac_address[6];
bool tud_network_recv_cb(const uint8_t* src, uint16_t size) { (void) src; (void) size; return true; }
uint16_t tud_network_xmit_cb(uint8_t* dst, void* ref, uint16_t arg) { (void) dst; (void) ref; return arg; }
void rndis_class_set_handler(uint8_t* data, int size) { (void) data; (void) size; }

static unsigned init_count;
void tud_network_init_cb(void) { init_count++; }

void setUp(void) {
  edpt_open_test_init(netd_open);
  init_count = 0;
}

void tearDown(void) {}

static bool request_data_alternate(uint8_t alt) {
  const tusb_control_request_t req = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = alt, .wIndex = 1
  };
  return netd_control_xfer_cb(RHPORT, CONTROL_STAGE_SETUP, &req);
}

static void set_data_alternate(uint8_t alt) {
  TEST_ASSERT_TRUE(request_data_alternate(alt));
}

static uint8_t get_data_alternate(void) {
  const tusb_control_request_t req = {
    .bmRequestType = 0x81, .bRequest = TUSB_REQ_GET_INTERFACE, .wIndex = 1, .wLength = 1
  };
  host_setup_stalled(&req); // not configured: usbd only records the request tud_control_xfer() answers
  dcd_edpt_xfer_Stub(ep0_test_edpt_xfer);
  TEST_ASSERT_TRUE(netd_control_xfer_cb(RHPORT, CONTROL_STAGE_SETUP, &req));
  dcd_edpt_xfer_Stub(edpt_open_test_xfer);
  TEST_ASSERT_GREATER_THAN(0, ep0_count);
  const ep0_xfer_t* reply = &ep0_log[ep0_count - 1];
  TEST_ASSERT_EQUAL_HEX8(EP_CTRL_IN, reply->ep);
  TEST_ASSERT_EQUAL(1, reply->len);
  return reply->data[0];
}

void test_ecm_opens_data_endpoints_once_at_set_interface(void) {
  const uint8_t desc[] = { TUD_CDC_ECM_DESCRIPTOR(0, 0, 0, EP_NOTIF, 64, EP_OUT, EP_IN, 64, CFG_TUD_NET_MTU) };
  expect_open(desc + IAD_LEN, sizeof(desc) - IAD_LEN);
  EXPECT_OPENED(EP_NOTIF);
  TEST_ASSERT_EQUAL(0, init_count);

  set_data_alternate(1);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_EQUAL(1, init_count);
  TEST_ASSERT_TRUE(tud_network_can_xmit(1));
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, last_xfer.ep);

  set_data_alternate(0);
  TEST_ASSERT_EQUAL(0, get_data_alternate());
  set_data_alternate(1);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_EQUAL(1, init_count);
}

// the application may rebuild its configuration descriptor buffer once the transfer that reads it completes
void test_ecm_set_interface_after_descriptor_buffer_rebuilt(void) {
  uint8_t desc[] = { ECM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  const uint8_t rebuilt[] = { ECM_HEAD, BULK_EP(EP_IN2, 64), BULK_EP(EP_OUT2, 64) };
  TEST_ASSERT_EQUAL(sizeof(desc), driver_open(RHPORT, (const tusb_desc_interface_t*) desc, sizeof(desc)));

  memcpy(desc, rebuilt, sizeof(desc));
  set_data_alternate(1);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, last_xfer.ep);
}

static bool open_refuse_in(uint8_t rhport, const tusb_desc_endpoint_t* desc, int n) {
  return desc->bEndpointAddress != EP_IN && edpt_open_test_open(rhport, desc, n);
}

// a SET_INTERFACE whose IN open fails is refused each time, and the network starts once IN opens
void test_ecm_set_interface_retried_after_failed_in_open(void) {
  const uint8_t desc[] = { ECM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_open(desc, sizeof(desc));

  dcd_edpt_open_Stub(open_refuse_in);
  TEST_ASSERT_FALSE(request_data_alternate(1));
  TEST_ASSERT_FALSE(request_data_alternate(1));
  TEST_ASSERT_EQUAL(0, init_count);
  TEST_ASSERT_EQUAL_HEX8(0, last_xfer.ep); // nothing to receive yet
  TEST_ASSERT_EQUAL(0, get_data_alternate());

  dcd_edpt_open_Stub(edpt_open_test_open);
  set_data_alternate(1);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_EQUAL(1, init_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, last_xfer.ep);
  TEST_ASSERT_EQUAL(1, get_data_alternate());
}

// the OUT endpoint left open by a failed SET_INTERFACE is opened again after a bus reset
void test_ecm_bus_reset_after_failed_in_open(void) {
  const uint8_t desc[] = { ECM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_open(desc, sizeof(desc));
  dcd_edpt_open_Stub(open_refuse_in);
  TEST_ASSERT_FALSE(request_data_alternate(1));

  dcd_edpt_open_Stub(edpt_open_test_open);
  edpt_open_test_reset(TUSB_SPEED_FULL);
  expect_open(desc, sizeof(desc));
  set_data_alternate(1);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_EQUAL(1, init_count);
}

void test_rndis_opens_everything_at_set_configuration(void) {
  const uint8_t desc[] = { TUD_RNDIS_DESCRIPTOR(0, 0, EP_NOTIF, 8, EP_OUT, EP_IN, 64) };
  expect_open(desc + IAD_LEN, sizeof(desc) - IAD_LEN);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_TRUE(tud_network_can_xmit(1));
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, last_xfer.ep);
}

void test_rndis_without_notification_endpoint(void) {
  const uint8_t desc[] = { RNDIS_ITF(0), DATA_ITF(0, 2), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_open(desc, sizeof(desc));
  EXPECT_OPENED(EP_OUT, EP_IN);
}

// without a notification endpoint, the open OUT endpoint marks the driver as taken until usbd resets it
void test_rndis_without_notification_is_taken_until_reset(void) {
  const uint8_t first[]  = { RNDIS_ITF(0), DATA_ITF(0, 2), BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  const uint8_t second[] = { RNDIS_ITF(0), DATA_ITF(0, 2), BULK_EP(EP_IN2, 64), BULK_EP(EP_OUT2, 64) };
  dcd_edpt_open_Stub(open_refuse_in);
  TEST_ASSERT_EQUAL(0, driver_open(RHPORT, (const tusb_desc_interface_t*) first, sizeof(first)));
  EXPECT_OPENED(EP_OUT);
  TEST_ASSERT_EQUAL(0, driver_open(RHPORT, (const tusb_desc_interface_t*) second, sizeof(second)));
  EXPECT_OPENED(EP_OUT);

  edpt_open_test_reset(TUSB_SPEED_FULL);
  expect_open(second, sizeof(second));
  EXPECT_OPENED(EP_OUT2, EP_IN2);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT2, last_xfer.ep);
}

// a transfer of whole IN packets ends with a zero-length one, whichever endpoint is listed first
static void check_zlp_follows_the_in_packet_size(const uint8_t* desc, uint16_t len) {
  expect_open(desc, len);
  set_data_alternate(1);
  EXPECT_OPENED(EP_NOTIF, EP_OUT, EP_IN);
  TEST_ASSERT_TRUE(netd_xfer_cb(RHPORT, EP_IN, XFER_RESULT_SUCCESS, 32));
  EXPECT_LAST_XFER(EP_IN, 0);
}

void test_zlp_in_listed_first(void) {
  const uint8_t desc[] = { ECM_HEAD, BULK_EP(EP_IN, 32), BULK_EP(EP_OUT, 64) };
  check_zlp_follows_the_in_packet_size(desc, sizeof(desc));
}

void test_zlp_out_listed_first(void) {
  const uint8_t desc[] = { ECM_HEAD, BULK_EP(EP_OUT, 64), BULK_EP(EP_IN, 32) };
  check_zlp_follows_the_in_packet_size(desc, sizeof(desc));
}

void test_open_takes_descriptors_that_extend_an_endpoint(void) {
  const uint8_t desc[] = { ECM_HEAD, BULK_EP(EP_IN, 64), CS_EP_DESC, BULK_EP(EP_OUT, 64), CS_EP_DESC };
  expect_open(desc, sizeof(desc));
}

// the notification endpoint marks the driver as taken, so opening it for a refused interface would refuse the next too
void test_ecm_refuse_bad_bulk_pair_then_open(void) {
  const uint8_t same_dir[] = { ECM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_IN2, 64) };
  const uint8_t interrupt[] = { ECM_HEAD, BULK_EP(EP_IN, 64), INTERRUPT_EP(EP_OUT, 64) };
  const uint8_t good[] = { ECM_HEAD, BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64) };
  expect_refused(same_dir, sizeof(same_dir));
  expect_refused(interrupt, sizeof(interrupt));
  expect_refused(good, sizeof(good) - 1);
  expect_open(good, sizeof(good));
}

void test_rndis_refuse_bad_bulk_pair(void) {
  const uint8_t desc[] = {
    RNDIS_ITF(1), INTERRUPT_EP(EP_NOTIF, 8), DATA_ITF(0, 2), BULK_EP(EP_IN, 64), BULK_EP(EP_IN2, 64)
  };
  expect_refused(desc, sizeof(desc));
  TEST_ASSERT_EQUAL(0, init_count);
}

// the descriptor ends before the data interface, or inside it
void test_refuse_missing_data_interface(void) {
  const uint8_t desc[] = { ECM_ITF(1), INTERRUPT_EP(EP_NOTIF, 64), DATA_ITF(0, 0) };
  expect_refused(desc, sizeof(desc) - 9);
  expect_refused(desc, sizeof(desc) - 1);
  expect_refused(desc, sizeof(desc));
}

void test_refuse_short_data_interface(void) {
  const uint8_t desc[] = {
    ECM_ITF(1), INTERRUPT_EP(EP_NOTIF, 64), 8, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0,
    BULK_EP(EP_IN, 64), BULK_EP(EP_OUT, 64)
  };
  expect_refused(desc, sizeof(desc));
}
