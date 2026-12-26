/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// osal_rtthread's spinlock on SMP: both sides take rt_spin_lock_irqsave(), so a task's region also has the local
// interrupts off and the USB ISR cannot run inside it; the owner's saved interrupt state is the one restored.

#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"

TU_VERIFY_STATIC(CFG_TUSB_OS == OPT_OS_RTTHREAD && TUP_MCU_MULTIPLE_CORE, "this test covers osal_rtthread on SMP");

static bool irq_on; // local interrupts

// The real lock is a non-recursive ticket lock: a second acquisition by its owner never returns
rt_base_t rt_spin_lock_irqsave(struct rt_spinlock* lock) {
  TEST_ASSERT_EQUAL_MESSAGE(0, lock->locked, "recursive acquisition deadlocks");
  lock->locked = 1;
  const rt_base_t level = irq_on ? 1 : 0;
  irq_on = false;
  return level;
}

void rt_spin_unlock_irqrestore(struct rt_spinlock* lock, rt_base_t level) {
  TEST_ASSERT_EQUAL(1, lock->locked);
  lock->locked = 0;
  irq_on       = level != 0;
}

void rt_spin_lock_init(struct rt_spinlock* lock) {
  lock->locked = 0;
}

static OSAL_SPINLOCK_DEF(spin, NULL);

void setUp(void) {
  irq_on = true;
  osal_spin_init(&spin);
}

void tearDown(void) {
}

void test_task_lock_turns_interrupts_off_and_restores_them(void) {
  osal_spin_lock(&spin, false);
  TEST_ASSERT_FALSE(irq_on);
  osal_spin_unlock(&spin, false);
  TEST_ASSERT_TRUE(irq_on);
}

void test_owner_state_survives_until_its_release(void) {
  osal_spin_lock(&spin, false);
  osal_spin_unlock(&spin, false);
  irq_on = false;
  osal_spin_lock(&spin, true);
  osal_spin_unlock(&spin, true);
  TEST_ASSERT_FALSE(irq_on); // the second owner's state, not the first's
}
