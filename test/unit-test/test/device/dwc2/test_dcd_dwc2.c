/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "test_watchdog.h"

#include "tusb_option.h"
#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "dcd_dwc2_test.h"

// Compile the driver itself, against the registers above.
#include "../../../../../src/portable/synopsys/dwc2/dcd_dwc2.c"

enum {
  RHPORT       = 0,
  EPNUM        = 1,
  MPS          = 64,
  PACKETS_S3   = 124, // PktCnt of ESP32-S2/S3/P4 has 7 bits, a full chunk is a multiple of 4 packets
  PACKETS_WIDE = 1020,
  CHUNK_S3     = PACKETS_S3 * MPS,
  GHWCFG3_S3   = 0x00C804B5,
  GHWCFG3_WIDE = 0x020001E8 // STM32F4: 10-bit PktCnt, 19-bit XferSize
};

TU_ATTR_ALIGNED(4) static uint8_t buf[UINT16_MAX];
static uint8_t  wire[UINT16_MAX]; // data on the bus
static uint32_t wire_len;
static uint16_t mps; // of the endpoint, MPS but for the test of others
static unsigned chunks;

static unsigned xfer_events;
static uint32_t xfer_len;
static uint8_t  xfer_ep;

static unsigned lock_depth;
void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_EQUAL(0, lock_depth++); // the lock does not nest
}
void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_EQUAL(1, lock_depth--);
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
    xfer_len = event->xfer_complete.len;
    xfer_ep  = event->xfer_complete.ep_addr;
    TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, event->xfer_complete.result);
  }
}

static uint32_t inval_end; // end of the last invalidated range, as an offset in buf
bool dcd_dcache_clean(const void* addr, uint32_t data_size) {
  (void) addr;
  (void) data_size;
  return true;
}
bool dcd_dcache_invalidate(const void* addr, uint32_t data_size) {
  const uint8_t* p = (const uint8_t*) addr;
  if (p >= buf && p < buf + sizeof(buf)) {
    inval_end = (uint32_t) (p - buf) + data_size;
    TEST_ASSERT_LESS_OR_EQUAL(sizeof(buf), inval_end);
  }
  return true;
}

// A packet written to a TX FIFO goes out, and leaves XferSize
void tu_hwfifo_write(volatile void* fifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) access_mode;
  const size_t epnum = (size_t) ((volatile uint32_t*) fifo - test_regs.fifo[0]) / TU_ARRAY_SIZE(test_regs.fifo[0]);
  dwc2_dep_t* dep = &test_regs.epin[epnum];
  dwc2_ep_tsize_t tsiz = {.value = dep->tsiz};
  tsiz.xfer_size -= len;
  dep->tsiz = tsiz.value;
  dep->dtxfsts -= tu_div_ceil(len, 4);
  memcpy(wire + wire_len, src, len);
  wire_len += len;
}

void tu_hwfifo_read(const volatile void* fifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) fifo;
  (void) access_mode;
  memcpy(dest, wire + wire_len, len);
}

static void spin_watchdog(int sig) {
  (void) sig;
  TEST_FAIL_MESSAGE("driver spun on a register the RAM model never changes");
}

static void set_dma(bool dma) {
  dwc2_ghwcfg2_t hw = {.value = 0};
  hw.num_dev_ep     = DWC2_EP_MAX - 1;
  hw.arch           = dma ? GHWCFG2_ARCH_INTERNAL_DMA : GHWCFG2_ARCH_SLAVE_ONLY;
  test_regs.ghwcfg2 = hw.value;
}

static void open_edpt(uint8_t ep_addr) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = TUSB_XFER_BULK},
    .wMaxPacketSize   = mps,
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, &desc));
}

