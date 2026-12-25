/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Saulo Verissimo
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUD_ENABLED && CFG_TUD_MIDI2

#include <string.h>

#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "midi2_device.h"

//--------------------------------------------------------------------+
// Weak stubs
//--------------------------------------------------------------------+
TU_ATTR_WEAK void tud_midi2_rx_cb(uint8_t itf) { (void) itf; }
TU_ATTR_WEAK void tud_midi2_set_itf_cb(uint8_t itf, uint8_t alt) { (void) itf; (void) alt; }
TU_ATTR_WEAK bool tud_midi2_get_req_itf_cb(uint8_t rhport, const tusb_control_request_t* request) {
  (void) rhport; (void) request; return false;
}
TU_ATTR_WEAK const char* tud_midi2_ep_name_cb(uint8_t itf) {
  (void) itf; return CFG_TUD_MIDI2_EP_NAME;
}
TU_ATTR_WEAK const char* tud_midi2_product_id_cb(uint8_t itf) {
  (void) itf; return CFG_TUD_MIDI2_PRODUCT_ID;
}
TU_ATTR_WEAK const char* tud_midi2_fb_name_cb(uint8_t itf, uint8_t fb_idx) {
  (void) itf; (void) fb_idx; return NULL;
}
TU_ATTR_WEAK tud_midi2_stream_result_t tud_midi2_stream_msg_cb(uint8_t itf, const uint32_t* ump_words) {
  (void) itf; (void) ump_words; return MIDI2_STREAM_PASS;
}
TU_ATTR_WEAK bool tud_midi2_device_identity_cb(uint8_t itf, tud_midi2_device_identity_t* identity) {
  (void) itf; (void) identity; return false;
}

//--------------------------------------------------------------------+
// Byte order note
//--------------------------------------------------------------------+
// Per USB-MIDI 2.0 Section 3.2.2, each 32-bit UMP word is transmitted with the
// least significant byte first. This driver reads and writes UMP words as
// native uint32_t through tu_edpt_stream_read/write. All TinyUSB targets are
// little-endian, so the in-memory layout already matches the wire order and no
// swap is needed. If a big-endian target is ever supported, wrap access with
// tu_htole32 / tu_le32toh at the buffer boundary.

//--------------------------------------------------------------------+
// UMP Stream Message Constants
//--------------------------------------------------------------------+
// UMP Message Type for Stream messages (bits 31:28)
enum {
  MT_STREAM                 = 0x0F,
};

// UMP Stream Status values (10-bit, bits 25:16)
enum {
  STREAM_ENDPOINT_DISCOVERY = 0x000,
  STREAM_ENDPOINT_INFO      = 0x001,
  STREAM_DEVICE_IDENTITY    = 0x002,
  STREAM_EP_NAME            = 0x003,
  STREAM_PROD_INSTANCE_ID   = 0x004,
  STREAM_CONFIG_REQUEST     = 0x005,
  STREAM_CONFIG_NOTIFY      = 0x006,
  STREAM_FB_DISCOVERY       = 0x010,
  STREAM_FB_INFO            = 0x011,
  STREAM_FB_NAME            = 0x012,
};

enum {
  UMP_VER_MAJOR = 1,
  UMP_VER_MINOR = 1,
};

// Function Block Info Notification low byte: UI hint (bits 5:4) + direction
// (bits 1:0). See USB-MIDI 2.0 / UMP Function Block Info Notification.
enum {
  FB_DIR_INPUT   = 0x1,
  FB_DIR_OUTPUT  = 0x2,
  FB_DIR_BIDIR   = 0x3,
  FB_UI_RECEIVER = (1u << 4),
  FB_UI_SENDER   = (1u << 5),
};

// Endpoint Info Notification carries the number of Function Blocks in 7 bits
#define FB_COUNT_MAX 0x7Fu

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF
//--------------------------------------------------------------------+
typedef struct {
  uint8_t ep_addr;
  uint16_t mps;
  tu_fifo_t ff;

#if CFG_TUD_EDPT_DEDICATED_HWFIFO == 0
  uint8_t* ep_buf;
#endif
} midi2d_tx_t;

typedef struct {
  uint8_t rhport;
  uint8_t itf_num;
  uint8_t alt_setting;
  uint8_t protocol;
  bool    negotiated;

  // Discovery reply bits waiting for TX FIFO room, drained on TX complete
  uint8_t nego_pending_ep_filter;
  uint8_t nego_pending_fb_filter;
  uint8_t nego_pending_fb_num;    // block requested by the pending discovery, 0xFF = all
  uint8_t nego_pending_fb_next;   // next block index to reply for
  bool nego_pending_fb_restart;   // restart after the active FB name when requests merge
  uint16_t nego_text_status;      // text reply owning nego_text_offset, 0 = none
  uint16_t nego_text_offset;      // progress into the text reply being sent
  uint8_t nego_text_index;        // Function Block index for an active FB name

  /*------------- From this point, data is not cleared by bus reset -------------*/
  struct {
    midi2d_tx_t      tx;
    tu_edpt_stream_t rx;

    uint8_t rx_ff_buf[CFG_TUD_MIDI2_RX_BUFSIZE];
    uint8_t tx_ff_buf[CFG_TUD_MIDI2_TX_BUFSIZE];
  } ep_stream;
} midi2d_interface_t;

// Skip local EP buffer if dedicated hw FIFO is supported
#if CFG_TUD_EDPT_DEDICATED_HWFIFO == 0
typedef struct {
  TUD_EPBUF_DEF(epin, CFG_TUD_MIDI2_TX_EPSIZE);
  TUD_EPBUF_DEF(epout, CFG_TUD_MIDI2_RX_EPSIZE);
} midi2d_epbuf_t;

CFG_TUD_MEM_SECTION static midi2d_epbuf_t _midi2d_epbuf[CFG_TUD_MIDI2];
#endif

TU_VERIFY_STATIC(CFG_TUD_MIDI2_NUM_GROUPS >= 1 && CFG_TUD_MIDI2_NUM_GROUPS <= 16,
                 "CFG_TUD_MIDI2_NUM_GROUPS must be 1..16");

#define ITF_MEM_RESET_SIZE offsetof(midi2d_interface_t, ep_stream)

static midi2d_interface_t _midi2d_itf[CFG_TUD_MIDI2];

