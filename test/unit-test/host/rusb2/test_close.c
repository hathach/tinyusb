// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "portable/renesas/rusb2/rusb2_common.h"

// The registers are plain memory, which cannot hold a read-only bit: the fixture answers the driver's PBUSY reads. The
// pipe number comes from pipe_is_busy(), the only place that has the mask.
static bool pbusy(unsigned num);
#undef RUSB2_PIPE_CTR_PBUSY_Msk
#define RUSB2_PIPE_CTR_PBUSY_Msk 0u || pbusy(num)
static void aclrm_delay(void);
#define rusb2_aclrm_delay aclrm_delay
#include "portable/renesas/rusb2/hcd_rusb2.c"

enum { DEV_CLOSED = 1, DEV_OTHER = 2, DEV_NEW = 3, CPU_BYTE = 0x55, FIFO_BYTE = 0xd5, FOREVER = -1 };

static rusb2_reg_t regs;
R_MSTP_Type mstp;
rusb2_controller_t rusb2_controller[1];

static struct { uint16_t cfg, maxp; } window[PIPE_COUNT]; // what PIPECFG and PIPEMAXP address through PIPESEL
static bool irq_enabled, closing;
static int busy_polls[PIPE_COUNT]; // PBUSY reads until the pipe's transaction ends
static unsigned aclrm_delays;
static uint16_t aclrm_ctr; // PIPECTR while the last pipe was cleared
static int xfer_result; // of the last completion
static bool fifo_full; // an OUT pipe holds a packet: emptying it raises BRDY

// The window is written back when the interrupt is unmasked. The ISR of the other device's pipe then selects that pipe,
// as edpt_max_packet_size() does.
void irq_set(bool enable) {
  unsigned const num = regs.PIPESEL;
  if (enable && !irq_enabled) {
    if (window[num].cfg != regs.PIPECFG || window[num].maxp != regs.PIPEMAXP) { assert(busy_polls[num] == 0); }
    window[num].cfg = regs.PIPECFG;
    window[num].maxp = regs.PIPEMAXP;
    regs.PIPESEL = _hcd.ep[DEV_OTHER - 1][1][0];
    regs.PIPECFG = window[regs.PIPESEL].cfg;
    regs.PIPEMAXP = window[regs.PIPESEL].maxp;
  }
  irq_enabled = enable;
}

static bool pbusy(unsigned num) {
  if (closing) { assert(irq_enabled); } // the wait must not hold off the interrupt
  if (busy_polls[num] == 0) { return false; }
  assert((*get_pipectr(&regs, num) & RUSB2_PIPE_CTR_PID_Msk) == RUSB2_PIPE_CTR_PID_NAK); // else it never ends
  if (busy_polls[num] > 0) { busy_polls[num]--; }
  return true;
}

static void aclrm_delay(void) {
  unsigned num = 0;
  for (unsigned i = 1; i < PIPE_COUNT; i++) {
    if (*get_pipectr(&regs, i) & RUSB2_PIPE_CTR_ACLRM_Msk) { num = i; }
  }
  // the toggle and the FIFO may only be cleared of a pipe that NAKs and is idle
  assert(num && busy_polls[num] == 0 && !irq_enabled);
  aclrm_ctr = *get_pipectr(&regs, num);
  aclrm_delays++;
  if (fifo_full) { regs.BRDYSTS = TU_BIT(num); }
  fifo_full = false;
}

bool tuh_bus_info_get(uint8_t addr, tuh_bus_info_t* bus) {
  (void)addr;
  *bus = (tuh_bus_info_t) { .speed = TUSB_SPEED_FULL };
  return true;
}
void tu_hwfifo_read(const volatile void* hwfifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void)hwfifo; (void)access_mode;
  memset(dest, FIFO_BYTE, len);
}
void tu_hwfifo_write(volatile void* hwfifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void)hwfifo; (void)src; (void)len; (void)access_mode;
}
void hcd_event_handler(hcd_event_t const* e, bool in_isr) {
  (void)in_isr;
  xfer_result = e->xfer_complete.result;
}

static void reset(void) {
  memset(&regs, 0, sizeof(regs));
  memset(&_hcd, 0, sizeof(_hcd));
  memset(window, 0, sizeof(window));
  memset(busy_polls, 0, sizeof(busy_polls));
  irq_enabled = true;
  closing = false;
}

static void open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t type) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = { .xfer = type }, .wMaxPacketSize = 64
  };
  assert(hcd_edpt_open(0, daddr, &desc));
}

