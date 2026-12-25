/*
 * SPDX-FileCopyrightText: Copyright (c) 2023 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUH_ENABLED && defined(CFG_TUH_MAX3421) && CFG_TUH_MAX3421

#include "host/hcd.h"
#include "host/usbh.h"

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+

// Command format is
// Reg [7:3] | 0 [2] | Dir [1] | Ack [0]

enum {
  CMDBYTE_WRITE = 0x02,
};

enum {
  RCVVFIFO_ADDR = 1u  << 3, // 0x08
  SNDFIFO_ADDR  = 2u  << 3, // 0x10
  SUDFIFO_ADDR  = 4u  << 3, // 0x20
  RCVBC_ADDR    = 6u  << 3, // 0x30
  SNDBC_ADDR    = 7u  << 3, // 0x38
  USBIRQ_ADDR   = 13u << 3, // 0x68
  USBIEN_ADDR   = 14u << 3, // 0x70
  USBCTL_ADDR   = 15u << 3, // 0x78
  CPUCTL_ADDR   = 16u << 3, // 0x80
  PINCTL_ADDR   = 17u << 3, // 0x88
  REVISION_ADDR = 18u << 3, // 0x90
  // 19 is not used
  IOPINS1_ADDR  = 20u << 3, // 0xA0
  IOPINS2_ADDR  = 21u << 3, // 0xA8
  GPINIRQ_ADDR  = 22u << 3, // 0xB0
  GPINIEN_ADDR  = 23u << 3, // 0xB8
  GPINPOL_ADDR  = 24u << 3, // 0xC0
  HIRQ_ADDR     = 25u << 3, // 0xC8
  HIEN_ADDR     = 26u << 3, // 0xD0
  MODE_ADDR     = 27u << 3, // 0xD8
  PERADDR_ADDR  = 28u << 3, // 0xE0
  HCTL_ADDR     = 29u << 3, // 0xE8
  HXFR_ADDR     = 30u << 3, // 0xF0
  HRSL_ADDR     = 31u << 3, // 0xF8
};

enum {
  USBIRQ_OSCOK_IRQ  = 1u << 0,
  USBIRQ_NOVBUS_IRQ = 1u << 5,
  USBIRQ_VBUS_IRQ   = 1u << 6,
};

enum {
  USBCTL_PWRDOWN = 1u << 4,
  USBCTL_CHIPRES = 1u << 5,
};

enum {
  REVISION_V3 = 0x13, // v1 is 0x01, v2 is 0x12
};

enum {
  TIME_OSCOK_TIMEOUT_MS   = 10u, // datasheet: OSCOKIRQ after 3 ms typ, crystal dependent, no max given
};

enum {
  CPUCTL_IE        = 1u << 0,
  CPUCTL_PULSEWID0 = 1u << 6,
  CPUCTL_PULSEWID1 = 1u << 7,
};

enum {
  PINCTL_GPXA     = 1u << 0,
  PINCTL_GPXB     = 1u << 1,
  PINCTL_POSINT   = 1u << 2,
  PINCTL_INTLEVEL = 1u << 3,
  PINCTL_FDUPSPI  = 1u << 4,
};

enum {
  HIRQ_BUSEVENT_IRQ = 1u << 0,
  HIRQ_RWU_IRQ      = 1u << 1,
  HIRQ_RCVDAV_IRQ   = 1u << 2,
  HIRQ_SNDBAV_IRQ   = 1u << 3,
  HIRQ_SUSDN_IRQ    = 1u << 4,
  HIRQ_CONDET_IRQ   = 1u << 5,
  HIRQ_FRAME_IRQ    = 1u << 6,
  HIRQ_HXFRDN_IRQ   = 1u << 7,
};

enum {
  MODE_HOST      = 1u << 0,
  MODE_LOWSPEED  = 1u << 1,
  MODE_HUBPRE    = 1u << 2,
  MODE_SOFKAENAB = 1u << 3,
  MODE_SEPIRQ    = 1u << 4,
  MODE_DELAYISO  = 1u << 5,
  MODE_DMPULLDN  = 1u << 6,
  MODE_DPPULLDN  = 1u << 7,
};

enum {
  HCTL_BUSRST    = 1u << 0,
  HCTL_FRMRST    = 1u << 1,
  HCTL_SAMPLEBUS = 1u << 2,
  HCTL_SIGRSM    = 1u << 3,
  HCTL_RCVTOG0   = 1u << 4,
  HCTL_RCVTOG1   = 1u << 5,
  HCTL_SNDTOG0   = 1u << 6,
  HCTL_SNDTOG1   = 1u << 7,
};

enum {
  HXFR_EPNUM_MASK = 0x0f,
  HXFR_SETUP      = 1u << 4,
  HXFR_OUT_NIN    = 1u << 5,
  HXFR_ISO        = 1u << 6,
  HXFR_HS         = 1u << 7,
};

enum {
  HRSL_RESULT_MASK = 0x0f,
  HRSL_RCVTOGRD    = 1u << 4,
  HRSL_SNDTOGRD    = 1u << 5,
  HRSL_KSTATUS     = 1u << 6,
  HRSL_JSTATUS     = 1u << 7,
};

enum {
  HRSL_SUCCESS = 0,
  HRSL_BUSY,
  HRSL_BAD_REQ,
  HRSL_UNDEF,
  HRSL_NAK,
  HRSL_STALL,
  HRSL_TOG_ERR,
  HRSL_WRONG_PID,
  HRSL_BAD_BYTECOUNT,
  HRSL_PID_ERR,
  HRSL_PKT_ERR,
  HRSL_CRC_ERR,
  HRSL_K_ERR,
  HRSL_J_ERR,
  HRSL_TIMEOUT,
  HRSL_BABBLE,
};

enum {
  DEFAULT_HIEN = HIRQ_CONDET_IRQ | HIRQ_FRAME_IRQ | HIRQ_HXFRDN_IRQ | HIRQ_RCVDAV_IRQ
};

enum {
  MAX_NAK_DEFAULT = 1 // Number of NAK per endpoint per usb frame to save CPU/SPI bus usage
};

enum {
  EP_STATE_IDLE        = 0,
  EP_STATE_COMPLETE    = 1,
  EP_STATE_ATTEMPT_1   = 3, // Number of attempts to transfer in a frame. Incremented after each NAK
  EP_STATE_ATTEMPT_MAX = 15
};

enum {
  XACT_ERROR_MAX = 3 // consecutive bus errors of a transaction that fail its transfer (USB 2.0 10.2.6)
};

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+

typedef struct TU_ATTR_PACKED {
  uint8_t ep_num   : 4;
  uint8_t is_setup : 1;
  uint8_t is_out   : 1;
  uint8_t is_iso   : 1;
} hxfr_bm_t;

TU_VERIFY_STATIC(sizeof(hxfr_bm_t) == 1, "size is not correct");

typedef struct {
  uint8_t daddr;

  union {
    hxfr_bm_t hxfr_bm;
    uint8_t hxfr;
  };

  struct TU_ATTR_PACKED {
    uint8_t state        : 4;
    uint8_t data_toggle  : 1;
    uint16_t packet_size : 11;
  };

  uint16_t total_len;
  uint16_t xferred_len;
  uint8_t* buf;
} max3421_ep_t;

TU_VERIFY_STATIC(sizeof(max3421_ep_t) == 8 + sizeof(uint8_t*), "size is not correct"); // 12 on 32-bit targets

typedef struct {
  volatile uint16_t frame_count;
  uint8_t revision;

  // cached register
  uint8_t sndbc;
  uint8_t hirq;
  uint8_t hien;
  uint8_t mode;
  uint8_t peraddr;
  union {
    hxfr_bm_t hxfr_bm;
    uint8_t hxfr;
  };

  // owner of data in SNDFIFO, for retrying NAKed without re-writing to FIFO
  struct {
    uint8_t daddr;
    uint8_t hxfr;
  }sndfifo_owner;
  bool sndfifo_loaded; // SNDFIFO holds a packet not ACKed yet, whether or not it still has an owner

  bool xact_busy; // transaction in flight or handler owns starting the next one
  bool inited;    // from the end of a successful hcd_init() to hcd_deinit()
  bool hxfrdn_pending; // HXFR written, its HXFRDN not acknowledged yet
  max3421_ep_t* xact_ep; // endpoint of the last transaction started, NULL once its slot is freed
  bool xact_aborted; // the transaction in flight was aborted: drop its result, its endpoint may hold a new transfer
  uint8_t xact_error_count; // consecutive bus errors of the transaction in flight

  max3421_ep_t ep[CFG_TUH_MAX3421_ENDPOINT_TOTAL]; // [0] is reserved for addr0
} max3421_data_t;

static max3421_data_t _hcd_data;

#if OSAL_MUTEX_REQUIRED
// Outside _hcd_data, which hcd_init() clears, created once and never deleted: hcd_deinit() cannot keep a task-context
// handler from taking _handler_mutex afterwards, only make it return, and the application may call the register API
// across a failed init or a deinit
static OSAL_MUTEX_DEF(_handler_mutexdef);
static osal_mutex_t _handler_mutex;
static OSAL_MUTEX_DEF(_spi_mutexdef);
static osal_mutex_t _spi_mutex;
#endif

// max NAK before giving up in a frame. 0 means infinite NAKs
static tuh_configure_max3421_t _tuh_cfg = {
    .max_nak = MAX_NAK_DEFAULT,
    .cpuctl = 0, // default: INT pulse width = 10.6 us
    .pinctl = 0, // default: negative edge interrupt
};

//--------------------------------------------------------------------+
// SPI Commands and Helper
//--------------------------------------------------------------------+

#define reg_read  tuh_max3421_reg_read
#define reg_write tuh_max3421_reg_write

static void max3421_spi_lock(uint8_t rhport, bool in_isr) {
  // disable interrupt and mutex lock (for pre-emptive RTOS) if not in_isr
  if (!in_isr) {
    (void) osal_mutex_lock(_spi_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
    tuh_max3421_int_api(rhport, false);
  }

  // assert CS
  tuh_max3421_spi_cs_api(rhport, true);
}

static void max3421_spi_unlock(uint8_t rhport, bool in_isr) {
  // de-assert CS
  tuh_max3421_spi_cs_api(rhport, false);

  // mutex unlock and re-enable interrupt
  if (!in_isr) {
    tuh_max3421_int_api(rhport, true);
    (void) osal_mutex_unlock(_spi_mutex);
  }
}

// Serializes a task-context interrupt handler (e.g. ESP32), which masking INT cannot stop once it runs, with task
// work. ISR calls skip it: task-side code masks INT instead. With max_nak = 0, NAK retries can hold it indefinitely.
static void handler_lock(bool in_isr) {
  if (!in_isr) {
    (void) osal_mutex_lock(_handler_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
  }
}

static void handler_unlock(bool in_isr) {
  if (!in_isr) {
    (void) osal_mutex_unlock(_handler_mutex);
  }
}

// Keep the interrupt handler, task or ISR, off driver state. INT is masked under spi_mutex like an SPI frame, so
// unmasking it cannot land inside another task's frame. Masking is core-local: see tuh_max3421_int_api().
// usbh makes no endpoint call after hcd_deinit().
static void max3421_driver_lock(uint8_t rhport) {
  handler_lock(false);
  (void) osal_mutex_lock(_spi_mutex, OSAL_TIMEOUT_WAIT_FOREVER);
  tuh_max3421_int_api(rhport, false);
}

static void max3421_driver_unlock(uint8_t rhport) {
  tuh_max3421_int_api(rhport, true);
  (void) osal_mutex_unlock(_spi_mutex);
  handler_unlock(false);
}

uint8_t tuh_max3421_reg_read(uint8_t rhport, uint8_t reg, bool in_isr) {
  uint8_t tx_buf[2] = {reg, 0};
  uint8_t rx_buf[2] = {0, 0};

  max3421_spi_lock(rhport, in_isr);
  bool ret = tuh_max3421_spi_xfer_api(rhport, tx_buf, rx_buf, 2);
  max3421_spi_unlock(rhport, in_isr);

  _hcd_data.hirq = rx_buf[0];
  return ret ? rx_buf[1] : 0;
}

bool tuh_max3421_reg_write(uint8_t rhport, uint8_t reg, uint8_t data, bool in_isr) {
  uint8_t tx_buf[2] = {reg | CMDBYTE_WRITE, data};
  uint8_t rx_buf[2] = {0, 0};

  max3421_spi_lock(rhport, in_isr);
  bool ret = tuh_max3421_spi_xfer_api(rhport, tx_buf, rx_buf, 2);
  max3421_spi_unlock(rhport, in_isr);

  // HIRQ register since we are in full-duplex mode
  _hcd_data.hirq = rx_buf[0];

  return ret;
}

// Wait out the partial tick the ms clock is in, so a coarse RTOS tick (10 ms on ESP-IDF's default 100 Hz) cannot cut
// short a wait measured from the returned value
static uint32_t ms_next_tick(void) {
  const uint32_t prev_ms = tusb_time_millis_api();
  uint32_t now_ms;
  while ((now_ms = tusb_time_millis_api()) == prev_ms) {}
  return now_ms;
}

//--------------------------------------------------------------------
// Register helper
//--------------------------------------------------------------------
TU_ATTR_ALWAYS_INLINE static inline void hirq_write(uint8_t rhport, uint8_t data, bool in_isr) {
  reg_write(rhport, HIRQ_ADDR, data, in_isr);
  // HIRQ write 1 is clear
  _hcd_data.hirq &= (uint8_t) ~data;
}

TU_ATTR_ALWAYS_INLINE static inline void hien_write(uint8_t rhport, uint8_t data, bool in_isr) {
  _hcd_data.hien = data;
  reg_write(rhport, HIEN_ADDR, data, in_isr);
}

TU_ATTR_ALWAYS_INLINE static inline void mode_write(uint8_t rhport, uint8_t data, bool in_isr) {
  _hcd_data.mode = data;
  reg_write(rhport, MODE_ADDR, data, in_isr);
}

TU_ATTR_ALWAYS_INLINE static inline void peraddr_write(uint8_t rhport, uint8_t data, bool in_isr) {
  if (_hcd_data.peraddr == data) {
    return; // no need to change address
  }

  _hcd_data.peraddr = data;
  reg_write(rhport, PERADDR_ADDR, data, in_isr);
}

TU_ATTR_ALWAYS_INLINE static inline void hxfr_write(uint8_t rhport, uint8_t data, bool in_isr) {
  _hcd_data.hxfr = data;
  _hcd_data.hxfrdn_pending = true;
  reg_write(rhport, HXFR_ADDR, data, in_isr);
}

TU_ATTR_ALWAYS_INLINE static inline void sndbc_write(uint8_t rhport, uint8_t data, bool in_isr) {
  _hcd_data.sndbc = data;
  reg_write(rhport, SNDBC_ADDR, data, in_isr);
}

//--------------------------------------------------------------------
// FIFO access (receive, send, setup)
//--------------------------------------------------------------------
static void hwfifo_write(uint8_t rhport, uint8_t reg, const uint8_t* buffer, uint8_t len, bool in_isr) {
  uint8_t hirq;
  reg |= CMDBYTE_WRITE;

  max3421_spi_lock(rhport, in_isr);

  tuh_max3421_spi_xfer_api(rhport, &reg, &hirq, 1);
  _hcd_data.hirq = hirq;
  tuh_max3421_spi_xfer_api(rhport, buffer, NULL, len);

  max3421_spi_unlock(rhport, in_isr);
}

// Write to SNDFIFO if len > 0 and update SNDBC
TU_ATTR_ALWAYS_INLINE static inline void hwfifo_send(uint8_t rhport, const uint8_t* buffer, uint8_t len, bool in_isr) {
  if (len) {
    hwfifo_write(rhport, SNDFIFO_ADDR, buffer, len, in_isr);
  }
  sndbc_write(rhport, len, in_isr);
}

TU_ATTR_ALWAYS_INLINE static inline void hwfifo_setup(uint8_t rhport, const uint8_t* buffer, bool in_isr) {
  hwfifo_write(rhport, SUDFIFO_ADDR, buffer, 8, in_isr);
}

static void hwfifo_receive(uint8_t rhport, uint8_t * buffer, uint16_t len, bool in_isr) {
  uint8_t hirq;
  const uint8_t reg = RCVVFIFO_ADDR;

  max3421_spi_lock(rhport, in_isr);

  tuh_max3421_spi_xfer_api(rhport, &reg, &hirq, 1);
  _hcd_data.hirq = hirq;
  tuh_max3421_spi_xfer_api(rhport, NULL, buffer, len);

  max3421_spi_unlock(rhport, in_isr);
}

//--------------------------------------------------------------------+
// Endpoint helper
//--------------------------------------------------------------------+

static max3421_ep_t* find_ep_not_addr0(uint8_t daddr, uint8_t ep_num, uint8_t ep_dir) {
  const uint8_t is_out = 1-ep_dir;
  for(size_t i=1; i<CFG_TUH_MAX3421_ENDPOINT_TOTAL; i++) {
    max3421_ep_t* ep = &_hcd_data.ep[i];
    // control endpoint is bi-direction (skip check)
    if (daddr == ep->daddr && ep_num == ep->hxfr_bm.ep_num && (ep_num == 0 || is_out == ep->hxfr_bm.is_out)) {
      return ep;
    }
  }

  return NULL;
}

// daddr = 0 and ep_num = 0 means find a free (allocate) endpoint
TU_ATTR_ALWAYS_INLINE static inline max3421_ep_t * allocate_ep(void) {
  return find_ep_not_addr0(0, 0, 0);
}

TU_ATTR_ALWAYS_INLINE static inline max3421_ep_t * find_opened_ep(uint8_t daddr, uint8_t ep_num, uint8_t ep_dir) {
  if (daddr == 0 && ep_num == 0) {
    return &_hcd_data.ep[0];
  }else{
    return find_ep_not_addr0(daddr, ep_num, ep_dir);
  }
}

TU_ATTR_ALWAYS_INLINE static inline uint8_t hxfr_dir(uint8_t hxfr) {
  return (uint8_t) ((hxfr & (HXFR_SETUP | HXFR_OUT_NIN)) ? TUSB_DIR_OUT : TUSB_DIR_IN);
}

// Whether ep owns the transaction in flight, whose HXFRDN is still to come. Caller keeps the handler out.
// Not xact_busy: it stays set after HXFRDN until the next transaction starts, e.g. over xfer_complete_isr()'s post.
static bool is_xact_in_flight(max3421_ep_t const * ep) {
  return _hcd_data.hxfrdn_pending && ep == _hcd_data.xact_ep;
}

// By slot, not (daddr, ep, dir): a closed endpoint reopened must not receive its predecessor's in-flight result
static void ep_clear(max3421_ep_t* ep) {
  if (ep == _hcd_data.xact_ep) {
    _hcd_data.xact_ep = NULL;
  }
  tu_memclr(ep, sizeof(max3421_ep_t));
}

TU_ATTR_ALWAYS_INLINE static inline void sndfifo_owner_clear(void) {
  _hcd_data.sndfifo_owner.daddr = 0xff;
  _hcd_data.sndfifo_owner.hxfr = 0xff;
}

// By (daddr, hxfr), not slot: a closed endpoint reopened, or a control endpoint's stage, is the same owner
TU_ATTR_ALWAYS_INLINE static inline bool sndfifo_is_owner(max3421_ep_t const * ep) {
  return ep->daddr == _hcd_data.sndfifo_owner.daddr && ep->hxfr == _hcd_data.sndfifo_owner.hxfr;
}

// free all endpoints belong to device address
static void free_ep(uint8_t daddr) {
  for (size_t i=1; i<CFG_TUH_MAX3421_ENDPOINT_TOTAL; i++) {
    max3421_ep_t* ep = &_hcd_data.ep[i];
    if (ep->daddr == daddr) {
      ep_clear(ep);
    }
  }
}

// Check if endpoint has a queued transfer and not reach max NAK in this frame
TU_ATTR_ALWAYS_INLINE static inline bool is_ep_pending(max3421_ep_t const * ep) {
  uint8_t const state = ep->state;
  return ep->packet_size && (state >= EP_STATE_ATTEMPT_1) &&
         (_tuh_cfg.max_nak == 0 || state < EP_STATE_ATTEMPT_1 + _tuh_cfg.max_nak);
}

// Find the next pending endpoint using round-robin scheduling, starting from next endpoint.
// return NULL if not found
// TODO respect interrupt endpoint's interval
static max3421_ep_t * find_next_pending_ep(max3421_ep_t * cur_ep) {
  size_t const idx = (size_t) (cur_ep - _hcd_data.ep);

  // starting from next endpoint
  for (size_t i = idx + 1; i < CFG_TUH_MAX3421_ENDPOINT_TOTAL; i++) {
    max3421_ep_t* ep = &_hcd_data.ep[i];
    if (is_ep_pending(ep)) {
      return ep;
    }
  }

  // wrap around including current endpoint
  for (size_t i = 0; i <= idx; i++) {
    max3421_ep_t* ep = &_hcd_data.ep[i];
    if (is_ep_pending(ep)) {
      return ep;
    }
  }

  return NULL;
}

//--------------------------------------------------------------------+
// Controller API
//--------------------------------------------------------------------+

// optional hcd configuration, called by tuh_configure()
bool hcd_configure(uint8_t rhport, uint32_t cfg_id, const void* cfg_param) {
  (void) rhport;
  TU_VERIFY(cfg_id == TUH_CFGID_MAX3421 && cfg_param != NULL);

  tuh_configure_param_t const* cfg = (tuh_configure_param_t const*) cfg_param;
  _tuh_cfg = cfg->max3421;
  _tuh_cfg.max_nak = tu_min8(_tuh_cfg.max_nak, EP_STATE_ATTEMPT_MAX-EP_STATE_ATTEMPT_1);
  return true;
}

// Initialize controller to host mode
bool hcd_init(uint8_t rhport, const tusb_rhport_init_t* rh_init) {
  (void) rh_init;

  tuh_max3421_int_api(rhport, false);

  TU_LOG2_INT(sizeof(max3421_ep_t));
  TU_LOG2_INT(sizeof(max3421_data_t));
  TU_LOG2_INT(offsetof(max3421_data_t, ep));

  tu_memclr(&_hcd_data, sizeof(_hcd_data));
  _hcd_data.peraddr = 0xff; // invalid

#if OSAL_MUTEX_REQUIRED
  if (_handler_mutex == NULL) {
    _handler_mutex = osal_mutex_create(&_handler_mutexdef);
  }
  TU_ASSERT(_handler_mutex != NULL);
  if (_spi_mutex == NULL) {
    _spi_mutex = osal_mutex_create(&_spi_mutexdef);
  }
  TU_ASSERT(_spi_mutex != NULL);
#endif

  // full duplex, interrupt negative edge
  reg_write(rhport, PINCTL_ADDR, _tuh_cfg.pinctl | PINCTL_FDUPSPI, false);

  // v1 is 0x01, v2 is 0x12, v3 is 0x13
  uint8_t const revision = reg_read(rhport, REVISION_ADDR, false);
  TU_LOG2_HEX(revision);
  TU_ASSERT(revision == 0x01 || revision == 0x12 || revision == 0x13, false);
  _hcd_data.revision = revision;

  // Software reset via CHIPRES. Per the Programming Guide, CHIPRES stops the internal oscillator;
  // clearing it restarts the oscillator, and OSCOKIRQ latches on the resulting OSCOK 0->1 edge.
  // Back-to-back writes hold reset for only ~us, too short for the high-Q crystal to actually stop,
  // so no edge is generated and OSCOK never re-latches - this is the startup hang. Hold reset across a full ms tick
  // (datasheet "PWRDOWN = 1 to oscillator stop = 5 us") so the oscillator fully stops and the edge fires.
  reg_write(rhport, USBCTL_ADDR, USBCTL_CHIPRES, false);
  ms_next_tick();
  ms_next_tick();
  reg_write(rhport, USBCTL_ADDR, 0, false);

  // Wait for OSCOK (12 MHz oscillator + 48 MHz PLL relock): the chip is not ready to operate before it
  const uint32_t oscok_start_ms = ms_next_tick();
  while (!(reg_read(rhport, USBIRQ_ADDR, false) & USBIRQ_OSCOK_IRQ)) {
    if (tusb_time_millis_api() - oscok_start_ms >= TIME_OSCOK_TIMEOUT_MS) {
      TU_LOG1("MAX3421: OSCOK timeout\r\n");
      reg_write(rhport, USBCTL_ADDR, USBCTL_CHIPRES, false);
      reg_write(rhport, USBCTL_ADDR, USBCTL_PWRDOWN, false);
      return false;
    }
  }

  // Mode: Host and DP/DM pull down
  mode_write(rhport, MODE_DPPULLDN | MODE_DMPULLDN | MODE_HOST, false);

  // frame reset & bus reset, this will trigger CONDET IRQ if device is already connected
  reg_write(rhport, HCTL_ADDR, HCTL_BUSRST | HCTL_FRMRST, false);

  // clear all previously pending IRQ
  hirq_write(rhport, 0xff, false);

  // Enable IRQ
  hien_write(rhport, DEFAULT_HIEN, false);

  // Only now: each SPI access above unmasks INT, and a handler, task or ISR, must not reach the chip mid-setup
  handler_lock(false);
  _hcd_data.inited = true;
  handler_unlock(false);

  tuh_max3421_int_api(rhport, true);

  // Enable Interrupt pin
  reg_write(rhport, CPUCTL_ADDR, _tuh_cfg.cpuctl | CPUCTL_IE, false);

  return true;
}

bool hcd_deinit(uint8_t rhport) {
  (void) rhport;

  // disable interrupt
  tuh_max3421_int_api(rhport, false);

  // Masking INT does not stop a task-context handler: wait for it to leave. One entering later, or resuming after an
  // unlocked event post, sees inited false and returns without touching the chip.
  handler_lock(false);
  _hcd_data.inited = false;
  handler_unlock(false);

  // reset max3421 and power down
  reg_write(rhport, USBCTL_ADDR, USBCTL_CHIPRES, false);
  reg_write(rhport, USBCTL_ADDR, USBCTL_PWRDOWN, false);

  return true;
}

// Enable USB interrupt
// Not actually enable GPIO interrupt, just set variable to prevent handler to process
void hcd_int_enable (uint8_t rhport) {
  tuh_max3421_int_api(rhport, true);
}

// Disable USB interrupt
// Not actually disable GPIO interrupt, just set variable to prevent handler to process
void hcd_int_disable(uint8_t rhport) {
  tuh_max3421_int_api(rhport, false);
}

// Get frame number (1ms)
uint32_t hcd_frame_number(uint8_t rhport) {
  (void) rhport;
  return (uint32_t ) _hcd_data.frame_count;
}

//--------------------------------------------------------------------+
// Port API
//--------------------------------------------------------------------+

// Get the current connect status of roothub port
bool hcd_port_connect_status(uint8_t rhport) {
  (void) rhport;
  return (_hcd_data.mode & MODE_SOFKAENAB) ? true : false;
}

// Reset USB bus on the port. Return immediately, bus reset sequence may not be complete.
// Some port would require hcd_port_reset_end() to be invoked after 10ms to complete the reset sequence.
void hcd_port_reset(uint8_t rhport) {
  reg_write(rhport, HCTL_ADDR, HCTL_BUSRST, false);
}

// Complete bus reset sequence, may be required by some controllers
void hcd_port_reset_end(uint8_t rhport) {
  reg_write(rhport, HCTL_ADDR, 0, false);
}

// Get port link speed
tusb_speed_t hcd_port_speed_get(uint8_t rhport) {
  (void) rhport;
  return (_hcd_data.mode & MODE_LOWSPEED) ? TUSB_SPEED_LOW : TUSB_SPEED_FULL;
}

// HCD closes all opened endpoints belong to this device
// usbh then releases their buffers without hcd_edpt_abort_xfer()/hcd_edpt_close(), so no transfer may survive this
void hcd_device_close(uint8_t rhport, uint8_t dev_addr) {
  max3421_driver_lock(rhport);
  if (dev_addr == 0) {
    max3421_ep_t* ep0 = &_hcd_data.ep[0];
    // ep[0] stays allocated, so freeing does not drop its in-flight HXFRDN: abort it
    if (is_xact_in_flight(ep0)) {
      _hcd_data.xact_aborted = true;
    }
    ep0->state = EP_STATE_IDLE;
  }
  free_ep(dev_addr);
  max3421_driver_unlock(rhport);
}

//--------------------------------------------------------------------+
// Endpoints API
//--------------------------------------------------------------------+

// Open an endpoint
bool hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const * ep_desc) {
  (void) rhport;

  uint8_t const ep_num = tu_edpt_number(ep_desc->bEndpointAddress);
  tusb_dir_t const ep_dir = tu_edpt_dir(ep_desc->bEndpointAddress);

  max3421_ep_t * ep;
  if (daddr == 0 && ep_num == 0) {
    ep = &_hcd_data.ep[0];
  }else {
    if (NULL != find_ep_not_addr0(daddr, ep_num, ep_dir)) {
      return true; // already opened
    }
    ep = allocate_ep();
    TU_ASSERT(ep);
    ep->daddr = daddr;
    ep->hxfr_bm.ep_num = (uint8_t) (ep_num & 0x0f);
    ep->hxfr_bm.is_out = (ep_dir == TUSB_DIR_OUT) ? 1 : 0;
    ep->hxfr_bm.is_iso = (TUSB_XFER_ISOCHRONOUS == ep_desc->bmAttributes.xfer) ? 1 : 0;
  }

  ep->packet_size = (uint16_t) (tu_edpt_packet_size(ep_desc) & 0x7ff);

  return true;
}

bool hcd_edpt_close(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  uint8_t const ep_num = tu_edpt_number(ep_addr);
  tusb_dir_t const ep_dir = tu_edpt_dir(ep_addr);
  max3421_driver_lock(rhport);

  max3421_ep_t * ep = find_ep_not_addr0(daddr, ep_num, ep_dir);
  if (ep != NULL) {
    ep_clear(ep);
  }
  max3421_driver_unlock(rhport);

  return ep != NULL; // false if not opened
}

/* The microcontroller repeatedly writes the SNDFIFO register R2 to load the FIFO with up to 64 data bytes.
 * Then the microcontroller writes the SNDBC register, which this does three things:
 * 1. Tells the MAX3421E SIE (Serial Interface Engine) how many bytes in the FIFO to send.
 * 2. Connects the SNDFIFO and SNDBC register to the USB logic for USB transmission.
 * 3. Clears the SNDBAVIRQ interrupt flag. If the second FIFO is available for µC loading, the SNDBAVIRQ immediately re-asserts.

                                               +-----------+
                                           --->| SNDBC-A   |
                                          /    | SNDFIFO-A |
                                         /     +-----------+
      +------+       +-------------+    /                              +----------+
      | MCU  |------>| R2: SNDFIFO |----     << Write R7 Flip >>    ---| MAX3241E |
      |(hcd) |       | R7: SNDBC   |                               /   |   SIE    |
      +------+       +-------------+                              /    +----------+
                                              +-----------+      /
                                               | SNDBC-B   |    /
                                               | SNDFIFO-B |<---
                                               +-----------+
  Note: xact_out() is called when starting a new transfer, continue a transfer (isr) or retry a transfer (NAK)
        For a NAK or bus error retry, we do not need to write to FIFO or SNDBC register again, except on v1 and v2.
*/
static void xact_out(uint8_t rhport, max3421_ep_t *ep, bool switch_ep, bool in_isr) {
  // Page 12: Programming BULK-OUT Transfers
  // TODO: double buffering for ISO transfer
  if (switch_ep) {
    peraddr_write(rhport, ep->daddr, in_isr);
    const uint8_t hctl = (ep->data_toggle ? HCTL_SNDTOG1 : HCTL_SNDTOG0);
    reg_write(rhport, HCTL_ADDR, hctl, in_isr);
  }

  // Only write to sndfifo and sdnbc register if it is not a retry
  if (!sndfifo_is_owner(ep)) {
    if (_hcd_data.sndfifo_loaded) {
      // Another packet was left behind: NAKed, failed, aborted or closed. Only an ACK moves the SIE on from it, so a
      // packet loaded now would wait in the second buffer while HXFR sends the old one. A dummy SNDBC write takes the
      // old one's buffer back: Application Note 4000, written for v1 and v2, no document covers it for v3.
      sndbc_write(rhport, 0, in_isr);
    }
    const uint8_t xact_len = (uint8_t) tu_min16(ep->total_len - ep->xferred_len, ep->packet_size);
    hwfifo_send(rhport, ep->buf, xact_len, in_isr);
    _hcd_data.sndfifo_loaded = true;
  } else if (_hcd_data.revision < REVISION_V3 && _hcd_data.sndbc > 0) {
    // v1 and v2 send a wrong first byte unless it is written again before each repeat (Application Note 4000). ep->buf
    // still points at it: only an ACK advances it.
    const uint8_t xact_len = _hcd_data.sndbc;
    sndbc_write(rhport, 0, in_isr);
    hwfifo_write(rhport, SNDFIFO_ADDR, ep->buf, 1, in_isr);
    sndbc_write(rhport, xact_len, in_isr);
  }
  _hcd_data.sndfifo_owner.daddr = ep->daddr;
  _hcd_data.sndfifo_owner.hxfr = ep->hxfr;

  hxfr_write(rhport, ep->hxfr, in_isr);
}

