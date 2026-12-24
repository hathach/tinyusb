/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// UMP Stream Configuration Notify through the RAM endpoint buffer path: each IN transfer copies its bytes out of the
// TX FIFO when it starts, so an application that keeps writing refills the FIFO while the transfer is on the bus.

#include <string.h>

#include "unity.h"

#include "tusb.h"
#include "usbd.h"
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("midi2_device.c")
TEST_SOURCE_FILE("tusb_fifo.c")

#include "mock_dcd.h"
#include "midi2_device_test.h"

MIDI2_TEST_CALLBACKS

TU_VERIFY_STATIC(!CFG_TUD_EDPT_DEDICATED_HWFIFO, "IN data goes through the RAM endpoint buffer");

enum {
  STREAM_CONFIG_REQUEST = 0x005,
  STREAM_CONFIG_NOTIFY  = 0x006,
};

static uint8_t* rx_buf; // where the host's OUT data lands
static uint8_t  tx_data[TUD_EPSIZE_BULK_MAX]; // copy of the queued IN transfer
static uint16_t tx_len; // bytes of that IN transfer, 0 when none is queued

static bool stub_edpt_xfer(uint8_t port, uint8_t ep_addr, uint8_t* buffer, uint16_t total_bytes, bool is_isr,
                           int cmock_num_calls) {
  (void) port;
  (void) is_isr;
  (void) cmock_num_calls;
  if (ep_addr == EDPT_MIDI2_OUT) {
    rx_buf = buffer;
  } else if (ep_addr == EDPT_MIDI2_IN) {
    TEST_ASSERT_EQUAL(0, tx_len);
    TEST_ASSERT_TRUE(total_bytes <= sizeof(tx_data));
    memcpy(tx_data, buffer, total_bytes);
    tx_len = total_bytes;
  }
  return true;
}

static void send_request(uint8_t type, uint8_t request, uint16_t value, uint16_t index) {
  const tusb_control_request_t req = {.bmRequestType = type, .bRequest = request, .wValue = value, .wIndex = index};
  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  tud_task();
}

static void select_alt1(void) {
  rx_buf = NULL;
  tx_len = 0;
  send_request(0x00, TUSB_REQ_SET_CONFIGURATION, 1, 0);
  send_request(0x01, TUSB_REQ_SET_INTERFACE, 1, ITF_MIDI2_STREAMING);
  TEST_ASSERT_EQUAL(1, tud_midi2_alt_setting());
  TEST_ASSERT_NOT_NULL(rx_buf);
}

static void host_send_ump(const uint32_t words[4]) {
  memcpy(rx_buf, words, 16);
  dcd_event_xfer_complete(rhport, EDPT_MIDI2_OUT, 16, XFER_RESULT_SUCCESS, false);
  tud_task();
}

// The application writes until the TX FIFO is full, as a device streaming at full rate does
static void app_fill_tx_fifo(void) {
  const uint32_t utility = 0x00000000; // MT 0 NOOP, one word
  while (tud_midi2_n_ump_write(0, &utility, 1) == 1) {}
}

// The host takes the queued IN transfer; returns whether it held a Stream Configuration Notify for `protocol`
static bool host_receive_config_notify(uint8_t protocol) {
  TEST_ASSERT_NOT_EQUAL(0, tx_len);
  const uint16_t len = tx_len;
  bool found = false;
  for (uint16_t i = 0; i < len; i += 4) {
    uint32_t w;
    memcpy(&w, &tx_data[i], 4);
    found |= (w >> 28) == 0xF && ((w >> 16) & 0x3FF) == STREAM_CONFIG_NOTIFY && ((w >> 8) & 0xFF) == protocol;
  }
  tx_len = 0;
  dcd_event_xfer_complete(rhport, EDPT_MIDI2_IN, len, XFER_RESULT_SUCCESS, false);
  tud_task();
  return found;
}

void setUp(void) {
  midi2_test_init();
  dcd_edpt_xfer_Stub(stub_edpt_xfer);
  dcd_edpt_xfer_fifo_IgnoreAndReturn(true);
  dcd_edpt_open_IgnoreAndReturn(true);
  // SET_INTERFACE aborts both endpoints: a DCD without dcd_edpt_abort_xfer() falls back to stall + clear-stall
  dcd_edpt_abort_xfer_IgnoreAndReturn(false);
  dcd_edpt_stall_Ignore();
  dcd_edpt_clear_stall_Ignore();
}

void tearDown(void) {}

// The Notify for a Stream Configuration Request that arrived with the TX FIFO full is sent, even though the
// application refills the FIFO after every IN transfer
void test_config_notify_with_tx_fifo_kept_full(void) {
  select_alt1();

  app_fill_tx_fifo();
  TEST_ASSERT_NOT_EQUAL(0, tx_len);

  const uint32_t request[4] = {(0xFu << 28) | (STREAM_CONFIG_REQUEST << 16) | (MIDI_PROTOCOL_MIDI1 << 8), 0, 0, 0};
  host_send_ump(request);
  TEST_ASSERT_TRUE(tud_midi2_negotiated());
  TEST_ASSERT_EQUAL(MIDI_PROTOCOL_MIDI1, tud_midi2_protocol());

  bool notified = false;
  for (uint8_t i = 0; i < 8 && tx_len != 0 && !notified; i++) {
    notified = host_receive_config_notify(MIDI_PROTOCOL_MIDI1);
    app_fill_tx_fifo();
  }
  TEST_ASSERT_TRUE(notified);
}