// Default Group Terminal Block descriptor (USB-MIDI 2.0 spec, Table 5-5/5-6)
static const uint8_t _default_gtb_desc[] = {
  // GTB Header (5 bytes)
  5,                                        // bLength
  MIDI2_CS_GRP_TRM_BLOCK,                   // bDescriptorType
  MIDI2_GRP_TRM_BLOCK_HEADER,               // bDescriptorSubtype
  U16_TO_U8S_LE(18),                        // wTotalLength (5 + 13 = 18)

  // GTB Entry (13 bytes)
  13,                                       // bLength
  MIDI2_CS_GRP_TRM_BLOCK,                   // bDescriptorType
  MIDI2_GRP_TRM_BLOCK_ENTRY,                // bDescriptorSubtype
  1,                                        // bGrpTrmBlkID
  0x00,                                     // bGrpTrmBlkType: bidirectional
  0x00,                                     // nGroupTrm: first group (0)
  CFG_TUD_MIDI2_NUM_GROUPS,                 // nNumGroupTrm
  CFG_TUD_MIDI2_BLOCK_STRIDX,               // iBlockItem: string descriptor index (0 = none)
  CFG_TUD_MIDI2_GTB_PROTOCOL,               // bMIDIProtocol: default MIDI protocol
  0, 0,                                     // wMaxInputBandwidth: unknown
  0, 0                                      // wMaxOutputBandwidth: unknown
};

// Map GTB bGrpTrmBlkType to the FB Info Notification low byte (UI hint + dir).
static inline uint8_t _fb_dir_byte(uint8_t gtb_type) {
  switch (gtb_type) {
    case MIDI2_GTB_INPUT_ONLY:  return FB_UI_RECEIVER | FB_DIR_INPUT;
    case MIDI2_GTB_OUTPUT_ONLY: return FB_UI_SENDER | FB_DIR_OUTPUT;
    default:                    return FB_UI_RECEIVER | FB_UI_SENDER | FB_DIR_BIDIR;
  }
}

// Walk the GTB descriptor. Returns the number of block entries, FB_COUNT_MAX at
// most. When block `idx` exists, fills its type / first group / group count /
// protocol.
static uint8_t _gtb_blocks(const uint8_t* desc, uint16_t len, uint8_t idx,
                           uint8_t* type, uint8_t* first_group, uint8_t* num_groups,
                           uint8_t* protocol) {
  uint8_t count = 0;
  uint16_t off = MIDI2_GTB_HEADER_LEN;  // skip the list header
  while (count < FB_COUNT_MAX && off + MIDI2_GTB_ENTRY_LEN <= len && desc[off] >= MIDI2_GTB_ENTRY_LEN) {
    if (desc[off + 2] == MIDI2_GRP_TRM_BLOCK_ENTRY) {
      if (count == idx) {
        if (type)        *type = desc[off + 4];        // bGrpTrmBlkType
        if (first_group) *first_group = desc[off + 5]; // nGroupTrm
        if (num_groups)  *num_groups = desc[off + 6];  // nNumGroupTrm
        if (protocol)    *protocol = desc[off + 8];    // bMIDIProtocol
      }
      count++;
    }
    off = (uint16_t)(off + desc[off]);
  }
  return count;
}

static bool _gtb_desc_valid(const uint8_t* desc, uint16_t len) {
  return desc != NULL && len >= TUD_MIDI2_GTB_DESC_LEN(1);
}

// GTB descriptor source: the single source of truth for block topology.
// Override to expose multiple Group Terminal Blocks with independent
// directions and group spans.
TU_ATTR_WEAK const uint8_t* tud_midi2_gtb_desc_cb(uint8_t itf, uint16_t* len) {
  (void) itf;
  *len = (uint16_t) sizeof(_default_gtb_desc);
  return _default_gtb_desc;
}

//--------------------------------------------------------------------+
// Common utility functions
//--------------------------------------------------------------------+

static inline uint8_t _itf_idx(const midi2d_interface_t* p_midi) {
  return (uint8_t)(p_midi - _midi2d_itf);
}

static uint8_t _gtb_block_count(midi2d_interface_t* p_midi) {
  uint16_t len = 0;
  const uint8_t* gtb = tud_midi2_gtb_desc_cb(_itf_idx(p_midi), &len);
  TU_ASSERT(_gtb_desc_valid(gtb, len), 0);
  return _gtb_blocks(gtb, len, 0xFF, NULL, NULL, NULL, NULL);
}

// The protocol in use before any Stream Configuration: the one the first
// Group Terminal Block declares, MIDI 2.0 when that is MIDI 2.0 or unknown.
static uint8_t _gtb_protocol(midi2d_interface_t* p_midi) {
  uint16_t len = 0;
  const uint8_t* gtb = tud_midi2_gtb_desc_cb(_itf_idx(p_midi), &len);
  uint8_t protocol = MIDI2_GTB_PROTOCOL_UNKNOWN;
  if (_gtb_desc_valid(gtb, len)) {
    _gtb_blocks(gtb, len, 0, NULL, NULL, NULL, &protocol);
  }
  switch (protocol) {
    case MIDI2_GTB_PROTOCOL_MIDI1_64:
    case MIDI2_GTB_PROTOCOL_MIDI1_64_JR:
    case MIDI2_GTB_PROTOCOL_MIDI1_128:
    case MIDI2_GTB_PROTOCOL_MIDI1_128_JR:
      return MIDI_PROTOCOL_MIDI1;
    default:
      return MIDI_PROTOCOL_MIDI2;
  }
}

static inline bool _tx_opened(const midi2d_interface_t* p_midi) {
  return p_midi->ep_stream.tx.ep_addr != 0;
}

static uint8_t _tx_byte_at(const tu_fifo_buffer_info_t* info, uint16_t offset) {
  if (offset < info->linear.len) {
    return info->linear.ptr[offset];
  }

  offset = (uint16_t) (offset - info->linear.len);
  if (offset < info->wrapped.len) {
    return info->wrapped.ptr[offset];
  }

  return 0;
}

// Calculate the largest byte count that contains only whole UMP packets and
// fits in one USB transfer (<= mps).
static uint16_t _tx_nonseg_len_to_mps(midi2d_tx_t* tx) {
  tu_fifo_buffer_info_t info;
  tu_fifo_get_read_info(&tx->ff, &info);

  const uint16_t available = (uint16_t) (info.linear.len + info.wrapped.len);
  uint16_t bytes = 0;

  while (bytes < tx->mps) {
    if ((uint16_t) (available - bytes) < 4) break;

    uint8_t mt = (uint8_t)((_tx_byte_at(&info, (uint16_t) (bytes + 3)) >> 4) & 0x0F);
    uint8_t pkt_words = midi2_ump_word_count(mt);
    uint16_t pkt_bytes = (uint16_t) pkt_words * 4;

    if (pkt_bytes == 0) break;
    if ((uint16_t) (available - bytes) < pkt_bytes) break;
    if ((uint16_t) (bytes + pkt_bytes) > tx->mps) break;

    bytes = (uint16_t) (bytes + pkt_bytes);
  }

  return bytes;
}

