// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "portable/renesas/rusb2/rusb2_common.h"
#include "portable/renesas/rusb2/hcd_rusb2.c"

enum { DEV_HUB = CFG_TUH_DEVICE_MAX + CFG_TUH_HUB }; // the highest address usbh assigns

static rusb2_reg_t regs;
R_MSTP_Type mstp;
rusb2_controller_t rusb2_controller[1];

void irq_set(bool enable) { (void)enable; }
bool tuh_bus_info_get(uint8_t addr, tuh_bus_info_t* bus) {
  (void)addr;
  *bus = (tuh_bus_info_t) { .speed = TUSB_SPEED_FULL };
  return true;
}
void tu_hwfifo_read(const volatile void* hwfifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void)hwfifo; (void)dest; (void)len; (void)access_mode;
}
void tu_hwfifo_write(volatile void* hwfifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void)hwfifo; (void)src; (void)len; (void)access_mode;
}
void hcd_event_handler(hcd_event_t const* e, bool in_isr) { (void)e; (void)in_isr; }

static bool open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t type, uint16_t mps) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = { .xfer = type }, .wMaxPacketSize = mps
  };
  return hcd_edpt_open(0, daddr, &desc);
}

// Built with bounds checks: an index past a table traps
int main(void) {
  static uint8_t const setup[8] = { 0 };
  static uint8_t buffer[8];
  rusb2_controller[0].reg_base = (uint32_t)(uintptr_t)&regs;

  for (uint8_t daddr = 0; daddr <= DEV_HUB; daddr++) {
    assert(open_ep(daddr, 0, TUSB_XFER_CONTROL, (uint16_t)(8 + daddr)));
  }
  assert(open_ep(DEV_HUB, 0x01, TUSB_XFER_BULK, 64));
  assert(open_ep(DEV_HUB, 0x8f, TUSB_XFER_INTERRUPT, 8));
  assert(hcd_edpt_xfer(0, DEV_HUB, 0x8f, buffer, sizeof(buffer)));

  // the endpoints of one device leave the packet sizes of the others alone
  for (uint8_t daddr = 0; daddr <= DEV_HUB; daddr++) {
    regs.DCPCTR = 0;
    assert(hcd_setup_send(0, daddr, setup));
    assert(regs.DCPMAXP == ((daddr << 12) | (8 + daddr)));
  }

  hcd_device_close(0, DEV_HUB);
  for (unsigned num = 1; num < PIPE_COUNT; num++) { assert(_hcd.pipe[num].dev == 0); }

  assert(!open_ep(DEV_HUB + 1, 0, TUSB_XFER_CONTROL, 8)); // the controller has no DEVADD for it
  puts("RUSB2 device table checks passed");
  return 0;
}
