/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "test_watchdog.h"
#include "mock_dwc2_test.h"

// Compile the driver itself so these tests exercise its admission and retry paths.
#include "../../../../../src/portable/synopsys/dwc2/hcd_dwc2.c"

static uint8_t payload[512];
static void (*on_release)(void);
static unsigned fifo_writes;
static uint32_t gahbcfg_at_fifo_write;
static bool     fifo_write_unmasks; // models another core ending its own masked region meanwhile
static bool     fifo_write_takes_queue_entry; // the packet's last FIFO word takes the periodic queue's last entry

void tu_hwfifo_write(volatile void* fifo, const uint8_t* src, uint16_t len,
                     const tu_hwfifo_access_t* access_mode) {
  (void) fifo;
  (void) src;
  (void) access_mode;
  if (len > 0) {
    fifo_writes++;
  }
  gahbcfg_at_fifo_write = test_regs.gahbcfg;
  if (fifo_write_unmasks) {
    test_regs.gahbcfg |= GAHBCFG_GINT;
  }
  if (fifo_write_takes_queue_entry) {
    dwc2_hptxsts_t tx      = {.value = test_regs.hptxsts};
    tx.req_queue_available = 0;
    test_regs.hptxsts      = tx.value;
  }
}

// The driver spins on a full request queue, which nothing in the RAM register model drains: fail the running test
// instead of hanging the binary when a path reaches such a wait.
static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("driver spun on a register the RAM model never changes");
}

static int test_variant = -1;

// The ISR the release of the lock lets run, the first release only: on_release models it.
static unsigned isr_runs;

static void isr_at_release(void) {
  if (on_release != NULL) {
    TEST_ASSERT_BITS_HIGH_MESSAGE(GAHBCFG_GINT, test_regs.gahbcfg, "ISR delivered with GINT masked");
    void (*isr)(void) = on_release;
    on_release        = NULL;
    isr_runs++;
    isr();
  }
}

// The driver's lock contract: the usbh spinlock is never taken twice and always released.
static unsigned spin_depth;
static unsigned spin_locks, spin_isr_locks;
static void (*on_unlock)(void); // the other side, which may run once the lock is released

static void spin_lock(bool in_isr, int num_calls) {
  (void) num_calls;
  TEST_ASSERT_EQUAL(0, spin_depth);
  spin_depth = 1;
  spin_locks++;
  spin_isr_locks += in_isr ? 1u : 0u;
}

static void spin_unlock(bool in_isr, int num_calls) {
  (void) in_isr;
  (void) num_calls;
  TEST_ASSERT_EQUAL(1, spin_depth);
  spin_depth = 0;
  if (on_unlock != NULL) {
    on_unlock();
  }
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  memset(&test_regs, 0, sizeof(test_regs));
  memset(&_hcd_data, 0, sizeof(_hcd_data));
  _hcd_csplit_behind = _hcd_csplit_pass = _hcd_csplit_late_held = _hcd_split_kicked = false;
  _hcd_nonperiodic_uframe = 0;
  _hcd_port_resetting = false;
  on_release = NULL;
  on_unlock = isr_at_release;
  spin_depth = 0;
  spin_locks = spin_isr_locks = 0;
  usbh_spin_lock_StubWithCallback(spin_lock);
  usbh_spin_unlock_StubWithCallback(spin_unlock);
  _tuh_cfg.max_nak = HCD_XFER_NAK_DEFAULT;
  fifo_writes = 0;
  fifo_write_unmasks = false;
  fifo_write_takes_queue_entry = false;
  dwc2_ghwcfg2_t hw = {.value = 0};
  hw.num_host_ch = TU_ARRAY_SIZE(_hcd_data.xfer) - 1;
  test_regs.ghwcfg2 = hw.value;
  dwc2_hptxsts_t tx = {.value = 0};
  tx.req_queue_available = 8;
  tx.fifo_available = 236;
  test_regs.hptxsts = tx.value;
  test_regs.hfir = 7499; // high-speed microframe: the tail is FrRem below 937
  test_regs.hfnum = (3500u << 16) | 6u;
}

void tearDown(void) {
  test_watchdog_disarm();
  if (!Unity.CurrentTestFailed) {
    TEST_ASSERT_EQUAL_MESSAGE(0, spin_depth, "spinlock left held");
  }
  if (Unity.CurrentTestFailed && test_variant >= 0) {
    UnityPrint(" (variant ");
    UnityPrintNumberUnsigned((UNITY_UINT) test_variant);
    UnityPrint(")");
  }
  test_variant = -1;
}

// A looped variant starts as a test does, its mocks included, and a failure names it
static void variant_setup(unsigned variant) {
  mock_dwc2_test_Destroy();
  mock_dwc2_test_Init();
  setUp();
  test_variant = (int) variant;
}

static void set_dma(void) {
  dwc2_ghwcfg2_t hw = {.value = test_regs.ghwcfg2};
  hw.arch           = GHWCFG2_ARCH_INTERNAL_DMA;
  test_regs.ghwcfg2 = hw.value;
}

static void set_ptx_queue(uint8_t available) {
  dwc2_hptxsts_t tx = {.value = test_regs.hptxsts};
  tx.req_queue_available = available;
  test_regs.hptxsts = tx.value;
}

static void endpoint(uint8_t ch, bool in, uint16_t bytes, bool iso) {
  hcd_endpoint_t* ep = &_hcd_data.edpt[ch];
  ep->hcchar_bm.ep_type = iso ? HCCHAR_EPTYPE_ISOCHRONOUS : HCCHAR_EPTYPE_INTERRUPT;
  ep->hcchar_bm.ep_dir = in;
  ep->hcchar_bm.ep_size = iso ? 188 : 64;
  ep->hcchar_bm.dev_addr = 1;
  ep->hcchar_bm.ep_num = 1 + ch % 15;
  ep->hcsplt_bm.split_en = 1;
  ep->hcsplt_bm.hub_addr = 5;
  ep->hcsplt_bm.hub_port = 1;
  ep->uframe_interval = 8;
  ep->split_slot = 0;
  ep->buffer = payload;
  ep->buflen = bytes;
  _hcd_data.xfer[ch].allocated = true;
  _hcd_data.xfer[ch].ep_id = ch;
  test_regs.haintmsk |= TU_BIT(ch); // as channel_xfer_start() leaves a started channel
  test_regs.channel[ch].hcchar = ep->hcchar;
  test_regs.channel[ch].hcsplt = ep->hcsplt;
  dwc2_channel_tsize_t ts = {.value = 0};
  ts.packet_count = 1;
  ts.xfer_size = bytes;
  test_regs.channel[ch].hctsiz = ts.value;
}

static void enable(uint8_t ch) {
  const uint16_t target = (test_regs.hfnum + 1u) & HCD_FRAME_NUMBER_MASK;
  TEST_ASSERT_EQUAL(target, channel_enable(&test_regs, &test_regs.channel[ch], true, target & 7u, HCD_LOCK_ISR));
}

// After both SS complete, the second one's CS must wait for the first one's CS.
// Observe CHENA, rather than asserting the implementation's sequence numbers.
static void complete_pair(uint8_t first, uint8_t second) {
  for (uint8_t i = 0; i < 2; i++) {
    const uint8_t ch = i ? second : first;
    test_regs.channel[ch].hcchar &= ~HCCHAR_CHENA;
    test_regs.channel[ch].hcsplt |= HCSPLT_COMPLSPLT;
    test_regs.channel[ch].hcint = 0;
    _hcd_data.xfer[ch].csplit_next = 2;
    _hcd_data.xfer[ch].csplit_wait = 1;
  }
  test_regs.hfnum = (3500u << 16) | ((_hcd_data.xfer[first].split_uframe + 1u) & HCD_FRAME_NUMBER_MASK);
  TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, second, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[second].hcchar);
  TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, first, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[first].hcchar);
  TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, second, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[second].hcchar);

  // NYET retries must retain the original SS order.
  test_regs.hfnum = (3500u << 16) | ((_hcd_data.xfer[first].split_uframe + 2u) & HCD_FRAME_NUMBER_MASK);
  test_regs.channel[first].hcchar &= ~HCCHAR_CHENA;
  test_regs.channel[second].hcchar &= ~HCCHAR_CHENA;
  TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, second, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[second].hcchar);
  TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, first, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[first].hcchar);
}

void test_deferred_out_complete_split_follows_the_in_that_entered_first(void) {
  // Both channel orders, FIFO shortage and request-queue shortage, frame rollover.
  for (unsigned variant = 0; variant < 8; variant++) {
    variant_setup(variant);
    const uint8_t out = variant & 1u;
    const uint8_t in = 1u - out;
    endpoint(out, false, 64, false);
    endpoint(in, true, 64, false);
    if (variant & 4u) {
      test_regs.hfnum = (3500u << 16) | (HCD_FRAME_NUMBER_MASK - 1u);
    }
    dwc2_hptxsts_t tx = {.value = test_regs.hptxsts};
    tx.fifo_available = (variant & 2u) ? 236 : 12;
    test_regs.hptxsts = tx.value;
    set_ptx_queue((variant & 2u) ? 0 : 3);
    enable(out);
    TEST_ASSERT_TRUE(channel_txfifo_write(&test_regs, out, true));
    TEST_ASSERT_EQUAL(0, fifo_writes);
    set_ptx_queue(3);
    enable(in);
    tx.value = test_regs.hptxsts;
    tx.fifo_available = 236;
    test_regs.hptxsts = tx.value;
    TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, out, true));
    TEST_ASSERT_EQUAL(1, fifo_writes);
    complete_pair(in, out);
  }
}

void test_immediate_out_zlp_and_dma_keep_their_order(void) {
  const uint16_t lengths[] = {64, 7, 0, 64};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(lengths); i++) {
    variant_setup(i);
    const bool dma = i == 3;
    if (dma) {
      set_dma();
    }
    endpoint(0, false, lengths[i], false);
    endpoint(1, true, 64, false);
    enable(0);
    if (lengths[i] && !dma) {
      TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, 0, true));
    }
    enable(1);
    if (lengths[i] && !dma) {
      TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, 0, true));
      TEST_ASSERT_EQUAL(1, fifo_writes);
    }
    complete_pair(0, 1);
  }
}

void test_unissued_channels_at_frame_zero_do_not_take_order_numbers(void) {
  test_regs.hfnum = (3500u << 16) | HCD_FRAME_NUMBER_MASK;
  for (uint8_t ch = 0; ch < TU_ARRAY_SIZE(_hcd_data.xfer); ch++) {
    endpoint(ch, true, 8, false);
    _hcd_data.edpt[ch].split_slot = 1;
  }
  for (uint8_t ch = 0; ch < TU_ARRAY_SIZE(_hcd_data.xfer); ch++) {
    enable(ch);
    TEST_ASSERT_EQUAL(ch, _hcd_data.xfer[ch].split_seq);
  }
}

void test_iso_out_reserves_tt_while_its_first_fifo_write_waits(void) {
  endpoint(0, false, 400, true);
  endpoint(1, true, 64, false);
  dwc2_hptxsts_t tx = {.value = test_regs.hptxsts};
  tx.fifo_available = 0;
  test_regs.hptxsts = tx.value;
  enable(0);
  TEST_ASSERT_TRUE(channel_txfifo_write(&test_regs, 0, true));
  TEST_ASSERT_EQUAL(HCD_PERIODIC_FRAME_NOT_STARTED,
                    channel_enable(&test_regs, &test_regs.channel[1], true, 7, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[1].hcchar);
  TEST_ASSERT_EQUAL(0, fifo_writes);
  tx.fifo_available = 236;
  test_regs.hptxsts = tx.value;
  TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, 0, true));
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].iso_open);
}

void test_iso_out_end_starts_the_interrupt_split_held_behind_it(void) {
  endpoint(0, false, 400, true);
  endpoint(1, true, 64, false);
  _hcd_data.xfer[1].allocated = false; // its transfer has no channel yet
  enable(0);
  TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, 0, true));
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].iso_open);

  // Due in the microframe of the BEGIN, after it: held for the END
  TEST_ASSERT_TRUE(edpt_xfer_kickoff(&test_regs, 1, HCD_LOCK_TASK));
  TEST_ASSERT_TRUE(_hcd_data.edpt[1].split_held);
  TEST_ASSERT_TRUE(_hcd_data.edpt[1].xfer_pending);
  TEST_ASSERT_FALSE(_hcd_data.xfer[1].allocated);

  // Queueing the END closes the packet and starts the held transfer at once
  split_iso_out_close(&test_regs, 0, HCD_LOCK_ISR);
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].iso_open);
  TEST_ASSERT_TRUE(_hcd_split_kicked);
  TEST_ASSERT_FALSE(_hcd_data.edpt[1].xfer_pending);
  TEST_ASSERT_FALSE(_hcd_data.edpt[1].split_held);
  TEST_ASSERT_TRUE(_hcd_data.xfer[1].allocated);
  TEST_ASSERT_EQUAL(1, _hcd_data.xfer[1].ep_id);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[1].hcchar);
}

