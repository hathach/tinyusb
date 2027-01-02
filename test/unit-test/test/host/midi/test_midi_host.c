/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "midi_host_test.h"
#include "desc_edpt_next_stub.h"

TEST_SOURCE_FILE("midi_host.c")
TEST_SOURCE_FILE("tusb_fifo.c")

enum {
  MIDI_DEV_ADDR = 1,
  MIDI_ITF_NUM  = 0,
  MIDI_EP_IN    = 0x81,
  MIDI_EP_OUT   = 0x01,
  MIDI_EP_SIZE  = 64,
};

#define TEST_MIDI_ITF_DESC                                                                          \
  9, TUSB_DESC_INTERFACE, MIDI_ITF_NUM, 0, 2, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_MIDI_STREAMING, 0, 0

#define TEST_MIDI_HEADER_DESC                                                                  \
  7, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_HEADER, U16_TO_U8S_LE(0x0100), U16_TO_U8S_LE(7)

// Audio-class endpoint followed by its CS endpoint with one embedded jack
#define TEST_MIDI_EP_DESC_XFER(_addr, _xfer, _size, _jack_id)                                         \
  9, TUSB_DESC_ENDPOINT, _addr, _xfer, U16_TO_U8S_LE(_size), 0, 0, 0, 5, TUSB_DESC_CS_ENDPOINT,       \
    MIDI_CS_ENDPOINT_GENERAL, 1, _jack_id

#define TEST_MIDI_EP_DESC(_addr, _jack_id) TEST_MIDI_EP_DESC_XFER(_addr, TUSB_XFER_BULK, MIDI_EP_SIZE, _jack_id)

static const uint8_t midi_itf_desc[] = {TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1),
                                        TEST_MIDI_EP_DESC(MIDI_EP_IN, 3)};

static uint8_t *rx_ep_buf; // of interface 0
static uint8_t *rx_ep_buf_1;
static uint8_t  edpt_open_count;
static uint8_t  umount_count;

//--------------------------------------------------------------------+
// Host stack functions called by midi_host.c
//--------------------------------------------------------------------+
bool tuh_edpt_open(uint8_t daddr, const tusb_desc_endpoint_t *desc_ep) {
  (void)daddr;
  (void)desc_ep;
  edpt_open_count++;
  return true;
}

void usbh_driver_set_config_complete(uint8_t dev_addr, uint8_t itf_num) {
  (void)dev_addr;
  (void)itf_num;
}

// tu_edpt_stream_read_xfer_complete() references it for device streams, a host stream never calls it
void usbd_edpt_rx_consume(uint8_t rhport, uint8_t ep_addr) {
  (void)rhport;
  (void)ep_addr;
}

bool tu_edpt_stream_init(tu_edpt_stream_t *s, bool is_host, bool is_tx, bool overwritable, void *ff_buf,
                         uint16_t ff_bufsize, uint8_t *ep_buf) {
  s->is_host = is_host;
  s->ep_buf  = ep_buf;
  if (!is_tx) {
    if (rx_ep_buf == NULL) {
      rx_ep_buf = ep_buf;
    } else {
      rx_ep_buf_1 = ep_buf;
    }
  }
  return tu_fifo_config(&s->ff, ff_buf, ff_bufsize, overwritable);
}

uint32_t tu_edpt_stream_write(tu_edpt_stream_t *s, const void *buffer, uint32_t bufsize) {
  (void)s;
  (void)buffer;
  (void)bufsize;
  return 0;
}

uint32_t tu_edpt_stream_write_xfer(tu_edpt_stream_t *s) {
  (void)s;
  return 0;
}

bool tu_edpt_stream_write_zlp_if_needed(tu_edpt_stream_t *s, uint32_t last_xferred_bytes) {
  (void)s;
  (void)last_xferred_bytes;
  return false;
}

uint32_t tu_edpt_stream_write_available(tu_edpt_stream_t *s) {
  (void)s;
  return 0;
}

uint32_t tu_edpt_stream_read(tu_edpt_stream_t *s, void *buffer, uint32_t bufsize) {
  return tu_fifo_read_n(&s->ff, buffer, (uint16_t)bufsize);
}

