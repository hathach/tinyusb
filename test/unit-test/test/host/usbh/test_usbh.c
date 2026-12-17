/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "host/usbh_pvt.h"

TEST_SOURCE_FILE("usbh.c")

#include "mock_hcd.h"

static uint32_t now_ms;
static unsigned callback_count;
static unsigned breakpoint_count; // TU_BREAKPOINT() hits, see CFG_TUSB_DEBUG_BREAKPOINT in project.yml

void usbh_breakpoint_hook(void) {
  breakpoint_count++;
}

uint32_t tusb_time_millis_api(void) {
  return now_ms;
}

static void deferred_callback(uintptr_t param) {
  TEST_ASSERT_EQUAL(123, param);
  callback_count++;
}

// application class driver counting the stack's setup and teardown of class drivers
static unsigned driver_init_count;
static unsigned driver_deinit_count;
static void (*driver_deinit_hook)(void); // runs once from the next class driver deinit

static bool counting_init(void) {
  driver_init_count++;
  return true;
}

static bool counting_deinit(void) {
  driver_deinit_count++;
  void (*hook)(void) = driver_deinit_hook;
  driver_deinit_hook = NULL;
  if (hook != NULL) {
    hook();
  }
  return true;
}

static uint16_t counting_open(uint8_t rhport, uint8_t dev_addr, const tusb_desc_interface_t *itf_desc, uint16_t max_len) {
  (void) rhport;
  (void) dev_addr;
  (void) itf_desc;
  (void) max_len;
  return 0;
}

static void counting_close(uint8_t dev_addr) {
  (void) dev_addr;
}

static const usbh_class_driver_t counting_driver = {
  .name   = "COUNT",
  .init   = counting_init,
  .deinit = counting_deinit,
  .open   = counting_open,
  .close  = counting_close,
};

usbh_class_driver_t const* usbh_app_driver_get_cb(uint8_t* driver_count) {
  *driver_count = 1;
  return &counting_driver;
}

static bool setup_send_stalls(uint8_t rhport, uint8_t daddr, uint8_t const setup_packet[8], int num_calls) {
  (void) rhport;
  (void) setup_packet;
  (void) num_calls;
  hcd_event_xfer_complete(daddr, 0x00, 0, XFER_RESULT_STALLED, false);
  return true;
}

static const tusb_rhport_init_t host_init = {
  .role = TUSB_ROLE_HOST,
  .speed = TUSB_SPEED_AUTO
};

void setUp(void) {
  now_ms = 0;
  callback_count = 0;
  breakpoint_count = 0;
  hcd_int_disable_Ignore();
  hcd_int_enable_Ignore();

  if (!tuh_inited()) {
    hcd_init_ExpectAndReturn(0, &host_init, true);
    TEST_ASSERT_TRUE(tusb_init(0, &host_init));
  }
}

void tearDown(void) {
}

void test_usbh_task_idle_does_not_mask_interrupts(void) {
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  hcd_int_disable_StopIgnore();
  hcd_int_enable_StopIgnore();

  TEST_ASSERT_FALSE(tuh_task());
}

void test_usbh_task_runs_due_callback_without_queued_event(void) {
  TEST_ASSERT_TRUE(usbh_defer_func_ms_async(10, deferred_callback, 123));
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  tuh_task();
  TEST_ASSERT_EQUAL(0, callback_count);

  now_ms = 10; // The scheduler adds one tick to guarantee the requested delay.
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  tuh_task();
  TEST_ASSERT_EQUAL(0, callback_count);

  now_ms = 11;
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  tuh_task();
  TEST_ASSERT_EQUAL(1, callback_count);
  TEST_ASSERT_FALSE(tuh_task_event_ready());
}

