/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include "unity.h"

#include "tusb_option.h"
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")
TEST_SOURCE_FILE("usbd_control.c")
TEST_SOURCE_FILE("dfu_rt_device.c")

#include "mock_dcd.h"
#include "usbd_ep0_test.h"

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_DFU_RT_DESC_LEN)
#define DETACH_TIMEOUT_MS 1000 // wDetachTimeOut
#define DESC_CONFIG(_attr) { \
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, CONFIG_TOTAL_LEN, 0, 100), \
  TUD_DFU_RT_DESCRIPTOR(0, 0, _attr, DETACH_TIMEOUT_MS, 64) }

static const uint8_t desc_config_will_detach[] = DESC_CONFIG(DFU_ATTR_CAN_DOWNLOAD | DFU_ATTR_WILL_DETACH);
static const uint8_t desc_config_host_reset[]  = DESC_CONFIG(DFU_ATTR_CAN_DOWNLOAD);
// non-compliant: a DFU runtime interface without its functional descriptor
static const uint8_t desc_config_no_functional[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 9, 0, 100),
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUD_DFU_APP_CLASS, TUD_DFU_APP_SUBCLASS, DFU_PROTOCOL_RT, 0 };
// malformed: too short to hold wDetachTimeOut, though it starts with a bitWillDetach
static const uint8_t desc_config_short_functional[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 9 + 3, 0, 100),
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUD_DFU_APP_CLASS, TUD_DFU_APP_SUBCLASS, DFU_PROTOCOL_RT, 0,
  3, TUSB_DESC_FUNCTIONAL, DFU_ATTR_WILL_DETACH };
// ends before bcdDFUVersion, which the driver does not read
static const uint8_t desc_config_no_version[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 9 + 7, 0, 100),
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUD_DFU_APP_CLASS, TUD_DFU_APP_SUBCLASS, DFU_PROTOCOL_RT, 0,
  7, TUSB_DESC_FUNCTIONAL, DFU_ATTR_CAN_DOWNLOAD, U16_TO_U8S_LE(DETACH_TIMEOUT_MS), U16_TO_U8S_LE(64) };
static const uint8_t* desc_config;

static uint32_t now_ms;
uint32_t tusb_time_millis_api(void) { return now_ms; }
const uint8_t* tud_descriptor_device_cb(void) { return NULL; }
const uint8_t* tud_descriptor_configuration_cb(uint8_t index) { (void) index; return desc_config; }
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid) { (void) index; (void) langid; return NULL; }

static const char* case_str(size_t i) {
  static char str[16];
  snprintf(str, sizeof(str), "case %u", (unsigned) i);
  return str;
}

static unsigned reboot_count;
static bool reboot_reenters; // the callback runs tud_task() with another bus reset queued
void tud_dfu_runtime_reboot_to_dfu_cb(void) {
  reboot_count++;
  if (reboot_reenters) {
    reboot_reenters = false;
    host_bus_reset();
  }
}

static const tusb_control_request_t req_getstate = { .bmRequestType = 0xA1, .bRequest = DFU_REQUEST_GETSTATE, .wLength = 1 };

static uint8_t host_get_state(void) {
  host_setup_ok(&req_getstate);
  const uint8_t state = host_complete_ep0(EP_CTRL_IN, 1)->data[0];
  host_complete_ep0(EP_CTRL_OUT, 0);
  return state;
}

static uint8_t host_get_status_state(void) {
  const tusb_control_request_t req = { .bmRequestType = 0xA1, .bRequest = DFU_REQUEST_GETSTATUS,
                                       .wLength = sizeof(dfu_status_response_t) };
  host_setup_ok(&req);
  const ep0_xfer_t* x = host_complete_ep0(EP_CTRL_IN, sizeof(dfu_status_response_t));
  const uint8_t state = ((const dfu_status_response_t*) x->data)->bState;
  host_complete_ep0(EP_CTRL_OUT, 0);
  return state;
}

static const tusb_control_request_t req_detach = { .bmRequestType = 0x21, .bRequest = DFU_REQUEST_DETACH,
                                                   .wValue = DETACH_TIMEOUT_MS };

static void host_detach(uint16_t timeout_ms) {
  tusb_control_request_t req = req_detach;
  req.wValue = timeout_ms;
  host_no_data(&req);
}

// queued only: the caller runs tud_task()
static void queue_unplug(void) {
  const dcd_event_t evt = { .rhport = RHPORT, .event_id = DCD_EVENT_UNPLUGGED };
  dcd_event_handler(&evt, false);
}

