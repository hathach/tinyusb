/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// cdcd_open() must never read a descriptor past desc_end. The bytes after desc_end form the descriptor it would be
// mistaken for, so a read past the end changes the result instead of passing silently.

#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("cdc_device.c")

#include "mock_dcd.h"

#if !CFG_TUD_SPEED_SUPER
#error "test_cdc_device needs a SuperSpeed build (CFG_TUD_SPEED_SUPER=1 in project.yml)"
#endif

enum { RHPORT = 0, EP_NOTIF = 0x81, EP_OUT = 0x02, EP_IN = 0x82 };

#define CTRL_ITF_DESC \
  9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, CDC_COMM_PROTOCOL_NONE, 0
#define DATA_ITF_DESC(_ep_count) 9, TUSB_DESC_INTERFACE, 1, 0, _ep_count, TUSB_CLASS_CDC_DATA, 0, 0, 0

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
static const uint8_t* desc_configuration;
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_configuration; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static uint16_t open_itf(const uint8_t* desc, uint16_t len) {
  return cdcd_open(RHPORT, (const tusb_desc_interface_t*) desc, len);
}

void setUp(void) {
  dcd_int_disable_Ignore();
  dcd_int_enable_Ignore();
  if (!tud_inited()) {
    tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
    dcd_init_ExpectAndReturn(RHPORT, &dev_init, true);
    tusb_init(RHPORT, &dev_init);
  }
  cdcd_init();
}

void tearDown(void) {}

void test_open_full_interface(void) {
  const uint8_t desc[] = { TUD_CDC_DESCRIPTOR(0, 0, EP_NOTIF, 8, EP_OUT, EP_IN, 64) };
  const uint8_t* itf = desc + 8; // after the IAD
  const uint16_t len = (uint16_t) (sizeof(desc) - 8);

  dcd_edpt_open_ExpectAndReturn(RHPORT, (const tusb_desc_endpoint_t*) (itf + 28), true);
  dcd_edpt_open_ExpectAndReturn(RHPORT, (const tusb_desc_endpoint_t*) (itf + 44), true);
  dcd_edpt_open_ExpectAndReturn(RHPORT, (const tusb_desc_endpoint_t*) (itf + 51), true);
  dcd_edpt_xfer_IgnoreAndReturn(true);
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  TEST_ASSERT_EQUAL_UINT16(len, open_itf(itf, len));
}

void test_open_ignores_one_byte_trailer_before_notification(void) {
  const uint8_t buf[] = { CTRL_ITF_DESC, 1, TUSB_DESC_ENDPOINT, 0x83, TUSB_XFER_INTERRUPT, 8, 0, 16 };
  TEST_ASSERT_EQUAL_UINT16(9, open_itf(buf, 10));
}

void test_open_ignores_one_byte_trailer_before_data_interface(void) {
  const uint8_t buf[] = { CTRL_ITF_DESC, 1, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_CDC_DATA, 0, 0, 0 };
  TEST_ASSERT_EQUAL_UINT16(9, open_itf(buf, 10));
}

void test_open_rejects_one_byte_bulk_endpoint(void) {
  const uint8_t buf[] = { CTRL_ITF_DESC, DATA_ITF_DESC(1), 1, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, 64, 0, 0 };
  TEST_ASSERT_EQUAL_UINT16(0, open_itf(buf, 19));
}

//--------------------------------------------------------------------+
// FIFO transfer default (project.yml leaves CFG_TUD_EDPT_XFER_FIFO unset)
//--------------------------------------------------------------------+

// CDC moves its stream FIFOs with usbd_edpt_xfer_fifo(): with a dedicated hardware FIFO the default turns FIFO
// transfers and the tu_fifo <-> hardware FIFO copies on
void test_edpt_xfer_fifo_default_on_with_cdc(void) {
  TEST_ASSERT_EQUAL(1, CFG_TUD_EDPT_DEDICATED_HWFIFO);
  TEST_ASSERT_EQUAL(1, CFG_TUD_EDPT_XFER_FIFO);
  TEST_ASSERT_EQUAL(1, CFG_TUSB_FIFO_HWFIFO_XFER);
}

