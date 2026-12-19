/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-FileCopyrightText: Copyright (c) 2024 Heiko Kuester
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 *
 * Contribution
 * - Rémi Berthoz
 */

#include "tusb_option.h"

#include <stdint.h>

#if (CFG_TUH_ENABLED && CFG_TUH_CCID)

#include "host/usbh.h"
#include "host/usbh_pvt.h"

#include "ccid_host.h"

// Level where CFG_TUSB_DEBUG must be at least for this driver is logged
#ifndef CFG_TUH_CCID_LOG_LEVEL
  #define CFG_TUH_CCID_LOG_LEVEL CFG_TUH_LOG_LEVEL
#endif

#define TU_LOG_DRV(...) TU_LOG(CFG_TUH_CCID_LOG_LEVEL, __VA_ARGS__)
#define TU_LOG_CCID(_ccid, _format, ...)                                                \
  TU_LOG_DRV("[:%u:%u] CCIDh " _format "\r\n", _ccid->daddr, _ccid->bInterfaceNumber, ##__VA_ARGS__)

#define TU_LOG_CCID_NEWLINE(_ccid, _format, ...)                                                \
  TU_LOG_DRV("[:%u:%u] CCIDh " _format, _ccid->daddr, _ccid->bInterfaceNumber, ##__VA_ARGS__)

#define TU_LOG_CCID_INLINE(_ccid, _format, ...)                                                \
  TU_LOG_DRV("" _format, ##__VA_ARGS__)

#define TU_LOG_CCID_BYTEARRAY(_ccid, _length, _buffer_ptr, _offset, _preffix) \
  do { \
    for (size_t i = 0; i < _length; i++) { \
      if (i % 16 == 0) { TU_LOG_CCID_NEWLINE(_ccid, _preffix "%03u:", i); } \
      TU_LOG_CCID_INLINE(_ccid, " %02x", ((uint8_t*) _buffer_ptr)[i + _offset]); \
      if (i % 16 == 15 || i == _length-1) { TU_LOG_CCID_INLINE(_ccid, "\r\n"); } \
    } \
  } while(0); \

#define word(variable, index) (variable[index + 1] << 8) | variable[index]
#define dword(variable, index) (variable[index + 3] << 24) | (variable[index + 2] << 16) | (variable[index + 1] << 8) | variable[index]

//--------------------------------------------------------------------+
// HOST CCID INTERFACE
//--------------------------------------------------------------------+

typedef struct {
  ccidh_process_rx_status_t process_status;
  uint8_t command_index;
  ccid_command_header_t* command_buffer;
  ccid_response_header_t* response_buffer;
} process_rx_info_t ;

// Container for a USB CCID command to a reader slot (to be transmitted via USB
// Bulk-Out) and the corresponding USB CCID response from the reader slot (to be
// received via USB Bulk-In).
//
// Command must be stored in the command_buf buffer and, then by sent to the
// device by the driver's advance_command_queue(). The driver will send commands
// according to the FIFO order of the reader's card's slot's command_queue.
//
// The driver will process Bulk-In responses from the CCID reader. When a
// responses that corresponds to the command is received, it will be saved in
// the response_buf and response_size will be set accordingly.
//
// Note that this buffer is not long lived, it will be cleared by the driver
// after it has called the application's tuh_ccid_r2p_*_cb callback.
typedef struct {
  uint8_t command_buf[TUH_CCID_COMMAND_BUFFER_SIZE];
  uint8_t response_buf[TUH_CCID_COMMAND_BUFFER_SIZE];
  uint32_t response_size;
} ccidh_pending_command_t;

// Description and container for a USB CCID card slot, and its card if there is
// one inserted.
typedef struct {
  // USB Slot Status descriptor (PC_to_RDR_GetSlotStatus); as per Specification
  // for Integrated Circuit(s) Cards Interface Devices - Revision 1.1 - April
  // 22rd, 2005. This describes the current configuration of the physical card
  // slot on the reader.
  //
  // TODO: see tuh_ccid_get_card_parameters/tuh_ccid_get_slot_status
  ccid_slot_status_t status;

  // USB Slot Parameters descriptor (RDR_to_PC_Parameters); as per Specification
  // for Integrated Circuit(s) Cards Interface Devices - Revision 1.1 - April
  // 22rd, 2005. This describes the configuration/expectations of a physical
  // card connected into the slot of the reader.
  //
  // TODO: see tuh_ccid_get_card_parameters/tuh_ccid_get_slot_status
  ccid_slot_parameters_t parameters;

  // Value for bSeq field in next USB commands (Bulk-Out, PC_to_RDR) for the
  // slot. Must increment by one for each new command. Response(s) to a command
  // will contain the same bSeq value, allowing paring of responses to commands.
  uint8_t next_bSeq;

  // Storage array for commands pending on a slot.
  //
  // Pending commands includes both command that were not sent to the
  // reader/slot/card yet, and command that have been sent but are waiting for a
  // response.
  //
  // Note that only one command can be sent to the reader/slot/card at once, and
  // the CCID host must wait for this command's response to be received before
  // sending the next one. This storage array acts as a FIFO ring buffer, the
  // next command to send to the device is known with the next_command_index
  // parameter, and the first free command slot can be known by peeking into the
  // queue (the get_next_free_command_index() method performs this peek).
  ccidh_pending_command_t command_queue[CFG_TUH_CCID_MAX_PENDING_COMMANDS];

  // Index in the command_queue for the next command to send to reader/slot/
  // card. Must be advanced by one (modulus FIFO size) after a command is sent.
  uint8_t next_command_index;
} ccidh_reader_slot_t;

// Description and container for a USB CCID interface.
typedef struct {
  
  // USB address of the USB device.
  uint8_t daddr;

  // USB interface number for the device's CCID interface.
  uint8_t bInterfaceNumber;

  uint8_t bAlternateSetting;
  uint8_t iInterface;

  uint8_t interrupt_ep_addr;

  struct {
    tu_edpt_stream_t tx;
    tu_edpt_stream_t rx;
    uint8_t tx_ff_buf[CFG_TUH_CCID_TX_BUFSIZE];
    uint8_t rx_ff_buf[CFG_TUH_CCID_RX_BUFSIZE];
  } stream;

  // USB Smart Card Device Class Descriptor; as per Specification for Integrated
  // Circuit(s) Cards Interface Devices - Revision 1.1 - April 22rd, 2005.
  //
  // Note that the descriptor actually describes the reader, not the cards that
  // may be connected to it. This is populated at connection by ccidh_open().
  ccidh_reader_descriptor_t reader_config;

  // Storage array for CCID cards connected to the CCID reader.
  ccidh_reader_slot_t smartcards[CFG_TUH_CCID_MAX_CARDS_PER_READER];
} ccidh_interface_t;

// USB endpoints buffers, will be mapped to interfaces by ccidh_init()
typedef struct {
  TUH_EPBUF_DEF(tx, CFG_TUH_CCID_TX_EPSIZE);
  TUH_EPBUF_DEF(rx, CFG_TUH_CCID_RX_EPSIZE);
  TUH_EPBUF_DEF(ctrl, 8);
} ccidh_bulk_edpt_buffers_t;

static ccidh_interface_t ccidh_interfaces[CFG_TUH_CCID];
CFG_TUH_MEM_SECTION static ccidh_bulk_edpt_buffers_t ccidh_bulk_edpt_buffers[CFG_TUH_CCID];

//--------------------------------------------------------------------+
// INTERNAL OBJECT & FUNCTION DECLARATION
//--------------------------------------------------------------------+

// Get a CCID interface by it's internal interface number (0 to CFG_TUH_CCID),
// or NULL of there is none at this number.
TU_ATTR_ALWAYS_INLINE static inline ccidh_interface_t* get_itf(uint8_t itf) {
  TU_ASSERT(itf < CFG_TUH_CCID, NULL);
  ccidh_interface_t *p_ccid = &ccidh_interfaces[itf];
  return (p_ccid->daddr != 0) ? p_ccid : NULL;
}

// Get a CCID interface index by it's device and endpoint address, or
// TUSB_INDEX_INVALID_8 is there is none at these addresses.
static inline uint8_t get_idx_by_ep_addr(uint8_t daddr, uint8_t ep_addr) {
  for(uint8_t i = 0; i < CFG_TUH_CCID; i++) {
    ccidh_interface_t *p_ccid = get_itf(i);
    TU_VERIFY(p_ccid);
    if ((p_ccid->daddr == daddr) &&
         (ep_addr == p_ccid->interrupt_ep_addr || ep_addr == p_ccid->stream.rx.ep_addr || ep_addr == p_ccid->stream.tx.ep_addr)) {
      return i;
    }
  }
  return TUSB_INDEX_INVALID_8;
}

// Get a CCID interface index by it's interface number and device address, or
// TUSB_INDEX_INVALID_8 is there is none at these addresses.
static uint8_t get_idx_by_daddr(uint8_t daddr, uint8_t itf_num) {
  for (uint8_t i = 0; i < CFG_TUH_CCID; i++) {
    const ccidh_interface_t *p_ccid = get_itf(i);
    if (p_ccid == NULL)
      continue;
    if (p_ccid->daddr == daddr && p_ccid->bInterfaceNumber == itf_num) {
      return i;
    }
  }
  return TUSB_INDEX_INVALID_8;
}

// Get the next free command storage buffer in a command_queue for a given
// CCID interface and a given card/slot index; or TUSB_INDEX_INVALID_8 if the
// queue is full. Inserts into the command_queue should rely on this method to
// insert at the right place.
static uint8_t get_next_free_command_index(ccidh_interface_t* p_ccid, uint8_t card) {
  TU_VERIFY(p_ccid);
  TU_LOG_CCID(p_ccid, "GETNEXT: [slot %u] searching next command index", card);
  // Start the search from the next command to send to device. ie start at the ring FIFO queue head.
  uint8_t next_command_index = p_ccid->smartcards[card].next_command_index;
  for (uint8_t offset = 0; offset < CFG_TUH_CCID_MAX_PENDING_COMMANDS; offset++) {
    uint8_t* p_command = p_ccid->smartcards[card].command_queue[next_command_index + offset].command_buf;
    uint8_t bMessageType = p_command[0];
    if (bMessageType == 0) {
      TU_LOG_CCID(p_ccid, "GETNEXT: [slot %u] providing index %u/%u", card, next_command_index + offset, CFG_TUH_CCID_MAX_PENDING_COMMANDS-1);
      return next_command_index;
    }
  }
  TU_LOG_CCID(p_ccid, "GETNEXT: [slot %u] cannot provide next command index, queue is full", card);
  return TUSB_INDEX_INVALID_8;
}

// Get the command from the command storage buffer in the command_queue of a
// given CCID interface and a given card/slot index, that was marked with the
// given bSeq; or TUSB_INDEX_INVALID_8 if the queue is full. Responses from the
// card/slot can be mapped to their command with this bSeq value using this
// method.
static uint8_t get_bSeq_response_buffer(ccidh_interface_t* p_ccid, uint8_t card, uint8_t bSeq) {
  for (uint8_t i = 0; i < CFG_TUH_CCID_MAX_PENDING_COMMANDS; i++) {
    ccid_command_header_t* command = (ccid_command_header_t*) p_ccid->smartcards[card].command_queue[i].command_buf;
    if (command->bSeq == bSeq)
      return i;
  }
  return TUSB_INDEX_INVALID_8;
}

// Clears both the command and the response buffers at the command_index in the
// command_queue of a given CCID interface and a given card/slot index.
//
// Remind the command_queue works as a FIFO buffer, and insertion into the queue
// relies on queue slots being cleared: the driver uses this method once the
// application has been notified via callbacks that a response has been
// received, to clear the corresponding command_queue slot.
//
// Note this clears the buffers but also sets the response's bSeq to
// TUSB_INDEX_INVALID_8, otherwise get_bSeq_response_buffer() will match empty
// command slots.
static void clear_queued_command(ccidh_interface_t* p_ccid, uint8_t card, uint8_t command_index) {
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  tu_memclr(&p_card->command_queue[command_index], sizeof(ccidh_pending_command_t));
  ((ccid_response_header_t*) &p_card->command_queue[command_index].command_buf)->bSeq = TUSB_INDEX_INVALID_8;
  TU_LOG_CCID(p_ccid, "CLEAR: [slot %u] cleared queued command %u/%u", card, command_index, CFG_TUH_CCID_MAX_PENDING_COMMANDS-1);
}

// Sends the next queued command to the given CCID card/slot of the given CCID
// interface, if the card/slot is ready to receive a command. Does nothing if
// the CCID card/slot is busy or if there is no command in the queue.
//
// Remind the card/slot can only receive one command at a time (as per
// Specification for Integrated Circuit(s) Cards Interface Devices - Revision
// 1.1 - April 22rd, 2005) and it is the responsibility of the host driver to
// keep track of the card/slot busy status.
//
// Calling this method in a loop is safe from the USB/CCID perspective, but the
// driver and application should ensure that responses have time to be
// processed.
//
// This method is called by the driver whenever a response is received and the
// application's callback has returned (to send the next command in the queue if
// there is one), and whenever the application calls one of the
// tuh_ccid_request_* methods (to send the newly enqueued command if there is
// none other pending).
static void advance_command_queue(ccidh_interface_t* p_ccid, uint8_t card) {
  TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] preparing to advance command queue", card);
  uint8_t itf = get_idx_by_ep_addr(p_ccid->daddr, p_ccid->interrupt_ep_addr);
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t next_command_index = p_card->next_command_index;
  uint8_t last_command_index = next_command_index == 0 ? (CFG_TUH_CCID_MAX_PENDING_COMMANDS - 1) : (next_command_index - 1);  // TODO: why modulo does not work here ?
  if (!tuh_ccid_is_command_sync(itf, card, last_command_index)) {
    TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] cannot advance command queue, busy with last command, keeping in queue", card);
    return;
  }
  // last command has fully replied, nothing more expected
  uint8_t command_type = p_card->command_queue[next_command_index].command_buf[0];
  if (command_type == 0) {
    TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] cannot advance command queue, no command queued", card);
    return;
  }
  // next command is ready
  TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] command pending, ready to advance", card);
  ccid_command_header_t* command_header = (ccid_command_header_t*) p_card->command_queue[next_command_index].command_buf;
  TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] --- CCID COMMAND --------------------------------------", card);
  TU_LOG_CCID_BYTEARRAY(p_ccid, sizeof(ccid_command_header_t) + command_header->dwLength, command_header, 0, "ADVANCE: [slot X] ");
  TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] -------------------------------------------------------", card);
  // advancing:
  tu_edpt_stream_write(&p_ccid->stream.tx, command_header, sizeof(ccid_command_header_t) + command_header->dwLength);
  tu_edpt_stream_write_xfer(&p_ccid->stream.tx);
  p_card->next_command_index += 1;
  p_card->next_command_index %= CFG_TUH_CCID_MAX_PENDING_COMMANDS;
  TU_LOG_CCID(p_ccid, "ADVANCE: [slot %u] advanced command queue (now at %u/%u)", card, p_card->next_command_index, CFG_TUH_CCID_MAX_PENDING_COMMANDS-1);
}

