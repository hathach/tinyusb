/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

void scheduler_breakpoint_hook(void);
#define CFG_TUSB_DEBUG_BREAKPOINT scheduler_breakpoint_hook

// Built with CFG_TUSB_OS_HAS_SCHEDULER=1 on osal_none: its single task handle and no-op mutex are replaced below, in
// usbh.c only, so a test can run code as another task and at a mutex release, as a preemptive scheduler would.
#include "tusb.h"

static osal_task_handle_t test_task_current(void);
static bool test_mutex_lock(void);
static bool test_mutex_unlock(void);
static bool test_queue_receive(osal_queue_t qhdl, void *data, uint32_t msec);
static void test_task_delay(uint32_t msec);
static void test_fifo_get_read_info(tu_fifo_t *f, tu_fifo_buffer_info_t *info);
bool test_hcd_edpt_abort_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr);
bool test_hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t *buffer, uint16_t buflen);

#define osal_task_get_current_handle() test_task_current()
#undef osal_mutex_lock
#define osal_mutex_lock(_mutex_hdl, _ms) test_mutex_lock()
#undef osal_mutex_unlock
#define osal_mutex_unlock(_mutex_hdl) test_mutex_unlock()
#define osal_queue_receive(_qhdl, _data, _msec) test_queue_receive(_qhdl, _data, _msec)
#define osal_task_delay(_msec) test_task_delay(_msec)
#define tu_fifo_get_read_info(_f, _info) test_fifo_get_read_info(_f, _info)
#define hcd_edpt_abort_xfer test_hcd_edpt_abort_xfer
#define hcd_edpt_xfer test_hcd_edpt_xfer

#include "host/usbh.c"

TEST_SOURCE_FILE("tusb.c")
TEST_SOURCE_FILE("tusb_fifo.c")
TEST_SOURCE_FILE("usbh_test_hcd_stubs.c")
TEST_SOURCE_FILE("usbh_remove_tree_callbacks.c") // a hcd_deinit() that succeeds, for tuh_deinit()

enum {
  RHPORT    = 0,
  DADDR     = 1,
  DADDR_2   = 2, // a second device, for EP0 aborts across devices
  DELAY_MAX = 100, // a waiting task not woken by then never is
};

#define USBH_TASK ((osal_task_handle_t) 1)
#define APP_TASK  ((osal_task_handle_t) 2)

static osal_task_handle_t current_task;
static void (*unlock_hook)(void); // runs once, as another task, at the next mutex release
static void (*lock_hook)(void);   // runs once, as another task, right before the next mutex take
static void (*receive_hook)(void); // runs once, as another task, when the next queue wait returns
static void (*send_hook)(void);   // runs once, as another task, while the next SETUP is sent: its head left the queue
static void (*fifo_hook)(void);   // runs once, as another task, inside the next scan of the request queue
static unsigned delay_count;
static bool delay_runs_task; // a waiting task's delay lets the usbh task run, as a preemptive scheduler would
static uint32_t receive_wait_ms; // the last queue wait asked for
static bool setup_send_result;
static bool setup_send_stalls; // the device STALLs every SETUP sent, its completion posted as the HCD would
static unsigned setup_send_count;
static uint16_t sent_wvalue[8]; // wValue of each SETUP sent, in order
static unsigned async_complete_count;
static xfer_result_t async_result;
static osal_task_handle_t async_task;
static unsigned hcd_abort_count;
static bool hcd_abort_result;         // false: the HCD cannot stop the stage under way
static unsigned setup_count_at_abort; // setup_send_count at the last HCD abort
static uint8_t abort_ep_addr;         // ep_addr of the last HCD abort
static unsigned xfer_count_at_abort;  // hcd_xfer_count at the last HCD abort
static bool mutex_held;
static unsigned hcd_xfer_count;
static unsigned breakpoint_count; // TU_BREAKPOINT() hits

void scheduler_breakpoint_hook(void) {
  breakpoint_count++;
}

static const tusb_control_request_t request = {.bmRequestType = 0x40, .bRequest = 1};

static osal_task_handle_t test_task_current(void) {
  return current_task;
}

static void run_hook_once(void (**hook)(void)) {
  void (*run)(void) = *hook;
  *hook = NULL;
  if (run != NULL) {
    run();
  }
}

static bool test_mutex_lock(void) {
  run_hook_once(&lock_hook);
  TEST_ASSERT_FALSE(mutex_held); // not recursive: a second take would deadlock
  mutex_held = true;
  return true;
}

static bool test_queue_receive(osal_queue_t qhdl, void *data, uint32_t msec) {
  receive_wait_ms = msec;
  const bool received = (osal_queue_receive)(qhdl, data, msec);
  run_hook_once(&receive_hook);
  return received;
}

static bool test_mutex_unlock(void) {
  TEST_ASSERT_TRUE(mutex_held);
  mutex_held = false;
  run_hook_once(&unlock_hook);
  return true;
}

static void test_fifo_get_read_info(tu_fifo_t *f, tu_fifo_buffer_info_t *info) {
  run_hook_once(&fifo_hook);
  (tu_fifo_get_read_info)(f, info);
}

static void run_usbh_task(void);

static void test_task_delay(uint32_t msec) {
  (void) msec;
  if (++delay_count > DELAY_MAX) {
    TEST_FAIL_MESSAGE("waiting task never woken");
  }
  if (delay_runs_task) {
    run_usbh_task();
  }
}

bool hcd_setup_send(uint8_t rhport, uint8_t daddr, const uint8_t setup_packet[8]) {
  (void) rhport;
  TEST_ASSERT_EQUAL_PTR(USBH_TASK, current_task); // only the usbh task starts a request
  if (setup_send_count < TU_ARRAY_SIZE(sent_wvalue)) {
    sent_wvalue[setup_send_count] = tu_le16toh(((const tusb_control_request_t *) setup_packet)->wValue);
  }
  setup_send_count++;
  run_hook_once(&send_hook);
  if (setup_send_result && setup_send_stalls) {
    hcd_event_xfer_complete(daddr, 0, 0, XFER_RESULT_STALLED, false);
  }
  return setup_send_result;
}

// observers usbh_remove_tree_callbacks.c calls
void remove_tree_umount_observer(uint8_t daddr) {
  (void) daddr;
}

void remove_tree_hcd_deinit_observer(void) {}

bool test_hcd_edpt_abort_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport;
  (void) daddr;
  TEST_ASSERT_EQUAL_PTR(USBH_TASK, current_task); // another task's EP0 abort only records it
  TEST_ASSERT_FALSE(mutex_held);
  hcd_abort_count++;
  abort_ep_addr        = ep_addr;
  setup_count_at_abort = setup_send_count;
  xfer_count_at_abort  = hcd_xfer_count;
  return hcd_abort_result;
}

bool test_hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t *buffer, uint16_t buflen) {
  (void) rhport;
  (void) daddr;
  (void) ep_addr;
  (void) buffer;
  (void) buflen;
  hcd_xfer_count++;
  return true;
}

static void async_complete(tuh_xfer_t *xfer) {
  async_complete_count++;
  async_result = xfer->result;
  async_task   = current_task;
}

static void run_usbh_task_for(uint32_t timeout_ms) {
  const osal_task_handle_t caller = current_task;
  current_task = USBH_TASK;
  (void) tuh_task_ext(timeout_ms, false);
  current_task = caller;
}

