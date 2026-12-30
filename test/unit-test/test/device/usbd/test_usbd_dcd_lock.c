/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// TUP_DCD_STACK_LOCK: usbd holds its critical section across every controller driver operation the mask lists, so the
// driver's interrupt handler never runs inside one. The driver below checks that at each entry and raises its
// interrupt there; without an OS the critical section masks the USB IRQ, so the interrupt waits for the unmask.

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

// Never reached: these tests read no device or string descriptor
uint8_t const *tud_descriptor_device_cb(void) {
  return NULL;
}

// A configuration with no interface, for SET_CONFIGURATION
uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  static const uint8_t desc_cfg[] = {TUD_CONFIG_DESCRIPTOR(1, 0, 0, TUD_CONFIG_DESC_LEN, 0, 100)};
  return desc_cfg;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

static const tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};

enum { EP_OUT = 0x01, EP_IN = 0x81 };

static const tusb_desc_endpoint_t desc_ep = {
  .bLength          = sizeof(tusb_desc_endpoint_t),
  .bDescriptorType  = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = EP_IN,
  .bmAttributes     = {.xfer = TUSB_XFER_BULK},
  .wMaxPacketSize   = 64,
};

static uint8_t   xfer_buf[8];
static tu_fifo_t xfer_ff;

// The USB IRQ line: raised while masked, it is taken at the unmask
static bool     irq_on;
static bool     irq_pending;
static bool     in_handler;
static unsigned irq_disables;
static unsigned handled;
static void (*handler_body)(void);

static void irq_raise(void) {
  if (irq_on && !in_handler) {
    tud_int_handler(0);
  } else {
    irq_pending = true;
  }
}

static void irq_enable(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  irq_on = true;
  if (irq_pending) {
    irq_pending = false;
    tud_int_handler(0);
  }
}

static void irq_disable(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  irq_on = false;
  irq_disables++;
}

// Driver operations: each needs the handler kept out, and the hardware may raise the interrupt during any of them
static unsigned ops;
static bool     in_op;
static bool     op_result;
static void (*op_body)(void);

static void op(void) {
  TEST_ASSERT_TRUE_MESSAGE(in_handler || !irq_on, "driver operation entered without the lock");
  ops++;
  in_op = true;
  if (!in_handler) {
    irq_raise();
  }
  if (op_body != NULL) {
    op_body();
  }
  in_op = false;
}

static void dcd_handler(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  TEST_ASSERT_FALSE_MESSAGE(in_op, "interrupt handler ran inside a driver operation");
  handled++;
  in_handler = true;
  if (handler_body != NULL) {
    handler_body();
  }
  in_handler = false;
}

static bool drv_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *ep, int num_calls) {
  (void) rhport; (void) ep; (void) num_calls;
  op();
  return op_result;
}

static bool drv_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr,
                          int num_calls) {
  (void) buffer; (void) total_bytes; (void) num_calls;
  TEST_ASSERT_EQUAL(in_handler, is_isr);
  TEST_ASSERT_TRUE_MESSAGE(usbd_edpt_busy(rhport, ep_addr), "endpoint not busy before the driver has the transfer");
  op();
  return op_result;
}

static bool drv_edpt_xfer_fifo(uint8_t rhport, uint8_t ep_addr, tu_fifo_t *ff, uint16_t total_bytes, bool is_isr,
                               int num_calls) {
  (void) ff; (void) total_bytes; (void) num_calls;
  TEST_ASSERT_EQUAL(in_handler, is_isr);
  TEST_ASSERT_TRUE_MESSAGE(usbd_edpt_busy(rhport, ep_addr), "endpoint not busy before the driver has the transfer");
  op();
  return op_result;
}

static void drv_edpt(uint8_t rhport, uint8_t ep_addr, int num_calls) {
  (void) rhport; (void) ep_addr; (void) num_calls;
  op();
}

static void drv_edpt_close_all(uint8_t rhport, int num_calls) {
  (void) rhport; (void) num_calls;
  op();
}

static void drv_sof_enable(uint8_t rhport, bool en, int num_calls) {
  (void) rhport; (void) en; (void) num_calls;
  op();
}

static void drv_set_address(uint8_t rhport, uint8_t dev_addr, int num_calls) {
  (void) rhport; (void) dev_addr; (void) num_calls;
  op();
}

static void drv_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t *request, int num_calls) {
  (void) rhport; (void) request; (void) num_calls;
  op();
}

