/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// osal_rtx4's spinlock: a task-side lock masks the port interrupt for its region; the ISR side, already in the
// interrupt, does nothing. Overlapping tasks are not serialized.

#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"

TU_VERIFY_STATIC(CFG_TUSB_OS == OPT_OS_RTX4, "this test covers osal_rtx4");

static bool int_enabled;

static void int_set(bool enabled) {
  TEST_ASSERT_NOT_EQUAL(int_enabled, enabled);
  int_enabled = enabled;
}

static OSAL_SPINLOCK_DEF(spin, int_set);

void setUp(void) {
  int_enabled = true;
}

void tearDown(void) {
}

void test_task_lock_masks_the_interrupt_for_its_region(void) {
  osal_spin_lock(&spin, false);
  TEST_ASSERT_FALSE(int_enabled);
  osal_spin_unlock(&spin, false);
  TEST_ASSERT_TRUE(int_enabled);
}

void test_isr_lock_never_touches_the_interrupt(void) {
  int_enabled = false; // in the ISR
  osal_spin_lock(&spin, true);
  osal_spin_unlock(&spin, true);
  TEST_ASSERT_FALSE(int_enabled);
}