void test_usbh_task_returns_stop_left_by_sync_control_xfer(void) {
  hcd_event_device_attach(0, false);
  TEST_ASSERT_FALSE(tuh_task()); // dev0 starts debouncing
  TEST_ASSERT_TRUE(tuh_connected(0));

  // The sync transfer's own non-stoppable poll consumes this stop event and must leave it for tuh_task()
  TEST_ASSERT_TRUE(tuh_task_stop());
  hcd_setup_send_Stub(setup_send_stalls);
  const tusb_control_request_t request = {
    .bmRequestType_bit = { .recipient = TUSB_REQ_RCPT_DEVICE, .type = TUSB_REQ_TYPE_STANDARD, .direction = TUSB_DIR_IN },
    .bRequest = TUSB_REQ_GET_STATUS,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 0
  };
  tuh_xfer_t xfer = { .daddr = 0, .ep_addr = 0, .setup = &request };
  TEST_ASSERT_TRUE(tuh_control_xfer(&xfer));
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, xfer.result);

  TEST_ASSERT_FALSE(tuh_task_event_ready());
  TEST_ASSERT_TRUE(tuh_task());
  TEST_ASSERT_FALSE(tuh_task());

  hcd_device_close_Expect(0, 0); // dev0 is closed before the controller stops
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tuh_deinit(0)); // drop the debouncing dev0; setUp() reinits the stack
}

// a failed hcd_init() releases the stack it set up, and a retry sets it up again
void test_usbh_init_retries_after_hcd_init_failure(void) {
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tuh_deinit(0));
  driver_init_count   = 0;
  driver_deinit_count = 0;

  hcd_init_ExpectAndReturn(0, &host_init, false);
  TEST_ASSERT_FALSE(tuh_rhport_init(0, &host_init));
  TEST_ASSERT_EQUAL(1, breakpoint_count); // a real failure still asserts
  TEST_ASSERT_FALSE(tuh_inited());
  TEST_ASSERT_FALSE(tuh_rhport_is_active(0));
  TEST_ASSERT_FALSE(tuh_task_event_ready());
  TEST_ASSERT_EQUAL(1, driver_init_count);
  TEST_ASSERT_EQUAL(1, driver_deinit_count);

  hcd_init_ExpectAndReturn(0, &host_init, true);
  TEST_ASSERT_TRUE(tuh_rhport_init(0, &host_init));
  TEST_ASSERT_TRUE(tuh_inited());
  TEST_ASSERT_TRUE(tuh_rhport_is_active(0));
  TEST_ASSERT_EQUAL(2, driver_init_count);
  TEST_ASSERT_EQUAL(1, driver_deinit_count);

  // the recreated event queue carries an attach
  hcd_event_device_attach(0, false);
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  tuh_task();
  TEST_ASSERT_TRUE(tuh_connected(0));

  hcd_device_close_Expect(0, 0); // dev0 is closed before the controller stops
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tuh_deinit(0)); // drop the debouncing dev0; setUp() reinits the stack
}

//--------------------------------------------------------------------+
// tuh_deinit() is refused from a callback of the stack: tuh_task_stop(), let tuh_task() return, then deinit
//--------------------------------------------------------------------+
static const tusb_control_request_t get_status_request = {
  .bmRequestType_bit = { .recipient = TUSB_REQ_RCPT_DEVICE, .type = TUSB_REQ_TYPE_STANDARD, .direction = TUSB_DIR_IN },
  .bRequest = TUSB_REQ_GET_STATUS
};

static unsigned deinit_cb_count;
static bool deinit_cb_tuh_ok;
static bool deinit_cb_tusb_ok;

static void deinit_from_xfer_cb(tuh_xfer_t *xfer) {
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, xfer->result);
  deinit_cb_count++;
  deinit_cb_tuh_ok  = tuh_deinit(0);
  deinit_cb_tusb_ok = tusb_deinit(0);
}

// dev0 debouncing, its requests STALLed as the HCD reports them
static void attach_stalling_dev0(void) {
  hcd_event_device_attach(0, false);
  TEST_ASSERT_FALSE(tuh_task());
  TEST_ASSERT_TRUE(tuh_connected(0));
  hcd_setup_send_Stub(setup_send_stalls);
  deinit_cb_count   = 0;
  deinit_cb_tuh_ok  = true;
  deinit_cb_tusb_ok = true;
}

