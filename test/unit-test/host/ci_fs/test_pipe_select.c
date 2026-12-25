// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "ci_fs_type_32.h"
#include "portable/chipidea/ci_fs/hcd_ci_fs.c"

static ci_fs_regs_t regs;
static bool irq_enabled;
static uint8_t buffer[64];
static uint8_t const setup[8];

// A pending interrupt is taken at a register access, or when it is unmasked, once `irq_after` accesses have passed
static bool irq_pending;
static unsigned irq_after;
static uint8_t setup_daddr;
static bool setup_seen;

static void irq_poll(void) {
  if (irq_pending && irq_enabled && irq_after == 0) {
    irq_pending = false;
    irq_enabled = false;
    regs.INT_STAT = USB_ISTAT_SOFTOK_MASK;
    hcd_int_handler(0, true);
    irq_enabled = true;
  }
}

static bool setup_queued(void) {
  if (regs.TOKEN != TOK_PID_SETUP << USB_TOKEN_TOKENPID_SHIFT) { return false; }
  assert(regs.ADDR == setup_daddr);
  assert(!(regs.EP[0].CTL & USB_ENDPT_EPCTLDIS_MASK));
  return true;
}

void* hc_access(void) {
  irq_poll();
  if (irq_after > 0) { irq_after--; }
  return (void*)(uintptr_t)&regs;
}
void irq_set(bool enable) {
  if (enable && irq_pending) { setup_seen |= setup_queued(); } // the ISR writes the registers next
  irq_enabled = enable;
  irq_poll();
}
bool irq_get(void) { return irq_enabled; }
void hcd_event_handler(hcd_event_t const* e, bool in_isr) { (void)e; (void)in_isr; }

static void reset(void) {
  memset((void*)(uintptr_t)&regs, 0, sizeof(regs));
  memset(&_hcd, 0, sizeof(_hcd));
  regs.INT_EN = USB_INTEN_TOKDNEEN_MASK;
  irq_enabled = true;
  irq_pending = false;
  irq_after = 0;
}

static void open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t type) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = { .xfer = type }, .wMaxPacketSize = 64
  };
  assert(hcd_edpt_open(0, daddr, &desc));
}

static void test_round_robin(void) {
  reset();
  assert(select_next_pipenum(3) == -1);
  _hcd.in_progress = TU_BIT(2) | TU_BIT(4) | TU_BIT(7);
  assert(select_next_pipenum(0) == 2);
  assert(select_next_pipenum(3) == 4);
  assert(select_next_pipenum(5) == 7);
  assert(select_next_pipenum(8) == 2); // only lower pipes wait
  assert(select_next_pipenum(31) == 2);
  _hcd.in_progress = TU_BIT(0);
  assert(select_next_pipenum(0) == 0);
  assert(select_next_pipenum(5) == 0);
  _hcd.pending = TU_BIT(0);
  assert(select_next_pipenum(5) == -1);
}

// A bulk IN is NAKed while a SETUP, on the lowest pipe, is on the bus: the SETUP's pipe is not the next to resume
static void test_setup_on_bus(void) {
  reset();
  open_ep(0, 0, TUSB_XFER_CONTROL);
  open_ep(1, 0x81, TUSB_XFER_BULK);
  int const bulk = find_pipe(1, 0x81);

  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, sizeof(buffer)));
  regs.INT_STAT = USB_ISTAT_SOFTOK_MASK;
  hcd_int_handler(0, true);
  assert(regs.TOKEN == ((TOK_PID_IN << USB_TOKEN_TOKENPID_SHIFT) | 1));
  assert(hcd_setup_send(0, 0, setup));

  buffer_descriptor_t* bd = &_hcd.bdt[0][0];
  assert(bd->own);
  bd->head = 0;
  bd->tok_pid = TOK_PID_NAK;
  regs.STAT = 0; // RX, even
  regs.INT_STAT = USB_ISTAT_TOKDNE_MASK;
  regs.TOKEN = 0xff;
  hcd_int_handler(0, true);
  assert(_hcd.pending == TU_BIT(bulk));
  assert(regs.TOKEN == 0xff);
}

// The interrupt that resumes a bulk IN of device 1 comes anywhere in hcd_setup_send() to device 2
static void test_setup_interrupted(void) {
  for (unsigned after = 0; after < 12; after++) {
    reset();
    open_ep(1, 0x81, TUSB_XFER_BULK);
    open_ep(2, 0, TUSB_XFER_CONTROL);
    assert(hcd_edpt_xfer(0, 1, 0x81, buffer, sizeof(buffer)));
    setup_daddr = 2;
    irq_after = after;
    irq_pending = true;
    setup_seen = false;
    assert(hcd_setup_send(0, 2, setup));
    assert(setup_seen || setup_queued());
    assert(irq_enabled);
    irq_after = 0;
    irq_poll();
    assert(_hcd.on_bus == (TU_BIT(find_pipe(1, 0x81)) | TU_BIT(find_pipe(2, 0))));
  }
}

// The SETUP is refused while the OUT buffer descriptor is taken, and the interrupt stays enabled
static void test_setup_refused(void) {
  reset();
  open_ep(2, 0, TUSB_XFER_CONTROL);
  _hcd.bdt[1][0].own = 1;
  assert(!hcd_setup_send(0, 2, setup));
  assert(irq_enabled && _hcd.in_progress == 0 && _hcd.on_bus == 0);
}

int main(void) {
  test_round_robin();
  test_setup_on_bus();
  test_setup_interrupted();
  test_setup_refused();
  puts("ci_fs pipe selection checks passed");
  return 0;
}
