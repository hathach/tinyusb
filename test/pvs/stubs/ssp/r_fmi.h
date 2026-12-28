// Analysis-only stand-in for the Renesas Synergy SSP r_fmi.h: just what rusb2_synergy.h uses.
#ifndef PVS_STUB_R_FMI_H
#define PVS_STUB_R_FMI_H

#include "bsp_api.h"

typedef enum { ELC_EVENT_NONE = 0 } elc_event_t;
typedef struct { IRQn_Type irq; elc_event_t event; } fmi_event_info_t;
typedef struct {
  ssp_err_t (*eventInfoGet)(ssp_feature_t const *p_feature, ssp_signal_t signal, fmi_event_info_t *p_info);
} fmi_api_t;
extern const fmi_api_t g_fmi_on_fmi;

#endif