static bool drv_edpt_iso_alloc(uint8_t rhport, uint8_t ep_addr, uint16_t largest_packet_size, int num_calls) {
  (void) rhport; (void) ep_addr; (void) largest_packet_size; (void) num_calls;
  op();
  return op_result;
}

void setUp(void) {
  assert_count = 0;
  irq_on = false;
  irq_pending = false;
  in_handler = false;
  irq_disables = 0;
  handled = 0;
  handler_body = NULL;
  ops = 0;
  in_op = false;
  op_result = true;
  op_body = NULL;

  dcd_int_enable_Stub(irq_enable);
  dcd_int_disable_Stub(irq_disable);
  dcd_int_handler_Stub(dcd_handler);
  dcd_edpt_open_Stub(drv_edpt_open);
  dcd_edpt_xfer_Stub(drv_edpt_xfer);
  dcd_edpt_xfer_fifo_Stub(drv_edpt_xfer_fifo);
  dcd_edpt_stall_Stub(drv_edpt);
  dcd_edpt_clear_stall_Stub(drv_edpt);
  dcd_sof_enable_Stub(drv_sof_enable);
  dcd_edpt_close_all_Stub(drv_edpt_close_all);
  dcd_set_address_Stub(drv_set_address);
  dcd_edpt0_status_complete_Stub(drv_edpt0_status_complete);
  dcd_edpt0_setup_begin_IgnoreAndReturn(true);
  dcd_edpt_iso_alloc_Stub(drv_edpt_iso_alloc);
  dcd_edpt_iso_activate_Stub(drv_edpt_open);

  mscd_init_Expect();
  dcd_init_IgnoreAndReturn(true);
  TEST_ASSERT_TRUE(tusb_init(0, &dev_init));
  TEST_ASSERT_TRUE(irq_on);
}

void tearDown(void) {
  TEST_ASSERT_TRUE(irq_on); // every lock was released
  TEST_ASSERT_FALSE(irq_pending);
  dcd_disconnect_Ignore();
  dcd_deinit_IgnoreAndReturn(true);
  mscd_deinit_IgnoreAndReturn(true);
  TEST_ASSERT_TRUE(tud_deinit(0));
}

// One operation ran under the lock, and the interrupt it raised was taken once, after it
static void expect_op(unsigned count) {
  TEST_ASSERT_EQUAL(count, ops);
  TEST_ASSERT_EQUAL(count, handled);
  TEST_ASSERT_TRUE(irq_on);
  TEST_ASSERT_EQUAL(0, assert_count);
  ops = 0;
  handled = 0;
}

void test_endpoint_operations_keep_the_handler_out(void) {
  TEST_ASSERT_TRUE(usbd_edpt_open(0, &desc_ep));
  expect_op(1);

  TEST_ASSERT_TRUE(usbd_edpt_xfer(0, EP_IN, xfer_buf, sizeof(xfer_buf), false));
  expect_op(1);

  usbd_edpt_stall(0, EP_IN);
  expect_op(1);

  usbd_edpt_clear_stall(0, EP_IN);
  expect_op(1);

  TEST_ASSERT_TRUE(usbd_edpt_xfer_fifo(0, EP_IN, &xfer_ff, sizeof(xfer_buf), false));
  expect_op(1);

  usbd_sof_enable(0, SOF_CONSUMER_USER, true);
  expect_op(1);
  usbd_sof_enable(0, SOF_CONSUMER_USER, false);
  expect_op(1);

  TEST_ASSERT_TRUE(usbd_edpt_iso_alloc(0, EP_IN, 64));
  expect_op(1);
  TEST_ASSERT_TRUE(usbd_edpt_iso_activate(0, &desc_ep));
  expect_op(1);
}

void test_refused_operations_release_the_lock(void) {
  op_result = false;

  TEST_ASSERT_FALSE(usbd_edpt_open(0, &desc_ep));
  expect_op(1);

  TEST_ASSERT_FALSE(usbd_edpt_xfer(0, EP_IN, xfer_buf, sizeof(xfer_buf), false));
  expect_op(1);
  TEST_ASSERT_FALSE(usbd_edpt_busy(0, EP_IN));

  TEST_ASSERT_FALSE(usbd_edpt_xfer_fifo(0, EP_IN, &xfer_ff, sizeof(xfer_buf), false));
  expect_op(1);
  TEST_ASSERT_FALSE(usbd_edpt_busy(0, EP_IN));

  TEST_ASSERT_FALSE(usbd_edpt_iso_alloc(0, EP_IN, 64));
  expect_op(1);
  TEST_ASSERT_FALSE(usbd_edpt_iso_activate(0, &desc_ep));
  expect_op(1);
}

