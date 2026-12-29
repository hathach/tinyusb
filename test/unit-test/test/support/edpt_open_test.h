/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Shared by the tests of a device driver's open function: calls it directly on a descriptor, through usbd and a mocked
// DCD, and records the endpoints it opens, in order, and the last transfer it queues outside EP0

#ifndef EDPT_OPEN_TEST_H_
#define EDPT_OPEN_TEST_H_

#include "usbd_ep0_test.h"

#define ITF_DESC(_num, _alt, _eps, _class, _subclass, _protocol) \
  9, TUSB_DESC_INTERFACE, _num, _alt, _eps, _class, _subclass, _protocol, 0
#define BULK_EP(_ep, _size)      7, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_BULK, U16_TO_U8S_LE(_size), 0
#define INTERRUPT_EP(_ep, _size) 7, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(_size), 1
#define CS_EP_DESC               5, TUSB_DESC_CS_ENDPOINT, 1, 1, 1 // extends the endpoint before it

enum { IAD_LEN = 8 }; // a template's association descriptor: usbd hands the driver the interface past it

// once per test file: the open function is called directly, so usbd asks for no descriptor
#define EDPT_OPEN_TEST_CALLBACKS                                                                              \
  uint32_t tusb_time_millis_api(void) { return 0; }                                                           \
  const uint8_t* tud_descriptor_device_cb(void) { return NULL; }                                              \
  const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return NULL; }                \
  const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {                                  \
    (void) index; (void) langid;                                                                              \
    return NULL;                                                                                              \
  }

typedef uint16_t (*driver_open_t)(uint8_t rhport, const tusb_desc_interface_t* itf_desc, uint16_t max_len);

static driver_open_t driver_open;
static uint8_t opened[8];
static unsigned opened_count;

static struct {
  uint8_t ep;
  uint16_t len;
} last_xfer;

static inline bool edpt_open_test_open(uint8_t rhport, const tusb_desc_endpoint_t* desc, int n) {
  (void) rhport; (void) n;
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(opened), opened_count);
  opened[opened_count++] = desc->bEndpointAddress;
  return true;
}

static inline bool edpt_open_test_xfer(uint8_t rhport, uint8_t ep, uint8_t* buf, uint16_t len, bool is_isr, int n) {
  (void) rhport; (void) buf; (void) is_isr; (void) n;
  if (tu_edpt_number(ep) != 0) {
    last_xfer.ep  = ep;
    last_xfer.len = len;
  }
  return true;
}

// bus reset: the drivers forget their interfaces
static inline void edpt_open_test_reset(tusb_speed_t speed) {
  dcd_event_bus_reset(RHPORT, speed, false);
  tud_task();
  opened_count = 0;
  tu_memclr(&last_xfer, sizeof(last_xfer));
}

// call from setUp()
static inline void edpt_open_test_init(driver_open_t open) {
  driver_open = open;
  ep0_test_init();
  dcd_edpt_open_StopIgnore(); // else a test that opens nothing fails: the ignored call counts as expected
  dcd_edpt_open_Stub(edpt_open_test_open);
  dcd_edpt_xfer_Stub(edpt_open_test_xfer);
  edpt_open_test_reset(TUSB_SPEED_FULL);
}

// the driver takes the whole descriptor and nothing of what follows it
static inline void expect_open(const uint8_t* desc, uint16_t len) {
  static uint8_t with_next[256]; // static: ECM keeps pointers into it until SET_INTERFACE
  const uint8_t next[] = { ITF_DESC(9, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0) };
  TEST_ASSERT_LESS_OR_EQUAL(sizeof(with_next), len + sizeof(next));
  memcpy(with_next, desc, len);
  memcpy(with_next + len, next, sizeof(next));
  TEST_ASSERT_EQUAL(len, driver_open(RHPORT, (const tusb_desc_interface_t*) desc, len));
  const unsigned count = opened_count;
  edpt_open_test_reset(tud_speed_get());
  const uint16_t max_len = (uint16_t) (len + sizeof(next));
  TEST_ASSERT_EQUAL(len, driver_open(RHPORT, (const tusb_desc_interface_t*) with_next, max_len));
  TEST_ASSERT_EQUAL(count, opened_count);
}

// refused before any endpoint is opened
static inline void expect_refused(const uint8_t* desc, uint16_t len) {
  TEST_ASSERT_EQUAL(0, driver_open(RHPORT, (const tusb_desc_interface_t*) desc, len));
  TEST_ASSERT_EQUAL(0, opened_count);
}

#define EXPECT_OPENED(...) do {                                       \
    const uint8_t _eps[] = { __VA_ARGS__ };                           \
    TEST_ASSERT_EQUAL_MESSAGE(sizeof(_eps), opened_count, "opened");  \
    TEST_ASSERT_EQUAL_HEX8_ARRAY(_eps, opened, sizeof(_eps));         \
  } while (0)

#define EXPECT_LAST_XFER(_ep, _len) do {      \
    TEST_ASSERT_EQUAL_HEX8(_ep, last_xfer.ep); \
    TEST_ASSERT_EQUAL(_len, last_xfer.len);    \
  } while (0)

#endif
