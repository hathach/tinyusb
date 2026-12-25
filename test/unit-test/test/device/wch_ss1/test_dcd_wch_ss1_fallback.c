/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// the vector masks, for a timer tick raised while its vector is masked to wait
#include <stdbool.h>
#include "core_riscv.h"
static void irq_enable(IRQn_Type irq, bool enabled);
#undef PFIC_EnableIRQ
#undef PFIC_DisableIRQ
#define PFIC_EnableIRQ(_irq)  irq_enable(_irq, true)
#define PFIC_DisableIRQ(_irq) irq_enable(_irq, false)

// Compile the driver itself, against RAM registers (test/support/fake_vendor/CH56xSFR.h).
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

enum {
  RHPORT      = 0,
  TRAIN_TICKS = 8 // training is exhausted at this tick once terminations were seen
};

uint32_t test_tmr0_regs[0x10 / 4];

static USBSS_TypeDef usbss;
static USBSS_TypeDef usbss_at_tick; // the registers the last tick found
static bool          irq_enabled[TMR0_IRQn + 1];
static bool          tick_pending;
static bool          tick_at_mask;  // raise a tick at the next PFIC_DisableIRQ()
static bool          tick_at_usbss; // raise a tick at the next USBSS access
static uint32_t      link_pending;  // LINK_INT_FLAG bits waiting for the link vector
static unsigned      ticks_taken;
static unsigned      usb2_inits;

// what another task or the link does at the next USBSS access, or vector mask write, that fits
static enum {
  STEP_NONE,
  RECONNECT_AT_END,     // at usb30_hw_init()'s last write; the link then trains and loses its partner
  DISCONNECT_AT_INIT,   // once usb30_hw_init() has started, then the next step
  CONNECT_AT_TEARDOWN,  // at the last write of the teardown that repeats the disconnect, then the next step
  DISABLE_AT_INIT,      // usb30_hw_init() sets GO_DISABLED: LINK_IF_DISABLE latches
  DISCONNECT_IN_INIT,   // once usb30_hw_init() has started, with no next step
  DISCONNECT_AT_UNMASK, // just before step_irq is unmasked, then step_after_disconnect
  CONNECT_AT_MASK       // just before step_irq is masked again
} step, step_after_disconnect;
static IRQn_Type step_irq;

static osal_task_func_t reinit_func;
static void*            reinit_param;

static void take_tick(void) {
  if (tick_pending && irq_enabled[TMR0_IRQn]) {
    tick_pending  = false;
    usbss_at_tick = usbss;
    ticks_taken++;
    R8_TMR0_INT_FLAG = RB_TMR_IF_CYC_END;
    dcd_int_handler(RHPORT);
    R8_TMR0_INT_FLAG = 0; // write 1 to clear
  }
}

static void take_link(void) {
  if ((link_pending & usbss.LINK_INT_CTRL) != 0 && irq_enabled[LINK_IRQn]) {
    R8_TMR0_INT_FLAG    = 0; // write 1 to clear
    usbss.USB_STATUS    = 0; // write 1 to clear
    usbss.LINK_INT_FLAG = link_pending;
    link_pending        = 0;
    dcd_int_handler(RHPORT);
    usbss.LINK_INT_FLAG = 0; // write 1 to clear
  }
}

static void link_irq(uint32_t flag) {
  link_pending |= flag;
  take_link();
}

static void take_step(void) {
  const uint32_t go_disabled = USBSS_LINK_CTRL_GO_DISABLED;
  if (step == RECONNECT_AT_END && usbss.LINK_INT_CTRL != 0) {
    step = STEP_NONE;
    dcd_disconnect(RHPORT);
    dcd_connect(RHPORT);
    link_irq(USBSS_LINK_IF_TXEQ | USBSS_LINK_IF_RDY | USBSS_LINK_IF_TERM_PRESENT);
  } else if (step == DISCONNECT_AT_INIT && usbss.LINK_CFG == USBSS_LINK_CFG_INIT) {
    step = STEP_NONE;
    dcd_disconnect(RHPORT);
    step = CONNECT_AT_TEARDOWN;
  } else if (step == DISCONNECT_IN_INIT && usbss.LINK_CFG == USBSS_LINK_CFG_INIT) {
    step = STEP_NONE;
    dcd_disconnect(RHPORT);
  } else if (step == CONNECT_AT_TEARDOWN && usbss.LINK_INT_CTRL == 0 && usbss.LINK_CTRL == (go_disabled | 3)) {
    step = STEP_NONE;
    dcd_connect(RHPORT);
    step = DISABLE_AT_INIT;
  } else if (step == DISABLE_AT_INIT && (usbss.LINK_CTRL & go_disabled)) {
    step = STEP_NONE;
    link_irq(USBSS_LINK_IF_DISABLE);
  }
}

