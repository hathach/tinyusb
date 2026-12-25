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
static unsigned      ticks_taken;
static unsigned      usb2_inits;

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

USBSS_TypeDef* test_usbss(void) {
  if (tick_at_usbss) {
    tick_at_usbss = false;
    tick_pending  = true;
    take_tick();
  }
  return &usbss;
}

static void irq_enable(IRQn_Type irq, bool enabled) {
  if (!enabled && tick_at_mask) {
    tick_at_mask = false;
    tick_pending = true;
    take_tick();
  }
  irq_enabled[irq] = enabled;
  take_tick();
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
  reinit_func(reinit_param);
}

static void expect_irqs(bool usb3, bool timer, bool usb2) {
  TEST_ASSERT_EQUAL(usb3, irq_enabled[USBSS_IRQn]);
  TEST_ASSERT_EQUAL(usb3, irq_enabled[LINK_IRQn]);
  TEST_ASSERT_EQUAL(timer, irq_enabled[TMR0_IRQn]);
  TEST_ASSERT_EQUAL(usb2, irq_enabled[USBHS_IRQn]);
}

// USB3 is down for the disconnect window, its next tick brings USB2 up
static void expect_usb3_off(void) {
  TEST_ASSERT_EQUAL_HEX32(0, usbss.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL(0, usb2_inits);
  expect_irqs(false, true, false);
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
  ticks_taken   = 0;
  usb2_inits    = 0;
  reinit_func   = NULL;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  R8_TMR0_INT_FLAG = 0; // write 1 to clear
  dcd_int_enable(RHPORT);

  usbss.LINK_INT_FLAG = USBSS_LINK_IF_TERM_PRESENT;
  dcd_int_handler(RHPORT);
  usbss.LINK_INT_FLAG = 0; // write 1 to clear
}

void tearDown(void) {
}

void test_reinit_while_training(void) {
  timer_ticks(TRAIN_TICKS - 1);
  run_reinit();
  TEST_ASSERT_EQUAL_HEX32(USBSS_LINK_INT_EN_INIT, usbss.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL(0, usb2_inits);
  expect_irqs(true, true, false);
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
