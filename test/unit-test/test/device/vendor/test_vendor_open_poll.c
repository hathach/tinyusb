/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// vendord_open() without alternate settings, while an application task polls the interrupt OUT endpoint (#4525): the
// endpoint and its transfer length become visible in one step. The task runs whenever the driver reads a packet size;
// if the driver's lock is held there, it runs when that is released.

#include "unity.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"

static void test_unlock(void);
static void poll_task(void);

static bool locked;

#undef osal_mutex_lock
#undef osal_mutex_unlock
#define osal_mutex_lock(_mutex_hdl, _ms) (locked = true)
#define osal_mutex_unlock(_mutex_hdl)    (test_unlock(), true)
#define tu_edpt_packet_size(_desc_ep)    (poll_task(), tu_edpt_packet_size(_desc_ep))

#define VENDOR_DEVICE_TEST_FIXTURE
#include "vendor_device_test.h"

#include "class/vendor/vendor_device.c"

TU_VERIFY_STATIC(!CFG_TUD_VENDOR_ALT_SETTINGS && CFG_TUD_VENDOR_EP_INT_OUT, "test configuration");

enum { EP_INT_OUT = 0x02 };

static bool     blocked;
static bool     polling;
static uint16_t int_xfer_len;

static void poll_task(void) {
  if (locked) {
    blocked = true;
  } else if (polling && tud_vendor_int_read_xfer()) {
    polling = false;
  }
}

static void test_unlock(void) {
  locked = false;
  if (blocked) {
    blocked = false;
    poll_task();
  }
}

bool usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t* buffer, uint16_t total_bytes, bool is_isr) {
  (void) rhport;
  (void) buffer;
  (void) is_isr;
  if (ep_addr == EP_INT_OUT) {
    int_xfer_len = total_bytes;
  }
  return true;
}

void setUp(void) {
  vendord_init();
}

void tearDown(void) {
}

void test_poll_during_open_arms_a_whole_packet(void) {
  static const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
    7, TUSB_DESC_ENDPOINT, EP_INT_OUT, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(64), 1,
  };
  polling = true;
  TEST_ASSERT_EQUAL(sizeof(desc), vendord_open(0, (const tusb_desc_interface_t*) desc, sizeof(desc)));
  TEST_ASSERT_FALSE_MESSAGE(polling, "never armed");
  TEST_ASSERT_EQUAL_UINT16(64, int_xfer_len);
}