void test_fifo_empty_end_closes_in_the_isr_region_and_leaves_a_held_in_split_to_sof(void) {
  // The END piece of an isochronous OUT, written by the FIFO-empty interrupt, takes the periodic queue's last entry,
  // so the IN held behind the packet cannot start: the handler, in an ISR or polled, takes the lock once across it all
  for (unsigned in_isr = 0; in_isr < 2; in_isr++) {
    variant_setup(in_isr);
    endpoint(0, false, 300, true);
    endpoint(1, true, 64, false);
    _hcd_data.xfer[1].allocated = false; // its transfer has no channel yet
    enable(0);
    TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, 0, true)); // the BEGIN
    TEST_ASSERT_TRUE(edpt_xfer_kickoff(&test_regs, 1, HCD_LOCK_TASK));
    TEST_ASSERT_TRUE(_hcd_data.edpt[1].split_held);

    _hcd_data.xfer[0].xferred_bytes = HCD_SPLIT_ISO_PAYLOAD; // its start-split went: the END piece is next
    fifo_write_takes_queue_entry    = true;
    test_regs.gintmsk               = GINTSTS_PTX_FIFO_EMPTY;
    test_regs.gintsts               = GINTSTS_PTX_FIFO_EMPTY;
    fifo_writes                     = 0;
    spin_locks = spin_isr_locks = 0;
    hcd_int_handler(0, in_isr != 0);

    TEST_ASSERT_EQUAL(1, fifo_writes);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].iso_open);
    TEST_ASSERT_TRUE(_hcd_data.edpt[1].xfer_pending);
    TEST_ASSERT_TRUE(_hcd_data.edpt[1].split_held);
    TEST_ASSERT_FALSE(_hcd_data.xfer[1].allocated);
    TEST_ASSERT_BITS_HIGH(GINTSTS_SOF, test_regs.gintmsk);
    TEST_ASSERT_BITS_LOW(GINTSTS_PTX_FIFO_EMPTY, test_regs.gintmsk);
    TEST_ASSERT_EQUAL(1, spin_locks);
    TEST_ASSERT_EQUAL(in_isr, spin_isr_locks);
  }
}

void test_iso_out_end_leaves_a_held_slave_in_split_to_sof_while_the_queue_is_full(void) {
  endpoint(0, false, 400, true);
  endpoint(1, true, 64, false);
  _hcd_data.xfer[1].allocated = false; // its transfer has no channel yet
  enable(0);
  TEST_ASSERT_FALSE(channel_txfifo_write(&test_regs, 0, true));
  TEST_ASSERT_TRUE(edpt_xfer_kickoff(&test_regs, 1, HCD_LOCK_TASK));
  TEST_ASSERT_TRUE(_hcd_data.edpt[1].split_held);
  test_regs.gintmsk = 0;

  // The END filled the periodic queue: waiting for room in the ISR could need the RxFIFO service behind it
  set_ptx_queue(0);
  split_iso_out_close(&test_regs, 0, HCD_LOCK_ISR);
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].iso_open);
  TEST_ASSERT_FALSE(_hcd_split_kicked);
  TEST_ASSERT_TRUE(_hcd_data.edpt[1].xfer_pending);
  TEST_ASSERT_TRUE(_hcd_data.edpt[1].split_held);
  TEST_ASSERT_EQUAL(0, _hcd_data.edpt[1].uframe_countdown);
  TEST_ASSERT_BITS_HIGH(GINTSTS_SOF, test_regs.gintmsk);
  for (uint8_t ch = 1; ch < TU_ARRAY_SIZE(_hcd_data.xfer); ch++) {
    TEST_ASSERT_FALSE(_hcd_data.xfer[ch].allocated);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[ch].hcchar);
  }
}

static void pending_csplit(uint8_t ch, bool in, uint16_t ss_frame, uint8_t next) {
  endpoint(ch, in, 64, false);
  test_regs.channel[ch].hcsplt |= HCSPLT_COMPLSPLT;
  _hcd_data.xfer[ch].split_uframe = ss_frame & HCD_FRAME_NUMBER_MASK;
  _hcd_data.xfer[ch].csplit_next = next;
  _hcd_data.xfer[ch].csplit_wait = 1;
  _hcd_data.xfer[ch].split_issued = 1;
  _hcd_data.xfer[ch].result = XFER_RESULT_INVALID;
}

void test_pending_receive_or_channel_work_precedes_future_complete_split(void) {
  const uint32_t causes[] = {GINTSTS_RXFLVL, GINTSTS_HCINT, GINTSTS_RXFLVL | GINTSTS_HCINT};
  for (unsigned variant = 0; variant < 12; variant++) {
    variant_setup(variant);
    const uint8_t a = variant & 1u;
    const uint8_t b = 1u - a;
    const uint16_t now = (variant & 2u) ? 0 : 10;
    pending_csplit(a, false, (uint16_t) (now - 1u), 2);
    pending_csplit(b, true, (uint16_t) (now - 3u), 3);
    _hcd_data.edpt[b].hcsplt_bm.hub_port = 4; // Different TT, shared periodic queue.
    _hcd_data.edpt[a].tt_multi = _hcd_data.edpt[b].tt_multi = 1;
    test_regs.channel[b].hcsplt = _hcd_data.edpt[b].hcsplt | HCSPLT_COMPLSPLT;
    test_regs.hfnum = (3500u << 16) | now;
    test_regs.gintmsk = GINTSTS_SOF | GINTSTS_RXFLVL | GINTSTS_HCINT;
    test_regs.gintsts = causes[variant / 4];

    // A is for the next microframe; B's genuine NYET halt still needs service.
    _hcd_data.xfer[b].csplit_wait = 0;
    _hcd_data.xfer[b].halted_nyet = 1;
    test_regs.channel[b].hcintmsk = HCINT_HALTED;
    TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, a, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[a].hcchar);

    if (causes[variant / 4] & GINTSTS_HCINT) {
      // B's halt goes through the channel interrupt pass, which admits the deferred A at its end.
      test_regs.channel[b].hcint = HCINT_HALTED;
      test_regs.haint = 1u << b;
      test_regs.gintsts = GINTSTS_HCINT;
      hcd_int_handler(0, true);
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[b].hcchar);
      TEST_ASSERT_FALSE(_hcd_data.xfer[b].halted_nyet);
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[a].hcchar);
      continue;
    }

    // RX exposed ChHltd: exercise the real slave halt/retry handler.
    TEST_ASSERT_FALSE(handle_channel_in_slave(&test_regs, b, HCINT_HALTED, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[b].hcchar);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[a].hcchar);
    TEST_ASSERT_FALSE(_hcd_data.xfer[b].halted_nyet);

    // With the receive status drained, the IRQ tail admits the deferred A.
    test_regs.gintsts = 0;
    hcd_int_handler(0, true);
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[a].hcchar);
  }
}

void test_rx_without_channel_interrupt_releases_future_split_in_irq_tail(void) {
  pending_csplit(0, false, 9, 2);
  pending_csplit(1, true, 7, 3);
  _hcd_data.xfer[1].csplit_wait = 0;
  _hcd_data.edpt[1].hcsplt_bm.hub_port = 4;
  _hcd_data.edpt[0].tt_multi = _hcd_data.edpt[1].tt_multi = 1;
  test_regs.channel[1].hcsplt = _hcd_data.edpt[1].hcsplt | HCSPLT_COMPLSPLT;
  test_regs.hfnum = (3500u << 16) | 10;
  test_regs.gintmsk = GINTSTS_SOF | GINTSTS_RXFLVL;
  test_regs.gintsts = GINTSTS_RXFLVL;
  TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
  TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);

  // Model receive status drained without generating a channel interrupt.
  test_regs.gintsts = 0;
  hcd_int_handler(0, true);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].csplit_wait);
}

void test_unrelated_pending_work_does_not_delay_iso_in_continuation(void) {
  const uint32_t causes[] = {GINTSTS_RXFLVL, GINTSTS_HCINT, GINTSTS_RXFLVL | GINTSTS_HCINT};
  for (unsigned cause = 0; cause < TU_ARRAY_SIZE(causes); cause++) {
    for (unsigned other = 0; other < 10; other++) {
      variant_setup(cause * 10u + other);
      pending_csplit(0, true, 8, 3);
      _hcd_data.edpt[0].hcchar_bm.ep_type = HCCHAR_EPTYPE_ISOCHRONOUS;
      test_regs.channel[0].hcchar = _hcd_data.edpt[0].hcchar;
      pending_csplit(1, true, 8, 2);
      _hcd_data.xfer[1].csplit_wait = 0;
      switch (other) {
        case 0: _hcd_data.edpt[1].hcchar_bm.ep_type = HCCHAR_EPTYPE_CONTROL; break;
        case 1: _hcd_data.edpt[1].hcchar_bm.ep_type = HCCHAR_EPTYPE_BULK; break;
        case 2:
          _hcd_data.edpt[1].hcsplt_bm.split_en = 0;
          test_regs.channel[1].hcsplt = 0;
          break;
        case 3:
          _hcd_data.edpt[1].hcchar_bm.ep_type = HCCHAR_EPTYPE_ISOCHRONOUS;
          _hcd_data.edpt[1].hcchar_bm.ep_dir = TUSB_DIR_OUT;
          break;
        case 4: _hcd_data.xfer[1].allocated = false; break;
        case 5: _hcd_data.xfer[1].closing = 1; break;
        case 6: _hcd_data.xfer[1].aborting = 1; break;
        case 7:
          _hcd_data.xfer[1].split_uframe = 10;
          test_regs.channel[1].hcsplt &= ~HCSPLT_COMPLSPLT; // First CS still in the future.
          break;
        case 8: _hcd_data.xfer[1].csplit_next = 4; break; // Continuation still in the future.
        case 9: // Allocated, its start-split not yet enabled.
          _hcd_data.xfer[1].split_issued = 0;
          _hcd_data.xfer[1].split_uframe = 0;
          test_regs.channel[1].hcsplt &= ~HCSPLT_COMPLSPLT;
          break;
      }
      test_regs.channel[1].hcchar = _hcd_data.edpt[1].hcchar;
      test_regs.hfnum = (3500u << 16) | 10u;
      test_regs.gintmsk = GINTSTS_SOF | GINTSTS_RXFLVL | GINTSTS_HCINT;
      test_regs.gintsts = causes[cause];
      TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
      TEST_ASSERT_FALSE(_hcd_data.xfer[0].csplit_wait);
    }
  }
}

void test_pending_start_ack_or_iso_payload_preserves_current_split_priority(void) {
  for (unsigned variant = 0; variant < 8; variant++) {
    variant_setup(variant);
    const uint16_t now = (variant & 1u) ? 0 : 10;
    const bool start_ack = (variant & 2u) != 0;
    pending_csplit(0, false, (uint16_t) (now - 1u), 2);
    pending_csplit(1, true, (uint16_t) (now - (start_ack ? 2u : 3u)), 3);
    _hcd_data.edpt[1].hcchar_bm.ep_type = HCCHAR_EPTYPE_ISOCHRONOUS;
    _hcd_data.edpt[1].hcsplt_bm.hub_port = 4;
    _hcd_data.edpt[0].tt_multi = _hcd_data.edpt[1].tt_multi = 1;
    test_regs.channel[1].hcchar = _hcd_data.edpt[1].hcchar;
    test_regs.channel[1].hcsplt = _hcd_data.edpt[1].hcsplt | (start_ack ? 0 : HCSPLT_COMPLSPLT);
    _hcd_data.xfer[1].csplit_wait = 0;
    test_regs.hfnum = (3500u << 16) | now;
    test_regs.gintmsk = GINTSTS_SOF | GINTSTS_RXFLVL | GINTSTS_HCINT;
    test_regs.gintsts = (variant & 4u) ? GINTSTS_HCINT : GINTSTS_RXFLVL;
    TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);

    if (variant & 4u) {
      // B's ACK or payload goes through the channel interrupt pass, which admits the deferred A at its end.
      dwc2_channel_tsize_t ts = {.value = test_regs.channel[1].hctsiz};
      ts.pid = HCTSIZ_PID_MDATA;
      test_regs.channel[1].hctsiz = ts.value;
      _hcd_data.xfer[1].csplit_next = 3;
      test_regs.channel[1].hcint = start_ack ? HCINT_ACK : HCINT_XFER_COMPLETE;
      test_regs.haint = 2u;
      test_regs.gintsts = GINTSTS_HCINT;
      hcd_int_handler(0, true);
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[1].hcchar);
      TEST_ASSERT_BITS_HIGH(HCSPLT_COMPLSPLT, test_regs.channel[1].hcsplt);
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
      continue;
    }

    // The pending ACK/payload handler makes B's current CS eligible.
    test_regs.channel[1].hcsplt |= HCSPLT_COMPLSPLT;
    _hcd_data.xfer[1].csplit_next = start_ack ? 2 : 3;
    _hcd_data.xfer[1].csplit_wait = 1;
    TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 1, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[1].hcchar);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    test_regs.gintsts = 0;
    hcd_int_handler(0, true);
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  }
}