// Start one IN transfer capped at mps, return number of bytes queued to the controller, or 0 if nothing was queued.
static uint16_t _tx_start_xfer(midi2d_interface_t* p_midi) {
  midi2d_tx_t* tx = &p_midi->ep_stream.tx;
  uint16_t ff_count = tu_fifo_count(&tx->ff);

  if (ff_count == 0) return 0;

  if (!usbd_edpt_claim(p_midi->rhport, tx->ep_addr)) return 0;

  uint16_t bytes;
  if (p_midi->alt_setting == 1) {
    bytes = _tx_nonseg_len_to_mps(tx);
  } else {
    bytes = tu_min16(tu_fifo_count(&tx->ff), tx->mps);
  }
  if (bytes == 0) {
    usbd_edpt_release(p_midi->rhport, tx->ep_addr);
    return 0;
  }

#if CFG_TUD_EDPT_DEDICATED_HWFIFO
  TU_ASSERT(usbd_edpt_xfer_fifo(p_midi->rhport, tx->ep_addr, &tx->ff, bytes, false), 0);
#else
  tu_fifo_read_n(&tx->ff, tx->ep_buf, bytes);
  TU_ASSERT(usbd_edpt_xfer(p_midi->rhport, tx->ep_addr, tx->ep_buf, bytes, false), 0);
#endif

  return bytes;
}

static uint32_t _tx_ump_write(midi2d_interface_t* p_midi, const uint32_t* words, uint32_t count) {
  uint32_t written = 0;
  while (written < count) {
    uint8_t mt = (uint8_t)((words[written] >> 28) & 0x0F);
    uint8_t pkt_words = midi2_ump_word_count(mt);
    uint16_t pkt_bytes = (uint16_t) pkt_words * 4;

    if (written + pkt_words > count) break;
    if (tu_fifo_remaining(&p_midi->ep_stream.tx.ff) < pkt_bytes) break;

    if (tu_fifo_write_n(&p_midi->ep_stream.tx.ff, &words[written], pkt_bytes) != pkt_bytes) break;
    written += pkt_words;
  }

  (void) _tx_start_xfer(p_midi);
  return written;
}

//--------------------------------------------------------------------+
// Protocol Negotiation
//--------------------------------------------------------------------+
static void _nego_send_ump(midi2d_interface_t* p_midi, const uint32_t* words, uint8_t count) {
  if (!_tx_opened(p_midi)) return;
  if (tu_fifo_remaining(&p_midi->ep_stream.tx.ff) < (uint32_t) count * 4) return;
  (void) _tx_ump_write(p_midi, words, count);
}

static void _nego_send_endpoint_info(midi2d_interface_t* p_midi) {
  uint32_t msg[4] = {0};
  msg[0] = ((uint32_t) MT_STREAM << 28)
         | ((uint32_t) STREAM_ENDPOINT_INFO << 16)
         | ((uint32_t) UMP_VER_MAJOR << 8)
         | (uint32_t) UMP_VER_MINOR;
  msg[1] = (UINT32_C(1) << 31)  // Static Function Blocks flag
         | ((uint32_t) _gtb_block_count(p_midi) << 24)
         | (UINT32_C(1) << 9)   // MIDI 2.0 Protocol capability
         | (UINT32_C(1) << 8);  // MIDI 1.0 Protocol capability
  _nego_send_ump(p_midi, msg, 4);
}

// Send a UMP Stream text notification, multi-packet (Complete/Start/Continue/
// End in the Format field). When has_index is set, word0 bits 15:8 carry an
// index byte (the Function Block number for FB Name) and 13 chars fit per
// packet; otherwise the text starts there and 14 chars fit (Endpoint Name,
// Product Instance Id).
// Sends a stream text from `offset` and returns how far it got. Resuming keeps
// the End packet, which dropping the tail would lose.
static uint16_t _nego_send_stream_text(midi2d_interface_t* p_midi, uint16_t status,
                                       bool has_index, uint8_t index, const char* str,
                                       uint16_t offset) {
  if (!str || str[0] == '\0') return 0;

  const uint16_t total_len = (uint16_t) strlen(str);
  const uint8_t per_pkt = has_index ? 13 : 14;
  const uint8_t head_chars = has_index ? 1 : 2;  // chars carried in word0
  if (offset >= total_len) return total_len;

  while (offset < total_len) {
    if (tu_fifo_remaining(&p_midi->ep_stream.tx.ff) < 16) break;
    uint16_t remaining = total_len - offset;
    uint8_t n = (uint8_t)((remaining > per_pkt) ? per_pkt : remaining);
    bool is_first = (offset == 0);
    bool is_last  = (remaining <= per_pkt);

    uint8_t form;
    if (is_first && is_last) form = 0;
    else if (is_first)       form = 1;
    else if (is_last)        form = 3;
    else                     form = 2;

    uint32_t msg[4] = {0};
    msg[0] = ((uint32_t) MT_STREAM << 28)
           | ((uint32_t) form << 26)
           | ((uint32_t) status << 16);

    const char* p = str + offset;
    if (has_index) {
      msg[0] |= ((uint32_t) index << 8);                       // bits 15:8 = index
      if (n > 0) msg[0] |= (uint32_t)(uint8_t) p[0];           // bits  7:0 = char 0
    } else {
      if (n > 0) msg[0] |= ((uint32_t)(uint8_t) p[0] << 8);    // bits 15:8 = char 0
      if (n > 1) msg[0] |= (uint32_t)(uint8_t) p[1];           // bits  7:0 = char 1
    }
    for (uint8_t i = head_chars; i < n; i++) {
      uint8_t word_idx = (uint8_t)(1 + (i - head_chars) / 4);
      uint8_t shift    = (uint8_t)(24 - ((i - head_chars) % 4) * 8);
      msg[word_idx] |= ((uint32_t)(uint8_t) p[i] << shift);
    }

    _nego_send_ump(p_midi, msg, 4);
    offset += n;
  }
  return offset;
}

static void _nego_send_config_notify(midi2d_interface_t* p_midi, uint8_t protocol) {
  uint32_t msg[4] = {0};
  msg[0] = ((uint32_t) MT_STREAM << 28)
         | ((uint32_t) STREAM_CONFIG_NOTIFY << 16)
         | ((uint32_t) protocol << 8);
  _nego_send_ump(p_midi, msg, 4);
}

