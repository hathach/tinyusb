/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Not a .h, which Ceedling would also include in the generated runner.
// Compiles the MAX3421 HCD against a chip model that answers IN transactions from a script: an IN completes at once with
// HXFRDNIRQ, its RCVFIFO page and RCVDAVIRQ follow rcvdav_lag_ns later, and past the script the device NAKs. Time only
// advances with SPI traffic. MAX3421E Programming Guide p13 (BULK-IN), p47-49 (RCVBC, RCVDAVIRQ, RCVFIFO). A test latches
// CONDETIRQ with the J/K status it samples (p22, p52).

#include <string.h>
#include "unity.h"
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "osal/osal.h"
#include "host/hcd.h"

#include "../../../../src/portable/analog/max3421/hcd_max3421.c"

#define CHIP_PACKET_MAX  8
#define CHIP_NEVER       UINT32_MAX
#define CHIP_NS_PER_BYTE 308u // 8 clocks at the chip's maximum 26 MHz

typedef struct {
  uint8_t const* data;
  uint8_t  len;
  uint32_t rcvdav_lag_ns; // CHIP_NEVER: RCVDAVIRQ stays clear
} chip_packet_t;

typedef struct {
  uint8_t cmd; // command byte of the SPI frame in progress
  bool    in_frame;

  uint8_t  hirq;
  uint8_t  hrsl;
  uint32_t now_ns;

  uint8_t  jk;            // HRSL_JSTATUS, HRSL_KSTATUS as the last CONDETIRQ sampled them
  uint8_t  bus_jk;        // sampled by the bus change at bus_ns
  uint8_t  bus_hirq;      // latched by it, 0 if none is scheduled
  uint32_t bus_ns;
  bool     busrst_condet; // BUSRST latches CONDETIRQ with SE0, as over a device that bounced back

  chip_packet_t packet[CHIP_PACKET_MAX]; // script, in bus order
  uint8_t  packet_count;
  uint8_t  sent;    // packets answered to an IN token
  uint8_t  page;    // packet at the CPU side of RCVFIFO
  uint8_t  page_rd; // bytes read from it
  uint32_t page_ns; // when the last packet sent asserts RCVDAVIRQ

  unsigned launched;           // HXFR writes
  unsigned launched_over_page; // those with a received packet not yet acknowledged
  unsigned acked_unread;       // RCVFIFO bytes unread when their RCVDAVIRQ was acknowledged
  unsigned over_read;          // RCVFIFO reads past RCVBC
} chip_t;

static chip_t chip;

typedef struct {
  uint8_t  daddr;
  uint8_t  ep_addr;
  uint8_t  result;
  uint32_t len;
} chip_complete_t;

static chip_complete_t chip_complete[CHIP_PACKET_MAX];
static unsigned chip_complete_count;
static unsigned chip_attach_count;
static unsigned chip_remove_count;

// The bus settles at jk in lag_ns, latching hirq
static void chip_bus_change(uint8_t jk, uint8_t hirq, uint32_t lag_ns) {
  chip.bus_jk = jk;
  chip.bus_hirq = hirq;
  chip.bus_ns = chip.now_ns + lag_ns;
}

static void chip_update(void) {
  if (chip.bus_hirq != 0 && chip.now_ns >= chip.bus_ns) {
    chip.jk = chip.bus_jk;
    chip.hirq |= chip.bus_hirq;
    chip.bus_hirq = 0;
  }
  if (chip.page < chip.sent && chip.packet[chip.page].rcvdav_lag_ns != CHIP_NEVER && chip.now_ns >= chip.page_ns) {
    chip.hirq |= HIRQ_RCVDAV_IRQ;
  }
}

static uint8_t chip_reg_read(uint8_t reg) {
  switch (reg) {
    case REVISION_ADDR: return 0x13;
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

static void chip_reg_write(uint8_t reg, uint8_t data) {
  if (reg == HIRQ_ADDR) {
    if ((data & HIRQ_RCVDAV_IRQ) && (chip.hirq & HIRQ_RCVDAV_IRQ)) {
      chip.acked_unread += (unsigned) (chip.packet[chip.page].len - chip.page_rd);
      chip.page++;
      chip.page_rd = 0;
    }
    chip.hirq &= (uint8_t) ~data;
  } else if (reg == HCTL_ADDR) {
    if ((data & HCTL_BUSRST) && chip.busrst_condet) {
      chip_bus_change(0, HIRQ_CONDET_IRQ, 0);
    }
  } else if (reg == HXFR_ADDR) {
    chip.launched++;
    if (chip.page < chip.sent) {
      chip.launched_over_page++;
    }
    TEST_ASSERT_EQUAL_HEX8_MESSAGE(0, data & (HXFR_SETUP | HXFR_OUT_NIN | HXFR_HS), "the model only answers data INs");
    if (chip.sent < chip.packet_count) {
      chip.hrsl = HRSL_SUCCESS;
      chip.page_ns = chip.now_ns + chip.packet[chip.sent].rcvdav_lag_ns;
      chip.sent++;
    } else {
      chip.hrsl = HRSL_NAK;
    }
    chip.hirq |= HIRQ_HXFRDN_IRQ;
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
    chip_attach_count++;
    return;
  }
  if (event->event_id == HCD_EVENT_DEVICE_REMOVE) {
    chip_remove_count++;
    return;
  }
  TEST_ASSERT_EQUAL(HCD_EVENT_XFER_COMPLETE, event->event_id);
  TEST_ASSERT_LESS_THAN_UINT(CHIP_PACKET_MAX, chip_complete_count);
  chip_complete[chip_complete_count++] = (chip_complete_t) {
    .daddr = event->dev_addr, .ep_addr = event->xfer_complete.ep_addr,
    .result = (uint8_t) event->xfer_complete.result, .len = event->xfer_complete.len};
}

static void chip_init(void) {
  const tusb_rhport_init_t rh_init = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO};
  memset(&chip, 0, sizeof(chip));
  chip_complete_count = chip_attach_count = chip_remove_count = 0;
  TEST_ASSERT_TRUE(hcd_init(0, &rh_init));
}

// Attach a full-speed device
static void chip_connect(void) {
  chip_bus_change(HRSL_JSTATUS, HIRQ_CONDET_IRQ, 0);
  hcd_int_handler(0, true);
  TEST_ASSERT_EQUAL_UINT(1, chip_attach_count);
  TEST_ASSERT_TRUE(hcd_port_connect_status(0));
  chip_attach_count = 0;
}

static void chip_script(void const* data, uint8_t len, uint32_t rcvdav_lag_ns) {
  TEST_ASSERT_LESS_THAN_UINT8(CHIP_PACKET_MAX, chip.packet_count);
  chip.packet[chip.packet_count++] = (chip_packet_t) {.data = data, .len = len, .rcvdav_lag_ns = rcvdav_lag_ns};
}

static void open_bulk_in(uint8_t daddr, uint8_t ep_addr) {
  const tusb_desc_endpoint_t desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = {.xfer = TUSB_XFER_BULK}, .wMaxPacketSize = 64, .bInterval = 0};
  TEST_ASSERT_TRUE(hcd_edpt_open(0, daddr, &desc));
}

static void assert_complete(unsigned idx, uint8_t ep_addr, uint32_t len) {
  TEST_ASSERT_GREATER_THAN_UINT(idx, chip_complete_count);
  TEST_ASSERT_EQUAL_HEX8(ep_addr, chip_complete[idx].ep_addr);
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, chip_complete[idx].result);
  TEST_ASSERT_EQUAL_UINT32(len, chip_complete[idx].len);
}