static uint8_t read_xfer_ep_addr;
static tuh_midi_mount_cb_t mount_data;

static uint8_t        desc_cb_jack_num;
static const uint8_t *desc_cb_jack[2];
static const uint8_t *desc_cb_header;
static const uint8_t *desc_cb_element;
void tuh_midi_descriptor_cb(uint8_t idx, const tuh_midi_descriptor_cb_t *desc_cb_data) {
  (void) idx;
  desc_cb_jack_num = desc_cb_data->jack_num;
  desc_cb_jack[0]  = desc_cb_data->desc_jack[0];
  desc_cb_jack[1]  = desc_cb_data->desc_jack[1];
  desc_cb_header   = desc_cb_data->desc_header;
  desc_cb_element  = desc_cb_data->desc_element;
}

void tuh_midi_mount_cb(uint8_t idx, const tuh_midi_mount_cb_t *mount_cb_data) {
  (void) idx;
  mount_data = *mount_cb_data;
}

void tuh_midi_umount_cb(uint8_t idx) {
  (void) idx;
  umount_count++;
}

uint32_t tu_edpt_stream_read_xfer(tu_edpt_stream_t *s) {
  read_xfer_ep_addr = s->ep_addr;
  return 0;
}

//--------------------------------------------------------------------+
// Helper
//--------------------------------------------------------------------+
static void receive_packets(const uint8_t *data, uint16_t len) {
  memcpy(rx_ep_buf, data, len);
  TEST_ASSERT_TRUE(midih_xfer_cb(MIDI_DEV_ADDR, MIDI_EP_IN, XFER_RESULT_SUCCESS, len));
}

//--------------------------------------------------------------------+
// Tests
//--------------------------------------------------------------------+
void setUp(void) {
  rx_ep_buf    = NULL;
  umount_count = 0;
  TEST_ASSERT_TRUE(midih_init());
  TEST_ASSERT_NOT_NULL(rx_ep_buf);
  TEST_ASSERT_EQUAL(sizeof(midi_itf_desc),
                    midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)midi_itf_desc, sizeof(midi_itf_desc)));
  TEST_ASSERT_TRUE(midih_set_config(MIDI_DEV_ADDR, MIDI_ITF_NUM));
}

void tearDown(void) {
  midih_close(MIDI_DEV_ADDR);
}

// tuh_edpt_open() bounds only bulk to _midi_epbuf: a larger interrupt endpoint is rejected before it is opened
void test_open_rejects_interrupt_packet_size_over_ep_buffer(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC,
    TEST_MIDI_EP_DESC_XFER(MIDI_EP_IN, TUSB_XFER_INTERRUPT, TUH_EPSIZE_BULK_MAX + 1, 3),
    TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1)};

  edpt_open_count = 0;
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, edpt_open_count);
}

// An endpoint descriptor shorter than sizeof(tusb_desc_endpoint_t) (7 bytes) is rejected, not read past its bLength
void test_open_rejects_short_endpoint(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC,
    4, TUSB_DESC_ENDPOINT, MIDI_EP_OUT, TUSB_XFER_BULK,
    5, TUSB_DESC_CS_ENDPOINT, MIDI_CS_ENDPOINT_GENERAL, 1, 1};

  edpt_open_count = 0;
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, edpt_open_count);
}

// A CS endpoint descriptor without bNumEmbMIDIJack is rejected, not read past its bLength
void test_open_rejects_short_cs_endpoint(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC,
    9, TUSB_DESC_ENDPOINT, MIDI_EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(MIDI_EP_SIZE), 0, 0, 0,
    3, TUSB_DESC_CS_ENDPOINT, MIDI_CS_ENDPOINT_GENERAL};

  edpt_open_count = 0;
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, edpt_open_count);
}

// A CS interface descriptor too short for a subtype ends the walk, and is not counted in the length. It ends the array,
// so without the check the subtype read is out of bounds, which also fails this test in the ASan build (asan.yml).
void test_open_stops_at_cs_interface_without_subtype(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3),
    2, TUSB_DESC_CS_INTERFACE};

  desc_cb_header = NULL;
  TEST_ASSERT_EQUAL(sizeof(desc) - 2, midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_PTR(desc + 9, desc_cb_header);
}

