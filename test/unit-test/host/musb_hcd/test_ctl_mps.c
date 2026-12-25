// SPDX-License-Identifier: MIT
// EP0 state of the musb host driver for every address usbh assigns: devices take 1..CFG_TUH_DEVICE_MAX and hubs
// the addresses above, so a table smaller than that refuses the hub (#2344).
#include <assert.h>
#include <stdio.h>

#include "portable/mentor/musb/hcd_musb.c"

USB0_Type test_usb0;
uint32_t SystemCoreClock = 1000;

void hcd_event_handler(hcd_event_t const *event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

bool tuh_bus_info_get(uint8_t daddr, tuh_bus_info_t *bus_info) {
  (void) daddr;
  *bus_info = (tuh_bus_info_t) { .speed = TUSB_SPEED_FULL };
  return true;
}

static uint8_t mps_of(uint8_t daddr) {
  return (uint8_t) (8u << (daddr % 4));
}

int main(void) {
  const uint8_t last_addr = CFG_TUH_DEVICE_MAX + CFG_TUH_HUB;

  for (uint8_t daddr = 0; daddr <= last_addr; daddr++) {
    const tusb_desc_endpoint_t ep0 = {
      .bLength = sizeof(tusb_desc_endpoint_t), .bDescriptorType = TUSB_DESC_ENDPOINT, .wMaxPacketSize = mps_of(daddr)
    };
    assert(hcd_edpt_open(0, daddr, &ep0));
  }

  // each address keeps its own packet size: a data stage's first packet is that long
  uint8_t buf[64] = { 0 };
  for (uint8_t daddr = 0; daddr <= last_addr; daddr++) {
    _hcd.bmRequestType = 0x00;
    assert(hcd_edpt_xfer(0, daddr, 0x00, buf, sizeof(buf)));
    assert(_hcd.pipe0.remaining == sizeof(buf) - mps_of(daddr));
  }

  printf("musb hcd control packet size: ok\n");
  return 0;
}