static void submit_deinit_from_cb(void) {
  tuh_xfer_t xfer = { .daddr = 0, .ep_addr = 0, .setup = &get_status_request, .complete_cb = deinit_from_xfer_cb };
  TEST_ASSERT_TRUE(tuh_control_xfer(&xfer));
}

static void assert_deinit_refused_then_deinit(void) {
  TEST_ASSERT_EQUAL(1, deinit_cb_count);
  TEST_ASSERT_FALSE(deinit_cb_tuh_ok);
  TEST_ASSERT_FALSE(deinit_cb_tusb_ok);
  TEST_ASSERT_TRUE(tuh_inited());
  TEST_ASSERT_TRUE(tuh_connected(0));

  hcd_device_close_Expect(0, 0);
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tusb_deinit(0)); // setUp() reinits the stack
  TEST_ASSERT_FALSE(tuh_inited());
}

void test_usbh_deinit_from_task_callback_is_refused(void) {
  attach_stalling_dev0();
  submit_deinit_from_cb();

  TEST_ASSERT_FALSE(tuh_task());

  assert_deinit_refused_then_deinit();
}

// without a scheduler the sync wait runs the usbh task: a callback it runs is refused too, and the wait completes
void test_usbh_deinit_from_sync_wait_callback_is_refused(void) {
  attach_stalling_dev0();
  submit_deinit_from_cb();

  tuh_xfer_t xfer = { .daddr = 0, .ep_addr = 0, .setup = &get_status_request };
  TEST_ASSERT_TRUE(tuh_control_xfer(&xfer));
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, xfer.result);

  assert_deinit_refused_then_deinit();
}

void test_usbh_deinit_after_task_stop_returns(void) {
  hcd_event_device_attach(0, false);
  TEST_ASSERT_FALSE(tuh_task());
  TEST_ASSERT_TRUE(tuh_task_stop());
  TEST_ASSERT_TRUE(tuh_task());

  hcd_device_close_Expect(0, 0);
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tusb_deinit(0));
  TEST_ASSERT_FALSE(tuh_inited());
}

static bool deinit_cb_init_ok;
static bool deinit_cb_tusb_init_ok;

static void init_from_driver_deinit(void) {
  deinit_cb_init_ok      = tuh_rhport_init(0, &host_init);
  deinit_cb_tusb_init_ok = tusb_init(0, &host_init);
  deinit_cb_tuh_ok       = tuh_deinit(0);
}

// a class driver's deinit cannot init the stack again: the teardown around it would delete the queues it creates
void test_usbh_init_from_driver_deinit_is_refused(void) {
  driver_deinit_hook     = init_from_driver_deinit;
  deinit_cb_init_ok      = true;
  deinit_cb_tusb_init_ok = true;
  deinit_cb_tuh_ok       = true;

  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tusb_deinit(0));

  TEST_ASSERT_NULL(driver_deinit_hook);
  TEST_ASSERT_FALSE(deinit_cb_init_ok);
  TEST_ASSERT_FALSE(deinit_cb_tusb_init_ok);
  TEST_ASSERT_FALSE(deinit_cb_tuh_ok);
  TEST_ASSERT_EQUAL(0, breakpoint_count); // a refusal, not a failure
  TEST_ASSERT_FALSE(tuh_inited());
  TEST_ASSERT_FALSE(tuh_rhport_is_active(0));
  TEST_ASSERT_FALSE(tuh_task_event_ready());

  // a later init sets the stack up again, its event queue included
  hcd_init_ExpectAndReturn(0, &host_init, true);
  TEST_ASSERT_TRUE(tusb_init(0, &host_init));
  hcd_event_device_attach(0, false);
  TEST_ASSERT_TRUE(tuh_task_event_ready());
  TEST_ASSERT_FALSE(tuh_task());
  TEST_ASSERT_TRUE(tuh_connected(0));
  hcd_device_close_Expect(0, 0);
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tusb_deinit(0)); // setUp() reinits the stack
}
