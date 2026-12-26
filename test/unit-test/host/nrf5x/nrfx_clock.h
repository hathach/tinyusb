// SPDX-License-Identifier: MIT
#ifndef NRFX_CLOCK_H_
#define NRFX_CLOCK_H_
#include <stdbool.h>
#include <stddef.h>

#define NRF_CLOCK                    NULL
#define NRF_CLOCK_DOMAIN_HFCLK       0
#define NRF_CLOCK_EVENT_HFCLKSTARTED 0
#define NRF_CLOCK_TASK_HFCLKSTART    0
#define NRF_CLOCK_TASK_HFCLKSTOP     1

static inline bool nrf_clock_is_running(void *reg, int domain, void *src) {
  (void) reg; (void) domain; (void) src;
  return true;
}
static inline void nrf_clock_event_clear(void *reg, int event) { (void) reg; (void) event; }
static inline void nrf_clock_task_trigger(void *reg, int task) { (void) reg; (void) task; }
#endif