static void xact_in(uint8_t rhport, max3421_ep_t *ep, bool switch_ep, bool in_isr) {
  // Page 13: Programming BULK-IN Transfers
  if (switch_ep) {
    peraddr_write(rhport, ep->daddr, in_isr);

    uint8_t const hctl = (ep->data_toggle ? HCTL_RCVTOG1 : HCTL_RCVTOG0);
    reg_write(rhport, HCTL_ADDR, hctl, in_isr);
  }

  hxfr_write(rhport, ep->hxfr, in_isr);
}

static void xact_setup(uint8_t rhport, max3421_ep_t *ep, bool in_isr) {
  peraddr_write(rhport, ep->daddr, in_isr);
  hwfifo_setup(rhport, ep->buf, in_isr);
  hxfr_write(rhport, HXFR_SETUP, in_isr);
}

static void xact_generic(uint8_t rhport, max3421_ep_t *ep, bool switch_ep, bool in_isr) {
  _hcd_data.xact_ep = ep; // NAK retries and further packets of this transfer keep it
  if (ep->hxfr_bm.ep_num == 0 ) {
    // setup
    if (ep->hxfr_bm.is_setup) {
      xact_setup(rhport, ep, in_isr);
      return;
    }

    // status
    if (ep->buf == NULL || ep->total_len == 0) {
      const uint8_t hxfr = (uint8_t) (HXFR_HS | (ep->hxfr & HXFR_OUT_NIN));
      peraddr_write(rhport, ep->daddr, in_isr);
      hxfr_write(rhport, hxfr, in_isr);
      return;
    }
  }

  if (ep->hxfr_bm.is_out) {
    xact_out(rhport, ep, switch_ep, in_isr);
  }else {
    xact_in(rhport, ep, switch_ep, in_isr);
  }
}

