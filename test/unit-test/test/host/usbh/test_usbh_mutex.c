/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// _usbh_mutex lifetime: created once, kept across deinit/reinit, so a task preempted between its check and the lock
// never takes a deleted mutex.

#include "unity.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"

TU_VERIFY_STATIC(OSAL_MUTEX_REQUIRED, "the mutex lifetime needs real mutexes");

static unsigned mutex_creates;
static bool     fail_create;      // the next create fails
static void   (*lock_hook)(void); // runs once, as another task, right before the next take

static osal_mutex_t test_mutex_create(osal_mutex_def_t* mdef) {
  if (fail_create) {
    fail_create = false;
    return NULL;
  }
  mutex_creates++;
  return (osal_mutex_create)(mdef);
}

TU_ATTR_UNUSED static bool test_mutex_delete(osal_mutex_t mutex_hdl) {
  (void) mutex_hdl;
  TEST_FAIL_MESSAGE("_usbh_mutex deleted");
  return false;
}

static bool test_mutex_lock(osal_mutex_t* mutex_slot, uint32_t msec);

#define osal_mutex_create(_mdef)         test_mutex_create(_mdef)
#define osal_mutex_delete(_hdl)          test_mutex_delete(_hdl)
// takes the handle after the hook, as a preempted task reads it once it runs again
#define osal_mutex_lock(_mutex_hdl, _ms, _in_isr) test_mutex_lock(&(_mutex_hdl), _ms)

#include "host/usbh.c"

#undef osal_mutex_create
#undef osal_mutex_delete
#undef osal_mutex_lock

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("hub.c")

#include "mock_hcd.h"

static bool test_mutex_lock(osal_mutex_t* mutex_slot, uint32_t msec) {
  void (*hook)(void) = lock_hook;
  lock_hook = NULL;
  if (hook != NULL) {
    hook();
  }
  TEST_ASSERT_EQUAL_PTR(&_usbh_mutexdef, *mutex_slot);
  return (osal_mutex_lock)(*mutex_slot, msec, false);
}

enum { DADDR = 1 };

static const tusb_rhport_init_t host_init = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO};
static const tusb_control_request_t request = {.bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_STATUS, .wLength = 0};
static unsigned complete_count;
static xfer_result_t complete_result;

uint32_t tusb_time_millis_api(void) {
  return 0;
}

static void control_complete(tuh_xfer_t* xfer) {
  complete_count++;
  complete_result = xfer->result;
}

static bool submit(uint8_t daddr, tuh_xfer_cb_t complete_cb) {
  tuh_xfer_t xfer = {.daddr = daddr, .ep_addr = 0, .setup = &request, .complete_cb = complete_cb};
  return tuh_control_xfer(&xfer);
}

static void init_stack(void) {
  hcd_init_ExpectAndReturn(0, &host_init, true);
  TEST_ASSERT_TRUE(tuh_rhport_init(0, &host_init));
}

static void deinit_stack(void) {
  hcd_deinit_ExpectAndReturn(0, true);
  TEST_ASSERT_TRUE(tuh_deinit(0));
}

static void connect_device(void) {
  usbh_device_t* dev   = get_device(DADDR);
  dev->bus_info.rhport = 0;
  dev->connected       = 1;
  dev->addressed       = 1;
}

static void assert_mutex_kept(unsigned creates) {
  TEST_ASSERT_EQUAL_PTR(&_usbh_mutexdef, _usbh_mutex);
  TEST_ASSERT_EQUAL_UINT(creates, mutex_creates);
}

static void fail_on_lock(void) {
  TEST_FAIL_MESSAGE("_usbh_mutex taken");
}

void setUp(void) {
  hcd_int_disable_Ignore();
  hcd_int_enable_Ignore();
  hcd_device_close_Ignore();
  hcd_edpt_abort_xfer_IgnoreAndReturn(true);
  if (tuh_inited()) {
    deinit_stack();
  }
  _usbh_mutex    = NULL; // a fresh boot for each test
  mutex_creates  = 0;
  fail_create    = false;
  lock_hook      = NULL;
  complete_count = 0;
}

