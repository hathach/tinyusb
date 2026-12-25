// SPDX-License-Identifier: MIT
// EP0 stalls, arms and addresses of the musb device driver made for a control transfer that is no longer the one on
// the bus (#4671). The register block is RAM: CSR0L reads back what was last written, so each test sets the bits the
// core would report and drives process_ep0_isr() directly.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/mentor/musb/dcd_musb.c"

uint32_t test_usb_regs[0x350 / 4];
bool test_irq_enabled;
uint32_t SystemCoreClock = 1000;

#define REGS ((musb_regs_t *) test_usb_regs)

// The FIFO returns this word for both halves of a SETUP: wLength is then its upper half
enum {
  REQ_OUT_8      = 0x00080040, // vendor OUT, wLength 8
  REQ_IN_8       = 0x000800C0, // vendor IN, wLength 8
  REQ_OUT_NODATA = 0x00000040, // vendor OUT, wLength 0
  REQ_SET_ADDR   = 0x00000500, // SET_ADDRESS, wLength 0
};

static unsigned setup_events, xfer_events;
static uint8_t setup_tagid;

void dcd_event_handler(dcd_event_t const *event, bool in_isr) {
  assert(in_isr || !test_irq_enabled); // published from a masked section, the ISR cannot interleave
  if (event->event_id == DCD_EVENT_SETUP_RECEIVED) {
    setup_events++;
    setup_tagid = event->setup_tagid;
  } else if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
  }
  if (!in_isr) {
    test_irq_enabled = true; // as osal_queue_send() leaves it with OPT_OS_NONE
  }
}

static uint8_t ep0_csrl(void) {
  return REGS->indexed_csr.csr0l;
}

static void ep0_irq(uint8_t csrl) {
  REGS->indexed_csr.csr0l = csrl;
  process_ep0_isr(0);
}

// A SETUP on the bus; csrl_extra: what the core reports with it (SETEND when it ends the previous transfer early)
static void receive_setup(uint32_t request, uint8_t csrl_extra) {
  REGS->fifo[0] = request;
  REGS->indexed_csr.count0 = 8;
  ep0_irq((uint8_t) (MUSB_CSRL0_RXRDY | csrl_extra));
}

// The stack takes the newest SETUP off its queue
static void serve_setup(void) {
  assert(dcd_edpt0_setup_begin(0, setup_tagid));
}

static void start(void) {
  memset(&_dcd, 0, sizeof(_dcd));
  memset(test_usb_regs, 0, sizeof(test_usb_regs));
  setup_events = xfer_events = 0;
  test_irq_enabled = true;
}

static uint8_t buf[8];

// An OUT request whose data stage the stack has received and is still handling
static void serve_out_data_stage(void) {
  receive_setup(REQ_OUT_8, 0);
  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_OUT, buf, 8, false));
  REGS->indexed_csr.count0 = 8;
  ep0_irq(MUSB_CSRL0_RXRDY);
  assert(xfer_events == 1);
}

static void test_stall_of_the_served_request(void) {
  start();
  serve_out_data_stage();
  dcd_edpt_stall(0, TU_EP0_OUT);
  assert(ep0_csrl() & MUSB_CSRL0_STALL);
}

static void test_stall_after_newer_setup(void) {
  start();
  serve_out_data_stage();
  receive_setup(REQ_OUT_NODATA, MUSB_CSRL0_SETEND);
  assert(setup_events == 2);

  dcd_edpt_stall(0, TU_EP0_OUT);
  assert(!(ep0_csrl() & MUSB_CSRL0_STALL));

  // the newer request is intact: its status stage is armed and completes
  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_IN, NULL, 0, false));
  assert(ep0_csrl() == (MUSB_CSRL0_RXRDYC | MUSB_CSRL0_DATAEND));
  ep0_irq(0);
  assert(xfer_events == 2);
}

static void test_stall_with_newer_setup_latched(void) {
  start();
  serve_out_data_stage();
  REGS->indexed_csr.csr0l = MUSB_CSRL0_SETEND; // the ISR has not run yet
  dcd_edpt_stall(0, TU_EP0_OUT);
  assert(!(ep0_csrl() & MUSB_CSRL0_STALL));
}

static void test_stall_with_no_transfer(void) {
  start();
  serve_out_data_stage();
  ep0_irq(MUSB_CSRL0_SETEND); // ended early, the next SETUP is still to come
  dcd_edpt_stall(0, TU_EP0_OUT);
  assert(!(ep0_csrl() & MUSB_CSRL0_STALL));

  start();
  serve_out_data_stage();
  process_bus_reset_isr(0);
  REGS->indexed_csr.csr0l = 0;
  dcd_edpt_stall(0, TU_EP0_OUT);
  assert(!(ep0_csrl() & MUSB_CSRL0_STALL));
}

static void test_arm_after_newer_setup(void) {
  start();
  serve_out_data_stage();
  receive_setup(REQ_IN_8, MUSB_CSRL0_SETEND);

  // the old request's status IN must not answer the newer request's data stage with a ZLP
  assert(dcd_edpt_xfer(0, TU_EP0_IN, NULL, 0, false));
  assert(!(ep0_csrl() & (MUSB_CSRL0_TXRDY | MUSB_CSRL0_DATAEND)));

  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_IN, buf, 8, false));
  assert(ep0_csrl() == (MUSB_CSRL0_TXRDY | MUSB_CSRL0_DATAEND));
}