// Process a USB Bulk-In that has already been validated as being successful and
// corresponding to the given CCID interface.
//
// The CCID slot/card that provided the response will be identified within the
// Bulk-In response header, as well as the bSeq value for identifying the
// corresponding request.
//
// Note that the corresponding request should still be pending in the
// interface's command_queue.
//
// Returns a tuh_ccid_r2p_cb_info struct with a status, a command_index in the
// command_queue, a pointer to the command_buffer and a pointer to the
// response_buffer. Returned tuh_ccid_r2p_cb_info may indicate that the response is
// not complete (other Bulk-In should follow), was discarded (inconsistent with
// the driver state), or has ben copied to the response_buffer and is ready to
// be processed at the application level. See tuh_ccid_r2p_cb_info.
//
// Decision of what to do with the response is taken by ccidh_xfer_cb() (which
// calls this method), but received data may be discarded by this method.
static process_rx_info_t process_rx_xfer(ccidh_interface_t* p_ccid) {

  // The returned object, to be adjusted within this method. Defaults to a
  // bad response that should be discarded.
  process_rx_info_t info = {
    .process_status = PROCESS_RX_RESPONSE_DRIVER_ERROR,
    .command_index = TUSB_INDEX_INVALID_8,
    .command_buffer = NULL,
    .response_buffer = NULL
  };

  // Check available bytes in USB RX buffer. Should be at least long enough to
  // contain a CCID response header. If not, return with PROCESS_RX_MESSAGE_INCOMPLETE
  // (and wait for a following Bulk-In to fill up the USB RX buffer).
  size_t available = tu_edpt_stream_read_available(&p_ccid->stream.rx);
  TU_LOG_CCID(p_ccid, "PROCESS: %u bytes available in FIFO", available);
  if (available < 10) {
    TU_LOG_CCID(p_ccid, "PROCESS: incomplete response header (%u/%u bytes)", available, sizeof(ccid_response_header_t));
    info.process_status = PROCESS_RX_RESPONSE_INCOMPLETE;
    return info;
  }
  
  // Peek at the CCID response header in the USB RX buffer.
  ccid_response_header_t header;
  tu_fifo_peek_n(&p_ccid->stream.rx.ff, &header, sizeof(ccid_response_header_t));
  TU_LOG_CCID(p_ccid, "PROCESS: peeking at CCID response header");
  TU_LOG_CCID(p_ccid, "PROCESS: --- CCID RESPONSE HEADER ------------------------------");
  TU_LOG_CCID_BYTEARRAY(p_ccid, sizeof(ccid_response_header_t), &header, 0, "PROCESS: ");
  TU_LOG_CCID(p_ccid, "PROCESS: -------------------------------------------------------");

  // Re-check available bytes in USB RX buffer. Should be at least long enough
  // to contain the complete CCID response (header size + data length declared
  // in dwLength field). If not, return with PROCESS_RX_MESSAGE_INCOMPLETE (and
  // wait for a following Bulk-In to fill up the USB RX buffer).
  size_t abData_size = header.dwLength;
  size_t tot_response_size = sizeof(ccid_response_header_t) + abData_size;
  TU_LOG_CCID_NEWLINE(p_ccid, "PROCESS: CCID payload length is %u bytes", abData_size, tot_response_size);
  if (available < tot_response_size) {
    TU_LOG_CCID_INLINE(p_ccid, " (message is incomplete: %u/%u bytes available)\n", available, tot_response_size);
    info.process_status = PROCESS_RX_RESPONSE_INCOMPLETE;
    return info;
  }
  TU_LOG_CCID_INLINE(p_ccid, " (message is complete: %u/%u bytes available)\n", available, tot_response_size);

  // Check that the CCID card/slot declared as origin of the response exists
  // in the driver. If not, discard the CCID message and return with
  // PROCESS_RX_RESPONSE_DRIVER_ERROR.
  // TODO: Check that this CCID card/slot is populated/known by the driver.
  size_t slot_index = header.bSlot;
  TU_LOG_CCID(p_ccid, "PROCESS: CCID slot %u", slot_index);
  if (slot_index >= CFG_TUH_CCID_MAX_CARDS_PER_READER) {
    TU_LOG_CCID(p_ccid, "PROCESS: invalid slot index %u (maximum %u)", slot_index, CFG_TUH_CCID_MAX_CARDS_PER_READER - 1);
    info.process_status = PROCESS_RX_RESPONSE_DRIVER_ERROR;
    tu_fifo_discard_n(&p_ccid->stream.rx.ff, tot_response_size);
    return info;
  }
  ccidh_reader_slot_t* slot = &p_ccid->smartcards[slot_index];

  // Check that the bSeq value if the response header corresponds to a bSeq
  // value which is pending for a response. If not, discard the CCID message and
  // return with PROCESS_RX_RESPONSE_DRIVER_ERROR.
  size_t seq = header.bSeq;
  TU_LOG_CCID(p_ccid, "PROCESS: CCID sequence number %u", seq);
  uint8_t command_index = get_bSeq_response_buffer(p_ccid, slot_index, seq);
  info.command_index = command_index;
  if (command_index == TUSB_INDEX_INVALID_8) {
    TU_LOG_CCID(p_ccid, "PROCESS: no pending command for sequence %u", seq);
    info.process_status = PROCESS_RX_RESPONSE_DRIVER_ERROR;
    tu_fifo_discard_n(&p_ccid->stream.rx.ff, tot_response_size);
    return info;
  }

  uint8_t status = header.bStatus;
  TU_LOG_CCID_NEWLINE(p_ccid, "PROCESS: CCID status 0x%02x", status);
  
  // If CCID response is a request for time extension, discard the CCID message
  // and return with PROCESS_RX_RESPONSE_REQUEST_TIME_EXTENSION (driver will not
  // notify the application and wait for a new Bulk-In).
  if (status & CCID_SLOT_STATUS_COMMAND_REQUESTS_TIME_EXTENSION) {
    TU_LOG_CCID_INLINE(p_ccid, " (request for time extension)\n");
    info.process_status = PROCESS_RX_RESPONSE_REQUEST_TIME_EXTENSION;
    tu_fifo_discard_n(&p_ccid->stream.rx.ff, tot_response_size);
    return info;
  }

  // Check if CCID status indicates an error or OK. Set returned process_status
  // accordingly. Then in both cases, read the response into the command's
  // response buffer (driver will hand over to application via callback;
  // error code will be available to application within the response header).
  if (status & (CCID_SLOT_STATUS_COMMAND_FAILED | CCID_SLOT_STATUS_ICC_NOT_PRESENT | CCID_SLOT_STATUS_ICC_PRESENT_INACTIVE)) {
    TU_LOG_CCID_INLINE(p_ccid, " (error 0x%02x)\n", header.bError);
    info.process_status = PROCESS_RX_RESPONSE_CCID_ERROR;
  } else {
    TU_LOG_CCID_INLINE(p_ccid, " (ok)\n");
    info.process_status = PROCESS_RX_RESPONSE_COMPLETE;
  }

  // Pointer to the command from the command_queue that the CCID response
  // being processed corresponds to.
  ccidh_pending_command_t* p_command = &slot->command_queue[command_index];
  TU_LOG_CCID(p_ccid, "PROCESS: corresponding command type was 0x%02x", p_command->command_buf[0]);

  TU_LOG_CCID(p_ccid, "PROCESS: storing %u-bytes response in corresponding command buffer", tot_response_size);
  tu_edpt_stream_read(&p_ccid->stream.rx, p_command->response_buf, tot_response_size);
  p_command->response_size = tot_response_size;
  
  TU_LOG_CCID(p_ccid, "PROCESS: --- CCID RESPONSE -------------------------------------");
  TU_LOG_CCID_BYTEARRAY(p_ccid, tot_response_size, p_command->response_buf, 0, "PROCESS: ");
  TU_LOG_CCID(p_ccid, "PROCESS: -------------------------------------------------------");
  
  info.command_buffer = (ccid_command_header_t*) p_command->command_buf;
  info.response_buffer = (ccid_response_header_t*) p_command->response_buf;
  return info;
}

