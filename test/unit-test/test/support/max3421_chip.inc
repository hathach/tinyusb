/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Not a .h, which Ceedling would also include in the generated runner.
// Compiles the MAX3421 HCD against a chip model. An IN answered from the script completes at once with HXFRDNIRQ, its
// RCVFIFO page and RCVDAVIRQ follow rcvdav_lag_ns later, and past the script the device NAKs. SETUP, OUT and status
// stages are ACKed. SNDFIFO is a pair of pages: SNDBC commits the CPU's and moves it to the other one, an ACK moves the
// SIE to the other one. On revisions 1 and 2 a page's first byte goes through a register that each launch uses up. Both
// are Application Note 4000. Launches in fail_mask end with fail_result instead. An isochronous launch in sof_mask has
// too little of the frame left: with DELAYISO it goes on the bus at chip_sof(), without it HXFRDNIRQ never comes. Time
// only advances with SPI traffic.
// A bus reset lasts until BUSRST is written 0. As measured on revision 3, a transaction it cuts, or one launched during
// it, has no HXFRDNIRQ. With frame markers off an IN has it at the end of the reset, and so has an OUT that was cut.
// MAX3421E Programming Guide p12-13 (BULK-OUT, BULK-IN), p23-24 (DELAYISO), p36 (HRSL), p47-49 (RCVBC, RCVDAVIRQ,
// RCVFIFO).

#include <string.h>
#include "unity.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"
#include "host/hcd.h"

#include "../../../../src/portable/analog/max3421/hcd_max3421.c"

#define CHIP_PACKET_MAX  8
#define CHIP_NEVER       UINT32_MAX
#define CHIP_HRSL_NOT_DONE 0x03u // ended without HXFRDNIRQ
#define CHIP_NS_PER_BYTE 308u // 8 clocks at the chip's maximum 26 MHz

typedef struct {
  uint8_t const* data;
  uint8_t  len;
  uint32_t rcvdav_lag_ns; // CHIP_NEVER: RCVDAVIRQ stays clear
} chip_packet_t;

typedef struct {
  uint8_t ep_num;
  uint8_t len;
  uint8_t data[64];
} chip_out_t;

typedef struct {
  uint8_t cmd; // command byte of the SPI frame in progress
  bool    in_frame;

  uint8_t  hirq;
  uint8_t  hrsl;
  uint8_t  mode;
  uint8_t  jk; // JSTATUS and KSTATUS
  uint32_t now_ns;

  chip_packet_t packet[CHIP_PACKET_MAX]; // script, in bus order
  uint8_t  packet_count;
  uint8_t  sent;    // packets answered to an IN token
  uint8_t  page;    // packet at the CPU side of RCVFIFO
  uint8_t  page_rd; // bytes read from it
  uint32_t page_ns; // when the last packet sent asserts RCVDAVIRQ

  uint32_t fail_mask;   // bit n: launch n ends with fail_result
  uint8_t  fail_result;
  uint32_t hold_mask;   // bit n: launch n stays in flight until chip_release()
  uint32_t sof_mask;    // bit n: launch n, if isochronous, meets the next SOF
  uint8_t  tog;         // RCVTOGRD and SNDTOGRD
  uint8_t  hxfr;        // last launch
  bool     held;        // a launch waits for chip_release()
  uint32_t held_out;    // its launch bit if an OUT, which the device gets only then
  bool     delayed;     // a launch waits for chip_sof()
  bool     bus_reset;   // BUSRST
  bool     late;        // a launch ends with the bus reset

  uint8_t  snd_data[2][64];
  uint8_t  snd_len[2];
  uint8_t  snd_cpu; // page the CPU loads
  uint8_t  snd_sie; // page an OUT sends
  uint8_t  snd_pos;
  bool     snd_first[2]; // the page's first byte was written since its last launch
  chip_out_t out[CHIP_PACKET_MAX]; // data packets the device ACKed
  unsigned out_count;

  unsigned launched;           // HXFR writes
  unsigned sndbc_writes;
  unsigned launched_over_page; // those with a received packet not yet acknowledged
  unsigned acked_unread;       // RCVFIFO bytes unread when their RCVDAVIRQ was acknowledged
  unsigned over_read;          // RCVFIFO reads past RCVBC
} chip_t;

static chip_t chip;
static uint8_t chip_revision;

