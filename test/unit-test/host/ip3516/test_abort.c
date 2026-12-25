// SPDX-License-Identifier: MIT
// hcd_edpt_abort_xfer() of the IP3516 host driver returns true when it removed a transfer that is never reported, false
// when there was none or its completion is queued already.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "portable/nxp/lpc_ip3516/hcd_lpc_ip3516.c"

static USBHSH_Type regs;
enum { EP_ADDR = 0x81 };
static uint8_t buffer[64];
static unsigned events, accesses;
static hcd_event_t event;
static unsigned complete_at; // register access the transfer completes at, 0 for never
static bool serve_at_once;   // its interrupt comes right then, not after the abort

static ptd_state_t* state(void) {
  return (ptd_state_t*) (find_opened_ptd(1, EP_ADDR) + offsetof(ip3516_atl_t, state));
}

// The controller ends the transfer of the only endpoint: UM11126 table 807, V and A are reset
static void complete(void) {
  intptr_t const ptd = find_opened_ptd(1, EP_ADDR);
  ((ptd_ctrl1_t*) ptd)->valid = 0;
  state()->active = 0;
  state()->xferred_len = 8;
  if (state()->ep_type == TUSB_XFER_INTERRUPT) {
    regs.INTPTDD = 1;
    regs.USBSTS = USBHSH_USBSTS_INT_IRQ_MASK;
  } else {
    regs.ATLPTDD = 1;
    regs.USBSTS = USBHSH_USBSTS_ATL_IRQ_MASK;
  }
}

USBHSH_Type* test_usbhsh(void) {
  regs.FLADJ_FRINDEX += 1u << 13; // a microframe is 8 register accesses
  if (++accesses == complete_at) {
    complete();
    if (serve_at_once) { hcd_int_handler(0, true); }
  }
  return &regs;
}

void hcd_event_handler(hcd_event_t const* e, bool in_isr) {
  (void) in_isr;
  event = *e;
  events++;
}

bool tuh_bus_info_get(uint8_t daddr, tuh_bus_info_t* bus) {
  (void) daddr;
  *bus = (tuh_bus_info_t) {.speed = TUSB_SPEED_HIGH};
  return true;
}

static void submit(void) {
  assert(hcd_edpt_xfer(0, 1, EP_ADDR, buffer, 8) && state()->active);
}

static void test_abort(uint8_t type) {
  memset(&_ptd, 0, sizeof(_ptd));
  memset(&regs, 0, sizeof(regs));
  events = complete_at = 0;
  serve_at_once = false;
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = EP_ADDR,
    .bmAttributes = {.xfer = type}, .wMaxPacketSize = 64, .bInterval = 4
  };
  assert(hcd_edpt_open(0, 1, &desc));
  assert(!hcd_edpt_abort_xfer(0, 1, EP_ADDR)); // nothing submitted yet

  submit();
  assert(hcd_edpt_abort_xfer(0, 1, EP_ADDR) && !state()->active);
  assert(!hcd_edpt_abort_xfer(0, 1, EP_ADDR));

  // completion reported, its event queued
  submit();
  complete();
  hcd_int_handler(0, true);
  assert(events == 1 && !hcd_edpt_abort_xfer(0, 1, EP_ADDR));

  // it completes while the abort waits for the controller, its interrupt served before or after the abort
  submit();
  complete_at = accesses + 4;
  serve_at_once = true;
  assert(!hcd_edpt_abort_xfer(0, 1, EP_ADDR) && events == 2);
  serve_at_once = false;
  submit();
  complete_at = accesses + 4;
  assert(hcd_edpt_abort_xfer(0, 1, EP_ADDR) && regs.USBSTS != 0);
  hcd_int_handler(0, true);
  assert(events == 2);

  // a NAK counter that ran out resets Valid (UM11126 table 807). Whatever Active holds, no Done is documented: the
  // abort must free the endpoint
  for (unsigned active = 0; active < 2; active++) {
    submit();
    ((ptd_ctrl1_t*) find_opened_ptd(1, EP_ADDR))->valid = 0;
    state()->active = active;
    assert(hcd_edpt_abort_xfer(0, 1, EP_ADDR) && !hcd_edpt_abort_xfer(0, 1, EP_ADDR));
  }

  // closed with a transfer queued, then opened again
  submit();
  assert(hcd_edpt_close(0, 1, EP_ADDR) && hcd_edpt_open(0, 1, &desc));
  assert(!hcd_edpt_abort_xfer(0, 1, EP_ADDR));
  submit();
  complete();
  hcd_int_handler(0, true);
  assert(events == 3 && event.xfer_complete.len == 8);
  assert(regs.ATLPTDS == 0 && regs.INTPTDS == 0);
}

int main(void) {
  test_abort(TUSB_XFER_BULK);
  test_abort(TUSB_XFER_INTERRUPT);
  puts("IP3516 abort: ok");
  return 0;
}
