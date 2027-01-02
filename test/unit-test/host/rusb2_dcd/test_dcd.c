// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "tusb_option.h"
#include "portable/renesas/rusb2/dcd_rusb2.c"

enum { EP_OUT = 0x01, EP_IN = 0x82, EP0_OUT = 0x00, EP0_IN = 0x80, IDLE_BYTE = 0x55, FIFO_BYTE = 0xd5 };

static rusb2_reg_t regs; // plain memory: the fixture sets the status bits that the driver reads
R_MSTP_Type mstp;
rusb2_controller_t rusb2_controller[1];

static dcd_event_t last_event;
static unsigned events;
static uint8_t buf_old[128], buf_new[128];

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void)in_isr;
  last_event = *event;
  events++;
}

// The port that owns hwfifo must be 16 bits wide, as the access is, and select the control pipe in the direction of it
static void check_port(const volatile void* hwfifo, const tu_hwfifo_access_t* access_mode, bool ep0, bool write) {
  uint16_t const sel = (hwfifo == (const volatile void*)&regs.CFIFO) ? regs.CFIFOSEL : regs.D0FIFOSEL;
  assert(access_mode->data_stride == 2 && (sel & RUSB2_CFIFOSEL_MBW_Msk) == RUSB2_FIFOSEL_MBW_16BIT);
  assert(((sel & RUSB2_CFIFOSEL_CURPIPE_Msk) == 0) == ep0);
  if (ep0) { assert(((sel & RUSB2_CFIFOSEL_ISEL_WRITE) != 0) == write); }
}

// What the driver wrote with the last ACLRM = 1
static uint16_t aclrm_ctr;
void bsp_delay(void) {
  for (unsigned num = 1; num < PIPE_COUNT; num++) {
    if (*get_pipectr(&regs, num) & RUSB2_PIPE_CTR_ACLRM_Msk) { aclrm_ctr = *get_pipectr(&regs, num); }
  }
}

static bool ep0_access;
void tu_hwfifo_read(const volatile void* hwfifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  check_port(hwfifo, access_mode, ep0_access, false);
  memset(dest, FIFO_BYTE, len);
}
void tu_hwfifo_write(volatile void* hwfifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void)src; (void)len;
  check_port(hwfifo, access_mode, ep0_access, true);
}

static bool filled(uint8_t const* buf, uint16_t len, uint8_t value) {
  for (uint16_t i = 0; i < len; i++) {
    if (buf[i] != value) { return false; }
  }
  return true;
}

static void open_ep(uint8_t ep_addr, uint8_t type) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = { .xfer = type }, .wMaxPacketSize = 64
  };
  assert(dcd_edpt_open(0, &desc));
}

static void reset(uint8_t out_type) {
  memset(&regs, 0, sizeof(regs));
  memset(&_dcd, 0, sizeof(_dcd));
  memset(buf_old, IDLE_BYTE, sizeof(buf_old));
  memset(buf_new, IDLE_BYTE, sizeof(buf_new));
  events = 0;
  regs.DCPMAXP = 64;
  regs.BRDYENB = regs.BEMPENB = 1;
  open_ep(EP_OUT, out_type);
  open_ep(EP_IN, TUSB_XFER_BULK);
}

static void port_ready(uint16_t len) {
  regs.CFIFOCTR = regs.D0FIFOCTR = (uint16_t)(RUSB2_CFIFOCTR_FRDY_Msk | len);
}

static bool submit(uint8_t ep_addr, uint8_t* buffer, uint16_t len) {
  ep0_access = tu_edpt_number(ep_addr) == 0;
  port_ready(0);
  if (ep0_access && !(regs.USBREQ & TUSB_DIR_IN_MASK)) { regs.CFIFOCTR = 0; } // nothing received yet
  regs.DCPCTR |= RUSB2_DCPCTR_BSTS_Msk;
  return dcd_edpt_xfer(0, ep_addr, buffer, len, false);
}

static void interrupt(uint16_t intsts0, uint16_t brdy, uint16_t bemp) {
  regs.INTSTS0 = intsts0;
  regs.BRDYSTS = brdy;
  regs.BEMPSTS = bemp;
  dcd_int_handler(0);
}

static void receive(unsigned num, uint16_t len) {
  ep0_access = num == 0;
  port_ready(len);
  interrupt(RUSB2_INTSTS0_BRDY_Msk, (uint16_t)TU_BIT(num), 0);
}

static uint16_t pid(unsigned num) { return *get_pipectr(&regs, num) & RUSB2_PIPE_CTR_PID_Msk; }

static void expect_complete(uint8_t ep_addr, uint32_t len) {
  assert(events == 1 && last_event.event_id == DCD_EVENT_XFER_COMPLETE);
  assert(last_event.xfer_complete.ep_addr == ep_addr && last_event.xfer_complete.len == len);
  events = 0;
}

// An abort drops the receive: a packet that comes after it goes nowhere, and the next receive starts afresh. The toggle
// stays, so only the FIFO is cleared.
static void test_out_abort(uint8_t type) {
  reset(type);
  unsigned const num = _dcd.ep[TUSB_DIR_OUT][EP_OUT];
  assert(submit(EP_OUT, buf_old, 128));
  aclrm_ctr = 0;
  assert(dcd_edpt_abort_xfer(0, EP_OUT));
  assert(aclrm_ctr == RUSB2_PIPE_CTR_ACLRM_Msk && pid(num) == RUSB2_PIPE_CTR_PID_NAK);
  receive(num, 64);
  assert(events == 0 && filled(buf_old, sizeof(buf_old), IDLE_BYTE));

  assert(submit(EP_OUT, buf_new, 64));
  receive(num, 64);
  assert(filled(buf_new, 64, FIFO_BYTE));
  expect_complete(EP_OUT, 64);

  // also from a halted endpoint: clearing the halt afterwards arms nothing
  assert(submit(EP_OUT, buf_old, 64));
  dcd_edpt_stall(0, EP_OUT);
  assert(dcd_edpt_abort_xfer(0, EP_OUT));
  dcd_edpt_clear_stall(0, EP_OUT);
  receive(num, 64);
  assert(events == 0 && filled(buf_old, sizeof(buf_old), IDLE_BYTE));
}