// Queue ep's transfer and start its first transaction if idle. Caller holds max3421_driver_lock().
static void xfer_start(uint8_t rhport, max3421_ep_t *ep) {
  // HXFR alone resends a non-ACKed SNDFIFO packet: one ep left behind must not pass as this transfer's NAK retry
  if (sndfifo_is_owner(ep)) {
    sndfifo_owner_clear();
  }
  ep->xferred_len = 0;
  ep->state = EP_STATE_ATTEMPT_1;

  if (!_hcd_data.xact_busy) {
    _hcd_data.xact_busy = true;
    xact_generic(rhport, ep, true, true); // in_isr = true: max3421_driver_lock() holds spi_mutex and masks INT
  }
}

// Submit a transfer, when complete hcd_event_xfer_complete() must be invoked
bool hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr, uint8_t * buffer, uint16_t buflen) {
  const uint8_t ep_num = tu_edpt_number(ep_addr);
  const uint8_t ep_dir = (uint8_t) tu_edpt_dir(ep_addr);
  max3421_driver_lock(rhport);

  // looked up under the lock: device close frees endpoints under it
  max3421_ep_t* ep = find_opened_ep(daddr, ep_num, ep_dir);
  if (ep != NULL) {
    if (ep_num == 0) {
      // control transfer can switch direction
      ep->hxfr_bm.is_out = ep_dir ? 0 : 1;
      ep->hxfr_bm.is_setup = 0;
      ep->data_toggle = 1;
    }

    ep->buf = buffer;
    ep->total_len = buflen;
    xfer_start(rhport, ep);
  }
  max3421_driver_unlock(rhport);

  return ep != NULL;
}

