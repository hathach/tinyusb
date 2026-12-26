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
// Besides memory safety, the Usage Page, Usage and Report ID each top-level collection reports are checked against a
// small reference walk of the descriptor: Usage Page and Report ID are global items (HID 1.11 6.2.2.7) that persist
// across collections and are saved and restored by PUSH/POP, Usage is a local one that ends at the next Main item, and
// a 4-byte Usage carries its own page, unless that is 0. Once a Report ID has appeared, a collection without one
// reports page 0.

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
typedef struct {
  uint16_t page;
  uint8_t  id;
} model_global_t;

static model_global_t model_stack[UINT16_MAX]; // a PUSH takes one byte of the uint16_t length

// Walks the descriptor the way HID 1.11 6.2.2 defines it and returns the number of completed top-level collections
// (at most cap) and, in out[], what each reports. *deep is set when PUSH nested deeper than the parser keeps global
// items for: it may then report 0 for a restored one, but no other value.
static uint8_t model_walk(const uint8_t *d, uint16_t len, uint8_t cap, tuh_hid_report_info_t *out, bool *deep) {
  model_global_t global = {0, 0};
  uint16_t sp            = 0;
  uint16_t usage         = 0;
  uint16_t extended_page = 0; // from the last Usage, 0 if it had none
  uint16_t depth         = 0;
  uint8_t  n             = 0;
  bool     numbered      = false;
  *deep = false;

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
    const uint8_t type = (header >> 2) & 0x03; // 0 main, 1 global, 2 local
    const uint8_t tag  = header >> 4;
    if (size > len) break;

    const uint16_t data16 = (uint16_t) ((size >= 1 ? d[0] : 0) | (size >= 2 ? d[1] << 8 : 0)); // zero-extended

    if (type == 0 && tag == 0xA) { // COLLECTION
      if (depth == 0) {
        out[n].usage_page = extended_page ? extended_page : global.page;
        out[n].usage      = usage;
        out[n].report_id  = global.id;
      }
      depth++;
    } else if (type == 0 && tag == 0xC) { // END_COLLECTION, an unbalanced one is ignored
      if (depth > 0 && --depth == 0) {
        if (numbered && out[n].report_id == 0) out[n].usage_page = 0;
        n++;
      }
    } else if (type == 1 && tag == 0x0) { // USAGE_PAGE
      global.page = data16;
    } else if (type == 1 && tag == 0x8) { // REPORT_ID, also the last one inside a collection counts for it
      global.id = (uint8_t) data16;
      numbered  = numbered || global.id != 0;
      if (depth > 0) out[n].report_id = global.id;
    } else if (type == 1 && tag == 0xA) { // PUSH
      if (sp == RI_GLOBAL_STACK_MAX) *deep = true;
      model_stack[sp++] = global;
    } else if (type == 1 && tag == 0xB) { // POP, an unbalanced one is ignored
      if (sp > 0) global = model_stack[--sp];
    } else if (type == 2 && tag == 0x0 && depth == 0) { // USAGE of a top-level collection
      usage         = data16;
      extended_page = (size == 4) ? (uint16_t) (d[2] | (d[3] << 8)) : 0;
    }

    if (type == 0) { // local items end at a main item
      usage         = 0;
      extended_page = 0;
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

  tuh_hid_report_info_t expect[4];
  bool                  deep;
  CHECK(ret == model_walk(desc, desc_len, arr_count, expect, &deep));
  for (uint8_t i = 0; i < ret; i++) {
    CHECK(info[i].usage_page == expect[i].usage_page || (deep && info[i].usage_page == 0));
    CHECK(info[i].report_id == expect[i].report_id || (deep && info[i].report_id == 0 && info[i].usage_page == 0));
    CHECK(info[i].usage == expect[i].usage);
  }

  free(desc);
  free(info);
  return 0;
}
