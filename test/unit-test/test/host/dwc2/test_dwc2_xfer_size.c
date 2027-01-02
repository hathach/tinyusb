/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "test_watchdog.h"
#include "mock_dwc2_test.h"

// Compile the driver itself, against RAM registers: a transfer longer than HCTSIZ can hold on ESP32-S2/S3/P4.
#include "../../../../../src/portable/synopsys/dwc2/hcd_dwc2.c"

enum {
  MPS         = 64,
  PACKETS_MAX = 124, // PktCnt has 7 bits, a full chunk is a multiple of 4 packets
  CHUNK       = PACKETS_MAX * MPS,
  GHWCFG3_S3  = 0x00C804B5
};

TU_ATTR_ALIGNED(4) static uint8_t buf[UINT16_MAX];
static uint8_t  wire[UINT16_MAX];
static uint32_t done; // bytes on the bus
static uint16_t mps;  // of the endpoint, MPS but for the test of others
static unsigned chunks;
static unsigned events;
static uint32_t event_len;

void tu_hwfifo_write(volatile void* fifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo;
  (void) access_mode;
  memcpy(wire + done, src, len);
  done += len;
}

static void fifo_read(const volatile void* fifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode,
                      int calls) {
  (void) fifo;
  (void) access_mode;
  (void) calls;
  memcpy(dest, wire + done, len);
}

static void event_handler(hcd_event_t const* event, bool in_isr, int calls) {
  (void) in_isr;
  (void) calls;
  TEST_ASSERT_EQUAL(HCD_EVENT_XFER_COMPLETE, event->event_id);
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, event->xfer_complete.result);
  events++;
  event_len = event->xfer_complete.len;
}

static const uint8_t* cleaned;
static uint32_t       cleaned_len;
static bool dcache_clean(const void* addr, uint32_t data_size, int calls) {
  (void) calls;
  cleaned     = addr;
  cleaned_len = data_size;
  return true;
}

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("driver spun on a register the RAM model never changes");
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  mps = MPS;
}

void tearDown(void) {
  test_watchdog_disarm();
}

// A bulk endpoint of a full-speed device, on the root port or behind a high-speed hub
static void setup(bool dma, bool in, bool split) {
  mock_dwc2_test_Destroy();
  mock_dwc2_test_Init();
  hcd_event_handler_Stub(event_handler);
  tu_hwfifo_read_Stub(fifo_read);
  dwc2_int_set_Ignore();
  hcd_dcache_clean_Stub(dcache_clean);
  hcd_dcache_invalidate_IgnoreAndReturn(true);

  memset(&test_regs, 0, sizeof(test_regs));
  memset(&_hcd_data, 0, sizeof(_hcd_data));
  memset(buf, 0, sizeof(buf));
  memset(wire, 0, sizeof(wire));
  for (uint32_t i = 0; i < sizeof(buf); i++) {
    (in ? wire : buf)[i] = (uint8_t) (i ^ (i >> 8));
  }
  done = event_len = 0;
  chunks = events = 0;

  dwc2_ghwcfg2_t hw = {.value = 0};
  hw.num_host_ch    = TU_ARRAY_SIZE(_hcd_data.xfer) - 1;
  hw.arch           = dma ? GHWCFG2_ARCH_INTERNAL_DMA : GHWCFG2_ARCH_SLAVE_ONLY;
  test_regs.ghwcfg2 = hw.value;
  test_regs.ghwcfg3 = GHWCFG3_S3;
  dwc2_hnptxsts_t tx     = {.value = 0};
  tx.req_queue_available = 8;
  tx.fifo_available      = 256;
  test_regs.hnptxsts     = tx.value;
  test_regs.hprt         = (uint32_t) (split ? HPRT_SPEED_HIGH : HPRT_SPEED_FULL) << HPRT_SPEED_Pos;
  test_regs.hfir         = 48000;
  test_regs.hfnum        = (3500u << 16) | 6u;

  hcd_endpoint_t* edpt      = &_hcd_data.edpt[0];
  edpt->hcchar_bm.ep_type   = HCCHAR_EPTYPE_BULK;
  edpt->hcchar_bm.ep_dir    = in;
  edpt->hcchar_bm.ep_size   = mps;
  edpt->hcchar_bm.dev_addr  = 1;
  edpt->hcchar_bm.ep_num    = 1;
  edpt->hcchar_bm.enable    = 1;
  edpt->hcsplt_bm.split_en  = split;
  edpt->hcsplt_bm.hub_addr  = split ? 5 : 0;
  edpt->hcsplt_bm.hub_port  = split ? 1 : 0;
  edpt->speed               = TUSB_SPEED_FULL;
}

static void channel_irq(uint32_t hcint) {
  test_regs.channel[0].hcint = hcint;
  if (hcint & HCINT_HALTED) {
    test_regs.channel[0].hcchar &= ~(HCCHAR_CHENA | HCCHAR_CHDIS);
  }
  test_regs.haint = 1;
  handle_channel_irq(0, true);
}

