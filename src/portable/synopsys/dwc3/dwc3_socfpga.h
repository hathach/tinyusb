/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef TUSB_DWC3_SOCFPGA_H_
#define TUSB_DWC3_SOCFPGA_H_

#include <stdint.h>
#include "common/tusb_common.h"
#include "dwc3_type.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CFG_TUSB_MCU == OPT_MCU_SOCFPGA
  #define SOCFPGA_DWC3_REG_BASE     (0x1100C100U)
  #define SOCFPGA_DWC3_IRQn         126 // USB1 (USB3.1) interrupt
  #include "socfpga_rst_mngr.h"
  #include "socfpga_cache.h"
  // the USB controllers' DMA is not coherent with the Cortex-A55 data cache: cache maintenance is required
  #if CFG_TUH_ENABLED && !CFG_TUH_MEM_DCACHE_ENABLE
    #error "SoC FPGA: CFG_TUH_MEM_DCACHE_ENABLE must be 1, the USB DMA is not cache coherent"
  #endif
#else
  #error "Unsupported MCUs"
#endif

// One controller (USB1) serving the USB3.1 SS and HS rhports
static const dwc3_controller_t _dwc3_controller[] = {
    { .reg_base = SOCFPGA_DWC3_REG_BASE, .irqnum = SOCFPGA_DWC3_IRQn },
};

//------------- DCache -------------//
#if CFG_TUH_MEM_DCACHE_ENABLE

// The SDK cache_force_*() routines issue no barrier: complete the write-back before the controller is told to
// start its DMA (doorbell write), and the invalidate before the CPU reads the DMA data
TU_ATTR_ALWAYS_INLINE static inline void dwc3_dsb(void) {
  __asm volatile ("dsb sy" ::: "memory");
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc3_dcache_aligned_range(void const* addr, uint32_t data_size,
                                                                  uint32_t** aligned_addr, int32_t* aligned_size) {
  const uintptr_t line_size = CFG_TUSB_MEM_DCACHE_LINE_SIZE_DEFAULT;
  const uintptr_t line_mask = line_size - 1U;
  const uintptr_t start = (uintptr_t) addr;

  if ((line_size == 0U) || ((line_size & line_mask) != 0U) ||
      (addr == NULL) || (data_size == 0U) || (start > UINTPTR_MAX - data_size)) {
    return false;
  }

  const uintptr_t aligned_start = start & ~line_mask;
  const uintptr_t end = start + data_size;
  if (end > UINTPTR_MAX - line_mask) {
    return false;
  }

  const uintptr_t aligned_end = (end + line_mask) & ~line_mask;
  const uintptr_t range_size = aligned_end - aligned_start;
  if (range_size > INT32_MAX) {
    return false;
  }

  // The SDK cache_force_*() loops also process the line at addr + size (inclusive end): pass one byte
  // less, so only the lines intersecting the buffer are processed, not the line after it
  *aligned_addr = (uint32_t*) aligned_start;
  *aligned_size = (int32_t) (range_size - 1U);
  return true;
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc3_dcache_clean(void const* addr, uint32_t data_size) {
  if (data_size == 0U) {
    return true;
  }

  uint32_t* aligned_addr;
  int32_t aligned_size;
  if (!dwc3_dcache_aligned_range(addr, data_size, &aligned_addr, &aligned_size)) {
    return false;
  }

  cache_force_write_back(aligned_addr, aligned_size);
  dwc3_dsb();
  return true;
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc3_dcache_invalidate(void const* addr, uint32_t data_size) {
  if (data_size == 0U) {
    return true;
  }

  uint32_t* aligned_addr;
  int32_t aligned_size;
  if (!dwc3_dcache_aligned_range(addr, data_size, &aligned_addr, &aligned_size)) {
    return false;
  }

  cache_force_invalidate(aligned_addr, aligned_size);
  dwc3_dsb();
  return true;
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc3_dcache_clean_invalidate(void const* addr, uint32_t data_size) {
  if (data_size == 0U) {
    return true;
  }

  uint32_t* aligned_addr;
  int32_t aligned_size;
  if (!dwc3_dcache_aligned_range(addr, data_size, &aligned_addr, &aligned_size)) {
    return false;
  }

  cache_force_write_back(aligned_addr, aligned_size);
  cache_force_invalidate(aligned_addr, aligned_size);
  dwc3_dsb();
  return true;
}
#endif

//--------------------------------------------------------------------+
// Controller bring-up
//--------------------------------------------------------------------+
TU_ATTR_ALWAYS_INLINE static inline bool dwc3_mcu_init(uint8_t rhport) {
  (void) rhport;
  // release USB1 (USB3.1 controller) from reset
  if (rstmgr_deassert_reset(RST_USB1) != 0) {
    return false;
  }
  return true;
}

#ifdef __cplusplus
}
#endif

#endif
