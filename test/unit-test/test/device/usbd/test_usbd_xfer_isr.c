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


// xfer_isr() runs synchronously at completion time with the completion's real context, and returning false
// defers the same completion to xfer_cb() exactly once.

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")

#include "mock_dcd.h"

uint32_t tusb_time_millis_api(void) {
  return 0;
}

enum {
  EDPT_OUT = 0x01,
  EDPT_IN  = 0x81,
};

static const uint8_t const_config[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_VENDOR_DESC_LEN, 0, 100),
  TUD_VENDOR_DESCRIPTOR(0, 0, EDPT_OUT, EDPT_IN, 64),
};

uint8_t const *tud_descriptor_device_cb(void) {
  return NULL;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return const_config;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

//--------------------------------------------------------------------+
// Application class driver recording how its completion hooks are called
//--------------------------------------------------------------------+
static unsigned isr_calls;
static bool     isr_in_isr;
static bool     isr_handles;
static unsigned cb_calls;

static void app_init(void) {
}

static void app_reset(uint8_t rhport) {
  (void) rhport;
}

static uint16_t app_open(uint8_t rhport, tusb_desc_interface_t const *itf_desc, uint16_t max_len) {
  (void) max_len;
  const uint8_t *p_desc = tu_desc_next(itf_desc);
  TU_ASSERT(usbd_edpt_open(rhport, (const tusb_desc_endpoint_t *) p_desc), 0);
  p_desc = tu_desc_next(p_desc);
  TU_ASSERT(usbd_edpt_open(rhport, (const tusb_desc_endpoint_t *) p_desc), 0);
  return TUD_VENDOR_DESC_LEN;
}

static bool app_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
  (void) rhport;
  (void) stage;
  (void) request;
  return false;
}

static bool app_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  (void) rhport;
  (void) ep_addr;
  (void) result;
  (void) xferred_bytes;
  cb_calls++;
  return true;
}

static bool app_xfer_isr(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes,
                         bool in_isr) {
  (void) rhport;
  (void) ep_addr;
  (void) result;
  (void) xferred_bytes;
  isr_calls++;
  isr_in_isr = in_isr;
  return isr_handles;
}

static const usbd_class_driver_t app_driver = {
  .name            = "APP",
  .init            = app_init,
  .deinit          = NULL,
  .reset           = app_reset,
  .open            = app_open,
  .control_xfer_cb = app_control_xfer_cb,
  .xfer_cb         = app_xfer_cb,
  .xfer_isr        = app_xfer_isr,
  .sof             = NULL,
};

usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *driver_count) {
  *driver_count = 1;
  return &app_driver;
}

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+
static const tusb_control_request_t req_set_configuration = {
  .bmRequestType = 0x00,
  .bRequest      = TUSB_REQ_SET_CONFIGURATION,
  .wValue        = 1,
  .wIndex        = 0,
  .wLength       = 0,
};

static uint8_t out_buf[64];

// The stack calls each of the pair only on the outermost mask change. setUp holds an outer mask, so a balanced
// path reaches neither, while an extra unmask, which usbd_int_set() drops silently at depth 0, enables here
static int      int_mask_depth;
static unsigned int_mask_calls;

static void int_disable_count(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  int_mask_depth++;
  int_mask_calls++;
}

static void int_enable_count(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  int_mask_depth--;
}