bool hcd_edpt_abort_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep_addr) {
  uint8_t const ep_num = tu_edpt_number(ep_addr);
  uint8_t const ep_dir = (uint8_t) tu_edpt_dir(ep_addr);
  max3421_driver_lock(rhport);

  // looked up under the lock: the handler may complete the transfer while this waits for it
  max3421_ep_t* ep = find_opened_ep(daddr, ep_num, ep_dir);
  // COMPLETE with its HXFRDN still to come counts: that HXFRDN would complete the transfer after this abort
  const bool pending = (ep != NULL) && (ep->state >= EP_STATE_ATTEMPT_1 ||
                                        (ep->state == EP_STATE_COMPLETE && is_xact_in_flight(ep)));
  if (pending) {
    if (is_xact_in_flight(ep)) {
      _hcd_data.xact_aborted = true; // its HXFRDN may come after a new transfer on ep
    }
    ep->state = EP_STATE_IDLE;
  }
  max3421_driver_unlock(rhport);

  return pending; // false once completed: its queued event releases the endpoint
}

// Submit a special transfer to send 8-byte Setup Packet, when complete hcd_event_xfer_complete() must be invoked
bool hcd_setup_send(uint8_t rhport, uint8_t daddr, uint8_t const setup_packet[8]) {
  max3421_driver_lock(rhport);

  max3421_ep_t* ep = find_opened_ep(daddr, 0, 0);
  if (ep != NULL) {
    ep->hxfr_bm.is_out = 1;
    ep->hxfr_bm.is_setup = 1;
    ep->buf = (uint8_t*)(uintptr_t) setup_packet;
    ep->total_len = 8;
    xfer_start(rhport, ep);
  }
  max3421_driver_unlock(rhport);

  TU_ASSERT(ep != NULL);
  return true;
}