static void open_device(const uint8_t* config) {
  ep0_count = ep0_cursor = 0;
  desc_config = config;
  host_bus_reset();
  host_set_config(1);
  reboot_count = 0;
}

void setUp(void) {
  ep0_test_init();
  reboot_reenters = false;
  now_ms = UINT32_MAX - 100; // the detach timers below run across the wrap
}

void tearDown(void) {}

void test_will_detach_invokes_after_status_stage(void) {
  open_device(desc_config_will_detach);
  TEST_ASSERT_EQUAL(APP_IDLE, host_get_status_state());

  host_setup_ok(&req_detach);
  TEST_ASSERT_EQUAL(0, reboot_count); // status stage not done yet
  host_complete_ep0(EP_CTRL_IN, 0);
  TEST_ASSERT_EQUAL(1, reboot_count);
  TEST_ASSERT_EQUAL(APP_DETACH, host_get_status_state());

  host_bus_reset();
  TEST_ASSERT_EQUAL(1, reboot_count);
}

void test_host_reset_invokes_on_bus_reset_once(void) {
  open_device(desc_config_host_reset);
  host_no_data(&req_detach);
  TEST_ASSERT_EQUAL(0, reboot_count);
  TEST_ASSERT_EQUAL(APP_DETACH, host_get_state());
  TEST_ASSERT_EQUAL(APP_DETACH, host_get_status_state());

  // a DCD reporting both reset edges
  dcd_event_t evt = { .rhport = RHPORT, .event_id = DCD_EVENT_BUS_RESET_START };
  dcd_event_handler(&evt, false);
  dcd_event_bus_reset(RHPORT, TUSB_SPEED_FULL, false);
  tud_task();
  TEST_ASSERT_EQUAL(1, reboot_count);

  host_set_config(1);
  TEST_ASSERT_EQUAL(APP_IDLE, host_get_state());
}

// the detach is consumed before the callback, so a callback that runs tud_task() over another reset is not re-entered
void test_host_reset_callback_running_tud_task_invokes_once(void) {
  open_device(desc_config_host_reset);
  host_no_data(&req_detach);
  reboot_reenters = true;
  host_bus_reset();
  TEST_ASSERT_FALSE(reboot_reenters);
  TEST_ASSERT_EQUAL(1, reboot_count);
}

// The detach is armed on receipt of the request, so without bitWillDetach it does not matter whether the DCD reports
// the status stage's completion before or after the bus reset. With it the host must not reset: a reset reported first
// cancels the detach.
void test_status_complete_and_bus_reset_in_either_order(void) {
  const struct { const uint8_t* config; bool reset_first; unsigned invoked; } cases[] = {
    { desc_config_host_reset, false, 1 }, { desc_config_host_reset, true, 1 },
    { desc_config_will_detach, false, 1 }, { desc_config_will_detach, true, 0 },
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    open_device(cases[i].config);
    host_setup_ok(&req_detach);
    if (cases[i].reset_first) dcd_event_bus_reset(RHPORT, TUSB_SPEED_FULL, false);
    dcd_event_xfer_complete(RHPORT, EP_CTRL_IN, 0, XFER_RESULT_SUCCESS, false);
    if (!cases[i].reset_first) dcd_event_bus_reset(RHPORT, TUSB_SPEED_FULL, false);
    tud_task();
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].invoked, reboot_count, case_str(i));
    host_bus_reset();
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].invoked, reboot_count, case_str(i));
  }
}

static void unplug(void) { queue_unplug(); tud_task(); }
static void deconfigure(void) { host_set_config(0); }
static void repeat_config(void) { host_set_config(1); }

// bitWillDetach clear: usbd calls the driver's reset() for a bus reset, an unplug and a configuration change alike, so
// each invokes the callback once, within the timeout only
void test_host_reset_events(void) {
  const struct { void (*event)(void); uint32_t elapsed; unsigned invoked, after_reset; } cases[] = {
    { host_bus_reset, 0, 1, 1 },
    { host_bus_reset, DETACH_TIMEOUT_MS, 1, 1 },
    { host_bus_reset, DETACH_TIMEOUT_MS + 1, 0, 0 },
    { unplug, DETACH_TIMEOUT_MS, 1, 1 },
    { unplug, DETACH_TIMEOUT_MS + 1, 0, 0 },
    { deconfigure, DETACH_TIMEOUT_MS, 1, 1 },
    { deconfigure, DETACH_TIMEOUT_MS + 1, 0, 0 },
    { repeat_config, DETACH_TIMEOUT_MS, 0, 1 }, // already active: no reset(), the detach stays pending
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    open_device(desc_config_host_reset);
    host_bus_reset(); // no detach pending
    host_set_config(1);
    host_no_data(&req_detach);
    TEST_ASSERT_EQUAL_MESSAGE(0, reboot_count, case_str(i));
    now_ms += cases[i].elapsed;
    cases[i].event();
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].invoked, reboot_count, case_str(i));
    host_bus_reset();
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].after_reset, reboot_count, case_str(i));
  }
}