static void run_usbh_task(void) {
  run_usbh_task_for(0);
}

static bool abort_from_app_task(uint8_t daddr) {
  const osal_task_handle_t caller = current_task;
  current_task = APP_TASK;
  const bool ok = tuh_edpt_abort_xfer(daddr, 0);
  current_task = caller;
  return ok;
}

static void abort_as_app_task(void) {
  TEST_ASSERT_TRUE(abort_from_app_task(DADDR));
}

static bool submit(tuh_xfer_cb_t complete_cb, tuh_xfer_t *xfer) {
  *xfer = (tuh_xfer_t) {.daddr = DADDR, .ep_addr = 0, .setup = &request, .complete_cb = complete_cb};
  return tuh_control_xfer(xfer);
}

static void submit_async(void) {
  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(async_complete, &xfer));
}

// submitted by another task, then started by the usbh task
static void submit_async_started(void) {
  submit_async();
  run_usbh_task();
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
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

static void close_as_usbh_task(uint8_t daddr) {
  const osal_task_handle_t caller = current_task;
  current_task = USBH_TASK;
  usbh_device_close(RHPORT, daddr);
  current_task = caller;
}

static void close_device_as_usbh_task(void) {
  close_as_usbh_task(DADDR);
}

//--------------------------------------------------------------------+
// Setup
//--------------------------------------------------------------------+
void setUp(void) {
  tu_memclr(&_usbh_data, sizeof(_usbh_data));
  _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8; // no EP0 abort recorded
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
  fifo_hook            = NULL;
  send_hook            = NULL;
  delay_count          = 0;
  delay_runs_task      = false;
  receive_wait_ms      = 0;
  setup_send_result    = true;
  setup_send_stalls    = false;
  setup_send_count     = 0;
  tu_memclr(sent_wvalue, sizeof(sent_wvalue));
  async_complete_count = 0;
  async_result         = XFER_RESULT_INVALID;
  async_task           = NULL;
  hcd_abort_count      = 0;
  hcd_abort_result     = true;
  setup_count_at_abort = 0;
  xfer_count_at_abort  = 0;
  abort_ep_addr        = 0xFF;
  mutex_held           = false;
  hcd_xfer_count       = 0;
  lock_hook            = NULL;
  receive_hook         = NULL;
  breakpoint_count     = 0;

  usbh_device_t *dev   = get_device(DADDR);
  dev->bus_info.rhport = RHPORT;
  dev->connected       = 1;
  dev->addressed       = 1;

  _app_driver       = NULL;
  _app_driver_count = 0;
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// Sync requests go through the queue
//--------------------------------------------------------------------+
// the device is removed while the sync request waits in the queue: its wait ends FAILED, nothing sent
void test_sync_control_cancelled_while_queued_is_not_sent(void) {
  unlock_hook = close_device_as_usbh_task;

  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(NULL, &xfer));

  TEST_ASSERT_NULL(unlock_hook);
  TEST_ASSERT_EQUAL(0, setup_send_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, xfer.result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

// the HCD refusing a sync request's SETUP is its FAILED result, not a false return
void test_sync_control_refused_send_returns_failed(void) {
  setup_send_result = false;
  delay_runs_task   = true;

  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(NULL, &xfer));

  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, xfer.result);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

static const tusb_control_request_t request_sync = {.bmRequestType = 0x40, .bRequest = 1, .wValue = 7};

static bool submit_sync(void) {
  tuh_xfer_t xfer = {.daddr = DADDR, .ep_addr = 0, .setup = &request_sync};
  const bool ok = tuh_control_xfer(&xfer);
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, xfer.result);
  return ok;
}

// a sync request takes its turn behind the requests queued before it
void test_sync_control_keeps_fifo_order(void) {
  setup_send_stalls = true;
  submit_async();
  delay_runs_task = true;

  TEST_ASSERT_TRUE(submit_sync());

  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(0, sent_wvalue[0]);
  TEST_ASSERT_EQUAL(7, sent_wvalue[1]);
}

// a sync request meeting a full queue waits for room, then for its result
void test_sync_control_waits_on_full_queue(void) {
  setup_send_stalls = true;
  for (unsigned i = 0; i < CFG_TUH_CONTROL_PENDING_QUEUE_SZ; i++) {
    submit_async();
  }
  tuh_xfer_t xfer;
  TEST_ASSERT_FALSE(submit(async_complete, &xfer)); // another task fills the queue to its limit
  delay_runs_task = true;

  TEST_ASSERT_TRUE(submit_sync());

  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, async_complete_count);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, setup_send_count);
  TEST_ASSERT_EQUAL(7, sent_wvalue[CFG_TUH_CONTROL_PENDING_QUEUE_SZ]);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

static void connect_device(uint8_t daddr) {
  usbh_device_t *dev = get_device(daddr);
  clear_device(dev);
  dev->bus_info.rhport = RHPORT;
  dev->connected       = 1;
  dev->addressed       = 1;
}

// a new device enumerated at the removed one's address
static void reconnect_device(void) {
  connect_device(DADDR);
}

static void remove_then_reconnect_at_release(void) {
  close_device_as_usbh_task();
  unlock_hook = reconnect_device;
}

// removed before the enqueue takes the mutex, the address reused before the caller resumes: the locked check decides,
// the old request is not retried onto the new device
void test_sync_control_device_replaced_during_enqueue_is_refused(void) {
  setup_send_stalls = true;
  delay_runs_task   = true;
  lock_hook         = remove_then_reconnect_at_release;

  tuh_xfer_t xfer;
  TEST_ASSERT_FALSE(submit(NULL, &xfer));

  TEST_ASSERT_NULL(unlock_hook);
  TEST_ASSERT_TRUE(tuh_connected(DADDR));
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  run_usbh_task();
  TEST_ASSERT_EQUAL(0, setup_send_count);
}

// another task's request is queued and the usbh task woken: only that task starts it
void test_async_control_from_app_task_is_queued_and_wakes(void) {
  submit_async();

  TEST_ASSERT_EQUAL(0, setup_send_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(1, drain_wakes());
  TEST_ASSERT_TRUE(tuh_task_event_ready());

  run_usbh_task();
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_FALSE(tuh_task_event_ready());
}

// a queue already holding an event gets no wake: the usbh task starts the request on its next pass all the same
void test_async_control_from_app_task_with_queued_event_sends_no_wake(void) {
  const hcd_event_t pending = {.event_id = USBH_EVENT_FUNC_CALL};
  TEST_ASSERT_TRUE(osal_queue_send(_usbh_q, &pending, false));

  submit_async();
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(1, drain_wakes()); // the event queued before

  run_usbh_task();
  TEST_ASSERT_EQUAL(1, setup_send_count);
}

//--------------------------------------------------------------------+
// The next request starts after the finished one's callback, from the usbh task's dispatch
//--------------------------------------------------------------------+
static unsigned sent_at_complete;
static uint16_t pending_at_complete;
static void (*complete_hook)(void); // runs once from the next tagged completion
static uint8_t accept_on_tag;       // the HCD accepts SETUPs again once this tag's callback ran

typedef struct {
  uint8_t       tag;
  xfer_result_t result;
  bool          cancelling;
} completion_t;
static completion_t completions[8];
static unsigned completion_count;

static void tagged_complete(tuh_xfer_t *xfer) {
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(completions), completion_count);
  const uint8_t tag = (uint8_t) xfer->user_data;
  completions[completion_count++] = (completion_t) {
    .tag = tag, .result = xfer->result, .cancelling = _usbh_data.ctrl_cancelling};
  TEST_ASSERT_EQUAL_PTR(USBH_TASK, current_task);
  sent_at_complete    = setup_send_count;
  pending_at_complete = control_xfer_pending_count();
  if (tag == accept_on_tag) {
    setup_send_result = true;
  }
  void (*hook)(void) = complete_hook;
  complete_hook      = NULL;
  if (hook != NULL) {
    hook();
  }
}