// clear stall, data toggle is also reset to DATA0
bool hcd_edpt_clear_stall(uint8_t rhport, uint8_t dev_addr, uint8_t ep_addr) {
  max3421_driver_lock(rhport);

  max3421_ep_t* ep = find_opened_ep(dev_addr, tu_edpt_number(ep_addr), (uint8_t) tu_edpt_dir(ep_addr));
  // an aborted transaction is idle but may still be on the bus: its HXFRDN saves the toggle it leaves
  const bool idle = (ep != NULL) && ep->state == EP_STATE_IDLE && !is_xact_in_flight(ep);
  if (idle) {
    ep->data_toggle = 0; // written to HCTL when the next transfer starts
  }
  max3421_driver_unlock(rhport);

  return idle;
}

//--------------------------------------------------------------------+
// Interrupt Handler
//--------------------------------------------------------------------+

static void handle_connect_irq(uint8_t rhport, bool in_isr) {
  uint8_t const hrsl = reg_read(rhport, HRSL_ADDR, in_isr);
  uint8_t const jk = hrsl & (HRSL_JSTATUS | HRSL_KSTATUS);

  uint8_t new_mode = MODE_DPPULLDN | MODE_DMPULLDN | MODE_HOST;
  TU_LOG2_HEX(jk);

  switch(jk) {
    case 0x00:                          // SEO is disconnected
    case (HRSL_JSTATUS | HRSL_KSTATUS): // SE1 is illegal
      mode_write(rhport, new_mode, in_isr);

      // port reset anyway, this will help to stable bus signal for next connection
      reg_write(rhport, HCTL_ADDR, HCTL_BUSRST, in_isr);
      handler_unlock(in_isr); // see xfer_complete_isr()
      hcd_event_device_remove(rhport, in_isr);
      handler_lock(in_isr);
      if (_hcd_data.inited) {
        reg_write(rhport, HCTL_ADDR, 0, in_isr);
      }
      break;

    default: {
      // Bus Reset also cause CONDET IRQ, skip if we are already connected and doing bus reset
      if ((_hcd_data.hirq & HIRQ_BUSEVENT_IRQ) && (_hcd_data.mode & MODE_SOFKAENAB)) {
        break;
      }

      // Low speed if (LS = 1 and J-state) or (LS = 0 and K-State)
      // However, since we are always in full speed mode, we can just check J-state
      if (jk == HRSL_KSTATUS) {
        new_mode |= MODE_LOWSPEED;
        TU_LOG3("Low speed\r\n");
      }else {
        TU_LOG3("Full speed\r\n");
      }
      new_mode |= MODE_SOFKAENAB;
      mode_write(rhport, new_mode, in_isr);

      // FIXME multiple MAX3421 rootdevice address is not 1
      uint8_t const daddr = 1;
      free_ep(daddr);

      handler_unlock(in_isr); // see xfer_complete_isr()
      hcd_event_device_attach(rhport, in_isr);
      handler_lock(in_isr);
      break;
    }
  }
}

