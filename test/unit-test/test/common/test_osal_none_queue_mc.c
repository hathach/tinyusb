/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// osal_none's queue on a multi-core MCU (TUP_MCU_MULTIPLE_CORE=1, project.yml): OSAL_MUTEX_REQUIRED, so the
// reader masks the interrupt as the writers do. The single-core tests run again here; Ceedling's runner only
// collects functions defined in this file (setUp/tearDown included), hence the wrappers.

#define setUp    single_core_setUp
#define tearDown single_core_tearDown
#include "test_osal_none_queue.c"
#undef setUp
#undef tearDown

TU_VERIFY_STATIC(OSAL_MUTEX_REQUIRED, "this test covers osal_none's multi-core queue");

void setUp(void) {
  single_core_setUp();
}

void tearDown(void) {
  single_core_tearDown();
}

void test_mc_queue_definition_matches_the_type(void) {
  test_queue_definition_matches_the_type();
}

void test_mc_queue_full_and_empty_at_every_phase(void) {
  test_queue_full_and_empty_at_every_phase();
}

void test_mc_queue_matches_model_over_random_operations(void) {
  test_queue_matches_model_over_random_operations();
}

void test_mc_queue_keeps_function_and_data_pointers(void) {
  test_queue_keeps_function_and_data_pointers();
}

void test_mc_queue_carries_a_wrapped_packed_type(void) {
  test_queue_carries_a_wrapped_packed_type();
}

// The ISR side masks nothing: the reader's interrupt mask is a task-side lock
void test_mc_queue_receive_in_isr_takes_no_mask(void) {
  osal_queue_t q = osal_queue_create(&ev_q3);
  event_item_t in = {0}, out = {0};
  TEST_ASSERT_TRUE(osal_queue_send(q, &in, true));

  unsigned const before = int_calls;
  TEST_ASSERT_TRUE(osal_queue_receive(q, &out, 0, true));
  TEST_ASSERT_FALSE(osal_queue_receive(q, &out, 0, true));
  TEST_ASSERT_EQUAL_UINT(before, int_calls);

  TEST_ASSERT_TRUE(osal_queue_send(q, &in, true));
  TEST_ASSERT_TRUE(osal_queue_receive(q, &out, 0, false));
  TEST_ASSERT_EQUAL_UINT(before + 2, int_calls);
}

// A mutex cannot be taken in an ISR: refused without waiting on the holder
void test_mc_mutex_in_isr_is_refused(void) {
  osal_mutex_def_t def;
  osal_mutex_t m = osal_mutex_create(&def);

  TEST_ASSERT_TRUE(osal_mutex_lock(m, OSAL_TIMEOUT_WAIT_FOREVER, false));
  TEST_ASSERT_FALSE(osal_mutex_lock(m, OSAL_TIMEOUT_WAIT_FOREVER, true)); // a wait here would never return
  TEST_ASSERT_FALSE(osal_mutex_unlock(m, true));
  TEST_ASSERT_EQUAL_UINT16(0, def.count); // still held
  TEST_ASSERT_TRUE(osal_mutex_unlock(m, false));
  TEST_ASSERT_EQUAL_UINT16(1, def.count);
}
