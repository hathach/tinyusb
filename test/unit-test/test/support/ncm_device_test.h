/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */
#ifndef TUSB_NCM_DEVICE_TEST_H_
#define TUSB_NCM_DEVICE_TEST_H_

#include "unity.h"

#include "device/usbd_pvt.h"
#include "class/net/ncm.h"
#include "class/net/net_device.h"
#include "desc_edpt_next_stub.h"

// The usbd stubs shared by the NCM device tests; each suite keeps its own tud_network_recv_cb(). Each test file defines
// NCM_DEVICE_TEST_FIXTURE before including this header; the generated runner includes it without and gets only the
// declarations above.
#ifdef NCM_DEVICE_TEST_FIXTURE

enum { ITF_NUM = 0, EP_NOTIF = 0x81, EP_OUT = 0x02, EP_IN = 0x82 };

static uint8_t *out_buf;     // buffer of the armed OUT transfer
static uint8_t  in_count;    // IN transfers queued
static uint16_t in_len;      // length of the last one
static void    *control_buf; // buffer of the control data stage

uint8_t tud_network_mac_address[6];

// the common pair parse, tested in test_tu_desc_edpt_pair_parse: linking tusb.c would need the rest of usbd and the DCD.
// TUD_CDC_NCM_DESCRIPTOR lists IN first
const uint8_t *tu_desc_edpt_pair_parse(const uint8_t *p_desc, const uint8_t *desc_end, uint8_t ep_count,
                                       uint8_t xfer_type, const tusb_desc_endpoint_t **ep_out,
                                       const tusb_desc_endpoint_t **ep_in) {
  (void) desc_end;
  TEST_ASSERT_EQUAL(2, ep_count);
  TEST_ASSERT_EQUAL(TUSB_XFER_BULK, xfer_type);
  *ep_in  = (const tusb_desc_endpoint_t *) p_desc;
  *ep_out = (const tusb_desc_endpoint_t *) tu_desc_next(p_desc);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, (*ep_in)->bEndpointAddress);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, (*ep_out)->bEndpointAddress);
  return tu_desc_next(*ep_out);
}

bool usbd_edpt_open(uint8_t rhport, const tusb_desc_endpoint_t *desc_ep) {
  (void) rhport;
  (void) desc_ep;
  return true;
}

bool usbd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, bool is_isr) {
  (void) rhport;
  (void) is_isr;
  if (ep_addr == EP_OUT) {
    out_buf = buffer;
  } else if (ep_addr == EP_IN) {
    in_count++;
    in_len = total_bytes;
  }
  return true;
}

bool usbd_edpt_busy(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  (void) ep_addr;
  return false;
}

bool usbd_defer_func(osal_task_func_t func, void *param, bool in_isr) {
  (void) func;
  (void) param;
  (void) in_isr;
  return true;
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
}

void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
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
  (void) len;
  control_buf = buffer;
  return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg) {
  (void) dst;
  (void) ref;
  return arg;
}

// open the function and select the data alternate setting, which arms the first free receive NTB
static void activate(void) {
  const uint8_t desc[] = {TUD_CDC_NCM_DESCRIPTOR(ITF_NUM, 0, 0, EP_NOTIF, 64, EP_OUT, EP_IN, 512, CFG_TUD_NET_MTU, 1, 0)};
  // skip the IAD: usbd hands the driver the control interface
  const uint8_t *itf = desc + 8;
  TEST_ASSERT_NOT_EQUAL(0, netd_open(0, (const tusb_desc_interface_t *) itf, (uint16_t) (sizeof(desc) - 8)));

  const tusb_control_request_t set_itf = {
    .bmRequestType_bit = {.recipient = TUSB_REQ_RCPT_INTERFACE, .type = TUSB_REQ_TYPE_STANDARD, .direction = TUSB_DIR_OUT},
    .bRequest          = TUSB_REQ_SET_INTERFACE,
    .wValue            = 1,
    .wIndex            = ITF_NUM + 1,
    .wLength           = 0,
  };
  TEST_ASSERT_TRUE(netd_control_xfer_cb(0, CONTROL_STAGE_SETUP, &set_itf));
}

#endif // NCM_DEVICE_TEST_FIXTURE

#endif