USBSS_TypeDef* test_usbss(void) {
  if (usbss.LINK_INT_FLAG == 0xFFFFFFFFu) { // write 1 to clear
    usbss.LINK_INT_FLAG = 0;
    link_pending        = 0;
  }
  if (tick_at_usbss) {
    tick_at_usbss = false;
    tick_pending  = true;
    take_tick();
  }
  take_step();
  return &usbss;
}

static void irq_enable(IRQn_Type irq, bool enabled) {
  if (!enabled && tick_at_mask) {
    tick_at_mask = false;
    tick_pending = true;
    take_tick();
  }
  if (enabled && step == DISCONNECT_AT_UNMASK && irq == step_irq) {
    step = STEP_NONE;
    dcd_disconnect(RHPORT);
    step = step_after_disconnect;
  } else if (!enabled && step == CONNECT_AT_MASK && irq == step_irq) {
    step = STEP_NONE;
    dcd_connect(RHPORT);
  }
  irq_enabled[irq] = enabled;
  take_tick();
  take_link();
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

bool usbd_defer_func(osal_task_func_t func, void* param, bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_NULL(reinit_func);
  reinit_func  = func;
  reinit_param = param;
  return true;
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
}

void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
}

//--------------------------------------------------------------------+
// USB2 controller
//--------------------------------------------------------------------+
bool ch56x_usb2_init(uint8_t rhport, const tusb_rhport_init_t* rh_init) {
  (void) rhport;
  (void) rh_init;
  usb2_inits++;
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
}

