// SPDX-License-Identifier: MIT
// nRF5340 errata 167 (#4073): the bytes moved by USBD EasyDMA must add up to an even number whenever USBD is disabled.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/nordic/nrf5x/dcd_nrf5x.c"

NRF_USBD_Type test_usbd;
SCB_Type test_scb;
uint32_t SystemCoreClock = 100000;

enum { WAKE_STEPS = 13 }; // register accesses to leave Low Power: SystemCoreClock / 10000 polls are too few

static unsigned access_count; // of the registers
static unsigned dma_count;
static uint32_t dma_bytes; // moved since power-on
static bool dma_stuck;     // DMAs never end
static bool wake_stuck;    // Low Power is never left
static bool pullup_left;   // the pull-up was still on when USBD was disabled

// EVENTCAUSE is write-1-to-clear: its unused bit 31 is kept set, so a value without it was written by the driver
#define EVENTCAUSE_READ TU_BIT(31)
static uint32_t eventcause;

static void dma_step(volatile uint32_t *task, test_usbd_ep_t *ep, volatile uint32_t *event_end, bool ends) {
  if (*task) {
    *task = 0;
    dma_count++;
    if (ends) {
      dma_bytes += ep->MAXCNT;
      ep->AMOUNT = ep->MAXCNT;
      *event_end = 1;
    }
  }
}

void test_hw_step(void) {
  static bool enabled, low_power;
  static unsigned wake_steps;
  static uint32_t pullup;

  access_count++;

  // USBPULLUP cannot be written in Low Power
  if (low_power) {
    test_usbd.USBPULLUP = pullup;
  }
  pullup = test_usbd.USBPULLUP;
  if (enabled && !test_usbd.ENABLE) {
    pullup_left         = pullup;
    test_usbd.USBPULLUP = 0;
  }

  if (!(test_usbd.EVENTCAUSE & EVENTCAUSE_READ)) {
    eventcause &= ~test_usbd.EVENTCAUSE;
  }

  if (!enabled && test_usbd.ENABLE) {
    eventcause |= USBD_EVENTCAUSE_READY_Msk;
    low_power = false;
  }
  enabled = test_usbd.ENABLE;

  if (test_usbd.LOWPOWER) {
    low_power  = true;
    wake_steps = WAKE_STEPS;
  } else if (low_power && !wake_stuck && --wake_steps == 0) {
    low_power = false;
    eventcause |= USBD_EVENTCAUSE_USBWUALLOWED_Msk;
  }
  test_usbd.EVENTCAUSE = eventcause | EVENTCAUSE_READ;

  // a DMA started before Low Power is left never ends
  bool const ends = !dma_stuck && !low_power;
  for (uint8_t i = 0; i < 8; i++) {
    dma_step(&test_usbd.TASKS_STARTEPIN[i], &test_usbd.EPIN[i], &test_usbd.EVENTS_ENDEPIN[i], ends);
    dma_step(&test_usbd.TASKS_STARTEPOUT[i], &test_usbd.EPOUT[i], &test_usbd.EVENTS_ENDEPOUT[i], ends);
  }
  dma_step(&test_usbd.TASKS_STARTISOOUT, &test_usbd.ISOOUT, &test_usbd.EVENTS_ENDISOOUT, ends);
}

void dcd_event_handler(dcd_event_t const *event, bool in_isr) { (void) event; (void) in_isr; }
bool tud_inited(void) { return true; }
void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) { (void) in_isr; }

static void plug(void) {
  tusb_hal_nrf_power_event(0); // detected
  tusb_hal_nrf_power_event(2); // ready
  assert(test_usbd.ENABLE);
  bus_reset_isr();
  test_usbd.INTEN = EDPT_END_ALL_MASK;
  dma_count = 0;
}

static void unplug(void) {
  tusb_hal_nrf_power_event(1);
  assert(!test_usbd.ENABLE);
  test_hw_step();
}

static uint8_t buf[64];

