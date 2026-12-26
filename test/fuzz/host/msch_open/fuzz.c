/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// Fuzz harness for msch_open() over the production usbh.c: the driver hands its endpoint pair to
// tu_desc_edpt_pair_parse(), which walks the device-supplied descriptors by bLength. The whole input is the interface
// span (max_len = input size), copied into a heap buffer of exactly max_len bytes so AddressSanitizer catches any read
// past it whichever engine supplies the input. Only the controller is stubbed.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host/usbh.c"
#include "class/msc/msc_host.c"

#define TEST_RHPORT 0u
#define TEST_DADDR  1u

// Unlike assert(), these checks remain enabled when NDEBUG is defined.
#define CHECK(condition)                                                                \
  do {                                                                                  \
    if (!(condition)) {                                                                 \
      fprintf(stderr, "msch_open check failed at line %d: %s\n", __LINE__, #condition); \
      abort();                                                                          \
    }                                                                                   \
  } while (0)

static uint8_t              open_count;
static tusb_desc_endpoint_t opened[2];

// past the class-specific and companion descriptors that follow an endpoint, up to the next standard one
static const uint8_t *skip_endpoint_extensions(const uint8_t *p, const uint8_t *end) {
  while (end - p >= 2 && p[0] >= 2 && p[0] <= end - p && p[1] != TUSB_DESC_ENDPOINT && p[1] != TUSB_DESC_INTERFACE &&
         p[1] != TUSB_DESC_INTERFACE_ASSOCIATION) {
    p += p[0];
  }
  return p;
}

// usbh.c opens a copy of the descriptor, in which only wMaxPacketSize can be fixed
static bool opened_from(const tusb_desc_endpoint_t *copy, const uint8_t *desc_ep) {
  tusb_desc_endpoint_t expected;
  memcpy(&expected, desc_ep, sizeof(expected));
  expected.wMaxPacketSize = copy->wMaxPacketSize;
  return memcmp(copy, &expected, sizeof(expected)) == 0;
}

//--------------------------------------------------------------------+
// HCD stubs: msch_open() reaches hcd_edpt_open(); the others resolve usbh.c's remaining references
//--------------------------------------------------------------------+
bool hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const *desc_ep) {
  CHECK(rhport == TEST_RHPORT && daddr == TEST_DADDR);
  CHECK(open_count < 2);
  opened[open_count++] = *desc_ep;
  return true;
}

bool hcd_edpt_abort_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  (void) rhport; (void) daddr; (void) ep_addr;
  return false;
}

bool hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t *buffer, uint16_t buflen) {
  (void) rhport; (void) daddr; (void) ep_addr; (void) buffer; (void) buflen;
  return false;
}

bool hcd_setup_send(uint8_t rhport, uint8_t daddr, uint8_t const setup_packet[8]) {
  (void) rhport; (void) daddr; (void) setup_packet;
  return false;
}

void hcd_int_enable(uint8_t rhport) {
  (void) rhport;
}

void hcd_int_disable(uint8_t rhport) {
  (void) rhport;
}

void hcd_device_close(uint8_t rhport, uint8_t daddr) {
  (void) rhport; (void) daddr;
}

bool hcd_port_connect_status(uint8_t rhport) {
  (void) rhport;
  return true;
}

void hcd_port_reset(uint8_t rhport) {
  (void) rhport;
}

void hcd_port_reset_end(uint8_t rhport) {
  (void) rhport;
}

tusb_speed_t hcd_port_speed_get(uint8_t rhport) {
  (void) rhport;
  return TUSB_SPEED_FULL;
}

uint32_t tusb_time_millis_api(void) {
  return 0;
}

//--------------------------------------------------------------------+
// Fuzz entry
//--------------------------------------------------------------------+
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > UINT16_MAX) {
    return 0;
  }
  const uint16_t max_len = (uint16_t) size;

  // malloc(0) still yields a distinct chunk, so an empty span is checked too
  uint8_t *desc = (uint8_t *) malloc(max_len);
  if (desc == NULL) {
    return 0;
  }
  memcpy(desc, data, max_len);

  const uint8_t *span_end = desc + max_len;
  open_count              = 0;

  // a fresh, addressed full-speed device with no endpoint bound: libFuzzer runs every input in one process
  memset(&_usbh_data, 0, sizeof(_usbh_data));
  _usbh_controller_id = TEST_RHPORT; // tuh_inited()
  usbh_device_t *dev  = get_device(TEST_DADDR);
  clear_device(dev);
  dev->connected       = true;
  dev->addressed       = true;
  dev->bus_info.rhport = TEST_RHPORT;
  dev->bus_info.speed  = TUSB_SPEED_FULL;
  msch_init();

  const uint16_t ret = msch_open(0, TEST_DADDR, (const tusb_desc_interface_t *) desc, max_len);
  CHECK(memcmp(desc, data, max_len) == 0); // the caller's descriptors can be read-only

  const msch_interface_t *p_msc = get_itf(TEST_DADDR);
  if (ret == 0) {
    // a rejection leaves no interface state; only a refused IN open leaves OUT, opened first, open
    CHECK(open_count < 2);
    CHECK(open_count == 0 || tu_edpt_dir(opened[0].bEndpointAddress) == TUSB_DIR_OUT);
    CHECK(p_msc->ep_in == 0 && p_msc->ep_out == 0);
  } else {
    CHECK(ret <= max_len);
    CHECK(open_count == 2);

    // the claimed length is the interface plus both endpoints, each with the descriptors extending it
    const uint8_t *ep1 = desc + desc[0];
    const uint8_t *ep2 = skip_endpoint_extensions(ep1 + ep1[0], span_end);
    CHECK(ret == (uint16_t) (skip_endpoint_extensions(ep2 + ep2[0], span_end) - desc));

    CHECK(tu_edpt_dir(p_msc->ep_in) == TUSB_DIR_IN);
    CHECK(tu_edpt_dir(p_msc->ep_out) == TUSB_DIR_OUT);
    // opened OUT then IN, and they are the endpoints the interface records
    CHECK(opened[0].bEndpointAddress == p_msc->ep_out && opened[1].bEndpointAddress == p_msc->ep_in);
    CHECK((opened_from(&opened[0], ep1) && opened_from(&opened[1], ep2)) ||
          (opened_from(&opened[0], ep2) && opened_from(&opened[1], ep1)));
    CHECK(p_msc->itf_num == ((const tusb_desc_interface_t *) desc)->bInterfaceNumber);
  }

  free(desc);
  return 0;
}