// Jack descriptors too short for bJackType and bJackID are not handed to the application. The kept jacks are a 6-byte
// IN jack and a 7-byte OUT jack with no input pins, the shortest each can be.
void test_open_skips_short_jacks(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC,
    5, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_IN_JACK, MIDI_JACK_EMBEDDED, 2,
    6, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_IN_JACK, MIDI_JACK_EMBEDDED, 1, 0,
    3, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_IN_JACK,
    TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3),
    3, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_OUT_JACK,
    7, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_OUT_JACK, MIDI_JACK_EMBEDDED, 3, 0, 0};

  desc_cb_jack_num = 0xff;
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(2, desc_cb_jack_num);
  TEST_ASSERT_EQUAL_PTR(desc + 9 + 7 + 5, desc_cb_jack[0]);
  TEST_ASSERT_EQUAL_PTR(desc + sizeof(desc) - 7, desc_cb_jack[1]);
}

// A header descriptor too short for bcdMSC and wTotalLength is not handed to the application
void test_open_skips_short_header(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC,
    6, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_HEADER, U16_TO_U8S_LE(0x0100), 0,
    TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3)};

  desc_cb_header = NULL;
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_PTR(desc + 9, desc_cb_header);
}

// An element descriptor is 10 + 2*bNrInputPins + bElCapsSize bytes with bElCapsSize >= 1. The kept one is the shortest
// it can be (no input pins, 11 bytes). The skipped ones are too short to hold bNrInputPins, too short with no input
// pins, and too short for the two input pins they declare.
void test_open_skips_short_elements(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC,
    11, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 1, 0, 1, 0, 0, 1, 0x01, 0,
    4, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 2,
    10, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 3, 0, 1, 0, 0, 1, 0x01,
    13, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 4, 2, 1, 1, 2, 1, 1, 0, 0, 1,
    11, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 5, 0, 1, 0, 0, 2, 0x01, 0, // bElCapsSize 2 needs 12 bytes
    11, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 6, 0, 1, 0, 0, 0, 0x01, 0, // bElCapsSize 0
    TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3)};

  desc_cb_element = NULL;
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_EQUAL_PTR(desc + 9 + 7, desc_cb_element);
}

// Element descriptors that end the array: one too short to hold bNrInputPins, one too short for the input pin it
// declares. Without the bNrInputPins check, reading bNrInputPins or bElCapsSize is out of bounds, which fails these
// tests in the ASan build (asan.yml).
void test_open_skips_element_without_input_pin_count(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3),
    4, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 1};

  desc_cb_element = NULL;
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_NULL(desc_cb_element);
}

void test_open_skips_element_shorter_than_its_input_pins(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3),
    5, TUSB_DESC_CS_INTERFACE, MIDI_CS_INTERFACE_ELEMENT, 1, 1};

  desc_cb_element = NULL;
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_NULL(desc_cb_element);
}

// An interface rejected after its IN endpoint opened leaves the slot free: the next interface given that slot must
// not read from the rejected one's IN endpoint
void test_open_rejected_after_in_leaves_no_stale_rx(void) {
  midih_close(MIDI_DEV_ADDR);

  static const uint8_t rejected[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_IN, 3),
    TEST_MIDI_EP_DESC_XFER(MIDI_EP_OUT, TUSB_XFER_INTERRUPT, TUH_EPSIZE_BULK_MAX + 1, 1)};
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)rejected, sizeof(rejected)));

  static const uint8_t out_only[] = {
    9, TUSB_DESC_INTERFACE, MIDI_ITF_NUM, 0, 1, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_MIDI_STREAMING, 0, 0,
    TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1)};
  TEST_ASSERT_EQUAL(sizeof(out_only),
                    midih_open(0, MIDI_DEV_ADDR + 1, (const tusb_desc_interface_t *)out_only, sizeof(out_only)));
  TEST_ASSERT_EQUAL(0, tuh_midi_itf_get_index(MIDI_DEV_ADDR + 1, MIDI_ITF_NUM)); // the rejected open left its slot free

  read_xfer_ep_addr = 0xff;
  TEST_ASSERT_TRUE(midih_set_config(MIDI_DEV_ADDR + 1, MIDI_ITF_NUM));
  TEST_ASSERT_EQUAL_HEX8(0, read_xfer_ep_addr);

  // nor report the rejected interface's IN cables
  TEST_ASSERT_EQUAL(0, mount_data.rx_cable_count);
  TEST_ASSERT_EQUAL(1, mount_data.tx_cable_count);
  midih_close(MIDI_DEV_ADDR + 1);
}