void test_pending_work_keeps_current_iso_and_masked_status_behavior(void) {
  for (unsigned variant = 0; variant < 8; variant++) {
    variant_setup(variant);
    if (variant & 1u) {
      set_dma();
    }
    const bool iso = (variant & 2u) != 0;
    const bool current = (variant & 4u) != 0;
    const uint16_t now = current ? 11u : 10u;
    pending_csplit(0, true, 9, 2);
    // Another periodic split, on another TT, has a complete-split due in the current microframe.
    pending_csplit(1, true, (uint16_t) (now - 3u), 3);
    _hcd_data.xfer[1].csplit_wait = 0;
    _hcd_data.edpt[1].hcsplt_bm.hub_port = 4;
    _hcd_data.edpt[0].tt_multi = _hcd_data.edpt[1].tt_multi = 1;
    test_regs.channel[1].hcsplt = _hcd_data.edpt[1].hcsplt | HCSPLT_COMPLSPLT;
    if (iso) {
      _hcd_data.edpt[0].hcchar_bm.ep_type = HCCHAR_EPTYPE_ISOCHRONOUS;
      test_regs.channel[0].hcchar = _hcd_data.edpt[0].hcchar;
    }
    test_regs.hfnum = (3500u << 16) | now;
    test_regs.gintsts = GINTSTS_RXFLVL | GINTSTS_HCINT;
    test_regs.gintmsk = GINTSTS_SOF | (current ? test_regs.gintsts : 0);
    TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    if (iso) {
      // The new guard does not allow an ISO IN continuation to skip its window.
      test_regs.channel[0].hcchar &= ~HCCHAR_CHENA;
      test_regs.hfnum = (3500u << 16) | 13u;
      TEST_ASSERT_FALSE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
      TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    }
  }
}

void test_late_complete_split_in_the_microframe_tail_goes_in_the_next(void) {
  for (unsigned tail = 0; tail < 2; tail++) {
    variant_setup(tail);
    pending_csplit(0, true, 8, 2);
    test_regs.hfnum = ((tail ? 900u : 1000u) << 16) | 10u; // its first complete-split is due now
    TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_EQUAL(tail ? 4 : 3, _hcd_data.xfer[0].csplit_next);
    TEST_ASSERT_EQUAL(tail ? HCCHAR_ODDFRM : 0, test_regs.channel[0].hcchar & HCCHAR_ODDFRM);
  }
}

void test_slave_complete_split_never_spins_on_a_full_periodic_queue(void) {
  // The enable of an IN or a zero-data OUT complete-split queues it. An IN at the head of a full queue waits for
  // RxFIFO space, which the RxFIFO service after SOF in the ISR frees.
  for (unsigned in = 0; in < 2; in++) {
    variant_setup(in);
    pending_csplit(0, in != 0, 8, 2);
    _hcd_data.xfer[0].csplit_wait = 0;
    test_regs.hfnum = (3500u << 16) | 10u; // its first complete-split is due now
    set_ptx_queue(0);
    TEST_ASSERT_TRUE(channel_csplit_arm(&test_regs, 0, HCD_LOCK_ISR));
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_TRUE(_hcd_data.xfer[0].csplit_wait);
    TEST_ASSERT_BITS_HIGH(GINTMSK_SOFM, test_regs.gintmsk);

    // the ISR tail retries it once the queue has a free entry
    set_ptx_queue(1);
    test_regs.gintsts = 0;
    hcd_int_handler(0, true);
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].csplit_wait);
    TEST_ASSERT_EQUAL(3, _hcd_data.xfer[0].csplit_next);
  }
}

void test_iso_out_piece_for_a_microframe_the_core_no_longer_serves_fails_the_packet(void) {
  // the MID of a packet started in microframe 9 is for 10
  const struct {
    uint16_t frrem;
    uint16_t uframe;
    bool     bulk;
    bool     late;
  } cases[] = {
    {3500, 10, false, false}, // in time
    {900,  10, false, true},  // in the tail of its microframe
    {3500, 10, true,  true},  // behind a bulk transfer
    {3500, 9,  true,  false}, // a microframe ahead
    {3500, 11, false, true},  // its microframe passed
  };
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    variant_setup(i);
    endpoint(0, false, 400, true);
    _hcd_data.xfer[0].split_uframe = 9;
    _hcd_data.xfer[0].iso_open = 1;
    if (cases[i].bulk) {
      endpoint(1, true, 64, false);
      _hcd_data.edpt[1].hcchar_bm.ep_type = HCCHAR_EPTYPE_BULK;
    }
    test_regs.hfnum = ((uint32_t) cases[i].frrem << 16) | cases[i].uframe;
    TEST_ASSERT_EQUAL(!cases[i].late, channel_iso_out_next(&test_regs, 0, HCD_LOCK_ISR));
    if (cases[i].late) {
      TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, _hcd_data.xfer[0].result);
      TEST_ASSERT_FALSE(_hcd_data.xfer[0].iso_open);
      TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    } else {
      const dwc2_channel_split_t hcsplt = {.value = test_regs.channel[0].hcsplt};
      TEST_ASSERT_EQUAL(HCD_SPLIT_XACTPOS_MID, hcsplt.xact_pos);
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    }
  }
}

static void isr_frees_request_queue(void) {
  set_ptx_queue(1);
}

// channel 0 halts and is retired, then taken by another endpoint's transfer
static void isr_retires_and_reallocates_channel(void) {
  isr_frees_request_queue();
  channel_dealloc(&test_regs, 0, HCD_LOCK_ISR);
  TEST_ASSERT_EQUAL(0, channel_alloc(&test_regs));
  _hcd_data.xfer[0].ep_id = 2;
  test_regs.channel[0].hcchar = _hcd_data.edpt[2].hcchar;
}

static void abort_setup(void (*isr)(void)) {
  endpoint(0, true, 64, false);
  _hcd_data.edpt[0].hcchar_bm.enable = 1; // opened, its channel enabled
  test_regs.channel[0].hcchar = _hcd_data.edpt[0].hcchar;
  endpoint(2, true, 64, false);
  _hcd_data.xfer[2].allocated = false;
  set_ptx_queue(0); // a disable must wait for an entry
  test_regs.gahbcfg |= GAHBCFG_GINT;
  isr_runs   = 0;
  on_release = isr;
}

void test_abort_waits_for_request_queue_space_with_the_interrupt_enabled(void) {
  abort_setup(isr_frees_request_queue);
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  TEST_ASSERT_EQUAL(1, isr_runs);
  TEST_ASSERT_BITS_HIGH(GAHBCFG_GINT, test_regs.gahbcfg);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHDIS | HCCHAR_CHENA, test_regs.channel[0].hcchar);
  // its halt retires the channel; until then the endpoint takes no replacement transfer
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].aborting);
  TEST_ASSERT_TRUE(_hcd_data.edpt[0].aborting);
  TEST_ASSERT_FALSE(hcd_edpt_xfer(0, 1, 0x81, payload, 64));
}

void test_abort_does_not_halt_a_channel_reallocated_while_it_waited(void) {
  abort_setup(isr_retires_and_reallocates_channel);
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  TEST_ASSERT_EQUAL(1, isr_runs);
  TEST_ASSERT_BITS_HIGH(GAHBCFG_GINT, test_regs.gahbcfg);
  TEST_ASSERT_BITS_LOW(HCCHAR_CHDIS, test_regs.channel[0].hcchar);
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].aborting);
  TEST_ASSERT_EQUAL(2, _hcd_data.xfer[0].ep_id);
  TEST_ASSERT_FALSE(_hcd_data.edpt[0].aborting);
}

// A bulk transfer on channel 0 whose NAKs the CPU retries: a split one, or with split false a native one in slave mode
static void bulk_nak_endpoint(bool in, bool split) {
  endpoint(0, in, 64, false);
  hcd_endpoint_t* ep        = &_hcd_data.edpt[0];
  ep->hcchar_bm.ep_type     = HCCHAR_EPTYPE_BULK;
  ep->hcchar_bm.enable      = 1;
  ep->hcsplt_bm.split_en    = split ? 1u : 0u;
  test_regs.channel[0].hcchar = ep->hcchar | HCCHAR_CHENA;
  test_regs.channel[0].hcsplt = ep->hcsplt;
  _hcd_data.xfer[0].result  = XFER_RESULT_INVALID;
  dwc2_hnptxsts_t nptx      = {.value = 0};
  nptx.req_queue_available  = 8;
  test_regs.hnptxsts        = nptx.value;
}

// One NAKed transaction of the bulk channel 0: the NAK, then the halt its disable brings (slave), or the halt carrying
// the NAK (DMA). Return whether the retry was armed at once.
static bool bulk_nak(bool dma, bool in) {
  if (dma) {
    test_regs.channel[0].hcchar &= ~HCCHAR_CHENA;
    TEST_ASSERT_FALSE(in ? handle_channel_in_dma(&test_regs, 0, HCINT_HALTED | HCINT_NAK, HCD_LOCK_ISR) :
                           handle_channel_out_dma(&test_regs, 0, HCINT_HALTED | HCINT_NAK, HCD_LOCK_ISR));
    if (in) { // the NAK disabled the channel again, re-arming on that halt
      test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
      TEST_ASSERT_FALSE(handle_channel_in_dma(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR));
    }
  } else {
    TEST_ASSERT_FALSE(in ? handle_channel_in_slave(&test_regs, 0, HCINT_NAK, HCD_LOCK_ISR) :
                           handle_channel_out_slave(&test_regs, 0, HCINT_NAK, HCD_LOCK_ISR));
    test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
    TEST_ASSERT_FALSE(in ? handle_channel_in_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR) :
                           handle_channel_out_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR));
  }
  return (test_regs.channel[0].hcchar & HCCHAR_CHENA) != 0;
}

void test_max_nak_holds_cpu_retries_until_the_next_frame(void) {
  // slave split IN, slave native IN, slave split OUT, slave native OUT, DMA split IN, DMA split OUT
  const struct {
    bool dma, in, split;
  } cases[] = {{false, true, true}, {false, true, false}, {false, false, true},
               {false, false, false}, {true, true, true}, {true, false, true}};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    variant_setup(i);
    dwc2_int_set_Ignore();
    hcd_dcache_clean_IgnoreAndReturn(true);
    if (cases[i].dma) {
      set_dma();
    }
    bulk_nak_endpoint(cases[i].in, cases[i].split);
    test_regs.hfnum = (3500u << 16) | (8u * 20u + 1u); // microframe 1 of frame 20
    TEST_ASSERT_EQUAL(HCD_XFER_NAK_DEFAULT, _tuh_cfg.max_nak);

    // max_nak NAKs in a frame: the first ones retry at once, the last one parks for SOF
    for (unsigned n = 1; n < HCD_XFER_NAK_DEFAULT; n++) {
      TEST_ASSERT_TRUE(bulk_nak(cases[i].dma, cases[i].in));
      TEST_ASSERT_EQUAL(PARK_NONE, _hcd_data.xfer[0].park);
    }
    TEST_ASSERT_FALSE(bulk_nak(cases[i].dma, cases[i].in));
    TEST_ASSERT_EQUAL(cases[i].in ? PARK_IN_TOKEN : PARK_XFER_START, _hcd_data.xfer[0].park);
    TEST_ASSERT_BITS_HIGH(GINTMSK_SOFM, test_regs.gintmsk);

    // SOF of a later microframe in the same frame: still parked
    test_regs.hfnum = (3500u << 16) | (8u * 20u + 7u);
    TEST_ASSERT_TRUE(handle_sof_irq(0, true));
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);

    // SOF of the next frame: retried, and the count starts over
    test_regs.hfnum = (3500u << 16) | (8u * 21u);
    (void) handle_sof_irq(0, true);
    TEST_ASSERT_EQUAL(PARK_NONE, _hcd_data.xfer[0].park);
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_TRUE(bulk_nak(cases[i].dma, cases[i].in));
  }
}

