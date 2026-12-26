/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "unity.h"

#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "dcd_dwc2_test.h"
TEST_SOURCE_FILE("usbd.c")

// An interrupt that arrives just before the task masks the controller's
static void (*isr_before_mask)(void);
static void int_set(uint8_t rhport, tusb_role_t role, bool enabled) {
  void (*const isr)(void) = isr_before_mask;
  if (!enabled && isr != NULL) {
    isr_before_mask = NULL;
    isr();
  }
  dwc2_int_set(rhport, role, enabled);
}
#define dwc2_int_set int_set

// Compile the driver itself, with usbd.c's event queue and task behind it.
#include "../../../../../src/portable/synopsys/dwc2/dcd_dwc2.c"

static uint32_t now_ms;

uint32_t tusb_time_millis_api(void) {
  return now_ms++;
}

uint8_t const* tud_descriptor_device_cb(void) {
  return NULL;
}
uint8_t const* tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  return NULL;
}
uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) index;
  (void) langid;
  return NULL;
}

static unsigned umounts;
void tud_umount_cb(void) {
  umounts++;
}

// Events and calls of the session the rewind ends: all run before the core is initialized again
static unsigned old_calls;
static void old_call(void* param) {
  (void) param;
  old_calls++;
  TEST_ASSERT_EQUAL(0, core_inits);
}

void setUp(void) {
  const tusb_rhport_init_t init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
  TEST_ASSERT_TRUE(tusb_init(0, &init));
  old_calls = core_inits = umounts = 0;
}

void tearDown(void) {
  TEST_ASSERT_TRUE(tud_deinit(0));
}

// The rewind disconnects and masks the controller, and exactly one recovery brings it back and ends the session
static void rewind_and_recover(void) {
  dma_setup_error(0);
  TEST_ASSERT_BITS_LOW(GAHBCFG_GINT, test_regs.gahbcfg);
  TEST_ASSERT_BITS_HIGH(DCTL_SDIS, test_regs.dctl);
  while (tud_task_event_ready()) {
    tud_task();
  }
  TEST_ASSERT_EQUAL(1, core_inits);
  TEST_ASSERT_EQUAL(1, umounts);
  TEST_ASSERT_BITS_HIGH(GAHBCFG_GINT, test_regs.gahbcfg);
  TEST_ASSERT_BITS_LOW(DCTL_SDIS, test_regs.dctl);
  TEST_ASSERT_FALSE(_dcd_data.setup_dma_recovery_pending);
}

void test_setup_dma_recovery_runs_after_the_queued_events(void) {
  TEST_ASSERT_TRUE(usbd_defer_func(old_call, NULL, true));
  rewind_and_recover();
  TEST_ASSERT_EQUAL(1, old_calls);
}

void test_setup_dma_recovery_survives_a_full_event_queue(void) {
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    TEST_ASSERT_TRUE(usbd_defer_func(old_call, NULL, true));
  }
  rewind_and_recover();
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_QUEUE_SZ, old_calls);

  // and works again after that one
  core_inits = umounts = 0;
  rewind_and_recover();
}

// A class driver's call is dropped, with the session it belongs to: the recovery is never refused
void test_setup_dma_recovery_replaces_a_class_driver_call(void) {
  TEST_ASSERT_TRUE(usbd_defer_func_after_queue(old_call, NULL, false));
  rewind_and_recover();
  TEST_ASSERT_EQUAL(0, old_calls);

  // nor does one take the recovery's place
  core_inits = umounts = 0;
  dma_setup_error(0);
  TEST_ASSERT_FALSE(usbd_defer_func_after_queue(old_call, NULL, false));
  while (tud_task_event_ready()) {
    tud_task();
  }
  TEST_ASSERT_EQUAL(1, core_inits);
}

static void isr_fills_the_queue_and_rewinds(void) {
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    TEST_ASSERT_TRUE(usbd_defer_func(old_call, NULL, true));
  }
  dma_setup_error(0);
}

static void isr_rewinds(void) {
  dma_setup_error(0);
}

// The task found the queue empty and is about to take the held call when the interrupt sets the recovery: what the
// interrupt queued runs first, so that the unplug event of the recovery has room
void test_setup_dma_recovery_set_after_the_queue_was_found_empty(void) {
  static void (*const isrs[])(void) = {isr_rewinds, isr_fills_the_queue_and_rewinds};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(isrs); i++) {
    old_calls = core_inits = umounts = 0;
    TEST_ASSERT_TRUE(usbd_defer_func_after_queue(old_call, NULL, false)); // replaced by the recovery
    isr_before_mask = isrs[i];
    while (tud_task_event_ready()) {
      tud_task();
    }
    TEST_ASSERT_NULL(isr_before_mask);
    TEST_ASSERT_EQUAL(i * CFG_TUD_TASK_QUEUE_SZ, old_calls);
    TEST_ASSERT_EQUAL(1, core_inits);
    TEST_ASSERT_EQUAL(1, umounts);
    TEST_ASSERT_FALSE(_dcd_data.setup_dma_recovery_pending);
  }
}