static void _nego_send_device_identity(midi2d_interface_t* p_midi) {
  tud_midi2_device_identity_t id;
  tu_memclr(&id, sizeof(id));
  if (!tud_midi2_device_identity_cb(_itf_idx(p_midi), &id)) return;

  // Every field is a run of bytes, each carrying 7 bits, laid out in the same
  // order as the MIDI 1.0 Device Inquiry reply this message mirrors. A 1-byte
  // manufacturer ID occupies the first of the three bytes, the other two stay
  // zero, so the caller passes it as 0x7D0000 and not 0x00007D.
  uint32_t msg[4] = {0};
  msg[0] = ((uint32_t) MT_STREAM << 28)
         | ((uint32_t) STREAM_DEVICE_IDENTITY << 16);
  msg[1] = id.manufacturer & UINT32_C(0x7F7F7F);
  // Family and model are 14-bit numbers sent least significant byte first,
  // as in the Device Inquiry reply. Manufacturer above is a byte sequence
  // rather than a number, so it keeps its own order.
  msg[2] = ((uint32_t)  (id.family       & 0x7F) << 24)
         | ((uint32_t) ((id.family >> 7) & 0x7F) << 16)
         | ((uint32_t)  (id.model        & 0x7F) << 8)
         | ((uint32_t) ((id.model  >> 7) & 0x7F));
  msg[3] = ((uint32_t) ((id.sw_revision >> 24) & 0x7F) << 24)
         | ((uint32_t) ((id.sw_revision >> 16) & 0x7F) << 16)
         | ((uint32_t) ((id.sw_revision >>  8) & 0x7F) << 8)
         | ((uint32_t)  (id.sw_revision        & 0x7F));
  _nego_send_ump(p_midi, msg, 4);
}

static void _nego_send_fb_info(midi2d_interface_t* p_midi, uint8_t fb_idx) {
  // Derive direction and group span for this block from the GTB descriptor.
  uint16_t gtb_len = 0;
  const uint8_t* gtb = tud_midi2_gtb_desc_cb(_itf_idx(p_midi), &gtb_len);
  TU_ASSERT(_gtb_desc_valid(gtb, gtb_len),);
  uint8_t type = 0x00, first_group = 0, num_groups = (uint8_t) CFG_TUD_MIDI2_NUM_GROUPS;
  _gtb_blocks(gtb, gtb_len, fb_idx, &type, &first_group, &num_groups, NULL);

  uint32_t msg[4] = {0};
  msg[0] = ((uint32_t) MT_STREAM << 28)
         | ((uint32_t) STREAM_FB_INFO << 16)
         | (UINT32_C(1) << 15)
         | ((uint32_t) fb_idx << 8)
         | _fb_dir_byte(type);  // UI hint + bDirection from the GTB block type
  msg[1] = ((uint32_t) first_group << 24)
         | ((uint32_t) num_groups << 16)
         | ((uint32_t) (CFG_TUD_MIDI2_FB_CI_VERSION     & 0xFF) << 8)
         | ((uint32_t) (CFG_TUD_MIDI2_FB_SYSEX8_STREAMS & 0xFF));
  _nego_send_ump(p_midi, msg, 4);
}

static void _nego_clear_pending(midi2d_interface_t* p_midi) {
  p_midi->nego_pending_ep_filter = 0;
  p_midi->nego_pending_fb_filter = 0;
  p_midi->nego_pending_fb_num = 0;
  p_midi->nego_pending_fb_next = 0;
  p_midi->nego_pending_fb_restart = false;
  p_midi->nego_text_status = 0;
  p_midi->nego_text_offset = 0;
  p_midi->nego_text_index = 0;
}

static const char* _nego_text_cb(midi2d_interface_t* p_midi, uint16_t status, uint8_t index) {
  const uint8_t itf = _itf_idx(p_midi);
  switch (status) {
    case STREAM_EP_NAME:          return tud_midi2_ep_name_cb(itf);
    case STREAM_PROD_INSTANCE_ID: return tud_midi2_product_id_cb(itf);
    case STREAM_FB_NAME:          return tud_midi2_fb_name_cb(itf, index);
    default:                      return NULL;
  }
}

// Send or resume one text reply. While it is incomplete, its status and index
// identify the sole owner of nego_text_offset so another discovery request
// cannot resume a different string from the same offset.
static bool _nego_send_text(midi2d_interface_t* p_midi, uint16_t status, uint8_t index) {
  const char* text = _nego_text_cb(p_midi, status, index);
  const uint16_t len = text ? (uint16_t) strlen(text) : 0;

  p_midi->nego_text_status = status;
  p_midi->nego_text_index = index;
  p_midi->nego_text_offset = _nego_send_stream_text(p_midi, status, status == STREAM_FB_NAME,
                                                     index, text, p_midi->nego_text_offset);
  if (p_midi->nego_text_offset < len) return false;

  p_midi->nego_text_status = 0;
  p_midi->nego_text_offset = 0;
  p_midi->nego_text_index = 0;
  return true;
}