void test_configure_max_nak_zero_keeps_the_default(void) {
  // internal 0 is unlimited
  const tuh_configure_dwc2_t saved = _tuh_cfg;
  const struct {
    uint8_t in, out;
  } cases[] = {{0, HCD_XFER_NAK_DEFAULT}, {1, 1}, {HCD_XFER_NAK_MAX, HCD_XFER_NAK_MAX},
               {HCD_XFER_NAK_MAX + 1, HCD_XFER_NAK_MAX}, {UINT8_MAX, 0}};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    const tuh_configure_param_t cfg = {.dwc2 = {.use_hs_phy = (i & 1u) != 0, .max_nak = cases[i].in}};
    TEST_ASSERT_TRUE(hcd_configure(0, TUH_CFGID_DWC2, &cfg));
    TEST_ASSERT_EQUAL(cases[i].out, _tuh_cfg.max_nak);
    TEST_ASSERT_EQUAL((i & 1u) != 0, _tuh_cfg.use_hs_phy);
  }
  const tuh_configure_param_t hs_phy_only = {.dwc2 = {.use_hs_phy = true}};
  TEST_ASSERT_TRUE(hcd_configure(0, TUH_CFGID_DWC2, &hs_phy_only));
  TEST_ASSERT_EQUAL(HCD_XFER_NAK_DEFAULT, _tuh_cfg.max_nak);
  _tuh_cfg = saved;
}

void test_max_nak_zero_never_holds_and_abort_retires_a_held_channel(void) {
  dwc2_int_set_Ignore();
  bulk_nak_endpoint(true, true);
  test_regs.hfnum = (3500u << 16) | (8u * 20u + 1u);

  _tuh_cfg.max_nak = 0;
  for (unsigned n = 0; n < 2u * HCD_XFER_NAK_MAX; n++) {
    TEST_ASSERT_TRUE(bulk_nak(false, true));
  }

  // Held: the abort takes the channel back at once, it is not enabled and would never halt
  _tuh_cfg.max_nak = 1;
  test_regs.hfnum = (3500u << 16) | (8u * 22u);
  TEST_ASSERT_FALSE(bulk_nak(false, true));
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, 0x81));
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_EQUAL(PARK_NONE, _hcd_data.xfer[0].park);
}

// The SETUP stage of a split control transfer on EP0 of the device at address 1, channel 0 enabled
static void setup_split_endpoint(bool complete_split) {
  bulk_nak_endpoint(false, true);
  hcd_endpoint_t* ep        = &_hcd_data.edpt[0];
  ep->hcchar_bm.ep_type     = HCCHAR_EPTYPE_CONTROL;
  ep->hcchar_bm.ep_num      = 0;
  ep->buflen                = 8;
  test_regs.channel[0].hcchar = ep->hcchar | HCCHAR_CHENA;
  dwc2_channel_tsize_t ts   = {.value = 0};
  ts.pid                    = HCTSIZ_PID_SETUP;
  ts.packet_count           = 1;
  ts.xfer_size              = complete_split ? 0 : 8;
  test_regs.channel[0].hctsiz = ts.value;
  if (complete_split) {
    test_regs.channel[0].hcsplt |= HCSPLT_COMPLSPLT;
  }
}

// One XactErr of the slave OUT channel 0 and the halt its disable brings; return whether the transfer ended
static bool slave_out_xact_err(void) {
  TEST_ASSERT_FALSE(handle_channel_out_slave(&test_regs, 0, HCINT_XACT_ERR, HCD_LOCK_ISR));
  test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
  return handle_channel_out_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR);
}

void test_slave_setup_start_split_xact_error_is_the_tt_nak(void) {
  // the core reports a TT's NAK of a SETUP start-split as XactErr alone: retried as a NAK, HCD_SPLIT_SETUP_BUSY_MAX
  // times per transfer, then counted. XactErr with NAK on a SETUP start-split, an XactErr of its complete-split, or of
  // a bulk start-split, counts at once.
  for (unsigned variant = 0; variant < 4; variant++) {
    variant_setup(variant);
    dwc2_int_set_Ignore();
    _tuh_cfg.max_nak = 0; // every retry re-arms at once, none parked
    if (variant == 0 || variant == 3) {
      setup_split_endpoint(false);
    } else if (variant == 1) {
      setup_split_endpoint(true);
    } else {
      bulk_nak_endpoint(false, true);
    }
    const unsigned busy = (variant == 0) ? HCD_SPLIT_SETUP_BUSY_MAX : 0u;
    for (unsigned n = 0; n < busy + HCD_XFER_ERROR_MAX; n++) {
      if (variant == 1) {
        test_regs.channel[0].hcsplt |= HCSPLT_COMPLSPLT; // each retry here stays a complete-split
      }
      bool done;
      if (variant == 3) {
        TEST_ASSERT_FALSE(handle_channel_out_slave(&test_regs, 0, HCINT_XACT_ERR | HCINT_NAK, HCD_LOCK_ISR));
        test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
        done = handle_channel_out_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR);
      } else {
        done = slave_out_xact_err();
      }
      if (n < busy) {
        TEST_ASSERT_FALSE(done);
        TEST_ASSERT_EQUAL(0, _hcd_data.xfer[0].err_count);
        TEST_ASSERT_EQUAL(PARK_NONE, _hcd_data.xfer[0].park);
        TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar); // the start-split retried at once
      } else {
        TEST_ASSERT_EQUAL(n + 1u - busy, _hcd_data.xfer[0].err_count);
        TEST_ASSERT_EQUAL(n + 1u - busy == HCD_XFER_ERROR_MAX, done);
      }
    }
  }
}

// Slave mode: a task starting an IN waits for a request queue entry, which the ISR's RxFIFO service may be needed to
// free, so it leaves GINT unmasked at every release while the queue is full. The ISR frees one after the 8th such
// release, a delay only: it does not tell setup releases from the wait's own.
static unsigned unlocks_on_full_queue;

static void isr_frees_a_queue_entry_eventually(void) {
  dwc2_hnptxsts_t nptx = {.value = test_regs.hnptxsts};
  if (nptx.req_queue_available == 0) {
    TEST_ASSERT_BITS_HIGH(GAHBCFG_GINT, test_regs.gahbcfg);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    if (++unlocks_on_full_queue == 8) {
      nptx.req_queue_available = 1;
      test_regs.hnptxsts       = nptx.value;
    }
  }
}

void test_task_waits_for_a_request_queue_entry_with_the_lock_released(void) {
  bulk_nak_endpoint(true, false);
  _hcd_data.xfer[0].allocated = false; // its transfer has no channel yet
  test_regs.channel[0].hcchar = 0;
  test_regs.hnptxsts          = 0; // full
  test_regs.gahbcfg           = GAHBCFG_GINT;
  unlocks_on_full_queue       = 0;
  on_unlock                   = isr_frees_a_queue_entry_eventually;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, payload, 64));
  TEST_ASSERT_EQUAL(8, unlocks_on_full_queue);
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  TEST_ASSERT_BITS_HIGH(GAHBCFG_GINT, test_regs.gahbcfg);
}

void test_sof_teardown_of_an_enabled_parked_channel_never_waits_for_the_queue(void) {
  // slave mode: a closing channel parked while still enabled is disabled from SOF, but only with a queue entry free
  dwc2_int_set_Ignore();
  bulk_nak_endpoint(true, true);
  test_regs.hfnum = (3500u << 16) | (8u * 20u + 1u);
  channel_park(&test_regs, &test_regs.channel[0], PARK_IN_TOKEN, HCD_LOCK_ISR);
  test_regs.channel[0].hcchar |= HCCHAR_CHENA;
  _hcd_data.edpt[0].closing = 1;

  dwc2_hnptxsts_t nptx = {.value = test_regs.hnptxsts};
  nptx.req_queue_available = 0;
  test_regs.hnptxsts = nptx.value;
  TEST_ASSERT_TRUE(handle_sof_irq(0, true));
  TEST_ASSERT_BITS_LOW(HCCHAR_CHDIS, test_regs.channel[0].hcchar);
  TEST_ASSERT_EQUAL(PARK_IN_TOKEN, _hcd_data.xfer[0].park);

  nptx.req_queue_available = 8;
  test_regs.hnptxsts = nptx.value;
  (void) handle_sof_irq(0, true);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHDIS | HCCHAR_CHENA, test_regs.channel[0].hcchar);
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].closing);
  TEST_ASSERT_EQUAL(PARK_NONE, _hcd_data.xfer[0].park); // channel_disable() drops the park, its halt finishes it
}

void test_sof_never_waits_for_the_periodic_queue_to_start_a_slave_in(void) {
  // a due interrupt IN, split and native: SOF leaves it pending on a full queue, which the RxFIFO service after it in
  // the ISR may be needed to drain
  for (unsigned v = 0; v < 4; v++) {
    variant_setup(v);
    const unsigned split  = v & 1u;
    const bool     in_isr = v < 2;
    dwc2_int_set_Ignore();
    endpoint(0, true, 64, false);
    _hcd_data.edpt[0].hcsplt_bm.split_en = split ? 1u : 0u;
    _hcd_data.edpt[0].hcchar_bm.enable = 1;
    _hcd_data.edpt[0].xfer_pending = 1;
    _hcd_data.xfer[0].allocated = false; // its transfer has no channel yet

    set_ptx_queue(0);
    TEST_ASSERT_TRUE(handle_sof_irq(0, in_isr));
    TEST_ASSERT_TRUE(_hcd_data.edpt[0].xfer_pending);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);

    // its start inside SOF's own region, which the handler takes in its own context: a nested acquisition fails the
    // spin stub
    set_ptx_queue(1);
    spin_locks = spin_isr_locks = 0;
    (void) handle_sof_irq(0, in_isr);
    TEST_ASSERT_FALSE(_hcd_data.edpt[0].xfer_pending);
    TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_NOT_EQUAL(0, spin_locks);
    TEST_ASSERT_EQUAL(in_isr ? spin_locks : 0u, spin_isr_locks);
  }
}

static unsigned fifo_reads;

static void fifo_read_stub(const volatile void* fifo, uint8_t* dest, uint16_t len,
                           const tu_hwfifo_access_t* access_mode, int cmock_num_calls) {
  (void) fifo;
  (void) access_mode;
  (void) cmock_num_calls;
  fifo_reads++;
  TEST_ASSERT_EQUAL_PTR(_hcd_data.edpt[1].buffer, dest); // channel 1's buffer, nothing transferred yet
  TEST_ASSERT_EQUAL(32, len);
}

void test_isr_drains_the_rxfifo_after_an_sof_that_leaves_a_slave_in_pending(void) {
  for (unsigned split = 0; split < 2; split++) {
    variant_setup(split);
    dwc2_int_set_Ignore();
    fifo_reads = 0;
    tu_hwfifo_read_Stub(fifo_read_stub);
    endpoint(0, true, 64, false);
    _hcd_data.edpt[0].buffer = payload + 64; // apart from channel 1's, so the read destination tells them apart
    _hcd_data.edpt[0].hcsplt_bm.split_en = split ? 1u : 0u;
    _hcd_data.edpt[0].hcchar_bm.enable = 1;
    _hcd_data.edpt[0].xfer_pending = 1;
    _hcd_data.xfer[0].allocated = false;
    set_ptx_queue(0);

    // channel 1 has an IN packet waiting in the RxFIFO
    endpoint(1, true, 64, false);
    dwc2_grxstsp_t rx = {.value = 0};
    rx.ep_ch_num = 1;
    rx.byte_count = 32;
    rx.packet_status = GRXSTS_PKTSTS_RX_DATA;
    test_regs.grxstsp = rx.value;

    // the RAM gintsts keeps RXFLVL until handle_sof_irq() writes its SOF clear
    test_regs.gintmsk = GINTSTS_SOF | GINTSTS_RXFLVL;
    test_regs.gintsts = GINTSTS_SOF | GINTSTS_RXFLVL;
    hcd_int_handler(0, true);

    TEST_ASSERT_EQUAL(1, fifo_reads);
    TEST_ASSERT_EQUAL(32, _hcd_data.xfer[1].xferred_bytes);
    TEST_ASSERT_EQUAL(32, _hcd_data.xfer[1].fifo_bytes);
    TEST_ASSERT_BITS_HIGH(GINTSTS_RXFLVL, test_regs.gintmsk);
    TEST_ASSERT_TRUE(_hcd_data.edpt[0].xfer_pending);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  }
}