void test_timeout_returns_to_app_idle(void) {
  open_device(desc_config_host_reset);
  host_no_data(&req_detach);
  now_ms += DETACH_TIMEOUT_MS + 1;
  TEST_ASSERT_EQUAL(APP_IDLE, host_get_state());
  TEST_ASSERT_EQUAL(APP_IDLE, host_get_status_state());

  host_no_data(&req_detach); // accepted again
  TEST_ASSERT_EQUAL(APP_DETACH, host_get_status_state());
}

// DFU 1.1 Table 4.2: the host may shorten the device's timeout, not extend it. TinyUSB treats wTimeout 0 as a request to
// use wDetachTimeOut.
void test_request_timeout_only_shortens(void) {
  const struct { uint16_t request, effective; } cases[] = {
    { 10, 10 }, { DETACH_TIMEOUT_MS + 1, DETACH_TIMEOUT_MS }, { UINT16_MAX, DETACH_TIMEOUT_MS },
    { 0, DETACH_TIMEOUT_MS },
  };
  open_device(desc_config_host_reset);
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    host_detach(cases[i].request);
    now_ms += cases[i].effective;
    TEST_ASSERT_EQUAL(APP_DETACH, host_get_state());
    now_ms++;
    TEST_ASSERT_EQUAL(APP_IDLE, host_get_state());
  }
}

// the status stage may be served after the timeout; bitWillDetach has no timer to miss
void test_will_detach_invokes_whatever_the_timeout(void) {
  open_device(desc_config_will_detach);
  host_setup_ok(&req_detach);
  now_ms += DETACH_TIMEOUT_MS + 1;
  host_complete_ep0(EP_CTRL_IN, 0);
  TEST_ASSERT_EQUAL(1, reboot_count);
}

// a functional descriptor that is missing or too short sets neither bitWillDetach nor a timeout, and leaves none behind
// from the previous configuration
void test_functional_missing_or_short(void) {
  const uint8_t* const configs[] = { desc_config_no_functional, desc_config_short_functional };
  for (size_t i = 0; i < TU_ARRAY_SIZE(configs); i++) {
    open_device(desc_config_will_detach);
    open_device(configs[i]);
    host_no_data(&req_detach);
    TEST_ASSERT_EQUAL_MESSAGE(0, reboot_count, case_str(i));
    now_ms++;
    host_bus_reset();
    TEST_ASSERT_EQUAL_MESSAGE(0, reboot_count, case_str(i));
  }
}

void test_functional_without_version(void) {
  open_device(desc_config_no_version);
  host_no_data(&req_detach);
  now_ms += DETACH_TIMEOUT_MS;
  host_bus_reset();
  TEST_ASSERT_EQUAL(1, reboot_count);
}

void test_will_detach_unplug_and_deconfigure_do_not_invoke_again(void) {
  open_device(desc_config_will_detach);
  host_no_data(&req_detach);
  TEST_ASSERT_EQUAL(1, reboot_count);
  host_set_config(0);
  queue_unplug();
  tud_task();
  TEST_ASSERT_EQUAL(1, reboot_count);
}

// DFU 1.1 A.2.2: in appDETACH any DFU request other than an IN GETSTATUS or GETSTATE, a second DETACH included, stalls
// and returns to appIDLE, cancelling the detach
void test_other_request_cancels_detach(void) {
  open_device(desc_config_host_reset);
  const tusb_control_request_t requests[] = {
    { .bmRequestType = 0x21, .bRequest = DFU_REQUEST_ABORT },
    { .bmRequestType = 0x21, .bRequest = DFU_REQUEST_GETSTATUS },
    { .bmRequestType = 0x21, .bRequest = DFU_REQUEST_GETSTATE },
    { .bmRequestType = 0xA1, .bRequest = DFU_REQUEST_DETACH },
    { .bmRequestType = 0x21, .bRequest = DFU_REQUEST_DETACH, .wValue = DETACH_TIMEOUT_MS },
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(requests); i++) {
    host_no_data(&req_detach);
    TEST_ASSERT_EQUAL(APP_DETACH, host_get_state());
    host_setup_stalled(&requests[i]);
    TEST_ASSERT_EQUAL(APP_IDLE, host_get_state());
  }
  host_bus_reset();
  TEST_ASSERT_EQUAL(0, reboot_count);
}