static void setup(bool dma, uint32_t ghwcfg3) {
  memset(&test_regs, 0, sizeof(test_regs));
  memset(xfer_status, 0, sizeof(xfer_status));
  memset(&_dcd_data, 0, sizeof(_dcd_data));
  memset(wire, 0, sizeof(wire));
  wire_len = inval_end = xfer_len = 0;
  chunks = xfer_events = lock_depth = 0;
  test_regs.ghwcfg3 = ghwcfg3;
  set_dma(dma);
  xfer_status[0][TUSB_DIR_OUT].max_size = CFG_TUD_ENDPOINT0_SIZE;
  xfer_status[0][TUSB_DIR_IN].max_size  = CFG_TUD_ENDPOINT0_SIZE;
  dfifo_device_init(RHPORT);
  open_edpt(EPNUM);
  open_edpt(EPNUM | TUSB_DIR_IN_MASK);
}

void setUp(void) {
  test_watchdog_arm(spin_watchdog, 5);
  mps = MPS;
}

void tearDown(void) {
  test_watchdog_disarm();
}

static void in_interrupt(uint8_t epnum, uint32_t diepint) {
  test_regs.epin[epnum].dtxfsts = 4 * mps / 4;
  test_regs.epin[epnum].diepint = diepint;
  test_regs.daint               = TU_BIT(epnum);
  handle_ep_irq(RHPORT, TUSB_DIR_IN);
}

// The transfer size of an armed endpoint fits both counters and describes a whole chunk
static dwc2_ep_tsize_t armed_chunk(dwc2_dep_t* dep, uint16_t max_packets) {
  const dwc2_ep_tsize_t tsiz = {.value = dep->tsiz};
  TEST_ASSERT_TRUE(edpt_is_enabled(dep));
  TEST_ASSERT_LESS_OR_EQUAL(max_packets, tsiz.packet_count);
  chunks++;
  return tsiz;
}

// Send an IN transfer of len bytes, one completion expected at the end
static void run_in(uint16_t len, bool dma, uint16_t max_packets) {
  const uint8_t ep_addr = EPNUM | TUSB_DIR_IN_MASK;
  dwc2_dep_t* dep = &test_regs.epin[EPNUM];
  test_regs.epin[EPNUM].dtxfsts = 4 * mps / 4;
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, ep_addr, buf, len, false));
  while (xfer_events == 0) {
    dwc2_ep_tsize_t tsiz = armed_chunk(dep, max_packets);
    if (dma) {
      TEST_ASSERT_EQUAL(0, dep->diepdma % 4);
      TEST_ASSERT_EQUAL_UINT32((uint32_t) (uintptr_t) (buf + wire_len), dep->diepdma);
      TEST_ASSERT_EQUAL(tsiz.xfer_size ? tu_div_ceil(tsiz.xfer_size, mps) : 1, tsiz.packet_count);
      memcpy(wire + wire_len, buf + wire_len, tsiz.xfer_size);
      wire_len += tsiz.xfer_size;
    } else {
      while (test_regs.diepempmsk & TU_BIT(EPNUM)) {
        in_interrupt(EPNUM, DIEPINT_TXFE);
      }
      tsiz.value = dep->tsiz;
      TEST_ASSERT_EQUAL(0, tsiz.xfer_size);
    }
    dep->tsiz = 0;
    dep->ctl &= ~EPCTL_EPENA;
    in_interrupt(EPNUM, DIEPINT_XFRC);
  }
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL_HEX8(ep_addr, xfer_ep);
  TEST_ASSERT_EQUAL(len, xfer_len);
  TEST_ASSERT_EQUAL(len, wire_len);
  TEST_ASSERT_EQUAL(0, memcmp(buf, wire, len));
  TEST_ASSERT_FALSE(edpt_is_enabled(dep));
}

static void rx_pop(uint8_t epnum, uint8_t packet_status, uint16_t byte_count) {
  dwc2_grxstsp_t sts = {.value = 0};
  sts.ep_ch_num      = epnum;
  sts.packet_status  = packet_status;
  sts.byte_count     = byte_count;
  test_regs.grxstsp  = sts.value;
  handle_rxflvl_irq(RHPORT);
}

