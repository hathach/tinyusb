/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2019 Ha Thach (tinyusb.org)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * This file is part of the TinyUSB stack.
 *
 * Contribution
 * - Rémi Berthoz
 */

#ifndef TUSB_CCID_HOST_H_
#define TUSB_CCID_HOST_H_

#include "ccid.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef CFG_TUH_CCID_MAX_CARDS_PER_READER
  // Maximum number of cards/slots expected per
  // CCID reader.
  #define CFG_TUH_CCID_MAX_CARDS_PER_READER 1
#endif

#ifndef CFG_TUH_CCID_MAX_PENDING_COMMANDS
  // Number of command/response pairs to buffer
  // while waiting for card/slot to process and
  // respond.
  //
  // See ccidh_reader_slot_t->pending_command in
  // class/ccid/ccid_host.c for details of how
  // this works.
  //
  // See TUH_CCID_SINGLE_BUFFER_SIZE to adjust the
  // individual buffer size.
  #define TUH_CCID_MAX_PENDING_COMMANDS 2
#endif

#ifndef TUH_CCID_COMMAND_BUFFER_SIZE
  // Buffer size for a single command (and a
  // single response) to (and from) CCID
  // card/slot.
  //
  // Defaults to 271 (adequate for short APDU
  // protocol).
  //
  // See TUH_CCID_N_BUFFERS to buffer multiple
  // commands/responses.
  #define TUH_CCID_BUFFER_SIZE 271
#endif

//--------------------------------------------------------------------+
// CCID-Specific USB descriptors
//--------------------------------------------------------------------+

// RX FIFO SIZE
#ifndef CFG_TUH_CCID_RX_BUFSIZE
#define CFG_TUH_CCID_RX_BUFSIZE CFG_TUH_CCID_MAX_PENDING_COMMANDS*TUH_CCID_COMMAND_BUFFER_SIZE
#endif

// RX Endpoint size
#ifndef CFG_TUH_CCID_RX_EPSIZE
#define CFG_TUH_CCID_RX_EPSIZE TUH_CCID_COMMAND_BUFFER_SIZE
#endif

// TX FIFO SIZE
#ifndef CFG_TUH_CCID_TX_BUFSIZE
#define CFG_TUH_CCID_TX_BUFSIZE CFG_TUH_CCID_MAX_PENDING_COMMANDS*TUH_CCID_COMMAND_BUFFER_SIZE
#endif

// TX Endpoint size
#ifndef CFG_TUH_CCID_TX_EPSIZE
#define CFG_TUH_CCID_TX_EPSIZE TUH_CCID_COMMAND_BUFFER_SIZE
#endif

//--------------------------------------------------------------------+
// CCID APPLICATION API
//--------------------------------------------------------------------+

// TODO: This should not be part of the public API.
typedef enum {
  // CCID response is complete, application can
  // fully process the response.
  PROCESS_RX_RESPONSE_COMPLETE,
  // CCID card/slot requested a time extension,
  // driver will handle this and will not notify
  // the app.
  PROCESS_RX_RESPONSE_REQUEST_TIME_EXTENSION,
  // CCID response is complete, application can
  // fully process the response, but an error was
  // notified by the CCID device (via bStatus)
  PROCESS_RX_RESPONSE_CCID_ERROR,
  // CCID response is incomplete, received message
  // may be split across multiple Bulk-Ins,
  // another Bulk-In is pending
  PROCESS_RX_RESPONSE_INCOMPLETE,
  // CCID response is complete but an error was
  // encountered within the driver
  PROCESS_RX_RESPONSE_DRIVER_ERROR,
} ccidh_process_rx_status_t;

// Returns the number of CCID interfaces that are open.
uint8_t tuh_ccid_get_num_interfaces();

// Returns the USB Smart Card Device Class Descriptor for the interface at the
// given index. Interface must be connected (descriptor is populated by
// ccidh_open(), see also ccidh_reader_descriptor_t reader_config field in
// ccidh_interface_t struct).
ccidh_reader_descriptor_t* tuh_ccid_get_reader_descriptor(uint8_t itf_num);

// Value of the last RDR_to_PC_Parameters response for the given interface
// and the given card. Note that the pointer always point to the same location,
// but its content may be stale (ie if there is no device attached, or if it
// was removed).
ccid_slot_parameters_t* tuh_ccid_get_card_parameters(uint8_t itf, uint8_t card);

// Value of the last RDR_to_PC_SlotStatus response for the given interface
// and the given card. Note that the pointer always point to the same location,
// but its content may be stale (ie if there is no device attached, or if it
// was removed).
ccid_slot_status_t* tuh_ccid_get_card_status(uint8_t itf, uint8_t card);

// Whether the commands of all cards/slots on the given CCID interface are
// synchronized (all have been sent and have a response).
bool tuh_ccid_is_reader_sync(uint8_t itf);

// Whether the command on the given card/slot of the given CCID interface is
// synchronized (has been sent and has a response).
bool tuh_ccid_is_card_sync(uint8_t itf, uint8_t card);