//--------------------------------------------------------------------+
// APPLICATION API
//--------------------------------------------------------------------+

uint8_t tuh_ccid_get_num_interfaces() {
  uint8_t n = 0;
  for (uint8_t i = 0; i < CFG_TUH_CCID; i++) {
    if (ccidh_interfaces[i].daddr > 0) {
      n += 1;
    }
  }
  return n;
}

ccidh_reader_descriptor_t* tuh_ccid_get_reader_descriptor(uint8_t itf) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  return &p_ccid->reader_config;
}

ccid_slot_parameters_t* tuh_ccid_get_card_parameters(uint8_t itf, uint8_t card) {
  // TODO: Add checks to ensure returned data is not stale/garbage, return NULL if needed.
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  return &p_ccid->smartcards[card].parameters;
}

ccid_slot_status_t* tuh_ccid_get_card_status(uint8_t itf, uint8_t card) {
  // TODO: Add checks to ensure returned data is not stale/garbage, return NULL if needed.
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  return &p_ccid->smartcards[card].status;
}

bool tuh_ccid_is_reader_sync(uint8_t itf) {
  bool are_all_synced = true;
  for (size_t card = 0; card < CFG_TUH_CCID_MAX_CARDS_PER_READER; card++) {
    are_all_synced = are_all_synced && tuh_ccid_is_card_sync(itf, card);
  }
  return are_all_synced;
}

