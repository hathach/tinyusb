/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Adafruit Industries
 * SPDX-License-Identifier: MIT
 */
// tud_video_entity_control_xfer_cb() (#1983) through the real usbd: the host reads and writes a control of an
// extension unit that is longer than one EP0 packet.
#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("video_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

enum { EP_NOTIF = 0x81 };
enum { ID_CAMERA = 1, ID_XU = 3, ID_NONE = 9 };
enum { XU_CONTROL = 1, XU_CONTROL_LEN = CFG_TUD_ENDPOINT0_BUFSIZE + 36, XU_CONTROL_MAX = 100 };

// a VideoControl interface with a notification endpoint and one without; UVC 1.5 Table 3-10 for the extension unit
#define XU_DESC_LEN    26
#define ENTITIES_LEN   (TUD_VIDEO_DESC_CAMERA_TERM_LEN + XU_DESC_LEN)
#define NOTIF_DESC_LEN 12 // endpoint and class-specific endpoint descriptor
#define VC_DESC_LEN    (TUD_VIDEO_DESC_STD_VC_LEN + TUD_VIDEO_DESC_CS_VC_LEN + ENTITIES_LEN)
#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + 2 * VC_DESC_LEN + NOTIF_DESC_LEN)
#define VC_DESCRIPTOR(_itf, _num_ep) \
  TUD_VIDEO_DESC_STD_VC(_itf, _num_ep, 0), \
  TUD_VIDEO_DESC_CS_VC_LEN, TUSB_DESC_CS_INTERFACE, VIDEO_CS_ITF_VC_HEADER, U16_TO_U8S_LE(VIDEO_BCD_1_50), \
  U16_TO_U8S_LE(TUD_VIDEO_DESC_CS_VC_LEN + ENTITIES_LEN), U32_TO_U8S_LE(27000000), 0, \
  TUD_VIDEO_DESC_CAMERA_TERM(ID_CAMERA, 0, 0, 0, 0, 0, 0), \
  XU_DESC_LEN, TUSB_DESC_CS_INTERFACE, VIDEO_CS_ITF_VC_EXTENSION_UNIT, ID_XU, \
  0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 1, 1, ID_CAMERA, 1, 0x01, 0

static const uint8_t desc_config[] = {
  TUD_CONFIG_DESCRIPTOR(1, 2, 0, CONFIG_TOTAL_LEN, 0, 100),
  VC_DESCRIPTOR(0, 1),
  7, TUSB_DESC_ENDPOINT, EP_NOTIF, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(16), 10,
  5, TUSB_DESC_CS_ENDPOINT, VIDEO_CS_EP_INTERRUPT, U16_TO_U8S_LE(16),
  VC_DESCRIPTOR(1, 0),
};
TU_VERIFY_STATIC(sizeof(desc_config) == CONFIG_TOTAL_LEN, "descriptor length");

uint32_t tusb_time_millis_api(void) { return 0; }
const uint8_t *tud_descriptor_device_cb(void) { return NULL; }
const uint8_t *tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_config; }
const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static uint8_t  value[XU_CONTROL_LEN];
static uint8_t  xfer_buf[XU_CONTROL_LEN];
static unsigned calls[CONTROL_STAGE_ACK + 1];
static int      ack_result;
static uint8_t  host_itf; // the VideoControl interface the host addresses
static unsigned last_ctl_idx;

int tud_video_entity_control_xfer_cb(uint8_t rhport, uint8_t stage, uint_fast8_t ctl_idx,
                                     tusb_control_request_t const *request) {
  last_ctl_idx = ctl_idx;
  calls[stage]++;
  if (stage == CONTROL_STAGE_ACK) {
    return ack_result;
  }
  if (tu_u16_high(request->wIndex) != ID_XU || tu_u16_high(request->wValue) != XU_CONTROL) {
    return VIDEO_ERROR_INVALID_CONTROL;
  }
  if (stage == CONTROL_STAGE_DATA) {
    if (request->bRequest == VIDEO_REQUEST_SET_CUR) {
      if (xfer_buf[0] > XU_CONTROL_MAX) {
        return VIDEO_ERROR_OUT_OF_RANGE;
      }
      memcpy(value, xfer_buf, sizeof(value));
    }
    return VIDEO_ERROR_NONE;
  }

  uint16_t len = sizeof(value);
  switch (request->bRequest) {
    case VIDEO_REQUEST_GET_CUR: memcpy(xfer_buf, value, sizeof(value)); break;
    case VIDEO_REQUEST_SET_CUR:
      if (request->wLength != sizeof(value)) {
        return VIDEO_ERROR_UNKNOWN;
      }
      break;
    case VIDEO_REQUEST_GET_LEN: tu_unaligned_write16(xfer_buf, tu_htole16(XU_CONTROL_LEN)); len = 2; break;
    case VIDEO_REQUEST_GET_INFO: xfer_buf[0] = 0x03; len = 1; break;
    default: return VIDEO_ERROR_INVALID_REQUEST;
  }
  return tud_control_xfer(rhport, request, xfer_buf, len) ? VIDEO_ERROR_NONE : VIDEO_ERROR_UNKNOWN;
}