void ch56x_usb2_disconnect(uint8_t rhport) {
  (void) rhport;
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
static void timer_ticks(unsigned count) {
  while (count--) {
    tick_pending = true;
    take_tick();
    TEST_ASSERT_FALSE(tick_pending);
  }
}

static void run_reinit(void) {
  TEST_ASSERT_NOT_NULL(reinit_func);
  const osal_task_func_t func = reinit_func;
  reinit_func = NULL; // dequeued: the callback may queue another
  func(reinit_param);
}

static void expect_irqs(bool usb3, bool timer, bool usb2) {
  TEST_ASSERT_EQUAL(usb3, irq_enabled[USBSS_IRQn]);
  TEST_ASSERT_EQUAL(usb3, irq_enabled[LINK_IRQn]);
  TEST_ASSERT_EQUAL(timer, irq_enabled[TMR0_IRQn]);
  TEST_ASSERT_EQUAL(usb2, irq_enabled[USBHS_IRQn]);
}

static void expect_usb3_on(void) {
  TEST_ASSERT_EQUAL_HEX32(USBSS_LINK_INT_EN_INIT, usbss.LINK_INT_CTRL);
  TEST_ASSERT_BITS_HIGH(USBSS_LINK_CFG_RX_TERM_EN, usbss.LINK_CFG);
  TEST_ASSERT_EQUAL(0, usb2_inits);
  expect_irqs(true, true, false);
}

// USB3 is down for the disconnect window, its next tick brings USB2 up
static void expect_usb3_off(void) {
  TEST_ASSERT_EQUAL_HEX32(0, usbss.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL(0, usb2_inits);
  expect_irqs(false, true, false);
}

static void expect_disconnected(void) {
  TEST_ASSERT_EQUAL_HEX32(0, usbss.LINK_INT_CTRL);
  TEST_ASSERT_BITS_LOW(USBSS_LINK_CFG_RX_TERM_EN, usbss.LINK_CFG);
  TEST_ASSERT_EQUAL(0, usb2_inits);
  expect_irqs(false, false, false);
}

static void expect_usb2_active(void) {
  TEST_ASSERT_EQUAL_HEX32(0, usbss.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL(1, usb2_inits);
  expect_irqs(false, false, true);
}

// a partner lost while training: the re-init is queued, the timer keeps running
void setUp(void) {
  memset(&usbss, 0, sizeof(usbss));
  memset(irq_enabled, 0, sizeof(irq_enabled));
  tick_pending  = false;
  tick_at_mask  = false;
  tick_at_usbss = false;
  link_pending  = 0;
  step          = STEP_NONE;
  ticks_taken   = 0;
  usb2_inits    = 0;
  reinit_func   = NULL;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  dcd_int_enable(RHPORT);
  link_irq(USBSS_LINK_IF_TERM_PRESENT);
}

void tearDown(void) {
}

void test_reinit_while_training(void) {
  timer_ticks(TRAIN_TICKS - 1);
  run_reinit();
  expect_usb3_on();
}

// the settle touches no register: its end, just before the timer is masked, stands for all of it
void test_training_exhausted_during_the_settle(void) {
  timer_ticks(TRAIN_TICKS - 1);
  expect_irqs(true, true, false);
  tick_at_mask = true;
  run_reinit();
  TEST_ASSERT_EQUAL(TRAIN_TICKS, ticks_taken);
  expect_usb3_off();
  timer_ticks(1);
  expect_usb2_active();
}

void test_usb2_active_before_the_reinit(void) {
  timer_ticks(TRAIN_TICKS + 1);
  expect_usb2_active();
  run_reinit();
  expect_usb2_active();
}

void test_training_exhausted_while_reinitializing(void) {
  timer_ticks(TRAIN_TICKS - 1);
  tick_at_usbss = true;
  run_reinit();
  TEST_ASSERT_EQUAL(TRAIN_TICKS, ticks_taken);
  // taken after usb30_hw_init()'s last writes
  TEST_ASSERT_EQUAL_HEX32(USBSS_LINK_INT_EN_INIT, usbss_at_tick.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL_HEX32(2, usbss_at_tick.LINK_CTRL);
  expect_usb3_off();
  timer_ticks(1);
  expect_usb2_active();
}

// another task reconnects during the init: the link is lost before the callback is done, and needs a run of its own
void test_partner_loss_after_a_reconnect_while_reinitializing(void) {
  step = RECONNECT_AT_END;
  run_reinit();
  TEST_ASSERT_EQUAL(STEP_NONE, step);
  TEST_ASSERT_EQUAL(FB_USB3_UP, _fb_state);
  TEST_ASSERT_EQUAL_HEX32(0, usbss.LINK_INT_CTRL);
  run_reinit();
  expect_usb3_on();
}

// the init that follows the connect latches LINK_IF_DISABLE: taken there, it would hand the port to USB2 under the init
void test_connect_while_undoing_the_reinit(void) {
  timer_ticks(1);
  step = DISCONNECT_AT_INIT;
  run_reinit();
  TEST_ASSERT_EQUAL(STEP_NONE, step);
  expect_usb3_on();
  TEST_ASSERT_EQUAL(FB_USB3_TRAINING, _fb_state);
  TEST_ASSERT_EQUAL(0, _fb_train_ticks);
  TEST_ASSERT_EQUAL_HEX8(RB_TMR_COUNT_EN, R8_TMR0_CTRL_MOD);
}

void test_disconnect_while_reinitializing(void) {
  step = DISCONNECT_IN_INIT;
  run_reinit();
  TEST_ASSERT_EQUAL(STEP_NONE, step);
  expect_disconnected();
  dcd_connect(RHPORT);
  expect_usb3_on();
}

static const IRQn_Type usb3_irqs[] = { TMR0_IRQn, USBSS_IRQn, LINK_IRQn };

// the re-init resumes with that vector's unmask
void test_disconnect_while_unmasking(void) {
  for (unsigned i = 0; i < TU_ARRAY_SIZE(usb3_irqs); i++) {
    setUp();
    step                  = DISCONNECT_AT_UNMASK;
    step_after_disconnect = STEP_NONE;
    step_irq              = usb3_irqs[i];
    run_reinit();
    TEST_ASSERT_EQUAL(STEP_NONE, step);
    expect_disconnected();
    dcd_connect(RHPORT);
    expect_usb3_on();
  }
}

// masking again for that disconnect must not outlive a connect
void test_connect_while_masking_again(void) {
  for (unsigned i = 0; i < TU_ARRAY_SIZE(usb3_irqs); i++) {
    setUp();
    step                  = DISCONNECT_AT_UNMASK;
    step_after_disconnect = CONNECT_AT_MASK;
    step_irq              = usb3_irqs[i];
    run_reinit();
    TEST_ASSERT_EQUAL(STEP_NONE, step);
    expect_usb3_on();
  }
}

void test_takeover_when_unmasked(void) {
  timer_ticks(TRAIN_TICKS);
  expect_usb3_off();
  dcd_int_disable(RHPORT);
  tick_pending = true;
  dcd_int_enable(RHPORT);
  expect_usb2_active();
}
