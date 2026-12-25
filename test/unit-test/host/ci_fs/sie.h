// SPDX-License-Identifier: MIT
#ifndef SIE_H_
#define SIE_H_
// The ci_fs host driver on a simulated controller
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "ci_fs_type_32.h"
#include "portable/chipidea/ci_fs/hcd_ci_fs.c"

enum { IN = 0, OUT = 1, MPS = 64, POLLS_PER_MS = 8, CPU_BYTE = 0x55, DMA_BYTE = 0xd5, NEVER = 1000 };
// An INT_STAT bit the driver does not use: tells its write of TOKDNE alone from the value it read
#define STATUS_MARK 0x20u

static ci_fs_regs_t regs;
static bool irq_enabled;
static unsigned polls, accesses, events;
static hcd_event_t event;
static uint8_t buffer[2][3 * MPS];

// The simulated SIE runs one token after the other, one turn per poll of the time. As measured on a K64:
// - a NAKed token is retried until RETRYDIS is set in ENDPT0, whatever USBENSOFEN is. It ends `delay` turns later.
// - another result ends the token after `delay` turns, also with RETRYDIS set.
// - an IN packet is written in whole words.
// - OWN and TOKENBUSY clear a little before TOKDNE is set. The banks alternate, STAT queues the results.
// The driver must not change ADDR or ENDPT0 under a token, except to set RETRYDIS.
typedef struct { unsigned dir, pid, delay; } token_t;
static struct {
  token_t token[2];
  unsigned count, odd[2];
  bool ended; // TOKDNE and STAT follow in the next turn
  uint8_t stat[4];
  unsigned stat_count;
  uint8_t addr, endpt; // ADDR and ENDPT0 the token was queued with
} sie;

static inline void sie_queue(unsigned dir, unsigned pid, unsigned delay) {
  sie.addr = regs.ADDR;
  sie.endpt = regs.EP[0].CTL;
  sie.token[sie.count++] = (token_t) { .dir = dir, .pid = pid, .delay = delay };
}

static inline void sie_turn(void) {
  if (sie.count == 0) { return; }
  uint8_t const endpt = regs.EP[0].CTL;
  assert(regs.ADDR == sie.addr && (endpt == sie.endpt || endpt == (sie.endpt | USB_ENDPT_RETRYDIS_MASK)));
  token_t* t = &sie.token[0];
  unsigned const odd = sie.odd[t->dir];
  if (sie.ended) {
    sie.stat[sie.stat_count++] = (uint8_t)((t->dir ? USB_STAT_TX_MASK : 0) | (odd ? USB_STAT_ODD_MASK : 0));
    sie.odd[t->dir] ^= 1;
    sie.ended = false;
    sie.token[0] = sie.token[1];
    sie.count--;
    return;
  }
  if (t->pid == TOK_PID_NAK && !(regs.EP[0].CTL & USB_ENDPT_RETRYDIS_MASK)) { return; }
  if (t->delay > 0) {
    t->delay--;
    return;
  }
  buffer_descriptor_t* bd = &_hcd.bdt[t->dir][odd];
  assert(bd->own);
  if (t->dir == IN && t->pid != TOK_PID_NAK) { memset((void*)(uintptr_t)bd->addr, DMA_BYTE, (bd->bc + 3u) & ~3u); }
  bd->own = 0;
  bd->tok_pid = t->pid;
  sie.ended = true;
}

void* hc_access(void) {
  assert(++accesses < 1000); // else the driver waits for a token that does not end by itself
  if (regs.INT_STAT == USB_ISTAT_TOKDNE_MASK) { // cleared by the driver: the next result moves up
    assert(sie.stat_count > 0);
    sie.stat_count--;
    memmove(sie.stat, sie.stat + 1, sizeof(sie.stat) - 1);
  }
  regs.INT_STAT = (uint8_t)(STATUS_MARK | (sie.stat_count > 0 ? USB_ISTAT_TOKDNE_MASK : 0));
  regs.STAT = sie.stat[0];
  regs.CTL &= ~USB_CTL_TXSUSPENDTOKENBUSY_MASK;
  if (sie.count > 0 && !sie.ended) { regs.CTL |= USB_CTL_TXSUSPENDTOKENBUSY_MASK; }
  return (void*)(uintptr_t)&regs;
}

