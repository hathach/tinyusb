/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// tusb.c's tu_desc_type_next() (tested in test_tu_desc_edpt_pair_parse) for the tests that cannot link tusb.c

#ifndef DESC_EDPT_NEXT_STUB_H_
#define DESC_EDPT_NEXT_STUB_H_

#include "common/tusb_common.h"

// weak: the generated runner includes this header as well
const uint8_t *tu_desc_type_next(const uint8_t *p_desc, const uint8_t *desc_end, uint8_t type);
TU_ATTR_WEAK const uint8_t *tu_desc_type_next(const uint8_t *p_desc, const uint8_t *desc_end, uint8_t type) {
  if (tu_desc_in_bounds(p_desc, desc_end)) {
    do {
      p_desc = tu_desc_next(p_desc);
    } while (tu_desc_in_bounds(p_desc, desc_end) && type != tu_desc_type(p_desc) &&
             TUSB_DESC_INTERFACE != tu_desc_type(p_desc) && TUSB_DESC_INTERFACE_ASSOCIATION != tu_desc_type(p_desc));
  }
  return p_desc;
}

#endif