// usbh closes the drivers of a device whose configuration failed to parse: an interface the application never got
// tuh_midi_mount_cb() for gets no tuh_midi_umount_cb(), and its slot is still freed
void test_close_unmounted_interface_skips_umount_cb(void) {
  midih_close(MIDI_DEV_ADDR);
  TEST_ASSERT_EQUAL(1, umount_count);

  TEST_ASSERT_EQUAL(sizeof(midi_itf_desc),
                    midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)midi_itf_desc, sizeof(midi_itf_desc)));
  midih_close(MIDI_DEV_ADDR);
  TEST_ASSERT_EQUAL(1, umount_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_midi_itf_get_index(MIDI_DEV_ADDR, MIDI_ITF_NUM));
}

// A message larger than the room left in the buffer must stay in the FIFO, not be written past bufsize
void test_stream_read_stays_within_bufsize(void) {
  const uint8_t packets[] = {
    0x0C, 0xC0, 0x05, 0x00, // program change, 2 bytes
    0x09, 0x90, 0x3C, 0x7F, // note on, 3 bytes
  };
  receive_packets(packets, sizeof(packets));

  uint8_t buf[8];
  memset(buf, 0xAA, sizeof(buf));
  uint8_t cable_num = 0xFF;

  TEST_ASSERT_EQUAL(2, tuh_midi_stream_read(0, &cable_num, buf, 4));
  TEST_ASSERT_EQUAL(0, cable_num);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0xC0, 0x05}), buf, 2);
  TEST_ASSERT_EACH_EQUAL_HEX8(0xAA, buf + 2, sizeof(buf) - 2);

  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, 4));
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0x90, 0x3C, 0x7F}), buf, 3);
  TEST_ASSERT_EACH_EQUAL_HEX8(0xAA, buf + 4, sizeof(buf) - 4);

  TEST_ASSERT_EQUAL(0, tuh_midi_read_available(0));
}

// Audio Control, then a 3-byte interface descriptor ahead of the MIDI Streaming one. Read as a full one, its
// bInterfaceClass and bInterfaceSubClass would be the next descriptor's bInterfaceNumber 1 (TUSB_CLASS_AUDIO) and
// bAlternateSetting 0 (not MIDI Streaming), so a walk reading them would skip it and accept the function.
static const uint8_t midi_short_itf_desc[] = {
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_CONTROL, 0, 0,
  9, TUSB_DESC_CS_INTERFACE, AUDIO10_CS_AC_INTERFACE_HEADER, U16_TO_U8S_LE(0x0100), U16_TO_U8S_LE(9), 1, 1,
  3, TUSB_DESC_INTERFACE, 0,
  9, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_MIDI_STREAMING, 0, 0,
  TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3)
};

// A short interface descriptor ends the walk past Audio Control and is rejected, not read past its bLength
void test_short_interface_after_audio_control_is_rejected(void) {
  midih_close(MIDI_DEV_ADDR); // free the slot setUp took
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR + 1, (const tusb_desc_interface_t *) midi_short_itf_desc,
                                  sizeof(midi_short_itf_desc)));
}

#define MIDI_AC_DESC \
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_CONTROL, 0, 0, \
  9, TUSB_DESC_CS_INTERFACE, AUDIO10_CS_AC_INTERFACE_HEADER, U16_TO_U8S_LE(0x0100), U16_TO_U8S_LE(9), 1, 1
