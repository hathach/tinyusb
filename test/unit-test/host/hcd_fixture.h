// SPDX-License-Identifier: MIT
#ifndef HCD_FIXTURE_H_
#define HCD_FIXTURE_H_
// What a host driver needs from usbh, for a fixture with full-speed devices that does not look at the events. Include
// it after the driver.
#include <assert.h>
#include "host/hcd.h"
#include "host/usbh.h"

bool tuh_bus_info_get(uint8_t daddr, tuh_bus_info_t* bus) {
  (void)daddr;
  *bus = (tuh_bus_info_t) { .speed = TUSB_SPEED_FULL };
  return true;
}

void hcd_event_handler(hcd_event_t const* e, bool in_isr) { (void)e; (void)in_isr; }

static void open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t type, uint16_t mps) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = { .xfer = type }, .wMaxPacketSize = mps, .bInterval = 1
  };
  assert(hcd_edpt_open(0, daddr, &desc));
}
#endif
