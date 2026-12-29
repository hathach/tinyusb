/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Shared by the test_ss_burst suites, which build usbd and the vendor class for a bursting SuperSpeed DCD, a SuperSpeed
// DCD without bursts and a USB2 one. Each test file defines SS_BURST_TEST_FIXTURE before including this header; the
// generated runner includes it without and gets nothing.
#ifndef TUSB_SS_BURST_TEST_H_
#define TUSB_SS_BURST_TEST_H_

#ifdef SS_BURST_TEST_FIXTURE

#include "usbd_ep0_test.h"

enum { EP_OUT = 0x01, EP_IN = 0x81, ITF_LEN = 9, EP_LEN = 7, COMP_LEN = 6, SS_EP_LEN = EP_LEN + COMP_LEN };

#define CONFIG(_itfs_len) TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + (_itfs_len), 0, 100)
#define VENDOR_ITF(_alt, _eps) ITF_LEN, TUSB_DESC_INTERFACE, 0, _alt, _eps, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0
#define COMP(_burst) COMP_LEN, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, _burst, 0, 0, 0
#define SS_EP(_ep, _xfer, _mps, _burst) \
  EP_LEN, TUSB_DESC_ENDPOINT, _ep, _xfer, U16_TO_U8S_LE(_mps), 1, COMP(_burst)

static const uint8_t* active_config;
static unsigned config_cb_count;

// packets per burst of each endpoint opened, as the DCD reads it
static struct {
  uint8_t ep_addr;
  uint8_t burst;
} opened[16];
static unsigned opened_count;

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) {
  (void) index;
  config_cb_count++;
  return active_config;
}

static bool stub_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t* desc_ep, int n) {
  (void) rhport; (void) n;
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(opened), opened_count);
  opened[opened_count].ep_addr = desc_ep->bEndpointAddress;
  opened[opened_count].burst = usbd_edpt_ss_burst_packets(desc_ep);
  opened_count++;
  return true;
}

static bool stub_edpt_xfer(uint8_t rhport, uint8_t ep, uint8_t* buf, uint16_t len, bool in_isr, int n) {
  return tu_edpt_number(ep) != 0 || ep0_test_edpt_xfer(rhport, ep, buf, len, in_isr, n);
}

static void stub_edpt_stall(uint8_t rhport, uint8_t ep, int n) {
  if (tu_edpt_number(ep) == 0) {
    ep0_test_edpt_stall(rhport, ep, n);
  }
}

static void connect(tusb_speed_t speed) {
  dcd_event_bus_reset(RHPORT, speed, false);
  tud_task();
}

static void ss_burst_test_init(tusb_speed_t speed) {
  ep0_test_init();
  dcd_edpt_open_StopIgnore(); // else a test that opens nothing fails: the ignored call counts as expected
  dcd_edpt_open_Stub(stub_edpt_open);
  dcd_edpt_close_Ignore();
  dcd_edpt_clear_stall_Ignore();
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  dcd_edpt_xfer_Stub(stub_edpt_xfer);
  dcd_edpt_stall_Stub(stub_edpt_stall);
  opened_count = 0;
  connect(speed);
}

static void set_config(const uint8_t* desc, bool accepted) {
  static const tusb_control_request_t req = { .bRequest = TUSB_REQ_SET_CONFIGURATION, .wValue = 1 };
  host_set_config(0);
  active_config = desc;
  opened_count = 0;
  config_cb_count = 0;
  if (accepted) {
    host_no_data(&req);
  } else {
    host_setup_stalled(&req);
  }
  TEST_ASSERT_EQUAL(accepted, tud_mounted());
}

// alternate setting 1 reuses alternate setting 0's endpoint, with another burst
static void check_vendor_alt(uint8_t ep_addr, uint8_t xfer, uint16_t mps, uint8_t burst0, uint8_t burst1, bool accepted) {
  const uint8_t desc[] = {
    CONFIG(2 * (ITF_LEN + SS_EP_LEN)),
    VENDOR_ITF(0, 1), SS_EP(ep_addr, xfer, mps, burst0),
    VENDOR_ITF(1, 1), SS_EP(ep_addr, xfer, mps, burst1),
  };
  set_config(desc, accepted);
  TEST_ASSERT_EQUAL(1, opened_count);
}

// whether alternate settings of an endpoint opened once may have different bursts
static void check_alts_with_different_bursts(uint16_t bulk_mps, bool accepted) {
  check_vendor_alt(EP_OUT, TUSB_XFER_BULK, bulk_mps, 3, 0, accepted);
  check_vendor_alt(EP_IN, TUSB_XFER_BULK, bulk_mps, 0, 3, accepted);
  check_vendor_alt(EP_OUT, TUSB_XFER_INTERRUPT, 1024, 0, 1, accepted);
  check_vendor_alt(EP_IN, TUSB_XFER_INTERRUPT, 1024, 1, 0, accepted);
}

#endif // SS_BURST_TEST_FIXTURE

#endif
