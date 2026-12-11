/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

// Built with CFG_TUSB_OS_HAS_SCHEDULER=1 on osal_none: its single task handle and no-op mutex are replaced below, in
// usbh.c only, so a test can run code as another task and at a mutex release, as a preemptive scheduler would.
#include "tusb.h"

static osal_task_handle_t test_task_current(void);
static bool test_mutex_unlock(void);
static void test_task_delay(uint32_t msec);

#define osal_task_get_current_handle() test_task_current()
#undef osal_mutex_unlock
#define osal_mutex_unlock(_mutex_hdl) test_mutex_unlock()
#define osal_task_delay(_msec) test_task_delay(_msec)

#include "host/usbh.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("usbh_test_hcd_stubs.c")

enum {
  RHPORT    = 0,
  DADDR     = 1,
  DELAY_MAX = 100, // a waiting task not woken by then never is
};

#define USBH_TASK ((osal_task_handle_t) 1)
#define APP_TASK  ((osal_task_handle_t) 2)

static osal_task_handle_t current_task;
static void (*unlock_hook)(void); // runs once, as another task, at the next mutex release
static unsigned delay_count;
static bool setup_send_result;
static unsigned setup_send_count;
static unsigned async_complete_count;
static xfer_result_t async_result;

static const tusb_control_request_t request = {.bmRequestType = 0x40, .bRequest = 1};

static osal_task_handle_t test_task_current(void) {
  return current_task;
}

static bool test_mutex_unlock(void) {
  void (*hook)(void) = unlock_hook;
  unlock_hook = NULL;
  if (hook != NULL) {
    hook();
  }
  return true;
}

static void test_task_delay(uint32_t msec) {
  (void) msec;
  if (++delay_count > DELAY_MAX) {
    TEST_FAIL_MESSAGE("waiting task never woken");
  }
}

bool hcd_setup_send(uint8_t rhport, uint8_t daddr, const uint8_t setup_packet[8]) {
  (void) rhport;
  (void) daddr;
  (void) setup_packet;
  setup_send_count++;
  return setup_send_result;
}

static void async_complete(tuh_xfer_t *xfer) {
  async_complete_count++;
  async_result = xfer->result;
}

static bool submit(tuh_xfer_cb_t complete_cb, tuh_xfer_t *xfer) {
  *xfer = (tuh_xfer_t) {.daddr = DADDR, .ep_addr = 0, .setup = &request, .complete_cb = complete_cb};
  return tuh_control_xfer(xfer);
}

static void submit_async(void) {
  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(async_complete, &xfer));
}

// the FUNC_CALL wakes posted to the usbh task's queue
static unsigned drain_wakes(void) {
  unsigned count = 0;
  hcd_event_t event;
  while (osal_queue_receive(_usbh_q, &event, 0)) {
    TEST_ASSERT_EQUAL(USBH_EVENT_FUNC_CALL, event.event_id);
    TEST_ASSERT_NULL(event.func_call.func);
    count++;
  }
  return count;
}

static void close_device_as_usbh_task(void) {
  const osal_task_handle_t caller = current_task;
  current_task = USBH_TASK;
  usbh_device_close(RHPORT, DADDR);
  current_task = caller;
}

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
void setUp(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  for (uint8_t i = 0; i < TOTAL_DEVICES; i++) {
    clear_device(&_usbh_devices[i]);
  }
  _usbh_controller_id = RHPORT;
  _usbh_data.enumerating_daddr = TUSB_INDEX_INVALID_8;
  _usbh_q = osal_queue_create(&_usbh_qdef);
  tu_fifo_clear(&_usbh_pending_ctrl_q);

  _usbh_data.task_hdl  = USBH_TASK;
  current_task         = APP_TASK;
  unlock_hook          = NULL;
  delay_count          = 0;
  setup_send_result    = true;
  setup_send_count     = 0;
  async_complete_count = 0;
  async_result         = XFER_RESULT_INVALID;

  usbh_device_t *dev   = get_device(DADDR);
  dev->bus_info.rhport = RHPORT;
  dev->connected       = 1;
  dev->addressed       = 1;
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// Sync request cancelled between its claim and its send
//--------------------------------------------------------------------+
void test_sync_control_cancelled_before_send_is_not_sent(void) {
  unlock_hook = close_device_as_usbh_task;

  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(NULL, &xfer));

  TEST_ASSERT_NULL(unlock_hook);
  TEST_ASSERT_EQUAL(0, setup_send_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, xfer.result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

//--------------------------------------------------------------------+
// control_xfer_wake_pending()
//--------------------------------------------------------------------+
void test_refused_send_wakes_usbh_task_for_queued_request(void) {
  setup_send_result = false;
  unlock_hook = submit_async; // another task queues behind the claimed slot

  tuh_xfer_t xfer;
  TEST_ASSERT_FALSE(submit(NULL, &xfer));

  TEST_ASSERT_NULL(unlock_hook);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(1, drain_wakes());
}

void test_refused_send_without_queued_request_posts_nothing(void) {
  setup_send_result = false;

  tuh_xfer_t xfer;
  TEST_ASSERT_FALSE(submit(NULL, &xfer));

  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(0, drain_wakes());
}

void test_ep0_abort_wakes_usbh_task_for_queued_request(void) {
  submit_async();
  submit_async(); // queued behind the first
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(1, drain_wakes()); // the first one's deadline

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(1, drain_wakes());
}

void test_ep0_abort_without_queued_request_posts_nothing(void) {
  submit_async();
  TEST_ASSERT_EQUAL(1, drain_wakes());

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(0, drain_wakes());
}

void test_ep0_abort_from_usbh_task_posts_nothing(void) {
  submit_async();
  submit_async();
  TEST_ASSERT_EQUAL(1, drain_wakes());

  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, drain_wakes());
}
