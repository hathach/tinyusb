/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// MAX3421 hcd_init(): mutex lifecycle across failures, retries and deinit/reinit; reset hold and OSCOK wait timing.

#include "unity.h"
#include "test_watchdog.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"
#include "host/hcd.h"

TU_VERIFY_STATIC(OSAL_MUTEX_REQUIRED, "the mutex lifecycle needs real mutexes");

static unsigned mutex_creates;
static unsigned mutex_deletes;
static osal_mutex_def_t* fail_mdef; // creation of this mutex fails

static osal_mutex_t test_mutex_create(osal_mutex_def_t* mdef) {
  if (mdef == fail_mdef) {
    return NULL;
  }
  mutex_creates++;
  return (osal_mutex_create)(mdef);
}

static bool test_mutex_delete(osal_mutex_t mutex_hdl) {
  mutex_deletes++;
  return (osal_mutex_delete)(mutex_hdl);
}

#define osal_mutex_create(_mdef) test_mutex_create(_mdef)
#define osal_mutex_delete(_hdl)  test_mutex_delete(_hdl)

// Compile the driver itself so its static mutexes are visible
#include "../../../../../src/portable/analog/max3421/hcd_max3421.c"

#undef osal_mutex_create
#undef osal_mutex_delete

//--------------------------------------------------------------------+
// Fake chip: answers REVISION and USBIRQ reads, records CHIPRES, counts frames
//--------------------------------------------------------------------+
#define OSCOK_NEVER UINT32_MAX

static uint8_t  chip_revision;
static uint32_t oscok_delay_us; // OSCOKIRQ sets this long after CHIPRES release
static unsigned spi_frames;
static uint32_t now_us;         // real time: each clock read takes 100 us
static uint32_t tick_ms;        // the ms clock advances in steps of this, as with an RTOS tick
static uint32_t reset_start_us;
static uint32_t reset_end_us;
static uint32_t release_delay_us; // e.g. preemption between the reset hold and its release
static bool     handler_at_next_tick; // run a task-context handler pending from before init, as on ESP32
static unsigned handler_frames;

void tuh_max3421_spi_cs_api(uint8_t rhport, bool active) {
  (void) rhport;
  (void) active;
}

static bool oscok_set(void) {
  return oscok_delay_us != OSCOK_NEVER && now_us - reset_end_us >= oscok_delay_us;
}

bool tuh_max3421_spi_xfer_api(uint8_t rhport, uint8_t const* tx_buf, uint8_t* rx_buf, size_t xfer_bytes) {
  (void) rhport;
  spi_frames++;
  if (tx_buf[0] == (USBCTL_ADDR | CMDBYTE_WRITE)) {
    if (tx_buf[1] & USBCTL_CHIPRES) {
      reset_start_us = now_us;
    } else if (tx_buf[1] == 0) {
      now_us += release_delay_us;
      reset_end_us = now_us;
    }
  }
  if (rx_buf != NULL && xfer_bytes == 2 && !(tx_buf[0] & CMDBYTE_WRITE)) {
    const uint8_t reg = (uint8_t) (tx_buf[0] & ~CMDBYTE_WRITE);
    rx_buf[0] = 0;
    rx_buf[1] = (reg == REVISION_ADDR) ? chip_revision : (reg == USBIRQ_ADDR && oscok_set()) ? USBIRQ_OSCOK_IRQ : 0;
  }
  return true;
}

void tuh_max3421_int_api(uint8_t rhport, bool enabled) {
  (void) rhport;
  (void) enabled;
}

uint32_t tusb_time_millis_api(void) {
  if (handler_at_next_tick) {
    handler_at_next_tick = false;
    const unsigned frames = spi_frames;
    hcd_int_handler(0, false);
    handler_frames = spi_frames - frames;
  }
  now_us += 100;
  return now_us / 1000 / tick_ms * tick_ms;
}