// Receive a transfer armed for len bytes, of which the host sends sent, ending with a short packet when they differ
static void run_out(uint16_t len, uint16_t sent, bool dma, uint16_t max_packets) {
  dwc2_dep_t* dep = &test_regs.epout[EPNUM];
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EPNUM, buf, len, false));
  while (xfer_events == 0) {
    dwc2_ep_tsize_t tsiz = armed_chunk(dep, max_packets);
    TEST_ASSERT_EQUAL(tsiz.xfer_size ? tu_div_ceil(tsiz.xfer_size, mps) : 1, tsiz.packet_count);
    if (dma) {
      TEST_ASSERT_EQUAL(0, dep->doepdma % 4);
      TEST_ASSERT_EQUAL_UINT32((uint32_t) (uintptr_t) (buf + wire_len), dep->doepdma);
    }
    uint16_t bytes = mps;
    while (tsiz.packet_count > 0 && bytes == mps) {
      bytes = tu_min16(mps, (uint16_t) (sent - wire_len));
      if (dma) {
        memcpy(buf + wire_len, wire + wire_len, bytes);
      } else {
        rx_pop(EPNUM, GRXSTS_PKTSTS_RX_DATA, bytes);
      }
      wire_len += bytes;
      tsiz.packet_count--;
      tsiz.xfer_size -= bytes;
    }
    dep->tsiz = tsiz.value;
    dep->ctl &= ~EPCTL_EPENA;
    if (dma) {
      dep->doepint    = DOEPINT_XFRC;
      test_regs.daint = TU_BIT(DAINT_OEPINT_Pos + EPNUM);
      handle_ep_irq(RHPORT, TUSB_DIR_OUT);
    } else {
      rx_pop(EPNUM, GRXSTS_PKTSTS_RX_COMPLETE, 0);
    }
  }
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL_HEX8(EPNUM, xfer_ep);
  TEST_ASSERT_EQUAL(sent, xfer_len);
  TEST_ASSERT_EQUAL(sent, wire_len);
  TEST_ASSERT_EQUAL(0, memcmp(wire, buf, sent));
  TEST_ASSERT_FALSE(edpt_is_enabled(dep));
  if (dma && len > 0) {
    TEST_ASSERT_EQUAL(sent, inval_end); // not past what was received
  }
}

static void fill(uint8_t* p) {
  for (uint32_t i = 0; i < sizeof(buf); i++) {
    p[i] = (uint8_t) (i ^ (i >> 8));
  }
}

static const uint16_t lengths[] = {
  0,        1,            MPS,          MPS + 1,          15 * MPS,     16 * MPS,
  CHUNK_S3, CHUNK_S3 + 1, 8192,         8704,             16384,        2 * CHUNK_S3,   2 * CHUNK_S3 + MPS,
  32768,    65535
};

static unsigned chunk_count(uint16_t len, uint32_t chunk) {
  return len == 0 ? 1u : (unsigned) tu_div_ceil(len, chunk);
}

void test_in_is_split_to_the_packet_counter(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(lengths); i++) {
      setup(dma, GHWCFG3_S3);
      fill(buf);
      run_in(lengths[i], dma, PACKETS_S3);
      TEST_ASSERT_EQUAL(chunk_count(lengths[i], CHUNK_S3), chunks);
    }
  }
}

void test_out_is_split_to_the_packet_counter(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(lengths); i++) {
      setup(dma, GHWCFG3_S3);
      fill(wire);
      memset(buf, 0, sizeof(buf));
      run_out(lengths[i], lengths[i], dma, PACKETS_S3);
      TEST_ASSERT_EQUAL(chunk_count(lengths[i], CHUNK_S3), chunks);
    }
  }
}

// A short packet ends the transfer in any chunk and at any packet of it, a zero-length one included
void test_out_short_packet_ends_a_split_transfer(void) {
  static const uint16_t sent[] = {
    0, 31, MPS, CHUNK_S3 - MPS, CHUNK_S3 - 1, CHUNK_S3, CHUNK_S3 + 5, 2 * CHUNK_S3 - MPS, 2 * CHUNK_S3, 32768 - 1
  };
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(sent); i++) {
      setup(dma, GHWCFG3_S3);
      fill(wire);
      memset(buf, 0, sizeof(buf));
      run_out(32768, sent[i], dma, PACKETS_S3);
    }
  }
}