static bool submit_tagged_to(uint8_t daddr, uint8_t tag) {
  tuh_xfer_t xfer = {.daddr = daddr, .ep_addr = 0, .setup = &request, .complete_cb = tagged_complete,
                     .user_data = tag};
  return tuh_control_xfer(&xfer);
}

static bool submit_tagged(uint8_t tag) {
  return submit_tagged_to(DADDR, tag);
}

static void assert_completion(unsigned idx, uint8_t tag, xfer_result_t result) {
  TEST_ASSERT_LESS_THAN(completion_count, idx);
  TEST_ASSERT_EQUAL(tag, completions[idx].tag);
  TEST_ASSERT_EQUAL(result, completions[idx].result);
}

static void reset_completions(void) {
  completion_count = 0;
  complete_hook    = NULL;
  sent_at_complete = 0;
  accept_on_tag    = 0;
}

// the device STALLs the request in flight: the usbh task ends it
static void stall_in_flight(void) {
  hcd_event_xfer_complete(DADDR, 0, 0, XFER_RESULT_STALLED, false);
  run_usbh_task();
}

// the same, the usbh task processing that event alone
static void stall_in_flight_event_only(void) {
  (void) drain_wakes();
  hcd_event_xfer_complete(DADDR, 0, 0, XFER_RESULT_STALLED, false);
  const osal_task_handle_t caller = current_task;
  current_task = USBH_TASK;
  hcd_event_t event;
  TEST_ASSERT_TRUE(osal_queue_receive(_usbh_q, &event, 0));
  TEST_ASSERT_TRUE(usbh_process_event(&event, false));
  current_task = caller;
}

void test_next_setup_sent_after_finished_callback(void) {
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  TEST_ASSERT_TRUE(submit_tagged(2));
  run_usbh_task();
  TEST_ASSERT_EQUAL(1, setup_send_count);

  stall_in_flight();

  TEST_ASSERT_EQUAL(1, completion_count);
  assert_completion(0, 1, XFER_RESULT_STALLED);
  TEST_ASSERT_EQUAL(1, sent_at_complete);
  TEST_ASSERT_EQUAL(1, pending_at_complete);
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(2, _usbh_data.ctrl_xfer_info.data.user_data);
}

static bool chain_ok[2];

static void chain_one(void) {
  chain_ok[0] = submit_tagged(3);
  TEST_ASSERT_EQUAL(1, setup_send_count); // queued, not sent from the callback
  TEST_ASSERT_EQUAL(2, control_xfer_pending_count());
}

// a request chained from the callback is queued behind the head, which the same task run starts
void test_chained_request_is_queued_behind_head(void) {
  reset_completions();
  chain_ok[0] = false;
  TEST_ASSERT_TRUE(submit_tagged(1));
  TEST_ASSERT_TRUE(submit_tagged(2));
  run_usbh_task();
  complete_hook = chain_one;

  stall_in_flight();

  TEST_ASSERT_TRUE(chain_ok[0]);
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(2, _usbh_data.ctrl_xfer_info.data.user_data);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());

  stall_in_flight();
  TEST_ASSERT_EQUAL(3, setup_send_count);
  TEST_ASSERT_EQUAL(3, _usbh_data.ctrl_xfer_info.data.user_data);
  assert_completion(1, 2, XFER_RESULT_STALLED);
}

static void fill_queue_as_app(void) {
  const osal_task_handle_t caller = current_task;
  current_task = APP_TASK;
  while (submit_tagged(9)) {}
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, control_xfer_pending_count());
  current_task = caller;
}

static void chain_two(void) {
  chain_ok[0] = submit_tagged(3);
  chain_ok[1] = submit_tagged(4);
}

static void assert_first_chain_only_accepted(void) {
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, pending_at_complete);
  TEST_ASSERT_TRUE(chain_ok[0]);
  TEST_ASSERT_FALSE(chain_ok[1]);
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ + 1, control_xfer_pending_count());
}

// with the queue full from other tasks, the finished callback's first chained request fits in the place only the usbh
// task may use while the slot is idle
void test_full_queue_chain_accepted(void) {
  reset_completions();
  chain_ok[0] = chain_ok[1] = true;
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  fill_queue_as_app();
  complete_hook = chain_two;

  stall_in_flight_event_only();

  assert_first_chain_only_accepted();
}

// another task refills the queue while the usbh task sends the head it took: the callback's first chained request still
// fits
void test_full_queue_chain_accepted_with_refill_at_dispatch(void) {
  reset_completions();
  chain_ok[0] = chain_ok[1] = true;
  fill_queue_as_app();
  send_hook = fill_queue_as_app;
  run_usbh_task();
  TEST_ASSERT_NULL(send_hook);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  complete_hook = chain_two;

  stall_in_flight_event_only();

  assert_first_chain_only_accepted();
}

// while the slot is busy the usbh task is held to the other tasks' limit: the place is kept for a completion callback
void test_usbh_task_queue_limit_while_slot_busy(void) {
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  current_task = USBH_TASK;
  unsigned queued = 0;
  while (submit_tagged(9)) {
    queued++;
  }
  TEST_ASSERT_EQUAL(CFG_TUH_CONTROL_PENDING_QUEUE_SZ, queued);
}

static void chain_four(void) {
  TEST_ASSERT_TRUE(submit_tagged(4));
}

