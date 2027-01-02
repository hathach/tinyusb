// SPDX-License-Identifier: MIT
// nRF ACKs one OUT packet with no transfer armed (#4212): one from before a halt, an abort or a new configuration must
// not reach the next transfer.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/nordic/nrf5x/dcd_nrf5x.c"

NRF_USBD_Type test_usbd;
SCB_Type      test_scb;
uint32_t      SystemCoreClock = 100000;

enum {
  EP_OUT  = 0x01,
  EP_OUT2 = 0x02
};
static uint8_t buf[64];


// EPDATASTATUS is write 1 to clear. Reserved bits 24-31 differ at every access, so that writing back a value read
// before is seen as a write too.
static uint32_t epdata_pending, epdata_shown;
void test_hw_step(void) {
  static uint8_t access;
  if (test_usbd.EPDATASTATUS != epdata_shown) {
    epdata_pending &= ~test_usbd.EPDATASTATUS;
  }
  access                 = (uint8_t) (access % UINT8_MAX + 1);
  epdata_shown           = epdata_pending | ((uint32_t) access << 24);
  test_usbd.EPDATASTATUS = epdata_shown;
}
void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  (void) event;
  (void) in_isr;
}
bool tud_inited(void) { return true; }
void usbd_spin_lock(bool in_isr) { (void) in_isr; }
void usbd_spin_unlock(bool in_isr) { (void) in_isr; }

static void open_out(uint8_t ep) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64
  };
  assert(dcd_edpt_open(0, &desc));
}

static void start(void) {
  memset(&test_usbd, 0, sizeof(test_usbd));
  epdata_pending = 0;
  test_usbd.ENABLE = 1;
  tu_varclr(&_dcd); // a bus reset keeps a DMA that is still running
  bus_reset_isr();
  test_usbd.INTEN = UINT32_MAX;
  open_out(EP_OUT);
}

static void ack_packet_on(uint8_t ep) {
  epdata_pending |= TU_BIT(16 + ep);
  test_usbd.EVENTS_EPDATA = 1;
}
static void ack_packet(void) { ack_packet_on(EP_OUT); }

static void arm(void) {
  assert(dcd_edpt_xfer(0, EP_OUT, buf, sizeof(buf), false));
}

// One ISR pass on what is latched, returns whether it started a DMA of EP_OUT's buffer
static bool isr_starts_dma(void) {
  test_usbd.TASKS_STARTEPOUT[EP_OUT] = 0;
  dcd_int_handler(0);
  test_hw_step();
  assert(epdata_pending == 0);
  return test_usbd.TASKS_STARTEPOUT[EP_OUT] != 0;
}

static void next_packet_is_received(void) {
  ack_packet();
  assert(isr_starts_dma());
}

int main(void) {
  // ACKed before the transfer is armed: received by it
  start();
  ack_packet();
  assert(!isr_starts_dma());
  arm();
  assert(isr_starts_dma());

  // EPDATA handled before the stall
  start();
  ack_packet();
  assert(!isr_starts_dma());
  dcd_edpt_stall(0, EP_OUT);
  arm();
  assert(!isr_starts_dma());

  // EPDATA handled after the stall, before the endpoint is armed again
  start();
  ack_packet();
  dcd_edpt_stall(0, EP_OUT);
  assert(!isr_starts_dma());
  arm();
  assert(!isr_starts_dma());
  dcd_edpt_clear_stall(0, EP_OUT);
  next_packet_is_received();

  // EPDATA handled after the endpoint is armed again
  start();
  ack_packet();
  dcd_edpt_stall(0, EP_OUT);
  arm();
  assert(!isr_starts_dma());
  dcd_edpt_clear_stall(0, EP_OUT);
  next_packet_is_received();

  // EPDATA still latched when the halt is cleared
  start();
  ack_packet();
  dcd_edpt_stall(0, EP_OUT);
  dcd_edpt_clear_stall(0, EP_OUT);
  arm();
  assert(!isr_starts_dma());
  next_packet_is_received();

  // Another endpoint's packet in the same EPDATA is kept
  start();
  open_out(EP_OUT2);
  ack_packet();
  ack_packet_on(EP_OUT2);
  dcd_edpt_stall(0, EP_OUT);
  dcd_edpt_clear_stall(0, EP_OUT);
  arm();
  assert(dcd_edpt_xfer(0, EP_OUT2, buf, sizeof(buf), false));
  assert(!isr_starts_dma());
  assert(test_usbd.TASKS_STARTEPOUT[EP_OUT2]);

  // Clear-halt of an endpoint that is not halted: a waiting packet stays
  start();
  ack_packet();
  assert(!isr_starts_dma());
  dcd_edpt_clear_stall(0, EP_OUT);
  arm();
  assert(isr_starts_dma());

  // Abort of an idle endpoint: the packet is dropped, its EPDATA handled or still latched, and the buffer released,
  // without a stall or a data toggle reset
  for (int latched = 0; latched < 2; latched++) {
    start();
    ack_packet();
    if (!latched) {
      assert(!isr_starts_dma());
    }
    test_usbd.SIZE.EPOUT[EP_OUT] = 64;
    test_usbd.EPSTALL = test_usbd.DTOGGLE = 0;
    assert(dcd_edpt_abort_xfer(0, EP_OUT));
    assert(test_usbd.SIZE.EPOUT[EP_OUT] == 0);
    assert(test_usbd.EPSTALL == 0 && test_usbd.DTOGGLE == 0);
    assert(!isr_starts_dma());
    arm();
    assert(!isr_starts_dma());
    next_packet_is_received();
  }

  // No abort of an armed OUT, whose transfer goes on, nor of IN or isochronous
  start();
  arm();
  assert(!dcd_edpt_abort_xfer(0, EP_OUT));
  next_packet_is_received();
  assert(!dcd_edpt_abort_xfer(0, EP_OUT | TUSB_DIR_IN_MASK));
  assert(!dcd_edpt_abort_xfer(0, EP_ISO_NUM));

  // SET_CONFIGURATION: EPDATA handled between closing the endpoint and opening it again
  start();
  ack_packet();
  dcd_edpt_close_all(0);
  assert(!isr_starts_dma());
  open_out(EP_OUT);
  arm();
  assert(!isr_starts_dma());
  next_packet_is_received();

  // An open ends a halt
  start();
  dcd_edpt_stall(0, EP_OUT);
  open_out(EP_OUT);
  arm();
  next_packet_is_received();

  printf("nrf5x halt: ok\n");
  return 0;
}