// The channel is programmed with what HCTSIZ can hold and the next data toggle
static dwc2_channel_tsize_t armed_chunk(void) {
  const dwc2_channel_tsize_t hctsiz = {.value = test_regs.channel[0].hctsiz};
  TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, test_regs.channel[0].hcchar);
  TEST_ASSERT_LESS_OR_EQUAL(PACKETS_MAX, hctsiz.packet_count);
  chunks++;
  return hctsiz;
}

static void run_in(uint16_t len, uint16_t sent, bool dma, bool split) {
  dwc2_channel_t* channel = &test_regs.channel[0];
  unsigned        packets = 0;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x81, buf, len));
  while (events == 0) {
    dwc2_channel_tsize_t hctsiz = armed_chunk();
    TEST_ASSERT_EQUAL((packets & 1u) ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0, hctsiz.pid);
    TEST_ASSERT_EQUAL(tu_min32(len - done, (uint32_t) PACKETS_MAX * mps), hctsiz.xfer_size);
    if (dma) {
      TEST_ASSERT_EQUAL(0, channel->hcdma % 4);
      TEST_ASSERT_EQUAL_HEX32((uint32_t) (uintptr_t) (buf + done), channel->hcdma);
    }
    uint16_t bytes = mps;
    while (hctsiz.packet_count > 0 && bytes == mps) {
      bytes = tu_min16(mps, (uint16_t) (sent - done));
      if (dma) {
        memcpy(buf + done, wire + done, bytes);
      } else {
        dwc2_grxstsp_t sts = {.value = 0};
        sts.packet_status  = GRXSTS_PKTSTS_RX_DATA;
        sts.byte_count     = bytes;
        test_regs.grxstsp  = sts.value;
        handle_rxflvl_irq(0);
      }
      done += bytes;
      packets++;
      hctsiz.packet_count--;
      hctsiz.xfer_size -= bytes;
      hctsiz.pid ^= 2u;
      channel->hctsiz = hctsiz.value;
      if (split && dma && hctsiz.packet_count > 0) {
        channel_irq(HCINT_HALTED | HCINT_XFER_COMPLETE); // one packet per split transaction
        hctsiz.value = channel->hctsiz;
      }
    }
    if (events > 0) {
      break;
    }
    if (dma) {
      channel_irq(HCINT_HALTED | HCINT_XFER_COMPLETE);
    } else {
      channel_irq(HCINT_XFER_COMPLETE);
      TEST_ASSERT_EQUAL(0, events);
      channel_irq(HCINT_HALTED);
    }
  }
  TEST_ASSERT_EQUAL(1, events);
  TEST_ASSERT_EQUAL(sent, event_len);
  TEST_ASSERT_EQUAL(sent, done);
  TEST_ASSERT_EQUAL(0, memcmp(wire, buf, sent));
  TEST_ASSERT_EQUAL((packets & 1u) ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0, _hcd_data.edpt[0].next_pid);
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
}

static void run_out(uint16_t len, bool dma, bool nak) {
  dwc2_channel_t* channel = &test_regs.channel[0];
  unsigned        packets = 0;
  uint32_t        start   = 0;
  TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, 0x01, buf, len));
  while (events == 0) {
    dwc2_channel_tsize_t hctsiz = armed_chunk();
    const uint32_t       chunk  = tu_min32(len - start, (uint32_t) PACKETS_MAX * mps);
    TEST_ASSERT_EQUAL((packets & 1u) ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0, hctsiz.pid);
    TEST_ASSERT_EQUAL(chunk, hctsiz.xfer_size);
    if (dma) {
      TEST_ASSERT_EQUAL(0, channel->hcdma % 4);
      TEST_ASSERT_EQUAL_HEX32((uint32_t) (uintptr_t) (buf + start), channel->hcdma);
      TEST_ASSERT_EQUAL_PTR(buf + start, cleaned);
      TEST_ASSERT_EQUAL(chunk, cleaned_len);
      memcpy(wire + start, buf + start, chunk);
      done += chunk;
    }
    TEST_ASSERT_EQUAL(start + chunk, done); // slave: the FIFO took this chunk and no more

    if (nak && !dma && chunks == 1) {
      // the device takes 5 packets of the first chunk, then NAKs: the rest starts over from there
      hctsiz.packet_count -= 5;
      hctsiz.pid ^= 2u;
      channel->hctsiz = hctsiz.value;
      channel_irq(HCINT_NAK);
      packets = 5;
      start = done = 5 * mps;
      channel_irq(HCINT_HALTED);
      continue;
    }
    packets += hctsiz.packet_count;
    if (hctsiz.packet_count & 1u) {
      hctsiz.pid ^= 2u;
    }
    hctsiz.packet_count = 0;
    hctsiz.xfer_size    = 0;
    channel->hctsiz     = hctsiz.value;
    start               = done;
    channel_irq(dma ? (HCINT_HALTED | HCINT_XFER_COMPLETE) : HCINT_XFER_COMPLETE);
  }
  TEST_ASSERT_EQUAL(1, events);
  TEST_ASSERT_EQUAL(len, event_len);
  TEST_ASSERT_EQUAL(len, done);
  TEST_ASSERT_EQUAL(0, memcmp(wire, buf, len));
  TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
}