// Send pending discovery replies, one whole reply at a time and only when the
// TX FIFO can take it. A full-filter Endpoint Discovery asks for more bytes
// than the default FIFO holds; replies that do not fit stay pending and are
// retried from the TX complete path, paced by the transfer flow.
static void _nego_send_pending(midi2d_interface_t* p_midi) {
  tu_fifo_t* tx_ff = &p_midi->ep_stream.tx.ff;

  // An incomplete text sequence must finish before any newly arrived request
  // is serviced; otherwise its Continue/End packets could be attached to a
  // different Endpoint or Function Block string.
  if (p_midi->nego_text_status) {
    const uint16_t status = p_midi->nego_text_status;
    const uint8_t index = p_midi->nego_text_index;
    if (!_nego_send_text(p_midi, status, index)) return;

    if (status == STREAM_FB_NAME) {
      if (p_midi->nego_pending_fb_restart) {
        p_midi->nego_pending_fb_next = 0;
        p_midi->nego_pending_fb_restart = false;
      } else {
        p_midi->nego_pending_fb_next++;
      }
    } else {
      const uint8_t bit = (status == STREAM_EP_NAME) ? 0x04 : 0x08;
      p_midi->nego_pending_ep_filter &= (uint8_t) ~bit;
    }
  }

  while (p_midi->nego_pending_ep_filter) {
    const uint8_t bit = (uint8_t)(p_midi->nego_pending_ep_filter & (uint8_t)(-p_midi->nego_pending_ep_filter));
    uint16_t status = 0;
    switch (bit) {
      case 0x04: status = STREAM_EP_NAME; break;
      case 0x08: status = STREAM_PROD_INSTANCE_ID; break;
      default: break;
    }

    if (status != 0) {
      if (!_nego_send_text(p_midi, status, 0)) return;
    } else {
      if (tu_fifo_remaining(tx_ff) < 16) return;
      switch (bit) {
        case 0x01: _nego_send_endpoint_info(p_midi); break;
        case 0x02: _nego_send_device_identity(p_midi); break;
        case 0x10: _nego_send_config_notify(p_midi, p_midi->protocol); break;
        default: break;
      }
    }
    p_midi->nego_pending_ep_filter &= (uint8_t) ~bit;
  }

  const uint8_t fb_count = _gtb_block_count(p_midi);
  while (p_midi->nego_pending_fb_filter && p_midi->nego_pending_fb_next < fb_count) {
    const uint8_t f = p_midi->nego_pending_fb_next;
    if (p_midi->nego_pending_fb_num != 0xFF && p_midi->nego_pending_fb_num != f) {
      p_midi->nego_pending_fb_next++;
      continue;
    }
    if ((p_midi->nego_pending_fb_filter & 0x01) && p_midi->nego_text_offset == 0) {
      if (tu_fifo_remaining(tx_ff) < 16) return;
      _nego_send_fb_info(p_midi, f);
    }
    if (p_midi->nego_pending_fb_filter & 0x02) {
      if (!_nego_send_text(p_midi, STREAM_FB_NAME, f)) return;
    }
    p_midi->nego_pending_fb_next++;
  }
  if (p_midi->nego_pending_fb_next >= fb_count) p_midi->nego_pending_fb_filter = 0;
}

static void _nego_handle_stream_msg(midi2d_interface_t* p_midi, const uint32_t* words) {
  // Let the application override this message before the built-in responder.
  switch (tud_midi2_stream_msg_cb(_itf_idx(p_midi), words)) {
    case MIDI2_STREAM_HANDLED:
      return;
    case MIDI2_STREAM_NEGOTIATED_MIDI1:
      p_midi->protocol = MIDI_PROTOCOL_MIDI1;
      p_midi->negotiated = true;
      return;
    case MIDI2_STREAM_NEGOTIATED_MIDI2:
      p_midi->protocol = MIDI_PROTOCOL_MIDI2;
      p_midi->negotiated = true;
      return;
    case MIDI2_STREAM_PASS:
    default:
      break;
  }

  uint16_t status = (words[0] >> 16) & 0x3FF;

  switch (status) {
    case STREAM_ENDPOINT_DISCOVERY:
      // Filter bitmap: each bit set asks for one individual reply.
      p_midi->nego_pending_ep_filter |= (uint8_t)(words[1] & 0x1F);
      _nego_send_pending(p_midi);
      break;

    case STREAM_CONFIG_REQUEST: {
      uint8_t req_proto = (words[0] >> 8) & 0xFF;
      if (req_proto == MIDI_PROTOCOL_MIDI1 || req_proto == MIDI_PROTOCOL_MIDI2) {
        p_midi->protocol = req_proto;
      }
      // the Endpoint Discovery bit for this reply: kept pending while the TX FIFO is full
      p_midi->nego_pending_ep_filter |= 0x10;
      _nego_send_pending(p_midi);
      p_midi->negotiated = true;
      break;
    }

    case STREAM_FB_DISCOVERY: {
      const uint8_t req_num = (uint8_t)((words[0] >> 8) & 0xFF);
      const uint8_t req_filter = (uint8_t)(words[0] & 0x03);
      // Merge with a pending request: repeating a Function Block Info is allowed
      // at any time, losing a requested one is not.
      if (req_filter && p_midi->nego_pending_fb_filter) {
        if (p_midi->nego_pending_fb_num != req_num) p_midi->nego_pending_fb_num = 0xFF;
        if (p_midi->nego_text_status == STREAM_FB_NAME) {
          p_midi->nego_pending_fb_restart = true;
        } else {
          p_midi->nego_pending_fb_next = 0;
        }
      } else if (!p_midi->nego_pending_fb_filter) {
        p_midi->nego_pending_fb_num = req_num;
        p_midi->nego_pending_fb_next = 0;
      }
      p_midi->nego_pending_fb_filter |= req_filter;  // bit 0: FB Info, bit 1: FB Name
      _nego_send_pending(p_midi);
      break;
    }

    default:
      break;
  }
}

static void _nego_process_rx(midi2d_interface_t* p_midi) {
  tu_edpt_stream_t* ep_rx = &p_midi->ep_stream.rx;
  uint8_t word_bytes[4];

  while (tu_fifo_peek_n(&ep_rx->ff, word_bytes, 4) == 4) {
    // UMP words travel LSB-first on the wire and in LE memory, so MT is in
    // the high nibble of byte 3, not byte 0.
    uint8_t mt = (word_bytes[3] >> 4) & 0x0F;
    uint8_t pkt_words = midi2_ump_word_count(mt);
    uint32_t pkt_bytes = (uint32_t)pkt_words * 4;

    if (mt != MT_STREAM) break;
    if (tu_edpt_stream_read_available(ep_rx) < pkt_bytes) break;

    uint32_t buf[4] = {0};
    tu_edpt_stream_read(ep_rx, buf, pkt_bytes);
    _nego_handle_stream_msg(p_midi, buf);
  }
}

//--------------------------------------------------------------------+
// READ API
//--------------------------------------------------------------------+
bool tud_midi2_n_mounted(uint8_t itf) {
  TU_VERIFY(itf < CFG_TUD_MIDI2, false);
  midi2d_interface_t* p_midi = &_midi2d_itf[itf];
  return _tx_opened(p_midi) &&
         tu_edpt_stream_is_opened(&p_midi->ep_stream.rx);
}

uint32_t tud_midi2_n_available(uint8_t itf) {
  TU_VERIFY(itf < CFG_TUD_MIDI2, 0);
  midi2d_interface_t* p_midi = &_midi2d_itf[itf];
  return tu_edpt_stream_read_available(&p_midi->ep_stream.rx) / 4;
}

