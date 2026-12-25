/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// The link re-init, dcd_connect() and dcd_disconnect() from different tasks, with the USB2 fallback's timer. A test
// repeats a call with an event at each of its preemption points in turn: at_step().

#include <setjmp.h>
#include <string.h>

#include "unity.h"
#include "osal/osal.h"

TU_VERIFY_STATIC(OSAL_MUTEX_REQUIRED, "the exclusion needs real mutexes");

static osal_mutex_t test_mutex_create(osal_mutex_def_t* mdef);
static bool         test_mutex_lock(osal_mutex_t mutex, uint32_t msec);
static bool         test_mutex_unlock(osal_mutex_t mutex);
#define osal_mutex_create(_mdef)     test_mutex_create(_mdef)
#define osal_mutex_lock(_hdl, _msec) test_mutex_lock(_hdl, _msec)
#define osal_mutex_unlock(_hdl)      test_mutex_unlock(_hdl)

// the vector masks, for an interrupt raised while its vector is masked to wait
#include "core_riscv.h"
static void irq_enable(IRQn_Type irq, bool enabled);
#undef PFIC_EnableIRQ
#undef PFIC_DisableIRQ
#define PFIC_EnableIRQ(_irq)  irq_enable(_irq, true)
#define PFIC_DisableIRQ(_irq) irq_enable(_irq, false)

// a preemption point while the ladder starts or stops its timer
#include "CH56xSFR.h"
static volatile uint8_t* tmr0_ctrl_mod(void);
#undef R8_TMR0_CTRL_MOD
#define R8_TMR0_CTRL_MOD (*tmr0_ctrl_mod())

// Compile the driver itself, against RAM registers (test/support/fake_vendor/CH56xSFR.h).
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

enum {
  RHPORT            = 0,
  TRAIN_TICKS       = 8,   // training is exhausted at this tick once terminations were seen
  LINK_CTRL_IN_INIT = 0x12 // LINK_CTRL while usb30_hw_init() sets the controller up
};

uint32_t test_tmr0_regs[0x10 / 4];

static USBSS_TypeDef usbss;
static bool          irq_enabled[TMR0_IRQn + 1];
static bool          in_isr;
static bool          tick_pending;
static unsigned      ticks_taken;
static uint32_t      link_pending; // LINK_INT_FLAG bits waiting for the link vector
static bool          link_disabled;
static unsigned      setups_served;
static unsigned      usb2_inits;
static bool          usb2_attached;

static osal_task_func_t reinit_func;
static void*            reinit_param;

// A task blocks by leaving other_task(); it starts over once the mutex is free, which is the same as resuming:
// dcd_connect() and dcd_disconnect() do nothing before they take it.
typedef enum { NOBODY, TASK, OTHER_TASK } task_t;
static task_t   running;
static task_t   mutex_owner;
static bool     other_waits;
static jmp_buf  other_blocked;
static unsigned mutex_creates;
static bool     mutex_fails;

// calls made by a task: 'D'isconnect, 'C'onnect, 'R'e-init
static char        op[OTHER_TASK + 1];
static char        last_op; // the connect or disconnect that took the mutex last
static const char* other_ops;

// what happens at the step_at-th preemption point of the call under test
typedef enum { NOTHING, TICK, UNLOCK, LATE_UNMASK, OTHER_OPS } event_t;
static event_t  event;
static unsigned step;
static unsigned step_at;
static unsigned tick_count; // expiries of a TICK event
static bool     event_in_hold; // the event came under _fb_irq_hold

static void run_ops(task_t task, const char* ops);

static void take_irqs(void) {
  if (in_isr) {
    return;
  }
  in_isr = true;
  if (R8_TMR0_INT_FLAG != 0) { // write 1 to clear
    R8_TMR0_INT_FLAG = 0;
    tick_pending     = false;
  }
  if (tick_pending && irq_enabled[TMR0_IRQn] && (R8_TMR0_INTER_EN & RB_TMR_IE_CYC_END)) {
    tick_pending     = false;
    ticks_taken++;
    R8_TMR0_INT_FLAG = RB_TMR_IF_CYC_END;
    dcd_int_handler(RHPORT);
    R8_TMR0_INT_FLAG = 0; // write 1 to clear
  }
  if ((link_pending & usbss.LINK_INT_CTRL) != 0 && irq_enabled[LINK_IRQn]) {
    usbss.LINK_INT_FLAG = link_pending;
    link_pending        = 0;
    dcd_int_handler(RHPORT);
    usbss.LINK_INT_FLAG = 0; // write 1 to clear
  }
  if ((usbss.USB_STATUS & USBSS_USB_STATUS_EP_EVT) && irq_enabled[USBSS_IRQn]) {
    dcd_int_handler(RHPORT);
  }
  in_isr = false;
}