void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("a mutex was taken while held");
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  _spi_mutex = NULL;
  _handler_mutex = NULL;
  mutex_creates = mutex_deletes = 0;
  fail_mdef = NULL;
  chip_revision = 0x13;
  oscok_delay_us = 0;
  spi_frames = 0;
  now_us = 0;
  tick_ms = 1;
  reset_start_us = reset_end_us = 0;
  release_delay_us = 0;
  handler_at_next_tick = false;
}

void tearDown(void) {
  test_watchdog_disarm();
}

static const tusb_rhport_init_t rh_init = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO};

// Both mutexes exist, the SPI one is unheld and kept at its static storage, and nothing was deleted
static void assert_mutexes_kept(void) {
  TEST_ASSERT_EQUAL_PTR(&_spi_mutexdef, _spi_mutex);
  TEST_ASSERT_EQUAL_PTR(&_handler_mutexdef, _handler_mutex);
  TEST_ASSERT_EQUAL_UINT16(1, _spi_mutexdef.count);
  TEST_ASSERT_EQUAL_UINT(2, mutex_creates);
  TEST_ASSERT_EQUAL_UINT(0, mutex_deletes);
}

// After the controller went down: the mutexes stay, the register API still reaches the chip, and the next init
// succeeds without creating them again
static void assert_down_then_reinit(void) {
  TEST_ASSERT_FALSE(_hcd_data.inited);
  assert_mutexes_kept();
  const unsigned frames = spi_frames;
  TEST_ASSERT_TRUE(tuh_max3421_reg_write(0, IOPINS1_ADDR, 0x01, false));
  TEST_ASSERT_EQUAL_UINT(frames + 1, spi_frames);

  chip_revision = 0x13;
  oscok_delay_us = 0;
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
  TEST_ASSERT_TRUE(_hcd_data.inited);
  assert_mutexes_kept();
}

void test_failed_revision_keeps_the_mutexes(void) {
  chip_revision = 0;
  TEST_ASSERT_FALSE(hcd_init(0, &rh_init));
  assert_down_then_reinit();
}

void test_oscok_timeout_keeps_the_mutexes(void) {
  oscok_delay_us = OSCOK_NEVER;
  TEST_ASSERT_FALSE(hcd_init(0, &rh_init));
  assert_down_then_reinit();
}

void test_deinit_keeps_the_mutexes(void) {
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
  TEST_ASSERT_TRUE(hcd_deinit(0));
  assert_down_then_reinit();
}

void test_failed_spi_mutex_creation_is_retried_by_the_next_init(void) {
  fail_mdef = &_spi_mutexdef;
  TEST_ASSERT_FALSE(hcd_init(0, &rh_init));
  TEST_ASSERT_NULL(_spi_mutex);

  fail_mdef = NULL;
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
  assert_mutexes_kept(); // the handler mutex was not created again
}

void test_handler_pending_before_init_stays_off_the_chip_until_init_ends(void) {
  handler_at_next_tick = true; // first tick is the CHIPRES hold
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
  TEST_ASSERT_FALSE(handler_at_next_tick);
  TEST_ASSERT_EQUAL_UINT(0, handler_frames);

  const unsigned frames = spi_frames;
  hcd_int_handler(0, false);
  TEST_ASSERT_GREATER_THAN_UINT(frames, spi_frames);
}

// ESP-IDF's default 100 Hz tick, with the clock stepping just after init first reads it
void test_coarse_clock_keeps_the_reset_hold_and_finds_oscok(void) {
  tick_ms = 10;
  now_us = 9800;
  oscok_delay_us = 3000;
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(1000, reset_end_us - reset_start_us);
}

void test_coarse_clock_keeps_the_oscok_timeout(void) {
  tick_ms = 10;
  now_us = 9800;
  oscok_delay_us = OSCOK_NEVER;
  release_delay_us = 900;
  TEST_ASSERT_FALSE(hcd_init(0, &rh_init));
  TEST_ASSERT_GREATER_OR_EQUAL_UINT32(TIME_OSCOK_TIMEOUT_MS * 1000, now_us - reset_end_us);
}