uint32_t tud_midi2_n_ump_read(uint8_t itf, uint32_t* words, uint32_t max_words) {
  TU_VERIFY(itf < CFG_TUD_MIDI2 && words != NULL && max_words > 0, 0);
  midi2d_interface_t* p_midi = &_midi2d_itf[itf];

  // UMP API is only valid on Alt Setting 1 (USB-MIDI 2.0).
  // Alt 0 carries USB-MIDI 1.0 32-bit Event Packets, not UMP words.
  if (p_midi->alt_setting != 1) { return 0; }

  tu_edpt_stream_t* ep_rx = &p_midi->ep_stream.rx;

  uint32_t total_read = 0;
  while (total_read < max_words) {
    uint8_t word_bytes[4];
    if (tu_fifo_peek_n(&ep_rx->ff, word_bytes, 4) < 4) break;

    // UMP words travel LSB-first; MT is the high nibble of byte 3, not byte 0.
    uint8_t mt = (word_bytes[3] >> 4) & 0x0F;
    uint8_t pkt_words = midi2_ump_word_count(mt);

    if (total_read + pkt_words > max_words) break;
    if (tu_edpt_stream_read_available(ep_rx) < (uint32_t)pkt_words * 4) break;

    tu_edpt_stream_read(ep_rx, &words[total_read], pkt_words * 4);
    total_read += pkt_words;
  }

  return total_read;
}

uint32_t tud_midi2_n_packet_read(uint8_t itf, uint8_t packets[], uint32_t max_packets) {
  TU_VERIFY(itf < CFG_TUD_MIDI2 && packets != NULL && max_packets > 0, 0);
  midi2d_interface_t* p_midi = &_midi2d_itf[itf];
  return tu_edpt_stream_read(&p_midi->ep_stream.rx, packets, max_packets * 4u) >> 2u;
}

//--------------------------------------------------------------------+
// WRITE API
//--------------------------------------------------------------------+
uint32_t tud_midi2_n_ump_write(uint8_t itf, const uint32_t* words, uint32_t count) {
  TU_VERIFY(itf < CFG_TUD_MIDI2 && words != NULL && count > 0, 0);
  midi2d_interface_t* p_midi = &_midi2d_itf[itf];

  // UMP API is only valid on Alt Setting 1 (USB-MIDI 2.0).
  // Alt 0 carries USB-MIDI 1.0 32-bit Event Packets, not UMP words.
  if (p_midi->alt_setting != 1) { return 0; }
  TU_VERIFY(_tx_opened(p_midi), 0);

  return _tx_ump_write(p_midi, words, count);
}

uint32_t tud_midi2_n_packet_write(uint8_t itf, const uint8_t packets[], uint32_t count) {
  TU_VERIFY(itf < CFG_TUD_MIDI2 && packets != NULL && count > 0, 0);
  midi2d_interface_t* p_midi = &_midi2d_itf[itf];
  midi2d_tx_t* tx = &p_midi->ep_stream.tx;

  // Packet API is for Alt Setting 0 (USB-MIDI 1.0) event packets.
  TU_VERIFY(p_midi->alt_setting == 0, 0);
  TU_VERIFY(_tx_opened(p_midi), 0);

  uint32_t written = 0;
  while (written < count) {
    if (tu_fifo_remaining(&tx->ff) < 4) break;

    if (tu_fifo_write_n(&tx->ff, packets + written * 4u, 4) != 4) break;
    written++;
  }

  (void) _tx_start_xfer(p_midi);

  return written;
}

//--------------------------------------------------------------------+
// STATE GETTERS
//--------------------------------------------------------------------+
uint8_t tud_midi2_n_alt_setting(uint8_t itf) {
  TU_VERIFY(itf < CFG_TUD_MIDI2, 0);
  return _midi2d_itf[itf].alt_setting;
}

bool tud_midi2_n_negotiated(uint8_t itf) {
  TU_VERIFY(itf < CFG_TUD_MIDI2, false);
  return _midi2d_itf[itf].negotiated;
}

uint8_t tud_midi2_n_protocol(uint8_t itf) {
  TU_VERIFY(itf < CFG_TUD_MIDI2, 0);
  return _midi2d_itf[itf].protocol;
}

//--------------------------------------------------------------------+
// USBD Driver API
//--------------------------------------------------------------------+
void midi2d_init(void) {
  tu_memclr(_midi2d_itf, sizeof(_midi2d_itf));
  for (uint8_t i = 0; i < CFG_TUD_MIDI2; i++) {
    midi2d_interface_t* p_midi = &_midi2d_itf[i];
    p_midi->protocol = MIDI_PROTOCOL_MIDI2;

  #if CFG_TUD_EDPT_DEDICATED_HWFIFO
    uint8_t *epout_buf = NULL;
    uint8_t *epin_buf  = NULL;
  #else
    uint8_t *epout_buf = _midi2d_epbuf[i].epout;
    uint8_t *epin_buf  = _midi2d_epbuf[i].epin;
  #endif

    tu_edpt_stream_init(&p_midi->ep_stream.rx, false, false, false,
                        p_midi->ep_stream.rx_ff_buf, CFG_TUD_MIDI2_RX_BUFSIZE, epout_buf);

    midi2d_tx_t* tx = &p_midi->ep_stream.tx;
    (void) tu_fifo_config(&tx->ff, p_midi->ep_stream.tx_ff_buf, CFG_TUD_MIDI2_TX_BUFSIZE, false);
#if CFG_TUD_EDPT_DEDICATED_HWFIFO == 0
    tx->ep_buf = epin_buf;
#else
    (void) epin_buf;
#endif
  }
}

bool midi2d_deinit(void) {
  for (uint8_t i = 0; i < CFG_TUD_MIDI2; i++) {
    midi2d_interface_t* p_midi = &_midi2d_itf[i];
    tu_edpt_stream_deinit(&p_midi->ep_stream.rx);
  }
  return true;
}

void midi2d_reset(uint8_t rhport) {
  (void) rhport;
  for (uint8_t i = 0; i < CFG_TUD_MIDI2; i++) {
    midi2d_interface_t* p_midi = &_midi2d_itf[i];
    tu_memclr(p_midi, ITF_MEM_RESET_SIZE);

    tu_edpt_stream_clear(&p_midi->ep_stream.rx);
    tu_edpt_stream_close(&p_midi->ep_stream.rx);

    tu_fifo_clear(&p_midi->ep_stream.tx.ff);
    p_midi->ep_stream.tx.ep_addr = 0;
  }
}

TU_ATTR_ALWAYS_INLINE static inline uint8_t find_midi2_itf(uint8_t ep_addr) {
  for (uint8_t idx = 0; idx < CFG_TUD_MIDI2; idx++) {
    const midi2d_interface_t* p_midi = &_midi2d_itf[idx];
    if (ep_addr == p_midi->ep_stream.rx.ep_addr || ep_addr == p_midi->ep_stream.tx.ep_addr) {
      return idx;
    }
  }
  return TUSB_INDEX_INVALID_8;
}

