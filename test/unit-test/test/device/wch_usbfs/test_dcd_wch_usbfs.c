/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself, against RAM registers (test/support/fake_vendor/ch32v20x.h).
#include "../../../../../src/portable/wch/usbfs/dcd_wch_usbfs.c"

enum { RHPORT = 0, EP_OUT = 2, EP_IN = 0x82, MPS = 64 };

USBFSD_TypeDef test_usbfsd;

static uint8_t buf[MPS];
static unsigned xfer_events;
static unsigned suspend_events;
static unsigned resume_events;
static uint8_t setup_tagid; // of the last SETUP event

void NVIC_EnableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void NVIC_DisableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  if (event->event_id == DCD_EVENT_XFER_COMPLETE) {
    xfer_events++;
  } else if (event->event_id == DCD_EVENT_SUSPEND) {
    suspend_events++;
  } else if (event->event_id == DCD_EVENT_RESUME) {
    resume_events++;
  } else if (event->event_id == DCD_EVENT_SETUP_RECEIVED) {
    setup_tagid = event->setup_tagid;
  }
}

static void open_bulk(uint8_t ep_addr) {
  const tusb_desc_endpoint_t desc = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = ep_addr,
    .bmAttributes     = {.xfer = TUSB_XFER_BULK},
    .wMaxPacketSize   = MPS,
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, &desc));
}

static void open_bulk_out(void) {
  open_bulk(EP_OUT);
}

static void interrupt(uint8_t flag, uint8_t status, uint8_t rx_len) {
  USBOTG_FS->INT_FG = flag;
  USBOTG_FS->INT_ST = status;
  USBOTG_FS->RX_LEN = rx_len;
  dcd_int_handler(RHPORT);
}

static void expect_out_response(uint8_t res) {
  TEST_ASSERT_EQUAL_HEX8(res, USBOTG_FS->UEP2_RX_CTRL & USBFS_EP_R_RES_MASK);
}

static void expect_in_response(uint8_t res) {
  TEST_ASSERT_EQUAL_HEX8(res, USBOTG_FS->UEP2_TX_CTRL & USBFS_EP_T_RES_MASK);
}

static void receive_setup(uint8_t bmRequestType, uint16_t wLength) {
  const tusb_control_request_t request = {.bmRequestType = bmRequestType, .bRequest = 1, .wLength = wLength};
  memcpy(ep_out_buf(0), &request, sizeof(request));
  interrupt(USBFS_INT_FG_TRANSFER, PID_SETUP << 4, 8);
  USBOTG_FS->INT_FG = 0; // write 1 to clear on the hardware
}

static void set_configuration_received(void) {
  const tusb_control_request_t request = {.bmRequestType = 0x00, .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 2};
  memcpy(ep_out_buf(0), &request, sizeof(request));
  interrupt(USBFS_INT_FG_TRANSFER, PID_SETUP << 4, sizeof(request));
  USBOTG_FS->INT_FG = 0; // write 1 to clear on the hardware
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
}

static void expect_out_not_armed(void) {
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  expect_out_response(USBFS_EP_R_RES_NAK);
  interrupt(USBFS_INT_FG_TRANSFER, USBFS_INT_ST_TOG_OK | (PID_OUT << 4) | EP_OUT, MPS);
  TEST_ASSERT_EQUAL(0, xfer_events);
}

void setUp(void) {
  memset(&test_usbfsd, 0, sizeof(test_usbfsd));
  memset(&data, 0, sizeof(data));
  xfer_events = 0;
  suspend_events = 0;
  resume_events = 0;
  TEST_ASSERT_TRUE(dcd_init(RHPORT, NULL));
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// A transfer armed before a bus reset or a configuration change is dropped by it, and one a class arms before the
// endpoint's next open is dropped by that open, or a clear-halt lets the host write into its buffer.
//--------------------------------------------------------------------+
void test_bus_reset_drops_armed_transfers(void) {
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0); // gives EP0 its packet size
  open_bulk_out();
  open_bulk(EP_IN);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, MPS, false));
  receive_setup(0xC0, MPS);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, MPS, false));
  TEST_ASSERT_TRUE(data.xfer[0][TUSB_DIR_IN].valid);
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0);
  TEST_ASSERT_FALSE(data.xfer[0][TUSB_DIR_IN].valid);
  interrupt(USBFS_INT_FG_TRANSFER, (PID_IN << 4) | 2, 0);
  interrupt(USBFS_INT_FG_TRANSFER, PID_IN << 4, 0);
  expect_out_not_armed();
}

