/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// usbd events on a full queue, posted by a DCD that completes a transfer inside dcd_edpt_xfer(). The sends
// usbd.c asks to wait are simulated as FreeRTOS, Zephyr, ThreadX and STK do them: the usbd task runs while the
// application waits, and a wait nothing can end is counted instead of hanging. No OSAL port's own send is tested.

#include "unity.h"

void queue_full_breakpoint_hook(void);
#define CFG_TUSB_DEBUG_BREAKPOINT queue_full_breakpoint_hook

#include "tusb.h"

static bool waiting_queue_send(osal_queue_t qhdl, void const *data, bool in_isr);
#define osal_queue_send(_qhdl, _data, _in_isr) waiting_queue_send(_qhdl, _data, _in_isr)
#define osal_queue_send_ext(_qhdl, _data, _in_isr, _wait) \
  ((_wait) ? waiting_queue_send(_qhdl, _data, _in_isr) : (osal_queue_send_ext)(_qhdl, _data, _in_isr, false))

#include "device/usbd.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

enum { EP_OUT = 0x01, XFER_LEN = 8 };

static const uint8_t desc_configuration[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 9 + 7, 0, 100),
  9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0,
  7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0,
};

static bool in_usbd_task;
static unsigned deadlock_count;
static unsigned breakpoint_count;
static unsigned reset_count;
static unsigned complete_count;
static bool fill_and_submit; // in the next completion callback
static bool submit_result;
static uintptr_t queued_count; // deferred calls queued
static uintptr_t called_count; // deferred calls run, in the order they were queued
CFG_TUSB_MEM_ALIGN static uint8_t buffer[64];

void queue_full_breakpoint_hook(void) {
  breakpoint_count++;
}

uint32_t tusb_time_millis_api(void) {
  return 0;
}

uint8_t const *tud_descriptor_device_cb(void) {
  return NULL;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return desc_configuration;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

static void run_usbd_task(void) {
  in_usbd_task = true;
  while (tud_task_event_ready()) {
    tud_task();
  }
  in_usbd_task = false;
}

static bool waiting_queue_send(osal_queue_t qhdl, void const *data, bool in_isr) {
  if (!(osal_queue_send)(qhdl, data, in_isr)) {
    if (in_isr) {
      return false;
    }
    if (in_usbd_task) {
      deadlock_count++; // the only task that makes space
      return false;
    }
    run_usbd_task();
    if (deadlock_count > 0) {
      return false;
    }
    return (osal_queue_send)(qhdl, data, in_isr);
  }
  return true;
}

//--------------------------------------------------------------------+
// A class with one bulk OUT endpoint
//--------------------------------------------------------------------+
static void deferred_call(void *param) {
  if ((uintptr_t) param == called_count) {
    called_count++;
  }
}

static void isr_fills_queue(void) {
  while ((osal_queue_send)(_usbd_q, &((dcd_event_t) {
    .event_id = USBD_EVENT_FUNC_CALL, .func_call = {.func = deferred_call, .param = (void *) queued_count}}), true)) {
    queued_count++;
  }
}

static bool class_submit(void) {
  usbd_edpt_rx_consume(RHPORT, EP_OUT);
  TEST_ASSERT_TRUE(usbd_edpt_claim(RHPORT, EP_OUT));
  return usbd_edpt_xfer(RHPORT, EP_OUT, buffer, XFER_LEN, false);
}

static void class_reset(uint8_t rhport) {
  (void) rhport;
  reset_count++;
}

static uint16_t class_open(uint8_t rhport, tusb_desc_interface_t const *desc_itf, uint16_t max_len) {
  TEST_ASSERT_TRUE(usbd_edpt_open(rhport, (tusb_desc_endpoint_t const *) tu_desc_next(desc_itf)));
  return max_len;
}

static bool class_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
  (void) rhport;
  (void) stage;
  (void) request;
  return false;
}

static bool class_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  (void) rhport;
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, ep_addr);
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, result);
  TEST_ASSERT_EQUAL(XFER_LEN, xferred_bytes);
  complete_count++;
  if (fill_and_submit) {
    fill_and_submit = false;
    isr_fills_queue();
    submit_result = class_submit();
  }
  return true;
}

static usbd_class_driver_t const class_driver = {
  .name = "TEST",
  .reset = class_reset,
  .open = class_open,
  .control_xfer_cb = class_control_xfer_cb,
  .xfer_cb = class_xfer_cb,
};