static uint8_t find_midi2_itf_by_num(uint8_t itf_num) {
  for (uint8_t idx = 0; idx < CFG_TUD_MIDI2; idx++) {
    if (_midi2d_itf[idx].itf_num == itf_num) return idx;
  }
  return TUSB_INDEX_INVALID_8;
}

uint16_t midi2d_open(uint8_t rhport, const tusb_desc_interface_t* desc_itf, uint16_t max_len) {
  const uint8_t* p_desc   = (const uint8_t*) desc_itf;
  const uint8_t* desc_end = p_desc + max_len;

  // 1st Interface: Audio Control v1 (optional)
  if (TUSB_CLASS_AUDIO               == desc_itf->bInterfaceClass    &&
      AUDIO_SUBCLASS_CONTROL         == desc_itf->bInterfaceSubClass &&
      AUDIO_FUNC_PROTOCOL_CODE_UNDEF == desc_itf->bInterfaceProtocol) {
    p_desc = tu_desc_next(desc_itf);
    while (tu_desc_in_bounds(p_desc, desc_end) && TUSB_DESC_CS_INTERFACE == tu_desc_type(p_desc)) {
      p_desc = tu_desc_next(p_desc);
    }
  }

  // 2nd Interface: MIDI Streaming
  TU_VERIFY(tu_desc_len_valid(p_desc, desc_end, sizeof(tusb_desc_interface_t)) &&
              TUSB_DESC_INTERFACE == tu_desc_type(p_desc),
            0);
  const tusb_desc_interface_t* desc_midi = (const tusb_desc_interface_t*) p_desc;

  TU_VERIFY(TUSB_CLASS_AUDIO              == desc_midi->bInterfaceClass &&
            AUDIO_SUBCLASS_MIDI_STREAMING == desc_midi->bInterfaceSubClass &&
            AUDIO_FUNC_PROTOCOL_CODE_UNDEF == desc_midi->bInterfaceProtocol,
            0);

  uint8_t idx = find_midi2_itf(0);
  TU_ASSERT(idx < CFG_TUD_MIDI2, 0);
  midi2d_interface_t* p_midi = &_midi2d_itf[idx];

  p_midi->rhport      = rhport;
  p_midi->itf_num     = desc_midi->bInterfaceNumber;
  p_midi->alt_setting = 0;
  p_midi->protocol    = _gtb_protocol(p_midi);
  p_midi->negotiated  = false;

  p_desc = tu_desc_next(p_desc);

  // Skip class-specific descriptors
  while (tu_desc_in_bounds(p_desc, desc_end) && TUSB_DESC_CS_INTERFACE == tu_desc_type(p_desc)) {
    p_desc = tu_desc_next(p_desc);
  }

  // Find and open endpoint descriptors
  uint8_t found_ep = 0;
  while ((found_ep < desc_midi->bNumEndpoints) && tu_desc_in_bounds(p_desc, desc_end)) {
    if (TUSB_DESC_ENDPOINT == tu_desc_type(p_desc)) {
      TU_ASSERT(tu_desc_len(p_desc) >= sizeof(tusb_desc_endpoint_t), 0);
      const tusb_desc_endpoint_t* desc_ep = (const tusb_desc_endpoint_t*) p_desc;
      const uint16_t mps = tu_edpt_packet_size(desc_ep);
      // the rx stream and the TX ZLP check mask with mps - 1, but an Interrupt endpoint size need not be a power of 2
      TU_ASSERT(TUD_VALIDATE_BASIC(tu_is_power_of_two(mps)), 0);
      TU_ASSERT(usbd_edpt_open(rhport, desc_ep), 0);
      const uint8_t ep_addr = desc_ep->bEndpointAddress;

      if (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
#if CFG_TUD_EDPT_DEDICATED_HWFIFO == 0
        // _tx_start_xfer copies up to mps bytes into ep_buf, CFG_TUD_MIDI2_TX_EPSIZE
        TU_ASSERT(TUD_VALIDATE_BASIC(mps <= CFG_TUD_MIDI2_TX_EPSIZE), 0);
#endif
        p_midi->ep_stream.tx.ep_addr = ep_addr;
        p_midi->ep_stream.tx.mps = mps;
        tu_fifo_clear(&p_midi->ep_stream.tx.ff);
      } else {
        // The rx stream arms one packet into its buffer, CFG_TUD_MIDI2_RX_EPSIZE, which must hold it (512 bytes for
        // bulk at high speed): else a full packet writes past it. Failing here fails the open, so SET_CONFIGURATION
        // stalls. A dedicated hw FIFO has no RAM buffer
        TU_ASSERT(TUD_VALIDATE_BASIC(p_midi->ep_stream.rx.ep_buf == NULL ||
                                     tu_edpt_rx_buf_fits(desc_ep, CFG_TUD_MIDI2_RX_EPSIZE, false)),
                  0);
        tu_edpt_stream_open(&p_midi->ep_stream.rx, rhport, desc_ep, mps);
        tu_edpt_stream_clear(&p_midi->ep_stream.rx);
        TU_ASSERT(tu_edpt_stream_read_xfer(&p_midi->ep_stream.rx) > 0, 0);
      }

      found_ep++;
    }

    p_desc = tu_desc_next(p_desc);
  }

  // Skip remaining descriptors (alt setting 1, CS endpoints, GTB)
  // Stop at any interface descriptor that is not our MIDI Streaming alt setting
  while (tu_desc_in_bounds(p_desc, desc_end)) {
    uint8_t dtype = tu_desc_type(p_desc);

    if (dtype == TUSB_DESC_INTERFACE) {
      const tusb_desc_interface_t* next_itf = (const tusb_desc_interface_t*) p_desc;
      // Continue only if this is an alternate setting of our own interface
      if (next_itf->bInterfaceNumber != desc_midi->bInterfaceNumber) break;
    } else if (dtype != TUSB_DESC_CS_INTERFACE && dtype != TUSB_DESC_CS_ENDPOINT &&
               dtype != TUSB_DESC_ENDPOINT && dtype != TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION) {
      break;
    }

    p_desc = tu_desc_next(p_desc);
  }

  return (uint16_t)(p_desc - (const uint8_t*) desc_itf);
}

