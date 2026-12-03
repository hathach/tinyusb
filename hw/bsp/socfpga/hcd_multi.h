/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2025 Altera Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * This file is part of the TinyUSB stack.
 */

// Multiple host controller drivers in one image (CFG_TUH_HCD_MULTI, set by family.cmake), see hcd_rename.h

#ifndef HCD_MULTI_H_
#define HCD_MULTI_H_

#include "common/tusb_common.h"
#include "host/hcd.h"

#ifdef __cplusplus
 extern "C" {
#endif

#ifndef CFG_TUH_HCD_MULTI_COUNT
  #error "CFG_TUH_HCD_MULTI requires CFG_TUH_HCD_MULTI_COUNT (number of rhport entries in tuh_hcd_drivers[])"
#endif

typedef struct {
  const char* name;                                                     // "dwc2", "dwc3" (debug/logging)
  bool     (*configure)(uint8_t, uint32_t, const void*);                // optional
  bool     (*init)(uint8_t, const tusb_rhport_init_t*);
  bool     (*deinit)(uint8_t);                                          // optional
  void     (*int_handler)(uint8_t, bool);
  void     (*int_enable)(uint8_t);
  void     (*int_disable)(uint8_t);
  uint32_t (*frame_number)(uint8_t);                                    // optional
  bool     (*port_connect_status)(uint8_t);
  void     (*port_reset)(uint8_t);
  void     (*port_reset_end)(uint8_t);
  tusb_speed_t (*port_speed_get)(uint8_t);
  void     (*device_close)(uint8_t, uint8_t);
  bool     (*edpt_open)(uint8_t, uint8_t, tusb_desc_endpoint_t const*);
  bool     (*edpt_close)(uint8_t, uint8_t, uint8_t);                    // optional
  bool     (*edpt_xfer)(uint8_t, uint8_t, uint8_t, uint8_t*, uint16_t);
  bool     (*edpt_abort_xfer)(uint8_t, uint8_t, uint8_t);               // optional
  bool     (*setup_send)(uint8_t, uint8_t, uint8_t const[8]);
  bool     (*edpt_clear_stall)(uint8_t, uint8_t, uint8_t);              // optional
} hcd_driver_t;

// Per-rhport driver table (NULL for unused rhports)
extern hcd_driver_t const* const tuh_hcd_drivers[CFG_TUH_HCD_MULTI_COUNT];

#define _TUH_HCD_FN(_n, _o)  hcd_##_n##_##_o

// Prototypes of the renamed API of driver _n. Optional ops are weak: unimplemented ones resolve to NULL.
#define TUH_HCD_DRIVER_DECLARE(_n) \
  TU_ATTR_WEAK bool _TUH_HCD_FN(_n, configure)(uint8_t rhport, uint32_t cfg_id, const void* cfg_param); \
  bool _TUH_HCD_FN(_n, init)(uint8_t rhport, const tusb_rhport_init_t* rh_init); \
  TU_ATTR_WEAK bool _TUH_HCD_FN(_n, deinit)(uint8_t rhport); \
  void _TUH_HCD_FN(_n, int_handler)(uint8_t rhport, bool in_isr); \
  void _TUH_HCD_FN(_n, int_enable)(uint8_t rhport); \
  void _TUH_HCD_FN(_n, int_disable)(uint8_t rhport); \
  TU_ATTR_WEAK uint32_t _TUH_HCD_FN(_n, frame_number)(uint8_t rhport); \
  bool _TUH_HCD_FN(_n, port_connect_status)(uint8_t rhport); \
  void _TUH_HCD_FN(_n, port_reset)(uint8_t rhport); \
  void _TUH_HCD_FN(_n, port_reset_end)(uint8_t rhport); \
  tusb_speed_t _TUH_HCD_FN(_n, port_speed_get)(uint8_t rhport); \
  void _TUH_HCD_FN(_n, device_close)(uint8_t rhport, uint8_t dev_addr); \
  bool _TUH_HCD_FN(_n, edpt_open)(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const* ep_desc); \
  TU_ATTR_WEAK bool _TUH_HCD_FN(_n, edpt_close)(uint8_t rhport, uint8_t daddr, uint8_t ep_addr); \
  bool _TUH_HCD_FN(_n, edpt_xfer)(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t* buffer, uint16_t buflen); \
  TU_ATTR_WEAK bool _TUH_HCD_FN(_n, edpt_abort_xfer)(uint8_t rhport, uint8_t daddr, uint8_t ep_addr); \
  bool _TUH_HCD_FN(_n, setup_send)(uint8_t rhport, uint8_t daddr, uint8_t const setup_packet[8]); \
  TU_ATTR_WEAK bool _TUH_HCD_FN(_n, edpt_clear_stall)(uint8_t rhport, uint8_t daddr, uint8_t ep_addr)

// Defines `hcd_driver_t const hcd_<_n>_driver` with every op of driver _n
#define TUH_HCD_DRIVER_DEFINE(_n) \
  TUH_HCD_DRIVER_DECLARE(_n); \
  hcd_driver_t const hcd_##_n##_driver = { \
    .name                       = #_n, \
    .configure                  = _TUH_HCD_FN(_n, configure), \
    .init                       = _TUH_HCD_FN(_n, init), \
    .deinit                     = _TUH_HCD_FN(_n, deinit), \
    .int_handler                = _TUH_HCD_FN(_n, int_handler), \
    .int_enable                 = _TUH_HCD_FN(_n, int_enable), \
    .int_disable                = _TUH_HCD_FN(_n, int_disable), \
    .frame_number               = _TUH_HCD_FN(_n, frame_number), \
    .port_connect_status        = _TUH_HCD_FN(_n, port_connect_status), \
    .port_reset                 = _TUH_HCD_FN(_n, port_reset), \
    .port_reset_end             = _TUH_HCD_FN(_n, port_reset_end), \
    .port_speed_get             = _TUH_HCD_FN(_n, port_speed_get), \
    .device_close               = _TUH_HCD_FN(_n, device_close), \
    .edpt_open                  = _TUH_HCD_FN(_n, edpt_open), \
    .edpt_close                 = _TUH_HCD_FN(_n, edpt_close), \
    .edpt_xfer                  = _TUH_HCD_FN(_n, edpt_xfer), \
    .edpt_abort_xfer            = _TUH_HCD_FN(_n, edpt_abort_xfer), \
    .setup_send                 = _TUH_HCD_FN(_n, setup_send), \
    .edpt_clear_stall           = _TUH_HCD_FN(_n, edpt_clear_stall), \
  }

#ifdef __cplusplus
 }
#endif

#endif