// A SETUP that came with the previous transfer's status stage is replayed when the stack arms that status stage
static void test_deferred_setup_replay(void) {
  start();
  receive_setup(REQ_IN_8, 0);
  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_IN, buf, 8, false));
  receive_setup(REQ_OUT_NODATA, 0);
  assert(setup_events == 1 && xfer_events == 1);

  assert(dcd_edpt_xfer(0, TU_EP0_OUT, NULL, 0, false)); // dcd_event_handler() checks the replay is masked
  assert(setup_events == 2 && xfer_events == 2);
  assert(test_irq_enabled);
  serve_setup();
  dcd_edpt_stall(0, TU_EP0_OUT);
  assert(ep0_csrl() & MUSB_CSRL0_STALL);
}

static void test_set_address(void) {
  start();
  receive_setup(REQ_SET_ADDR, 0);
  serve_setup();
  dcd_set_address(0, 5);
  assert(test_irq_enabled);
  assert(ep0_csrl() == (MUSB_CSRL0_RXRDYC | MUSB_CSRL0_DATAEND));
  assert(REGS->faddr == 0); // only takes effect after the status stage
  ep0_irq(0);
  assert(REGS->faddr == 5 && xfer_events == 1);

  test_irq_enabled = false; // a caller's own mask is kept
  dcd_set_address(0, 5);
  assert(!test_irq_enabled);
}

static void test_set_address_after_newer_setup(void) {
  start();
  receive_setup(REQ_SET_ADDR, 0);
  serve_setup();
  receive_setup(REQ_OUT_NODATA, MUSB_CSRL0_SETEND);

  const uint8_t csrl = ep0_csrl();
  dcd_set_address(0, 5);
  assert(test_irq_enabled);
  assert(ep0_csrl() == csrl && _dcd.pipe0.pending_addr == 0 && _dcd.pipe0.rxrdy_consumed);

  // the newer request completes without latching the abandoned address
  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_IN, NULL, 0, false));
  assert(ep0_csrl() == (MUSB_CSRL0_RXRDYC | MUSB_CSRL0_DATAEND));
  ep0_irq(0);
  assert(xfer_events == 1 && REGS->faddr == 0);

  // a newer request with a data stage keeps its state
  start();
  receive_setup(REQ_SET_ADDR, 0);
  serve_setup();
  receive_setup(REQ_IN_8, MUSB_CSRL0_SETEND);
  dcd_set_address(0, 5);
  assert(_dcd.pipe0.state == PIPE0_STATE_DATA_IN);
  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_IN, buf, 8, false));
  assert(ep0_csrl() == (MUSB_CSRL0_TXRDY | MUSB_CSRL0_DATAEND));
}

static void test_set_address_with_no_transfer(void) {
  start();
  receive_setup(REQ_SET_ADDR, 0);
  serve_setup();
  REGS->indexed_csr.csr0l = MUSB_CSRL0_SETEND; // the ISR has not run yet
  dcd_set_address(0, 5);
  assert(ep0_csrl() == MUSB_CSRL0_SETEND && _dcd.pipe0.pending_addr == 0);

  ep0_irq(MUSB_CSRL0_SETEND); // ended early, the next SETUP is still to come
  dcd_set_address(0, 5);
  assert(ep0_csrl() == MUSB_CSRL0_SETENDC);
  assert(_dcd.pipe0.state == PIPE0_STATE_IDLE && _dcd.pipe0.pending_addr == 0);

  start();
  receive_setup(REQ_SET_ADDR, 0);
  serve_setup();
  process_bus_reset_isr(0);
  REGS->indexed_csr.csr0l = 0;
  dcd_set_address(0, 5);
  assert(ep0_csrl() == 0);
  assert(_dcd.pipe0.state == PIPE0_STATE_IDLE && _dcd.pipe0.pending_addr == 0);
}

// An armed SET_ADDRESS that ends without its status stage leaves no address for a later request to latch
static void arm_set_address(void) {
  start();
  receive_setup(REQ_SET_ADDR, 0);
  serve_setup();
  dcd_set_address(0, 5);
}

static void check_address_dropped(void) {
  receive_setup(REQ_OUT_NODATA, 0);
  serve_setup();
  assert(dcd_edpt_xfer(0, TU_EP0_IN, NULL, 0, false));
  ep0_irq(0);
  assert(xfer_events == 1 && REGS->faddr == 0);
}

static void test_set_address_ended_by_bus_reset(void) {
  arm_set_address();
  process_bus_reset_isr(0);
  check_address_dropped();
}

static void test_set_address_ended_early(void) {
  arm_set_address();
  ep0_irq(MUSB_CSRL0_SETEND);
  check_address_dropped();
}

static void test_set_address_ended_by_stall(void) {
  arm_set_address();
  ep0_irq(MUSB_CSRL0_STALLED);
  check_address_dropped();
}

int main(void) {
  test_stall_of_the_served_request();
  test_stall_after_newer_setup();
  test_stall_with_newer_setup_latched();
  test_stall_with_no_transfer();
  test_arm_after_newer_setup();
  test_deferred_setup_replay();
  test_set_address();
  test_set_address_after_newer_setup();
  test_set_address_with_no_transfer();
  test_set_address_ended_by_bus_reset();
  test_set_address_ended_early();
  test_set_address_ended_by_stall();
  printf("musb dcd superseded EP0: ok\n");
  return 0;
}
