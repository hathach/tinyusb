/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef TUSB_ECM_RNDIS_DEVICE_TEST_H_
#define TUSB_ECM_RNDIS_DEVICE_TEST_H_

#include "unity.h"

#include "device/usbd_pvt.h"
#include "class/net/net_device.h"

// The usbd stubs shared by the ECM/RNDIS device tests. Each test file defines
// ECM_RNDIS_DEVICE_TEST_FIXTURE before including this header; the generated
// runner includes it without and gets only the declarations above.
#ifdef ECM_RNDIS_DEVICE_TEST_FIXTURE

enum { ITF_NUM = 0, EP_NOTIF = 0x81, EP_OUT = 0x02, EP_IN = 0x82 };

static uint8_t claim_count;
static uint8_t claim_ep;
static uint8_t xfer_count;
static uint8_t xfer_ep;
static uint16_t xfer_len;

uint8_t tud_network_mac_address[6];

bool usbd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_ep) {
  (void) rhport;
  (void) desc_ep;
  return true;
}

bool usbd_open_edpt_pair(uint8_t rhport, const uint8_t *p_desc, const uint8_t *desc_end, uint8_t ep_count,
                         uint8_t xfer_type, uint8_t *ep_out, uint8_t *ep_in) {
  (void) rhport;
  (void) p_desc;
  (void) desc_end;
  (void) ep_count;
  (void) xfer_type;
  *ep_out = EP_OUT;
  *ep_in  = EP_IN;
  return true;
}

bool usbd_edpt_claim(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  claim_count++;
  claim_ep = ep_addr;
  return true;
}

bool usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  (void) rhport;
  (void) buffer;
  (void) is_isr;
  xfer_count++;
  xfer_ep  = ep_addr;
  xfer_len = total_bytes;
  return true;
}

tusb_speed_t tud_speed_get(void) {
  return TUSB_SPEED_HIGH;
}

bool tud_control_status(uint8_t rhport, const tusb_control_request_t *request) {
  (void) rhport;
  (void) request;
  return true;
}

bool tud_control_xfer(uint8_t rhport, const tusb_control_request_t *request, void *buffer, uint16_t len) {
  (void) rhport;
  (void) request;
  (void) buffer;
  (void) len;
  return true;
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
  (void) src;
  (void) size;
  return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg) {
  (void) dst;
  (void) ref;
  return arg;
}

void rndis_class_set_handler(uint8_t *data, int size) {
  (void) data;
  (void) size;
}

static void reset_recorders(void) {
  claim_count = 0;
  claim_ep    = 0;
  xfer_count  = 0;
  xfer_ep     = 0;
  xfer_len    = 0;
}

#endif // ECM_RNDIS_DEVICE_TEST_FIXTURE

#endif
