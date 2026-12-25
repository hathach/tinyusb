/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// the link vector's mask, for an interrupt raised while it is masked to wait
#include <stdbool.h>
#include "core_riscv.h"
static void irq_enable(IRQn_Type irq, bool enabled);
#undef PFIC_EnableIRQ
#undef PFIC_DisableIRQ
#define PFIC_EnableIRQ(_irq)  irq_enable(_irq, true)
#define PFIC_DisableIRQ(_irq) irq_enable(_irq, false)

// the settle delay, for a disconnect while it runs: it touches no register
static void link_delay(uint32_t us);
#define link_delay_us(_us) link_delay(_us)

// Compile the driver itself, against RAM registers (test/support/fake_vendor/CH56xSFR.h).
#include "../../../../../src/portable/wch/wch_ss1/dcd_wch_ss1.c"

enum { RHPORT = 0, QUEUE_DEPTH = 4 };

static USBSS_TypeDef usbss;
static bool          partner_lost; // raise a partner loss once usb30_hw_init() has enabled the link interrupts
static bool          link_irq_enabled;
static unsigned      irq_mask_writes;
static bool          disconnect_at_delay; // disconnect in the next link_delay_us()
static bool          disconnect_at_usbss; // disconnect at the next USBSS access
static bool          connect_at_teardown; // connect at the first USBSS access of the teardown after that disconnect
static USBSS_TypeDef usbss_at_disconnect; // the registers dcd_disconnect() left

static struct {
  osal_task_func_t func;
  void*            param;
} queue[QUEUE_DEPTH];
static unsigned queued;
static unsigned ran;
static bool     queue_full;

static void link_interrupt(void) {
  usbss.LINK_INT_FLAG = USBSS_LINK_IF_TERM_PRESENT;
  usbss.LINK_STATUS   = 0;
  dcd_int_handler(RHPORT);
  usbss.LINK_INT_FLAG = 0; // write 1 to clear
}

static void take_partner_loss(void) {
  if (partner_lost && link_irq_enabled && usbss.LINK_INT_CTRL != 0) {
    partner_lost = false;
    link_interrupt();
  }
}

static void disconnect(void) {
  dcd_disconnect(RHPORT);
  usbss_at_disconnect = usbss;
}

static void link_delay(uint32_t us) {
  (void) us;
  if (disconnect_at_delay) {
    disconnect_at_delay = false;
    disconnect();
  }
}

USBSS_TypeDef* test_usbss(void) {
  take_partner_loss();
  if (disconnect_at_usbss) {
    disconnect_at_usbss = false;
    disconnect();
  } else if (connect_at_teardown && usbss.LINK_CTRL == 2) { // usb30_hw_init()'s last write
    connect_at_teardown = false;
    dcd_connect(RHPORT);
  }
  return &usbss;
}

static void irq_enable(IRQn_Type irq, bool enabled) {
  irq_mask_writes++;
  if (irq == LINK_IRQn) {
    link_irq_enabled = enabled;
    take_partner_loss();
  }
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

bool usbd_defer_func(osal_task_func_t func, void* param, bool in_isr) {
  (void) in_isr;
  if (queue_full) {
    return false;
  }
  TEST_ASSERT_LESS_THAN(QUEUE_DEPTH, queued);
  queue[queued].func  = func;
  queue[queued].param = param;
  queued++;
  return true;
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
}

void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
}

static void run_next(void) {
  TEST_ASSERT_LESS_THAN(queued, ran);
  const unsigned i = ran++;
  queue[i].func(queue[i].param);
}

static void expect_link_up(bool up) {
  TEST_ASSERT_EQUAL_HEX32(up ? USBSS_LINK_INT_EN_INIT : 0, usbss.LINK_INT_CTRL);
}

// no re-init is owed: endpoint events are served
static void expect_nothing_owed(void) {
  TEST_ASSERT_EQUAL(queued, ran);
  usbss.LINK_INT_FLAG = 0; // write 1 to clear
  usbss.USB_STATUS    = USBSS_USB_STATUS_EP_EVT;
  usbss.UEP0_RX_CTRL  = USBSS_EP_RX_SETUP;
  dcd_int_handler(RHPORT);
  TEST_ASSERT_EQUAL_HEX32(USBSS_UEP0_RX_ARM, usbss.UEP0_RX_CTRL);
}

void setUp(void) {
  memset(&usbss, 0, sizeof(usbss));
  partner_lost        = false;
  link_irq_enabled    = false;
  disconnect_at_delay = false;
  disconnect_at_usbss = false;
  connect_at_teardown = false;
  queue_full          = false;
  queued              = 0;
  ran                 = 0;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  dcd_int_enable(RHPORT);
}

void tearDown(void) {
}

void test_partner_loss_reinitializes_in_the_task(void) {
  link_interrupt();
  expect_link_up(false);
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}

// usb30_hw_init() enables the link interrupts before the re-init task is done: a loss from then on needs its own run
void test_partner_loss_while_reinitializing(void) {
  link_interrupt();
  partner_lost = true;
  run_next();
  expect_link_up(false);
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}

void test_partner_loss_with_a_full_queue(void) {
  queue_full = true;
  link_interrupt();
  expect_link_up(true);
}

void test_disconnect_cancels_the_reinit(void) {
  link_interrupt();
  dcd_disconnect(RHPORT);
  run_next();
  expect_link_up(false);
}

// the re-init stops there: no register or interrupt mask is touched after the disconnect
void test_disconnect_during_the_settle(void) {
  link_interrupt();
  disconnect_at_delay = true;
  irq_mask_writes     = 0;
  run_next();
  TEST_ASSERT_FALSE(disconnect_at_delay);
  expect_link_up(false);
  TEST_ASSERT_EQUAL_MEMORY(&usbss_at_disconnect, &usbss, sizeof(usbss));
  TEST_ASSERT_EQUAL(0, irq_mask_writes);
}

// another task preempts usb30_hw_init(), which then resumes and restores the terminations
void test_disconnect_while_reinitializing(void) {
  link_interrupt();
  disconnect_at_usbss = true;
  run_next();
  TEST_ASSERT_FALSE(disconnect_at_usbss);
  expect_link_up(false);
  TEST_ASSERT_BITS_LOW(USBSS_LINK_CFG_RX_TERM_EN, usbss.LINK_CFG);
  TEST_ASSERT_TRUE(link_irq_enabled); // dcd_connect() does not unmask it

  dcd_connect(RHPORT);
  expect_link_up(true);
  expect_nothing_owed();
}

// the teardown that undoes the re-init must not outlive the disconnect either
void test_connect_while_undoing_the_reinit(void) {
  link_interrupt();
  disconnect_at_usbss = true;
  connect_at_teardown = true;
  run_next();
  TEST_ASSERT_FALSE(connect_at_teardown);
  expect_link_up(true);
  TEST_ASSERT_BITS_HIGH(USBSS_LINK_CFG_RX_TERM_EN, usbss.LINK_CFG);
  expect_nothing_owed();
}

void test_reinit_after_a_disconnected_session(void) {
  dcd_disconnect(RHPORT);
  TEST_ASSERT_TRUE(dcd_deinit(RHPORT));
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
  dcd_int_enable(RHPORT);
  link_interrupt();
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}

// a cancelled copy stays queued and may serve a later request
void test_cancelled_reinit_before_a_later_one(void) {
  link_interrupt();
  dcd_disconnect(RHPORT);
  dcd_connect(RHPORT);
  link_interrupt();
  expect_link_up(false);
  run_next();
  run_next();
  expect_link_up(true);
  expect_nothing_owed();
}
