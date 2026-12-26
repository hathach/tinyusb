/*
 * SPDX-FileCopyrightText: Copyright (c) 2025 Ennebi Elettronica (https://ennebielettronica.com)
 * SPDX-FileCopyrightText: Copyright (c) 2025 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if (CFG_TUD_ENABLED && CFG_TUD_MTP)

//--------------------------------------------------------------------+
// INCLUDE
//--------------------------------------------------------------------+
#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"

#include "mtp_device.h"

// Level where CFG_TUSB_DEBUG must be at least for this driver is logged
#ifndef CFG_TUD_MTP_LOG_LEVEL
  #define CFG_TUD_MTP_LOG_LEVEL   CFG_TUD_LOG_LEVEL
#endif

#define TU_LOG_DRV(...)   TU_LOG(CFG_TUD_MTP_LOG_LEVEL, __VA_ARGS__)

//--------------------------------------------------------------------+
// Weak stubs: invoked if no strong implementation is available
//--------------------------------------------------------------------+
TU_ATTR_WEAK bool tud_mtp_request_cancel_cb(tud_mtp_request_cb_data_t* cb_data) {
  (void) cb_data;
  return false;
}
TU_ATTR_WEAK bool tud_mtp_request_device_reset_cb(tud_mtp_request_cb_data_t* cb_data) {
  (void) cb_data;
  return false;
}
TU_ATTR_WEAK int32_t tud_mtp_request_get_extended_event_cb(tud_mtp_request_cb_data_t* cb_data) {
  (void) cb_data;
  return -1;
}
TU_ATTR_WEAK int32_t tud_mtp_request_get_device_status_cb(tud_mtp_request_cb_data_t* cb_data) {
  (void) cb_data;
  return -1;
}
TU_ATTR_WEAK bool tud_mtp_request_vendor_cb(tud_mtp_request_cb_data_t* cb_data) {
  (void) cb_data;
  return false;
}
TU_ATTR_WEAK int32_t tud_mtp_command_received_cb(tud_mtp_cb_data_t * cb_data) {
  (void) cb_data;
  return -1;
}
// Data callbacks default to 0 (continue): a negative return stalls
TU_ATTR_WEAK int32_t tud_mtp_data_xfer_cb(tud_mtp_cb_data_t* cb_data) {
  (void) cb_data;
  return 0;
}
TU_ATTR_WEAK int32_t tud_mtp_data_complete_cb(tud_mtp_cb_data_t* cb_data) {
  (void) cb_data;
  return 0;
}
TU_ATTR_WEAK int32_t tud_mtp_response_complete_cb(tud_mtp_cb_data_t* cb_data) {
  (void) cb_data;
  return -1;
}

//--------------------------------------------------------------------+
// STRUCT
//--------------------------------------------------------------------+
typedef struct {
  uint8_t rhport;
  uint8_t itf_num;
  uint8_t ep_in;
  uint8_t ep_out;

  uint8_t ep_event;
  uint16_t ep_sz_in; // bulk IN max packet size of the live link: up to 64 FS / 512 HS / 1024 SS
  uint16_t ep_sz_out; // same for bulk OUT
  // Bulk Only Transfer (BOT) Protocol
  uint8_t  phase;
  bool out_cancelled; // the command read was armed for a data OUT the host cancelled, and may hold packets of it
  bool cmd_waiting; // the saved command waits for a data IN abandoned on Cancel to retire
  bool out_first;   // data OUT: the next packet starts with the container header
  bool out_owed;    // data OUT callback running for a packet that does not end the phase

  uint32_t total_len;
  uint32_t xferred_len;

  uint32_t session_id;
  mtp_container_command_t command;
  mtp_container_header_t io_header;

  TU_ATTR_ALIGNED(4) uint8_t control_buf[CFG_TUD_MTP_EP_CONTROL_BUFSIZE];
} mtpd_interface_t;

TU_VERIFY_STATIC(CFG_TUD_MTP_EP_BUFSIZE <= UINT16_MAX, "usbd_edpt_xfer() length is 16-bit");
// A data OUT phase of unknown length ends on a short packet, seen as a read shorter than the
// buffer: the buffer has to be a whole number of bulk packets.
TU_VERIFY_STATIC(CFG_TUD_MTP_EP_BUFSIZE % TUD_EPSIZE_BULK_MAX == 0,
                 "CFG_TUD_MTP_EP_BUFSIZE must be a multiple of the bulk max packet size");
// the OUT ZLP test in mtpd_xfer_cb() masks with CFG_TUD_MTP_EP_BUFSIZE - 1
TU_VERIFY_STATIC((CFG_TUD_MTP_EP_BUFSIZE & (CFG_TUD_MTP_EP_BUFSIZE - 1)) == 0,
                 "CFG_TUD_MTP_EP_BUFSIZE must be a power of 2");

typedef struct {
  TUD_EPBUF_DEF(buf, CFG_TUD_MTP_EP_BUFSIZE);
  TUD_EPBUF_TYPE_DEF(mtp_event_t, buf_event);
} mtpd_epbuf_t;

//--------------------------------------------------------------------+
// INTERNAL FUNCTION DECLARATION
//--------------------------------------------------------------------+
static mtpd_interface_t _mtpd_itf;
CFG_TUD_MEM_SECTION static mtpd_epbuf_t _mtpd_epbuf;

static void preprocess_cmd(mtpd_interface_t* p_mtp, tud_mtp_cb_data_t* cb_data);

//--------------------------------------------------------------------+
// Debug
//--------------------------------------------------------------------+
#if CFG_TUSB_DEBUG >= CFG_TUD_MTP_LOG_LEVEL

TU_ATTR_UNUSED static tu_lookup_entry_t const _mpt_op_lookup[] = {
{.key = MTP_OP_UNDEFINED                    , .data = "Undefined"                 } ,
{.key = MTP_OP_GET_DEVICE_INFO              , .data = "GetDeviceInfo"             } ,
{.key = MTP_OP_OPEN_SESSION                 , .data = "OpenSession"               } ,
{.key = MTP_OP_CLOSE_SESSION                , .data = "CloseSession"              } ,
{.key = MTP_OP_GET_STORAGE_IDS              , .data = "GetStorageIDs"             } ,
{.key = MTP_OP_GET_STORAGE_INFO             , .data = "GetStorageInfo"            } ,
{.key = MTP_OP_GET_NUM_OBJECTS              , .data = "GetNumObjects"             } ,
{.key = MTP_OP_GET_OBJECT_HANDLES           , .data = "GetObjectHandles"          } ,
{.key = MTP_OP_GET_OBJECT_INFO              , .data = "GetObjectInfo"             } ,
{.key = MTP_OP_GET_OBJECT                   , .data = "GetObject"                 } ,
{.key = MTP_OP_GET_THUMB                    , .data = "GetThumb"                  } ,
{.key = MTP_OP_DELETE_OBJECT                , .data = "DeleteObject"              } ,
{.key = MTP_OP_SEND_OBJECT_INFO             , .data = "SendObjectInfo"            } ,
{.key = MTP_OP_SEND_OBJECT                  , .data = "SendObject"                } ,
{.key = MTP_OP_INITIATE_CAPTURE             , .data = "InitiateCapture"           } ,
{.key = MTP_OP_FORMAT_STORE                 , .data = "FormatStore"               } ,
{.key = MTP_OP_RESET_DEVICE                 , .data = "ResetDevice"               } ,
{.key = MTP_OP_SELF_TEST                    , .data = "SelfTest"                  } ,
{.key = MTP_OP_SET_OBJECT_PROTECTION        , .data = "SetObjectProtection"       } ,
{.key = MTP_OP_POWER_DOWN                   , .data = "PowerDown"                 } ,
{.key = MTP_OP_GET_DEVICE_PROP_DESC         , .data = "GetDevicePropDesc"         } ,
{.key = MTP_OP_GET_DEVICE_PROP_VALUE        , .data = "GetDevicePropValue"        } ,
{.key = MTP_OP_SET_DEVICE_PROP_VALUE        , .data = "SetDevicePropValue"        } ,
{.key = MTP_OP_RESET_DEVICE_PROP_VALUE      , .data = "ResetDevicePropValue"      } ,
{.key = MTP_OP_TERMINATE_OPEN_CAPTURE       , .data = "TerminateOpenCapture"      } ,
{.key = MTP_OP_MOVE_OBJECT                  , .data = "MoveObject"                } ,
{.key = MTP_OP_COPY_OBJECT                  , .data = "CopyObject"                } ,
{.key = MTP_OP_GET_PARTIAL_OBJECT           , .data = "GetPartialObject"          } ,
{.key = MTP_OP_INITIATE_OPEN_CAPTURE        , .data = "InitiateOpenCapture"       } ,
{.key = MTP_OP_GET_OBJECT_PROPS_SUPPORTED   , .data = "GetObjectPropsSupported"   } ,
{.key = MTP_OP_GET_OBJECT_PROP_DESC         , .data = "GetObjectPropDesc"         } ,
{.key = MTP_OP_GET_OBJECT_PROP_VALUE        , .data = "GetObjectPropValue"        } ,
{.key = MTP_OP_SET_OBJECT_PROP_VALUE        , .data = "SetObjectPropValue"        } ,
{.key = MTP_OP_GET_OBJECT_PROPLIST          , .data = "GetObjectPropList"         } ,
{.key = MTP_OP_GET_OBJECT_PROP_REFERENCES   , .data = "GetObjectPropReferences"   } ,
{.key = MTP_OP_GET_SERVICE_IDS              , .data = "GetServiceIDs"             } ,
{.key = MTP_OP_GET_SERVICE_INFO             , .data = "GetServiceInfo"            } ,
{.key = MTP_OP_GET_SERVICE_CAPABILITIES     , .data = "GetServiceCapabilities"    } ,
{.key = MTP_OP_GET_SERVICE_PROP_DESC        , .data = "GetServicePropDesc"        } ,
{.key = MTP_OP_GET_OBJECT_PROP_LIST         , .data = "GetObjectPropList"         } ,
{.key = MTP_OP_SET_OBJECT_PROP_LIST         , .data = "SetObjectPropList"         } ,
{.key = MTP_OP_GET_INTERDEPENDENT_PROP_DESC , .data = "GetInterdependentPropDesc" } ,
{.key = MTP_OP_SEND_OBJECT_PROP_LIST        , .data = "SendObjectPropList"        }
};

TU_ATTR_UNUSED static tu_lookup_table_t const _mtp_op_table = {
  .count = TU_ARRAY_SIZE(_mpt_op_lookup),
  .items = _mpt_op_lookup
};

TU_ATTR_UNUSED static const char* _mtp_phase_str[] = {
  "Command",
  "Data",
  "Data Complete",
  "Response",
  "Error"
};

#endif


//--------------------------------------------------------------------+
// Helper
//--------------------------------------------------------------------+
static bool prepare_new_command(mtpd_interface_t* p_mtp) {
  p_mtp->phase = MTP_PHASE_COMMAND;
  if (usbd_edpt_busy(p_mtp->rhport, p_mtp->ep_out)) {
    return true; // a read is already outstanding and will receive the command block
  }
  p_mtp->out_cancelled = false;
  if (!usbd_edpt_xfer(p_mtp->rhport, p_mtp->ep_out, _mtpd_epbuf.buf, CFG_TUD_MTP_EP_BUFSIZE, false)) {
    p_mtp->phase = MTP_PHASE_ERROR; // nothing armed to receive the next command
    return false;
  }
  return true;
}

static void halt_bulk_endpoints(mtpd_interface_t* p_mtp) {
  usbd_edpt_stall(p_mtp->rhport, p_mtp->ep_out);
  usbd_edpt_stall(p_mtp->rhport, p_mtp->ep_in);
}

// A refused command read halts both bulk endpoints rather than idle with nothing armed: Get Device
// Status reports them, and the host clearing both retries the read.
static void prepare_new_command_or_halt(mtpd_interface_t* p_mtp) {
  if (!prepare_new_command(p_mtp)) {
    halt_bulk_endpoints(p_mtp);
  }
}

// Hand the command saved in p_mtp->command to the application; the endpoint buffer still holds it
static void dispatch_command(mtpd_interface_t* p_mtp) {
  mtp_generic_container_t* p_container = (mtp_generic_container_t*) _mtpd_epbuf.buf;
  tud_mtp_cb_data_t cb_data = {
    .idx = 0,
    .phase = MTP_PHASE_COMMAND,
    .session_id = p_mtp->session_id,
    .command_container = &p_mtp->command,
    .io_container = {
      .header = &p_container->header,
      .payload = p_container->payload,
      .payload_bytes = CFG_TUD_MTP_EP_BUFSIZE - sizeof(mtp_container_header_t)
    },
    .xfer_result = XFER_RESULT_SUCCESS,
    .total_xferred_bytes = 0
  };
  p_container->header.len = sizeof(mtp_container_header_t); // default container to header only
  preprocess_cmd(p_mtp, &cb_data);
  if (tud_mtp_command_received_cb(&cb_data) < 0) {
    p_mtp->phase = MTP_PHASE_ERROR;
  }
}

static void dispatch_waiting_command(void* param);

// Run the waiting command behind every completion queued so far, so that one of the abandoned data
// IN is absorbed before anything new is queued on ep_in: usbd_edpt_abort() does not drop a queued
// completion. Refused, it cannot be ordered: ERROR, the host recovers through Get Device Status.
static void wait_out_queued_completions(mtpd_interface_t* p_mtp) {
  if (!usbd_defer_func_after_queue(dispatch_waiting_command, NULL)) {
    p_mtp->cmd_waiting = false;
    p_mtp->phase = MTP_PHASE_ERROR;
  }
}

static void dispatch_waiting_command(void* param) {
  (void) param;
  mtpd_interface_t* p_mtp = &_mtpd_itf;
  if (!p_mtp->cmd_waiting) {
    return; // dropped by a bus reset or Device Reset
  }
  if (usbd_edpt_busy(p_mtp->rhport, p_mtp->ep_in)) {
    // not drained, the host follows Still Image CDD 1.0 7.2.1.1: retire it, then wait out a
    // completion it may have queued before the abort
    usbd_edpt_abort(p_mtp->rhport, p_mtp->ep_in);
    wait_out_queued_completions(p_mtp);
  } else {
    p_mtp->cmd_waiting = false;
    dispatch_command(p_mtp);
  }
  if (p_mtp->phase == MTP_PHASE_ERROR) {
    halt_bulk_endpoints(p_mtp);
  }
}

// Data IN: the zero-length packet that terminates the data phase; false (after TU_ASSERT's
// diagnostics) sends the caller to ERROR
static bool queue_zlp_in(mtpd_interface_t* p_mtp, uint8_t ep_addr) {
  TU_LOG_DRV("  queue ZLP IN\r\n");
  TU_VERIFY(usbd_edpt_claim(p_mtp->rhport, ep_addr));
  TU_ASSERT(usbd_edpt_xfer(p_mtp->rhport, ep_addr, NULL, 0, false));
  return true;
}

// Always full-size, also for the terminating ZLP: a read left over from a transaction the host
// abandoned (cancel/reset) can then still receive the next command block.
static bool arm_out_read(mtpd_interface_t* p_mtp) {
  usbd_edpt_rx_consume(p_mtp->rhport, p_mtp->ep_out); // arming a new receive relinquishes the previous data
  TU_VERIFY(usbd_edpt_claim(p_mtp->rhport, p_mtp->ep_out));
  TU_ASSERT(usbd_edpt_xfer(p_mtp->rhport, p_mtp->ep_out, _mtpd_epbuf.buf, CFG_TUD_MTP_EP_BUFSIZE, false));
  return true;
}

bool tud_mtp_data_send(mtp_container_info_t *p_container) {
  mtpd_interface_t *p_mtp = &_mtpd_itf;
  const uint8_t prev_phase = p_mtp->phase;
  if (p_mtp->phase == MTP_PHASE_COMMAND) {
    // 1st data block: header + payload
    p_mtp->phase = MTP_PHASE_DATA;
    p_mtp->out_first = false;
    p_mtp->xferred_len = 0;
    p_mtp->total_len   = p_container->header->len;

    p_container->header->type           = MTP_CONTAINER_TYPE_DATA_BLOCK;
    p_container->header->transaction_id = p_mtp->command.header.transaction_id;
    p_mtp->io_header                    = *p_container->header; // save header for subsequent data
  }

  const uint16_t xact_len = (uint16_t)tu_min32(p_mtp->total_len - p_mtp->xferred_len, CFG_TUD_MTP_EP_BUFSIZE);

  TU_LOG_DRV("  MTP Data IN: xferred_len/total_len=%lu/%lu, xact_len=%u\r\n", p_mtp->xferred_len, p_mtp->total_len,
             xact_len);
  if (xact_len) {
    // a refused transfer also releases the claim
    if (!usbd_edpt_claim(p_mtp->rhport, p_mtp->ep_in) ||
        !usbd_edpt_xfer(p_mtp->rhport, p_mtp->ep_in, _mtpd_epbuf.buf, xact_len, false)) {
      p_mtp->phase = prev_phase; // no data phase started: the app can retry later
      return false;
    }
  }
  return true;
}

bool tud_mtp_data_receive(mtp_container_info_t *p_container) {
  mtpd_interface_t *p_mtp = &_mtpd_itf;
  const uint8_t prev_phase = p_mtp->phase;
  if (p_mtp->phase == MTP_PHASE_COMMAND) {
    // 1st data block: header + payload
    p_mtp->phase       = MTP_PHASE_DATA;
    p_mtp->out_first   = true;
    p_mtp->xferred_len = 0;
    p_mtp->total_len   = p_container->header->len;
  }

  TU_LOG_DRV("  MTP Data OUT: xferred_len/total_len=%lu/%lu\r\n", p_mtp->xferred_len, p_mtp->total_len);
  if (!arm_out_read(p_mtp)) {
    p_mtp->phase = prev_phase; // no data phase started: the app can retry later
    return false;
  }
  return true;
}

bool tud_mtp_response_send(mtp_container_info_t* p_container) {
  mtpd_interface_t* p_mtp = &_mtpd_itf;
  mtp_generic_container_t* epbuf = (mtp_generic_container_t*) _mtpd_epbuf.buf;

  const uint32_t len = p_container->header->len;
  TU_VERIFY(len >= sizeof(mtp_container_header_t) && len <= CFG_TUD_MTP_EP_BUFSIZE);

  if (p_mtp->out_owed) {
    // Answered while the host still owes data: device-initiated cancel, the bulk endpoints are
    // halted once the data callback returns. Queue nothing on ep_in: a DCD that kept a loaded IN
    // packet across the stall and clear-halt would hand this response to the next command.
    p_mtp->phase = MTP_PHASE_RESPONSE;
    return true;
  }

  TU_VERIFY(usbd_edpt_claim(p_mtp->rhport, p_mtp->ep_in));

  // Headerless view (2nd+ data packet): its header lives in io_header and its payload starts where
  // the header goes, so move the payload down before copying the header in.
  const bool external_header = (p_container->header != &epbuf->header);
  if (external_header) {
    memmove(epbuf->payload, p_container->payload, len - sizeof(mtp_container_header_t));
    epbuf->header = *p_container->header;
  }
  epbuf->header.type = MTP_CONTAINER_TYPE_RESPONSE_BLOCK;
  epbuf->header.transaction_id = p_mtp->command.header.transaction_id;

  const uint8_t prev_phase = p_mtp->phase;
  p_mtp->phase = MTP_PHASE_RESPONSE;
  if (!usbd_edpt_xfer(p_mtp->rhport, p_mtp->ep_in, (uint8_t*) epbuf, (uint16_t) len, false)) {
    p_mtp->phase = prev_phase;
    if (external_header) {
      // undo the move so that a retry with the same headerless view packs the same payload
      memmove(p_container->payload, epbuf->payload, len - sizeof(mtp_container_header_t));
    }
    return false;
  }
  return true;
}

bool tud_mtp_mounted(void) {
  mtpd_interface_t* p_mtp = &_mtpd_itf;
  return p_mtp->ep_out != 0 && p_mtp->ep_in != 0;
}

bool tud_mtp_event_send(mtp_event_t* event) {
  mtpd_interface_t* p_mtp = &_mtpd_itf;
  TU_VERIFY(p_mtp->ep_event != 0);
  TU_VERIFY(usbd_edpt_claim(p_mtp->rhport, p_mtp->ep_event)); // fails while the previous event is in flight
  _mtpd_epbuf.buf_event = *event;
  return usbd_edpt_xfer(p_mtp->rhport, p_mtp->ep_event, (uint8_t*) &_mtpd_epbuf.buf_event, sizeof(mtp_event_t), false);
}

//--------------------------------------------------------------------+
// USBD Driver API
//--------------------------------------------------------------------+
void mtpd_init(void) {
  tu_memclr(&_mtpd_itf, sizeof(mtpd_interface_t));
}

bool mtpd_deinit(void) {
  return true; // nothing to do
}

void mtpd_reset(uint8_t rhport) {
  (void) rhport;
  tu_memclr(&_mtpd_itf, sizeof(mtpd_interface_t));
}

uint16_t mtpd_open(uint8_t rhport, tusb_desc_interface_t const* itf_desc, uint16_t max_len) {
  // only support PIMA 15470 protocol
  TU_VERIFY(TUSB_CLASS_IMAGE == itf_desc->bInterfaceClass &&
            MTP_SUBCLASS_STILL_IMAGE == itf_desc->bInterfaceSubClass &&
            MTP_PROTOCOL_PIMA_15470 == itf_desc->bInterfaceProtocol, 0);

  const uint8_t* desc_end = (const uint8_t*) itf_desc + max_len;
  // mtp driver length is fixed
  uint16_t mtpd_itf_size = sizeof(tusb_desc_interface_t) + 3 * sizeof(tusb_desc_endpoint_t);
  // SuperSpeed configuration: every endpoint descriptor is followed by a companion descriptor
  mtpd_itf_size += usbd_ss_ep_companion_len(tu_desc_next(itf_desc), desc_end, 3);

  // Max length must be at least 1 interface + 3 endpoints
  TU_ASSERT(itf_desc->bNumEndpoints == 3 && max_len >= mtpd_itf_size);
  mtpd_interface_t* p_mtp = &_mtpd_itf;
  tu_memclr(p_mtp, sizeof(mtpd_interface_t));
  p_mtp->rhport = rhport;
  p_mtp->itf_num = itf_desc->bInterfaceNumber;

  // Open interrupt IN endpoint
  const tusb_desc_endpoint_t* ep_desc_int = (const tusb_desc_endpoint_t*) tu_desc_next(itf_desc);
  TU_ASSERT(ep_desc_int->bDescriptorType == TUSB_DESC_ENDPOINT && ep_desc_int->bmAttributes.xfer == TUSB_XFER_INTERRUPT, 0);
  TU_ASSERT(usbd_edpt_open(rhport, ep_desc_int), 0);
  p_mtp->ep_event = ep_desc_int->bEndpointAddress;

  // Open endpoint pair
  const uint8_t* p_bulk = usbd_skip_ss_ep_companion(tu_desc_next(ep_desc_int), desc_end);
  const tusb_desc_endpoint_t* ep_desc_bulk = (const tusb_desc_endpoint_t*) p_bulk;
  TU_ASSERT(usbd_open_edpt_pair(rhport, (const uint8_t*)ep_desc_bulk, desc_end, 2, TUSB_XFER_BULK, &p_mtp->ep_out, &p_mtp->ep_in), 0);
  TU_ASSERT(prepare_new_command(p_mtp), 0);

  // full-speed bulk IN and OUT may report different wMaxPacketSize; data IN ends against the IN one
  const tusb_desc_endpoint_t* ep_desc_bulk2 = (const tusb_desc_endpoint_t*) usbd_skip_ss_ep_companion(tu_desc_next(ep_desc_bulk), desc_end);
  const bool in_first = (tu_edpt_dir(ep_desc_bulk->bEndpointAddress) == TUSB_DIR_IN);
  p_mtp->ep_sz_in = tu_edpt_packet_size(in_first ? ep_desc_bulk : ep_desc_bulk2);
  p_mtp->ep_sz_out = tu_edpt_packet_size(in_first ? ep_desc_bulk2 : ep_desc_bulk);

  return mtpd_itf_size;
}

// Invoked when a control transfer occurred on an interface of this class
// Driver response accordingly to the request and the transfer stage (setup/data/ack)
// return false to stall control endpoint (e.g unsupported request)
bool mtpd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
  mtpd_interface_t* p_mtp = &_mtpd_itf;
  tud_mtp_request_cb_data_t cb_data = {
    .idx = 0,
    .stage = stage,
    .session_id = p_mtp->session_id,
    .request = request,
    .buf = p_mtp->control_buf,
    .bufsize = request->wLength,
  };

  // The only standard requests usbd forwards for a driver's own endpoints are the halt features,
  // which usbd has already applied; the class only has to re-arm what it owns. Standard requests
  // to the interface (GET_INTERFACE, SET_INTERFACE, GET_STATUS) must NOT be claimed here: usbd
  // treats a true return as "handled" and would skip the fallback that is mandated to answer them.
  if (TUSB_REQ_TYPE_STANDARD == request->bmRequestType_bit.type &&
      TUSB_REQ_RCPT_ENDPOINT == request->bmRequestType_bit.recipient) {
    if (stage == CONTROL_STAGE_SETUP && TUSB_REQ_CLEAR_FEATURE == request->bRequest &&
        TUSB_REQ_FEATURE_EDPT_HALT == request->wValue) {
      // Still Image CDD 1.0 cases 8-13: the host clears the halt on each bulk endpoint, in any
      // order; listen again only once both are clear.
      if (p_mtp->phase == MTP_PHASE_ERROR &&
          !usbd_edpt_stalled(rhport, p_mtp->ep_in) && usbd_edpt_ready(rhport, p_mtp->ep_out)) {
        prepare_new_command_or_halt(p_mtp);
      }
    }
    return true;
  }

  switch (request->bRequest) {
    case MTP_REQ_CANCEL:
      TU_LOG_DRV("  MTP request: Cancel\n");
      if (stage == CONTROL_STAGE_SETUP) {
        return tud_control_xfer(rhport, request, p_mtp->control_buf, CFG_TUD_MTP_EP_CONTROL_BUFSIZE);
      } else if (stage == CONTROL_STAGE_ACK) {
        // Only a data phase is abandoned; any other phase holds the next command or a response.
        // A data IN may still be queued. Not aborted here: that resets the IN toggle under a host
        // that drains it (libmtp). A host following Still Image CDD 1.0 7.2.1.1 issues no more IN
        // tokens, and the next command retires it.
        if (p_mtp->phase == MTP_PHASE_DATA || p_mtp->phase == MTP_PHASE_DATA_COMPLETE) {
          // with smaller packets the 12 to 32 byte command block cannot be told from the data ahead of it
          p_mtp->out_cancelled = (p_mtp->ep_sz_out >= TUSB_EPSIZE_BULK_FS);
          prepare_new_command_or_halt(p_mtp);
        }
        return tud_mtp_request_cancel_cb(&cb_data);
      }
      break;

    case MTP_REQ_GET_EXT_EVENT_DATA:
      TU_LOG_DRV("  MTP request: Get Extended Event Data\n");
      if (stage == CONTROL_STAGE_SETUP) {
        const int32_t len = tud_mtp_request_get_extended_event_cb(&cb_data);
        TU_VERIFY(len > 0);
        return tud_control_xfer(rhport,request, p_mtp->control_buf, (uint16_t) len);
      }
      break;

    case MTP_REQ_RESET:
      TU_LOG_DRV("  MTP request: Device Reset\n");
      // used by the host to return the Still Image Capture Device to the Idle state after the Bulk-pipe has stalled
      if (stage == CONTROL_STAGE_SETUP) {
        // Return both bulk endpoints to idle. An endpoint that is busy but not stalled still
        // owns a transfer the host abandoned (e.g. a data IN left undrained after Cancel), and
        // no completion will ever release its claim, so every later claim on it would fail.
        usbd_edpt_abort(rhport, p_mtp->ep_out);
        usbd_edpt_abort(rhport, p_mtp->ep_in);
        p_mtp->cmd_waiting = false;
        // no data stage: the status stage must be armed explicitly, otherwise the request
        // never completes and CONTROL_STAGE_ACK below is never reached
        tud_control_status(rhport, request);
      } else if (stage == CONTROL_STAGE_ACK) {
        prepare_new_command_or_halt(p_mtp);
        return tud_mtp_request_device_reset_cb(&cb_data);
      }
      break;

    case MTP_REQ_GET_DEVICE_STATUS: {
      TU_LOG_DRV("  MTP request: Get Device Status\n");
      if (stage == CONTROL_STAGE_SETUP) {
        if (p_mtp->phase == MTP_PHASE_ERROR) {
          // Still Image CDD 1.0 cases 8-13: report the halted bulk endpoints for the host to clear
          uint16_t* buf16 = (uint16_t*)(uintptr_t) p_mtp->control_buf;
          buf16[0] = 8;
          buf16[1] = MTP_RESP_TRANSACTION_CANCELLED;
          buf16[2] = p_mtp->ep_in;
          buf16[3] = p_mtp->ep_out;
          return tud_control_xfer(rhport, request, p_mtp->control_buf, 8);
        }
        const int32_t len = tud_mtp_request_get_device_status_cb(&cb_data);
        TU_VERIFY(len > 0);
        return tud_control_xfer(rhport, request, p_mtp->control_buf, (uint16_t) len);
      }
      break;
    }

    default:
      return tud_mtp_request_vendor_cb(&cb_data);
  }

  return true;
}

// Transfer on bulk endpoints
bool mtpd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t event, uint32_t xferred_bytes) {
  if (ep_addr == _mtpd_itf.ep_event) {
    // nothing to do
    return true;
  }

  mtpd_interface_t* p_mtp = &_mtpd_itf;
  if (p_mtp->cmd_waiting && ep_addr == p_mtp->ep_in) {
    return true; // the abandoned data IN: nothing else is queued on ep_in while the command waits
  }
  mtp_generic_container_t* p_container = (mtp_generic_container_t*) _mtpd_epbuf.buf;

#if CFG_TUSB_DEBUG >= CFG_TUD_MTP_LOG_LEVEL
  const uint16_t code = (p_mtp->phase == MTP_PHASE_COMMAND) ? p_container->header.code : p_mtp->command.header.code;
  TU_LOG_DRV("  MTP %s: %s phase\r\n", (const char *) tu_lookup_find(&_mtp_op_table, code),
    _mtp_phase_str[p_mtp->phase]);
#endif

  const mtp_container_info_t headered_packet = {
    .header = &p_container->header,
    .payload = p_container->payload,
    .payload_bytes = CFG_TUD_MTP_EP_BUFSIZE - sizeof(mtp_container_header_t)
  };

  const mtp_container_info_t headerless_packet = {
    .header = &p_mtp->io_header,
    .payload = _mtpd_epbuf.buf,
    .payload_bytes = CFG_TUD_MTP_EP_BUFSIZE
  };

  tud_mtp_cb_data_t cb_data;
  cb_data.idx = 0;
  cb_data.phase = p_mtp->phase;
  cb_data.session_id = p_mtp->session_id;
  cb_data.command_container = &p_mtp->command;
  cb_data.io_container = headered_packet;
  cb_data.total_xferred_bytes = 0;
  cb_data.xfer_result = event;

  if (event != XFER_RESULT_SUCCESS) {
    // a failed transfer's length is meaningless: a 0-byte failure would pass for a ZLP
    TU_LOG_DRV("  MTP xfer failed: %u\r\n", event);
    p_mtp->phase = MTP_PHASE_ERROR;
  }

  switch (p_mtp->phase) {
    case MTP_PHASE_COMMAND: {
      if (ep_addr == p_mtp->ep_out && p_mtp->out_cancelled) {
        // The host can cancel a data OUT with this read partly filled. A short packet ends a read, so what it holds of
        // the abandoned data is whole packets of 64, 512 or 1024 bytes, and the shorter command block follows them.
        const uint32_t cmd_bytes = xferred_bytes % TUSB_EPSIZE_BULK_FS;
        memmove(_mtpd_epbuf.buf, _mtpd_epbuf.buf + (xferred_bytes - cmd_bytes), cmd_bytes);
        xferred_bytes = cmd_bytes;
        p_mtp->out_cancelled = false;
      }
      if (ep_addr == p_mtp->ep_in || xferred_bytes == 0) {
        // leftover of an abandoned transaction: a data IN the host drained after Cancel, a data OUT
        // without a command behind it, or the host's terminating ZLP. Absorb it and listen again.
        (void) prepare_new_command(p_mtp);
        break;
      }
      // received new command: a header and 0 to 5 whole parameters, all of them delivered (which
      // rules out a runt). Nothing is matched against stale buffer contents.
      const uint32_t cmd_len = p_container->header.len;
      if (cmd_len < sizeof(mtp_container_header_t) || cmd_len > xferred_bytes ||
          cmd_len > sizeof(mtp_container_command_t) || (cmd_len - sizeof(mtp_container_header_t)) % 4 != 0 ||
          p_container->header.type != MTP_CONTAINER_TYPE_COMMAND_BLOCK) {
        p_mtp->phase = MTP_PHASE_ERROR;
        break;
      }
      // absent parameters read as 0, never stale bytes
      memcpy(&p_mtp->command, p_container, cmd_len); // save new command
      tu_memclr((uint8_t*) &p_mtp->command + cmd_len, sizeof(mtp_container_command_t) - cmd_len);
      if (usbd_edpt_busy(rhport, p_mtp->ep_in)) {
        // a data IN abandoned on Cancel: drained with its completion queued behind this one, or
        // never drained
        p_mtp->cmd_waiting = true;
        wait_out_queued_completions(p_mtp);
        break;
      }
      dispatch_command(p_mtp);
      break;
    }

    case MTP_PHASE_DATA: {
      p_mtp->xferred_len += xferred_bytes;
      cb_data.total_xferred_bytes = p_mtp->xferred_len;

      const bool is_data_in = (ep_addr == p_mtp->ep_in);
      // a flag, not xferred_len == xferred_bytes: past 4 GiB of a ContainerLength 0xFFFFFFFF phase
      // the 32-bit count wraps to 0
      const bool is_first_out = !is_data_in && p_mtp->out_first;
      if (is_first_out) {
        p_mtp->out_first = false;
        // the host's container header declares the data phase length; less than a header
        // (including a bare ZLP), or a container that is not this transaction's data block,
        // is a protocol error
        if (xferred_bytes < sizeof(mtp_container_header_t) ||
            p_container->header.len < sizeof(mtp_container_header_t) ||
            p_container->header.type != MTP_CONTAINER_TYPE_DATA_BLOCK ||
            p_container->header.code != p_mtp->command.header.code ||
            p_container->header.transaction_id != p_mtp->command.header.transaction_id) {
          p_mtp->phase = MTP_PHASE_ERROR;
          break;
        }
        p_mtp->total_len = p_container->header.len;
      }

      // For IN endpoint, threshold is bulk max packet size
      // For OUT endpoint, threshold is endpoint buffer size, since we always queue fixed size
      uint16_t threshold;
      if (is_data_in) {
        threshold = p_mtp->ep_sz_in; // the live link's bulk IN MPS
      } else {
        threshold = CFG_TUD_MTP_EP_BUFSIZE;
      }

      // Check completion for IN and OUT separately
      bool is_complete;
      if (is_data_in) {
        // IN completion: short packet, ZLP, or reaching total_len
        is_complete = (xferred_bytes == 0 || xferred_bytes < threshold || p_mtp->xferred_len >= p_mtp->total_len);
      } else if (p_mtp->total_len == UINT32_MAX) {
        // ContainerLength 0xFFFFFFFF: the host did not fit the length in 32 bits (MTP 1.1 Appendix H),
        // so the short packet or ZLP ends the phase. A header-only first packet is Appendix H's split
        // header, not an empty phase (that declares a length of 12).
        is_complete = (xferred_bytes < threshold) && !(is_first_out && xferred_bytes == sizeof(mtp_container_header_t));
        if (is_complete) {
          // the length is now known: the application stops re-arming once total_xferred_bytes reaches it
          p_mtp->total_len = p_mtp->xferred_len;
          if (is_first_out) {
            p_container->header.len = p_mtp->xferred_len;
          } else {
            p_mtp->io_header.len = p_mtp->xferred_len;
          }
        }
      } else {
        // OUT completion: reaching total_len or ZLP only. A short packet does NOT end the phase
        // (an early short packet before total_len is the cancel case, not normal completion).
        is_complete = (p_mtp->xferred_len >= p_mtp->total_len) || ((xferred_bytes == 0 && p_mtp->xferred_len > 0));
      }

      TU_LOG_DRV("  MTP Data %s CB: xferred_bytes=%lu, xferred_len/total_len=%lu/%lu, is_complete=%d\r\n",
                 is_data_in ? "IN" : "OUT", xferred_bytes, p_mtp->xferred_len, p_mtp->total_len, is_complete ? 1 : 0);

      // Send/queue ZLP if packet is full-sized but transfer is complete. OUT must deliver
      // this final payload to the application before arming the read for the terminating
      // ZLP, since both use the same endpoint buffer.
      const bool need_zlp = is_complete && xferred_bytes > 0 && !(xferred_bytes & (threshold - 1));
      if (is_data_in) {
        // Data In
        if (need_zlp) {
          if (queue_zlp_in(p_mtp, ep_addr)) {
            return true;
          }
          p_mtp->phase = MTP_PHASE_ERROR; // endpoint unavailable
          break;
        }
        if (!is_complete) {
          // 2nd+ packet: payload only
          cb_data.io_container = headerless_packet;
          if (tud_mtp_data_xfer_cb(&cb_data) < 0) {
            p_mtp->phase = MTP_PHASE_ERROR;
          }
        }
      } else {
        // Data Out
        if (is_first_out) {
          // 1st OUT packet: header + payload
          p_mtp->io_header = p_container->header; // save header for subsequent transaction
          cb_data.io_container.payload_bytes = xferred_bytes - sizeof(mtp_container_header_t);
        } else {
          // 2nd+ packet: payload only
          cb_data.io_container = headerless_packet;
          cb_data.io_container.payload_bytes = xferred_bytes;
        }
        if (xferred_bytes > 0) {
          p_mtp->out_owed = !is_complete;
          if (tud_mtp_data_xfer_cb(&cb_data) < 0) {
            p_mtp->out_owed = false;
            p_mtp->phase = MTP_PHASE_ERROR; // application aborts: stall rather than arm another read
            break;
          }
          p_mtp->out_owed = false;
        }
        if (!is_complete && p_mtp->phase == MTP_PHASE_RESPONSE) {
          // Answered before the host finished sending: device-initiated cancel. The response was
          // not queued (tud_mtp_response_send), the halt alone ends the transaction.
          p_mtp->phase = MTP_PHASE_ERROR;
          break;
        }
        if (need_zlp) {
          // Arm the terminating ZLP's read only now: it lands in the buffer the payload above was
          // delivered from. A busy endpoint means the application armed its own read instead.
          TU_LOG_DRV("  queue ZLP OUT\r\n");
          if (!usbd_edpt_busy(rhport, p_mtp->ep_out) && !arm_out_read(p_mtp)) {
            p_mtp->phase = MTP_PHASE_ERROR; // nothing armed to receive the ZLP
            break;
          }
          return true;
        }
      }

      // skipped when a data callback above already answered
      if (is_complete && p_mtp->phase == MTP_PHASE_DATA) {
        p_mtp->phase = MTP_PHASE_DATA_COMPLETE;
        cb_data.phase = MTP_PHASE_DATA_COMPLETE;
        cb_data.io_container = headered_packet;
        cb_data.io_container.header->len = sizeof(mtp_container_header_t);
        if (tud_mtp_data_complete_cb(&cb_data) < 0) {
          p_mtp->phase = MTP_PHASE_ERROR;
        }
      }
      break;
    }

    case MTP_PHASE_DATA_COMPLETE:
      // nothing is armed while awaiting the response: the application queued a transfer instead
      p_mtp->phase = MTP_PHASE_ERROR;
      break;

    case MTP_PHASE_RESPONSE:
      if (ep_addr == p_mtp->ep_out) {
        // terminating ZLP of a data phase answered early; anything else is a protocol error
        if (xferred_bytes != 0) {
          p_mtp->phase = MTP_PHASE_ERROR;
        }
        break;
      }
      // response phase is complete -> prepare for new command
      tud_mtp_response_complete_cb(&cb_data);
      (void) prepare_new_command(p_mtp);
      break;

    case MTP_PHASE_ERROR:
      // handled after switch, supposedly to be empty
      break;
    default: return false;
  }

  if (p_mtp->phase == MTP_PHASE_ERROR) {
    halt_bulk_endpoints(p_mtp);
  }

  return true;
}


//--------------------------------------------------------------------+
// MTPD Internal functionality
//--------------------------------------------------------------------+

// pre-processed commands
void preprocess_cmd(mtpd_interface_t* p_mtp, tud_mtp_cb_data_t* cb_data) {
  switch (p_mtp->command.header.code) {
    case MTP_OP_GET_DEVICE_INFO: {
      tud_mtp_device_info_t dev_info = {
        .standard_version = 100,
        .mtp_vendor_extension_id = 6, // MTP specs say 0xFFFFFFFF but libMTP check for value 6
        .mtp_version = 100,
        .mtp_extensions = {
          .count = sizeof(CFG_TUD_MTP_DEVICEINFO_EXTENSIONS),
          .utf16 = { 0 }
        },
        .functional_mode = 0x0000,
        .supported_operations = {
          .count = TU_ARGS_NUM(CFG_TUD_MTP_DEVICEINFO_SUPPORTED_OPERATIONS),
          .arr = { CFG_TUD_MTP_DEVICEINFO_SUPPORTED_OPERATIONS }
        },
        .supported_events = {
          .count = TU_ARGS_NUM(CFG_TUD_MTP_DEVICEINFO_SUPPORTED_EVENTS),
          .arr = { CFG_TUD_MTP_DEVICEINFO_SUPPORTED_EVENTS }
        },
        .supported_device_properties = {
          .count = TU_ARGS_NUM(CFG_TUD_MTP_DEVICEINFO_SUPPORTED_DEVICE_PROPERTIES),
          .arr = { CFG_TUD_MTP_DEVICEINFO_SUPPORTED_DEVICE_PROPERTIES }
        },
        .capture_formats = {
          .count = TU_ARGS_NUM(CFG_TUD_MTP_DEVICEINFO_CAPTURE_FORMATS),
          .arr = { CFG_TUD_MTP_DEVICEINFO_CAPTURE_FORMATS }
        },
        .playback_formats = {
          .count = TU_ARGS_NUM(CFG_TUD_MTP_DEVICEINFO_PLAYBACK_FORMATS),
          .arr = { CFG_TUD_MTP_DEVICEINFO_PLAYBACK_FORMATS }
        }
      };

      for (uint8_t i=0; i < dev_info.mtp_extensions.count; i++) {
        dev_info.mtp_extensions.utf16[i] = (uint16_t)CFG_TUD_MTP_DEVICEINFO_EXTENSIONS[i];
      }

      mtp_container_add_raw(&cb_data->io_container, &dev_info, sizeof(tud_mtp_device_info_t));
      break;
    }

    default:
      break;
  }
}

#endif