// the buffer usbd receives the next OUT packet into
static uint8_t *out_buf;

static bool edpt_xfer(uint8_t rhport, uint8_t ep, uint8_t *buf, uint16_t len, bool is_isr, int n) {
  if (ep == EP_CTRL_OUT && len) {
    out_buf = buf;
  }
  return ep0_test_edpt_xfer(rhport, ep, buf, len, is_isr, n);
}

static tusb_control_request_t entity_request(uint8_t bRequest, uint8_t entity, uint8_t selector, uint16_t len) {
  return (tusb_control_request_t) {.bmRequestType = (bRequest & VIDEO_REQUEST_GET_MASK) ? 0xA1 : 0x21,
                                   .bRequest      = bRequest,
                                   .wValue        = (uint16_t) (selector << 8),
                                   .wIndex        = (uint16_t) (entity << 8 | host_itf),
                                   .wLength       = len};
}

static void host_get(uint8_t bRequest, uint8_t entity, uint8_t selector, uint8_t *data, uint16_t len) {
  const tusb_control_request_t request = entity_request(bRequest, entity, selector, len);
  host_setup_ok(&request);
  for (uint16_t ofs = 0; ofs < len;) {
    const uint16_t xact = TU_MIN(len - ofs, CFG_TUD_ENDPOINT0_BUFSIZE);
    memcpy(data + ofs, host_complete_ep0(EP_CTRL_IN, xact)->data, xact);
    ofs += xact;
  }
  host_complete_ep0(EP_CTRL_OUT, 0);
}

static void host_set_data(const uint8_t *data, uint16_t len) {
  const tusb_control_request_t request = entity_request(VIDEO_REQUEST_SET_CUR, ID_XU, XU_CONTROL, len);
  host_setup_ok(&request);
  for (uint16_t ofs = 0; ofs < len;) {
    const uint16_t xact = TU_MIN(len - ofs, CFG_TUD_ENDPOINT0_BUFSIZE);
    memcpy(out_buf, data + ofs, xact);
    host_complete_ep0(EP_CTRL_OUT, xact);
    ofs += xact;
  }
}

static uint8_t host_error_code(void) {
  uint8_t code = 0xEE;
  host_get(VIDEO_REQUEST_GET_CUR, 0, VIDEO_VC_CTL_REQUEST_ERROR_CODE, &code, 1);
  return code;
}

static void assert_refused(uint8_t bRequest, uint8_t entity, uint8_t selector, uint16_t len, uint8_t error) {
  const tusb_control_request_t request = entity_request(bRequest, entity, selector, len);
  const unsigned queued = ep0_count;
  host_setup_stalled(&request);
  TEST_ASSERT_EQUAL(queued, ep0_count); // no data stage
  TEST_ASSERT_EQUAL_UINT8(error, host_error_code());
}

static void assert_calls(unsigned setup, unsigned data, unsigned ack) {
  TEST_ASSERT_EQUAL(setup, calls[CONTROL_STAGE_SETUP]);
  TEST_ASSERT_EQUAL(data, calls[CONTROL_STAGE_DATA]);
  TEST_ASSERT_EQUAL(ack, calls[CONTROL_STAGE_ACK]);
}

void setUp(void) {
  ep0_test_init();
  dcd_edpt_xfer_Stub(edpt_xfer);
  host_bus_reset();
  host_set_config(1);
  for (uint16_t i = 0; i < sizeof(value); ++i) {
    value[i] = (uint8_t) i;
  }
  memset(calls, 0, sizeof(calls));
  ack_result = VIDEO_ERROR_NONE;
  host_itf   = 0;
}

void tearDown(void) {}

void test_entity_cb_get_longer_than_a_packet(void) {
  uint8_t data[XU_CONTROL_LEN];
  host_get(VIDEO_REQUEST_GET_CUR, ID_XU, XU_CONTROL, data, sizeof(data));
  TEST_ASSERT_EQUAL_UINT8_ARRAY(value, data, sizeof(data));
  assert_calls(1, 1, 1);
}

void test_entity_cb_get_len_and_info(void) {
  uint8_t data[2];
  host_get(VIDEO_REQUEST_GET_LEN, ID_XU, XU_CONTROL, data, 2);
  TEST_ASSERT_EQUAL(XU_CONTROL_LEN, tu_le16toh(tu_unaligned_read16(data)));
  host_get(VIDEO_REQUEST_GET_INFO, ID_XU, XU_CONTROL, data, 1);
  TEST_ASSERT_EQUAL_HEX8(0x03, data[0]);
}

