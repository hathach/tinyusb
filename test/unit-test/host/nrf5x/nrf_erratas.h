// SPDX-License-Identifier: MIT
#ifndef NRF_ERRATAS_H
#define NRF_ERRATAS_H
#include <stdbool.h>

#define NRF53_ERRATA_167_PRESENT 1

static inline bool nrf52_errata_199(void) { return false; }
static inline bool nrf53_errata_167(void) { return true; }
#endif