// Start the next pending endpoint after cur_ep, or release the bus if there is none
static void xact_next_pending(uint8_t rhport, max3421_ep_t *cur_ep, bool in_isr) {
  max3421_ep_t * next_ep = find_next_pending_ep(cur_ep);
  if (next_ep) {
    xact_generic(rhport, next_ep, true, in_isr);
  }else {
    // no more pending
    _hcd_data.xact_busy = false;
  }
}

// Whether hresult is a transmission error to retry (USB 2.0 10.2.6). Isochronous is never retried; a failed SETUP is
// left to usbh, which resends the whole control transfer.
static bool is_xact_retryable(uint8_t hresult, uint8_t hxfr) {
  const uint16_t errors = TU_BIT(HRSL_WRONG_PID) | TU_BIT(HRSL_PID_ERR) | TU_BIT(HRSL_PKT_ERR) | TU_BIT(HRSL_CRC_ERR) |
                          TU_BIT(HRSL_K_ERR) | TU_BIT(HRSL_J_ERR) | TU_BIT(HRSL_TIMEOUT);
  if (hxfr & (HXFR_SETUP | HXFR_ISO)) {
    return false;
  }
  return (errors & TU_BIT(hresult)) != 0;
}

static void save_data_toggle(max3421_ep_t *ep, uint8_t hrsl) {
  if (ep->hxfr_bm.is_out) {
    ep->data_toggle = (hrsl & HRSL_SNDTOGRD) ? 1u : 0u;
  }else {
    ep->data_toggle = (hrsl & HRSL_RCVTOGRD) ? 1u : 0u;
  }
}

