/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Sylvain Munaut <tnt@246tNt.com>
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if (CFG_TUD_ENABLED && CFG_TUD_DFU_RUNTIME)

#include "device/usbd.h"
#include "device/usbd_pvt.h"

#include "dfu_rt_device.h"

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF
//--------------------------------------------------------------------+

// Level where CFG_TUSB_DEBUG must be at least for this driver is logged
#ifndef CFG_TUD_DFU_RUNTIME_LOG_LEVEL
  #define CFG_TUD_DFU_RUNTIME_LOG_LEVEL   CFG_TUD_LOG_LEVEL
#endif

#define TU_LOG_DRV(...)   TU_LOG(CFG_TUD_DFU_RUNTIME_LOG_LEVEL, __VA_ARGS__)

//--------------------------------------------------------------------+
// INTERNAL OBJECT & FUNCTION DECLARATION
//--------------------------------------------------------------------+
static struct {
  uint32_t detach_start_ms;   // DFU_DETACH received
  uint16_t detach_timeout_ms; // of the pending detach
  uint16_t desc_timeout_ms;   // functional descriptor wDetachTimeOut
  uint8_t  attrs;             // functional descriptor bmAttributes
  uint8_t  state;             // APP_IDLE or APP_DETACH, read it with get_state()
} _dfu_rt;

// Nothing runs when the detach timer elapses: the timeout to appIDLE is applied when the state is next needed.
static uint8_t get_state(void) {
  if (_dfu_rt.state == APP_DETACH &&
      (uint32_t) (tusb_time_millis_api() - _dfu_rt.detach_start_ms) > _dfu_rt.detach_timeout_ms) {
    _dfu_rt.state = APP_IDLE;
  }
  return _dfu_rt.state;
}

//--------------------------------------------------------------------+
// USBD Driver API
//--------------------------------------------------------------------+
void dfu_rtd_init(void) {
  tu_varclr(&_dfu_rt);
}

bool dfu_rtd_deinit(void) {
  tu_varclr(&_dfu_rt);
  return true;
}

// DFU 1.1 5.1: without bitWillDetach, a bus reset before the detach timeout is the cue to enter DFU mode. usbd also
// calls this for an unplug and a configuration change, which it does not tell apart.
void dfu_rtd_reset(uint8_t rhport) {
  (void) rhport;
  const bool enter_dfu = (get_state() == APP_DETACH) && !(_dfu_rt.attrs & DFU_ATTR_WILL_DETACH);
  tu_varclr(&_dfu_rt); // before the callback, which may not return or may run tud_task()
  if (enter_dfu) {
    tud_dfu_runtime_reboot_to_dfu_cb();
  }
}

uint16_t dfu_rtd_open(uint8_t rhport, tusb_desc_interface_t const * itf_desc, uint16_t max_len)
{
  (void) rhport;

  // Ensure this is DFU Runtime, class must be checked too since other classes
  // use same subclass and protocol values (e.g. Bluetooth E0/01/01)
  TU_VERIFY((itf_desc->bInterfaceClass == TUSB_CLASS_APPLICATION_SPECIFIC) &&
            (itf_desc->bInterfaceSubClass == TUD_DFU_APP_SUBCLASS) &&
            (itf_desc->bInterfaceProtocol == DFU_PROTOCOL_RT), 0);

  uint8_t const * p_desc = tu_desc_next( itf_desc );
  uint16_t drv_len = sizeof(tusb_desc_interface_t);

  uint8_t const * desc_end = (uint8_t const *) itf_desc + max_len;
  if ( tu_desc_in_bounds(p_desc, desc_end) && TUSB_DESC_FUNCTIONAL == tu_desc_type(p_desc) )
  {
    // only the fields read here have to be there
    if ( tu_desc_len_valid(p_desc, desc_end, offsetof(tusb_desc_dfu_functional_t, wTransferSize)) ) {
      tusb_desc_dfu_functional_t const * desc_func = (tusb_desc_dfu_functional_t const *) p_desc;
      _dfu_rt.attrs           = desc_func->bAttributes;
      _dfu_rt.desc_timeout_ms = tu_le16toh(desc_func->wDetachTimeOut);
    }
    drv_len += tu_desc_len(p_desc);
    p_desc   = tu_desc_next(p_desc);
  }

  return drv_len;
}

// Invoked when a control transfer occurred on an interface of this class
// Driver response accordingly to the request and the transfer stage (setup/data/ack)
// return false to stall control endpoint (e.g unsupported request)
bool dfu_rtd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const * request)
{
  TU_VERIFY(request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_INTERFACE);

  if ( stage != CONTROL_STAGE_SETUP ) {
    if ( stage == CONTROL_STAGE_ACK && request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS &&
         request->bRequest == DFU_REQUEST_DETACH && (_dfu_rt.attrs & DFU_ATTR_WILL_DETACH) ) {
      tud_dfu_runtime_reboot_to_dfu_cb();
    }
    return true;
  }

  // dfu-util will try to claim the interface with SET_INTERFACE request before sending DFU request
  if ( TUSB_REQ_TYPE_STANDARD == request->bmRequestType_bit.type &&
       TUSB_REQ_SET_INTERFACE == request->bRequest )
  {
    tud_control_status(rhport, request);
    return true;
  }

  // Handle class request only from here
  TU_VERIFY(request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS);

  // DFU 1.1 Table 3.1 gives each request's direction; a wrong one is "any other request" (A.2.1, A.2.2)
  const bool dir_in = (request->bmRequestType_bit.direction == TUSB_DIR_IN);
  switch (request->bRequest)
  {
    case DFU_REQUEST_DETACH:
      if (dir_in || get_state() == APP_DETACH) break;
      TU_LOG_DRV("  DFU RT Request: DETACH\r\n");
      // Armed on receipt (A.2.1), so a bus reset reported ahead of the status stage's completion still finds it.
      // wTimeout may only shorten wDetachTimeOut (Table 4.2). TinyUSB treats 0 as a request to use wDetachTimeOut.
      _dfu_rt.detach_timeout_ms =
        request->wValue ? tu_min16(request->wValue, _dfu_rt.desc_timeout_ms) : _dfu_rt.desc_timeout_ms;
      _dfu_rt.detach_start_ms = tusb_time_millis_api();
      _dfu_rt.state           = APP_DETACH;
      tud_control_status(rhport, request);
      return true;

    case DFU_REQUEST_GETSTATUS: {
      if (!dir_in) break;
      TU_LOG_DRV("  DFU RT Request: GETSTATUS\r\n");
      dfu_status_response_t resp;
      // Status = OK, Poll timeout is ignored during RT, IString = 0
      TU_VERIFY(tu_memset_s(&resp, sizeof(resp), 0x00, sizeof(resp))==0);
      resp.bState = get_state();
      tud_control_xfer(rhport, request, &resp, sizeof(dfu_status_response_t));
      return true;
    }

    case DFU_REQUEST_GETSTATE: {
      if (!dir_in) break;
      TU_LOG_DRV("  DFU RT Request: GETSTATE\r\n");
      uint8_t state = get_state();
      tud_control_xfer(rhport, request, &state, sizeof(state));
      return true;
    }

    default: break;
  }

  TU_LOG_DRV("  DFU RT Unexpected Request: %d\r\n", request->bRequest);
  _dfu_rt.state = APP_IDLE; // DFU 1.1 A.2.2: any other request stalls and cancels a pending detach
  return false;
}

#endif