// Hand the start-split ACK or a complete-split NYET of the bulk split channel 0 to its handler, the channel halted by
// the core (or, slave IN NYET, by the disable that follows it)
static void bulk_split_event(bool dma, bool in, uint32_t hcint) {
  test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
  if (dma) {
    TEST_ASSERT_FALSE(in ? handle_channel_in_dma(&test_regs, 0, HCINT_HALTED | hcint, HCD_LOCK_ISR) :
                           handle_channel_out_dma(&test_regs, 0, HCINT_HALTED | hcint, HCD_LOCK_ISR));
  } else if (in) {
    TEST_ASSERT_FALSE(handle_channel_in_slave(&test_regs, 0, hcint, HCD_LOCK_ISR));
    if (hcint & HCINT_NYET) {
      test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
      TEST_ASSERT_FALSE(handle_channel_in_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR));
    }
  } else {
    TEST_ASSERT_FALSE(handle_channel_out_slave(&test_regs, 0, hcint, HCD_LOCK_ISR));
  }
}

void test_bulk_complete_split_waits_for_the_next_microframe(void) {
  // slave IN, slave OUT, DMA IN, DMA OUT
  for (unsigned i = 0; i < 4; i++) {
    variant_setup(i);
    dwc2_int_set_Ignore();
    const bool dma = i >= 2;
    const bool in  = (i & 1u) == 0;
    if (dma) {
      set_dma();
    }
    bulk_nak_endpoint(in, true);
    const channel_park_t kind = in ? PARK_CSPLIT_IN : PARK_CSPLIT_OUT;

    // the start-split ACK, and later a NYET, park the complete-split for the next microframe
    for (unsigned step = 0; step < 2; step++) {
      const uint16_t uframe = (uint16_t) (8u * 20u + 3u + 2u * step);
      test_regs.hfnum = (3500u << 16) | uframe;
      bulk_split_event(dma, in, step == 0 ? HCINT_ACK : HCINT_NYET);
      TEST_ASSERT_BITS_HIGH(HCSPLT_COMPLSPLT, test_regs.channel[0].hcsplt);
      TEST_ASSERT_EQUAL(kind, _hcd_data.xfer[0].park);
      TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
      TEST_ASSERT_BITS_HIGH(GINTMSK_SOFM, test_regs.gintmsk);

      // an SOF of the same microframe, still pending, leaves it parked
      TEST_ASSERT_TRUE(handle_sof_irq(0, true));
      TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);

      // the next microframe sends it. Slave: once the request queue has room, SOF never waits for it. DMA: the core's
      // DMA scheduler writes the queue and keeps it full behind a NAKed bulk IN, so it goes regardless
      test_regs.hfnum = (3500u << 16) | (uframe + 1u);
      dwc2_hnptxsts_t nptx = {.value = test_regs.hnptxsts};
      nptx.req_queue_available = 0;
      test_regs.hnptxsts = nptx.value;
      if (!dma) {
        TEST_ASSERT_TRUE(handle_sof_irq(0, true));
        TEST_ASSERT_EQUAL(kind, _hcd_data.xfer[0].park);
        TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
        nptx.req_queue_available = 8;
        test_regs.hnptxsts = nptx.value;
      }
      (void) handle_sof_irq(0, true);
      TEST_ASSERT_EQUAL(PARK_NONE, _hcd_data.xfer[0].park);
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
      TEST_ASSERT_BITS_HIGH(HCSPLT_COMPLSPLT, test_regs.channel[0].hcsplt);
    }
  }
}

void test_slave_out_start_restores_only_an_interrupt_mask_it_set(void) {
  // The FIFO write of a slave OUT start runs with the interrupt masked. Found masked already, the mask is another
  // region's, on a multi-core MCU possibly one on the other core that unmasks first: restoring the 0 read here would
  // leave the interrupt masked for good.
  for (unsigned found_masked = 0; found_masked < 2; found_masked++) {
    variant_setup(found_masked);
    dwc2_int_set_Ignore();
    bulk_nak_endpoint(false, false);
    _hcd_data.xfer[0].allocated = false;
    test_regs.channel[0].hcchar &= ~HCCHAR_CHENA;
    dwc2_hnptxsts_t nptx = {.value = test_regs.hnptxsts};
    nptx.fifo_available = 64;
    test_regs.hnptxsts = nptx.value;
    test_regs.gahbcfg = found_masked ? 0 : GAHBCFG_GINT;
    fifo_write_unmasks = found_masked;

    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x01, payload, 64));
    TEST_ASSERT_EQUAL(1, fifo_writes);
    TEST_ASSERT_BITS_LOW(GAHBCFG_GINT, gahbcfg_at_fifo_write);
    TEST_ASSERT_BITS_HIGH(GAHBCFG_GINT, test_regs.gahbcfg);
  }
}

void test_dma_iso_out_start_split_ack_sends_the_next_piece_without_a_complete_split(void) {
  // an isochronous OUT start-split has no complete-split (USB 2.0 11.18.4 rule 3a): its halt with ACK, with or without
  // XferCompl, ends the piece (Programming Guide 5.3.4)
  const uint32_t acks[] = {HCINT_ACK, HCINT_ACK | HCINT_XFER_COMPLETE};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(acks); i++) {
    variant_setup(i);
    set_dma();
    endpoint(0, false, 400, true);
    _hcd_data.xfer[0].split_uframe = 9;
    _hcd_data.xfer[0].iso_open     = 1;
    test_regs.hfnum                = (3500u << 16) | 10u;
    test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
    TEST_ASSERT_FALSE(handle_channel_out_dma(&test_regs, 0, HCINT_HALTED | acks[i], HCD_LOCK_ISR));
    const dwc2_channel_split_t hcsplt = {.value = test_regs.channel[0].hcsplt};
    TEST_ASSERT_FALSE(hcsplt.split_compl);
    TEST_ASSERT_EQUAL(HCD_SPLIT_XACTPOS_MID, hcsplt.xact_pos);
    TEST_ASSERT_EQUAL(188, _hcd_data.xfer[0].xferred_bytes);
    TEST_ASSERT_EQUAL_HEX32((uintptr_t) (payload + 188), test_regs.channel[0].hcdma);
    TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  }
}

void test_parked_bulk_channel_closes_only_the_microframe_it_parked_in(void) {
  // an isochronous OUT MID due in the microframe the bulk channel parked in by max_nak, in a later one, and in a later
  // one with the channel still enabled, as a slave IN parked between packets is
  for (unsigned i = 0; i < 3; i++) {
    variant_setup(i);
    dwc2_int_set_Ignore();
    bulk_nak_endpoint(true, true);
    _tuh_cfg.max_nak = 1;
    const uint16_t parked_in = 8u * 20u + 1u;
    test_regs.hfnum = (3500u << 16) | parked_in;
    TEST_ASSERT_FALSE(bulk_nak(false, true));
    TEST_ASSERT_EQUAL(PARK_IN_TOKEN, _hcd_data.xfer[0].park);
    if (i == 2) {
      test_regs.channel[0].hcchar |= HCCHAR_CHENA;
    }

    const uint16_t uframe = (uint16_t) (parked_in + (i == 0 ? 0u : 1u));
    endpoint(1, false, 400, true);
    _hcd_data.xfer[1].split_uframe = (uint16_t) (uframe - 1u);
    _hcd_data.xfer[1].iso_open = 1;
    test_regs.hfnum = (3500u << 16) | uframe;
    TEST_ASSERT_EQUAL(i == 1, channel_iso_out_next(&test_regs, 1, HCD_LOCK_ISR));
  }
}

void test_split_out_refuses_what_it_cannot_send_one_packet_at_a_time(void) {
  // An isochronous OUT longer than its MPS, and in DMA mode a multi-packet transfer whose later packets would start at
  // a misaligned HCDMA
  const struct {
    bool     dma, iso;
    uint16_t mps, len;
    bool     ok;
  } cases[] = {
    {false, true, 188, 189, false}, {false, true, 188, 188, true}, {true, false, 7, 14, false},
    {true, false, 7, 7, true},      {true, false, 8, 16, true},    {false, false, 7, 14, true},
  };
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    variant_setup(i);
    hcd_dcache_clean_IgnoreAndReturn(true);
    if (cases[i].dma) {
      set_dma();
    }
    endpoint(0, false, 0, cases[i].iso);
    _hcd_data.edpt[0].hcchar_bm.ep_size = cases[i].mps;
    _hcd_data.edpt[0].hcchar_bm.enable  = 1;
    _hcd_data.xfer[0].allocated         = false;
    TEST_ASSERT_EQUAL(cases[i].ok, hcd_edpt_xfer(0, 1, 0x01, payload, cases[i].len));
  }
}

void test_iso_in_split_packet_filling_a_buffer_completes_only_at_mps(void) {
  // all of it returned as MDATA, its zero-length DATA0 still to come: complete for a buffer of MPS; a smaller one may
  // not hold the packet, and more than MPS is babble
  const struct {
    uint16_t      buflen;
    xfer_result_t result;
  } cases[] = {{100, XFER_RESULT_FAILED}, {188, XFER_RESULT_SUCCESS}, {376, XFER_RESULT_FAILED}};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    variant_setup(i);
    endpoint(0, true, 188, true);
    _hcd_data.edpt[0].buflen        = cases[i].buflen;
    _hcd_data.xfer[0].xferred_bytes = cases[i].buflen;
    _hcd_data.xfer[0].result        = XFER_RESULT_INVALID;
    dwc2_channel_tsize_t ts         = {.value = 0};
    ts.pid                          = HCTSIZ_PID_MDATA;
    test_regs.channel[0].hctsiz     = ts.value;
    TEST_ASSERT_FALSE(channel_iso_in_more(&test_regs, 0, HCD_LOCK_ISR));
    TEST_ASSERT_EQUAL(cases[i].result, _hcd_data.xfer[0].result);
  }
}

// One RxFIFO status of channel 0: a data packet of len bytes with the received data PID pid
static void rx_packet(uint16_t len, uint8_t pid) {
  dwc2_grxstsp_t rx = {.value = 0};
  rx.ep_ch_num      = 0;
  rx.byte_count     = len;
  rx.dpid           = pid;
  rx.packet_status  = GRXSTS_PKTSTS_RX_DATA;
  test_regs.grxstsp = rx.value;
  handle_rxflvl_irq(0);
}

// The completion the core reports for a split interrupt IN packet, MDATA or not (slave mode): XferCompl, the channel
// halted, HCTSIZ.PID toggled
static bool int_in_xfer_complete_left(uint16_t remain, uint16_t packets) {
  dwc2_channel_tsize_t ts     = {.value = 0};
  ts.pid                      = HCTSIZ_PID_DATA1;
  ts.xfer_size                = remain;
  ts.packet_count             = packets;
  test_regs.channel[0].hctsiz = ts.value;
  test_regs.channel[0].hcchar &= ~HCCHAR_CHENA;
  return handle_channel_in_slave(&test_regs, 0, HCINT_XFER_COMPLETE, HCD_LOCK_ISR);
}

static bool int_in_xfer_complete(uint16_t remain) {
  return int_in_xfer_complete_left(remain, 0);
}

// A 64-byte interrupt split IN transfer of one packet started with DATA0 (next_pid predicts DATA1 after it), its
// complete-split sent in the microframe after its start-split's
static void int_in_mdata_setup(uint16_t split_uframe) {
  tu_hwfifo_read_Ignore();
  endpoint(0, true, 64, false);
  _hcd_data.edpt[0].hcchar_bm.enable = 1;
  _hcd_data.edpt[0].next_pid         = HCTSIZ_PID_DATA1;
  _hcd_data.xfer[0].int_pid          = HCTSIZ_PID_DATA0; // channel_xfer_start() records the packet's toggle
  _hcd_data.xfer[0].result           = XFER_RESULT_INVALID;
  _hcd_data.xfer[0].split_uframe     = split_uframe;
  _hcd_data.xfer[0].csplit_next      = HCD_SPLIT_CSPLIT_FIRST;
  test_regs.channel[0].hcsplt        = _hcd_data.edpt[0].hcsplt | HCSPLT_COMPLSPLT;
}

