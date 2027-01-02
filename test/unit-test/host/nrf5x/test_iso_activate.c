// SPDX-License-Identifier: MIT
// dcd_edpt_iso_activate() on an endpoint whose EasyDMA is running (#4529 item 3): the class reuses the buffer as soon
// as it returns, so the DMA must be over by then, and no other one may run while EPOUTEN is read and written back.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/nordic/nrf5x/dcd_nrf5x.c"

NRF_USBD_Type test_usbd;
SCB_Type test_scb;
uint32_t SystemCoreClock = 100000;

enum { DMA_STEPS = 100 }; // register accesses a DMA takes

static unsigned           dma_steps_left;
static volatile uint32_t *dma_end;
static uint32_t           epouten; // hidden by a running DMA
static bool               irq_pending;
static unsigned           xfer_events;

static void hw_dma_start(volatile uint32_t *task, volatile uint32_t *end) {
  *task             = 0;
  dma_end           = end;
  dma_steps_left    = DMA_STEPS;
  epouten           = test_usbd.EPOUTEN;
  test_usbd.EPOUTEN = 0; // what a read during the DMA returns: the enabled endpoints are lost
}

void test_hw_step(void) {
  if (test_usbd.TASKS_STARTISOOUT) {
    hw_dma_start(&test_usbd.TASKS_STARTISOOUT, &test_usbd.EVENTS_ENDISOOUT);
  } else if (test_usbd.TASKS_STARTEPIN[1]) {
    hw_dma_start(&test_usbd.TASKS_STARTEPIN[1], &test_usbd.EVENTS_ENDEPIN[1]);
  } else if (dma_steps_left > 0 && --dma_steps_left == 0) {
    *dma_end = 1;
    if (test_usbd.EPOUTEN == 0) { // else the driver wrote it meanwhile
      test_usbd.EPOUTEN = epouten;
    }
  }
}

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
  }
}
bool tud_inited(void) { return true; }
void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
  if (irq_pending) {
    irq_pending = false;
    dcd_int_handler(0);
  }
}

static uint8_t buf[192];
static const tusb_desc_endpoint_t desc_iso_out = {
  .bLength          = sizeof(tusb_desc_endpoint_t),
  .bDescriptorType  = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = EP_ISO_NUM,
  .bmAttributes     = { .xfer = TUSB_XFER_ISOCHRONOUS },
  .wMaxPacketSize   = sizeof(buf),
};

// Arm the endpoint and let the ISR start the DMA of a received packet
static void start_dma(void) {
  assert(dcd_edpt_iso_activate(0, &desc_iso_out));
  assert(dcd_edpt_xfer(0, EP_ISO_NUM, buf, sizeof(buf), false));
  test_usbd.SIZE.ISOOUT = sizeof(buf);
  test_usbd.EVENTS_SOF  = 1;
  dcd_int_handler(0);
  assert(_dcd.dma_running && !test_usbd.EVENTS_ENDISOOUT);
}

int main(void) {
  test_usbd.ENABLE = 1;
  bus_reset_isr();
  test_usbd.INTEN = EDPT_END_ALL_MASK | USBD_INTEN_SOF_Msk;

  start_dma();
  assert(dcd_edpt_iso_activate(0, &desc_iso_out));
  assert(test_usbd.EVENTS_ENDISOOUT); // the PS allows the buffer to be accessed from here

  // the retired transfer reports nothing, and the channel is free for the next one
  dcd_int_handler(0);
  assert(xfer_events == 0 && !_dcd.dma_running);

  // another endpoint's DMA starts as soon as the lock is released: no enabled endpoint is lost
  start_dma();
  assert(dcd_edpt_xfer(0, TUSB_DIR_IN_MASK | 1, buf, 64, false));
  irq_pending = true;
  assert(dcd_edpt_iso_activate(0, &desc_iso_out));
  assert(!irq_pending && _dcd.dma_running);
  while (!test_usbd.EVENTS_ENDEPIN[1]) {
    test_hw_step();
  }
  assert(test_usbd.EPOUTEN == (USBD_EPOUTEN_ISOOUT_Msk | 1u));
  dcd_int_handler(0);
  assert(!_dcd.dma_running);

  // a DMA a bus reset may have aborted never ends: do not wait for it
  start_dma();
  test_hw_step();
  dma_steps_left = 0;
  bus_reset_isr();
  assert(dcd_edpt_iso_activate(0, &desc_iso_out));

  printf("nrf5x iso activate: ok\n");
  return 0;
}