#define MIDI_AS_DESC(_alt) 9, TUSB_DESC_INTERFACE, 1, _alt, 0, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_STREAMING, 0, 0
#define MIDI_MS_DESC \
  9, TUSB_DESC_INTERFACE, 2, 0, 2, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_MIDI_STREAMING, 0, 0, \
  TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1), TEST_MIDI_EP_DESC(MIDI_EP_IN, 3)

// Both settings of an Audio Streaming interface are passed over, and it counts once: the function is found by its first
// interface
void test_audio_streaming_before_midi_streaming_is_skipped(void) {
  static const uint8_t desc[] = { MIDI_AC_DESC, MIDI_AS_DESC(0), MIDI_AS_DESC(1), MIDI_MS_DESC };
  midih_close(MIDI_DEV_ADDR); // free the slot setUp took
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, tuh_midi_itf_get_index(MIDI_DEV_ADDR, 0));
}

// An association starts another function: its MIDI Streaming interface does not belong to this Audio Control
void test_midi_streaming_of_next_function_is_not_taken(void) {
  static const uint8_t desc[] = {
    MIDI_AC_DESC, MIDI_AS_DESC(0), 8, TUSB_DESC_INTERFACE_ASSOCIATION, 2, 1, TUSB_CLASS_AUDIO, 0, 0, 0, MIDI_MS_DESC
  };
  midih_close(MIDI_DEV_ADDR); // free the slot setUp took
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
}

// An Audio Control interface that ends the span is rejected. Its bLength is past the minimum, so max_len passes the
// size check ahead of the walk. The result is the same with or without the bound check: only AddressSanitizer
// (ceedling --mixin=asan.yml) sees the read past the array.
static const uint8_t midi_ac_only_desc[] = {
  28, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_CONTROL, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

void test_audio_control_ending_the_span_is_rejected(void) {
  midih_close(MIDI_DEV_ADDR); // free the slot setUp took
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR + 1, (const tusb_desc_interface_t *) midi_ac_only_desc,
                                  sizeof(midi_ac_only_desc)));
}

// A CS descriptor too short for a subtype after the Audio Control interface is rejected. Like the test above, only
// AddressSanitizer sees the subtype read past the array.
static const uint8_t midi_ac_short_cs_desc[] = {
  26, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_AUDIO, AUDIO_SUBCLASS_CONTROL, 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  2, TUSB_DESC_CS_INTERFACE,
};

void test_audio_control_short_cs_header_is_rejected(void) {
  midih_close(MIDI_DEV_ADDR); // free the slot setUp took
  TEST_ASSERT_EQUAL(0, midih_open(0, MIDI_DEV_ADDR + 1, (const tusb_desc_interface_t *) midi_ac_short_cs_desc,
                                  sizeof(midi_ac_short_cs_desc)));
}

// IN endpoint with two embedded jacks: cables 0 and 1
static void open_two_rx_cables(void) {
  midih_close(MIDI_DEV_ADDR);
  static const uint8_t desc[] = {
    TEST_MIDI_ITF_DESC, TEST_MIDI_HEADER_DESC, TEST_MIDI_EP_DESC(MIDI_EP_OUT, 1),
    9, TUSB_DESC_ENDPOINT, MIDI_EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(MIDI_EP_SIZE), 0, 0, 0,
    6, TUSB_DESC_CS_ENDPOINT, MIDI_CS_ENDPOINT_GENERAL, 2, 3, 4};
  TEST_ASSERT_EQUAL(sizeof(desc), midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)desc, sizeof(desc)));
  TEST_ASSERT_TRUE(midih_set_config(MIDI_DEV_ADDR, MIDI_ITF_NUM));
  TEST_ASSERT_EQUAL(2, mount_data.rx_cable_count);
}