bool tuh_ccid_is_card_sync(uint8_t itf, uint8_t card) {
  bool are_all_synced = true;
  for (size_t command_index = 0; command_index < CFG_TUH_CCID_MAX_PENDING_COMMANDS; command_index++) {
    are_all_synced = are_all_synced && tuh_ccid_is_command_sync(itf, card, command_index);
  }
  return are_all_synced;
}

bool tuh_ccid_is_command_sync(uint8_t itf, uint8_t card, uint8_t command_index) {
  const ccidh_interface_t *p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_type = (&p_ccid->smartcards[card].command_queue[command_index])->command_buf[0];
  uint8_t response_size = (&p_ccid->smartcards[card].command_queue[command_index])->response_size;
  // TU_LOG_CCID(p_ccid, "ISSYNC: [slot %u] checking previous command at %u/%u : command_type 0x%02x with response size %u", card, command_index, CFG_TUH_CCID_MAX_PENDING_COMMANDS - 1, command_type, response_size);
  if (command_type != 0 && response_size == 0) {
    // TU_LOG_CCID(p_ccid, "ISSYNC: [slot %u] (pending or busy)", card);
    return false;
  }
  // TU_LOG_CCID(p_ccid, "ISSYNC: [slot %u] (free or synced)", card);
  return true;
}