// a stale and a refused head are each failed once, unsent or never resent, in submit order before the next starts; only
// the stale one under ctrl_cancelling, as its device's removal
void test_stale_and_refused_heads_failed_in_submit_order(void) {
  reset_completions();
  _usbh_data.enumerating_daddr = 0; // the other device, enumerating at address 0
  _usbh_data.dev0_bus.rhport   = RHPORT;
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  TEST_ASSERT_TRUE(submit_tagged_to(0, 2));
  TEST_ASSERT_TRUE(submit_tagged(3));
  _usbh_data.enumerating_daddr = TUSB_INDEX_INVALID_8; // dev0 gone: its request is stale
  setup_send_result = false;
  accept_on_tag     = 3;
  complete_hook     = chain_four;

  stall_in_flight();

  TEST_ASSERT_EQUAL(3, completion_count);
  assert_completion(0, 1, XFER_RESULT_STALLED);
  assert_completion(1, 2, XFER_RESULT_FAILED);
  assert_completion(2, 3, XFER_RESULT_FAILED);
  TEST_ASSERT_FALSE(completions[0].cancelling);
  TEST_ASSERT_TRUE(completions[1].cancelling);
  TEST_ASSERT_FALSE(completions[2].cancelling);
  TEST_ASSERT_EQUAL(3, setup_send_count); // 1, 3 refused, 4
  TEST_ASSERT_EQUAL(4, _usbh_data.ctrl_xfer_info.data.user_data);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());

  stall_in_flight();
  TEST_ASSERT_EQUAL(4, completion_count);
  assert_completion(3, 4, XFER_RESULT_STALLED);
  TEST_ASSERT_EQUAL(3, setup_send_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

static void retry_tagged(void) {
  TEST_ASSERT_TRUE(submit_tagged(5));
}

// requests left queued after a dispatch pass (a retry queued from a failure's callback) keep the task from blocking in
// its queue wait: no event may come to start them
void test_idle_slot_with_queued_request_does_not_block(void) {
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  TEST_ASSERT_EQUAL(1, drain_wakes());
  setup_send_result = false;
  complete_hook     = retry_tagged;

  current_task = USBH_TASK;
  (void) tuh_task_ext(UINT32_MAX, false);
  current_task = APP_TASK;

  assert_completion(0, 1, XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, receive_wait_ms);
  TEST_ASSERT_TRUE(tuh_task_event_ready());

  setup_send_result = true;
  run_usbh_task();
  TEST_ASSERT_EQUAL(5, _usbh_data.ctrl_xfer_info.data.user_data);
}

// a device removal ends the request in flight without starting the next one: the loop dispatcher does
void test_device_close_starts_no_queued_request(void) {
  reset_completions();
  _usbh_data.enumerating_daddr = 0; // the other device, enumerating at address 0
  _usbh_data.dev0_bus.rhport   = RHPORT;
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  TEST_ASSERT_TRUE(submit_tagged_to(0, 2));

  close_device_as_usbh_task();

  assert_completion(0, 1, XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(1, sent_at_complete);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());

  run_usbh_task();
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(0, _usbh_data.ctrl_xfer_info.daddr);
}

// tuh_deinit() fails the request in flight, then the queued ones in submit order, sending nothing
void test_deinit_starts_no_queued_request(void) {
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  TEST_ASSERT_TRUE(submit_tagged(2));
  run_usbh_task();
  current_task = USBH_TASK;

  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_FALSE(tuh_inited());
  TEST_ASSERT_EQUAL(2, completion_count);
  assert_completion(0, 1, XFER_RESULT_FAILED);
  assert_completion(1, 2, XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(1, setup_send_count);
}

//--------------------------------------------------------------------+
// EP0 abort from another task: recorded, then carried out by the usbh task
//--------------------------------------------------------------------+
void test_ep0_abort_from_app_task_completes_in_usbh_task(void) {
  submit_async();
  submit_async(); // queued behind the first, no second wake
  TEST_ASSERT_EQUAL(1, drain_wakes());
  run_usbh_task(); // starts the first
  TEST_ASSERT_EQUAL(1, setup_send_count);

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  TEST_ASSERT_EQUAL(0, hcd_abort_count); // the HCD sees it from the usbh task
  TEST_ASSERT_EQUAL(0, async_complete_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(1, drain_wakes());
  TEST_ASSERT_TRUE(tuh_task_event_ready()); // the pending abort is work of its own, the wake drained or not

  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, setup_count_at_abort);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL_PTR(USBH_TASK, async_task);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count()); // the queued request took the slot
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

void test_ep0_abort_from_app_task_without_request_is_refused(void) {
  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, drain_wakes());
}

void test_ep0_abort_from_app_task_of_other_device_is_refused(void) {
  submit_async_started();
  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(0, 0));
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, drain_wakes());

  run_usbh_task();
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(0, async_complete_count);
}

static void fail_on_lock(void) {
  TEST_FAIL_MESSAGE("_usbh_mutex taken");
}

// no abort is recorded while the stack is down: refused before the lock, even with a request still in the slot
void test_ep0_abort_from_app_task_without_inited_stack_is_refused(void) {
  submit_async_started();
  _usbh_controller_id = TUSB_INDEX_INVALID_8;
  lock_hook = fail_on_lock;

  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, drain_wakes());
}

// a removed device's request is refused: async and sync
void test_control_xfer_to_disconnected_device_is_refused(void) {
  get_device(DADDR)->connected = 0;
  tuh_xfer_t xfer;

  TEST_ASSERT_FALSE(submit(async_complete, &xfer));
  TEST_ASSERT_FALSE(submit(NULL, &xfer));

  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, drain_wakes());
  TEST_ASSERT_EQUAL(0, async_complete_count);
}

// the usbh task cannot wait on its own queue: a sync request from it asserts and queues nothing
void test_sync_control_from_usbh_task_is_refused(void) {
  current_task = USBH_TASK;
  tuh_xfer_t xfer;

  lock_hook = fail_on_lock;
  TEST_ASSERT_FALSE(submit(NULL, &xfer));

  lock_hook = NULL;
  TEST_ASSERT_EQUAL(1, breakpoint_count);
  breakpoint_count = 0;
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(0, drain_wakes());
}

void test_ep0_abort_from_app_task_twice_completes_once(void) {
  submit_async_started();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  run_usbh_task();
  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
}

// another task's abort still pending when the usbh task's context aborts the same device: carried out once, inside the
// in-task call, nothing left for the next pass
void test_ep0_abort_from_usbh_task_takes_pending_app_abort(void) {
  submit_async_started();
  TEST_ASSERT_TRUE(abort_from_app_task(DADDR));

  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);

  run_usbh_task();
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
}

// the usbh task ends the request first: one callback with its own result, the record is dropped
void test_ep0_abort_from_app_task_after_completion_is_dropped(void) {
  submit_async_started();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  current_task = USBH_TASK;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  run_usbh_task();

  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, async_result);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