void test_slave_interrupt_split_in_mdata_continues_the_packet(void) {
  // USB 2.0 11.20.4: the TT returned the first 14 bytes as MDATA, the rest comes with the next complete-split. The core
  // reports MDATA only in the RxFIFO status and completes the channel as for a short packet.
  int_in_mdata_setup(4); // HFNUM is in microframe 6: the second complete-split
  rx_packet(14, HCTSIZ_PID_MDATA);
  TEST_ASSERT_FALSE(int_in_xfer_complete(50));
  TEST_ASSERT_EQUAL(XFER_RESULT_INVALID, _hcd_data.xfer[0].result);
  TEST_ASSERT_EQUAL(14, _hcd_data.xfer[0].xferred_bytes);
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA1, _hcd_data.edpt[0].next_pid); // not taken from the toggled HCTSIZ.PID
  const dwc2_channel_tsize_t armed = {.value = test_regs.channel[0].hctsiz};
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA0, armed.pid); // the toggle the packet started with
  TEST_ASSERT_EQUAL(50, armed.xfer_size);
  TEST_ASSERT_EQUAL(1, armed.packet_count);
  TEST_ASSERT_TRUE((test_regs.channel[0].hcchar & HCCHAR_CHENA) || _hcd_data.xfer[0].csplit_wait);

  // DATA0 ends the packet: the transfer completes with all of it and the toggle moves on
  rx_packet(50, HCTSIZ_PID_DATA0);
  TEST_ASSERT_TRUE(int_in_xfer_complete(0));
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, _hcd_data.xfer[0].result);
  TEST_ASSERT_EQUAL(64, _hcd_data.xfer[0].xferred_bytes);
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA1, _hcd_data.edpt[0].next_pid);
}

void test_slave_interrupt_split_in_mdata_past_its_window_drops_the_packet(void) {
  // no complete-split left for the rest: the MDATA bytes are not delivered as a report, and the packet starts over in
  // the next service interval with the toggle it had
  int_in_mdata_setup(0); // HFNUM is in microframe 6: past the last complete-split
  rx_packet(14, HCTSIZ_PID_MDATA);
  TEST_ASSERT_FALSE(int_in_xfer_complete(50));
  TEST_ASSERT_EQUAL(XFER_RESULT_INVALID, _hcd_data.xfer[0].result);
  TEST_ASSERT_EQUAL(0, _hcd_data.xfer[0].xferred_bytes);
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_EQUAL(1, _hcd_data.edpt[0].xfer_pending);
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA0, _hcd_data.edpt[0].next_pid);
}

static const uint8_t* fifo_read_dest;
static uint16_t       fifo_read_len;

static void fifo_read_record(const volatile void* fifo, uint8_t* dest, uint16_t len,
                             const tu_hwfifo_access_t* access_mode, int cmock_num_calls) {
  (void) fifo;
  (void) access_mode;
  (void) cmock_num_calls;
  fifo_read_dest = dest;
  fifo_read_len  = len;
}

void test_slave_interrupt_split_in_mdata_continues_a_packet_of_a_longer_transfer(void) {
  // a 128-byte buffer on a 64-byte endpoint, 2 packets from DATA0 (an even count keeps next_pid): the first packet's
  // complete-split returns MDATA. It is continued with its own toggle, and its end moves on to the second packet
  // instead of completing the transfer with the 14-byte fragment. The second packet, in the next service interval on a
  // channel allocated again, lands after the first and completes the transfer with both.
  int_in_mdata_setup(4);
  _hcd_data.edpt[0].buflen   = 128;
  _hcd_data.edpt[0].next_pid = HCTSIZ_PID_DATA0;
  rx_packet(14, HCTSIZ_PID_MDATA);
  TEST_ASSERT_FALSE(int_in_xfer_complete_left(114, 1));
  TEST_ASSERT_EQUAL(XFER_RESULT_INVALID, _hcd_data.xfer[0].result);
  TEST_ASSERT_EQUAL(14, _hcd_data.xfer[0].xferred_bytes);
  const dwc2_channel_tsize_t armed = {.value = test_regs.channel[0].hctsiz};
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA0, armed.pid);
  TEST_ASSERT_EQUAL(114, armed.xfer_size);
  TEST_ASSERT_EQUAL(2, armed.packet_count); // both packets of the transfer still to end
  TEST_ASSERT_TRUE((test_regs.channel[0].hcchar & HCCHAR_CHENA) || _hcd_data.xfer[0].csplit_wait);

  // DATA0 ends the first packet at MPS: the second starts with its start-split and DATA1
  rx_packet(50, HCTSIZ_PID_DATA0);
  TEST_ASSERT_FALSE(int_in_xfer_complete_left(64, 1));
  TEST_ASSERT_EQUAL(XFER_RESULT_INVALID, _hcd_data.xfer[0].result);
  TEST_ASSERT_EQUAL(64, _hcd_data.xfer[0].xferred_bytes);
  TEST_ASSERT_EQUAL(0, _hcd_data.xfer[0].int_mdata);
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA1, _hcd_data.edpt[0].next_pid);
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA1, _hcd_data.xfer[0].int_pid);
  TEST_ASSERT_BITS_LOW(HCSPLT_COMPLSPLT, test_regs.channel[0].hcsplt);

  // its halt releases the channel until the next service interval, keeping the packet received
  test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
  TEST_ASSERT_FALSE(handle_channel_in_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR));
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_EQUAL(1, _hcd_data.edpt[0].xfer_pending);
  TEST_ASSERT_EQUAL(64, _hcd_data.edpt[0].periodic_xferred);

  // the next interval resumes the transfer after it, for the second packet only
  _hcd_data.xfer[0].xferred_bytes = 0; // nothing left over from the released channel
  TEST_ASSERT_TRUE(edpt_xfer_kickoff(&test_regs, 0, HCD_LOCK_TASK));
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_EQUAL(0, _hcd_data.xfer[0].ep_id);
  TEST_ASSERT_EQUAL(64, _hcd_data.xfer[0].xferred_bytes);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  const dwc2_channel_tsize_t resumed = {.value = test_regs.channel[0].hctsiz};
  TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA1, resumed.pid);
  TEST_ASSERT_EQUAL(64, resumed.xfer_size);
  TEST_ASSERT_EQUAL(1, resumed.packet_count);

  // its complete-split returns the second packet, read into the buffer after the first: the transfer completes
  test_regs.channel[0].hcsplt |= HCSPLT_COMPLSPLT;
  tu_hwfifo_read_Stub(fifo_read_record);
  fifo_read_dest = NULL;
  fifo_read_len  = 0;
  rx_packet(64, HCTSIZ_PID_DATA1);
  TEST_ASSERT_EQUAL_PTR(payload + 64, fifo_read_dest);
  TEST_ASSERT_EQUAL(64, fifo_read_len);
  TEST_ASSERT_TRUE(int_in_xfer_complete(0));
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, _hcd_data.xfer[0].result);
  TEST_ASSERT_EQUAL(128, _hcd_data.xfer[0].xferred_bytes);
}

static hcd_event_t xfer_event;
static unsigned    xfer_event_count;

static void xfer_event_stub(hcd_event_t const* event, bool in_isr, int cmock_num_calls) {
  (void) in_isr;
  (void) cmock_num_calls;
  xfer_event = *event;
  xfer_event_count++;
}

void test_slave_interrupt_split_in_mdata_then_a_failure_reports_no_bytes(void) {
  // the packet's MDATA bytes were never confirmed by DATA0/DATA1: a transfer failed on its continuation reports none
  const struct {
    uint32_t      hcint;
    uint8_t       err_count; // before the error
    xfer_result_t result;
  } cases[] = {
    {HCINT_STALL, 0, XFER_RESULT_STALLED},
    {HCINT_BABBLE_ERR, 0, XFER_RESULT_FAILED},
    {HCINT_XACT_ERR, HCD_XFER_ERROR_MAX - 1, XFER_RESULT_FAILED}, // the error limit
  };
  for (unsigned i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    variant_setup(i);
    int_in_mdata_setup(4);
    hcd_event_handler_Stub(xfer_event_stub);
    xfer_event_count = 0;
    rx_packet(14, HCTSIZ_PID_MDATA);
    TEST_ASSERT_FALSE(int_in_xfer_complete(50));
    TEST_ASSERT_EQUAL(14, _hcd_data.xfer[0].xferred_bytes);

    _hcd_data.xfer[0].err_count = cases[i].err_count;
    TEST_ASSERT_FALSE(handle_channel_in_slave(&test_regs, 0, cases[i].hcint, HCD_LOCK_ISR));
    TEST_ASSERT_TRUE(handle_channel_in_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR));
    channel_xfer_done(&test_regs, 0, true);
    TEST_ASSERT_EQUAL(1, xfer_event_count);
    TEST_ASSERT_EQUAL(HCD_EVENT_XFER_COMPLETE, xfer_event.event_id);
    TEST_ASSERT_EQUAL(cases[i].result, xfer_event.xfer_complete.result);
    TEST_ASSERT_EQUAL(0, xfer_event.xfer_complete.len);
  }
}

void test_sof_starts_a_held_split_in_a_late_slot_once_its_packet_has_ended(void) {
  // held behind an isochronous OUT packet that ended before the hold was pending again: no END kicked it
  endpoint(0, true, 64, false);
  _hcd_data.xfer[0].allocated        = false;
  _hcd_data.edpt[0].hcchar_bm.enable = 1;
  _hcd_data.edpt[0].split_held       = 1;
  _hcd_data.edpt[0].xfer_pending     = 1;
  test_regs.hfnum                    = (3500u << 16) | (8u * 20u + 1u); // next microframe 2, slot 0 starts in 7
  (void) handle_sof_irq(0, true);
  TEST_ASSERT_FALSE(_hcd_data.edpt[0].xfer_pending);
  TEST_ASSERT_FALSE(_hcd_data.edpt[0].split_held);
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
}

// handle_txfifo_empty() runs inside the region hcd_int_handler() holds for it
static bool txfifo_empty_in_isr_region(bool is_periodic) {
  hcd_lock(HCD_LOCK_ISR);
  const bool more = handle_txfifo_empty(&test_regs, is_periodic);
  hcd_unlock(HCD_LOCK_ISR);
  return more;
}

void test_late_split_out_disable_waits_for_a_request_queue_entry_in_its_fifo_empty_interrupt(void) {
  // an interrupt split OUT whose start-split microframe passed before its packet was written
  endpoint(0, false, 64, false);
  test_regs.channel[0].hcchar |= HCCHAR_CHENA;
  _hcd_data.xfer[0].split_uframe = 5; // HFNUM is in microframe 6
  set_ptx_queue(0);
  TEST_ASSERT_TRUE(txfifo_empty_in_isr_region(true));
  TEST_ASSERT_BITS_LOW(HCCHAR_CHDIS, test_regs.channel[0].hcchar);
  TEST_ASSERT_EQUAL(0, fifo_writes);

  set_ptx_queue(1);
  TEST_ASSERT_FALSE(txfifo_empty_in_isr_region(true));
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHDIS | HCCHAR_CHENA, test_regs.channel[0].hcchar);
  TEST_ASSERT_EQUAL(0, fifo_writes);
}

//--------------------------------------------------------------------+
// Abort of a running control/bulk transfer (#4405)
//--------------------------------------------------------------------+

// Channel 0 running a bulk transfer of EP1 (split or native) on the device at address 1; return its endpoint address
static uint8_t abort_bulk_endpoint(bool dma, bool in, bool split) {
  hcd_dcache_clean_IgnoreAndReturn(true);
  hcd_dcache_invalidate_IgnoreAndReturn(true);
  if (dma) {
    set_dma();
  }
  bulk_nak_endpoint(in, split);
  test_regs.gahbcfg |= GAHBCFG_GINT;
  test_regs.hprt |= HPRT_ENABLE; // the port sends SOF, so a halt wait has a frame counter to go by
  isr_runs = 0;
  return in ? 0x81 : 0x01;
}

// Abort with no halt before it returns. The RAM frame counter never moves, so the halt wait ends only as it does on a
// suspended port, which sends no SOF.
static void abort_unhalted(uint8_t ep_addr) {
  test_regs.hprt |= HPRT_SUSPEND;
  TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, ep_addr));
  test_regs.hprt &= ~HPRT_SUSPEND;
}

// One pass of handle_channel_irq() for channel 0, the channel halted by the core when hcint carries the halt
static void channel0_irq(uint32_t hcint) {
  if (hcint & HCINT_HALTED) {
    test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
  }
  test_regs.channel[0].hcint = hcint;
  test_regs.haint            = 1u;
  handle_channel_irq(0, true);
  test_regs.haint = 0;
}

// The halt the abort's disable brings, with the NAK of the transaction it cut short: one cause per pass in slave mode
static void isr_halts_aborted_dma_channel(void) {
  channel0_irq(HCINT_HALTED | HCINT_NAK);
}

static void isr_halts_aborted_slave_channel(void) {
  channel0_irq(HCINT_NAK);
  channel0_irq(HCINT_HALTED);
}

