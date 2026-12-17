/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "mock_dwc2_test.h"

// The driver as built for a multi-core MCU: its spinlock calls land in the model below
#include "../../../../../src/portable/synopsys/dwc2/hcd_dwc2.c"

enum { EP_HUB = 0, EP_OUT = 1 };

typedef struct {
  bool     allocated[DWC2_CHANNEL_COUNT_MAX];
  uint32_t haintmsk;
  uint32_t gintmsk;
} shared_t;

static uint8_t  payload[64];
static unsigned lock_depth;
static shared_t shared; // as the last lock holder left it
static void (*on_lock)(void); // the other core gets the lock first

static shared_t shared_now(void) {
  shared_t now;
  memset(&now, 0, sizeof(now));
  for (unsigned i = 0; i < DWC2_CHANNEL_COUNT_MAX; i++) {
    now.allocated[i] = _hcd_data.xfer[i].allocated;
  }
  now.haintmsk = test_regs.haintmsk;
  now.gintmsk  = test_regs.gintmsk;
  return now;
}

static void assert_shared_changed_only_locked(void) {
  const shared_t now = shared_now();
  TEST_ASSERT_EQUAL(0, lock_depth);
  TEST_ASSERT_EQUAL_MEMORY(&shared, &now, sizeof(now));
}

void usbh_spin_lock(bool in_isr) {
  (void) in_isr;
  if (lock_depth == 0) {
    assert_shared_changed_only_locked();
    void (*other)(void) = on_lock;
    on_lock = NULL;
    if (other != NULL) {
      other();
    }
  }
  lock_depth++;
}

void usbh_spin_unlock(bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_GREATER_THAN(0, lock_depth);
  if (--lock_depth == 0) {
    shared = shared_now();
  }
}

static unsigned events;
static void event_unlocked(hcd_event_t const* event, bool in_isr, int num_calls) {
  (void) event; (void) in_isr; (void) num_calls;
  TEST_ASSERT_EQUAL(0, lock_depth); // usbh is never called with the lock held
  events++;
}

static void sof_isr(void) {
  test_regs.gintsts = GINTSTS_SOF;
  hcd_int_handler(0, true);
}

static void channel_isr(uint8_t ch, uint32_t hcint) {
  test_regs.channel[ch].hcchar &= ~HCCHAR_CHENA;
  test_regs.channel[ch].hcint = hcint;
  test_regs.haint             = TU_BIT(ch);
  test_regs.gintsts           = GINTSTS_HCINT;
  hcd_int_handler(0, true);
  test_regs.haint = 0;
}

void setUp(void) {
  memset(&test_regs, 0, sizeof(test_regs));
  memset(&_hcd_data, 0, sizeof(_hcd_data));
  dwc2_ghwcfg2_t hw = {.value = 0};
  hw.num_host_ch    = 7;
  hw.arch           = GHWCFG2_ARCH_INTERNAL_DMA;
  test_regs.ghwcfg2 = hw.value;
  dwc2_hprt_t hprt  = {.value = 0};
  hprt.speed        = HPRT_SPEED_FULL;
  test_regs.hprt    = hprt.value;
  test_regs.gahbcfg = GAHBCFG_GINT;
  test_regs.gintmsk = GINTSTS_HCINT | GINTMSK_SOFM;

  hcd_endpoint_t* hub     = &_hcd_data.edpt[EP_HUB];
  hub->hcchar_bm.ep_type  = HCCHAR_EPTYPE_INTERRUPT;
  hub->hcchar_bm.ep_dir   = TUSB_DIR_IN;
  hub->hcchar_bm.ep_size  = 1;
  hub->hcchar_bm.ep_num   = 1;
  hub->hcchar_bm.dev_addr = 5;
  hub->hcchar_bm.enable   = 1;
  hub->uframe_interval    = 96;
  hub->uframe_countdown   = 8; // due at the next SOF
  hub->xfer_pending       = 1;
  hub->buffer             = payload;
  hub->buflen             = 1;

  hcd_endpoint_t* out     = &_hcd_data.edpt[EP_OUT];
  out->hcchar_bm.ep_type  = HCCHAR_EPTYPE_BULK;
  out->hcchar_bm.ep_dir   = TUSB_DIR_OUT;
  out->hcchar_bm.ep_size  = 64;
  out->hcchar_bm.ep_num   = 1;
  out->hcchar_bm.dev_addr = 2;
  out->hcchar_bm.enable   = 1;

  lock_depth = events = 0;
  on_lock    = NULL;
  shared     = shared_now();
  hcd_event_handler_StubWithCallback(event_unlocked);
  hcd_dcache_clean_IgnoreAndReturn(true);
}

void tearDown(void) {
}

// An SOF ISR already running on the other core starts the hub's status poll while a task submits a bulk OUT: both
// transfers get a channel and its interrupt, and every change of the shared state is made with the lock held (#4605)
void test_task_submit_during_the_sof_isr_of_the_other_core_takes_its_own_channel(void) {
  on_lock = sof_isr;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 2, 0x01, payload, 31));
  TEST_ASSERT_NULL(on_lock);
  assert_shared_changed_only_locked();

  TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated && _hcd_data.xfer[1].allocated);
  TEST_ASSERT_EQUAL(EP_HUB, _hcd_data.xfer[0].ep_id);
  TEST_ASSERT_EQUAL(EP_OUT, _hcd_data.xfer[1].ep_id);
  TEST_ASSERT_EQUAL_HEX32(0x3, test_regs.haintmsk);

  channel_isr(0, HCINT_HALTED | HCINT_NAK); // the hub has no change: polled again in its next interval
  assert_shared_changed_only_locked();
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_BITS_HIGH(GINTMSK_SOFM, test_regs.gintmsk);

  dwc2_channel_tsize_t hctsiz = {.value = test_regs.channel[1].hctsiz};
  hctsiz.packet_count         = 0;
  test_regs.channel[1].hctsiz = hctsiz.value;
  channel_isr(1, HCINT_HALTED | HCINT_XFER_COMPLETE | HCINT_ACK);
  assert_shared_changed_only_locked();
  TEST_ASSERT_EQUAL(1, events);
  TEST_ASSERT_FALSE(_hcd_data.xfer[1].allocated);
  TEST_ASSERT_EQUAL_HEX32(0, test_regs.haintmsk);
}

// SOF is turned off in the same locked region that found nothing waiting for it
void test_sof_is_turned_off_with_the_lock_held(void) {
  _hcd_data.edpt[EP_HUB].xfer_pending = 0;
  sof_isr();
  TEST_ASSERT_BITS_LOW(GINTMSK_SOFM, test_regs.gintmsk);
  assert_shared_changed_only_locked();
}
