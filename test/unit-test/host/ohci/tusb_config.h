// SPDX-License-Identifier: MIT
#ifndef TUSB_CONFIG_H_
#define TUSB_CONFIG_H_
#define CFG_TUSB_MCU OPT_MCU_LPC40XX
#define CFG_TUSB_OS OPT_OS_NONE
#define CFG_TUSB_DEBUG 0
#define CFG_TUH_ENABLED 1
#define CFG_TUH_HUB 1
#define CFG_TUH_DEVICE_MAX 4
#define CFG_TUH_ENDPOINT_MAX 4
// a TD holds two native pointers, which take 32 bytes with 64-bit ones
#define CFG_TUH_MEM_DCACHE_LINE_SIZE 32
#endif