#if CFG_TUH_CCID_MAX_PENDING_COMMANDS >= 2
// request slot parameters and status on each card attached to the reader (
// combines tuh_ccid_request_get_slot_status() and tuh_ccid_request_get_parameters())
uint8_t tuh_ccid_request_init_reader(uint8_t itf) {
  uint8_t last_command_index;
  ccidh_reader_descriptor_t* reader = tuh_ccid_get_reader_descriptor(itf);
  for (size_t slot = 0; slot <= reader->bMaxSlotIndex && slot < CFG_TUH_CCID_MAX_CARDS_PER_READER; slot++) {
    last_command_index = tuh_ccid_request_get_slot_status(itf, slot);
    if (last_command_index == TUSB_INDEX_INVALID_8)
      return TUSB_INDEX_INVALID_8;
    last_command_index = tuh_ccid_request_get_parameters(itf, slot);
    if (last_command_index == TUSB_INDEX_INVALID_8)
      return TUSB_INDEX_INVALID_8;
  }
  return last_command_index;
}
#endif

uint8_t tuh_ccid_request_icc_power_on(uint8_t itf, uint8_t card, uint8_t bPowerSelect) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_ICC_POWER_ON;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = bPowerSelect;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_icc_power_off(uint8_t itf, uint8_t card) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_ICC_POWER_OFF;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_get_slot_status(uint8_t itf, uint8_t card) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_GET_SLOT_STATUS;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_xfr_block(uint8_t itf, uint8_t card, uint8_t bBWI, uint16_t levelParameter, uint8_t* data, uint32_t length) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command_header = p_card->command_queue[command_index].command_buf;
  command_header[0] = CCID_MSG_P2R_XFR_BLOCK;
  command_header[1] = (length >> 0);
  command_header[2] = (length >> 8);
  command_header[3] = (length >> 16);
  command_header[4] = (length >> 24);
  command_header[5] = card;
  command_header[6] = p_card->next_bSeq++;
  command_header[7] = bBWI;
  command_header[8] = (levelParameter >> 0);
  command_header[9] = (levelParameter >> 8);
  memcpy(command_header+10, data, length);
  // TODO this most likely won't work when data length is larger than FIFO
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_get_parameters(uint8_t itf, uint8_t card) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_GET_PARAMETERS;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_reset_parameters(uint8_t itf, uint8_t card) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_RESET_PARAMETERS;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_set_parameters_t0(uint8_t itf, uint8_t card, uint8_t bmFindexDindex, uint8_t bmTCCKST0, uint8_t bGuardTimeT0, uint8_t bWaitingIntegerT0, uint8_t bClockStop) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command_w_data = p_card->command_queue[command_index].command_buf;
  command_w_data[0] = CCID_MSG_P2R_SET_PARAMETERS;
  command_w_data[1] = 0;
  command_w_data[2] = 0;
  command_w_data[3] = 0;
  command_w_data[4] = 5;
  command_w_data[5] = card;
  command_w_data[6] = p_card->next_bSeq++;
  command_w_data[7] = 0;
  command_w_data[8] = 0;
  command_w_data[9] = 0;
  command_w_data[10] = bmFindexDindex;
  command_w_data[11] = bmTCCKST0;
  command_w_data[12] = bGuardTimeT0;
  command_w_data[13] = bWaitingIntegerT0;
  command_w_data[14] = bClockStop;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_set_parameters_t1(uint8_t itf, uint8_t card, uint8_t bmFindexDindex, uint8_t bmTCCKST1, uint8_t bGuardTimeT1, uint8_t bWaitingIntegerT1, uint8_t bClockStop, uint8_t bIFSC, uint8_t bNadValue) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command_w_data = p_card->command_queue[command_index].command_buf;
  command_w_data[0] = CCID_MSG_P2R_SET_PARAMETERS;
  command_w_data[1] = 0;
  command_w_data[2] = 0;
  command_w_data[3] = 0;
  command_w_data[4] = 7;
  command_w_data[5] = card;
  command_w_data[6] = p_card->next_bSeq++;
  command_w_data[7] = 0;
  command_w_data[8] = 0;
  command_w_data[9] = 0;
  command_w_data[10] = bmFindexDindex;
  command_w_data[11] = bmTCCKST1;
  command_w_data[12] = bGuardTimeT1;
  command_w_data[13] = bWaitingIntegerT1;
  command_w_data[14] = bClockStop;
  command_w_data[15] = bIFSC;
  command_w_data[16] = bNadValue;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_escape(uint8_t itf, uint8_t card, uint8_t* data, uint32_t length) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command_header = p_card->command_queue[command_index].command_buf;
  command_header[0] = CCID_MSG_P2R_ESCAPE;
  command_header[1] = (length >> 24);
  command_header[2] = (length >> 16);
  command_header[3] = (length >> 8);
  command_header[4] = (length >> 0);
  command_header[5] = card;
  command_header[6] = p_card->next_bSeq++;
  command_header[7] = 0;
  command_header[8] = 0;
  command_header[9] = 0;
  memcpy(command_header+10, data, length);
  // TODO this most likely won't work when data length is larger than FIFO
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_icc_clock(uint8_t itf, uint8_t card, bool stop) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_ICC_CLOCK;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = stop;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_t0_apdu_set_envelope(uint8_t itf, uint8_t card, bool envelope) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_T0_APDU;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0b00000001;
  command[8] = envelope;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_t0_apdu_set_get_response(uint8_t itf, uint8_t card, bool get_response) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_T0_APDU;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0b00000010;
  command[8] = 0;
  command[9] = get_response;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_secure(uint8_t itf, uint8_t card, uint8_t BWI, uint16_t level_parameter, uint8_t* data, uint32_t length) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command_header = p_card->command_queue[command_index].command_buf;
  command_header[0] = CCID_MSG_P2R_T0_APDU;
  command_header[1] = (length >> 24);
  command_header[2] = (length >> 16);
  command_header[3] = (length >> 8);
  command_header[4] = (length >> 0);
  command_header[5] = card;
  command_header[6] = p_card->next_bSeq++;
  command_header[7] = BWI;
  command_header[8] = (level_parameter >> 8);
  command_header[9] = (level_parameter >> 0);
  memcpy(command_header+10, data, length);
  // TODO this most likely won't work when data length is larger than FIFO
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_mechanical(uint8_t itf, uint8_t card, uint8_t function) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_MECHANICAL;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = function;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_abort(uint8_t itf, uint8_t card) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command = p_card->command_queue[command_index].command_buf;
  command[0] = CCID_MSG_P2R_ABORT;
  command[1] = 0;
  command[2] = 0;
  command[3] = 0;
  command[4] = 0;
  command[5] = card;
  command[6] = p_card->next_bSeq++;
  command[7] = 0;
  command[8] = 0;
  command[9] = 0;
  advance_command_queue(p_ccid, card);
  return command_index;
}

