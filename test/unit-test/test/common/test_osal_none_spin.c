/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// osal_none's spinlock as the host and device drivers use it: a task-side lock masks the port interrupt once for its
// outermost region, an ISR-side lock (already in the masked interrupt) only counts.

#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"

TU_VERIFY_STATIC(CFG_TUSB_OS == OPT_OS_NONE, "this test covers osal_none");

static bool     int_enabled;
static unsigned int_calls;

static void int_set(bool enabled) {
  TEST_ASSERT_NOT_EQUAL(int_enabled, enabled);
  int_enabled = enabled;
  int_calls++;
}

static OSAL_SPINLOCK_DEF(spin, int_set);

void setUp(void) {
  int_enabled       = true;
  int_calls         = 0;
  spin.nested_count = 0;
}

void tearDown(void) {
}

void test_task_lock_masks_the_interrupt_for_its_outermost_region_only(void) {
  osal_spin_lock(&spin, false);
  TEST_ASSERT_FALSE(int_enabled);
  osal_spin_lock(&spin, false);
  osal_spin_unlock(&spin, false);
  TEST_ASSERT_FALSE(int_enabled);
  osal_spin_unlock(&spin, false);
  TEST_ASSERT_TRUE(int_enabled);
  TEST_ASSERT_EQUAL(2, int_calls);
}

void test_isr_lock_never_touches_the_interrupt(void) {
  osal_spin_lock(&spin, true);
  TEST_ASSERT_EQUAL(1, spin.nested_count);
  osal_spin_unlock(&spin, true);
  TEST_ASSERT_EQUAL(0, spin.nested_count);
  TEST_ASSERT_EQUAL(0, int_calls);
}

void test_unlock_without_lock_does_nothing(void) {
  osal_spin_unlock(&spin, false);
  TEST_ASSERT_EQUAL(0, spin.nested_count);
  TEST_ASSERT_EQUAL(0, int_calls);
}