static void abort_then_complete_in_flight(uintptr_t param) {
  (void) param;
  abort_as_app_task(); // preempts the usbh task after its pass checked for an abort
  control_xfer_complete(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

// the record dies with its request: the next request, started by the same pass, is not aborted
void test_ep0_abort_record_cleared_when_request_ends(void) {
  submit_async();
  submit_async();
  run_usbh_task();
  _usbh_data.call_after.func  = abort_then_complete_in_flight;
  _usbh_data.call_after.at_ms = tusb_time_millis_api();

  run_usbh_task();

  TEST_ASSERT_NULL(_usbh_data.call_after.func);
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, async_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_SETUP, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

// an abort of the next request, recorded after the obsolete one was cleared, aborts it
void test_ep0_abort_of_next_request_after_obsolete_record(void) {
  submit_async();
  submit_async();
  run_usbh_task();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  current_task = USBH_TASK;
  control_xfer_complete(XFER_RESULT_SUCCESS);
  run_usbh_task();
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  current_task = APP_TASK;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(2, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

void test_ep0_abort_from_app_task_then_device_close_fails_once(void) {
  submit_async_started();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  close_device_as_usbh_task();
  run_usbh_task();

  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, async_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

void test_ep0_abort_record_cleared_by_deinit(void) {
  submit_async_started();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(tuh_deinit(RHPORT));

  TEST_ASSERT_FALSE(tuh_inited());
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, async_result);
}

// served before the watchdog of the same pass
void test_ep0_abort_from_app_task_wins_over_expired_watchdog(void) {
  submit_async_started();
  _usbh_data.ctrl_xfer_info.timeout_at_ms = tusb_time_millis_api(); // expired
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
}

// recorded after the pass found the request expired: the watchdog ends it TIMEOUT first, the record is dropped
void test_ep0_abort_from_app_task_after_watchdog_expiry(void) {
  submit_async_started();
  _usbh_data.ctrl_xfer_info.timeout_at_ms = tusb_time_millis_api(); // expired
  receive_hook = abort_as_app_task; // its empty queue wait ends, then the watchdog fires

  run_usbh_task();
  TEST_ASSERT_NULL(receive_hook);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_TIMEOUT, async_result);
  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count); // the watchdog's
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

//--------------------------------------------------------------------+
// tuh_deinit() from a callback the usbh task runs is refused: the run goes on with the stack it still uses
//--------------------------------------------------------------------+
static bool deinit_in_cb_ok;

static void deinit_complete(tuh_xfer_t *xfer) {
  async_complete(xfer);
  deinit_in_cb_ok = tuh_deinit(RHPORT);
}

// the HCD refuses the first SETUP, its callback's deinit is refused; the second request is tried, later ones still go
void test_refused_request_deinit_in_callback_is_refused(void) {
  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(deinit_complete, &xfer));
  submit_async();
  setup_send_result = false;
  deinit_in_cb_ok   = true;

  run_usbh_task();

  TEST_ASSERT_FALSE(deinit_in_cb_ok);
  TEST_ASSERT_TRUE(tuh_inited());
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(2, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, async_result);

  setup_send_result = true;
  submit_async_started();
  TEST_ASSERT_EQUAL(3, setup_send_count);
}

// an EP0 abort another task recorded completes ABORTED in the usbh task, whose callback's deinit is refused
void test_ep0_abort_callback_deinit_is_refused(void) {
  tuh_xfer_t xfer;
  TEST_ASSERT_TRUE(submit(deinit_complete, &xfer));
  run_usbh_task();
  submit_async();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  deinit_in_cb_ok = true;

  run_usbh_task();

  TEST_ASSERT_FALSE(deinit_in_cb_ok);
  TEST_ASSERT_TRUE(tuh_inited());
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(2, setup_send_count); // the queued request took the slot
  TEST_ASSERT_EQUAL(0, _usbh_data.task_depth);
}

//--------------------------------------------------------------------+
// An HCD event of a request another task aborted. Recorded before the pass: aborted first, the event is stale.
// Recorded mid-pass: the event may submit one more stage, none follows the HCD abort.
//--------------------------------------------------------------------+
static const tusb_control_request_t request_in = {.bmRequestType = 0xC0, .bRequest = 1, .wLength = 8};
static uint8_t request_in_buf[8];

static void submit_async_in(void) {
  tuh_xfer_t xfer = {.daddr = DADDR, .ep_addr = 0, .setup = &request_in, .buffer = request_in_buf,
                     .complete_cb = async_complete};
  TEST_ASSERT_TRUE(tuh_control_xfer(&xfer));
  run_usbh_task();
}

static void event_after_abort(uint8_t ep_addr, uint32_t len, xfer_result_t result) {
  abort_as_app_task();
  hcd_event_xfer_complete(DADDR, ep_addr, len, result, false);
  run_usbh_task();
}

// the abort is recorded as the usbh task dequeues the event, after the pass's abort check
static void event_with_abort_mid_pass(uint8_t ep_addr, uint32_t len, xfer_result_t result) {
  hcd_event_xfer_complete(DADDR, ep_addr, len, result, false);
  receive_hook = abort_as_app_task;
  run_usbh_task();
  TEST_ASSERT_NULL(receive_hook);
}

static void assert_aborted(unsigned setup_count, unsigned xfer_count) {
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(setup_count, setup_send_count);
  TEST_ASSERT_EQUAL(xfer_count, hcd_xfer_count);
  TEST_ASSERT_EQUAL(setup_send_count, setup_count_at_abort); // nothing submitted after the HCD abort
  TEST_ASSERT_EQUAL(hcd_xfer_count, xfer_count_at_abort);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL_PTR(USBH_TASK, async_task);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

void test_failed_event_after_app_abort_is_not_retried(void) {
  submit_async_started();
  event_after_abort(0, 0, XFER_RESULT_FAILED);
  assert_aborted(1, 0);
}

void test_setup_event_after_app_abort_starts_no_data_stage(void) {
  submit_async_in();
  event_after_abort(0, 0, XFER_RESULT_SUCCESS);
  assert_aborted(1, 0);
}

void test_setup_event_after_app_abort_starts_no_status_stage(void) {
  submit_async_started();
  event_after_abort(0, 0, XFER_RESULT_SUCCESS);
  assert_aborted(1, 0);
}

void test_data_event_after_app_abort_starts_no_status_stage(void) {
  submit_async_in();
  hcd_event_xfer_complete(DADDR, 0, 0, XFER_RESULT_SUCCESS, false); // SETUP done: DATA stage
  run_usbh_task();
  TEST_ASSERT_EQUAL(1, hcd_xfer_count);

  event_after_abort(0x80, 8, XFER_RESULT_SUCCESS);
  assert_aborted(1, 1);
}

void test_stalled_event_after_app_abort_reports_aborted(void) {
  submit_async_started();
  event_after_abort(0, 0, XFER_RESULT_STALLED);
  assert_aborted(1, 0);
}

void test_failed_event_with_abort_mid_pass_is_resent_once(void) {
  submit_async_started();
  event_with_abort_mid_pass(0, 0, XFER_RESULT_FAILED);
  assert_aborted(2, 0);
}

void test_setup_event_with_abort_mid_pass_starts_data_stage_once(void) {
  submit_async_in();
  event_with_abort_mid_pass(0, 0, XFER_RESULT_SUCCESS);
  assert_aborted(1, 1);
}

void test_data_event_with_abort_mid_pass_starts_status_stage_once(void) {
  submit_async_in();
  hcd_event_xfer_complete(DADDR, 0, 0, XFER_RESULT_SUCCESS, false); // SETUP done: DATA stage
  run_usbh_task();

  event_with_abort_mid_pass(0x80, 8, XFER_RESULT_SUCCESS);
  assert_aborted(1, 2);
}

// the request ends with its own result first: the record is dropped
void test_stalled_event_with_abort_mid_pass_reports_stalled(void) {
  submit_async_started();
  event_with_abort_mid_pass(0, 0, XFER_RESULT_STALLED);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, async_result);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

// a request the HCD cannot abort is ended all the same, by an abort or the watchdog
void test_ep0_abort_from_usbh_task_ends_request_hcd_cannot_abort(void) {
  submit_async_started();
  hcd_abort_result = false;

  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

void test_watchdog_ends_request_hcd_cannot_abort(void) {
  submit_async_started();
  hcd_abort_result = false;
  _usbh_data.ctrl_xfer_info.timeout_at_ms = tusb_time_millis_api(); // expired

  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_TIMEOUT, async_result);
  TEST_ASSERT_EQUAL(CONTROL_STAGE_IDLE, _usbh_data.ctrl_xfer_info.stage);
}

// the HCD abort targets the endpoint the stage is active on
void test_ep0_abort_from_app_task_in_setup_stage_targets_out(void) {
  submit_async_in();
  abort_as_app_task();
  run_usbh_task();
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(0x00, abort_ep_addr);
}

void test_ep0_abort_from_app_task_in_in_data_stage_targets_in(void) {
  submit_async_in();
  hcd_event_xfer_complete(DADDR, 0, 0, XFER_RESULT_SUCCESS, false); // SETUP done: DATA stage
  run_usbh_task();
  TEST_ASSERT_EQUAL(CONTROL_STAGE_DATA, _usbh_data.ctrl_xfer_info.stage);

  abort_as_app_task();
  run_usbh_task();
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(0x80, abort_ep_addr);
}

void test_ep0_abort_from_app_task_in_status_stage_of_in_request_targets_out(void) {
  submit_async_in();
  hcd_event_xfer_complete(DADDR, 0, 0, XFER_RESULT_SUCCESS, false); // SETUP done: DATA stage
  run_usbh_task();
  hcd_event_xfer_complete(DADDR, 0x80, 8, XFER_RESULT_SUCCESS, false); // DATA done: status stage, OUT
  run_usbh_task();
  TEST_ASSERT_EQUAL(CONTROL_STAGE_ACK, _usbh_data.ctrl_xfer_info.stage);

  abort_as_app_task();
  run_usbh_task();
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL_HEX8(0x00, abort_ep_addr);
}

// a full queue gets no wake, so a blocking RTOS send cannot wait on it; the task still serves the abort on its next pass
void test_ep0_abort_from_app_task_with_full_queue(void) {
  submit_async_started();
  const hcd_event_t filler = {.event_id = USBH_EVENT_FUNC_CALL};
  unsigned filled = 0;
  while (osal_queue_send(_usbh_q, &filler, false)) {
    filled++;
  }
  TEST_ASSERT_EQUAL(CFG_TUH_TASK_QUEUE_SZ, filled);

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_EQUAL(0, async_complete_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);

  run_usbh_task();

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
}

// the enumeration ends in the usbh task, not in the aborting task: its root port retry and the next attempt's debounce
// timer are the usbh task's
void test_ep0_abort_of_enumeration_request_from_app_task(void) {
  _usbh_data.enumerating_daddr = 0;
  _usbh_data.dev0_bus.rhport   = RHPORT;
  tuh_xfer_t xfer = {.daddr = 0, .ep_addr = 0, .setup = &request, .complete_cb = process_enumeration,
                     .user_data = enum_user_data(ENUM_ADDR0_DEVICE_DESC)};
  TEST_ASSERT_TRUE(tuh_control_xfer(&xfer));
  run_usbh_task();

  const uint8_t gen = _usbh_data.enum_gen;

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(0, 0));
  TEST_ASSERT_EQUAL(0, _usbh_data.root_retry_count); // untouched by the aborting task
  TEST_ASSERT_NULL(_usbh_data.call_after.func);

  run_usbh_task();

  TEST_ASSERT_EQUAL(1, _usbh_data.root_retry_count); // ended, then the root port re-attached
  TEST_ASSERT_NOT_EQUAL(gen, _usbh_data.enum_gen);
  TEST_ASSERT_EQUAL_PTR(enum_delay_async, _usbh_data.call_after.func);
}

// an abort from the usbh task's own context is carried out inside the call, posting nothing: its callback has run on
// return. The task's next pass starts the next request.
void test_ep0_abort_from_usbh_task_completes_inside_the_call(void) {
  submit_async();
  submit_async();
  run_usbh_task();
  TEST_ASSERT_EQUAL(0, drain_wakes()); // run_usbh_task() took them

  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));

  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL_PTR(USBH_TASK, async_task);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, drain_wakes());

  run_usbh_task();
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(2, setup_send_count);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

// a request still queued when the usbh task takes the abort ends ABORTED, never sent
void test_ep0_abort_of_queued_request_ends_unsent(void) {
  submit_async();
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_EQUAL(1, drain_wakes()); // the submit's: the abort found it still queued

  run_usbh_task();

  TEST_ASSERT_EQUAL(0, setup_send_count);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

// another device in the slot: only the aborted device's queued request ends, the other one stays queued
void test_ep0_abort_of_queued_request_behind_other_device(void) {
  connect_device(DADDR_2);
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 2));
  TEST_ASSERT_TRUE(submit_tagged(3));

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR_2, 0));
  run_usbh_task();

  TEST_ASSERT_EQUAL(1, completion_count);
  assert_completion(0, 2, XFER_RESULT_ABORTED);
  TEST_ASSERT_FALSE(completions[0].cancelling);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());

  stall_in_flight();
  assert_completion(1, 1, XFER_RESULT_STALLED);
  TEST_ASSERT_EQUAL(3, _usbh_data.ctrl_xfer_info.data.user_data);
}