uint8_t tuh_ccid_request_set_data_rate_and_clock_frequency(uint8_t itf, uint8_t card, uint32_t clock_frequency, uint32_t data_rate) {
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_VERIFY(p_ccid);
  uint8_t command_index = get_next_free_command_index(p_ccid, card);
  if (command_index == TUSB_INDEX_INVALID_8)
    return TUSB_INDEX_INVALID_8;
  ccidh_reader_slot_t* p_card = &p_ccid->smartcards[card];
  uint8_t* command_w_data = p_card->command_queue[command_index].command_buf;
  command_w_data[0] = CCID_MSG_P2R_SET_DATA_RATE_AND_CLOCK_FREQUENCY;
  command_w_data[1] = 0;
  command_w_data[2] = 0;
  command_w_data[3] = 0;
  command_w_data[4] = 8;
  command_w_data[5] = card;
  command_w_data[6] = p_card->next_bSeq++;
  command_w_data[7] = 0;
  command_w_data[8] = 0;
  command_w_data[9] = 0;
  command_w_data[10] = (clock_frequency >> 24);
  command_w_data[11] = (clock_frequency >> 16);
  command_w_data[12] = (clock_frequency >> 8);
  command_w_data[13] = (clock_frequency >> 0);
  command_w_data[14] = (data_rate >> 24);
  command_w_data[15] = (data_rate >> 16);
  command_w_data[16] = (data_rate >> 8);
  command_w_data[17] = (data_rate >> 0);
  advance_command_queue(p_ccid, card);
  return command_index;
}

//--------------------------------------------------------------------+
// APPLICATION API Callbacks
//--------------------------------------------------------------------+

TU_ATTR_WEAK void tuh_ccid_mount_cb(uint8_t itf) {
  (void) itf;
}

TU_ATTR_WEAK void tuh_ccid_umount_cb(uint8_t itf) {
  (void) itf;
}

TU_ATTR_WEAK void tuh_ccid_r2p_cb(uint8_t itf, ccidh_process_rx_status_t process_status, uint8_t command_index, ccid_command_header_t* command, ccid_response_header_t* response) {
  (void) itf;
  (void) process_status;
  (void) command_index;
  (void) command;
  (void) response;
}

TU_ATTR_WEAK extern void tuh_ccid_r2p_driver_error_cb(uint8_t itf) {
  (void) itf;
}

TU_ATTR_WEAK void tuh_ccid_tx_complete_cb(uint8_t itf) {
  (void) itf;
}

//--------------------------------------------------------------------+
// CLASS-USBH API
//--------------------------------------------------------------------+

bool ccidh_init(void) {
  tu_memclr(ccidh_interfaces, sizeof(ccidh_interfaces));
  for (size_t itf = 0; itf < CFG_TUH_CCID; itf++) {
    ccidh_interface_t* p_ccid = &ccidh_interfaces[itf];
    ccidh_bulk_edpt_buffers_t* p_epbuf = &ccidh_bulk_edpt_buffers[itf];
    TU_ASSERT(tu_edpt_stream_init(&p_ccid->stream.tx, true, false, false, p_ccid->stream.tx_ff_buf,
                                  CFG_TUH_CCID_TX_BUFSIZE, p_epbuf->tx));
    TU_ASSERT(tu_edpt_stream_init(&p_ccid->stream.rx, true, false, false, p_ccid->stream.rx_ff_buf,
                                  CFG_TUH_CCID_RX_BUFSIZE, p_epbuf->rx));
    for (size_t card = 0; card < CFG_TUH_CCID_MAX_CARDS_PER_READER; card++) {
      for (size_t command_index = 0; command_index < CFG_TUH_CCID_MAX_PENDING_COMMANDS; command_index++) {
        clear_queued_command(p_ccid, card, command_index);  // clears but also sets bSeq to TUSB_INDEX_INVALID_8
      }
    }
  }
  return true;
}

bool ccidh_deinit(void) {
  for (size_t i = 0; i < CFG_TUH_CCID; i++) {
    ccidh_interface_t* p_ccid = get_itf(i);
    tu_edpt_stream_deinit(&p_ccid->stream.tx);
    tu_edpt_stream_deinit(&p_ccid->stream.rx);
  }
  return true;
}

void ccidh_close(uint8_t daddr) {
  // TODO Must also implement SUSPEND and probably application callback to perform memory cleanup;
  // closes should send PC_to_RDR_IccPowerOff, wakeups should send PC_to_RDR_IccPowerOn over the CCID Bulk-Out
  for (uint8_t itf = 0; itf < CFG_TUH_CCID; itf++) {
    ccidh_interface_t* p_ccid = get_itf(itf);
    if (p_ccid == NULL)
      continue;
    if (p_ccid->daddr == daddr) {
      TU_LOG_CCID(p_ccid, "close");
      tuh_ccid_umount_cb(itf); // invoke callback

      p_ccid->daddr            = 0;
      p_ccid->bInterfaceNumber = 0;
      tu_edpt_stream_close(&p_ccid->stream.tx);
      tu_edpt_stream_close(&p_ccid->stream.rx);
    }
  }
}