#if CFG_TUH_CCID_MAX_PENDING_COMMANDS >= 2
// Request slot parameters and status on each card attached to the reader
// (combines tuh_ccid_request_get_slot_status() and
// tuh_ccid_request_get_parameters())
bool tuh_ccid_request_init_reader(uint8_t itf);
#endif

bool tuh_ccid_request_icc_power_on(uint8_t idx, uint8_t card, uint8_t bPowerSelect);
bool tuh_ccid_request_icc_power_off(uint8_t idx, uint8_t card);
bool tuh_ccid_request_get_slot_status(uint8_t idx, uint8_t card);
bool tuh_ccid_request_xfr_block(uint8_t idx, uint8_t card, uint8_t bBWI, uint16_t levelParameter, uint8_t* data, uint32_t length);
bool tuh_ccid_request_get_parameters(uint8_t idx, uint8_t card);
bool tuh_ccid_request_reset_parameters(uint8_t idx, uint8_t card);
bool tuh_ccid_request_set_parameters_t0(uint8_t idx, uint8_t card, uint8_t bmFindexDindex, uint8_t bmTCCKST0, uint8_t bGuardTimeT0, uint8_t bWaitingIntegerT0, uint8_t bClockStop);
bool tuh_ccid_request_set_parameters_t1(uint8_t idx, uint8_t card, uint8_t bmFindexDindex, uint8_t bmTCCKST1, uint8_t bGuardTimeT1, uint8_t bWaitingIntegerT1, uint8_t bClockStop, uint8_t bIFSC, uint8_t bNadValue);
bool tuh_ccid_request_escape(uint8_t idx, uint8_t card, uint8_t* data, uint32_t length);
bool tuh_ccid_request_icc_clock(uint8_t idx, uint8_t card, bool stop);
bool tuh_ccid_request_t0_apdu_set_envelope(uint8_t idx, uint8_t card, bool envelope);
bool tuh_ccid_request_t0_apdu_set_get_response(uint8_t idx, uint8_t card, bool get_response);
bool tuh_ccid_request_secure(uint8_t idx, uint8_t card, uint8_t BWI, uint16_t level_parameter, uint8_t* data, uint32_t length);
bool tuh_ccid_request_mechanical(uint8_t idx, uint8_t card, uint8_t function);
bool tuh_ccid_request_abort(uint8_t idx, uint8_t card);
bool tuh_ccid_request_set_data_rate_and_clock_frequency(uint8_t idx, uint8_t card, uint32_t clock_frequency, uint32_t data_rate);


//--------------------------------------------------------------------+
// CCID APPLICATION CALLBACKS
//--------------------------------------------------------------------+

// Invoked when a new, complete CCID response is received and its status
// indicates:
//   - success (PROCESS_RX_RESPONSE_COMPLETE), or
//   - a CCID error (PROCESS_RX_RESPONSE_CCID_ERROR)
//
// The process_status helps distinguish above cases, but this information is
// also directly available in the response itself.
//
// The command and response pointers point to the buffers of size
// TUH_CCID_COMMAND_BUFFER_SIZE, which contain the raw data for each (including
// CCID headers). Implementation should use or copy these buffers, as they will
// be overwritten by the next tuh_ccid_request_* method and its response.
//
// Implementations may call tuh_ccid_request_* methods from within themselves,
// but in that case they must read the command buffer before making the request.
extern void tuh_ccid_r2p_cb(uint8_t itf, ccidh_process_rx_status_t process_status, ccid_command_header_t* command, ccid_response_header_t* response);

// Invoked when a newly received CCID response asks for a time extension.
// 
// The normal application callback (tuh_ccid_r2p_cb()) will be called when the
// response is completed. The driver handles the waiting. Implementations may
// want to notify users and/or abort the command.
extern void tuh_ccid_r2p_time_extension_request_cb(uint8_t itf, uint8_t slot_index);

// Invoked when a CCID response was complete but inconsistent with the driver
// state.
//
// TODO: Decide whether this has any value. Might be better to fill up the
// info fields and call tuh_ccid_r2p_cb() with a bad process_status, such
// that the application has at least some information on what might have
// happened.
extern void tuh_ccid_r2p_driver_error_cb(uint8_t itf);

// Invoked when a device with a CCID interface is mounted.
// idx is index of CCID interface in the internal pool.
extern void tuh_ccid_mount_cb(uint8_t idx);

// Invoked when a device with a CCID interface is unmounted.
// idx is index of CCID interface in the internal pool.
extern void tuh_ccid_umount_cb(uint8_t idx);

// Invoked when a TX is complete and therefore space becomes available in TX buffer.
extern void tuh_ccid_tx_complete_cb(uint8_t idx);


//--------------------------------------------------------------------+
// Internal Class Driver API
//--------------------------------------------------------------------+
bool     ccidh_init(void);
bool     ccidh_deinit(void);
uint16_t ccidh_open(uint8_t rhport, uint8_t dev_addr, const tusb_desc_interface_t *itf_desc, uint16_t max_len);
bool     ccidh_set_config(uint8_t dev_addr, uint8_t itf_num);
bool     ccidh_xfer_cb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t event, uint32_t xferred_bytes);
void     ccidh_close(uint8_t dev_addr);


#ifdef __cplusplus
}
#endif

#endif