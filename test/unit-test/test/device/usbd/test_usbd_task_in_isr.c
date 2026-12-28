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


// CFG_TUD_TASK_IN_ISR: tud_int_handler() runs the device task once the controller's handler returns. Whatever the
// stack does in that interrupt takes no lock and masks nothing, and the main loop's locks mask the interrupt instead.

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

// The USB IRQ as the controller driver sees it
static bool     irq_on;
static unsigned irq_disables;

static void irq_enable(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  irq_on = true;
}

static void irq_disable(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  irq_on = false;
  irq_disables++;
}

static unsigned calls;          // deferred calls run
static unsigned call_depth;
static unsigned call_depth_max;

static void call_begin(void) {
  calls++;
  call_depth++;
  call_depth_max = TU_MAX(call_depth_max, call_depth);
}

// Whatever a class driver or the application does in a callback: all of it must leave the IRQ alone in the interrupt
static void locks_call(void *param) {
  (void) param;
  call_begin();

  static osal_mutex_def_t mdef;
  osal_mutex_t const mutex = osal_mutex_create(&mdef);
  usbd_critical_enter(false);
  usbd_critical_exit(false);
  usbd_int_mask_enter(false);
  (void) osal_mutex_lock(mutex, OSAL_TIMEOUT_WAIT_FOREVER, false);
  (void) osal_mutex_unlock(mutex, false);
  usbd_int_mask_exit(false);

  call_depth--;
}

static void plain_call(void *param) {
  (void) param;
  call_begin();
  call_depth--;
}

static void (*dcd_handler_body)(void);

static void dcd_handler(uint8_t rhport, int num_calls) {
  (void) rhport;
  (void) num_calls;
  const unsigned before = calls;
  if (dcd_handler_body != NULL) {
    dcd_handler_body();
  }
  TEST_ASSERT_EQUAL(before, calls); // the task never runs inside the controller's handler
}

static void device_init(void) {
  mscd_init_Expect();
  dcd_init_IgnoreAndReturn(true);
  TEST_ASSERT_TRUE(tusb_init(0, &dev_init));
  TEST_ASSERT_TRUE(irq_on);
}

void setUp(void) {
  assert_count = 0;
  irq_on = false;
  irq_disables = 0;
  calls = 0;
  call_depth = 0;
  call_depth_max = 0;
  dcd_handler_body = NULL;
  dcd_int_enable_Stub(irq_enable);
  dcd_int_disable_Stub(irq_disable);
  dcd_int_handler_Stub(dcd_handler);
  device_init();
}

void tearDown(void) {
  TEST_ASSERT_TRUE(irq_on); // every mask was released
  dcd_disconnect_Ignore();
  dcd_deinit_IgnoreAndReturn(true);
  mscd_deinit_IgnoreAndReturn(true);
  TEST_ASSERT_TRUE(tud_deinit(0));
}

static void queue_locks_call(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(locks_call, NULL, false)); // false, as a driver that does not know better
}

void test_interrupt_runs_the_task_after_the_controller_handler(void) {
  dcd_handler_body = queue_locks_call;
  tud_int_handler(0);

  TEST_ASSERT_EQUAL(1, calls);
  TEST_ASSERT_EQUAL(0, irq_disables); // neither the queue, the locks nor the mutex masked in the interrupt
  TEST_ASSERT_EQUAL(0, assert_count);
}

void test_tusb_int_handler_runs_the_task_in_isr_only(void) {
  dcd_handler_body = queue_locks_call;

  tusb_int_handler(0, false); // a port polling from task context: the event waits for tud_task()
  TEST_ASSERT_EQUAL(0, calls);

  dcd_handler_body = NULL;
  const unsigned before = irq_disables;
  tusb_int_handler(0, true);
  TEST_ASSERT_EQUAL(1, calls);
  TEST_ASSERT_EQUAL(before, irq_disables);
}

static void task_calls_in_handler(void) {
  queue_locks_call();
  TEST_ASSERT_FALSE(tud_task_ext(0, true));
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(0, calls);
}