static void latch_setup(void) {
  usbss.USB_STATUS   = USBSS_USB_STATUS_EP_EVT;
  usbss.UEP0_RX_CTRL = USBSS_EP_RX_SETUP;
}

static void raise_tick(void) {
  tick_pending = (R8_TMR0_CTRL_MOD == RB_TMR_COUNT_EN);
  take_irqs();
}

static void other_task(void) {
  const task_t preempted = running;
  if (setjmp(other_blocked) == 0) {
    run_ops(OTHER_TASK, other_ops);
  } else {
    other_waits = true;
  }
  running = preempted;
}

// where an interrupt or another task can preempt the driver
static void preemption_point(void) {
  if (usbss.LINK_INT_FLAG == 0xFFFFFFFFu) { // write 1 to clear
    usbss.LINK_INT_FLAG = 0;
    link_pending        = 0;
  }
  if (usbss.USB_STATUS == USBSS_USB_STATUS_CLEAR_INIT) { // write 1 to clear
    usbss.USB_STATUS = 0;
  }
  const bool disabled = (usbss.LINK_CTRL & USBSS_LINK_CTRL_GO_DISABLED) != 0;
  if (disabled && !link_disabled) {
    link_pending |= USBSS_LINK_IF_DISABLE;
  }
  link_disabled = disabled;
  take_irqs();

  if (in_isr || event == NOTHING || ++step != step_at) {
    return;
  }
  const event_t now = event;
  event             = NOTHING;
  event_in_hold     = _fb_irq_hold;

  const unsigned served = setups_served;
  switch (now) {
    case TICK:
      for (unsigned i = 0; i < tick_count; i++) {
        raise_tick();
      }
      break;
    case UNLOCK: // usbd_spin_lock() and usbd_spin_unlock() on an OSAL that masks the vectors in them (ThreadX)
      dcd_int_disable(RHPORT);
      tick_pending = (R8_TMR0_CTRL_MOD == RB_TMR_COUNT_EN);
      latch_setup();
      dcd_int_enable(RHPORT);
      if (event_in_hold) {
        TEST_ASSERT_EQUAL_MESSAGE(served, setups_served, "SETUP served under the hold");
      }
      break;
    case LATE_UNMASK: // the rest of a dcd_int_enable() that another task preempted after its _fb_irq_hold check
      // latched while masked: a tick and a rejected link, each brings USB2 up, and a SETUP
      tick_pending            = (R8_TMR0_CTRL_MOD == RB_TMR_COUNT_EN);
      link_pending           |= USBSS_LINK_IF_DISABLE;
      latch_setup();
      irq_enabled[USBSS_IRQn] = true;
      irq_enabled[LINK_IRQn]  = true;
      irq_enabled[TMR0_IRQn]  = true;
      take_irqs();
      break;
    default:
      other_task();
      break;
  }
}

USBSS_TypeDef* test_usbss(void) {
  preemption_point();
  if (running != NOBODY && !in_isr) {
    TEST_ASSERT_EQUAL_MESSAGE(running, mutex_owner, "USBSS accessed without holding the mutex");
  }
  return &usbss;
}

static volatile uint8_t* tmr0_ctrl_mod(void) {
  preemption_point();
  return (volatile uint8_t*) test_tmr0_regs;
}

static void irq_enable(IRQn_Type irq, bool enabled) {
  preemption_point();
  irq_enabled[irq] = enabled;
  take_irqs();
}

//--------------------------------------------------------------------+
// OSAL and usbd
//--------------------------------------------------------------------+
static osal_mutex_t test_mutex_create(osal_mutex_def_t* mdef) {
  mutex_creates++;
  return mdef;
}