bool ccidh_xfer_cb(uint8_t daddr, uint8_t ep_addr, xfer_result_t event, uint32_t xferred_bytes) {
  // TODO handle stall response, retry failed transfer ...

  if(event != XFER_RESULT_SUCCESS) {
    TU_LOG_DRV("Unsuccessful USB transfer !");
    return false;
  }

  uint8_t const itf = get_idx_by_ep_addr(daddr, ep_addr);
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_ASSERT(p_ccid);

  if (ep_addr == p_ccid->stream.tx.ep_addr) {
    tuh_ccid_tx_complete_cb(itf); // invoke transmit complete callback
    if (0 == tu_edpt_stream_write_xfer(&p_ccid->stream.tx)) {
      // If there is no data left, a ZLP should be sent if:
      // - xferred_bytes is multiple of EP Packet size and not zero
      (void) tu_edpt_stream_write_zlp_if_needed(&p_ccid->stream.tx, xferred_bytes);
    }
    return true;

  } else if (ep_addr == p_ccid->stream.rx.ep_addr) {
    TU_LOG_CCID(p_ccid, "RX: new Bulk-IN transfer completed: %u bytes", xferred_bytes);
    // Consume USB EDPT RX buffer into CCID driver's RX buffer.
    // Before this point, the CCID driver's RX buffer should either be empty or
    // contain the begining of an incoming CCID response that was split across
    // multiple USB packets. In this case the incoming Bulk-In is the followup
    // of the previously received partial CCID response. After this
    // tu_edpt_stream_read_xfer_complete(), the CCID driver's RX buffer will
    // either contain a full CCID response, or a partial CCID response.
    tu_edpt_stream_read_xfer_complete(&p_ccid->stream.rx, xferred_bytes);
    TU_LOG_CCID(p_ccid, "RX: appended %u bytes to FIFO (FIFO is now at %lu/%lu)", xferred_bytes, tu_edpt_stream_read_available(&p_ccid->stream.rx), p_ccid->stream.rx.ff.depth);

    // Processing of the CCID driver's RX buffer is performed by
    // process_rx_xfer(). Returned info's process_status field will tell us what
    // happened (and we will decide what to do). The process_rx_xfer() method
    // takes care of reading/clearing the CCID driver's RX buffer.
    process_rx_info_t rx_info = process_rx_xfer(p_ccid);
    
    switch (rx_info.process_status) {
      // CALLBACKS
      case PROCESS_RX_RESPONSE_COMPLETE:
      case PROCESS_RX_RESPONSE_CCID_ERROR:
        TU_LOG_CCID(p_ccid, "RX: response ready; invoking application callback");
        tuh_ccid_r2p_cb(itf, rx_info.process_status, rx_info.command_index, rx_info.command_buffer, rx_info.response_buffer);
        TU_LOG_CCID(p_ccid, "RX: callback executed");
        // TODO: PROCESS_RX_RESPONSE_PENDING may lead to special handling, but
        // application can see the flag when processing the response. Decide
        // whether it is the application's responsibility to detect it or if
        // another callback should be created.
        break;
      case PROCESS_RX_RESPONSE_DRIVER_ERROR:
        TU_LOG_CCID(p_ccid, "RX: driver error while parsing response; invoking application callback");
        tuh_ccid_r2p_driver_error_cb(itf);
        TU_LOG_CCID(p_ccid, "RX: callback executed");
        break;
      // OTHERS
      case PROCESS_RX_RESPONSE_INCOMPLETE:
        TU_LOG_CCID(p_ccid, "RX: response is incomplete; stashing, next Bulk-IN should follow");
        // do nothing (application callback will be called once response is received).
        break;
      case PROCESS_RX_RESPONSE_REQUEST_TIME_EXTENSION:
        TU_LOG_CCID(p_ccid, "RX: response not ready, device requested time extention, next Bulk-In should follow");
        // do nothing (application callback will be called once response is received)
        // TODO: PROCESS_RX_RESPONSE_REQUEST_TIME_EXTENSION should notify the
        // application via an callback, such that the application can decide how
        // to handle the wait (in case it is blocking, or the user is left
        // waiting, ...)
        break;
    }

    switch (rx_info.process_status) {
      // Response was complete, application callback has been called, clear
      // corresponding command queue slot.
      case PROCESS_RX_RESPONSE_COMPLETE:
      case PROCESS_RX_RESPONSE_CCID_ERROR:
        uint8_t slot_index = ((ccid_response_header_t*) rx_info.command_buffer)->bSlot;
        TU_LOG_CCID(p_ccid, "RX: clearing corresponding command buffer");
        clear_queued_command(p_ccid, slot_index, rx_info.command_index);
        TU_LOG_CCID(p_ccid, "RX: advancing command queue");
        advance_command_queue(p_ccid, slot_index);
        break;
      case PROCESS_RX_RESPONSE_DRIVER_ERROR:
      // TODO: In case of PROCESS_RX_RESPONSE_DRIVER_ERROR, there may be cases
      // where the command should be left pending as a future CCID response
      // leading to a valid response may arrive.
      //
      // Response was not complete, keep the command in the command queue
      // such that the next corresponding response Bulk-In can be mapped
      // to the command.
      case PROCESS_RX_RESPONSE_REQUEST_TIME_EXTENSION:
      case PROCESS_RX_RESPONSE_INCOMPLETE:
        break;
    }

    TU_LOG_CCID(p_ccid, "RX: preparing for next Bulk-In");
    // prepare for next RX transfer
    tu_edpt_stream_read_xfer(&p_ccid->stream.rx);
    return true;

  } else if (ep_addr == p_ccid->interrupt_ep_addr) {
    // TODO handle notification endpoint
    return true;
  } else {
    return false;
  }
}

