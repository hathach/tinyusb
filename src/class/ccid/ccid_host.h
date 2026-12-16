/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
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
  // See ccidh_reader_slot_t->command_queue in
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
  // was complete but another message is expected
  PROCESS_RX_RESPONSE_PENDING,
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

// TODO: This is NOT populated by CCID responses. Decide whether the driver should really
// cache the RDR_to_PC_SlotStatus/RDR_to_PC_Parameters responses or no.
ccid_slot_parameters_t* tuh_ccid_get_card_parameters(uint8_t itf, uint8_t card);

// TODO: This is NOT populated by CCID responses. Decide whether the driver should really
// cache the RDR_to_PC_SlotStatus/RDR_to_PC_Parameters responses or no.
ccid_slot_status_t* tuh_ccid_get_card_status(uint8_t itf, uint8_t card);

// Whether all commands on all cards/slots on the given CCID interface are
// synchronized (all commands have a response).
bool tuh_ccid_is_reader_sync(uint8_t itf);

// Whether all commands on the given card/slot of the given CCID interface are
// synchronized (all commands have a response).
bool tuh_ccid_is_card_sync(uint8_t itf, uint8_t card);

// Whether the command of the given command_index of the given card/slot of the
// given CCID interface is synchronized (has a response).
//
// TODO: Decide wether this is a good mechanism to expose synchronization. It
// may be the responsibility of the application to track responses, given it is
// notified by the callbacks. If so, the method is still usefull internally for
// the driver.
bool tuh_ccid_is_command_sync(uint8_t itf, uint8_t card, uint8_t command_index);

#if CFG_TUH_CCID_MAX_PENDING_COMMANDS >= 2
// Request slot parameters and status on each card attached to the reader
// (combines tuh_ccid_request_get_slot_status() and
// tuh_ccid_request_get_parameters())
uint8_t tuh_ccid_request_init_reader(uint8_t itf);
#endif

uint8_t tuh_ccid_request_icc_power_on(uint8_t idx, uint8_t card, uint8_t bPowerSelect);
uint8_t tuh_ccid_request_icc_power_off(uint8_t idx, uint8_t card);
uint8_t tuh_ccid_request_get_slot_status(uint8_t idx, uint8_t card);
uint8_t tuh_ccid_request_xfr_block(uint8_t idx, uint8_t card, uint8_t bBWI, uint16_t levelParameter, uint8_t* data, uint32_t length);
uint8_t tuh_ccid_request_get_parameters(uint8_t idx, uint8_t card);
uint8_t tuh_ccid_request_reset_parameters(uint8_t idx, uint8_t card);
uint8_t tuh_ccid_request_set_parameters_t0(uint8_t idx, uint8_t card, uint8_t bmFindexDindex, uint8_t bmTCCKST0, uint8_t bGuardTimeT0, uint8_t bWaitingIntegerT0, uint8_t bClockStop);
uint8_t tuh_ccid_request_set_parameters_t1(uint8_t idx, uint8_t card, uint8_t bmFindexDindex, uint8_t bmTCCKST1, uint8_t bGuardTimeT1, uint8_t bWaitingIntegerT1, uint8_t bClockStop, uint8_t bIFSC, uint8_t bNadValue);
uint8_t tuh_ccid_request_escape(uint8_t idx, uint8_t card, uint8_t* data, uint32_t length);
uint8_t tuh_ccid_request_icc_clock(uint8_t idx, uint8_t card, bool stop);
uint8_t tuh_ccid_request_t0_apdu_set_envelope(uint8_t idx, uint8_t card, bool envelope);
uint8_t tuh_ccid_request_t0_apdu_set_get_response(uint8_t idx, uint8_t card, bool get_response);
uint8_t tuh_ccid_request_secure(uint8_t idx, uint8_t card, uint8_t BWI, uint16_t level_parameter, uint8_t* data, uint32_t length);
uint8_t tuh_ccid_request_mechanical(uint8_t idx, uint8_t card, uint8_t function);
uint8_t tuh_ccid_request_abort(uint8_t idx, uint8_t card);
uint8_t tuh_ccid_request_set_data_rate_and_clock_frequency(uint8_t idx, uint8_t card, uint32_t clock_frequency, uint32_t data_rate);


//--------------------------------------------------------------------+
// CCID APPLICATION CALLBACKS
//--------------------------------------------------------------------+

// Invoked when a new, complete CCID response is received and its status
// indicates:
//   - success (PROCESS_RX_RESPONSE_COMPLETE), or
//   - a CCID error (PROCESS_RX_RESPONSE_CCID_ERROR), or
//   - another CCID response corresponding to the same command will arrive
//     (PROCESS_RX_RESPONSE_PENDING).
//
// The process_status helps distinguish above cases, but this information is
// also directly available in the response itself.
//
// The command and response pointers point to the buffers of size
// TUH_CCID_COMMAND_BUFFER_SIZE, which contain the raw data for each (including
// CCID headers). Implementation should use or copy these buffers, as they will
// be cleared by the driver after the callback has returned (even for
// PROCESS_RX_RESPONSE_PENDING).
//
// In case of PROCESS_RX_RESPONSE_PENDING, this callback will be called again,
// and it is the responsibility of the implementation to reassemble the
// messages.
extern void tuh_ccid_r2p_cb(uint8_t itf, ccidh_process_rx_status_t process_status, uint8_t command_index, uint8_t* command, uint8_t* response);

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