void test_abort_retires_a_native_bulk_channel_at_its_halt_without_a_retry(void) {
  // DMA IN, DMA OUT, slave IN, slave OUT: a NAK halt must not re-arm the aborted transfer, which would keep polling
  // and later complete with data meant for the endpoint's next transfer
  for (unsigned i = 0; i < 4; i++) {
    variant_setup(i);
    const bool    dma     = i < 2;
    const uint8_t ep_addr = abort_bulk_endpoint(dma, (i & 1u) == 0, false);
    on_release            = dma ? isr_halts_aborted_dma_channel : isr_halts_aborted_slave_channel;

    TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, ep_addr));
    TEST_ASSERT_EQUAL(1, isr_runs);

    // retired at its halt, with no completion event (hcd_event_handler is not expected), and the endpoint takes the
    // next transfer as soon as the abort returns
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
  }
}

void test_slave_abort_retires_at_a_halt_arriving_with_a_nak_and_ignores_the_released_channel(void) {
  // slave IN, slave OUT: the halt the abort's disable brings, with the NAK of the transaction it cut short, in one pass
  for (unsigned i = 0; i < 2; i++) {
    variant_setup(i);
    const uint8_t ep_addr = abort_bulk_endpoint(false, i == 0, false);
    on_int_enable         = isr_halts_aborted_dma_channel;

    TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, ep_addr));
    TEST_ASSERT_EQUAL(1, isr_runs);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_BITS_LOW(1u, test_regs.haintmsk);

    // a cause still latched in HAINT for the released channel, seen in another channel's interrupt: not dispatched,
    // which would retry the aborted transfer
    channel0_irq(HCINT_HALTED);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
  }
}

void test_abort_waits_for_the_halt_of_a_native_bulk_channel_only_while_the_port_sends_sof(void) {
  // the port suspended, disabled, resuming or in reset, so HFNUM stands still: the abort returns at once, the
  // endpoint refusing a replacement until the halt retires the channel; or the halt arrives while the abort runs
  for (unsigned c = 0; c < 5; c++) {
    variant_setup(c);
    const uint8_t ep_addr = abort_bulk_endpoint(true, true, false);
    const bool    halts   = c == 4;
    if (c == 0) {
      test_regs.hprt |= HPRT_SUSPEND;
    } else if (c == 1) {
      test_regs.hprt &= ~HPRT_ENABLE;
    } else if (c == 2) {
      test_regs.hprt |= HPRT_RESUME;
    } else if (c == 3) {
      test_regs.hprt |= HPRT_RESET;
    } else {
      on_release = isr_halts_aborted_dma_channel;
    }

    TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, ep_addr));
    if (!halts) {
      TEST_ASSERT_TRUE(_hcd_data.xfer[0].aborting);
      TEST_ASSERT_FALSE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
      isr_halts_aborted_dma_channel();
    }
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
  }
}

void test_slave_abort_discards_in_data_the_rxfifo_still_holds(void) {
  // the bounded wait returned before the ISR ran; the packet then popped must not reach the released buffer
  // (tu_hwfifo_read() has no expectation: a read into it fails the test)
  const uint8_t ep_addr = abort_bulk_endpoint(false, true, false);
  abort_unhalted(ep_addr);
  TEST_ASSERT_TRUE(_hcd_data.xfer[0].aborting);

  dwc2_grxstsp_t rx = {.value = 0};
  rx.ep_ch_num      = 0;
  rx.byte_count     = 64;
  rx.packet_status  = GRXSTS_PKTSTS_RX_DATA;
  test_regs.grxstsp = rx.value;
  handle_rxflvl_irq(0);
  TEST_ASSERT_EQUAL(0, _hcd_data.xfer[0].xferred_bytes);

  isr_halts_aborted_slave_channel();
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
}

static bool payload_holds(uint32_t addr) {
  const uint32_t base = (uint32_t) (uintptr_t) payload;
  return addr - base < sizeof(payload);
}

// The aborted split must still send its complete-split: the TT holds the transaction once it ACKed the start-split
// (11.17.1). It goes out on channel 0 within a frame, without touching the aborted transfer's buffer, which its owner
// may have freed. Until the channel is retired, the endpoint takes no replacement transfer.
static void assert_abort_csplit_sent(uint8_t ep_addr) {
  TEST_ASSERT_BITS_HIGH(HCSPLT_COMPLSPLT, test_regs.channel[0].hcsplt);
  for (unsigned n = 0; n < 8 && 0 == (test_regs.channel[0].hcchar & HCCHAR_CHENA); n++) {
    test_regs.hfnum++;
    (void) handle_sof_irq(0, true);
  }
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  if (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
    TEST_ASSERT_FALSE(payload_holds(test_regs.channel[0].hcdma));
  }
  TEST_ASSERT_FALSE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
}

// DMA split bulk transfer on channel 0 aborted with no ISR running, with its start-split in flight or, parked_first,
// after its start-split ACK parked the complete-split. Ends with the complete-split enabled; return the endpoint address.
static uint8_t dma_split_abort(bool in, bool parked_first) {
  const uint8_t ep_addr = abort_bulk_endpoint(true, in, true);
  test_regs.channel[0].hcdma = (uint32_t) (uintptr_t) payload;
  test_regs.hfnum            = (3500u << 16) | (8u * 20u + 3u);
  memset(payload, 0xA5, sizeof(payload));
  if (parked_first) {
    channel0_irq(HCINT_HALTED | HCINT_ACK);
    TEST_ASSERT_BITS_HIGH_MESSAGE(HCSPLT_COMPLSPLT, test_regs.channel[0].hcsplt, "precondition: CS parked");
    TEST_ASSERT_BITS_LOW_MESSAGE(HCCHAR_CHENA, test_regs.channel[0].hcchar, "precondition: CS parked");
  }
  const hcd_xfer_t parked = _hcd_data.xfer[0];
  test_regs.hfnum++; // a complete-split parked again would take this microframe

  abort_unhalted(ep_addr);
  // a split channel halts by itself after each start/complete-split and is not disabled at random in DMA mode
  // (Programming Guide 3.5)
  TEST_ASSERT_BITS_LOW(HCCHAR_CHDIS, test_regs.channel[0].hcchar);
  if (parked_first) {
    // the parked complete-split keeps its microframe
    TEST_ASSERT_EQUAL(parked.park, _hcd_data.xfer[0].park);
    TEST_ASSERT_EQUAL(parked.park_uframe, _hcd_data.xfer[0].park_uframe);
    TEST_ASSERT_EQUAL(parked.uframe_hold, _hcd_data.xfer[0].uframe_hold);
  }
  TEST_ASSERT_FALSE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
  if (!parked_first) {
    channel0_irq(HCINT_HALTED | HCINT_ACK);
  }
  assert_abort_csplit_sent(ep_addr);
  return ep_addr;
}

// After the aborted split's channel is retired: nothing copied into its buffer, and the endpoint takes a new transfer
static void assert_abort_split_retired(uint8_t ep_addr) {
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
  TEST_ASSERT_EACH_EQUAL_HEX8(0xA5, payload, sizeof(payload));
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
}

void test_dma_split_abort_runs_its_complete_split_before_retiring_the_channel(void) {
  // IN and OUT, aborted with the start-split in flight or with the complete-split parked
  for (unsigned i = 0; i < 4; i++) {
    variant_setup(i);
    const bool    in      = (i & 1u) == 0;
    const uint8_t ep_addr = dma_split_abort(in, i >= 2);

    // a NYET keeps the complete-split going; its result retires the channel, with no completion event
    channel0_irq(HCINT_HALTED | HCINT_NYET);
    assert_abort_csplit_sent(ep_addr);
    // a full packet received, so a copy of it toward the aborted transfer's buffer would show in the sentinel
    dwc2_channel_tsize_t ts     = {.value = test_regs.channel[0].hctsiz};
    ts.xfer_size                = 0;
    ts.packet_count             = 0;
    test_regs.channel[0].hctsiz = ts.value;
    channel0_irq(HCINT_HALTED | HCINT_ACK | HCINT_XFER_COMPLETE);
    assert_abort_split_retired(ep_addr);
  }
}

void test_dma_split_abort_retries_a_lost_complete_split_three_times(void) {
  // a complete-split lost on the high-speed bus is retried, three strikes (USB 2.0 Figure 11-51)
  for (unsigned i = 0; i < 2; i++) {
    variant_setup(i);
    const bool    in      = i == 0;
    const uint8_t ep_addr = dma_split_abort(in, false);
    for (unsigned n = 1; n < HCD_XFER_ERROR_MAX; n++) {
      channel0_irq(HCINT_HALTED | HCINT_XACT_ERR);
      assert_abort_csplit_sent(ep_addr);
    }
    channel0_irq(HCINT_HALTED | HCINT_XACT_ERR);
    assert_abort_split_retired(ep_addr);
  }
}

void test_setup_and_clear_stall_wait_for_an_aborted_channel_halt(void) {
  // the halt retire stores the PID the aborted transfer reached: a SETUP PID or a clear-stall's DATA0 set before it
  // would be overwritten, so both are refused until the halt, then take effect on the wire
  static const uint8_t setup[8] = {0};
  for (unsigned clear_stall = 0; clear_stall < 2; clear_stall++) {
    variant_setup(clear_stall);
    uint8_t ep_addr = abort_bulk_endpoint(true, true, false);
    if (!clear_stall) {
      hcd_endpoint_t* ep          = &_hcd_data.edpt[0];
      ep->hcchar_bm.ep_type       = HCCHAR_EPTYPE_CONTROL;
      ep->hcchar_bm.ep_num        = 0;
      test_regs.channel[0].hcchar = ep->hcchar | HCCHAR_CHENA;
      ep_addr                     = 0x80;
    }
    dwc2_channel_tsize_t ts     = {.value = test_regs.channel[0].hctsiz};
    ts.pid                      = HCTSIZ_PID_DATA1;
    test_regs.channel[0].hctsiz = ts.value;

    abort_unhalted(ep_addr);
    _hcd_data.edpt[0].next_pid = HCTSIZ_PID_DATA1;
    TEST_ASSERT_FALSE(clear_stall ? hcd_edpt_clear_stall(0, 1, ep_addr) : hcd_setup_send(0, 1, setup));
    TEST_ASSERT_EQUAL(HCTSIZ_PID_DATA1, _hcd_data.edpt[0].next_pid); // refused before it changes anything
    isr_halts_aborted_dma_channel();

    if (clear_stall) {
      TEST_ASSERT_TRUE(hcd_edpt_clear_stall(0, 1, ep_addr));
      TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
    } else {
      TEST_ASSERT_TRUE(hcd_setup_send(0, 1, setup));
    }
    ts.value = test_regs.channel[0].hctsiz;
    TEST_ASSERT_EQUAL(clear_stall ? HCTSIZ_PID_DATA0 : HCTSIZ_PID_SETUP, ts.pid);
  }
}

void test_dma_split_close_runs_its_complete_split_before_freeing_the_endpoint(void) {
  // a class close, SET_CONFIGURATION or a removal behind a hub that stays, with the start-split in flight or with the
  // complete-split parked: the split channel is not disabled at random (Programming Guide 3.5), its complete-split runs
  // to a result into the scratch buffer, and that result frees the endpoint
  for (unsigned i = 0; i < 4; i++) {
    variant_setup(i);
    const bool    in           = (i & 1u) == 0;
    const bool    parked_first = i >= 2;
    const uint8_t ep_addr      = abort_bulk_endpoint(true, in, true);
    test_regs.channel[0].hcdma = (uint32_t) (uintptr_t) payload;
    test_regs.hfnum            = (3500u << 16) | (8u * 20u + 3u);
    memset(payload, 0xA5, sizeof(payload));
    if (parked_first) {
      channel0_irq(HCINT_HALTED | HCINT_ACK);
      TEST_ASSERT_BITS_LOW_MESSAGE(HCCHAR_CHENA, test_regs.channel[0].hcchar, "precondition: CS parked");
    }
    test_regs.hfnum++;

    edpt_close(&test_regs, 0);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHDIS, test_regs.channel[0].hcchar);
    TEST_ASSERT_TRUE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_EQUAL(1, _hcd_data.edpt[0].hcchar_bm.enable); // freed by the channel's result, not now
    if (!parked_first) {
      channel0_irq(HCINT_HALTED | HCINT_ACK);
    }
    assert_abort_csplit_sent(ep_addr);

    dwc2_channel_tsize_t ts     = {.value = test_regs.channel[0].hctsiz};
    ts.xfer_size                = 0;
    ts.packet_count             = 0;
    test_regs.channel[0].hctsiz = ts.value;
    channel0_irq(HCINT_HALTED | HCINT_ACK | HCINT_XFER_COMPLETE);
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_EQUAL(0, _hcd_data.edpt[0].hcchar_bm.enable);
    TEST_ASSERT_EACH_EQUAL_HEX8(0xA5, payload, sizeof(payload));
  }
}