void setUp(void) {
  dcd_int_disable_Stub(int_disable_count);
  dcd_int_enable_Stub(int_enable_count);
  dcd_edpt0_setup_begin_IgnoreAndReturn(true);

  if (!tud_inited()) {
    tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
    dcd_init_ExpectAndReturn(0, &dev_init, true);
    tusb_init(0, &dev_init);
  }

  dcd_event_bus_reset(0, TUSB_SPEED_FULL, false);
  tud_task();

  dcd_event_setup_received(0, (const uint8_t *) &req_set_configuration, false);
  dcd_edpt_open_IgnoreAndReturn(true);
  dcd_edpt_xfer_ExpectAndReturn(0, 0x80, NULL, 0, false, true);
  dcd_event_xfer_complete(0, 0x80, 0, XFER_RESULT_SUCCESS, false);
  dcd_edpt0_status_complete_ExpectWithArray(0, &req_set_configuration, 1);
  dcd_sof_enable_Ignore();
  dcd_edpt_close_all_Ignore();
  tud_task();

  TEST_ASSERT_TRUE(usbd_edpt_claim(0, EDPT_OUT));
  dcd_edpt_xfer_ExpectAndReturn(0, EDPT_OUT, out_buf, sizeof(out_buf), false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(0, EDPT_OUT, out_buf, sizeof(out_buf), false));

  isr_calls      = 0;
  isr_in_isr     = false;
  isr_handles    = true;
  cb_calls       = 0;

  usbd_int_set(false);
  int_mask_depth = 0;
  int_mask_calls = 0;
}

void tearDown(void) {
  const int depth = int_mask_depth;
  usbd_int_set(true);
  TEST_ASSERT_EQUAL(0, depth);
  TEST_ASSERT_EQUAL(-1, int_mask_depth); // setUp's outer mask was the only one left
}

void test_xfer_isr_gets_isr_context(void) {
  dcd_event_xfer_complete(0, EDPT_OUT, 8, XFER_RESULT_SUCCESS, true);
  TEST_ASSERT_EQUAL(1, isr_calls);
  TEST_ASSERT_TRUE(isr_in_isr);

  tud_task();
  TEST_ASSERT_EQUAL(0, cb_calls);
}

// e.g. a DCD that completes a transfer synchronously inside dcd_edpt_xfer() called from a task
void test_xfer_isr_gets_task_context(void) {
  dcd_event_xfer_complete(0, EDPT_OUT, 8, XFER_RESULT_SUCCESS, false);
  TEST_ASSERT_EQUAL(1, isr_calls);
  TEST_ASSERT_FALSE(isr_in_isr);

  tud_task();
  TEST_ASSERT_EQUAL(0, cb_calls);
}

// Deferred from task context, the completion is queued under the stack's lock, which masks the USB IRQ
void test_xfer_isr_task_context_defer_masks(void) {
  isr_handles = false;
  usbd_int_set(true); // without setUp's outer mask the path's own mask reaches the dcd
  int_mask_depth = 0;
  dcd_event_xfer_complete(0, EDPT_OUT, 8, XFER_RESULT_SUCCESS, false);
  TEST_ASSERT_EQUAL(1, isr_calls);
  TEST_ASSERT_NOT_EQUAL(0, int_mask_calls);
  TEST_ASSERT_EQUAL(0, int_mask_depth);
  usbd_int_set(false);
  int_mask_depth = 0;

  tud_task();
  TEST_ASSERT_EQUAL(1, cb_calls);
}

void test_xfer_isr_task_context_defer_unmasks(void) {
  isr_handles = false;
  dcd_event_xfer_complete(0, EDPT_OUT, 8, XFER_RESULT_SUCCESS, false);
  TEST_ASSERT_EQUAL(1, isr_calls);
  TEST_ASSERT_EQUAL(0, int_mask_depth);

  tud_task();
  TEST_ASSERT_EQUAL(1, cb_calls);
}

void test_xfer_isr_defers_to_xfer_cb_once(void) {
  isr_handles = false;
  dcd_event_xfer_complete(0, EDPT_OUT, 8, XFER_RESULT_SUCCESS, true);
  TEST_ASSERT_EQUAL(1, isr_calls);
  TEST_ASSERT_TRUE(usbd_edpt_busy(0, EDPT_OUT));

  tud_task();
  tud_task();
  TEST_ASSERT_EQUAL(1, isr_calls);
  TEST_ASSERT_EQUAL(1, cb_calls);
}
