/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// A SuperSpeed DCD that sends single packets only: the bursts of alternate settings do not matter

#include "unity.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("vendor_device.c")

#include "mock_dcd.h"
#define SS_BURST_TEST_FIXTURE
#include "ss_burst_test.h"

#if !CFG_TUD_SPEED_SUPER || TUP_DCD_SS_BULK_BURST_PACKETS != 1
#error "test_ss_burst_one needs a SuperSpeed build without bursts"
#endif

void setUp(void) {
  ss_burst_test_init(TUSB_SPEED_SUPER);
}

void tearDown(void) {}

void test_alternates_may_have_different_bursts(void) {
  check_alts_with_different_bursts(1024, true);
  TEST_ASSERT_EQUAL(1, opened[0].burst);
}