void test_set_address_and_its_status_keep_the_handler_out(void) {
  const tusb_control_request_t set_address = {
    .bmRequestType = 0x00, .bRequest = TUSB_REQ_SET_ADDRESS, .wValue = 5, .wIndex = 0, .wLength = 0};

  dcd_event_setup_received(0, (const uint8_t *) &set_address, false);
  tud_task();
  expect_op(1); // dcd_set_address(), which also answers the status stage

  dcd_event_xfer_complete(0, TU_EP0_IN, 0, XFER_RESULT_SUCCESS, false);
  tud_task();
  expect_op(1); // dcd_edpt0_status_complete()
}

void test_control_stall_holds_the_lock_once_for_both_endpoints(void) {
  const tusb_control_request_t unknown = {
    .bmRequestType = 0x40, .bRequest = 0x55, .wValue = 0, .wIndex = 0, .wLength = 0}; // vendor, to no one

  dcd_event_setup_received(0, (const uint8_t *) &unknown, false);
  tud_task();
  TEST_ASSERT_EQUAL(2, ops);
  TEST_ASSERT_EQUAL(1, handled); // raised in both, taken once: one hold covers the pair
  TEST_ASSERT_EQUAL(0, assert_count);
}

static void set_configuration(uint8_t cfg_num) {
  const tusb_control_request_t request = {
    .bmRequestType = 0x00, .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = cfg_num, .wIndex = 0, .wLength = 0};
  dcd_event_setup_received(0, (const uint8_t *) &request, false);
  tud_task();
}

// Leaving a configuration turns SOF off and closes every endpoint under two holds, so an interrupt raised in the
// first is taken between them
void test_configuration_switch_holds_the_lock_per_operation(void) {
  set_configuration(1);
  expect_op(1); // the status stage
  dcd_event_xfer_complete(0, TU_EP0_IN, 0, XFER_RESULT_SUCCESS, false);
  tud_task();
  expect_op(1); // dcd_edpt0_status_complete()

  mscd_reset_Expect(0);
  set_configuration(0);
  expect_op(3); // dcd_sof_enable(false), dcd_edpt_close_all(), the status stage
}

static void bus_reset_in_handler(void) {
  dcd_event_bus_reset(0, TUSB_SPEED_FULL, true);
}

// The endpoint is marked busy before the lock is taken and the reset raised inside the submission is only queued at
// the unmask: the caller sees its transfer accepted, and the task then resets the endpoint
void test_bus_reset_raised_by_a_transfer_is_processed_after_it(void) {
  handler_body = bus_reset_in_handler;
  TEST_ASSERT_TRUE(usbd_edpt_xfer(0, EP_IN, xfer_buf, sizeof(xfer_buf), false));
  expect_op(1);
  TEST_ASSERT_TRUE(usbd_edpt_busy(0, EP_IN));

  handler_body = NULL;
  mscd_reset_Expect(0);
  tud_task();
  TEST_ASSERT_FALSE(usbd_edpt_busy(0, EP_IN));
  TEST_ASSERT_EQUAL(0, ops);
}

static void xfer_in_handler(void) {
  const unsigned before = irq_disables;
  TEST_ASSERT_TRUE(usbd_edpt_xfer(0, EP_IN, xfer_buf, sizeof(xfer_buf), true));
  TEST_ASSERT_TRUE(usbd_edpt_xfer_fifo(0, EP_OUT, &xfer_ff, sizeof(xfer_buf), true));
  TEST_ASSERT_EQUAL(before, irq_disables);
}

// A class xfer_isr re-arming its endpoint: the handler is the one running, so there is nothing to keep out
void test_transfer_from_the_handler_takes_nothing(void) {
  handler_body = xfer_in_handler;
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(2, ops);
  TEST_ASSERT_EQUAL(1, handled);
  TEST_ASSERT_EQUAL(0, assert_count);
}

static void stall_inside_op(void) {
  op_body = NULL;
  usbd_edpt_stall(0, EP_IN);
}

// A listed operation must not call back into the stack: its lock does not nest, and no OS-less build hides that
void test_operation_calling_back_into_the_stack_is_reported(void) {
  op_body = stall_inside_op;
  TEST_ASSERT_TRUE(usbd_edpt_xfer(0, EP_IN, xfer_buf, sizeof(xfer_buf), false));
  TEST_ASSERT_EQUAL(2, ops);
  TEST_ASSERT_EQUAL(1, assert_count);
}
