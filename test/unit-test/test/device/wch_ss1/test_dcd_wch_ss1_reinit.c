/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// The deferred link re-init without an RTOS and without the USB2 fallback: only the link interrupt preempts it.

#include <string.h>

#include "unity.h"
#include "osal/osal.h"

TU_VERIFY_STATIC(!OSAL_MUTEX_REQUIRED, "this test covers the driver without a mutex");

// the link vector's mask
#include "core_riscv.h"
static void irq_enable(IRQn_Type irq, bool enabled);
#undef PFIC_EnableIRQ
#undef PFIC_DisableIRQ
#define PFIC_EnableIRQ(_irq)  irq_enable(_irq, true)
#define PFIC_DisableIRQ(_irq) irq_enable(_irq, false)

// Compile the driver itself, against RAM registers (test/support/fake_vendor/CH56xSFR.h).
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

enum { RHPORT = 0, QUEUE_DEPTH = 4 };

static USBSS_TypeDef usbss;
static uint32_t      link_pending; // LINK_INT_FLAG bits waiting for the link vector
static bool          link_disabled;
static bool          link_irq_enabled;
static bool          in_isr;
static bool          term_changes; // raise TERM_PRESENT once usb30_hw_init() has enabled the link interrupts

static struct {
  osal_task_func_t func;
  void*            param;
} queue[QUEUE_DEPTH];
static unsigned queued;
static unsigned ran;
static bool     queue_full;

static void take_link(void) {
  if (!in_isr && link_irq_enabled && (link_pending & usbss.LINK_INT_CTRL) != 0) {
    in_isr              = true;
    usbss.LINK_INT_FLAG = link_pending;
    link_pending        = 0;
    dcd_int_handler(RHPORT);
    usbss.LINK_INT_FLAG = 0; // write 1 to clear
    in_isr              = false;
  }
}

// LINK_STATUS_PRESENT tells the driver whether the partner came or went
static void change_term(void) {
  link_pending |= USBSS_LINK_IF_TERM_PRESENT;
  take_link();
}

static void lose_partner(void) {
  usbss.LINK_STATUS = 0;
  change_term();
}

USBSS_TypeDef* test_usbss(void) {
  if (usbss.LINK_INT_FLAG == 0xFFFFFFFFu) { // write 1 to clear
    usbss.LINK_INT_FLAG = 0;
    link_pending        = 0;
  }
  const bool disabled = (usbss.LINK_CTRL & USBSS_LINK_CTRL_GO_DISABLED) != 0;
  if (disabled && !link_disabled) {
    link_pending |= USBSS_LINK_IF_DISABLE;
  }
  link_disabled = disabled;
  take_link();
  if (term_changes && usbss.LINK_INT_CTRL != 0) {
    term_changes = false;
    change_term();
  }
  return &usbss;
}

static void irq_enable(IRQn_Type irq, bool enabled) {
  if (irq == LINK_IRQn) {
    link_irq_enabled = enabled;
    take_link();
  }
}

void dcd_event_handler(dcd_event_t const* event, bool isr) {
  (void) event;
  (void) isr;
}

bool usbd_defer_func(osal_task_func_t func, void* param, bool isr) {
  (void) isr;
  if (queue_full) {
    return false;
  }
  TEST_ASSERT_LESS_THAN(QUEUE_DEPTH, queued);
  queue[queued].func  = func;
  queue[queued].param = param;
  queued++;
  return true;
}

void usbd_spin_lock(bool isr) {
  (void) isr;
}

void usbd_spin_unlock(bool isr) {
  (void) isr;
}

static void run_next(void) {
  TEST_ASSERT_LESS_THAN(queued, ran);
  const unsigned i = ran++;
  queue[i].func(queue[i].param);
  (void) test_usbss(); // interrupts raised by the last register write
}

static void expect_link_up(bool up) {
  TEST_ASSERT_EQUAL_HEX32(up ? USBSS_LINK_INT_EN_INIT : 0, usbss.LINK_INT_CTRL);
  TEST_ASSERT_EQUAL_HEX32(up ? (USBSS_LINK_CFG_INIT | USBSS_LINK_CFG_RX_TERM_EN)
                             : (USBSS_LINK_CFG_PIPE_RESET | USBSS_LINK_CFG_LFPS_RX_PD), usbss.LINK_CFG);
}

// no re-init is owed: endpoint events are served
static void expect_nothing_owed(void) {
  TEST_ASSERT_EQUAL(queued, ran);
  usbss.USB_STATUS   = USBSS_USB_STATUS_EP_EVT;
  usbss.UEP0_RX_CTRL = USBSS_EP_RX_SETUP;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_EQUAL_HEX32(USBSS_UEP0_RX_ARM, usbss.UEP0_RX_CTRL);
}

void setUp(void) {
  memset(&usbss, 0, sizeof(usbss));
  link_pending     = 0;
  link_disabled    = false;
  link_irq_enabled = false;
  in_isr           = false;
  term_changes     = false;
  queue_full       = false;
  queued           = 0;
  ran              = 0;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  dcd_int_enable(RHPORT);
}

void tearDown(void) {
}

void test_partner_loss_reinitializes_in_the_task(void) {
  lose_partner();
  expect_link_up(false);
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}

// usb30_hw_init() enables the link interrupts before the re-init task is done: a loss from then on needs its own run
void test_partner_loss_while_reinitializing(void) {
  lose_partner();
  term_changes = true;
  run_next();
  expect_link_up(false);
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}

// polling started by the interrupt must survive the rest of the init
void test_partner_present_while_reinitializing(void) {
  lose_partner();
  usbss.LINK_STATUS = USBSS_LINK_STATUS_PRESENT;
  term_changes      = true;
  run_next();
  TEST_ASSERT_FALSE(term_changes);
  expect_link_up(true);
  TEST_ASSERT_EQUAL_HEX32(USBSS_LINK_CTRL_POLLING_EN | 2, usbss.LINK_CTRL);
  expect_nothing_owed();
}

void test_partner_loss_with_a_full_queue(void) {
  queue_full = true;
  lose_partner();
  expect_link_up(true);
}

void test_disconnect_cancels_the_reinit(void) {
  lose_partner();
  dcd_disconnect(RHPORT);
  run_next();
  expect_link_up(false);
}

// the init latches LINK_IF_DISABLE with the link vector unmasked
void test_connect_while_connected(void) {
  dcd_connect(RHPORT);
  expect_link_up(true);
  expect_nothing_owed();
}

void test_reinit_after_a_disconnected_session(void) {
  dcd_disconnect(RHPORT);
  TEST_ASSERT_TRUE(dcd_deinit(RHPORT));
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  dcd_int_enable(RHPORT);
  lose_partner();
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}

// a cancelled copy stays queued and may serve a later request
void test_cancelled_reinit_before_a_later_one(void) {
  lose_partner();
  dcd_disconnect(RHPORT);
  dcd_connect(RHPORT);
  lose_partner();
  expect_link_up(false);
  run_next();
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}
