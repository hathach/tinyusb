/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// SOF frame_count of the ChipIdea high-speed device driver: frames at full speed, microframes at high speed

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "common/tusb_common.h"

// The driver checks the size of a queue head that holds a pointer, wider here than on the target. The test uses none.
#undef TU_VERIFY_STATIC
#define TU_VERIFY_STATIC(const_expr, _mess)

// Stands in for ci_hs_lpc18_43.h: registers in RAM, no interrupt controller
#define _CI_HS_LPC18_43_H_
#define CI_HS_REG(_port)       ((void) (_port), &test_regs)
#define CI_DCD_INT_ENABLE(_p)  ((void) (_p))
#define CI_DCD_INT_DISABLE(_p) ((void) (_p))

#include "portable/chipidea/ci_hs/ci_hs_type.h"
static ci_hs_regs_t test_regs;

#include "portable/chipidea/ci_hs/dcd_ci_hs.c"

static unsigned sof_events;
static uint32_t sof_frame;

void dcd_event_handler(const dcd_event_t *event, bool in_isr) {
  assert(in_isr);
  assert(event->event_id == DCD_EVENT_SOF);
  sof_events++;
  sof_frame = event->sof.frame_count;
}

// Only transfers use these; the test arms none
bool dcd_dcache_clean_invalidate(const void *addr, uint32_t data_size) {
  (void) addr;
  (void) data_size;
  assert(false);
  return false;
}

void tu_fifo_get_read_info(tu_fifo_t *f, tu_fifo_buffer_info_t *info) {
  (void) f;
  (void) info;
  assert(false);
}

void tu_fifo_get_write_info(tu_fifo_t *f, tu_fifo_buffer_info_t *info) {
  (void) f;
  (void) info;
  assert(false);
}

static void expect_sof(uint32_t pspd, uint32_t frindex, uint32_t frame_count) {
  test_regs.PORTSC1 = pspd << PORTSC1_PORT_SPEED_POS;
  test_regs.FRINDEX = frindex;
  test_regs.USBINTR = INTR_SOF;
  test_regs.USBSTS  = INTR_SOF;
  sof_events = 0;
  dcd_int_handler(0);
  assert(sof_events == 1);
  assert(sof_frame == frame_count);
}

int main(void) {
  // FRINDEX[13:3] is the frame number, [2:0] the microframe
  expect_sof(PORTSC1_PORT_SPEED_FULL, 5u << 3, 5);
  expect_sof(PORTSC1_PORT_SPEED_FULL, 6u << 3, 6);
  expect_sof(PORTSC1_PORT_SPEED_FULL, 2047u << 3, 2047);
  expect_sof(PORTSC1_PORT_SPEED_FULL, 0, 0);

  expect_sof(PORTSC1_PORT_SPEED_HIGH, (5u << 3) | 6, 46);
  expect_sof(PORTSC1_PORT_SPEED_HIGH, (5u << 3) | 7, 47);
  expect_sof(PORTSC1_PORT_SPEED_HIGH, 0x3FFF, 0x3FFF);

  puts("ci_hs SOF: pass");
  return 0;
}