void test_wide_counters_take_one_chunk(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    setup(dma, GHWCFG3_WIDE);
    fill(buf);
    run_in(PACKETS_WIDE * MPS, dma, PACKETS_WIDE);
    TEST_ASSERT_EQUAL(1, chunks);
    setup(dma, GHWCFG3_WIDE);
    fill(buf);
    run_in(65535, dma, PACKETS_WIDE);
    TEST_ASSERT_EQUAL(2, chunks);
  }
}

// A chunk ends DWORD aligned also when a packet does not, for the DMA address of the next one
void test_chunks_are_dword_aligned_whatever_the_packet_size(void) {
  static const uint16_t sizes[] = {1, 2, 7, 62, 63};
  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    for (unsigned wide = 0; wide < 2; wide++) {
      const uint16_t max_packets = wide ? PACKETS_WIDE : PACKETS_S3;
      const uint16_t len         = (uint16_t) tu_min32(2u * max_packets * sizes[i] + 1u, UINT16_MAX);
      for (unsigned dma = 0; dma < 2; dma++) {
        mps = sizes[i];
        setup(dma, wide ? GHWCFG3_WIDE : GHWCFG3_S3);
        fill(buf);
        run_in(len, dma, max_packets);
        TEST_ASSERT_GREATER_THAN(1, chunks);
        setup(dma, wide ? GHWCFG3_WIDE : GHWCFG3_S3);
        fill(wire);
        run_out(len, len, dma, max_packets);
        TEST_ASSERT_GREATER_THAN(1, chunks);
      }
    }
  }
}

// The completion of a chunk that a stall overtook reports what was transferred and does not enable the endpoint again.
// usbd_edpt_abort() is a stall and its clear with this driver.
static void stall_during_chunk(uint8_t ep_addr, bool dma, unsigned chunk) {
  const uint8_t  dir = tu_edpt_dir(ep_addr);
  dwc2_dep_t*    dep = &test_regs.ep[dir == TUSB_DIR_IN ? 0 : 1][EPNUM];
  setup(dma, GHWCFG3_S3);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, ep_addr, buf, 2 * CHUNK_S3 + MPS, false));
  for (unsigned i = 1; i <= chunk; i++) {
    TEST_ASSERT_TRUE(edpt_is_enabled(dep));
    TEST_ASSERT_EQUAL(0, xfer_events);
    dep->tsiz = 0; // all of the chunk is on the bus
    dep->ctl &= ~EPCTL_EPENA;
    test_regs.diepempmsk = 0;
    if (i == chunk) {
      // the task is ahead of the completion interrupt
      dcd_edpt_stall(RHPORT, ep_addr);
      TEST_ASSERT_BITS_HIGH(EPCTL_STALL, dep->ctl);
      dcd_edpt_clear_stall(RHPORT, ep_addr);
    }
    if (dir == TUSB_DIR_IN) {
      in_interrupt(EPNUM, DIEPINT_XFRC);
    } else if (dma) {
      dep->doepint    = DOEPINT_XFRC;
      test_regs.daint = TU_BIT(DAINT_OEPINT_Pos + EPNUM);
      handle_ep_irq(RHPORT, TUSB_DIR_OUT);
    } else {
      for (unsigned packet = 0; packet < PACKETS_S3; packet++) {
        rx_pop(EPNUM, GRXSTS_PKTSTS_RX_DATA, MPS);
      }
      rx_pop(EPNUM, GRXSTS_PKTSTS_RX_COMPLETE, 0);
    }
  }
  TEST_ASSERT_FALSE(edpt_is_enabled(dep));
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL(chunk * CHUNK_S3, xfer_len);
}

void test_stall_drops_the_chunks_left(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    for (unsigned chunk = 1; chunk <= 2; chunk++) {
      stall_during_chunk(EPNUM | TUSB_DIR_IN_MASK, dma, chunk);
      stall_during_chunk(EPNUM, dma, chunk);
    }
  }
}