typedef struct {
  uint8_t  daddr;
  uint8_t  ep_addr;
  uint8_t  result;
  uint32_t len;
} chip_complete_t;

static chip_complete_t chip_complete[CHIP_PACKET_MAX];
static unsigned chip_complete_count;
static void (*chip_complete_hook)(void); // a task that runs as soon as a transfer completes
static void (*chip_launch_hook)(void);   // what else happens on the bus during a transaction
static unsigned chip_remove_count;
static void (*chip_remove_hook)(void); // a task that runs as soon as the unplug is reported

static void chip_update(void) {
  if (chip.page < chip.sent && chip.packet[chip.page].rcvdav_lag_ns != CHIP_NEVER && chip.now_ns >= chip.page_ns) {
    chip.hirq |= HIRQ_RCVDAV_IRQ;
  }
}

static uint8_t chip_reg_read(uint8_t reg) {
  switch (reg) {
    case REVISION_ADDR: return chip_revision;
    case USBIRQ_ADDR:   return USBIRQ_OSCOK_IRQ;
    case HIRQ_ADDR:     return chip.hirq;
    case HRSL_ADDR:     return chip.hrsl | chip.jk;
    case RCVBC_ADDR:    return (chip.page < chip.sent) ? chip.packet[chip.page].len : 0;

    case RCVVFIFO_ADDR:
      if (chip.page < chip.sent && chip.page_rd < chip.packet[chip.page].len) {
        return chip.packet[chip.page].data[chip.page_rd++];
      }
      chip.over_read++;
      return 0xee;

    default: return 0;
  }
}

static void chip_out_acked(uint8_t ep_num) {
  TEST_ASSERT_LESS_THAN_UINT(CHIP_PACKET_MAX, chip.out_count);
  chip_out_t* out = &chip.out[chip.out_count++];
  out->ep_num = ep_num;
  out->len = chip.snd_len[chip.snd_sie];
  memcpy(out->data, chip.snd_data[chip.snd_sie], sizeof(out->data));
  if (!chip.snd_first[chip.snd_sie] && chip_revision < 0x13) {
    out->data[0] = 0xee;
  }
}

static bool chip_in_received(void) {
  if (chip.sent == chip.packet_count) {
    return false;
  }
  chip.page_ns = chip.now_ns + chip.packet[chip.sent].rcvdav_lag_ns;
  chip.sent++;
  return true;
}

static void chip_transaction(uint8_t data, uint32_t launch_bit) {
  const bool is_out = (data & (HXFR_SETUP | HXFR_OUT_NIN)) != 0;
  uint8_t result = HRSL_SUCCESS;
  if (chip.fail_mask & launch_bit) {
    result = chip.fail_result;
  } else if (!is_out && !(data & HXFR_HS)) {
    result = chip_in_received() ? HRSL_SUCCESS : HRSL_NAK;
  }
  const bool is_data_out = is_out && !(data & (HXFR_SETUP | HXFR_HS));
  const bool hold = (chip.hold_mask & launch_bit) != 0 && chip.held_out == 0;
  if (hold && is_data_out) {
    chip.held = true;
    chip.held_out = launch_bit;
    return;
  }
  if (result == HRSL_SUCCESS) {
    chip.tog ^= is_out ? HRSL_SNDTOGRD : HRSL_RCVTOGRD;
    if (is_data_out) {
      chip_out_acked(data & HXFR_EPNUM_MASK);
    }
  }
  if (is_data_out) {
    chip.snd_first[chip.snd_sie] = false;
    chip.snd_sie ^= (result == HRSL_SUCCESS || (data & HXFR_ISO)) ? 1u : 0u; // isochronous has no ACK to wait for
  }
  chip.hrsl = result | chip.tog;
  chip.held = hold;
  if (!chip.held) {
    chip.hirq |= HIRQ_HXFRDN_IRQ;
  }
}

// DELAYISO is 0. An IN is received to its end and suppresses the SOF, an OUT is cut off by it. Neither has HXFRDNIRQ.
static void chip_iso_meets_sof(uint8_t data) {
  if (data & HXFR_OUT_NIN) {
    chip.snd_first[chip.snd_sie] = false;
    chip.snd_sie ^= 1u;
  } else {
    (void) chip_in_received();
  }
  chip.hrsl = CHIP_HRSL_NOT_DONE | chip.tog;
}