// A discarded packet must not let the read run on into another cable's packet: each read returns one cable's bytes
void test_stream_read_discard_keeps_cable_boundary(void) {
  open_two_rx_cables();
  const uint8_t packets[] = {
    0x09, 0x90, 0x3C, 0x7F, // cable 0 note on
    0x0F, 0x10, 0x20, 0x30, // cable 0 data byte outside SysEx: discarded
    0x19, 0x91, 0x40, 0x7F, // cable 1 note on
  };
  receive_packets(packets, sizeof(packets));

  uint8_t buf[16];
  uint8_t cable_num = 0xFF;
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL(0, cable_num);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0x90, 0x3C, 0x7F}), buf, 3);

  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL(1, cable_num);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0x91, 0x40, 0x7F}), buf, 3);
  TEST_ASSERT_EQUAL(0, tuh_midi_read_available(0));
}

// A packet on a cable the device does not have is discarded; with nothing read yet, the next packet sets the cable
void test_stream_read_discards_out_of_range_cable(void) {
  open_two_rx_cables();
  const uint8_t packets[] = {
    0x09, 0x90, 0x3C, 0x7F, // cable 0 note on
    0x59, 0x92, 0x01, 0x02, // cable 5: none
    0x19, 0x91, 0x40, 0x7F, // cable 1 note on
  };
  receive_packets(packets, sizeof(packets));

  uint8_t buf[16];
  uint8_t cable_num = 0xFF;
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL(0, cable_num);
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL(1, cable_num);
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0x91, 0x40, 0x7F}), buf, 3);
  TEST_ASSERT_EQUAL(0, tuh_midi_read_available(0));
}

// A buffer too small for a full event must not consume one from the FIFO
void test_stream_read_rejects_buffer_smaller_than_event(void) {
  const uint8_t packet[] = {0x09, 0x90, 0x3C, 0x7F};
  receive_packets(packet, sizeof(packet));

  uint8_t buf[2];
  uint8_t cable_num = 0;
  TEST_ASSERT_EQUAL(0, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL(sizeof(packet), tuh_midi_read_available(0));
}

static const uint8_t sysex_start[]    = {0x04, 0xF0, 0x01, 0x02};
static const uint8_t sysex_continue[] = {0x04, 0x03, 0x04, 0x05};

// SysEx open on one interface must not make another's stray data bytes part of a message, nor its end close it
void test_stream_read_sysex_is_per_interface(void) {
  TEST_ASSERT_EQUAL(sizeof(midi_itf_desc), midih_open(0, MIDI_DEV_ADDR + 1, (const tusb_desc_interface_t *)midi_itf_desc,
                                                      sizeof(midi_itf_desc)));
  uint8_t buf[8];
  uint8_t cable_num;
  receive_packets(sysex_start, sizeof(sysex_start));
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));

  const uint8_t stray_then_note[] = {
    0x04, 0x03, 0x04, 0x05, // data bytes with no SysEx open here: discarded
    0x09, 0x90, 0x3C, 0x7F, // note on, which ends a SysEx
  };
  memcpy(rx_ep_buf_1, stray_then_note, sizeof(stray_then_note));
  TEST_ASSERT_TRUE(midih_xfer_cb(MIDI_DEV_ADDR + 1, MIDI_EP_IN, XFER_RESULT_SUCCESS, sizeof(stray_then_note)));
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(1, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0x90, 0x3C, 0x7F}), buf, 3);

  receive_packets(sysex_continue, sizeof(sysex_continue));
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL_HEX8_ARRAY(((const uint8_t[]){0x03, 0x04, 0x05}), buf, 3);
}

void test_stream_read_sysex_ends_at_close(void) {
  uint8_t buf[8];
  uint8_t cable_num;
  receive_packets(sysex_start, sizeof(sysex_start));
  TEST_ASSERT_EQUAL(3, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));

  midih_close(MIDI_DEV_ADDR);
  TEST_ASSERT_EQUAL(sizeof(midi_itf_desc),
                    midih_open(0, MIDI_DEV_ADDR, (const tusb_desc_interface_t *)midi_itf_desc, sizeof(midi_itf_desc)));
  receive_packets(sysex_continue, sizeof(sysex_continue));
  TEST_ASSERT_EQUAL(0, tuh_midi_stream_read(0, &cable_num, buf, sizeof(buf)));
}
