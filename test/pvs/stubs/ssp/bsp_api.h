// Analysis-only stand-in for the Renesas Synergy SSP bsp_api.h, which its license keeps out of get_deps.py:
// just what rusb2_synergy.h and rusb2_common.c use. BSP_MCU_GROUP_* and BSP_CFG_XTAL_HZ come from the profile.
#ifndef PVS_STUB_BSP_API_H
#define PVS_STUB_BSP_API_H

#include <stdint.h>

typedef enum { SysTick_IRQn = -1, SSP_IRQ0 = 0 } IRQn_Type;

#define __CM4_REV              0x0001U
#define __NVIC_PRIO_BITS       4
#define __Vendor_SysTickConfig 0
#define __VTOR_PRESENT         1
#define __MPU_PRESENT          1
#define __FPU_PRESENT          1

#include "core_cm4.h"

typedef struct { __IOM uint32_t MSTPCRB; } R_MSTP_Type;

#define R_MSTP       ((R_MSTP_Type *) 0x40047000UL)
#define R_USBFS_BASE 0x40090000UL
#define R_USBHS_BASE 0x40060000UL

typedef enum { SSP_SUCCESS = 0 } ssp_err_t;
typedef enum { SSP_IP_USB = 1 } ssp_ip_t;
typedef enum { SSP_IP_UNIT_USBFS = 0, SSP_IP_UNIT_USBHS = 1 } ssp_ip_unit_t;
typedef enum { SSP_SIGNAL_USB_INT = 0, SSP_SIGNAL_USB_USB_INT_RESUME = 1 } ssp_signal_t;

typedef union {
  struct { ssp_ip_t id : 8; uint32_t unit : 8; uint32_t channel : 16; };
  uint32_t word;
} ssp_feature_t;

#define SSP_INVALID_VECTOR ((IRQn_Type) -33)

typedef enum { BSP_DELAY_UNITS_MILLISECONDS = 1000, BSP_DELAY_UNITS_MICROSECONDS = 1 } bsp_delay_units_t;
void R_BSP_SoftwareDelay(uint32_t delay, bsp_delay_units_t units);

#endif