void test_close_all_drops_armed_transfers(void) {
  open_bulk_out();
  open_bulk(EP_IN);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, MPS, false));
  dcd_edpt_close_all(RHPORT);
  expect_out_response(USBFS_EP_R_RES_NAK);
  expect_in_response(USBFS_EP_T_RES_NAK);
  interrupt(USBFS_INT_FG_TRANSFER, (PID_IN << 4) | 2, 0);
  expect_out_not_armed();
}

// SET_CONFIGURATION is host-to-device, so an armed IN is parked when the close runs: its status stage must not send it
void test_close_all_drops_parked_in_and_keeps_ep0(void) {
  open_bulk(EP_IN);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, MPS, false));
  set_configuration_received();
  expect_in_response(USBFS_EP_T_RES_NAK);

  dcd_edpt_close_all(RHPORT);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, NULL, 0, false));
  interrupt(USBFS_INT_FG_TRANSFER, PID_IN << 4, 0);
  TEST_ASSERT_EQUAL(1, xfer_events); // the status stage
  expect_in_response(USBFS_EP_T_RES_NAK);

  open_bulk(EP_IN);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, MPS, false));
  expect_in_response(USBFS_EP_T_RES_ACK);
}

// the reset releases the hold: a parked IN must be dropped first
void test_bus_reset_drops_parked_in(void) {
  open_bulk(EP_IN);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_IN, buf, MPS, false));
  set_configuration_received();
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0);
  interrupt(USBFS_INT_FG_TRANSFER, (PID_IN << 4) | 2, 0);
  TEST_ASSERT_EQUAL(0, xfer_events);
  dcd_edpt_clear_stall(RHPORT, EP_IN);
  expect_in_response(USBFS_EP_T_RES_NAK);
}

// nothing of an endpoint's previous configuration survives the reset, only EP0 is ready for the next SETUP
void test_bus_reset_clears_endpoint_state(void) {
  open_bulk_out();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  TEST_ASSERT_TRUE(dcd_edpt_iso_alloc(RHPORT, EP_IN, MPS));
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0);

  TEST_ASSERT_EACH_EQUAL_HEX8(0, data.isochronous, sizeof(data.isochronous));
  TEST_ASSERT_EACH_EQUAL_HEX8(0, data.xfer[1], sizeof(data.xfer) - sizeof(data.xfer[0]));
  TEST_ASSERT_EQUAL(64, data.xfer[0][TUSB_DIR_OUT].max_size);
  TEST_ASSERT_EQUAL(64, data.xfer[0][TUSB_DIR_IN].max_size);
}

void test_open_drops_receive_armed_after_close_all(void) {
  open_bulk_out();
  dcd_edpt_close_all(RHPORT);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  open_bulk_out();
  expect_out_not_armed();
}

// a receive armed after the open survives the clear-halt: the class considers it submitted
void test_clear_stall_keeps_receive_armed_after_open(void) {
  open_bulk_out();
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, buf, MPS, false));
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  expect_out_response(USBFS_EP_R_RES_ACK);
  interrupt(USBFS_INT_FG_TRANSFER, USBFS_INT_ST_TOG_OK | (PID_OUT << 4) | EP_OUT, MPS);
  TEST_ASSERT_EQUAL(1, xfer_events);
}