bool midi2d_control_xfer_cb(uint8_t rhport, uint8_t stage, const tusb_control_request_t* request) {
  TU_LOG2("MIDI2 ctrl: stage=%u bRequest=0x%02X wValue=0x%04X wIndex=0x%04X wLength=%u\r\n",
          stage, request->bRequest, request->wValue, request->wIndex, request->wLength);

  if (stage != CONTROL_STAGE_SETUP) return true;

  switch (request->bRequest) {
    case TUSB_REQ_SET_INTERFACE: {
      uint8_t itf_num = tu_u16_low(request->wIndex);
      uint8_t alt     = tu_u16_low(request->wValue);

      // Only Alt Setting 0 (MIDI 1.0) and 1 (UMP) are valid
      if (alt > 1) return false;

      uint8_t idx = find_midi2_itf_by_num(itf_num);
      if (idx >= CFG_TUD_MIDI2) return false;

      midi2d_interface_t* p_midi = &_midi2d_itf[idx];
      p_midi->alt_setting = alt;

      // USB 2.0 9.1.1.5: a setting change resets the data toggle of every endpoint of the
      // interface. Both settings share one OUT and one IN endpoint, so abort them: this retires
      // a transfer armed in the old setting (e.g. a MIDI 1.0 event packet the host would parse
      // as UMP). A DCD's dcd_edpt_abort_xfer() keeps the data toggle, so clear the (not
      // stalled) endpoint to reset it. Abort before clearing the FIFOs, which a dedicated
      // hardware FIFO transfer reads and writes while armed.
      if (tu_edpt_stream_is_opened(&p_midi->ep_stream.rx)) {
        usbd_edpt_abort(rhport, p_midi->ep_stream.rx.ep_addr);
        usbd_edpt_clear_stall(rhport, p_midi->ep_stream.rx.ep_addr);
      }
      if (_tx_opened(p_midi)) {
        usbd_edpt_abort(rhport, p_midi->ep_stream.tx.ep_addr);
        usbd_edpt_clear_stall(rhport, p_midi->ep_stream.tx.ep_addr);
      }

      tu_edpt_stream_clear(&p_midi->ep_stream.rx);
      tu_fifo_clear(&p_midi->ep_stream.tx.ff);
      _nego_clear_pending(p_midi);

      if (alt == 1) {
        p_midi->negotiated = false;
        p_midi->protocol   = _gtb_protocol(p_midi);
      }

      // Re-arm RX endpoint for receiving data after alt setting change
      tu_edpt_stream_read_xfer(&p_midi->ep_stream.rx);

      tud_midi2_set_itf_cb(idx, alt);
      tud_control_status(rhport, request);
      return true;
    }

    case TUSB_REQ_GET_INTERFACE: {
      // USB 2.0 9.4.4: report the selected setting, which USB-MIDI 2.0 3.1.1 uses as the
      // protocol selector. Left to the core, it would answer 0.
      if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_STANDARD) return false;
      // an OUT one would take host data into alt_setting: the core stalls it
      if (request->bmRequestType_bit.direction != TUSB_DIR_IN) return false;

      uint8_t idx = find_midi2_itf_by_num(tu_u16_low(request->wIndex));
      if (idx >= CFG_TUD_MIDI2) return false;

      return tud_control_xfer(rhport, request, &_midi2d_itf[idx].alt_setting, 1);
    }

    case TUSB_REQ_GET_DESCRIPTOR: {
      // USB-MIDI 2.0 Section 6: GTB descriptor retrieval
      //   bmRequestType = 0x81 (Device-to-Host, Standard, Interface)
      //   wValue  = CS_GR_TRM_BLOCK (0x26) in high byte, alt setting in low byte
      //   wIndex  = interface number
      if (request->bmRequestType_bit.direction != TUSB_DIR_IN) return false;
      if (request->bmRequestType_bit.type      != TUSB_REQ_TYPE_STANDARD) return false;
      if (request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE) return false;
      if (tu_u16_high(request->wValue)         != MIDI2_CS_GRP_TRM_BLOCK) return false;

      uint8_t itf_num = tu_u16_low(request->wIndex);
      uint8_t idx     = find_midi2_itf_by_num(itf_num);
      if (idx >= CFG_TUD_MIDI2) return false;

      // Only Alt Setting 1 exposes Group Terminal Block descriptors.
      if (tu_u16_low(request->wValue) != 0x01) return false;

      if (tud_midi2_get_req_itf_cb(rhport, request)) return true;

      uint16_t gtb_len = 0;
      const uint8_t* gtb = tud_midi2_gtb_desc_cb(idx, &gtb_len);
      TU_ASSERT(_gtb_desc_valid(gtb, gtb_len), false);

      uint16_t len = request->wLength;
      if (len > gtb_len) {
        len = gtb_len;
      }
      tud_control_xfer(rhport, request, (void*)(uintptr_t) gtb, len);
      return true;
    }

    default:
      return false;
  }
}

bool midi2d_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  (void) rhport;

  uint8_t idx = find_midi2_itf(ep_addr);
  TU_ASSERT(idx < CFG_TUD_MIDI2);
  midi2d_interface_t* p_midi = &_midi2d_itf[idx];

  tu_edpt_stream_t* ep_rx = &p_midi->ep_stream.rx;
  midi2d_tx_t* ep_tx = &p_midi->ep_stream.tx;

  if (ep_addr == ep_rx->ep_addr) {
    if (result == XFER_RESULT_SUCCESS) {
      tu_edpt_stream_read_xfer_complete(ep_rx, xferred_bytes);
      if (p_midi->alt_setting == 1) {
        _nego_process_rx(p_midi);
      }
      tud_midi2_rx_cb(idx);
    } else {
      tu_edpt_stream_read_xfer_complete(ep_rx, 0); // release ep_buf for the re-arm below
    }
    tu_edpt_stream_read_xfer(ep_rx);
  } else if (ep_addr == ep_tx->ep_addr && result == XFER_RESULT_SUCCESS) {
    // Completed transfer freed FIFO room: flush discovery replies still pending.
    if (p_midi->alt_setting == 1) {
      _nego_send_pending(p_midi);
    }
    uint16_t queued = _tx_start_xfer(p_midi);
    // Send ZLP if no more data is queued but the last transfer was exactly mps
    if (queued == 0 && tu_fifo_count(&ep_tx->ff) == 0 && xferred_bytes > 0 &&
        (0 == (xferred_bytes & (ep_tx->mps - 1)))) {
      if (usbd_edpt_claim(rhport, ep_tx->ep_addr)) {
          usbd_edpt_xfer(rhport, ep_tx->ep_addr, NULL, 0, false);
      }
    }
  } else {
    return false;
  }

  return true;
}

#endif
