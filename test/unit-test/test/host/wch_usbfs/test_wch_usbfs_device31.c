/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// The default endpoint table for 31 devices would be 128 entries, over the driver's 127: it must still compile.

#include "unity.h"

// the driver and its stubs; its tests, for one device, are not run here
#include "test_hcd_wch_usbfs.c"

// declared for Ceedling's runner generator, which reads this file only
void setUp(void);
void tearDown(void);

void test_default_table_is_capped(void) {
  TEST_ASSERT_EQUAL(31, CFG_TUH_DEVICE_MAX);
  TEST_ASSERT_EQUAL(127, TU_ARRAY_SIZE(_hcd.ep));
}