static bool test_mutex_lock(osal_mutex_t mutex, uint32_t msec) {
  TEST_ASSERT_EQUAL_PTR(&_link_mutexdef, mutex);
  TEST_ASSERT_EQUAL_UINT32(OSAL_TIMEOUT_WAIT_FOREVER, msec);
  TEST_ASSERT_FALSE(in_isr);
  if (mutex_fails) {
    return false;
  }
  preemption_point();
  if (mutex_owner != NOBODY) {
    TEST_ASSERT_EQUAL_MESSAGE(OTHER_TASK, running, "the mutex is taken twice");
    longjmp(other_blocked, 1);
  }
  mutex_owner = running;
  if (op[running] != 'R') {
    last_op = op[running];
  }
  return true;
}

static bool test_mutex_unlock(osal_mutex_t mutex) {
  TEST_ASSERT_EQUAL_PTR(&_link_mutexdef, mutex);
  TEST_ASSERT_EQUAL(running, mutex_owner);
  preemption_point();
  mutex_owner = NOBODY;
  if (other_waits) {
    other_waits = false;
    other_task();
  }
  return true;
}

void dcd_event_handler(dcd_event_t const* evt, bool isr) {
  (void) isr;
  if (evt->event_id == DCD_EVENT_SETUP_RECEIVED) {
    // not by _hw_reinit_deferred: a connect that does not set it must fail here
    TEST_ASSERT_NOT_EQUAL_MESSAGE(LINK_CTRL_IN_INIT, usbss.LINK_CTRL, "SETUP served under the init");
    setups_served++;
    usbss.USB_STATUS = 0; // the driver has re-armed EP0
  }
}

bool usbd_defer_func(osal_task_func_t func, void* param, bool isr) {
  (void) isr;
  TEST_ASSERT_NULL(reinit_func);
  reinit_func  = func;
  reinit_param = param;
  return true;
}

void usbd_spin_lock(bool isr) {
  (void) isr;
}

void usbd_spin_unlock(bool isr) {
  (void) isr;
}

//--------------------------------------------------------------------+
// USB2 controller
//--------------------------------------------------------------------+
bool ch56x_usb2_init(uint8_t rhport, const tusb_rhport_init_t* rh_init) {
  (void) rhport;
  (void) rh_init;
  usb2_inits++;
  usb2_attached = true;
  return true;
}

bool ch56x_usb2_deinit(uint8_t rhport) {
  (void) rhport;
  return true;
}

void ch56x_usb2_int_enable(uint8_t rhport) {
  (void) rhport;
  irq_enable(USBHS_IRQn, true);
}

void ch56x_usb2_int_disable(uint8_t rhport) {
  (void) rhport;
  irq_enable(USBHS_IRQn, false);
}

void ch56x_usb2_int_handler(uint8_t rhport) {
  (void) rhport;
}

void ch56x_usb2_set_address(uint8_t rhport, uint8_t dev_addr) {
  (void) rhport;
  (void) dev_addr;
}

void ch56x_usb2_remote_wakeup(uint8_t rhport) {
  (void) rhport;
}

void ch56x_usb2_connect(uint8_t rhport) {
  (void) rhport;
  usb2_attached = true;
}

void ch56x_usb2_disconnect(uint8_t rhport) {
  (void) rhport;
  usb2_attached = false;
}

void ch56x_usb2_sof_enable(uint8_t rhport, bool en) {
  (void) rhport;
  (void) en;
}

bool ch56x_usb2_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid) {
  (void) rhport;
  (void) setup_tagid;
  return true;
}

void ch56x_usb2_edpt0_status_complete(uint8_t rhport, const tusb_control_request_t* request) {
  (void) rhport;
  (void) request;
}

bool ch56x_usb2_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc_edpt) {
  (void) rhport;
  (void) desc_edpt;
  return true;
}

void ch56x_usb2_edpt_close(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  (void) ep_addr;
}

void ch56x_usb2_edpt_close_all(uint8_t rhport) {
  (void) rhport;
}

bool ch56x_usb2_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t* buffer, uint16_t total_bytes, bool is_isr) {
  (void) rhport;
  (void) ep_addr;
  (void) buffer;
  (void) total_bytes;
  (void) is_isr;
  return true;
}

void ch56x_usb2_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  (void) ep_addr;
}

void ch56x_usb2_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  (void) ep_addr;
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
static void run_ops(task_t task, const char* ops) {
  running = task;
  for (; *ops != 0; ops++) {
    op[task] = *ops;
    if (*ops == 'C') {
      dcd_connect(RHPORT);
    } else if (*ops == 'D') {
      dcd_disconnect(RHPORT);
    } else {
      TEST_ASSERT_NOT_NULL(reinit_func);
      const osal_task_func_t func = reinit_func;
      reinit_func                 = NULL; // dequeued: the callback may queue another
      func(reinit_param);
    }
  }
  running = NOBODY;
}