static void chip_bus_reset(bool active) {
  if (active && chip.held) {
    chip.held = false;
    chip.held_out = 0; // cut: the device did not ACK it
    chip.hrsl = CHIP_HRSL_NOT_DONE | chip.tog;
    chip.late = !(chip.mode & MODE_SOFKAENAB);
  }
  if (!active && chip.bus_reset) {
    chip.hirq |= HIRQ_BUSEVENT_IRQ;
    if (chip.late) {
      chip.late = false;
      chip.hrsl = HRSL_J_ERR | chip.tog;
      chip.hirq |= HIRQ_HXFRDN_IRQ;
    }
  }
  chip.bus_reset = active;
}

static void chip_reg_write(uint8_t reg, uint8_t data) {
  if (reg == HIRQ_ADDR) {
    if ((data & HIRQ_RCVDAV_IRQ) && (chip.hirq & HIRQ_RCVDAV_IRQ)) {
      chip.acked_unread += (unsigned) (chip.packet[chip.page].len - chip.page_rd);
      chip.page++;
      chip.page_rd = 0;
    }
    chip.hirq &= (uint8_t) ~data;
  } else if (reg == HXFR_ADDR) {
    const uint32_t launch_bit = (chip.launched < 32) ? TU_BIT(chip.launched) : 0;
    chip.launched++;
    chip.hxfr = data;
    if (chip_launch_hook != NULL) {
      chip_launch_hook();
    }
    if (chip.page < chip.sent) {
      chip.launched_over_page++;
    }

    if (chip.bus_reset) {
      chip.hrsl = CHIP_HRSL_NOT_DONE | chip.tog;
      chip.late = !(chip.mode & MODE_SOFKAENAB) && !(data & (HXFR_SETUP | HXFR_OUT_NIN));
      return;
    }
    if ((chip.sof_mask & launch_bit) && (data & HXFR_ISO)) {
      if (chip.mode & MODE_DELAYISO) {
        chip.delayed = true;
      } else {
        chip_iso_meets_sof(data);
      }
      return;
    }
    chip_transaction(data, launch_bit);
  } else if (reg == MODE_ADDR) {
    chip.mode = data;
  } else if (reg == HCTL_ADDR) {
    chip_bus_reset((data & HCTL_BUSRST) != 0);
    if (data & (HCTL_RCVTOG0 | HCTL_RCVTOG1)) {
      chip.tog = (uint8_t) ((chip.tog & ~HRSL_RCVTOGRD) | ((data & HCTL_RCVTOG1) ? HRSL_RCVTOGRD : 0));
    }
    if (data & (HCTL_SNDTOG0 | HCTL_SNDTOG1)) {
      chip.tog = (uint8_t) ((chip.tog & ~HRSL_SNDTOGRD) | ((data & HCTL_SNDTOG1) ? HRSL_SNDTOGRD : 0));
    }
  } else if (reg == SNDBC_ADDR) {
    TEST_ASSERT_FALSE_MESSAGE(chip.held || chip.delayed, "SNDBC written during a transaction");
    chip.sndbc_writes++;
    chip.snd_len[chip.snd_cpu] = data;
    chip.snd_cpu ^= 1u;
    chip.snd_pos = 0;
  } else if (reg == SNDFIFO_ADDR) {
    TEST_ASSERT_LESS_THAN_UINT8(64, chip.snd_pos);
    chip.snd_first[chip.snd_cpu] = true; // SNDBC restarts the page at its first byte
    chip.snd_data[chip.snd_cpu][chip.snd_pos++] = data;
  }
}

void tuh_max3421_spi_cs_api(uint8_t rhport, bool active) {
  (void) rhport;
  TEST_ASSERT_NOT_EQUAL(active, chip.in_frame);
  chip.in_frame = active;
  chip.cmd = 0xff;
}

bool tuh_max3421_spi_xfer_api(uint8_t rhport, uint8_t const* tx_buf, uint8_t* rx_buf, size_t xfer_bytes) {
  (void) rhport;
  TEST_ASSERT_TRUE(chip.in_frame);
  for (size_t i = 0; i < xfer_bytes; i++) {
    uint8_t rx;
    chip_update();
    if (chip.cmd == 0xff) {
      chip.cmd = tx_buf[i];
      rx = chip.hirq; // full duplex: status bits come with the command byte
    } else if (chip.cmd & CMDBYTE_WRITE) {
      chip_reg_write((uint8_t) (chip.cmd & ~CMDBYTE_WRITE), tx_buf[i]);
      rx = 0;
    } else {
      rx = chip_reg_read(chip.cmd);
    }
    if (rx_buf != NULL) {
      rx_buf[i] = rx;
    }
    chip.now_ns += CHIP_NS_PER_BYTE;
  }
  return true;
}

