/*
 * SPDX-FileCopyrightText: Copyright (c) 2022 Rafael Silva (@perigoso)
 * SPDX-FileCopyrightText: Copyright (c) 2022 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef _RUSB2_RA_H_
#define _RUSB2_RA_H_

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#pragma GCC diagnostic ignored "-Wundef"

// extra push due to https://github.com/renesas/fsp/pull/278
#pragma GCC diagnostic push
#endif

/* renesas fsp api */
#include "bsp_api.h"

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

// IAR does not have __builtin_ctz
#if defined(__ICCARM__)
  #define __builtin_ctz(x)   __iar_builtin_CLZ(__iar_builtin_RBIT(x))
#endif

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+

// USBFS without host function e.g RA2A1, RA2L2, RA4E2, RA6E2, RA6T3
#if defined(BSP_FEATURE_USB_HAS_NOT_HOST) && BSP_FEATURE_USB_HAS_NOT_HOST
  #define RUSB2_USBFS_DEVICE_ONLY
#endif

// USBFS mini module with only pipe 4-7 and CFIFO e.g RA2A1, RA4E2, RA6E2, RA6T3
#if defined(BSP_FEATURE_USB_HAS_PIPE04567) && BSP_FEATURE_USB_HAS_PIPE04567
  #define RUSB2_USBFS_PIPE4567_ONLY
#endif

typedef struct {
  uint32_t reg_base;
  int32_t irqnum;
}rusb2_controller_t;

// e.g RA6M3, RA6M5, RA8M1, RA8D1 (not RA8E1, RA8T1)
#if defined(BSP_FEATURE_USB_HAS_USBHS) && BSP_FEATURE_USB_HAS_USBHS
  #define RUSB2_SUPPORT_HIGHSPEED
  #define RUSB2_CONTROLLER_COUNT 2

  #define rusb2_is_highspeed_rhport(_p)  ((_p) == 1)
  #define rusb2_is_highspeed_reg(_reg)   ((_reg) == RUSB2_REG(1))

  // UTMI PHY reference clock is the main oscillator: PHYSET.CLKSEL must match the board XTAL
  // before the PHY PLL is released (RA6M5 UM R01UH0891 29.2.17: 00=12 MHz, 10=20 MHz,
  // 11=24 MHz reset default). EK-RA6M5 runs 24 MHz (default works); EK-RA8M1 runs 20 MHz and
  // never locks/chirps on the default. A board with a non-standard USB clocking scheme can
  // pre-define RUSB2_PHYSET_CLKSEL_VALUE to override this selection. Any other XTAL is rejected when
  // the USBHS port is initialized, not at build time, since a USBFS-only application never uses it.
  #ifndef RUSB2_PHYSET_CLKSEL_VALUE
    #if   BSP_CFG_XTAL_HZ == 12000000
      #define RUSB2_PHYSET_CLKSEL_VALUE 0u
    #elif BSP_CFG_XTAL_HZ == 20000000
      #define RUSB2_PHYSET_CLKSEL_VALUE 2u
    #elif BSP_CFG_XTAL_HZ == 24000000
      #define RUSB2_PHYSET_CLKSEL_VALUE 3u
    #endif
  #endif
#else
  #define RUSB2_CONTROLLER_COUNT 1

  #define rusb2_is_highspeed_rhport(_p)  (false)
  #define rusb2_is_highspeed_reg(_reg)   (false)
#endif

extern rusb2_controller_t rusb2_controller[];
#define RUSB2_REG(_p)      ((rusb2_reg_t*) rusb2_controller[_p].reg_base)

//--------------------------------------------------------------------+
// RUSB2 API
//--------------------------------------------------------------------+

TU_ATTR_ALWAYS_INLINE static inline void rusb2_module_start(uint8_t rhport, bool start) {
  uint32_t const mask = 1U << (11+rhport);
  if (start) {
    R_MSTP->MSTPCRB &= ~mask;
  }else {
    R_MSTP->MSTPCRB |= mask;
  }
}

TU_ATTR_ALWAYS_INLINE static inline void rusb2_int_enable(uint8_t rhport) {
  NVIC_EnableIRQ((IRQn_Type) rusb2_controller[rhport].irqnum);
}

TU_ATTR_ALWAYS_INLINE static inline void rusb2_int_disable(uint8_t rhport) {
  NVIC_DisableIRQ((IRQn_Type) rusb2_controller[rhport].irqnum);
}

// MCU specific PHY init
TU_ATTR_ALWAYS_INLINE static inline void rusb2_phy_init(void) {
}

// PIPEnCTR.ACLRM needs >= 100 ns between its 1 and 0 writes (RA4M1 UM p678, RA6M5 UM p907/p1009)
TU_ATTR_ALWAYS_INLINE static inline void rusb2_aclrm_delay(void) {
  R_BSP_SoftwareDelay((uint32_t)1, BSP_DELAY_UNITS_MICROSECONDS);
}

#ifdef RUSB2_SUPPORT_HIGHSPEED
// UTMI PHY power-up per the FSP reference sequence (r_usb_preg_access.c), shared by dcd_init and
// hcd_init: program CLKSEL to the board XTAL while the PHY is powered down (DIRPD=1), 1 us,
// release DIRPD, 1 ms, release PLLRESET, then wait for PLL lock. Changing CLKSEL as the PHY
// powers up gets mis-sampled (EK-RA8M1, 20 MHz).
// Returns false when BSP_CFG_XTAL_HZ has no CLKSEL encoding: the PHY PLL would never lock.
static inline bool rusb2_utmi_phy_powerup(rusb2_reg_t* rusb) {
  #ifndef RUSB2_PHYSET_CLKSEL_VALUE
  (void) rusb;
  TU_LOG1("USBHS UTMI PHY: no PHYSET.CLKSEL encoding for this BSP_CFG_XTAL_HZ; define RUSB2_PHYSET_CLKSEL_VALUE\r\n");
  return false;
  #else
  uint16_t physet = rusb->PHYSET | RUSB2_PHYSET_DIRPD_Msk;
  rusb->PHYSET = physet;
  physet = (uint16_t) ((physet & ~RUSB2_PHYSET_CLKSEL_Msk) |
                       (RUSB2_PHYSET_CLKSEL_VALUE << RUSB2_PHYSET_CLKSEL_Pos));
  rusb->PHYSET = physet;
  R_BSP_SoftwareDelay((uint32_t) 1, BSP_DELAY_UNITS_MICROSECONDS);
  physet &= (uint16_t) ~RUSB2_PHYSET_DIRPD_Msk;
  rusb->PHYSET = physet;
  R_BSP_SoftwareDelay((uint32_t) 1, BSP_DELAY_UNITS_MILLISECONDS);
  rusb->PHYSET_b.PLLRESET = 0;

  // set UTMI to operating mode and wait for PLL lock confirmation
  rusb->LPSTS_b.SUSPENDM = 1;
  while (!rusb->PLLSTA_b.PLLLOCK) {}
  return true;
  #endif
}
#endif

#ifdef __cplusplus
}
#endif

#endif /* _RUSB2_RA_H_ */