static const uint16_t lengths[] = {MPS, 2048, CHUNK, 8192, 16384, 2 * CHUNK, 3 * CHUNK + MPS, 65472};

void test_in_longer_than_the_packet_counter(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(lengths); i++) {
      setup(dma, true, false);
      run_in(lengths[i], lengths[i], dma, false);
      TEST_ASSERT_EQUAL(tu_div_ceil(lengths[i], CHUNK), chunks);
    }
  }
}

// A short packet, a zero-length one included, ends the transfer in any chunk and at any packet of it
void test_in_short_packet_ends_a_split_up_transfer(void) {
  static const uint16_t sent[] = {0, 13, CHUNK - MPS, CHUNK - 1, CHUNK, CHUNK + 13, 2 * CHUNK - MPS, 2 * CHUNK};
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(sent); i++) {
      setup(dma, true, false);
      run_in(2 * CHUNK + MPS, sent[i], dma, false);
    }
  }
}

// A chunk ends DWORD aligned also when a packet does not, for the DMA address of the next one
void test_chunks_are_dword_aligned_whatever_the_packet_size(void) {
  static const uint16_t sizes[] = {1, 2, 7, 62, 63};
  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    for (unsigned dma = 0; dma < 2; dma++) {
      mps                = sizes[i];
      const uint16_t len = (uint16_t) (2 * PACKETS_MAX * mps + 1);
      setup(dma, true, false);
      run_in(len, len, dma, false);
      TEST_ASSERT_EQUAL(3, chunks);
      setup(dma, false, false);
      run_out(len, dma, false);
      TEST_ASSERT_EQUAL(3, chunks);
    }
  }
}

// Behind a hub the channel keeps its HCTSIZ over one start-split per packet, up to the packets it holds
void test_dma_split_in_longer_than_the_packet_counter(void) {
  setup(true, true, true);
  run_in(16384, 16384, true, true);
  TEST_ASSERT_EQUAL(3, chunks);
}

void test_out_longer_than_the_packet_counter(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(lengths); i++) {
      setup(dma, false, false);
      run_out(lengths[i], dma, false);
      TEST_ASSERT_EQUAL(tu_div_ceil(lengths[i], CHUNK), chunks);
    }
  }
}

void test_slave_out_nak_in_a_transfer_longer_than_the_packet_counter(void) {
  setup(false, false, false);
  run_out(16384, false, true);
}

// An abort during a later chunk ends the transfer without an event or another chunk, and the endpoint works again
void test_abort_during_a_later_chunk(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    for (unsigned in = 0; in < 2; in++) {
      dwc2_channel_t* channel = &test_regs.channel[0];
      setup(dma, in, false);
      TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, in ? 0x81 : 0x01, buf, 3 * CHUNK));
      dwc2_channel_tsize_t hctsiz = {.value = channel->hctsiz};
      _hcd_data.xfer[0].xferred_bytes += (in && !dma) ? CHUNK : 0; // as if read from the RxFIFO
      hctsiz.packet_count = hctsiz.xfer_size = 0;
      channel->hctsiz     = hctsiz.value;
      channel_irq((dma ? HCINT_HALTED : 0) | HCINT_XFER_COMPLETE);
      if (in && !dma) {
        channel_irq(HCINT_HALTED);
      }
      TEST_ASSERT_EQUAL(CHUNK, _hcd_data.xfer[0].pending_bytes); // the 2nd of 3
      TEST_ASSERT_BITS_HIGH(HCCHAR_CHENA, channel->hcchar);

      TEST_ASSERT_TRUE(hcd_edpt_abort_xfer(0, 1, in ? 0x81 : 0x01));
      hctsiz.value        = channel->hctsiz;
      hctsiz.packet_count = hctsiz.xfer_size = 0; // it completed all the same
      channel->hctsiz     = hctsiz.value;
      channel_irq(HCINT_HALTED | HCINT_XFER_COMPLETE);
      TEST_ASSERT_EQUAL(0, events);
      TEST_ASSERT_FALSE(_hcd_data.xfer[0].allocated);
      TEST_ASSERT_BITS_LOW(HCCHAR_CHENA, channel->hcchar);

      TEST_ASSERT_TRUE(hcd_edpt_xfer(0, 1, in ? 0x81 : 0x01, buf, MPS));
      hctsiz.value = channel->hctsiz;
      TEST_ASSERT_EQUAL(MPS, hctsiz.xfer_size);
      TEST_ASSERT_EQUAL(0, _hcd_data.xfer[0].pending_bytes);
    }
  }
}
