/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2026, Ha Thach (tinyusb.org)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "device/usbd_pvt.h"

// Include usbd.c directly so white-box tests can inspect _usbd_mutex under TUP_MCU_MULTIPLE_CORE=1
#include "device/usbd.c"

#include "mock_dcd.h"
#include "mock_msc_device.h"

uint32_t tusb_time_millis_api(void) {
  return 0;
}

static tusb_desc_device_t const desc_device = {
  .bLength            = sizeof(tusb_desc_device_t),
  .bDescriptorType    = TUSB_DESC_DEVICE,
  .bcdUSB             = 0x0200,
  .bDeviceClass       = 0x00,
  .bDeviceSubClass    = 0x00,
  .bDeviceProtocol    = 0x00,
  .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
  .idVendor           = 0xCafe,
  .idProduct          = 0xCafe,
  .bcdDevice          = 0x0100,
  .iManufacturer      = 0x01,
  .iProduct           = 0x02,
  .iSerialNumber      = 0x03,
  .bNumConfigurations = 0x01
};

uint8_t const* tud_descriptor_device_cb(void) {
  return (uint8_t const*) &desc_device;
}

uint8_t const* tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return NULL;
}

uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

static bool init_device(uint8_t rhport) {
  tusb_rhport_init_t const dev_init = {
    .role  = TUSB_ROLE_DEVICE,
    .speed = TUSB_SPEED_AUTO
  };
  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, NULL, true);
  dcd_init_IgnoreArg_rh_init();
  dcd_int_enable_Expect(rhport);
  return tud_rhport_init(rhport, &dev_init);
}

static bool deinit_device(uint8_t rhport) {
  dcd_int_disable_Expect(rhport);
  dcd_disconnect_Expect(rhport);
  dcd_deinit_ExpectAndReturn(rhport, true);
  return tud_deinit(rhport);
}

void setUp(void) {
  if (tud_inited()) {
    TEST_ASSERT_TRUE(deinit_device(0));
  }
}

void tearDown(void) {
  if (tud_inited()) {
    TEST_ASSERT_TRUE(deinit_device(0));
  }
}

void test_usbd_mutex_kept_across_deinit_and_reinit(void) {
  TEST_ASSERT_TRUE(init_device(0));

  osal_mutex_t first_mutex = _usbd_mutex;
  TEST_ASSERT_NOT_NULL(first_mutex);

  TEST_ASSERT_TRUE(deinit_device(0));

  // Mutex must remain live (non-NULL, same handle) after tud_deinit()
  TEST_ASSERT_EQUAL_PTR(first_mutex, _usbd_mutex);
  TEST_ASSERT_TRUE(osal_mutex_lock(_usbd_mutex, 0));
  TEST_ASSERT_TRUE(osal_mutex_unlock(_usbd_mutex));

  TEST_ASSERT_TRUE(init_device(0));

  // Re-init must reuse the existing mutex handle rather than recreating it
  TEST_ASSERT_EQUAL_PTR(first_mutex, _usbd_mutex);
}

void test_usbd_mutex_not_recreated_while_held(void) {
  TEST_ASSERT_TRUE(init_device(0));

  osal_mutex_t first_mutex = _usbd_mutex;
  TEST_ASSERT_NOT_NULL(first_mutex);

  // Another task holds _usbd_mutex across deinit + reinit
  TEST_ASSERT_TRUE(osal_mutex_lock(_usbd_mutex, 0));

  TEST_ASSERT_TRUE(deinit_device(0));
  TEST_ASSERT_TRUE(init_device(0));

  // If tud_init() had called osal_mutex_create() again, count would have been reset to 1
  TEST_ASSERT_EQUAL_PTR(first_mutex, _usbd_mutex);
  TEST_ASSERT_EQUAL_UINT8(0, _usbd_mutex->count);

  // Holder releases the mutex; count returns to 1 and subsequent lock succeeds
  TEST_ASSERT_TRUE(osal_mutex_unlock(_usbd_mutex));
  TEST_ASSERT_EQUAL_UINT8(1, _usbd_mutex->count);
  TEST_ASSERT_TRUE(osal_mutex_lock(_usbd_mutex, 0));
  TEST_ASSERT_TRUE(osal_mutex_unlock(_usbd_mutex));
}

void test_usbd_mutex_live_when_claim_preempted_by_deinit(void) {
  TEST_ASSERT_TRUE(init_device(0));

  // Simulate app task passing pre-check on endpoint state, then getting preempted by tud_deinit()
  volatile uint8_t* ep_state = &_usbd_dev.ep_status[1][TUSB_DIR_IN];
  *ep_state = 0;

  TEST_ASSERT_TRUE(deinit_device(0));

  // Preempted task resumes and claims/releases via _usbd_mutex: handle must still be valid
  TEST_ASSERT_NOT_NULL(_usbd_mutex);
  TEST_ASSERT_TRUE(tu_edpt_claim(ep_state, _usbd_mutex));
  TEST_ASSERT_TRUE(tu_edpt_release(ep_state, _usbd_mutex));

  // Also cover usbd_edpt_rx_consume() path after deinit
  _usbd_dev.ep_status[1][TUSB_DIR_OUT] = TU_EDPT_STATE_RX_PENDING;
  usbd_edpt_rx_consume(0, 0x01);
  TEST_ASSERT_EQUAL_UINT8(0, _usbd_dev.ep_status[1][TUSB_DIR_OUT] & TU_EDPT_STATE_RX_PENDING);
}