static void close_device(uint8_t daddr) {
  closing = true;
  hcd_device_close(0, daddr);
  closing = false;
  assert(irq_enabled);
}

// Closing a device waits for its pipe's transaction, frees the pipe and leaves the other device's alone, although the
// ISR selects that one meanwhile. A pipe that stays busy keeps its settings and is not used again before it is idle.
static void test_pipe(int polls, uint16_t pid) {
  reset();
  aclrm_delays = 0;
  open_ep(DEV_CLOSED, 0x81, TUSB_XFER_BULK);
  open_ep(DEV_OTHER, 0x81, TUSB_XFER_BULK);
  assert(aclrm_delays == 2 && aclrm_ctr == (RUSB2_PIPE_CTR_ACLRM_Msk | RUSB2_PIPE_CTR_SQCLR_Msk));
  unsigned const closed = _hcd.ep[DEV_CLOSED - 1][1][0];
  unsigned const other = _hcd.ep[DEV_OTHER - 1][1][0];
  uint16_t const closed_cfg = window[closed].cfg;
  uint16_t const closed_maxp = window[closed].maxp;
  uint16_t const cfg = window[other].cfg;
  uint16_t const maxp = window[other].maxp;
  assert(closed_cfg != 0 && cfg != 0);
  *get_pipectr(&regs, closed) = pid;
  busy_polls[closed] = polls;

  close_device(DEV_CLOSED);
  assert(window[closed].cfg == (polls == FOREVER ? closed_cfg : 0));
  assert(window[closed].maxp == (polls == FOREVER ? closed_maxp : 0));
  assert(window[other].cfg == cfg && window[other].maxp == maxp);
  assert(*get_pipectr(&regs, closed) == RUSB2_PIPE_CTR_PID_NAK);
  assert(regs.BRDYENB == TU_BIT(other) && regs.NRDYENB == TU_BIT(other));
  assert(_hcd.pipe[closed].dev == 0 && _hcd.ep[DEV_CLOSED - 1][1][0] == 0);
  assert(_hcd.pipe[other].dev == DEV_OTHER);

  open_ep(DEV_NEW, 0x81, TUSB_XFER_BULK);
  if (polls == FOREVER) {
    assert(_hcd.ep[DEV_NEW - 1][1][0] != closed);
    busy_polls[closed] = 0;
    open_ep(DEV_NEW, 0x82, TUSB_XFER_BULK);
    assert(_hcd.ep[DEV_NEW - 1][1][1] == closed);
  } else {
    assert(_hcd.ep[DEV_NEW - 1][1][0] == closed);
  }
}

// A control IN packet that arrives as its device is closed stays out of the buffer
static void test_control(uint8_t daddr, int polls) {
  static uint8_t buffer[64];
  static uint8_t const setup[8] = { 0x80, 6, 0, 1, 0, 0, 64, 0 };
  reset();
  open_ep(daddr, 0, TUSB_XFER_CONTROL);
  assert(hcd_setup_send(0, daddr, setup));
  regs.DCPCTR = 0; // SETUP sent
  assert(hcd_edpt_xfer(0, daddr, 0x80, buffer, sizeof(buffer)));
  memset(buffer, CPU_BYTE, sizeof(buffer));

  busy_polls[0] = polls;
  close_device(daddr);
  assert(regs.DCPCTR == RUSB2_PIPE_CTR_PID_NAK);

  regs.CFIFOCTR = 8; // bytes received
  regs.INTENB0 = regs.INTSTS0 = RUSB2_INTSTS0_BRDY_Msk;
  regs.BRDYENB = regs.BRDYSTS = 1;
  hcd_int_handler(0, true);
  for (unsigned i = 0; i < sizeof(buffer); i++) { assert(buffer[i] == CPU_BYTE); }
  assert(regs.DCPCTR == RUSB2_PIPE_CTR_PID_NAK); // the pipe stays stopped

  if (polls == FOREVER) {
    assert(!hcd_setup_send(0, daddr, setup) && !regs.DCPCTR_b.SUREQ);
    busy_polls[0] = 0;
  } else {
    assert(busy_polls[0] == 0); // waited for
  }
  open_ep(daddr, 0, TUSB_XFER_CONTROL);
  assert(hcd_setup_send(0, daddr, setup) && regs.DCPCTR_b.SUREQ);
}