static bool test_edpt_xfer(uint8_t rhport, uint8_t ep, uint8_t *buf, uint16_t len, bool is_isr, int n) {
  if (tu_edpt_number(ep) == 0) {
    return ep0_test_edpt_xfer(rhport, ep, buf, len, is_isr, n);
  }
  dcd_event_xfer_complete(rhport, ep, len, XFER_RESULT_SUCCESS, is_isr); // the data was waiting
  return true;
}

static void configure(void) {
  host_bus_reset();
  host_set_config(1);
  TEST_ASSERT_TRUE(tud_mounted());
}

// the endpoint takes a transfer, and its completion reaches the class
static void check_transfer_works(void) {
  unsigned const count = complete_count;
  TEST_ASSERT_TRUE(class_submit());
  run_usbd_task();
  TEST_ASSERT_EQUAL(count + 1, complete_count);
}

void setUp(void) {
  ep0_test_init();
  dcd_edpt_xfer_Stub(test_edpt_xfer);
  // usbd.c is included, so its weak usbd_app_driver_get_cb() cannot be overridden here
  _app_driver = &class_driver;
  _app_driver_count = 1;
  fill_and_submit = false;
  run_usbd_task(); // what a failed test left queued
  queued_count = 0;
  called_count = 0;
  configure();
  deadlock_count = 0;
  breakpoint_count = 0;
  reset_count = 0;
  complete_count = 0;
}

void tearDown(void) {
}

// The usbd task is the only one that makes space in the queue
void test_submit_in_callback(void) {
  fill_and_submit = true;
  TEST_ASSERT_TRUE(class_submit());
  run_usbd_task();

  TEST_ASSERT_EQUAL(0, deadlock_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
  TEST_ASSERT_TRUE(submit_result);
  TEST_ASSERT_EQUAL(1, complete_count); // the second completion was dropped
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_QUEUE_SZ, called_count);
  check_transfer_works();
}

// The application submits with a mutex held that the class reset takes, as USBTMC does: it must not wait for the usbd
// task, which is about to run that reset
void test_submit_with_class_mutex_held(void) {
  dcd_event_bus_reset(RHPORT, TUSB_SPEED_FULL, true);
  isr_fills_queue();
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_QUEUE_SZ - 1, queued_count);

  TEST_ASSERT_TRUE(class_submit());
  TEST_ASSERT_EQUAL(0, deadlock_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
  TEST_ASSERT_EQUAL(0, reset_count); // returned without the usbd task having run
  TEST_ASSERT_TRUE(usbd_edpt_claim(RHPORT, EP_OUT));
  TEST_ASSERT_TRUE(usbd_edpt_release(RHPORT, EP_OUT));

  run_usbd_task();
  TEST_ASSERT_EQUAL(1, reset_count);
  TEST_ASSERT_EQUAL(0, complete_count);
  TEST_ASSERT_EQUAL(queued_count, called_count);
  configure();
  check_transfer_works();
}

// MUSB replays a SETUP it held back when the usbd task arms the previous status stage
void test_setup_dropped_in_task(void) {
  tusb_control_request_t const get_config = {
    .bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_CONFIGURATION, .wLength = 1};
  isr_fills_queue();
  in_usbd_task = true;
  dcd_event_setup_received(RHPORT, (uint8_t const *) &get_config, false);
  TEST_ASSERT_EQUAL(0, deadlock_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);

  run_usbd_task();
  TEST_ASSERT_EQUAL(ep0_cursor, ep0_count); // not served
  host_setup_ok(&get_config); // the host's retry is
  host_complete_ep0(EP_CTRL_IN, 1);
  host_complete_ep0(EP_CTRL_OUT, 0);
}

// tud_disconnect() in an application task, on a DCD that reports the unplug itself: the event waits for space
void test_unplug_waits_for_space(void) {
  isr_fills_queue();
  dcd_event_bus_signal(RHPORT, DCD_EVENT_UNPLUGGED, false);
  TEST_ASSERT_EQUAL(queued_count, called_count); // the usbd task ran meanwhile

  run_usbd_task();
  TEST_ASSERT_EQUAL(1, reset_count);
}

void test_defer_func_waits_for_space(void) {
  isr_fills_queue();
  TEST_ASSERT_TRUE(usbd_defer_func(deferred_call, (void *) queued_count, false));
  TEST_ASSERT_EQUAL(queued_count, called_count); // the usbd task ran meanwhile
  run_usbd_task();
  TEST_ASSERT_EQUAL(queued_count + 1, called_count);
}