uint16_t ccidh_open(uint8_t rhport, uint8_t daddr, const tusb_desc_interface_t* itf_desc, uint16_t max_len) {
  (void)rhport;
  const uint8_t* p_desc = (const uint8_t*) itf_desc;
  const uint8_t* desc_end = p_desc + max_len;

  TU_VERIFY(itf_desc->bInterfaceClass == TUSB_CLASS_SMART_CARD, 0);

  //------------- USB Interface descriptor -------------//
  // Check CCID interface constants
  TU_ASSERT(tu_desc_len(p_desc) <= max_len, 0);
  TU_ASSERT(itf_desc->bLength == 9, 0);
  TU_ASSERT(itf_desc->bDescriptorType == TUSB_DESC_INTERFACE, 0);
  TU_ASSERT(itf_desc->bNumEndpoints == 2 || itf_desc->bNumEndpoints == 3, 0);
  TU_ASSERT(itf_desc->bInterfaceClass == TUSB_CLASS_SMART_CARD, 0);
  TU_ASSERT(itf_desc->bInterfaceSubClass == 0, 0);
  TU_ASSERT(itf_desc->bInterfaceProtocol == 0, 0);

  // Find free CCID slot in memory
  int itf = TUSB_INDEX_INVALID_8;
  for(uint8_t i = 0; i < CFG_TUH_CCID; i++) {
    if (ccidh_interfaces[i].daddr == 0) {
      itf = i;
    }
  }
  TU_ASSERT(itf != TUSB_INDEX_INVALID_8, 0);

  // Pull CCID interface variables
  ccidh_interface_t *p_ccid = &ccidh_interfaces[itf];
  p_ccid->daddr             = daddr;
  p_ccid->bInterfaceNumber  = itf_desc->bInterfaceNumber;
  p_ccid->bAlternateSetting = itf_desc->bAlternateSetting;
  p_ccid->iInterface        = itf_desc->iInterface;
  bool has_interrupt_ep = (itf_desc->bNumEndpoints == 3);

  TU_ASSERT(p_ccid, 0);
  p_desc = tu_desc_next(p_desc);

  //------------- CCID reader descriptor -------------//
  // Check descriptor constants
  TU_ASSERT(desc_end - p_desc >= 0x36, 0);
  TU_ASSERT(0x36 == tu_desc_len(p_desc), 0);
  TU_ASSERT(0x21 == tu_desc_type(p_desc), 0);
  // Pull CCID reader variables
  ccidh_reader_descriptor_t* reader_desc = &p_ccid->reader_config;
  reader_desc->bcdCCID = word(p_desc, 2);
  reader_desc->bMaxSlotIndex = p_desc[4];
  reader_desc->bVoltageSupport = p_desc[5];
  reader_desc->dwProtocols = dword(p_desc, 6);
  reader_desc->dwDefaultClock = dword(p_desc, 10);
  reader_desc->dwMaxCCIDMessageLength = dword(p_desc, 14);
  reader_desc->bNumClockSupported = p_desc[18];
  reader_desc->dwDataRate = dword(p_desc, 19);
  reader_desc->dwMaxDataRate = dword(p_desc, 23);
  reader_desc->bNumDataRatesSupported = p_desc[27];
  reader_desc->dwMaxIFSD = p_desc[28];
  reader_desc->dwSynchProtocols = dword(p_desc, 32);
  reader_desc->dwMechanical = dword(p_desc, 36);
  reader_desc->dwFeatures = dword(p_desc, 40);
  reader_desc->dwMaxCCIDMessageLength = dword(p_desc, 44);
  reader_desc->bClassGetResponse = dword(p_desc, 48);
  reader_desc->bClassEnvelope = p_desc[49];
  reader_desc->wLcdLayout = word(p_desc, 50);
  reader_desc->bPINSupport = p_desc[52];
  reader_desc->bMaxCCIDBusySlots = p_desc[53];
  
  p_desc = tu_desc_next(p_desc);

  //-------- 1st, 2nd, (3rd) endpoint descriptors --------//
  for (int i = 0; i < 3; i++) {
    TU_ASSERT(((size_t) (desc_end - p_desc)) >= sizeof(tusb_desc_endpoint_t), 0);
    TU_ASSERT(TUSB_DESC_ENDPOINT == tu_desc_type(p_desc), 0);
    const tusb_desc_endpoint_t* desc_ep = (const tusb_desc_endpoint_t*) p_desc;
    TU_ASSERT(tuh_edpt_open(daddr, desc_ep), 0);
    if (desc_ep->bmAttributes.xfer == TUSB_XFER_BULK &&
        tu_edpt_dir(desc_ep->bEndpointAddress) == TUSB_DIR_IN) {
      p_ccid->stream.rx.ep_addr = desc_ep->bEndpointAddress;
      tu_edpt_stream_open(&p_ccid->stream.rx, p_ccid->daddr, desc_ep, tu_edpt_packet_size(desc_ep));
      tu_edpt_stream_clear(&p_ccid->stream.rx);
    }
    else if (desc_ep->bmAttributes.xfer == TUSB_XFER_BULK &&
             tu_edpt_dir(desc_ep->bEndpointAddress) == TUSB_DIR_OUT) {
      p_ccid->stream.tx.ep_addr = desc_ep->bEndpointAddress;
      tu_edpt_stream_open(&p_ccid->stream.tx, p_ccid->daddr, desc_ep, tu_edpt_packet_size(desc_ep));
      tu_edpt_stream_clear(&p_ccid->stream.tx);
    }
    else if (desc_ep->bmAttributes.xfer == TUSB_XFER_INTERRUPT &&
             tu_edpt_dir(desc_ep->bEndpointAddress) == TUSB_DIR_IN) {
      TU_ASSERT(has_interrupt_ep, 0);
      p_ccid->interrupt_ep_addr = desc_ep->bEndpointAddress;
    }

    p_desc = tu_desc_next(p_desc);
  }

  return p_desc - (const uint8_t*) itf_desc;
}

bool ccidh_set_config(uint8_t daddr, uint8_t itf_num) {
  const uint8_t itf = get_idx_by_daddr(daddr, itf_num);
  ccidh_interface_t* p_ccid = get_itf(itf);
  TU_ASSERT(p_ccid);
  TU_LOG_CCID(p_ccid, "set config");

  tuh_ccid_mount_cb(itf);
  tu_edpt_stream_read_xfer(&p_ccid->stream.rx);

  usbh_driver_set_config_complete(daddr, p_ccid->bInterfaceNumber);
  return true;
}


#endif