void test_entity_cb_set_longer_than_a_packet(void) {
  uint8_t data[XU_CONTROL_LEN];
  for (uint16_t i = 0; i < sizeof(data); ++i) {
    data[i] = (uint8_t) (XU_CONTROL_MAX - i);
  }
  host_set_data(data, sizeof(data));
  host_complete_ep0(EP_CTRL_IN, 0);
  TEST_ASSERT_FALSE(ep0_stalled);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(data, value, sizeof(data));
  assert_calls(1, 1, 1);
  TEST_ASSERT_EQUAL_UINT8(VIDEO_ERROR_NONE, host_error_code());
}

// the value can still be refused once it is there; reading the error code clears it
void test_entity_cb_refusal_in_data_stage(void) {
  const uint8_t data[XU_CONTROL_LEN] = {XU_CONTROL_MAX + 1};
  const unsigned queued = ep0_count;
  host_set_data(data, sizeof(data));
  TEST_ASSERT_TRUE(ep0_stalled);
  TEST_ASSERT_EQUAL(queued + 2, ep0_count); // two data packets, no status stage
  ep0_stalled = false;
  assert_calls(1, 1, 0);
  TEST_ASSERT_EQUAL_UINT8(1, value[1]);
  TEST_ASSERT_EQUAL_UINT8(VIDEO_ERROR_OUT_OF_RANGE, host_error_code());
  TEST_ASSERT_EQUAL_UINT8(VIDEO_ERROR_NONE, host_error_code());
}

void test_entity_cb_refusal_in_setup_stage(void) {
  assert_refused(VIDEO_REQUEST_GET_CUR, ID_CAMERA, 2, 1, VIDEO_ERROR_INVALID_CONTROL);
  assert_refused(VIDEO_REQUEST_GET_CUR, ID_XU, 2, 1, VIDEO_ERROR_INVALID_CONTROL);
  assert_refused(VIDEO_REQUEST_GET_MIN, ID_XU, XU_CONTROL, XU_CONTROL_LEN, VIDEO_ERROR_INVALID_REQUEST);
  assert_calls(3, 0, 0);
}

void test_entity_cb_set_with_wrong_length_is_refused(void) {
  assert_refused(VIDEO_REQUEST_SET_CUR, ID_XU, XU_CONTROL, 0, VIDEO_ERROR_UNKNOWN);
  assert_refused(VIDEO_REQUEST_SET_CUR, ID_XU, XU_CONTROL, XU_CONTROL_LEN + 1, VIDEO_ERROR_UNKNOWN);
  assert_calls(2, 0, 0);
}

// each video function reports its own index and keeps its own error code
void test_entity_cb_second_function(void) {
  const tusb_control_request_t request0 = entity_request(VIDEO_REQUEST_GET_CUR, ID_XU, 2, 1);
  host_setup_stalled(&request0);
  TEST_ASSERT_EQUAL(0, last_ctl_idx);

  host_itf = 1;
  uint8_t info;
  host_get(VIDEO_REQUEST_GET_INFO, ID_XU, XU_CONTROL, &info, 1);
  TEST_ASSERT_EQUAL(1, last_ctl_idx);
  assert_refused(VIDEO_REQUEST_GET_MIN, ID_XU, XU_CONTROL, XU_CONTROL_LEN, VIDEO_ERROR_INVALID_REQUEST);

  host_itf = 0;
  TEST_ASSERT_EQUAL_UINT8(VIDEO_ERROR_INVALID_CONTROL, host_error_code());
}

// the request has completed, so an error is neither stored nor stalls the next one
void test_entity_cb_ack_result_is_ignored(void) {
  uint8_t info;
  ack_result = VIDEO_ERROR_UNKNOWN;
  host_get(VIDEO_REQUEST_GET_INFO, ID_XU, XU_CONTROL, &info, 1);
  assert_calls(1, 1, 1);
  TEST_ASSERT_EQUAL_UINT8(VIDEO_ERROR_NONE, host_error_code());
}

void test_entity_cb_is_for_units_and_terminals_only(void) {
  assert_refused(VIDEO_REQUEST_GET_CUR, ID_NONE, XU_CONTROL, 1, VIDEO_ERROR_INVALID_UNIT);

  uint8_t info;
  host_get(VIDEO_REQUEST_GET_INFO, 0, VIDEO_VC_CTL_VIDEO_POWER_MODE, &info, 1);

  tusb_control_request_t request = entity_request(VIDEO_REQUEST_GET_CUR, ID_XU, XU_CONTROL, 1);
  request.bmRequestType = 0x21; // the wrong direction
  host_setup_stalled(&request);

  request = entity_request(VIDEO_REQUEST_GET_CUR, ID_XU, XU_CONTROL, 1);
  request.bmRequestType = 0xA2; // to the notification endpoint
  request.wIndex        = EP_NOTIF;
  host_setup_stalled(&request);

  assert_calls(0, 0, 0);
}