// one interrupt flag serves both, the bus status tells them apart
void test_suspend_then_resume(void) {
  USBOTG_FS->MIS_ST = USBFS_MIS_ST_SUSPEND;
  interrupt(USBFS_INT_FG_SUSPEND, 0, 0);
  TEST_ASSERT_EQUAL(1, suspend_events);
  TEST_ASSERT_EQUAL(0, resume_events);

  USBOTG_FS->MIS_ST = 0;
  interrupt(USBFS_INT_FG_SUSPEND, 0, 0);
  TEST_ASSERT_EQUAL(1, suspend_events);
  TEST_ASSERT_EQUAL(1, resume_events);
}

//--------------------------------------------------------------------+
// EP0 arms and stalls of a control transfer that a newer SETUP superseded are dropped (#4065)
//--------------------------------------------------------------------+
static void expect_ep0_response(uint8_t rx, uint8_t tx) {
  TEST_ASSERT_EQUAL_HEX8(rx, USBOTG_FS->UEP0_RX_CTRL & USBFS_EP_R_RES_MASK);
  TEST_ASSERT_EQUAL_HEX8(tx, USBOTG_FS->UEP0_TX_CTRL & USBFS_EP_T_RES_MASK);
}

static void stall_ep0(void) {
  dcd_edpt_stall(RHPORT, 0x00);
  dcd_edpt_stall(RHPORT, 0x80);
}

void test_ep0_stall_of_served_setup(void) {
  receive_setup(0xC0, 8);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  stall_ep0();
  expect_ep0_response(USBFS_EP_R_RES_STALL, USBFS_EP_T_RES_STALL);
}

void test_ep0_stall_of_superseded_setup_is_dropped(void) {
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0); // gives EP0 its packet size
  receive_setup(0xC0, 8);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  receive_setup(0xC0, 8);
  stall_ep0();
  expect_ep0_response(USBFS_EP_R_RES_NAK, USBFS_EP_T_RES_NAK);

  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, buf, 8, false));
  expect_ep0_response(USBFS_EP_R_RES_NAK, USBFS_EP_T_RES_ACK);
  TEST_ASSERT_EQUAL(8, EP_TX_LEN(0));
}

// the late status stage of a request without data must not go out as the data of the newer read
void test_ep0_arm_of_superseded_setup_is_dropped(void) {
  receive_setup(0x40, 0);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  receive_setup(0xC0, 8);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, 0x80, NULL, 0, false));
  expect_ep0_response(USBFS_EP_R_RES_NAK, USBFS_EP_T_RES_NAK);
}

void test_ep0_stall_with_setup_pending_is_dropped(void) {
  receive_setup(0xC0, 8);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  USBOTG_FS->INT_FG = USBFS_INT_FG_TRANSFER;
  USBOTG_FS->INT_ST = PID_SETUP << 4;
  stall_ep0();
  expect_ep0_response(USBFS_EP_R_RES_NAK, USBFS_EP_T_RES_NAK);
}

void test_ep0_address_of_superseded_setup_is_not_taken(void) {
  const tusb_control_request_t set_address = {.bRequest = TUSB_REQ_SET_ADDRESS, .wValue = 5};
  receive_setup(0x00, 0);
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
  dcd_edpt0_status_complete(RHPORT, &set_address);
  TEST_ASSERT_EQUAL(5, USBOTG_FS->DEV_ADDR);

  interrupt(USBFS_INT_FG_BUS_RST, 0, 0);
  TEST_ASSERT_EQUAL(0, USBOTG_FS->DEV_ADDR);
  dcd_edpt0_status_complete(RHPORT, &set_address);
  TEST_ASSERT_EQUAL(0, USBOTG_FS->DEV_ADDR);
}

void test_ep0_setup_before_bus_reset_is_not_served(void) {
  receive_setup(0xC0, 8);
  interrupt(USBFS_INT_FG_BUS_RST, 0, 0);
  TEST_ASSERT_FALSE(dcd_edpt0_setup_begin(RHPORT, setup_tagid));
}