// On a multi-core MCU the stall can come between the packets of a chunk and a short one: each drops the pending bytes,
// and the length counts neither twice
void test_stall_before_a_short_packet(void) {
  setup(false, GHWCFG3_S3);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EPNUM, buf, 2 * CHUNK_S3, false));
  rx_pop(EPNUM, GRXSTS_PKTSTS_RX_DATA, MPS);
  test_regs.epout[EPNUM].ctl &= ~EPCTL_EPENA;
  dcd_edpt_stall(RHPORT, EPNUM);
  rx_pop(EPNUM, GRXSTS_PKTSTS_RX_DATA, 5);
  rx_pop(EPNUM, GRXSTS_PKTSTS_RX_COMPLETE, 0);
  TEST_ASSERT_EQUAL(1, xfer_events);
  TEST_ASSERT_EQUAL(MPS + 5, xfer_len);
}

// EP0 takes one packet at a time
void test_ep0_one_packet_per_chunk(void) {
  for (unsigned dma = 0; dma < 2; dma++) {
    setup(dma, GHWCFG3_S3);
    fill(buf);
    test_regs.epin[0].dtxfsts = 4 * MPS / 4;
    TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 150, false));
    uint16_t offset = 0;
    static const uint8_t packets[] = {64, 64, 22};
    for (size_t i = 0; i < TU_ARRAY_SIZE(packets); i++) {
      dwc2_ep_tsize_t tsiz = {.value = test_regs.epin[0].tsiz};
      TEST_ASSERT_EQUAL(1, tsiz.packet_count);
      if (dma) {
        TEST_ASSERT_EQUAL(packets[i], tsiz.xfer_size);
        TEST_ASSERT_EQUAL_UINT32((uint32_t) (uintptr_t) (buf + offset), test_regs.epin[0].diepdma);
      } else {
        TEST_ASSERT_EQUAL(offset + packets[i], wire_len);
      }
      TEST_ASSERT_EQUAL(0, xfer_events);
      offset += packets[i];
      in_interrupt(0, DIEPINT_XFRC);
    }
    TEST_ASSERT_EQUAL(1, xfer_events);
    TEST_ASSERT_EQUAL(150, xfer_len);
  }
}

// A short EP0 OUT packet ends the transfer in any chunk
void test_ep0_out_short_packet_ends_the_transfer(void) {
  static const uint16_t sent[] = {0, 10, MPS, MPS + 10, 2 * MPS, 2 * MPS + 22};
  dwc2_dep_t* dep = &test_regs.epout[0];
  for (unsigned dma = 0; dma < 2; dma++) {
    for (size_t i = 0; i < TU_ARRAY_SIZE(sent); i++) {
      setup(dma, GHWCFG3_S3);
      fill(wire);
      memset(buf, 0, sizeof(buf));
      TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0, buf, 2 * MPS + 22, false));
      while (xfer_events == 0) {
        dwc2_ep_tsize_t tsiz = armed_chunk(dep, 1);
        const uint16_t bytes = tu_min16(MPS, (uint16_t) (sent[i] - wire_len));
        TEST_ASSERT_EQUAL(tu_min32(MPS, 2 * MPS + 22 - wire_len), tsiz.xfer_size);
        tsiz.xfer_size -= bytes;
        dep->tsiz = tsiz.value;
        dep->ctl &= ~EPCTL_EPENA;
        if (dma) {
          memcpy(buf + wire_len, wire + wire_len, bytes);
          dep->doepdma += bytes;
          dep->doepint    = DOEPINT_XFRC;
          test_regs.daint = TU_BIT(DAINT_OEPINT_Pos);
          wire_len += bytes;
          handle_ep_irq(RHPORT, TUSB_DIR_OUT);
        } else {
          rx_pop(0, GRXSTS_PKTSTS_RX_DATA, bytes);
          wire_len += bytes;
          rx_pop(0, GRXSTS_PKTSTS_RX_COMPLETE, 0);
        }
      }
      TEST_ASSERT_EQUAL(1, xfer_events);
      TEST_ASSERT_EQUAL(sent[i], xfer_len);
      TEST_ASSERT_EQUAL(sent[i], wire_len);
      TEST_ASSERT_EQUAL(0, memcmp(wire, buf, sent[i]));
    }
  }
}
