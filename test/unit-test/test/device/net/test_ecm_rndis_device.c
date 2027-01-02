/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// netd_report() must not claim/queue endpoint 0x00 when the ECM/RNDIS function
// has no notification endpoint (ep_notif == 0); with one, the report goes out
// on it as before.

#include <string.h>

#include "unity.h"

#define ECM_RNDIS_DEVICE_TEST_FIXTURE
#include "ecm_rndis_device_test.h"

TEST_SOURCE_FILE("ecm_rndis_device.c")

// ECM management interface, data interface alt 0/1 and the bulk pair; the
// notification endpoint descriptor is included only when with_notif is set.
static uint16_t build_desc(uint8_t *desc, bool with_notif) {
  uint8_t *p = desc;

  // management interface: CDC / Ethernet Control Model, 0 or 1 endpoint
  *p++ = 9;                      // bLength
  *p++ = TUSB_DESC_INTERFACE;    // bDescriptorType
  *p++ = ITF_NUM;                // bInterfaceNumber
  *p++ = 0;                      // bAlternateSetting
  *p++ = with_notif ? 1 : 0;     // bNumEndpoints
  *p++ = TUSB_CLASS_CDC;         // bInterfaceClass
  *p++ = CDC_COMM_SUBCLASS_ETHERNET_CONTROL_MODEL;
  *p++ = 0;                      // bInterfaceProtocol
  *p++ = 0;                      // iInterface

  if (with_notif) {
    *p++ = 7;                    // bLength
    *p++ = TUSB_DESC_ENDPOINT;   // bDescriptorType
    *p++ = EP_NOTIF;             // bEndpointAddress
    *p++ = TUSB_XFER_INTERRUPT;  // bmAttributes
    *p++ = 64;                   // wMaxPacketSize low
    *p++ = 0;                    // wMaxPacketSize high
    *p++ = 1;                    // bInterval
  }

  // data interface, alternate settings 0 (no endpoints) and 1 (bulk pair)
  for (uint8_t alt = 0; alt < 2; alt++) {
    *p++ = 9;
    *p++ = TUSB_DESC_INTERFACE;
    *p++ = ITF_NUM + 1;
    *p++ = alt;
    *p++ = (alt == 0) ? 0 : 2;
    *p++ = TUSB_CLASS_CDC_DATA;
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;
  }

  const uint8_t eps[2] = {EP_OUT, EP_IN};
  for (uint8_t i = 0; i < 2; i++) {
    *p++ = 7;
    *p++ = TUSB_DESC_ENDPOINT;
    *p++ = eps[i];
    *p++ = TUSB_XFER_BULK;
    *p++ = 64;
    *p++ = 0;
    *p++ = 0;
  }

  return (uint16_t) (p - desc);
}

static void open_ecm(bool with_notif) {
  uint8_t desc[64];
  const uint16_t len = build_desc(desc, with_notif);
  netd_reset(0);
  TEST_ASSERT_NOT_EQUAL(0, netd_open(0, (const tusb_desc_interface_t *) desc, len));
  reset_recorders();
}

void setUp(void) {
  reset_recorders();
}

void tearDown(void) {
}

void test_report_without_notification_endpoint_is_dropped(void) {
  open_ecm(false);

  uint8_t notify[8] = {0};
  netd_report(notify, sizeof(notify));

  // no endpoint claimed, nothing queued (in particular not on EP0)
  TEST_ASSERT_EQUAL_UINT8(0, claim_count);
  TEST_ASSERT_EQUAL_UINT8(0, xfer_count);
}

void test_report_with_notification_endpoint_is_sent(void) {
  open_ecm(true);

  uint8_t notify[8] = {0};
  netd_report(notify, sizeof(notify));

  TEST_ASSERT_EQUAL_UINT8(1, claim_count);
  TEST_ASSERT_EQUAL_UINT8(EP_NOTIF, claim_ep);
  TEST_ASSERT_EQUAL_UINT8(1, xfer_count);
  TEST_ASSERT_EQUAL_UINT8(EP_NOTIF, xfer_ep);
  TEST_ASSERT_EQUAL_UINT16(sizeof(notify), xfer_len);
}