//--------------------------------------------------------------------+
// Class-specific descriptor skip loop (#4387)
// The byte past max_len is a CS_INTERFACE guard: an ENDPOINT or INTERFACE guard would stop the loop and hide the
// over-read.
//--------------------------------------------------------------------+

// A trailing bLength 1 descriptor is not a class-specific descriptor to skip: its bDescriptorType would be the guard
// byte past max_len. The interface ends before it.
void test_cdcd_open_trailing_blength1(void) {
  const uint8_t desc[] = { CTRL_ITF_DESC, 1, TUSB_DESC_CS_INTERFACE, TUSB_DESC_CS_INTERFACE };
  TEST_ASSERT_EQUAL_UINT16(9, open_itf(desc, 10));
}

// A bLength 0 CS_INTERFACE descriptor would make the skip loop spin in place
void test_cdcd_open_blength0_cs_interface(void) {
  const uint8_t desc[] = { CTRL_ITF_DESC, 0, TUSB_DESC_CS_INTERFACE, TUSB_DESC_CS_INTERFACE };
  TEST_ASSERT_EQUAL_UINT16(9, open_itf(desc, 11));
}

// The interface ends exactly at max_len: nothing past it is read as an endpoint or data interface
void test_cdcd_open_ends_at_max_len(void) {
  const uint8_t desc[] = { CTRL_ITF_DESC, 2, TUSB_DESC_ENDPOINT };
  TEST_ASSERT_EQUAL_UINT16(9, open_itf(desc, 9));
}

//--------------------------------------------------------------------+
// SuperSpeed: an endpoint companion follows every endpoint
//--------------------------------------------------------------------+

static void bus_reset(tusb_speed_t speed) {
  dcd_event_bus_reset(RHPORT, speed, false);
  tud_task();
}

// cdcd_open() steps over each companion to the next endpoint, and the driver length includes the last one.
// usbd_edpt_open() needs the companions inside the active configuration: usbd's own walk stops at the one-byte
// descriptor before the function, so only the test opens it.
void test_open_ss_interface_with_companions(void) {
  static const uint8_t desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + 1 + TUD_CDC_SS_DESC_LEN, 0, 100),
    1,
    TUD_CDC_SS_DESCRIPTOR(0, 0, EP_NOTIF, 8, EP_OUT, EP_IN, 0)
  };
  static const tusb_control_request_t req = {.bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1};
  const uint8_t* itf = desc + TUD_CONFIG_DESC_LEN + 1 + 8; // after the IAD
  const uint16_t len = TUD_CDC_SS_DESC_LEN - 8;

  bus_reset(TUSB_SPEED_SUPER); // usbd_edpt_open() accepts the 1024-byte bulk endpoints only at SuperSpeed
  desc_configuration = desc;
  dcd_edpt_xfer_IgnoreAndReturn(true);
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  dcd_edpt0_setup_begin_IgnoreAndReturn(true);
  dcd_event_setup_received(RHPORT, (const uint8_t*) &req, false);
  tud_task();
  TEST_ASSERT_TRUE(tud_mounted());

  dcd_edpt_open_ExpectAndReturn(RHPORT, (const tusb_desc_endpoint_t*) (itf + 28), true);
  dcd_edpt_open_ExpectAndReturn(RHPORT, (const tusb_desc_endpoint_t*) (itf + 50), true);
  dcd_edpt_open_ExpectAndReturn(RHPORT, (const tusb_desc_endpoint_t*) (itf + 63), true);
  TEST_ASSERT_EQUAL_UINT16(len, open_itf(itf, len));
  bus_reset(TUSB_SPEED_FULL); // later tests open full-speed descriptors
}