void test_dma_periodic_abort_is_retired_by_the_halt_at_the_end_of_its_frame(void) {
  // native and split interrupt IN: not disabled in DMA mode (Programming Guide 3.5), the core halts it at the end of
  // its (micro)frame. The abort waits for that halt, as for control/bulk; on a port without SOF it returns at once and
  // the endpoint refuses a new transfer until the halt
  for (unsigned i = 0; i < 4; i++) {
    variant_setup(i);
    const bool      split   = (i & 1u) != 0;
    const bool      halts   = i < 2;
    const uint8_t   ep_addr = abort_bulk_endpoint(true, true, split);
    hcd_endpoint_t* ep      = &_hcd_data.edpt[0];
    ep->hcchar_bm.ep_type   = HCCHAR_EPTYPE_INTERRUPT;
    test_regs.channel[0].hcchar = ep->hcchar | HCCHAR_CHENA;

    if (halts) {
      on_release = isr_halts_aborted_dma_channel;
      TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, ep_addr));
      TEST_ASSERT_EQUAL(1, isr_runs);
    } else {
      abort_unhalted(ep_addr);
      TEST_ASSERT_BITS_LOW(HCCHAR_CHDIS, test_regs.channel[0].hcchar);
      TEST_ASSERT_TRUE(_hcd_data.xfer[0].aborting);
      TEST_ASSERT_FALSE(hcd_edpt_xfer(0, 1, ep_addr, payload, 64));
      isr_halts_aborted_dma_channel();
    }
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_FALSE(_hcd_data.edpt[0].aborting);
  }
}

//--------------------------------------------------------------------+
// Root port
//--------------------------------------------------------------------+
static hcd_event_t port_events[4];
static unsigned    port_event_count;

static void port_event_stub(hcd_event_t const* event, bool in_isr, int cmock_num_calls) {
  (void) in_isr;
  (void) cmock_num_calls;
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(port_events), port_event_count);
  port_events[port_event_count++] = *event;
}

void test_root_port_overcurrent_is_cleared_and_reported_as_a_removal(void) {
  // PrtOvrCurrChng is W1C and holds PrtInt (Databook v4.20a Table 7-44); overcurrent also disables the port, which
  // must not read as a core-disabled connected port to enumerate again
  hcd_event_handler_Stub(port_event_stub);
  port_event_count = 0;
  test_regs.hprt   = HPRT_CONN_STATUS | HPRT_ENABLE_CHANGE | HPRT_OVER_CURRENT_ACTIVE | HPRT_OVER_CURRENT_CHANGE;
  handle_hprt_irq(0, true);
  TEST_ASSERT_BITS_HIGH(HPRT_OVER_CURRENT_CHANGE | HPRT_ENABLE_CHANGE, test_regs.hprt);
  TEST_ASSERT_EQUAL(1, port_event_count);
  TEST_ASSERT_EQUAL(HCD_EVENT_DEVICE_REMOVE, port_events[0].event_id);

  // overcurrent gone with the device still connected: enumerate it again
  port_event_count = 0;
  test_regs.hprt   = HPRT_CONN_STATUS | HPRT_OVER_CURRENT_CHANGE;
  handle_hprt_irq(0, true);
  TEST_ASSERT_BITS_HIGH(HPRT_OVER_CURRENT_CHANGE, test_regs.hprt);
  TEST_ASSERT_EQUAL(1, port_event_count);
  TEST_ASSERT_EQUAL(HCD_EVENT_DEVICE_ATTACH, port_events[0].event_id);
}

void test_root_port_connect_with_overcurrent_is_only_a_removal(void) {
  // an attach queued first would start usbh's debounce, which drops the removal: overcurrent wins, and the port does
  // not read as connected for the check after the debounce
  hcd_event_handler_Stub(port_event_stub);
  port_event_count = 0;
  test_regs.hprt = HPRT_CONN_STATUS | HPRT_CONN_DETECT | HPRT_OVER_CURRENT_ACTIVE | HPRT_OVER_CURRENT_CHANGE;
  handle_hprt_irq(0, true);
  TEST_ASSERT_BITS_HIGH(HPRT_CONN_DETECT | HPRT_OVER_CURRENT_CHANGE, test_regs.hprt);
  TEST_ASSERT_EQUAL(1, port_event_count);
  TEST_ASSERT_EQUAL(HCD_EVENT_DEVICE_REMOVE, port_events[0].event_id);
  test_regs.hprt = HPRT_CONN_STATUS | HPRT_OVER_CURRENT_ACTIVE;
  TEST_ASSERT_FALSE(hcd_port_connect_status(0));

  // overcurrent gone with the device still connected: enumerate it
  port_event_count = 0;
  test_regs.hprt   = HPRT_CONN_STATUS | HPRT_OVER_CURRENT_CHANGE;
  handle_hprt_irq(0, true);
  TEST_ASSERT_EQUAL(1, port_event_count);
  TEST_ASSERT_EQUAL(HCD_EVENT_DEVICE_ATTACH, port_events[0].event_id);
  TEST_ASSERT_TRUE(hcd_port_connect_status(0));
}

void test_root_port_disabled_by_our_reset_is_not_a_new_attach(void) {
  // ESP-IDF usb_dwc_hal: resetting an enabled port disables it. usbh's enumeration retry resets the port it is
  // enumerating; reporting that disable as an attach would restart enumeration and its retry budgets forever
  hcd_event_handler_Stub(port_event_stub);
  port_event_count = 0;
  test_regs.hprt   = HPRT_CONN_STATUS | HPRT_ENABLE;
  hcd_port_reset(0);
  test_regs.hprt = HPRT_CONN_STATUS | HPRT_RESET | HPRT_ENABLE_CHANGE;
  handle_hprt_irq(0, true);
  TEST_ASSERT_EQUAL(0, port_event_count);

  // the reset enables the port; the core disabling the connected port later still enumerates it again
  test_regs.hprt = HPRT_CONN_STATUS | HPRT_ENABLE | HPRT_ENABLE_CHANGE;
  handle_hprt_irq(0, true);
  test_regs.hprt = HPRT_CONN_STATUS | HPRT_ENABLE_CHANGE;
  handle_hprt_irq(0, true);
  TEST_ASSERT_EQUAL(1, port_event_count);
  TEST_ASSERT_EQUAL(HCD_EVENT_DEVICE_ATTACH, port_events[0].event_id);
}

//--------------------------------------------------------------------+
// Periodic OUT retry
//--------------------------------------------------------------------+
void test_nak_periodic_out_restarts_in_its_next_service_interval(void) {
  // native and split interrupt OUT, slave mode: a NAK ends the attempt and the transfer starts over in the endpoint's
  // next service interval (Programming Guide 4.2.3), not in the next frame, where a NAKing low-speed one would take
  // every frame's preamble slot from the other low-speed devices
  for (unsigned split = 0; split < 2; split++) {
    variant_setup(split);
    endpoint(0, false, 8, false);
    hcd_endpoint_t* ep          = &_hcd_data.edpt[0];
    ep->hcchar_bm.enable        = 1;
    ep->hcsplt_bm.split_en      = split;
    test_regs.channel[0].hcchar = ep->hcchar | HCCHAR_CHENA;
    test_regs.channel[0].hcsplt = ep->hcsplt;
    _hcd_data.xfer[0].result    = XFER_RESULT_INVALID;

    TEST_ASSERT_FALSE(handle_channel_out_slave(&test_regs, 0, HCINT_NAK, HCD_LOCK_ISR));
    test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
    TEST_ASSERT_FALSE(handle_channel_out_slave(&test_regs, 0, HCINT_HALTED, HCD_LOCK_ISR));
    TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
    TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, test_regs.channel[0].hcchar);
    TEST_ASSERT_EQUAL(1, ep->xfer_pending);
  }
}

//--------------------------------------------------------------------+
// Split ISO slot allocation
//--------------------------------------------------------------------+
enum {
  NO_SLOT = 0xff
};

static uint8_t iso_slot(uint8_t used, uint16_t packet_size, uint8_t dir) {
  uint8_t slot = NO_SLOT;
  const bool ok = split_iso_slot_pick(used, packet_size, dir, &slot);
  TEST_ASSERT_EQUAL(ok, slot != NO_SLOT);
  return slot;
}

void test_iso_split_slot_out_grows_from_slot0(void) {
  TEST_ASSERT_EQUAL(0, iso_slot(0x00, 1, TUSB_DIR_OUT));
  TEST_ASSERT_EQUAL(1, iso_slot(0x01, 188, TUSB_DIR_OUT));
  TEST_ASSERT_EQUAL(5, iso_slot(0x1f, 188, TUSB_DIR_OUT));
  TEST_ASSERT_EQUAL(0, iso_slot(0x00, 189, TUSB_DIR_OUT)); // 2 slots
  TEST_ASSERT_EQUAL(2, iso_slot(0x02, 376, TUSB_DIR_OUT)); // first free 2-slot window
  TEST_ASSERT_EQUAL(3, iso_slot(0x04, 564, TUSB_DIR_OUT)); // 3 slots
  TEST_ASSERT_EQUAL(0, iso_slot(0x00, 1023, TUSB_DIR_OUT)); // 6 slots: 0..5
  TEST_ASSERT_EQUAL(0, iso_slot(0xc0, 1023, TUSB_DIR_OUT)); // slots 6, 7 are not used
}

void test_iso_split_slot_in_grows_from_slot3(void) {
  TEST_ASSERT_EQUAL(3, iso_slot(0x00, 1, TUSB_DIR_IN));
  TEST_ASSERT_EQUAL(2, iso_slot(0x08, 188, TUSB_DIR_IN));
  TEST_ASSERT_EQUAL(2, iso_slot(0x00, 189, TUSB_DIR_IN)); // 2 slots: 2..3
  TEST_ASSERT_EQUAL(1, iso_slot(0x08, 376, TUSB_DIR_IN));
  TEST_ASSERT_EQUAL(1, iso_slot(0x00, 564, TUSB_DIR_IN)); // 3 slots: 1..3
  TEST_ASSERT_EQUAL(0, iso_slot(0x08, 564, TUSB_DIR_IN));
  TEST_ASSERT_EQUAL(1, iso_slot(0x30, 564, TUSB_DIR_IN)); // slots 4, 5 are not used
}

void test_iso_split_slot_full_window_fails(void) {
  TEST_ASSERT_EQUAL(NO_SLOT, iso_slot(0x3f, 1, TUSB_DIR_OUT));
  TEST_ASSERT_EQUAL(NO_SLOT, iso_slot(0x20, 1023, TUSB_DIR_OUT));
  TEST_ASSERT_EQUAL(NO_SLOT, iso_slot(0x15, 189, TUSB_DIR_OUT)); // no two adjacent free slots in 0..5
  TEST_ASSERT_EQUAL(NO_SLOT, iso_slot(0x0f, 1, TUSB_DIR_IN));
  TEST_ASSERT_EQUAL(NO_SLOT, iso_slot(0x05, 376, TUSB_DIR_IN));
  TEST_ASSERT_EQUAL(NO_SLOT, iso_slot(0x02, 564, TUSB_DIR_IN));
}

static bool lowspeed_bus_info(uint8_t daddr, tuh_bus_info_t* info, int cmock_num_calls) {
  (void) daddr;
  (void) cmock_num_calls;
  memset(info, 0, sizeof(*info));
  info->speed = TUSB_SPEED_LOW;
  return true;
}

// A mouse's 1-frame interval on the root port, no split: raised to the 10-frame lowspeed minimum
void test_edpt_open_raises_a_short_low_speed_interrupt_interval(void) {
  test_regs.hprt = (uint32_t) HPRT_SPEED_LOW << HPRT_SPEED_Pos;
  tuh_bus_info_get_Stub(lowspeed_bus_info);
  const tusb_desc_endpoint_t desc = {.bLength          = sizeof(tusb_desc_endpoint_t),
                                     .bDescriptorType  = TUSB_DESC_ENDPOINT,
                                     .bEndpointAddress = 0x81,
                                     .bmAttributes     = {.xfer = TUSB_XFER_INTERRUPT},
                                     .wMaxPacketSize   = 8,
                                     .bInterval        = 1};
  TEST_ASSERT_TRUE(hcd_edpt_open(0, 1, &desc));
  TEST_ASSERT_EQUAL(80, _hcd_data.edpt[0].uframe_interval);
}