// the usbh task's context aborts a device inline while another task's abort of another device stands: that record is
// kept for the next pass
void test_ep0_abort_in_task_keeps_other_device_record(void) {
  connect_device(DADDR_2);
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 2));
  TEST_ASSERT_TRUE(abort_from_app_task(DADDR));

  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR_2, 0));
  TEST_ASSERT_EQUAL(1, completion_count);
  assert_completion(0, 2, XFER_RESULT_ABORTED);
  TEST_ASSERT_EQUAL(DADDR, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);

  run_usbh_task();
  TEST_ASSERT_EQUAL(2, completion_count);
  assert_completion(1, 1, XFER_RESULT_ABORTED);
  TEST_ASSERT_EQUAL(1, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

static bool usbh_task_waits_mutex;

// The usbh task preempts another task's queue access: a request it sees makes it wait for the mutex, else it consumes
// the request's wake and blocks
static void usbh_task_preempts(void) {
  usbh_task_waits_mutex = control_xfer_startable();
  if (!usbh_task_waits_mutex) {
    run_usbh_task_for(UINT32_MAX);
    run_usbh_task_for(UINT32_MAX);
  }
}

// an abort that finds no request of its device never hides another device's queued one from the usbh task, whose wake
// may already be spent
void test_ep0_abort_without_request_keeps_other_device_queued(void) {
  connect_device(DADDR_2);
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 2));
  usbh_task_waits_mutex = false;
  fifo_hook             = usbh_task_preempts;

  TEST_ASSERT_FALSE(abort_from_app_task(DADDR));
  TEST_ASSERT_NULL(fifo_hook); // preempted inside the search
  if (usbh_task_waits_mutex) {
    run_usbh_task_for(UINT32_MAX);
  }

  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(DADDR_2, _usbh_data.ctrl_xfer_info.daddr);
}

// the search sees every queued request, wherever the queue wraps, and leaves the queue as it is
void test_ep0_abort_finds_queued_request_at_any_queue_offset(void) {
  connect_device(DADDR_2);
  for (uint16_t i = 0; i <= CFG_TUH_CONTROL_PENDING_QUEUE_SZ; i++) {
    tu_fifo_clear(&_usbh_pending_ctrl_q);
    tu_fifo_advance_write_pointer(&_usbh_pending_ctrl_q, (uint16_t) (i * sizeof(usbh_pending_ctrl_t)));
    tu_fifo_advance_read_pointer(&_usbh_pending_ctrl_q, (uint16_t) (i * sizeof(usbh_pending_ctrl_t)));
    _usbh_data.ctrl_abort_daddr = TUSB_INDEX_INVALID_8;
    TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 1));
    TEST_ASSERT_TRUE(submit_tagged(2));
    const uint16_t rd_idx = _usbh_pending_ctrl_q.rd_idx;

    TEST_ASSERT_TRUE(abort_from_app_task(DADDR));
    TEST_ASSERT_EQUAL(DADDR, _usbh_data.ctrl_abort_daddr);
    TEST_ASSERT_EQUAL(2, control_xfer_pending_count());
    TEST_ASSERT_EQUAL(rd_idx, _usbh_pending_ctrl_q.rd_idx);
  }
}