static void timer_ticks(unsigned count) {
  while (count--) {
    raise_tick();
    TEST_ASSERT_FALSE(tick_pending);
  }
}

static void expect_irqs(bool usb3, bool timer, bool usb2) {
  TEST_ASSERT_EQUAL(usb3, irq_enabled[USBSS_IRQn]);
  TEST_ASSERT_EQUAL(usb3, irq_enabled[LINK_IRQn]);
  TEST_ASSERT_EQUAL(timer, irq_enabled[TMR0_IRQn]);
  TEST_ASSERT_EQUAL(usb2, irq_enabled[USBHS_IRQn]);
}

static void expect_usb3_on(void) {
  TEST_ASSERT_EQUAL(FB_USB3_TRAINING, _fb_state);
  TEST_ASSERT_EQUAL_HEX32(USBSS_LINK_INT_EN_INIT, usbss.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL_HEX32(USBSS_LINK_CFG_INIT | USBSS_LINK_CFG_RX_TERM_EN, usbss.LINK_CFG);
  TEST_ASSERT_EQUAL_HEX32(2, usbss.LINK_CTRL);
  TEST_ASSERT_EQUAL(0, usb2_inits);
  TEST_ASSERT_EQUAL_HEX8(RB_TMR_COUNT_EN, R8_TMR0_CTRL_MOD);
  expect_irqs(true, true, false);
}

static void expect_usb3_torn_down(void) {
  TEST_ASSERT_EQUAL_HEX32(0, usbss.LINK_INT_CTRL);
  TEST_ASSERT_BITS_LOW(USBSS_LINK_CFG_RX_TERM_EN, usbss.LINK_CFG);
}

// USB3 is down for the disconnect window, its next tick brings USB2 up
static void expect_usb3_off(void) {
  TEST_ASSERT_EQUAL(FB_USB3_OFF, _fb_state);
  expect_usb3_torn_down();
  TEST_ASSERT_EQUAL(0, usb2_inits);
  expect_irqs(false, true, false);
}

static void expect_usb2_active(void) {
  TEST_ASSERT_EQUAL(FB_USB2_ACTIVE, _fb_state);
  expect_usb3_torn_down();
  TEST_ASSERT_EQUAL(1, usb2_inits);
  TEST_ASSERT_TRUE(usb2_attached);
  TEST_ASSERT_EQUAL_HEX8(0, R8_TMR0_INTER_EN); // the USB2 handler would not clear its flag
  expect_irqs(false, false, true);
}

// off the bus on both controllers, with nothing left that could change it
static void expect_disconnected(void) {
  expect_usb3_torn_down();
  TEST_ASSERT_FALSE(usb2_attached);
  TEST_ASSERT_EQUAL_HEX8(0, R8_TMR0_INTER_EN);
  if (_fb_state != FB_USB2_ACTIVE) {
    expect_irqs(false, false, false);
  }
}

static void expect_connected(void) {
  if (_fb_state == FB_USB2_ACTIVE) {
    expect_usb2_active();
  } else {
    expect_usb3_on();
  }
}

// the port follows the connect or disconnect that ran last, and still obeys the next ones
static void expect_last_op(void) {
  if (last_op == 'D') {
    expect_disconnected();
  } else {
    expect_connected();
  }
  run_ops(TASK, "D");
  expect_disconnected();
  run_ops(TASK, "C");
  expect_connected();
}

// a partner lost while training: the re-init is queued, the timer keeps running
void setUp(void) {
  memset(&usbss, 0, sizeof(usbss));
  memset(irq_enabled, 0, sizeof(irq_enabled));
  running       = NOBODY;
  mutex_owner   = NOBODY;
  other_waits   = false;
  mutex_fails   = false;
  event         = NOTHING;
  tick_count    = 1;
  in_isr        = false;
  tick_pending  = false;
  ticks_taken   = 0;
  link_pending  = 0;
  link_disabled = false;
  last_op       = 'C';
  usb2_inits    = 0;
  usb2_attached = false;
  reinit_func   = NULL;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  dcd_int_enable(RHPORT);
  link_pending |= USBSS_LINK_IF_TERM_PRESENT;
  take_irqs();
  TEST_ASSERT_NOT_NULL(reinit_func);
}

void tearDown(void) {
}

// Run ops with the event at its nth point; false past the last one
static bool run_at_step(unsigned n, const char* ops, event_t what) {
  ticks_taken = 0;
  step        = 0;
  step_at     = n;
  event       = what;
  run_ops(TASK, ops);
  const bool reached = (event == NOTHING);
  event              = NOTHING;
  TEST_ASSERT_TRUE(reached || n > 3); // the lock, the unlock and something between them
  return reached;
}

// the same from that many ticks into the training
static bool at_step(unsigned n, unsigned ticks, const char* ops, event_t what) {
  setUp();
  timer_ticks(ticks);
  return run_at_step(n, ops, what);
}

void test_reinit_while_training(void) {
  timer_ticks(TRAIN_TICKS - 1);
  run_ops(TASK, "R");
  expect_usb3_on();
}

// the first point is the end of the settle
void test_training_exhausted_at_each_stage_of_the_reinit(void) {
  for (unsigned n = 1; at_step(n, TRAIN_TICKS - 1, "R", TICK); n++) {
    TEST_ASSERT_EQUAL(1, ticks_taken);
    expect_usb3_off();
    timer_ticks(1);
    expect_usb2_active();
  }
}

// every 2nd tick starts a fresh detect cycle, unless a re-init is owed
void test_training_retry_at_each_stage_of_the_reinit(void) {
  for (unsigned n = 1; at_step(n, 1, "R", TICK); n++) {
    TEST_ASSERT_EQUAL(1, ticks_taken);
    expect_usb3_on();
  }
}

void test_usb2_active_before_the_reinit(void) {
  timer_ticks(TRAIN_TICKS + 1);
  expect_usb2_active();
  usbss.UEP_CFG = 0; // an init would set it
  run_ops(TASK, "R");
  TEST_ASSERT_EQUAL_HEX32(0, usbss.UEP_CFG);
  expect_usb2_active();
}

// the re-init writes nothing after a disconnect that cancels it
void test_disconnect_during_the_settle(void) {
  other_ops = "D";
  TEST_ASSERT_TRUE(at_step(1, 0, "R", OTHER_OPS));
  const USBSS_TypeDef left = usbss;
  expect_disconnected();
  setUp();
  run_ops(TASK, "D");
  TEST_ASSERT_EQUAL_MEMORY(&usbss, &left, sizeof(left));
  run_ops(TASK, "R");
  TEST_ASSERT_EQUAL_MEMORY(&left, &usbss, sizeof(left));
  expect_disconnected();
}

static const char* const task_ops[] = {"D", "C", "DC", "CD"};
// training, USB3 off, USB2 active
static const unsigned port_ticks[] = {0, TRAIN_TICKS, TRAIN_TICKS + 1};

void test_other_task_at_each_stage_of_the_reinit(void) {
  for (unsigned i = 0; i < TU_ARRAY_SIZE(task_ops); i++) {
    other_ops = task_ops[i];
    for (unsigned n = 1; at_step(n, 1, "R", OTHER_OPS); n++) {
      TEST_ASSERT_EQUAL_CHAR(other_ops[strlen(other_ops) - 1], last_op);
      expect_last_op();
    }
  }
}

void test_connect_and_disconnect_from_two_tasks(void) {
  for (unsigned s = 0; s < TU_ARRAY_SIZE(port_ticks); s++) {
    for (unsigned i = 0; i < TU_ARRAY_SIZE(task_ops); i++) {
      for (unsigned k = 0; k < TU_ARRAY_SIZE(task_ops); k++) {
        other_ops = task_ops[k];
        for (unsigned n = 1; at_step(n, port_ticks[s], task_ops[i], OTHER_OPS); n++) {
          expect_last_op();
        }
      }
    }
  }
}

// a tick in FB_USB3_OFF hands the port to USB2, but not once the call has chosen the controller
void test_tick_or_unlock_while_connecting_or_disconnecting(void) {
  for (unsigned s = 0; s < TU_ARRAY_SIZE(port_ticks); s++) {
    for (unsigned i = 0; i < TU_ARRAY_SIZE(task_ops); i++) {
      for (unsigned n = 1; at_step(n, port_ticks[s], task_ops[i], TICK); n++) {
        expect_last_op();
      }
      for (unsigned n = 1; at_step(n, port_ticks[s], task_ops[i], UNLOCK); n++) {
        expect_last_op();
      }
    }
  }
}

// a vector unmasked behind the hold must not serve an endpoint under the init; the next unlock masks it again
void test_late_unmask_while_connecting_or_disconnecting(void) {
  for (unsigned s = 0; s < TU_ARRAY_SIZE(port_ticks); s++) {
    for (unsigned i = 0; i < TU_ARRAY_SIZE(task_ops); i++) {
      for (unsigned n = 1; at_step(n, port_ticks[s], task_ops[i], LATE_UNMASK); n++) {
        dcd_int_disable(RHPORT);
        dcd_int_enable(RHPORT);
        expect_last_op();
      }
    }
  }
}

// the same with the link enabled
void test_late_unmask_with_the_link_enabled(void) {
  setups_served = 0;
  for (unsigned i = 0; i < TU_ARRAY_SIZE(task_ops); i++) {
    for (unsigned n = 1;; n++) {
      setUp();
      run_ops(TASK, "R");
      if (!run_at_step(n, task_ops[i], LATE_UNMASK)) {
        break;
      }
      dcd_int_disable(RHPORT);
      dcd_int_enable(RHPORT);
      expect_last_op();
    }
  }
  TEST_ASSERT_GREATER_THAN(0, setups_served); // the vector is delivered where the driver allows it
}

// a connect starved for a whole training window (no terminations seen: 4 ticks) still trains USB3 with a full window,
// unless it is starved after the hold, with training under way
void test_training_exhausted_while_connecting(void) {
  unsigned taken_in_hold = 0;
  for (unsigned n = 1;; n++) {
    setUp();
    run_ops(TASK, "D");
    tick_count = 4;
    if (!run_at_step(n, "C", TICK)) {
      break;
    }
    if (event_in_hold) {
      taken_in_hold += ticks_taken;
      expect_usb3_on();
      timer_ticks(3);
      expect_usb3_on();
      timer_ticks(1);
      expect_usb3_off();
    }
    dcd_int_disable(RHPORT);
    dcd_int_enable(RHPORT);
    if (_fb_state == FB_USB3_OFF) {
      expect_usb3_off();
      timer_ticks(1);
    }
    expect_connected();
  }
  TEST_ASSERT_GREATER_THAN(0, taken_in_hold);
}

void test_tick_at_each_unmask(void) {
  for (unsigned n = 1; n <= 3; n++) {
    setUp();
    timer_ticks(TRAIN_TICKS - 1);
    dcd_int_disable(RHPORT);
    step    = 0;
    step_at = n;
    event   = TICK;
    dcd_int_enable(RHPORT);
    TEST_ASSERT_EQUAL(NOTHING, event);
    expect_usb3_off();
    timer_ticks(1);
    expect_usb2_active();
  }
}

// an endpoint event stays latched through the teardown, and must not be served by a vector unmasked later
void test_stale_endpoint_event(void) {
  usbss.USB_STATUS   = USBSS_USB_STATUS_EP_EVT;
  usbss.UEP0_RX_CTRL = USBSS_EP_RX_SETUP;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_EQUAL_HEX32(USBSS_EP_RX_SETUP, usbss.UEP0_RX_CTRL); // not served
  run_ops(TASK, "D");
  dcd_int_disable(RHPORT);
  dcd_int_enable(RHPORT);
  expect_disconnected();
}

void test_nothing_is_written_without_the_mutex(void) {
  const USBSS_TypeDef before = usbss;
  mutex_fails                = true;
  run_ops(TASK, "RCD");
  _link_mutex = NULL; // before the first dcd_init()
  mutex_fails = false;
  run_ops(TASK, "CD");
  TEST_ASSERT_EQUAL_MEMORY(&before, &usbss, sizeof(before));
  expect_irqs(true, true, false);
}

// another task may still wait on it after tud_deinit()
void test_mutex_is_created_once(void) {
  _link_mutex   = NULL;
  mutex_creates = 0;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  TEST_ASSERT_TRUE(dcd_deinit(RHPORT));
  TEST_ASSERT_EQUAL_PTR(&_link_mutexdef, _link_mutex);
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  TEST_ASSERT_EQUAL(1, mutex_creates);
}