void tuh_max3421_int_api(uint8_t rhport, bool enabled) {
  (void) rhport;
  (void) enabled;
}

uint32_t tusb_time_millis_api(void) {
  static uint32_t ms;
  return ms++;
}

void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == HCD_EVENT_DEVICE_ATTACH) {
    return;
  }
  if (event->event_id == HCD_EVENT_DEVICE_REMOVE) {
    chip_remove_count++;
    if (chip_remove_hook != NULL) {
      chip_remove_hook();
    }
    return;
  }
  TEST_ASSERT_EQUAL(HCD_EVENT_XFER_COMPLETE, event->event_id);
  TEST_ASSERT_LESS_THAN_UINT(CHIP_PACKET_MAX, chip_complete_count);
  chip_complete[chip_complete_count++] = (chip_complete_t) {
    .daddr = event->dev_addr, .ep_addr = event->xfer_complete.ep_addr,
    .result = (uint8_t) event->xfer_complete.result, .len = event->xfer_complete.len};
  if (chip_complete_hook != NULL) {
    chip_complete_hook();
  }
}

static void chip_init_revision(uint8_t revision) {
  const tusb_rhport_init_t rh_init = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO};
  memset(&chip, 0, sizeof(chip));
  chip_revision = revision;
  chip_complete_count = 0;
  chip_complete_hook = NULL;
  chip_launch_hook = NULL;
  chip_remove_count = 0;
  chip_remove_hook = NULL;
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
  chip.bus_reset = false; // the chip ends it after 50 ms
}

static void chip_init(void) {
  chip_init_revision(0x13);
}

// End the transaction held by hold_mask
static void chip_release(void) {
  chip.held = false;
  if (chip.held_out != 0) {
    chip_transaction(chip.hxfr, chip.held_out);
    chip.held_out = 0;
  }
  chip.hirq |= HIRQ_HXFRDN_IRQ;
}

// The next frame starts, and with it a delayed launch
static inline void chip_sof(void) {
  chip.hirq |= HIRQ_FRAME_IRQ;
  if (chip.delayed) {
    chip.delayed = false;
    chip_transaction(chip.hxfr, 0);
  }
}

static inline void chip_detach(void) {
  chip.jk = 0;
  chip.hirq |= HIRQ_CONDET_IRQ;
  hcd_int_handler(0, true);
}

static inline void chip_attach_full_speed(void) {
  chip.jk = HRSL_JSTATUS;
  chip.hirq |= HIRQ_CONDET_IRQ;
  hcd_int_handler(0, true);
}

static void chip_script(void const* data, uint8_t len, uint32_t rcvdav_lag_ns) {
  TEST_ASSERT_LESS_THAN_UINT8(CHIP_PACKET_MAX, chip.packet_count);
  chip.packet[chip.packet_count++] = (chip_packet_t) {.data = data, .len = len, .rcvdav_lag_ns = rcvdav_lag_ns};
}

static void open_ep(uint8_t daddr, uint8_t ep_addr, tusb_xfer_type_t type) {
  const tusb_desc_endpoint_t desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = {.xfer = (uint8_t) type}, .wMaxPacketSize = 64, .bInterval = 0};
  TEST_ASSERT_TRUE(hcd_edpt_open(0, daddr, &desc));
}

static void open_bulk_in(uint8_t daddr, uint8_t ep_addr) {
  open_ep(daddr, ep_addr, TUSB_XFER_BULK);
}

static void assert_result(unsigned idx, uint8_t ep_addr, xfer_result_t result, uint32_t len) {
  TEST_ASSERT_GREATER_THAN_UINT(idx, chip_complete_count);
  TEST_ASSERT_EQUAL_HEX8(ep_addr, chip_complete[idx].ep_addr);
  TEST_ASSERT_EQUAL(result, chip_complete[idx].result);
  TEST_ASSERT_EQUAL_UINT32(len, chip_complete[idx].len);
}

static void assert_complete(unsigned idx, uint8_t ep_addr, uint32_t len) {
  assert_result(idx, ep_addr, XFER_RESULT_SUCCESS, len);
}
