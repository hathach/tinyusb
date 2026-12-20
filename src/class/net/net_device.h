/*
 * SPDX-FileCopyrightText: Copyright (c) 2020 Peter Lawrence
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef TUSB_NET_DEVICE_H_
#define TUSB_NET_DEVICE_H_

#include <stdint.h>
#include "common/tusb_common.h"
#include "device/usbd.h"
#include "class/cdc/cdc.h"

#if CFG_TUD_ECM_RNDIS && CFG_TUD_NCM
#error "Cannot enable both ECM_RNDIS and NCM network drivers"
#endif

/* Maximum Transmission Unit (in bytes) of the network, including Ethernet header */
#ifndef CFG_TUD_NET_MTU
#define CFG_TUD_NET_MTU           1514
#endif

// Link speed in bit/s reported to the host, 0 = USB bus speed.
// One value for both directions: Linux and Microsoft's NCM sample read the two speed fields in opposite order.
#ifndef CFG_TUD_NET_LINK_BITRATE
#define CFG_TUD_NET_LINK_BITRATE  0
#endif


// Table 4.3 Data Class Interface Protocol Codes
typedef enum
{
  NCM_DATA_PROTOCOL_NETWORK_TRANSFER_BLOCK = 0x01
} ncm_data_interface_protocol_code_t;

// Table 5.2 bmNetworkCapabilities bits
typedef enum {
  NCM_NETWORK_CAPS_NONE              = 0x00,
  NCM_NETWORK_CAPS_ETH_FILTER        = (1 << 0),
  NCM_NETWORK_CAPS_NET_ADDRESS       = (1 << 1),
  NCM_NETWORK_CAPS_ENCAP_COMMAND     = (1 << 2),
  NCM_NETWORK_CAPS_MAX_DATAGRAM_SIZE = (1 << 3),
  NCM_NETWORK_CAPS_CRC_MODE          = (1 << 4),
  NCM_NETWORK_CAPS_NTB_INPUT_SIZE    = (1 << 5)
} ncm_network_capabilities_t;

#ifdef __cplusplus
 extern "C" {
#endif

//--------------------------------------------------------------------+
// Implemented by Application
//--------------------------------------------------------------------+
#if CFG_TUD_ECM_RNDIS
extern void rndis_class_set_handler(uint8_t *data, int size);
#endif

//--------------------------------------------------------------------+
// Application API
//--------------------------------------------------------------------+

// indicate to network driver that client has finished with the packet provided to network_recv_cb()
void tud_network_recv_renew(void);

#if CFG_TUD_NCM
// Zero-copy reception: called from tud_network_recv_cb(), keeps the packet's buffer valid after the callback returns
// until tud_network_recv_release(). Returns NULL when the packet must be copied instead (holding it could leave no
// receive buffer, always so with CFG_TUD_NCM_OUT_NTB_N == 1). Call it before anything in the callback can run
// tud_task(): it holds the buffer current at call time, which a reception after a nested bus reset may have replaced.
void *tud_network_recv_hold(void);

// release a buffer kept by tud_network_recv_hold(). Call it only where tud_task() runs: it may start the next USB
// reception, so another thread or an ISR must hand it to that context
void tud_network_recv_release(void *handle);
#endif

// poll network driver for its ability to accept another packet to transmit
bool tud_network_can_xmit(uint16_t size);

// if network_can_xmit() returns true, network_xmit() can be called once
void tud_network_xmit(void *ref, uint16_t arg);

//--------------------------------------------------------------------+
// Application Callbacks (WEAK is optional)
//--------------------------------------------------------------------+

// client must provide this: return false if the packet buffer was not accepted
bool tud_network_recv_cb(const uint8_t *src, uint16_t size);

// client must provide this: copy from network stack packet pointer to dst
uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg);

//------------- ECM/RNDIS -------------//

// Optional: invoked once per configuration when the data endpoints open (RNDIS: on
// SET_CONFIGURATION, ECM: first SET_INTERFACE alt 1), to reset network state
void tud_network_init_cb(void);

// client must provide this: 48-bit MAC address
// TODO removed later since it is not part of tinyusb stack
extern uint8_t tud_network_mac_address[6];

//------------- NCM -------------//

// Optional callback: informs the application about host requested packet filter bits
void tud_network_set_packet_filter_cb(uint16_t packet_filter);

// Optional callback: called during netd_init() to get the initial link state.
// Override to return the actual physical link state instead of the compile-time default.
bool tud_network_default_link_state_cb(void);

// Set the network link state (up/down) and notify the host
void tud_network_link_state(uint8_t rhport, bool is_up);

// Link speed in bit/s reported to the host: CFG_TUD_NET_LINK_BITRATE, or the USB bus speed when it is 0
TU_ATTR_ALWAYS_INLINE static inline uint32_t tud_network_link_bitrate(void) {
  if (CFG_TUD_NET_LINK_BITRATE) {
    return (uint32_t) (CFG_TUD_NET_LINK_BITRATE);
  }
  const tusb_speed_t speed = tud_speed_get();
  // the notification field is 32-bit bits/s: 5 Gbps exceeds UINT32_MAX, report the cap
  return (speed == TUSB_SPEED_SUPER) ? UINT32_MAX : (speed == TUSB_SPEED_HIGH) ? 480000000U : 12000000U;
}

//--------------------------------------------------------------------+
// INTERNAL USBD-CLASS DRIVER API
//--------------------------------------------------------------------+
void     netd_init            (void);
bool     netd_deinit          (void);
void     netd_reset           (uint8_t rhport);
uint16_t netd_open            (uint8_t rhport, tusb_desc_interface_t const * itf_desc, uint16_t max_len);
bool     netd_control_xfer_cb (uint8_t rhport, uint8_t stage, tusb_control_request_t const * request);
bool     netd_xfer_cb         (uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes);
void     netd_report          (uint8_t *buf, uint16_t len);

#ifdef __cplusplus
 }
#endif

#endif /* TUSB_NET_DEVICE_H_ */