// one record at a time: another device's abort is refused while it stands, the same device's coalesces
void test_ep0_abort_of_other_device_while_recorded_is_refused(void) {
  connect_device(DADDR_2);
  submit_async_started();
  tuh_xfer_t xfer = {.daddr = DADDR_2, .ep_addr = 0, .setup = &request, .complete_cb = async_complete};
  TEST_ASSERT_TRUE(tuh_control_xfer(&xfer));

  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR_2, 0));
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  TEST_ASSERT_EQUAL(DADDR, _usbh_data.ctrl_abort_daddr);
}

static void abort_in_task(uintptr_t param) {
  (void) param;
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
}

// from a function the usbh task's pass runs before its dispatch, for a still queued request: ended unsent inside the
// call, nothing left for the dispatch or the next pass
void test_ep0_abort_in_task_before_dispatch_ends_queued_request_unsent(void) {
  submit_async();
  (void) drain_wakes();
  _usbh_data.call_after.func  = abort_in_task;
  _usbh_data.call_after.at_ms = tusb_time_millis_api();

  run_usbh_task();
  TEST_ASSERT_EQUAL(0, setup_send_count);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_ABORTED, async_result);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(0, control_xfer_pending_count());
}

// a removed device's record is dropped with its requests: the address reused, the new device's request is not aborted
void test_ep0_abort_record_dropped_by_device_close(void) {
  connect_device(DADDR_2);
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 2));
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR_2, 0));

  close_as_usbh_task(DADDR_2);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  assert_completion(0, 2, XFER_RESULT_FAILED);

  connect_device(DADDR_2);
  TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 3));
  run_usbh_task();
  TEST_ASSERT_EQUAL(1, completion_count);
  TEST_ASSERT_EQUAL(1, control_xfer_pending_count());
}

static bool second_abort_ok;

static void abort_again_as_app_task(void) {
  second_abort_ok = abort_from_app_task(DADDR);
}

static void submit_tag_2(void) {
  TEST_ASSERT_TRUE(submit_tagged(2));
}

// the record is consumed and its queued target taken off in one lock: an abort another task makes right after finds
// nothing left to abort, so the request the callback queues next is not aborted
void test_ep0_abort_takes_queued_target_with_its_record(void) {
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR, 0));
  second_abort_ok = true;
  unlock_hook     = abort_again_as_app_task; // at the abort's unlock, the pass's first
  complete_hook   = submit_tag_2;

  run_usbh_task();

  TEST_ASSERT_FALSE(second_abort_ok);
  assert_completion(0, 1, XFER_RESULT_ABORTED);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
  TEST_ASSERT_EQUAL(1, setup_send_count); // tag 2, started by the same pass
  TEST_ASSERT_EQUAL(2, _usbh_data.ctrl_xfer_info.data.user_data);

  run_usbh_task();
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
  TEST_ASSERT_EQUAL(1, completion_count);
}

// another device's request ending first keeps the record: release_slot() clears it only for the slot's device
void test_ep0_abort_record_kept_when_other_device_request_ends(void) {
  connect_device(DADDR_2);
  reset_completions();
  TEST_ASSERT_TRUE(submit_tagged(1));
  run_usbh_task();
  TEST_ASSERT_TRUE(submit_tagged_to(DADDR_2, 2));
  TEST_ASSERT_TRUE(tuh_edpt_abort_xfer(DADDR_2, 0));

  stall_in_flight_event_only();
  assert_completion(0, 1, XFER_RESULT_STALLED);
  TEST_ASSERT_EQUAL(DADDR_2, _usbh_data.ctrl_abort_daddr);

  run_usbh_task();
  assert_completion(1, 2, XFER_RESULT_ABORTED);
  TEST_ASSERT_EQUAL(1, setup_send_count);
  TEST_ASSERT_EQUAL(0, hcd_abort_count);
}

// tuh_deinit() is tearing down: no abort is recorded
void test_ep0_abort_during_deinit_teardown_is_refused(void) {
  submit_async_started();
  _usbh_data.deinit_teardown = true;
  lock_hook = fail_on_lock;

  TEST_ASSERT_FALSE(tuh_edpt_abort_xfer(DADDR, 0));

  lock_hook                  = NULL;
  _usbh_data.deinit_teardown = false;
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, _usbh_data.ctrl_abort_daddr);
}

//--------------------------------------------------------------------+
// The received data of an IN endpoint is held for its class driver (#3938)
//--------------------------------------------------------------------+
enum {
  EP_RX = 0x81,
  EP_TX = 0x01,
};

static void (*drv_cb)(void); // what the class driver does with the completion, once
static unsigned drv_cb_count;
static xfer_result_t drv_cb_result;
static uint8_t drv_buf[64];

static bool drv_xfer_cb(uint8_t daddr, uint8_t ep_addr, xfer_result_t result, uint32_t len) {
  (void) daddr;
  (void) ep_addr;
  (void) len;
  TEST_ASSERT_FALSE(mutex_held);
  drv_cb_count++;
  drv_cb_result = result;
  run_hook_once(&drv_cb);
  return true;
}

static const usbh_class_driver_t rx_driver = {.name = "RX", .xfer_cb = drv_xfer_cb};

static uint8_t ep_state(uint8_t ep_addr) {
  return get_device(DADDR)->ep_status[tu_edpt_number(ep_addr)][tu_edpt_dir(ep_addr)];
}

static bool app_task_claims(uint8_t ep_addr) {
  const osal_task_handle_t caller = current_task;
  current_task = APP_TASK;
  const bool ok = usbh_edpt_claim(DADDR, ep_addr);
  current_task = caller;
  return ok;
}

// a transfer of the class driver on ep_addr is under way, armed by the usbh task
static void driver_xfer(uint8_t ep_addr) {
  _app_driver       = &rx_driver;
  _app_driver_count = 1;
  get_device(DADDR)->ep2drv[tu_edpt_number(ep_addr)][tu_edpt_dir(ep_addr)] = 0; // app drivers come first
  current_task = USBH_TASK;
  TEST_ASSERT_TRUE(usbh_edpt_claim(DADDR, ep_addr));
  TEST_ASSERT_TRUE(usbh_edpt_xfer(DADDR, ep_addr, drv_buf, sizeof(drv_buf)));
  drv_cb_count = 0;
}

static void complete_xfer(uint8_t ep_addr, xfer_result_t result) {
  hcd_event_xfer_complete(DADDR, ep_addr, sizeof(drv_buf), result, false);
  run_usbh_task();
}

static void drv_other_task_refused(void) {
  TEST_ASSERT_FALSE(app_task_claims(EP_RX));
}

static void drv_claims_and_submits(void) {
  drv_other_task_refused();
  TEST_ASSERT_TRUE(usbh_edpt_claim(DADDR, EP_RX));
  TEST_ASSERT_EQUAL_HEX8(TU_EDPT_STATE_CLAIMED, ep_state(EP_RX));
  TEST_ASSERT_TRUE(usbh_edpt_xfer(DADDR, EP_RX, drv_buf, sizeof(drv_buf)));
}

static void drv_submits_without_claim(void) {
  TEST_ASSERT_TRUE(usbh_edpt_xfer(DADDR, EP_RX, drv_buf, sizeof(drv_buf)));
}

static void drv_consumes_then_other_task_claims(void) {
  usbh_edpt_rx_consume(DADDR, EP_RX);
  TEST_ASSERT_TRUE(app_task_claims(EP_RX));
}