static void xfer_complete_isr(uint8_t rhport, max3421_ep_t *ep, xfer_result_t result, uint8_t hrsl, bool in_isr) {
  const uint8_t ep_dir = 1 - ep->hxfr_bm.is_out;
  const uint8_t ep_addr = tu_edpt_addr(ep->hxfr_bm.ep_num, ep_dir);

  save_data_toggle(ep, hrsl);

  ep->state = EP_STATE_IDLE;
  const uint8_t daddr = ep->daddr;
  const uint16_t xferred_len = ep->xferred_len;

  // posted unlocked: the usbh task that drains a full event queue may be waiting in hcd_device_close() for the lock
  handler_unlock(in_isr);
  hcd_event_xfer_complete(daddr, ep_addr, xferred_len, result, in_isr);
  handler_lock(in_isr);

  if (_hcd_data.inited) {
    xact_next_pending(rhport, ep, in_isr); // ep may be freed by now, only its slot is used
  }
}

static void handle_xfer_done(uint8_t rhport, bool in_isr) {
  const uint8_t hrsl = reg_read(rhport, HRSL_ADDR, in_isr);
  const uint8_t hresult = hrsl & HRSL_RESULT_MASK;
  const uint8_t ep_num = _hcd_data.hxfr_bm.ep_num;
  const uint8_t hxfr_type = _hcd_data.hxfr & 0xf0;
  const uint8_t ep_dir = hxfr_dir(_hcd_data.hxfr);

  if ((hxfr_type & (HXFR_SETUP | HXFR_OUT_NIN | HXFR_HS)) == HXFR_OUT_NIN &&
      (hresult == HRSL_SUCCESS || (hxfr_type & HXFR_ISO))) {
    // data is sent, also if closed or aborted meanwhile. Isochronous has no handshake to wait for: an error does not
    // keep its packet
    _hcd_data.sndfifo_loaded = false;
    sndfifo_owner_clear();
  }

  max3421_ep_t *ep = _hcd_data.xact_ep;
  const bool dropped = (ep == NULL) || _hcd_data.xact_aborted;
  const bool retry = !dropped && is_xact_retryable(hresult, _hcd_data.hxfr) &&
                     _hcd_data.xact_error_count + 1 < XACT_ERROR_MAX;
  _hcd_data.xact_error_count = retry ? (uint8_t) (_hcd_data.xact_error_count + 1) : 0;

  if (dropped) {
    // closed or aborted while in flight: its buffer may be released and an aborted ep may hold a new transfer, so drop
    // the result and keep scheduling. Its SNDFIFO owner is released when a transfer on its (daddr, hxfr) starts.
    _hcd_data.xact_aborted = false;
    if (ep != NULL && ep_num != 0) {
      save_data_toggle(ep, hrsl); // keep the toggle in sync; a control transfer sets its own per stage
    }
    xact_next_pending(rhport, (ep != NULL) ? ep : &_hcd_data.ep[0], in_isr);
    return;
  }

  if (retry) {
    // The SIE does not retry by itself. It kept the data toggle and SNDFIFO, and raised no RCVDAV: launch it again
    xact_generic(rhport, ep, false, in_isr);
    return;
  }

  // An IN toggle error is a duplicate: the device missed the last ACK and sent its packet again, which the SIE ACKed
  // and dropped (Programming Guide p13). The next packet is due, paced like after a NAK in case duplicates never end.
  const bool is_duplicate = hresult == HRSL_TOG_ERR && (hxfr_type & (HXFR_SETUP | HXFR_OUT_NIN | HXFR_ISO)) == 0;

  xfer_result_t xfer_result;
  switch(is_duplicate ? HRSL_NAK : hresult) {
    case HRSL_NAK:
      // a frame restart or endpoint switch restores the toggle from ep: save it now, mid-transfer
      save_data_toggle(ep, hrsl);
      if (EP_STATE_ATTEMPT_1 <= ep->state && ep->state < EP_STATE_ATTEMPT_MAX) {
        ep->state++;
      }

      max3421_ep_t * next_ep = find_next_pending_ep(ep);
      if (ep == next_ep) {
        // this endpoint is only one pending -> retry immediately
        xact_generic(rhport, ep, false, in_isr);
      } else if (next_ep) {
        // switch to next pending endpoint
        xact_generic(rhport, next_ep, true, in_isr);
      } else {
        // no more pending in this frame -> clear busy
        _hcd_data.xact_busy = false;
      }
      return;

    case HRSL_BAD_REQ:
      // occurred when initialized without any pending transfer. Skip for now
      return;

    case HRSL_SUCCESS:
      xfer_result = XFER_RESULT_SUCCESS;
      break;

    case HRSL_STALL:
      xfer_result = XFER_RESULT_STALLED;
      break;

    default:
      TU_LOG3("HRSL: %02X\r\n", hrsl);
      xfer_result = XFER_RESULT_FAILED;
      break;
  }

  if (xfer_result != XFER_RESULT_SUCCESS) {
    xfer_complete_isr(rhport, ep, xfer_result, hrsl, in_isr);
    return;
  }

  if (ep_dir) {
    // IN transfer: fifo data is already received in RCVDAV IRQ

    // mark control handshake as complete
    if (hxfr_type & HXFR_HS) {
      ep->state = EP_STATE_COMPLETE;
    }

    // short packet or all bytes transferred
    if (ep->state == EP_STATE_COMPLETE) {
      xfer_complete_isr(rhport, ep, xfer_result, hrsl, in_isr);
    }else {
      hxfr_write(rhport, _hcd_data.hxfr, in_isr); // more to transfer
    }
  } else {
    // SETUP or OUT transfer
    uint8_t xact_len;

    if (hxfr_type & HXFR_SETUP) {
      xact_len = 8;
    } else if (hxfr_type & HXFR_HS) {
      xact_len = 0;
    } else {
      xact_len = _hcd_data.sndbc;
    }

    ep->xferred_len += xact_len;
    ep->buf += xact_len;

    if (xact_len < ep->packet_size || ep->xferred_len >= ep->total_len) {
      xfer_complete_isr(rhport, ep, xfer_result, hrsl, in_isr);
    } else {
      xact_out(rhport, ep, false, in_isr); // more to transfer
    }
  }
}

