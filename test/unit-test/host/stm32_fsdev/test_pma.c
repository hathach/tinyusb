// SPDX-License-Identifier: MIT
// Packet memory allocation of the fsdev device driver across the ways an endpoint can be opened again.
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The driver masks the USB interrupt through these, so an interrupt can be injected around a masked section
#include "stm32f0xx.h"
static void test_irq_mask(IRQn_Type irq);
static void test_irq_unmask(IRQn_Type irq);
#define NVIC_DisableIRQ test_irq_mask
#define NVIC_EnableIRQ  test_irq_unmask

#include "fsdev_test.h"

typedef enum {
  RESET_NONE,
  RESET_BEFORE_MASK,  // last moment before the driver masks the interrupt
  RESET_WHILE_MASKED  // held pending, taken when the driver unmasks it
} reset_point_t;

static reset_point_t reset_point;
static bool          irq_masked;

static void inject_reset(reset_point_t at) {
  if (reset_point == at) {
    reset_point = RESET_NONE;
    handle_bus_reset(0);
  }
}

static void test_irq_mask(IRQn_Type irq) {
  (void) irq;
  inject_reset(RESET_BEFORE_MASK);
  irq_masked = true;
}

static void test_irq_unmask(IRQn_Type irq) {
  (void) irq;
  irq_masked = false;
  inject_reset(RESET_WHILE_MASKED);
}

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

void tu_hwfifo_read(const volatile void *hwfifo, uint8_t *dest, uint16_t len, const tu_hwfifo_access_t *access_mode) {
  (void) hwfifo;
  (void) dest;
  (void) len;
  (void) access_mode;
}

static uint8_t pma_owner[CFG_TUSB_FSDEV_PMA_SIZE];

// Buffers claimed so far belong to one configuration: none may overlap or leave the PMA
static void claim_reset(void) {
  memset(pma_owner, 0, sizeof(pma_owner));
  memset(pma_owner, 0xff, FSDEV_BTABLE_BASE + 8 * FSDEV_EP_COUNT);
}

static void claim(uint32_t addr, uint16_t len) {
  assert(addr + len <= CFG_TUSB_FSDEV_PMA_SIZE);
  for (uint32_t i = addr; i < addr + len; i++) {
    assert(pma_owner[i] == 0);
    pma_owner[i] = 1;
  }
}

static void claim_ep0(void) {
  claim_reset();
  claim(btable_get_addr(0, BTABLE_BUF_TX), CFG_TUD_ENDPOINT0_SIZE);
  claim(btable_get_addr(0, BTABLE_BUF_RX), CFG_TUD_ENDPOINT0_SIZE);
}

static tusb_desc_endpoint_t ep_desc(uint8_t ep_addr, uint8_t xfer, uint16_t mps) {
  tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = xfer},
    .wMaxPacketSize   = mps,
    .bInterval        = 1
  };
  return desc;
}

static uint32_t open_ep(uint8_t ep_addr, uint8_t xfer, uint16_t mps) {
  const tusb_desc_endpoint_t desc = ep_desc(ep_addr, xfer, mps);
  assert(dcd_edpt_open(0, &desc));
  assert(!irq_masked);
  const uint8_t dir = tu_edpt_dir(ep_addr);
  return btable_get_addr(xfer_ctl_ptr(tu_edpt_number(ep_addr), dir)->ep_idx,
                         dir == TUSB_DIR_IN ? BTABLE_BUF_TX : BTABLE_BUF_RX);
}

static void alloc_iso(uint8_t ep_addr, uint16_t largest, uint32_t addr[2]) {
  assert(dcd_edpt_iso_alloc(0, ep_addr, largest));
  assert(!irq_masked);
  const uint8_t ep_idx = xfer_ctl_ptr(tu_edpt_number(ep_addr), tu_edpt_dir(ep_addr))->ep_idx;
  addr[0] = btable_get_addr(ep_idx, 0);
  addr[1] = btable_get_addr(ep_idx, 1);
}

static void claim_iso(const uint32_t addr[2], uint16_t len) {
  claim(addr[0], len);
#if CFG_TUD_FSDEV_DOUBLE_BUFFERED_ISO_EP
  claim(addr[1], len);
#else
  assert(addr[0] == addr[1]);
#endif
}

// 1024 bytes less the buffer table and EP0 leave 832: these endpoints take more than half of it
#define ISO_LEN (CFG_TUD_FSDEV_DOUBLE_BUFFERED_ISO_EP ? 128 : 256)

static void open_config(void) {
  uint32_t iso[2];
  claim_ep0();
  claim(open_ep(0x81, TUSB_XFER_INTERRUPT, 16), 16);
  claim(open_ep(0x02, TUSB_XFER_BULK, 64), 64);
  claim(open_ep(0x82, TUSB_XFER_BULK, 64), 64);
  claim(open_ep(0x03, TUSB_XFER_BULK, 64), 64);
  alloc_iso(0x84, ISO_LEN, iso);
  claim_iso(iso, ISO_LEN);
}

