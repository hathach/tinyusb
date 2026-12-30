/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// TUP_DCD_STACK_LOCK without dcd_edpt_open() (project.yml), as lpc_ip3511 lists it: usbd calls an operation the mask
// leaves out with the interrupt on, so the driver's own lock inside it is a first entry, while the listed ones stay
// held. Built for a controller with the close API, so dcd_edpt_close() is among them.

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")

#include "mock_dcd.h"
#include "mock_msc_device.h"

uint32_t tusb_time_millis_api(void) {
  return 0;
}

// CFG_TUSB_DEBUG_BREAKPOINT (project.yml): counts TU_ASSERT failures
static unsigned assert_count;
void test_assert_hit(void) {
  assert_count++;
}

// Never reached: these tests enumerate nothing
uint8_t const *tud_descriptor_device_cb(void) {
  return NULL;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return NULL;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

static const tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};

enum { EP_IN = 0x81 };

static const tusb_desc_endpoint_t desc_ep = {
  .bLength          = sizeof(tusb_desc_endpoint_t),
  .bDescriptorType  = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = EP_IN,
  .bmAttributes     = {.xfer = TUSB_XFER_BULK},
  .wMaxPacketSize   = 64,
};

static bool     irq_on;
static bool     open_irq_on;
static bool     stall_irq_on;
static bool     close_irq_on;
static unsigned handled;

static void irq_enable(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  irq_on = true;
}

static void irq_disable(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  irq_on = false;
}

static void dcd_handler(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  handled++;
}

// Left out of the mask: serializes itself, and its interrupt may run before it does
static bool drv_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *ep, int num_calls) {
  (void) rhport;
  (void) ep;
  (void) num_calls;
  open_irq_on = irq_on;
  tud_int_handler(0);
  usbd_critical_enter(false);
  TEST_ASSERT_FALSE(irq_on);
  usbd_critical_exit(false);
  return true;
}

static void drv_edpt_stall(uint8_t rhport, uint8_t ep_addr, int num_calls) {
  (void) rhport;
  (void) ep_addr;
  (void) num_calls;
  stall_irq_on = irq_on;
}

static void drv_edpt_close(uint8_t rhport, uint8_t ep_addr, int num_calls) {
  (void) rhport;
  (void) ep_addr;
  (void) num_calls;
  close_irq_on = irq_on;
}

void setUp(void) {
  assert_count = 0;
  irq_on       = false;
  open_irq_on  = false;
  stall_irq_on = true;
  close_irq_on = true;
  handled      = 0;

  dcd_int_enable_Stub(irq_enable);
  dcd_int_disable_Stub(irq_disable);
  dcd_int_handler_Stub(dcd_handler);
  dcd_edpt_open_Stub(drv_edpt_open);
  dcd_edpt_stall_Stub(drv_edpt_stall);
  dcd_edpt_close_Stub(drv_edpt_close);

  mscd_init_Expect();
  dcd_init_IgnoreAndReturn(true);
  TEST_ASSERT_TRUE(tusb_init(0, &dev_init));
  TEST_ASSERT_TRUE(irq_on);
}

void tearDown(void) {
  TEST_ASSERT_TRUE(irq_on);
  dcd_disconnect_Ignore();
  dcd_deinit_IgnoreAndReturn(true);
  mscd_deinit_IgnoreAndReturn(true);
  TEST_ASSERT_TRUE(tud_deinit(0));
}

void test_unlisted_operation_keeps_its_own_lock(void) {
  TEST_ASSERT_TRUE(usbd_edpt_open(0, &desc_ep));
  TEST_ASSERT_TRUE(open_irq_on);
  TEST_ASSERT_EQUAL(1, handled);
  TEST_ASSERT_EQUAL(0, assert_count);
}

void test_listed_operation_is_still_held(void) {
  usbd_edpt_stall(0, EP_IN);
  TEST_ASSERT_FALSE(stall_irq_on);
  TEST_ASSERT_EQUAL(0, assert_count);
}

void test_endpoint_close_keeps_the_handler_out(void) {
  usbd_edpt_close(0, EP_IN);
  TEST_ASSERT_FALSE(close_irq_on);
  TEST_ASSERT_EQUAL(0, assert_count);
}