// The same for a packet that waits for the host: nothing is reported, and the endpoint sends the next transfer
static void test_in_abort(void) {
  reset(TUSB_XFER_BULK);
  unsigned const num = _dcd.ep[TUSB_DIR_IN][tu_edpt_number(EP_IN)];
  *get_pipectr(&regs, num) |= RUSB2_PIPE_CTR_INBUFM_Msk;
  assert(submit(EP_IN, buf_old, 64));
  assert(regs.BEMPENB & TU_BIT(num));
  assert(dcd_edpt_abort_xfer(0, EP_IN));
  assert(!(regs.BEMPENB & TU_BIT(num)) && pid(num) == RUSB2_PIPE_CTR_PID_BUF);
  regs.INTSTS0 = RUSB2_INTSTS0_BEMP_Msk | RUSB2_INTSTS0_BRDY_Msk;
  regs.BEMPSTS = regs.BRDYSTS = (uint16_t)TU_BIT(num);
  dcd_int_handler(0);
  assert(events == 0);

  assert(submit(EP_IN, buf_new, 64)); // INBUFM is 0: the host took the packet at once
  expect_complete(EP_IN, 64);
}

// CLEAR_FEATURE(ENDPOINT_HALT) keeps the receive, whether the host halted the endpoint before or only resets the
// toggle: most classes do not submit it again
static void test_out_clear_halt(uint8_t type, bool halted) {
  reset(type);
  unsigned const num = _dcd.ep[TUSB_DIR_OUT][EP_OUT];
  assert(submit(EP_OUT, buf_old, 64));
  if (halted) {
    dcd_edpt_stall(0, EP_OUT);
    assert(pid(num) == RUSB2_PIPE_CTR_PID_STALL);
  }
  dcd_edpt_clear_stall(0, EP_OUT);
  assert(pid(num) == RUSB2_PIPE_CTR_PID_BUF);
  receive(num, 64);
  assert(filled(buf_old, 64, FIFO_BYTE));
  expect_complete(EP_OUT, 64);
}

static void setup(uint8_t request_type, uint16_t length) {
  regs.USBREQ = request_type;
  regs.USBLENG = length;
  interrupt(RUSB2_INTSTS0_CTRT_Msk | RUSB2_INTSTS0_VALID_Msk |
            ((request_type & TUSB_DIR_IN_MASK) ? RUSB2_INTSTS0_CTSQ_CTRL_RDATA :
             length ? RUSB2_INTSTS0_CTSQ_CTRL_WDATA : RUSB2_INTSTS0_CTSQ_CTRL_WSTATUS_NODATA), 0, 0);
  assert(events == 1 && last_event.event_id == DCD_EVENT_SETUP_RECEIVED);
  events = 0;
}

// A data pipe that uses its FIFO port between two steps of a control transfer leaves the control pipe's port as it was
static void data_traffic(void) {
  assert(submit(EP_OUT, buf_new, 64));
  receive(_dcd.ep[TUSB_DIR_OUT][EP_OUT], 64);
  assert(filled(buf_new, 64, FIFO_BYTE));
  expect_complete(EP_OUT, 64);
}

static void test_status(uint8_t request_type, uint16_t length, uint8_t ep_status) {
  reset(TUSB_XFER_BULK);
  setup(request_type, length);
  assert(submit(ep_status, NULL, 0));
  data_traffic();
  interrupt(RUSB2_INTSTS0_CTRT_Msk | RUSB2_INTSTS0_CTSQ_CTRL_IDLE, 0, 0);
  expect_complete(ep_status, 0);
}

static void test_control_data(void) {
  reset(TUSB_XFER_BULK);
  setup(0x21, 7);
  assert(submit(EP0_OUT, buf_old, 7));
  data_traffic();
  receive(0, 7);
  assert(filled(buf_old, 7, FIFO_BYTE) && filled(buf_old + 7, 57, IDLE_BYTE));
  expect_complete(EP0_OUT, 7);

  reset(TUSB_XFER_BULK);
  setup(0x80, 128);
  assert(submit(EP0_IN, buf_old, 128));
  data_traffic();
  for (unsigned i = 0; i < 2; i++) {
    assert(events == 0);
    ep0_access = true;
    port_ready(0);
    interrupt(RUSB2_INTSTS0_BEMP_Msk, 0, 1);
  }
  expect_complete(EP0_IN, 128);
}

int main(void) {
  rusb2_controller[0].reg_base = (uint32_t)(uintptr_t)&regs;
  static uint8_t const types[] = { TUSB_XFER_BULK, TUSB_XFER_INTERRUPT };
  for (unsigned i = 0; i < TU_ARRAY_SIZE(types); i++) {
    test_out_clear_halt(types[i], false);
    test_out_clear_halt(types[i], true);
    test_out_abort(types[i]);
  }
  test_in_abort();
  test_status(0x00, 0, EP0_IN);
  test_status(0x21, 7, EP0_IN);
  test_status(0x80, 18, EP0_OUT);
  test_control_data();
  puts("RUSB2 device checks passed");
  return 0;
}