// SET_INTERFACE opens a bulk streaming endpoint again each time (video class) and activates an isochronous one, with no
// close in between
static void test_reopen_in_configuration(void) {
  uint32_t iso[2];
  uint32_t iso_again[2];
  dcd_init(0, NULL);
  claim_ep0();
  const uint32_t small = open_ep(0x81, TUSB_XFER_BULK, 16);
  claim(small, 16);
  claim(open_ep(0x02, TUSB_XFER_BULK, 64), 64);
  alloc_iso(0x83, ISO_LEN, iso);
  claim_iso(iso, ISO_LEN);
  assert(open_ep(0x81, TUSB_XFER_BULK, 16) == small);
  const uint32_t large = open_ep(0x81, TUSB_XFER_BULK, 64); // does not fit in the first buffer
  claim(large, 64);

  for (unsigned i = 0; i < 32; i++) {
    assert(open_ep(0x81, TUSB_XFER_BULK, (i & 1) ? 32 : 64) == large);

    const tusb_desc_endpoint_t desc = ep_desc(0x83, TUSB_XFER_ISOCHRONOUS, (i & 1) ? 32 : ISO_LEN);
    assert(dcd_edpt_iso_activate(0, &desc));
    alloc_iso(0x83, ISO_LEN, iso_again);
    assert(memcmp(iso, iso_again, sizeof(iso)) == 0);
  }
  claim(open_ep(0x04, TUSB_XFER_BULK, 64), 64);
}

// usbd calls dcd_edpt_close_all() only when a configuration is active: neither after a bus reset nor after a
// configuration that failed to open
static void test_configuration_repeated_without_close(void) {
  dcd_init(0, NULL);
  for (unsigned i = 0; i < 8; i++) {
    open_config();
  }
}

// The reset lands after the first endpoints: the task opens the rest, then the host configures again
static void test_bus_reset_during_configuration(void) {
  dcd_init(0, NULL);
  for (unsigned i = 0; i < 4; i++) {
    (void) open_ep(0x81, TUSB_XFER_INTERRUPT, 16);
    (void) open_ep(0x02, TUSB_XFER_BULK, 64);
    handle_bus_reset(0);
    uint32_t iso[2];
    (void) open_ep(0x82, TUSB_XFER_BULK, 64);
    (void) open_ep(0x03, TUSB_XFER_BULK, 64);
    alloc_iso(0x84, ISO_LEN, iso);

    open_config();
    dcd_edpt_close_all(0);
  }
}

// The reset lands inside one open: the endpoint it frees must not leave its buffer to the next owner of the slot
static void test_bus_reset_inside_open(void) {
  for (unsigned iso_open = 0; iso_open < 2; iso_open++) {
    for (reset_point_t at = RESET_BEFORE_MASK; at <= RESET_WHILE_MASKED; at++) {
      uint32_t iso[2];
      dcd_init(0, NULL);
      reset_point = at;
      if (iso_open) {
        alloc_iso(0x83, 64, iso);
      } else {
        (void) open_ep(0x81, TUSB_XFER_BULK, 64);
      }
      assert(reset_point == RESET_NONE);

      claim_ep0();
      alloc_iso(0x84, 64, iso);
      claim_iso(iso, 64);
      claim(open_ep(0x81, TUSB_XFER_BULK, 64), 64);
      claim(open_ep(0x02, TUSB_XFER_BULK, 64), 64);
    }
  }
}

static void test_refused_open_leaves_interrupt_enabled(void) {
  dcd_init(0, NULL);
  const tusb_desc_endpoint_t desc = ep_desc(0x81, TUSB_XFER_ISOCHRONOUS, 64);
  assert(!dcd_edpt_open(0, &desc)); // isochronous endpoints use alloc and activate
  assert(!irq_masked);
}

// IN and OUT of one endpoint number need a slot each when their types differ, so slots run out before endpoint numbers
static void test_out_of_slots_is_refused(void) {
  dcd_init(0, NULL);
  claim_ep0();
  for (uint8_t ep = 1; ep < FSDEV_EP_COUNT; ep++) {
    claim(open_ep(ep, TUSB_XFER_BULK, 16), 16);
  }

  uint32_t regs[TU_ARRAY_SIZE(test_usb_regs)];
  uint32_t pma[TU_ARRAY_SIZE(test_pma)]; // the buffer table is in it
  xfer_ctl_t xfer[CFG_TUD_ENDPPOINT_MAX][2];
  const uint16_t buf_ptr = ep_buf_ptr;
  memcpy(regs, test_usb_regs, sizeof(regs));
  memcpy(pma, test_pma, sizeof(pma));
  memcpy(xfer, xfer_status, sizeof(xfer));

  const tusb_desc_endpoint_t desc = ep_desc(0x81, TUSB_XFER_INTERRUPT, 16);
  for (unsigned iso = 0; iso < 2; iso++) {
    assert(!(iso ? dcd_edpt_iso_alloc(0, 0x82, 64) : dcd_edpt_open(0, &desc)));
    assert(!irq_masked);
    assert(memcmp(regs, test_usb_regs, sizeof(regs)) == 0);
    assert(memcmp(pma, test_pma, sizeof(pma)) == 0);
    assert(memcmp(xfer, xfer_status, sizeof(xfer)) == 0);
    assert(ep_buf_ptr == buf_ptr);
  }
}

// Everything but EP0 is free after close_all, and nothing of the old configuration is reused
static void test_other_configuration_after_close(void) {
  dcd_init(0, NULL);
  open_config();
  dcd_edpt_close_all(0);
  claim_ep0();
  for (uint8_t ep = 1; ep <= 6; ep++) {
    claim(open_ep(ep, TUSB_XFER_BULK, 64), 64);
    claim(open_ep(ep | TUSB_DIR_IN_MASK, TUSB_XFER_BULK, 64), 64);
  }
  claim(open_ep(0x07, TUSB_XFER_INTERRUPT, 64), 64); // 13 * 64 = 832: the PMA is full
  dcd_edpt_close_all(0);
  open_config();
}

int main(void) {
  test_reopen_in_configuration();
  test_configuration_repeated_without_close();
  test_bus_reset_during_configuration();
  test_bus_reset_inside_open();
  test_refused_open_leaves_interrupt_enabled();
  test_out_of_slots_is_refused();
  test_other_configuration_after_close();
  printf("stm32_fsdev pma: ok\n");
  return 0;
}