void test_task_call_inside_the_controller_handler_is_rejected(void) {
  dcd_handler_body = task_calls_in_handler;
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(1, calls);
}

static void reentering_call(void *param) {
  (void) param;
  call_begin();
  if (calls == 1) {
    TEST_ASSERT_TRUE(usbd_defer_func(reentering_call, NULL, false));
    TEST_ASSERT_FALSE(tud_task());           // must not run the call just queued inside this one
    TEST_ASSERT_FALSE(tud_task_ext(0, true));
  }
  call_depth--;
}

static void queue_reentering_call(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(reentering_call, NULL, true));
}

void test_callback_in_the_interrupt_cannot_reenter_the_task(void) {
  dcd_handler_body = queue_reentering_call;
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(2, calls); // the same run goes on to the second
  TEST_ASSERT_EQUAL(1, call_depth_max);
  TEST_ASSERT_EQUAL(0, irq_disables);
}

static void queue_plain_call(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(plain_call, NULL, true));
}

// The interrupt preempts the main loop's run inside a callback
static void preempted_call(void *param) {
  (void) param;
  call_begin();
  const unsigned before = calls;
  dcd_handler_body = queue_plain_call;
  tud_int_handler(0);
  dcd_handler_body = NULL;
  TEST_ASSERT_EQUAL(before, calls); // left to the run it preempted
  TEST_ASSERT_FALSE(tud_task_ext(0, true));
  TEST_ASSERT_EQUAL(before, calls);
  call_depth--;
}

void test_main_loop_run_keeps_the_events_the_interrupt_queues(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(preempted_call, NULL, false));
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(2, calls);
  TEST_ASSERT_EQUAL(1, call_depth_max);

  // and the interrupt runs the task again once the main loop's run has ended
  dcd_handler_body = queue_plain_call;
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(3, calls);
}

// A main-loop callback that waits by calling tud_task(), as net_lwip_webserver's linkoutput_fn() does
static void waiting_call(void *param) {
  (void) param;
  call_begin();
  TEST_ASSERT_TRUE(usbd_defer_func(plain_call, NULL, false));
  const unsigned before = calls;
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(before, calls); // left to the run this callback belongs to, as in the interrupt
  call_depth--;
}

void test_main_loop_callback_cannot_nest_the_task(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(waiting_call, NULL, false));
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(2, calls);
  TEST_ASSERT_EQUAL(1, call_depth_max);
}

static void locks_in_handler(void) {
  const unsigned before = irq_disables;
  usbd_critical_enter(false); // a class or application callback the controller's handler raises
  usbd_critical_exit(false);
  TEST_ASSERT_TRUE(tud_task_stop());
  TEST_ASSERT_EQUAL(before, irq_disables);
}

// The interrupt preempts a main-loop run: its callbacks are in the interrupt, the run keeps the queue
static void preempted_by_locking_handler_call(void *param) {
  (void) param;
  call_begin();
  dcd_handler_body = locks_in_handler;
  tud_int_handler(0);
  dcd_handler_body = NULL;

  usbd_critical_enter(false); // back in the main loop: masks again
  TEST_ASSERT_FALSE(irq_on);
  usbd_critical_exit(false);
  call_depth--;
}

void test_handler_callbacks_are_in_the_interrupt_while_a_main_run_is_preempted(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(preempted_by_locking_handler_call, NULL, false));
  TEST_ASSERT_TRUE(tud_task()); // the stop the handler queued, met by the run that owns the queue
  TEST_ASSERT_EQUAL(1, calls);
  TEST_ASSERT_EQUAL(0, assert_count);
}

void test_explicit_isr_call_runs_with_isr_context(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(locks_call, NULL, false));
  const unsigned queued = irq_disables; // the main loop's send masked
  TEST_ASSERT_GREATER_THAN(0, queued);

  TEST_ASSERT_FALSE(tud_task_ext(0, true));
  TEST_ASSERT_EQUAL(1, calls);
  TEST_ASSERT_EQUAL(queued, irq_disables);

  // context restored: the main loop masks again
  usbd_critical_enter(false);
  TEST_ASSERT_FALSE(irq_on);
  usbd_critical_exit(false);
}

