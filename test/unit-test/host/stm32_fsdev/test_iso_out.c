// SPDX-License-Identifier: MIT
// Isochronous OUT of the fsdev device driver on a RAM register block and PMA, with the next transfer armed inside the
// completion event, as the audio class does from its xfer_isr().
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/st/stm32_fsdev/fsdev_common.c"
#include "portable/st/stm32_fsdev/dcd_stm32_fsdev.c"

#define EP_OUT  0x01
#define EP_SIZE 192

uint32_t test_usb_regs[0x60 / 4];
uint32_t test_pma[1024 / 4];

static uint8_t  xfer_buf[EP_SIZE];
static uint32_t xferred_len;
static unsigned xfer_events;

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  assert(event->event_id == DCD_EVENT_XFER_COMPLETE);
  xfer_events++;
  xferred_len = event->xfer_complete.len;
  assert(dcd_edpt_xfer(0, EP_OUT, xfer_buf, EP_SIZE, in_isr));
}

void tu_hwfifo_read(const volatile void *hwfifo, uint8_t *dest, uint16_t len, const tu_hwfifo_access_t *access_mode) {
  (void) access_mode;
  memcpy(dest, (const void *) (uintptr_t) hwfifo, len);
}

void tu_hwfifo_write(volatile void *hwfifo, const uint8_t *src, uint16_t len, const tu_hwfifo_access_t *access_mode) {
  (void) access_mode;
  memcpy((void *) (uintptr_t) hwfifo, src, len);
}

uint16_t tu_fifo_read_n_access_mode(tu_fifo_t *f, void *buffer, uint16_t n, const tu_hwfifo_access_t *access_mode) {
  (void) f;
  (void) buffer;
  (void) access_mode;
  assert(false);
  return n;
}

uint16_t tu_fifo_write_n_access_mode(tu_fifo_t *f, const void *data, uint16_t n,
                                     const tu_hwfifo_access_t *access_mode) {
  (void) f;
  (void) data;
  (void) access_mode;
  assert(false);
  return n;
}

int main(void) {
  const tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = EP_OUT,
    .bmAttributes     = {.xfer = TUSB_XFER_ISOCHRONOUS},
    .wMaxPacketSize   = EP_SIZE,
    .bInterval        = 1,
  };

  dcd_init(0, NULL);
  assert(dcd_edpt_iso_alloc(0, EP_OUT, EP_SIZE));
  assert(dcd_edpt_iso_activate(0, &desc_ep));
  assert(dcd_edpt_xfer(0, EP_OUT, xfer_buf, EP_SIZE, false));

  const uint8_t ep_id = xfer_ctl_ptr(tu_edpt_number(EP_OUT), TUSB_DIR_OUT)->ep_idx;
  for (uint8_t i = 1; i <= 4; i++) {
    // Both buffers of the double-buffered endpoint hold the packet, so it does not matter which one the driver reads
    const uint16_t len = (i == 4) ? EP_SIZE / 2 : EP_SIZE;
    uint8_t        packet[EP_SIZE];
    memset(packet, i, sizeof(packet));
    for (uint8_t buf_id = 0; buf_id < 2; buf_id++) {
      memcpy((void *) (uintptr_t) PMA_BUF_AT((uint16_t) btable_get_addr(ep_id, buf_id)), packet, len);
      const uint16_t count                    = FSDEV_BTABLE->ep16[ep_id][buf_id].count;
      FSDEV_BTABLE->ep16[ep_id][buf_id].count = (uint16_t) ((count & ~0x3FFu) | len);
    }

    memset(xfer_buf, 0, sizeof(xfer_buf));
    handle_ctr_rx(ep_id);
    assert(xfer_events == i);
    assert(xferred_len == len);
    assert(memcmp(xfer_buf, packet, len) == 0);
  }

  printf("stm32_fsdev iso out: ok\n");
  return 0;
}