static void send(uint16_t len) {
  _dcd.xfer[1][TUSB_DIR_IN].mps = 64;
  assert(dcd_edpt_xfer(0, 0x81, buf, len, false));
  dcd_int_handler(0); // starts the DMA
}

// A packet of len bytes already waits in the endpoint
static void receive(uint8_t epnum, uint16_t len) {
  if (epnum == EP_ISO_NUM) {
    test_usbd.SIZE.ISOOUT = len;
  } else {
    test_usbd.SIZE.EPOUT[epnum] = len;
  }
  _dcd.xfer[epnum][TUSB_DIR_OUT].mps           = 64;
  _dcd.xfer[epnum][TUSB_DIR_OUT].data_received = true;
  assert(dcd_edpt_xfer(0, epnum, buf, sizeof(buf), false));
  dcd_int_handler(0); // starts the DMA
}

static void suspend(void) {
  test_usbd.LOWPOWER = 1;
  test_hw_step();
}

// A fresh power-on that has moved an even number of bytes
static void start(void) {
  assert(dma_bytes % 2 == 0 && dma_moved_bytes % 2 == 0);
  dma_stuck = wake_stuck = false;
  plug();
}

int main(void) {
  // even: nothing to add
  start();
  send(8);
  dcd_int_handler(0);
  unplug();
  assert(dma_count == 1);

  // odd
  start();
  send(13);
  dcd_int_handler(0);
  unplug();
  assert(dma_count == 2 && dma_bytes % 2 == 0);

  // OUT counts too, from its own AMOUNT: the other endpoints' hold an even number
  start();
  send(8);
  dcd_int_handler(0);
  receive(1, 13);
  dcd_int_handler(0);
  unplug();
  assert(dma_count == 3 && dma_bytes % 2 == 0);

  // as does ISO OUT
  start();
  receive(1, 8);
  dcd_int_handler(0);
  receive(EP_ISO_NUM, 13);
  dcd_int_handler(0);
  unplug();
  assert(dma_count == 3 && dma_bytes % 2 == 0);

  // odd IN and odd OUT add up to even
  start();
  send(13);
  dcd_int_handler(0);
  receive(1, 13);
  dcd_int_handler(0);
  unplug();
  assert(dma_count == 2 && dma_bytes % 2 == 0);

  // the last DMA's END not yet handled by the ISR
  start();
  send(13);
  unplug();
  assert(dma_count == 2 && dma_bytes % 2 == 0);

  // unplugged while suspended
  start();
  send(13);
  dcd_int_handler(0);
  suspend();
  unplug();
  assert(dma_count == 2 && dma_bytes % 2 == 0 && !pullup_left);

  // a DMA that never ends keeps the channel, so no second one may start, and it moved nothing to make even
  start();
  dma_stuck = true;
  send(13);
  SystemCoreClock = 64000000;
  access_count    = 0;
  unplug();
  assert(access_count > 128 && access_count < 200); // 128 scans of the END events, about 1 ms
  SystemCoreClock = 100000;
  assert(dma_count == 1);
  dma_stuck = false;
  plug();
  send(8);
  dcd_int_handler(0);
  unplug();
  assert(dma_count == 1 && dma_bytes % 2 == 0);

  // a dummy DMA that never ends leaves the count odd: the next disable tries again
  start();
  send(13);
  dcd_int_handler(0);
  dma_stuck = true;
  unplug();
  assert(dma_count == 2 && dma_bytes % 2 == 1);
  dma_stuck = false;
  plug();
  unplug();
  assert(dma_count == 1 && dma_bytes % 2 == 0);

  // so does a wake-up that never comes, and no DMA starts in Low Power
  start();
  send(13);
  dcd_int_handler(0);
  suspend();
  wake_stuck = true;
  unplug();
  assert(dma_count == 1 && dma_bytes % 2 == 1);
  wake_stuck = false;
  plug();
  unplug();
  assert(dma_count == 1 && dma_bytes % 2 == 0);

  printf("nrf5x errata 167: ok\n");
  return 0;
}