// TUP_DCD_STACK_LOCK (project.yml lists every operation): the lock the stack holds across a driver call
static uint8_t xfer_buf[8];
static bool    xfer_irq_on;

static bool xfer_seen(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr,
                      int num_calls) {
  (void) rhport; (void) ep_addr; (void) buffer; (void) total_bytes; (void) is_isr; (void) num_calls;
  xfer_irq_on = irq_on;
  return true;
}

static void xfer_call(void *param) {
  call_begin();
  TEST_ASSERT_TRUE(usbd_edpt_xfer(0, (uint8_t) (uintptr_t) param, xfer_buf, sizeof(xfer_buf), false));
  call_depth--;
}

static void queue_xfer_call(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(xfer_call, (void *) (uintptr_t) 0x82, false));
}

void test_driver_call_is_locked_in_the_main_loop_and_not_in_the_interrupt(void) {
  dcd_edpt_xfer_Stub(xfer_seen);

  TEST_ASSERT_TRUE(usbd_defer_func(xfer_call, (void *) (uintptr_t) 0x81, false));
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_FALSE(xfer_irq_on);

  const unsigned before = irq_disables;
  dcd_handler_body = queue_xfer_call;
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(2, calls);
  TEST_ASSERT_TRUE(xfer_irq_on);
  TEST_ASSERT_EQUAL(before, irq_disables);
  TEST_ASSERT_EQUAL(0, assert_count);
}

static bool reschedule;

static void rescheduling_call(void *param) {
  (void) param;
  call_begin();
  if (reschedule) {
    TEST_ASSERT_TRUE(usbd_defer_func_after_queue(rescheduling_call, NULL));
  }
  call_depth--;
}

void test_interrupt_run_is_bounded(void) {
  reschedule = true;
  TEST_ASSERT_TRUE(usbd_defer_func(rescheduling_call, NULL, false));
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_EVENTS_PER_RUN, calls); // the queued call, then the after-queue one each time

  // the rest waits for the next interrupt or tud_task()
  TEST_ASSERT_TRUE(tud_task_event_ready());
  reschedule = false;
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_EVENTS_PER_RUN + 1, calls);
  TEST_ASSERT_FALSE(tud_task_event_ready());
}

void test_stop_met_in_the_interrupt_is_left_for_the_main_loop(void) {
  TEST_ASSERT_TRUE(tud_task_stop());
  queue_plain_call();
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(0, calls); // queued after the stop: waits, as in the main loop

  TEST_ASSERT_TRUE(tud_task());
  TEST_ASSERT_EQUAL(0, calls);
  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(1, calls);
}

void test_mutex_masks_the_interrupt_in_the_main_loop_and_nests(void) {
  static osal_mutex_def_t def_a;
  static osal_mutex_def_t def_b;
  osal_mutex_t const a = osal_mutex_create(&def_a);
  osal_mutex_t const b = osal_mutex_create(&def_b);

  TEST_ASSERT_TRUE(osal_mutex_lock(a, OSAL_TIMEOUT_WAIT_FOREVER, false));
  TEST_ASSERT_FALSE(irq_on);
  TEST_ASSERT_TRUE(osal_mutex_lock(b, OSAL_TIMEOUT_WAIT_FOREVER, false));
  TEST_ASSERT_TRUE(osal_mutex_unlock(b, false));
  TEST_ASSERT_FALSE(irq_on);
  TEST_ASSERT_TRUE(osal_mutex_unlock(a, false));
  TEST_ASSERT_TRUE(irq_on);
  TEST_ASSERT_EQUAL(1, irq_disables);
  TEST_ASSERT_EQUAL(0, assert_count);
}

static void deinit_call(void *param) {
  (void) param;
  call_begin();
  TEST_ASSERT_FALSE(tud_deinit(0));
  call_depth--;
}

void test_deinit_in_the_interrupt_is_refused(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(deinit_call, NULL, false));
  tud_int_handler(0);
  TEST_ASSERT_EQUAL(1, calls);
  TEST_ASSERT_EQUAL(1, assert_count);
  TEST_ASSERT_TRUE(tud_inited());
}