#if CFG_TUSB_DEBUG >= 3
void print_hirq(uint8_t hirq) {
  TU_LOG3_HEX(hirq);

  if (hirq & HIRQ_HXFRDN_IRQ)   TU_LOG3(" HXFRDN");
  if (hirq & HIRQ_FRAME_IRQ)    TU_LOG3(" FRAME");
  if (hirq & HIRQ_CONDET_IRQ)   TU_LOG3(" CONDET");
  if (hirq & HIRQ_SUSDN_IRQ)    TU_LOG3(" SUSDN");
  if (hirq & HIRQ_SNDBAV_IRQ)   TU_LOG3(" SNDBAV");
  if (hirq & HIRQ_RCVDAV_IRQ)   TU_LOG3(" RCVDAV");
  if (hirq & HIRQ_RWU_IRQ)      TU_LOG3(" RWU");
  if (hirq & HIRQ_BUSEVENT_IRQ) TU_LOG3(" BUSEVENT");

  TU_LOG3("\r\n");
}
#else
  #define print_hirq(hirq)
#endif

static void handle_int(uint8_t rhport, bool in_isr) {
  uint8_t hirq = reg_read(rhport, HIRQ_ADDR, in_isr) & _hcd_data.hien;
  if (!hirq) { return; }
  //  print_hirq(hirq);

  if (hirq & HIRQ_FRAME_IRQ) {
    _hcd_data.frame_count++;

    // reset all endpoints nak counter, retry with 1st pending ep.
    max3421_ep_t* ep_retry = NULL;
    for (size_t i = 0; i < CFG_TUH_MAX3421_ENDPOINT_TOTAL; i++) {
      max3421_ep_t* ep = &_hcd_data.ep[i];
      if (ep->packet_size && ep->state > EP_STATE_ATTEMPT_1) {
        ep->state = EP_STATE_ATTEMPT_1;

        if (ep_retry == NULL) {
          ep_retry = ep;
        }
      }
    }

    // start usb transfer if not busy
    if (ep_retry != NULL && !_hcd_data.xact_busy) {
      _hcd_data.xact_busy = true;
      xact_generic(rhport, ep_retry, true, in_isr);
    }
  }

  if (hirq & HIRQ_CONDET_IRQ) {
    handle_connect_irq(rhport, in_isr);
    if (!_hcd_data.inited) {
      return; // hcd_deinit() ran while it posted an event unlocked
    }
  }

  // queue more transfer in handle_xfer_done() can cause hirq to be set again while external IRQ may not catch and/or
  // not call this handler again. So we need to loop until all IRQ are cleared
  while (hirq & (HIRQ_RCVDAV_IRQ | HIRQ_HXFRDN_IRQ)) {
    if (hirq & HIRQ_RCVDAV_IRQ) {
      // an aborted transaction's buffer may be released: handle_xfer_done() drops its result
      max3421_ep_t* ep = _hcd_data.xact_aborted ? NULL : _hcd_data.xact_ep;
      uint8_t xact_len = 0;

      // RCVDAV_IRQ can trigger 2 times (dual buffered)
      while (hirq & HIRQ_RCVDAV_IRQ) {
        const uint8_t rcvbc = reg_read(rhport, RCVBC_ADDR, in_isr);
        // ep is NULL if closed or aborted while its IN was in flight: release the FIFO unread
        xact_len = (ep != NULL) ? (uint8_t) tu_min16(rcvbc, ep->total_len - ep->xferred_len) : 0;
        if (xact_len) {
          hwfifo_receive(rhport, ep->buf, xact_len, in_isr);
          ep->buf += xact_len;
          ep->xferred_len += xact_len;
        }

        // ack RCVDVAV IRQ
        hirq_write(rhport, HIRQ_RCVDAV_IRQ, in_isr);
        hirq = reg_read(rhport, HIRQ_ADDR, in_isr);
      }

      if (ep != NULL && (xact_len < ep->packet_size || ep->xferred_len >= ep->total_len)) {
        ep->state = EP_STATE_COMPLETE;
      }
    }

    if (hirq & HIRQ_HXFRDN_IRQ) {
      hirq_write(rhport, HIRQ_HXFRDN_IRQ, in_isr);
      _hcd_data.hxfrdn_pending = false;
      handle_xfer_done(rhport, in_isr);
      if (!_hcd_data.inited) {
        return; // hcd_deinit() ran while it posted an event unlocked
      }
    }

    hirq = reg_read(rhport, HIRQ_ADDR, in_isr);
  }

  // clear all interrupt except SNDBAV_IRQ (never clear by us). Note RCVDAV_IRQ, HXFRDN_IRQ already clear while processing
  hirq &= (uint8_t) ~HIRQ_SNDBAV_IRQ;
  if (hirq) {
    hirq_write(rhport, hirq, in_isr);
  }
}

// Interrupt handler
void hcd_int_handler(uint8_t rhport, bool in_isr) {
#if OSAL_MUTEX_REQUIRED
  // before the first hcd_init(), e.g. a warm MAX3421's INT; once created the mutex is never deleted
  if (!in_isr && _handler_mutex == NULL) {
    return;
  }
#endif
  handler_lock(in_isr);
  if (_hcd_data.inited) { // a task-context handler may have waited out hcd_deinit()
    handle_int(rhport, in_isr);
  }
  handler_unlock(in_isr);
}

#endif