// CLEAR_FEATURE(ENDPOINT_HALT) reset the device's toggle: the host's follows once the pipe is stopped, what the stalled
// transfer left in the FIFO goes without a completion, and the pipe takes transfers again
static void test_clear_stall(uint8_t ep_addr, int polls) {
  reset();
  open_ep(DEV_CLOSED, ep_addr, TUSB_XFER_BULK);
  open_ep(DEV_OTHER, 0x81, TUSB_XFER_BULK);
  unsigned const dir = tu_edpt_dir(ep_addr);
  unsigned const num = _hcd.ep[DEV_CLOSED - 1][dir][0];
  uint16_t const cfg = window[num].cfg;
  *get_pipectr(&regs, num) = RUSB2_PIPE_CTR_PID_STALL2;
  busy_polls[num] = polls;
  regs.BRDYSTS = 0;
  aclrm_delays = 0;
  aclrm_ctr = 0;
  fifo_full = (dir == TUSB_DIR_OUT);

  closing = true;
  bool const ok = hcd_edpt_clear_stall(0, DEV_CLOSED, ep_addr);
  closing = false;
  assert(irq_enabled && window[num].cfg == cfg);
  assert(ok == (polls != FOREVER) && aclrm_delays == (ok ? 1 : 0));
  assert(aclrm_ctr == (ok ? (RUSB2_PIPE_CTR_ACLRM_Msk | RUSB2_PIPE_CTR_SQCLR_Msk) : 0));
  uint16_t const pid_open = (dir == TUSB_DIR_OUT) ? RUSB2_PIPE_CTR_PID_BUF : RUSB2_PIPE_CTR_PID_NAK;
  assert(*get_pipectr(&regs, num) == (ok ? pid_open : RUSB2_PIPE_CTR_PID_NAK));
  assert(!(regs.BRDYSTS & TU_BIT(num)));
  assert(!hcd_edpt_clear_stall(0, DEV_CLOSED, 0x05)); // not open
  fifo_full = false;
}

// Three errors in a row stop an OUT pipe with its packet still in the FIFO, and the controller never sets it to BUF
// again. The next transfer runs, without that packet and with the toggle kept. It is refused while the pipe is busy, as
// after a clear stall that could not stop it.
static void test_out_after_error(void) {
  static uint8_t data[64];
  reset();
  open_ep(DEV_CLOSED, 0x01, TUSB_XFER_BULK);
  unsigned const num = _hcd.ep[DEV_CLOSED - 1][0][0];
  regs.D0FIFOCTR = RUSB2_D0FIFOCTR_FRDY_Msk;
  aclrm_delays = 0;
  assert(hcd_edpt_xfer(0, DEV_CLOSED, 0x01, data, sizeof(data)));
  assert(aclrm_delays == 0 && *get_pipectr(&regs, num) == RUSB2_PIPE_CTR_PID_BUF);

  *get_pipectr(&regs, num) = RUSB2_PIPE_CTR_PID_NAK;
  regs.INTENB0 = regs.INTSTS0 = RUSB2_INTSTS0_NRDY_Msk;
  regs.NRDYSTS = TU_BIT(num);
  regs.BRDYSTS = 0;
  fifo_full = true;
  xfer_result = XFER_RESULT_INVALID;
  hcd_int_handler(0, true);
  assert(xfer_result == XFER_RESULT_FAILED);

  busy_polls[num] = FOREVER;
  assert(!hcd_edpt_xfer(0, DEV_CLOSED, 0x01, data, sizeof(data)));
  assert(irq_enabled && aclrm_delays == 0 && *get_pipectr(&regs, num) == RUSB2_PIPE_CTR_PID_NAK);

  busy_polls[num] = 0;
  assert(hcd_edpt_xfer(0, DEV_CLOSED, 0x01, data, sizeof(data)));
  assert(aclrm_delays == 1 && aclrm_ctr == RUSB2_PIPE_CTR_ACLRM_Msk && !fifo_full && !(regs.BRDYSTS & TU_BIT(num)));
  assert(*get_pipectr(&regs, num) == RUSB2_PIPE_CTR_PID_BUF);
}

int main(void) {
  static int const polls[] = { 0, 5, FOREVER };
  rusb2_controller[0].reg_base = (uint32_t)(uintptr_t)&regs;
  for (unsigned i = 0; i < TU_ARRAY_SIZE(polls); i++) {
    test_pipe(polls[i], RUSB2_PIPE_CTR_PID_BUF);
    test_pipe(polls[i], RUSB2_PIPE_CTR_PID_STALL2);
    test_clear_stall(0x81, polls[i]);
    test_clear_stall(0x01, polls[i]);
    test_control(0, polls[i]);
    test_control(DEV_CLOSED, polls[i]);
  }
  test_out_after_error();
  puts("RUSB2 device close and clear stall checks passed");
  return 0;
}