// the next transfer completes while the callback of this one runs tuh_task()
static void drv_rearms_and_runs_task(void) {
  drv_claims_and_submits();
  drv_cb = drv_other_task_refused;
  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(2, drv_cb_count);
  TEST_ASSERT_EQUAL_HEX8(0, ep_state(EP_RX));
}

// the device goes away during the callback, and a new one at its address has the endpoint claimed
static void drv_device_replaced(void) {
  close_device_as_usbh_task();
  reconnect_device();
  TEST_ASSERT_TRUE(app_task_claims(EP_RX));
}

// a failed transfer is held too, and an endpoint its driver leaves alone is free once the callback returns
void test_rx_hold_until_driver_callback_returns(void) {
  const xfer_result_t results[] = {XFER_RESULT_SUCCESS, XFER_RESULT_FAILED, XFER_RESULT_STALLED};
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    driver_xfer(EP_RX);
    drv_cb = drv_other_task_refused;
    complete_xfer(EP_RX, results[i]);
    TEST_ASSERT_EQUAL(1, drv_cb_count);
    TEST_ASSERT_EQUAL(results[i], drv_cb_result);
    TEST_ASSERT_EQUAL_HEX8(0, ep_state(EP_RX));
  }
  TEST_ASSERT_TRUE(app_task_claims(EP_RX));
}

void test_rx_hold_taken_over_by_own_callback(void) {
  void (*const rearm[])(void) = {drv_claims_and_submits, drv_submits_without_claim};
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(rearm); i++) {
    setUp();
    driver_xfer(EP_RX);
    drv_cb = rearm[i];
    complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
    TEST_ASSERT_EQUAL(2, hcd_xfer_count);
    TEST_ASSERT_TRUE(usbh_edpt_busy(DADDR, EP_RX)); // the end of the callback leaves the new transfer alone
    TEST_ASSERT_FALSE(app_task_claims(EP_RX));
    TEST_ASSERT_EQUAL(0, breakpoint_count);
  }
}

void test_rx_hold_consumed_frees_endpoint_in_callback(void) {
  driver_xfer(EP_RX);
  drv_cb = drv_consumes_then_other_task_claims;
  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, drv_cb_count);
  TEST_ASSERT_EQUAL_HEX8(TU_EDPT_STATE_CLAIMED, ep_state(EP_RX)); // still the other task's
}

void test_rx_hold_of_transfer_completed_inside_callback(void) {
  driver_xfer(EP_RX);
  drv_cb = drv_rearms_and_runs_task;
  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(2, drv_cb_count);
  TEST_ASSERT_EQUAL_HEX8(0, ep_state(EP_RX));
}

void test_rx_hold_end_leaves_reused_address_alone(void) {
  driver_xfer(EP_RX);
  drv_cb = drv_device_replaced;
  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, drv_cb_count);
  TEST_ASSERT_EQUAL_HEX8(TU_EDPT_STATE_CLAIMED, ep_state(EP_RX));
}

static void other_task_claims_out(void) {
  TEST_ASSERT_TRUE(app_task_claims(EP_TX));
}

// nothing to protect in an OUT buffer once it is sent
void test_out_completion_not_held(void) {
  driver_xfer(EP_TX);
  drv_cb = other_task_claims_out;
  complete_xfer(EP_TX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, drv_cb_count);
  TEST_ASSERT_EQUAL_HEX8(TU_EDPT_STATE_CLAIMED, ep_state(EP_TX));
}

static void api_xfer_other_task_rearms(tuh_xfer_t *xfer) {
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, xfer->result);
  async_complete_count++;
  current_task = APP_TASK;
  tuh_xfer_t next = {
    .daddr = DADDR, .ep_addr = EP_RX, .buffer = drv_buf, .buflen = sizeof(drv_buf), .complete_cb = async_complete
  };
  TEST_ASSERT_TRUE(tuh_edpt_xfer(&next));
  current_task = USBH_TASK;
}

static uintptr_t api_user_data[2];
static uint8_t api_cb_count;

static void api_record_user_data(tuh_xfer_t *xfer) {
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(api_user_data), api_cb_count);
  api_user_data[api_cb_count++] = xfer->user_data;
}

static bool api_xfer(uintptr_t user_data) {
  tuh_xfer_t xfer = {
    .daddr = DADDR, .ep_addr = EP_RX, .buffer = drv_buf, .buflen = sizeof(drv_buf),
    .complete_cb = api_record_user_data, .user_data = user_data
  };
  return tuh_edpt_xfer(&xfer);
}

static void other_task_submits_once_free(void) {
  const osal_task_handle_t caller = current_task;
  current_task = APP_TASK;
  if (usbh_edpt_busy(DADDR, EP_RX)) {
    unlock_hook = other_task_submits_once_free;
  } else {
    TEST_ASSERT_TRUE(api_xfer(0xB));
  }
  current_task = caller;
}

// another task submits as soon as the endpoint is free, before the completed transfer's callback runs: that one still
// gets its own user_data
void test_edpt_xfer_callback_gets_its_own_user_data(void) {
  TEST_ASSERT_TRUE(api_xfer(0xA));
  api_cb_count = 0;
  unlock_hook  = other_task_submits_once_free;
  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_NULL(unlock_hook);
  TEST_ASSERT_EQUAL(1, api_cb_count);
  TEST_ASSERT_EQUAL_HEX(0xA, api_user_data[0]);

  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(2, api_cb_count);
  TEST_ASSERT_EQUAL_HEX(0xB, api_user_data[1]);
}

// a tuh_edpt_xfer() callback may wake a task that submits again before it returns
void test_edpt_xfer_callback_not_held(void) {
  tuh_xfer_t xfer = {
    .daddr = DADDR, .ep_addr = EP_RX, .buffer = drv_buf, .buflen = sizeof(drv_buf),
    .complete_cb = api_xfer_other_task_rearms
  };
  TEST_ASSERT_TRUE(tuh_edpt_xfer(&xfer));
  complete_xfer(EP_RX, XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(1, async_complete_count);
  TEST_ASSERT_EQUAL(2, hcd_xfer_count);
  TEST_ASSERT_TRUE(usbh_edpt_busy(DADDR, EP_RX));
}

//--------------------------------------------------------------------+
// usbh_defer_func_ms_async()
//--------------------------------------------------------------------+
static unsigned taken_count;
static uintptr_t taken_arg;

static void taken_after(uintptr_t param) {
  taken_count++;
  taken_arg = param;
  if (taken_count == 1) {
    TEST_ASSERT_TRUE(usbh_defer_func_ms_async(100, taken_after, 2)); // its slot is free again
  }
}

// tuh_task() runs a due function with its arg, and the function may schedule the next one
void test_task_invokes_due_delayed_func_with_its_arg(void) {
  current_task = USBH_TASK;
  taken_count  = 0;
  taken_arg    = 0;
  TEST_ASSERT_TRUE(usbh_defer_func_ms_async(100, taken_after, 1));
  _usbh_data.call_after.at_ms = tusb_time_millis_api(); // its deadline has passed

  TEST_ASSERT_FALSE(tuh_task_ext(0, false));

  TEST_ASSERT_EQUAL(1, taken_count);
  TEST_ASSERT_EQUAL(1, taken_arg);
  TEST_ASSERT_EQUAL_PTR(taken_after, _usbh_data.call_after.func);
  TEST_ASSERT_EQUAL(2, _usbh_data.call_after.arg);
}
