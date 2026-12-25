// SPDX-License-Identifier: MIT
// Control transfers of the SAMD host driver. Every stage needs its own token in PCFG.PTOKEN (SAM D21/DA1 rev L
// 32.6.3.9). SETUP is DATA0, the data and the status stage both start with DATA1 (USB 2.0 8.5.3), and the controller
// toggles PSTATUS.DTGL after each packet (32.19.5).
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "portable/microchip/samd/hcd_samd.c"

#define EP0_SIZE 8

static Usb regs;
uint32_t test_fuses;
static uint8_t buffer[64];
static unsigned events;
static uint8_t enabled[USB_PIPE_NUM]; // pipe interrupts

// Apply the register writes of the access before
Usb* test_usb(void) {
  for (unsigned i = 0; i < USB_PIPE_NUM; i++) {
    regs.HOST.HostPipe[i].PSTATUS.reg |= regs.HOST.HostPipe[i].PSTATUSSET.reg;
    regs.HOST.HostPipe[i].PSTATUS.reg &= (uint8_t) ~regs.HOST.HostPipe[i].PSTATUSCLR.reg;
    regs.HOST.HostPipe[i].PSTATUSSET.reg = regs.HOST.HostPipe[i].PSTATUSCLR.reg = 0;
    enabled[i] |= regs.HOST.HostPipe[i].PINTENSET.reg;
    enabled[i] &= (uint8_t) ~regs.HOST.HostPipe[i].PINTENCLR.reg;
    regs.HOST.HostPipe[i].PINTENSET.reg = regs.HOST.HostPipe[i].PINTENCLR.reg = 0;
  }
  return &regs;
}

void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  assert(event->event_id == HCD_EVENT_XFER_COMPLETE && event->xfer_complete.result == XFER_RESULT_SUCCESS);
  events++;
}

// The device takes or sends one packet, which has to carry the token and the toggle it expects
static void packet(unsigned token, unsigned toggle, uint16_t len) {
  uint8_t const flag = token == USB_HOST_PCFG_PTOKEN_SETUP ? USB_HOST_PINTFLAG_TXSTP : USB_HOST_PINTFLAG_TRCPT0;
  assert(!USB->HOST.HostPipe[0].PSTATUS.bit.PFREEZE);
  assert(regs.HOST.HostPipe[0].PCFG.bit.PTOKEN == token);
  assert(regs.HOST.HostPipe[0].PSTATUS.bit.DTGL == toggle);
  assert(enabled[0] & flag);
  if (token != USB_HOST_PCFG_PTOKEN_IN) {
    assert(usb_pipe_table[0].HostDescBank[0].PCKSIZE.bit.BYTE_COUNT == len);
  }

  regs.HOST.HostPipe[0].PSTATUS.bit.DTGL ^= 1;
  usb_pipe_table[0].HostDescBank[0].PCKSIZE.bit.BYTE_COUNT = len;
  regs.HOST.HostPipe[0].PINTFLAG.reg = flag;
  hcd_int_handler(0, true);
  regs.HOST.HostPipe[0].PINTFLAG.reg = 0; // write 1 to clear
}

static void stage(uint8_t ep_addr, uint16_t len) {
  unsigned const token = tu_edpt_dir(ep_addr) == TUSB_DIR_IN ? USB_HOST_PCFG_PTOKEN_IN : USB_HOST_PCFG_PTOKEN_OUT;
  unsigned toggle = 1;
  uint16_t left = len;
  events = 0;
  assert(hcd_edpt_xfer(0, 0, ep_addr, len ? buffer : NULL, len));
  do {
    uint16_t const xact = tu_min16(left, EP0_SIZE);
    assert(events == 0);
    packet(token, toggle, xact);
    toggle ^= 1;
    left -= xact;
  } while (left > 0);
  assert(events == 1);
}

static void control(uint8_t dir, uint16_t len) {
  uint8_t const ep_data = tu_edpt_addr(0, dir);
  uint8_t const setup[8] = {ep_data, 0, 0, 0, 0, 0, (uint8_t) len, 0};
  events = 0;
  assert(hcd_setup_send(0, 0, setup));
  packet(USB_HOST_PCFG_PTOKEN_SETUP, 0, 8);
  assert(events == 1);
  if (len > 0) {
    stage(ep_data, len);
  }
  stage(tu_edpt_addr(0, 1 - dir), 0);
}

int main(void) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bmAttributes = {.xfer = TUSB_XFER_CONTROL},
    .wMaxPacketSize = EP0_SIZE
  };
  samd_free_all_pipes();
  assert(hcd_edpt_open(0, 0, &desc));

  control(TUSB_DIR_OUT, 0); // SET_ADDRESS
  for (uint16_t packets = 1; packets <= 3; packets++) {
    control(TUSB_DIR_IN, packets * EP0_SIZE);
    control(TUSB_DIR_OUT, packets * EP0_SIZE);
  }
  puts("SAMD control transfers: ok");
  return 0;
}