void tearDown(void) {
}

void test_mutex_kept_across_deinit_and_reinit(void) {
  init_stack();
  deinit_stack();
  assert_mutex_kept(1);
  TEST_ASSERT_EQUAL_UINT16(1, _usbh_mutexdef.count); // unheld

  init_stack();
  deinit_stack();
  assert_mutex_kept(1);
  TEST_ASSERT_EQUAL_UINT16(1, _usbh_mutexdef.count);
}

void test_mutex_kept_across_failed_hcd_init(void) {
  hcd_init_ExpectAndReturn(0, &host_init, false);
  TEST_ASSERT_FALSE(tuh_rhport_init(0, &host_init));
  TEST_ASSERT_FALSE(tuh_inited());
  assert_mutex_kept(1);

  init_stack();
  assert_mutex_kept(1);
}

// a create would reset the count of a mutex another task still holds
void test_reinit_while_mutex_held_does_not_recreate_it(void) {
  init_stack();
  deinit_stack();
  TEST_ASSERT_TRUE((osal_mutex_lock)(_usbh_mutex, OSAL_TIMEOUT_WAIT_FOREVER, false));

  init_stack();
  assert_mutex_kept(1);
  TEST_ASSERT_EQUAL_UINT16(0, _usbh_mutexdef.count);
  TEST_ASSERT_TRUE((osal_mutex_unlock)(_usbh_mutex, false));
}

void test_failed_mutex_create_is_retried_by_next_init(void) {
  fail_create = true;
  TEST_ASSERT_FALSE(tuh_rhport_init(0, &host_init));
  TEST_ASSERT_FALSE(tuh_inited());
  TEST_ASSERT_NULL(_usbh_mutex);

  init_stack();
  assert_mutex_kept(1);
}

// tuh_deinit() runs after the request passed its check and before it takes the lock
void test_control_xfer_preempted_by_deinit_takes_live_mutex(void) {
  init_stack();
  connect_device();
  lock_hook = deinit_stack;

  TEST_ASSERT_FALSE(submit(DADDR, control_complete));
  TEST_ASSERT_NULL(lock_hook);
  assert_mutex_kept(1);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, complete_count);
}

static bool deinit_refused;

static void try_deinit_stack(void) {
  deinit_refused = !tuh_deinit(0);
}

// an inline abort counts as the usbh task's work: a deinit preempting it before its lock is refused, the abort goes on
// with the live mutex
void test_ep0_abort_refuses_deinit_preempting_its_lock(void) {
  init_stack();
  connect_device();
  TEST_ASSERT_TRUE(submit(DADDR, control_complete));
  deinit_refused = false;
  lock_hook      = try_deinit_stack;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_NULL(lock_hook);
  TEST_ASSERT_TRUE(deinit_refused);
  TEST_ASSERT_TRUE(tuh_inited());
  assert_mutex_kept(1);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, complete_result);
  TEST_ASSERT_EQUAL(0, _usbh_data.task_depth);
}

// before the first init the mutex does not exist, and dev0 is not connected though enumerating_daddr is still zero
void test_control_xfer_before_first_init_is_refused_before_lock(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  TEST_ASSERT_FALSE(tuh_connected(0));
  lock_hook = fail_on_lock;

  TEST_ASSERT_FALSE(submit(0, control_complete));
  TEST_ASSERT_FALSE(submit(0, NULL));
  TEST_ASSERT_EQUAL(0, mutex_creates);
  TEST_ASSERT_EQUAL(0, complete_count);

  lock_hook = NULL;
  init_stack();
  _usbh_data.enumerating_daddr = 0;
  TEST_ASSERT_TRUE(tuh_connected(0));
}