static inline void finish_token(void) {
  unsigned const count = sie.count;
  while (sie.count == count) { sie_turn(); }
}

static inline void take_irq(void) {
  while (sie.stat_count > 0) { hcd_int_handler(0, true); }
  (void)hc_access();
}

void irq_set(bool enable) { irq_enabled = enable; }
bool irq_get(void) { return irq_enabled; }
void hcd_event_handler(hcd_event_t const* e, bool in_isr) {
  if (e->event_id == HCD_EVENT_DEVICE_ATTACH || e->event_id == HCD_EVENT_DEVICE_REMOVE) { return; }
  assert(in_isr && e->event_id == HCD_EVENT_XFER_COMPLETE);
  events++;
  event = *e;
}

uint32_t tusb_time_millis_api(void) {
  polls++;
  accesses = 0;
  sie_turn();
  return polls / POLLS_PER_MS;
}

static inline void reset(void) {
  memset((void*)(uintptr_t)&regs, 0, sizeof(regs));
  memset(&_hcd, 0, sizeof(_hcd));
  memset(&sie, 0, sizeof(sie));
  memset(buffer, CPU_BYTE, sizeof(buffer));
  regs.INT_EN = USB_INTEN_TOKDNEEN_MASK;
  regs.CTL = USB_CTL_HOSTMODEEN_MASK | USB_CTL_USBENSOFEN_MASK;
  irq_enabled = true;
  polls = accesses = events = 0;
}

static inline void open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t type) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = { .xfer = type }, .wMaxPacketSize = MPS
  };
  assert(hcd_edpt_open(0, daddr, &desc));
}

// The next frame starts the lowest pipe that waits for it. The test queues the tokens after it.
static inline void next_frame(void) {
  uint8_t const int_en = regs.INT_EN;
  if (_hcd.pending && (int_en & USB_ISTAT_SOFTOK_MASK)) {
    int const num = __builtin_ctz(_hcd.pending);
    _hcd.pending = 0;
    regs.INT_EN = int_en & (uint8_t)~USB_ISTAT_SOFTOK_MASK;
    resume_transfer(num);
  }
}

static inline void start_xfer(uint8_t daddr, uint8_t ep_addr, uint8_t* buf, uint16_t len) {
  assert(hcd_edpt_xfer(0, daddr, ep_addr, buf, len));
  next_frame();
}

static inline void assert_idle(void) {
  (void)hc_access();
  assert(sie.count == 0 && sie.stat_count == 0);
  for (unsigned dir = IN; dir <= OUT; dir++) {
    assert(_hcd.endpoint[dir].odd == sie.odd[dir]); // the banks stay in step with the SIE
    assert(!_hcd.bdt[dir][0].own && !_hcd.bdt[dir][1].own);
  }
  assert(_hcd.on_bus == 0 && _hcd.tokens == 0 && !_hcd.dropped);
}

static inline uint8_t token_of(unsigned pid, uint8_t ep_addr) {
  return (uint8_t)((pid << USB_TOKEN_TOKENPID_SHIFT) | tu_edpt_number(ep_addr));
}

static inline void run_waiting(uint8_t daddr, uint8_t ep_addr) {
  assert(_hcd.on_bus == TU_BIT(find_pipe(daddr, ep_addr)) && regs.ADDR == daddr);
  unsigned const count = events;
  sie_queue(IN, TOK_PID_DATA0, 0);
  finish_token();
  take_irq();
  assert(events == count + 1 && event.dev_addr == daddr);
}

#endif
