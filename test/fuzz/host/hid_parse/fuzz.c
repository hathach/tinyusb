/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// Fuzz harness for tuh_hid_parse_report_descriptor(), which walks a device-supplied HID report descriptor item by
// item. Input byte 0 picks the size of the output array (1 to 4 entries), the rest is the descriptor. Both are copied
// into heap buffers of exactly their size so AddressSanitizer catches any read or write past them whichever engine
// supplies the input.
//
// Besides memory safety, the Usage Page each top-level collection reports is checked against a small reference
// walk of the descriptor: Usage Page is a global item (HID 1.11 6.2.2.7) that persists across collections and is
// saved and restored by PUSH/POP.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "class/hid/hid_host.c"

// Unlike assert(), these checks remain enabled when NDEBUG is defined.
#define CHECK(condition)                                                                 \
  do {                                                                                   \
    if (!(condition)) {                                                                  \
      fprintf(stderr, "hid_parse check failed at line %d: %s\n", __LINE__, #condition); \
      abort();                                                                           \
    }                                                                                    \
  } while (0)

//--------------------------------------------------------------------+
// Stubs: the parser reaches none of these, they resolve the driver's remaining references
//--------------------------------------------------------------------+
bool tuh_control_xfer(tuh_xfer_t *xfer) {
  (void) xfer;
  return false;
}

bool tuh_connected(uint8_t daddr) {
  (void) daddr;
  return false;
}

bool tuh_descriptor_get_hid_report(uint8_t daddr, uint8_t itf_num, uint8_t desc_type, uint8_t index, void *buffer,
                                   uint16_t len, tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  (void) daddr; (void) itf_num; (void) desc_type; (void) index; (void) buffer; (void) len; (void) complete_cb;
  (void) user_data;
  return false;
}

bool tuh_edpt_abort_xfer(uint8_t daddr, uint8_t ep_addr) {
  (void) daddr; (void) ep_addr;
  return false;
}

bool tuh_edpt_open(uint8_t daddr, tusb_desc_endpoint_t const *desc_ep) {
  (void) daddr; (void) desc_ep;
  return false;
}

bool usbh_edpt_xfer_with_callback(uint8_t daddr, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes,
                                  tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  (void) daddr; (void) ep_addr; (void) buffer; (void) total_bytes; (void) complete_cb; (void) user_data;
  return false;
}

bool usbh_edpt_busy(uint8_t daddr, uint8_t ep_addr) {
  (void) daddr; (void) ep_addr;
  return true;
}

bool usbh_edpt_claim(uint8_t daddr, uint8_t ep_addr) {
  (void) daddr; (void) ep_addr;
  return false;
}

bool usbh_edpt_release(uint8_t daddr, uint8_t ep_addr) {
  (void) daddr; (void) ep_addr;
  return true;
}

void usbh_driver_set_config_complete(uint8_t dev_addr, uint8_t itf_num) {
  (void) dev_addr; (void) itf_num;
}

uint8_t *usbh_get_enum_buf(void) {
  return NULL;
}

uint32_t tusb_time_millis_api(void) {
  return 0;
}

//--------------------------------------------------------------------+
// Reference walk
//--------------------------------------------------------------------+
enum {
  MODEL_STACK_MAX = RI_USAGE_PAGE_STACK_MAX,
};

// Walks the descriptor the way HID 1.11 6.2.2 defines it and returns the number of completed top-level collections
// (at most cap) and, in pages[], the Usage Page in effect where each began. *exact is cleared when PUSH nested
// deeper than the parser keeps pages for: the parser then leaves the current page on a POP past that depth, so the
// pages are no longer comparable.
static uint8_t model_walk(const uint8_t *d, uint16_t len, uint8_t cap, uint16_t *pages, bool *exact) {
  uint16_t stack[MODEL_STACK_MAX];
  uint16_t sp    = 0;
  uint16_t page  = 0;
  uint16_t depth = 0;
  uint8_t  n     = 0;
  *exact = true;

  while (len && n < cap) {
    const uint8_t header = *d++;
    len--;

    if (header == 0xFE) { // long item: bDataSize, bLongItemTag, data
      if (len == 0) break;
      const uint16_t skip = (uint16_t) (2u + d[0]);
      if (skip > len) break;
      d += skip;
      len = (uint16_t) (len - skip);
      continue;
    }

    uint8_t size = header & 0x03;
    if (size == 3) size = 4;
    const uint8_t type = (header >> 2) & 0x03; // 0 main, 1 global
    const uint8_t tag  = header >> 4;
    if (size > len) break;

    if (type == 0 && tag == 0xA) { // COLLECTION
      if (depth == 0) pages[n] = page;
      depth++;
    } else if (type == 0 && tag == 0xC) { // END_COLLECTION, an unbalanced one is ignored
      if (depth > 0 && --depth == 0) n++;
    } else if (type == 1 && tag == 0x0) { // USAGE_PAGE, zero-extended to 16 bits
      page = 0;
      if (size >= 1) page = d[0];
      if (size >= 2) page = (uint16_t) (page | (d[1] << 8));
    } else if (type == 1 && tag == 0xA) { // PUSH
      if (sp == MODEL_STACK_MAX) {
        *exact = false;
        return n;
      }
      stack[sp++] = page;
    } else if (type == 1 && tag == 0xB) { // POP, an unbalanced one is ignored
      if (sp > 0) page = stack[--sp];
    }

    d += size;
    len = (uint16_t) (len - size);
  }
  return n;
}

//--------------------------------------------------------------------+
// Fuzz entry
//--------------------------------------------------------------------+
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 1 || size - 1 > UINT16_MAX) {
    return 0;
  }
  const uint8_t  arr_count = (uint8_t) (1u + (data[0] & 0x03u));
  const uint16_t desc_len  = (uint16_t) (size - 1);

  // malloc(0) still yields a distinct chunk, so an empty descriptor is checked too
  uint8_t               *desc = (uint8_t *) malloc(desc_len);
  tuh_hid_report_info_t *info = (tuh_hid_report_info_t *) malloc(arr_count * sizeof(tuh_hid_report_info_t));
  if (desc == NULL || info == NULL) {
    free(desc);
    free(info);
    return 0;
  }
  memcpy(desc, data + 1, desc_len);

  const uint8_t ret = tuh_hid_parse_report_descriptor(info, arr_count, desc, desc_len);
  CHECK(ret <= arr_count);

  // the array is cleared first, so only the entry being parsed when the descriptor ended can be partly filled
  for (uint8_t i = (uint8_t) (ret + 1); i < arr_count; i++) {
    const uint8_t *p = (const uint8_t *) &info[i];
    for (size_t k = 0; k < sizeof(info[i]); k++) {
      CHECK(p[k] == 0);
    }
  }

  uint16_t pages[4];
  bool     exact;
  const uint8_t expect = model_walk(desc, desc_len, arr_count, pages, &exact);
  if (exact) {
    CHECK(ret == expect);
    for (uint8_t i = 0; i < ret; i++) {
      CHECK(info[i].usage_page == pages[i]);
    }
  }

  free(desc);
  free(info);
  return 0;
}
