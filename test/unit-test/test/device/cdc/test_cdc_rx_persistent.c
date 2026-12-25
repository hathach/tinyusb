/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// CFG_TUD_CDC_RX_PERSISTENT: data the application has not read survives a bus reset, and the device still enumerates,
// also when it leaves no room for a packet.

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

TU_VERIFY_STATIC(CFG_TUD_CDC_RX_PERSISTENT && CFG_TUD_CDC_RX_BUFSIZE == 64, "test configuration");

enum { RHPORT = 0, EP_NOTIF = 0x81, EP_OUT = 0x02, EP_IN = 0x82, EP_SIZE = 64 };

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return NULL; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static unsigned armed;     // OUT transfers
static bool     refuse_out; // the controller takes no OUT transfer

// the controller: an armed OUT endpoint leaves the FIFO full
static bool fill_rx_fifo(uint8_t rhport, uint8_t ep_addr, tu_fifo_t* ff, uint16_t total_bytes, bool is_isr, int num) {
  static const uint8_t data[CFG_TUD_CDC_RX_BUFSIZE];
  (void) rhport; (void) is_isr; (void) num;
  if (ep_addr == EP_OUT) {
    if (refuse_out) {
      return false;
    }
    TEST_ASSERT_EQUAL_UINT16(EP_SIZE, total_bytes);
    (void) tu_fifo_write_n(ff, data, tu_fifo_remaining(ff));
    armed++;
  }
  return true;
}

static uint16_t open_cdc(uint16_t ep_size) {
  const uint8_t desc[] = { TUD_CDC_DESCRIPTOR(0, 0, EP_NOTIF, 8, EP_OUT, EP_IN, ep_size) };
  return cdcd_open(RHPORT, (const tusb_desc_interface_t*) (desc + 8), (uint16_t) (sizeof(desc) - 8)); // after the IAD
}

static void bus_reset(tusb_speed_t speed) {
  dcd_event_bus_reset(RHPORT, speed, false);
  tud_task();
}

void setUp(void) {
  dcd_int_disable_Ignore();
  dcd_int_enable_Ignore();
  dcd_edpt_open_IgnoreAndReturn(true);
  dcd_edpt_xfer_fifo_StubWithCallback(fill_rx_fifo);
  if (!tud_inited()) {
    tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
    dcd_init_ExpectAndReturn(RHPORT, &dev_init, true);
    tusb_init(RHPORT, &dev_init);
  }
  cdcd_init();
  bus_reset(TUSB_SPEED_FULL);
  armed = 0;
  refuse_out = false;
}

void tearDown(void) {}

static void reopen_with_full_rx_fifo(void) {
  TEST_ASSERT_NOT_EQUAL(0, open_cdc(EP_SIZE));
  TEST_ASSERT_EQUAL(EP_SIZE, tud_cdc_available());

  bus_reset(TUSB_SPEED_FULL);
  armed = 0;
  TEST_ASSERT_NOT_EQUAL_MESSAGE(0, open_cdc(EP_SIZE), "SET_CONFIGURATION stalls");
  TEST_ASSERT_EQUAL(EP_SIZE, tud_cdc_available());
  TEST_ASSERT_EQUAL(0, armed);
}

// Reception starts once the application makes room for a packet
void test_reopen_with_full_rx_fifo_then_read(void) {
  uint8_t buf[EP_SIZE];
  reopen_with_full_rx_fifo();
  TEST_ASSERT_EQUAL(EP_SIZE - 1, tud_cdc_read(buf, EP_SIZE - 1));
  TEST_ASSERT_EQUAL(0, armed);
  TEST_ASSERT_EQUAL(1, tud_cdc_read(buf, 1));
  TEST_ASSERT_EQUAL(1, armed);
}

void test_reopen_with_full_rx_fifo_then_flush(void) {
  reopen_with_full_rx_fifo();
  tud_cdc_read_flush();
  TEST_ASSERT_EQUAL(1, armed);
}

// A FIFO smaller than a packet never has room for one (#2832)
void test_open_rejects_packet_over_rx_fifo(void) {
  bus_reset(TUSB_SPEED_HIGH);
  TEST_ASSERT_EQUAL(0, open_cdc(512));
}

// Only a full FIFO may open without a receive: nothing would start one after a refused transfer
void test_open_fails_when_receive_is_refused(void) {
  refuse_out = true;
  TEST_ASSERT_EQUAL(0, open_cdc(EP_SIZE));
}
