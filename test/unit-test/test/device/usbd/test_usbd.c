/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2019, Ha Thach (tinyusb.org)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "unity.h"

// Files to test
#include "osal/osal.h"
#include "tusb_fifo.h"
#include "tusb.h"
#include "usbd.h"
#include "common/tusb_private.h"
#include "device/usbd_pvt.h"
TEST_SOURCE_FILE("usbd.c")

// Mock File
#include "mock_dcd.h"
#include "mock_msc_device.h"

//--------------------------------------------------------------------+
// MACRO TYPEDEF CONSTANT ENUM DECLARATION
//--------------------------------------------------------------------+

uint32_t tusb_time_millis_api(void) {
  return 0;
}

enum
{
  EDPT_CTRL_OUT = 0x00,
  EDPT_CTRL_IN  = 0x80
};

uint8_t const rhport = 0;

tusb_desc_device_t const data_desc_device =
{
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,

    // Use Interface Association Descriptor (IAD) for CDC
    // As required by USB Specs IAD's subclass must be common class (2) and protocol must be IAD (1)
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,

    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,

    .idVendor           = 0xCafe,
    .idProduct          = 0xCafe,
    .bcdDevice          = 0x0100,

    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,

    .bNumConfigurations = 0x01
};

uint8_t const data_desc_configuration[] =
{
  // Config number, interface count, string index, total length, attribute, power in mA
  TUD_CONFIG_DESCRIPTOR(1, 0, 0, TUD_CONFIG_DESC_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
};

tusb_control_request_t const req_get_desc_device =
{
  .bmRequestType = 0x80,
  .bRequest = TUSB_REQ_GET_DESCRIPTOR,
  .wValue = (TUSB_DESC_DEVICE << 8),
  .wIndex = 0x0000,
  .wLength = 64
};

static void switch_to_superspeed(void);
static void switch_to_highspeed(void);

tusb_control_request_t const req_get_desc_configuration =
{
  .bmRequestType = 0x80,
  .bRequest = TUSB_REQ_GET_DESCRIPTOR,
  .wValue = (TUSB_DESC_CONFIGURATION << 8),
  .wIndex = 0x0000,
  .wLength = 256
};

// Vendor OUT control request (direction OUT, type Vendor, recipient Device), 8-byte data stage
tusb_control_request_t const req_vendor_out =
{
  .bmRequestType = 0x40,
  .bRequest = 0x01,
  .wValue = 0x0000,
  .wIndex = 0x0000,
  .wLength = 8
};

uint8_t const* desc_device;
uint8_t const* desc_configuration;

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+
uint8_t const * tud_descriptor_device_cb(void) {
  return desc_device;
}

uint8_t const * tud_descriptor_configuration_cb(uint8_t index) {
  return desc_configuration;
}

uint16_t const* tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void) langid;

  return NULL;
}

// Backing buffer for the vendor OUT data stage. Sized to EP0 max packet so an (untested) regression
// that drops the clamp can't corrupt memory here; the regression is caught by the expectation below.
static uint8_t vendor_out_buf[CFG_TUD_ENDPOINT0_SIZE];

bool tud_vendor_control_xfer_cb(uint8_t rhport_, uint8_t stage, tusb_control_request_t const* request) {
  (void) request;
  if (stage == CONTROL_STAGE_SETUP) {
    // Offer only an 8-byte capacity even though the data stage may receive a larger packet
    return tud_control_xfer(rhport_, request, vendor_out_buf, 8);
  }
  return true;
}

static tusb_rhport_init_t const dev_init = {
  .role = TUSB_ROLE_DEVICE,
  .speed = TUSB_SPEED_AUTO
};

// application class driver counting the stack's setup of class drivers
static unsigned driver_init_count;
static unsigned driver_deinit_count;
static unsigned driver_table_count;

static void counting_init(void) {
  driver_init_count++;
}

static bool counting_deinit(void) {
  driver_deinit_count++;
  return true;
}

static void counting_reset(uint8_t rhport_) {
  (void) rhport_;
}

static uint16_t counting_open(uint8_t rhport_, tusb_desc_interface_t const* desc_intf, uint16_t max_len) {
  (void) rhport_;
  (void) desc_intf;
  (void) max_len;
  return 0;
}

static usbd_class_driver_t app_driver = {
  .init   = counting_init,
  .deinit = counting_deinit,
  .reset  = counting_reset,
  .open   = counting_open
};

usbd_class_driver_t const* usbd_app_driver_get_cb(uint8_t* driver_count) {
  *driver_count = 1;
  driver_table_count++;
  return &app_driver;
}

void setUp(void) {
  dcd_int_disable_Ignore();
  dcd_int_enable_Ignore();
  dcd_edpt0_setup_begin_IgnoreAndReturn(true);
  app_driver.init = counting_init;

  if ( !tud_inited() ) {
    mscd_init_Expect();
    dcd_init_ExpectAndReturn(0, &dev_init, true);

    tusb_init(0, &dev_init);
  }
}

void tearDown(void) {
}

// The stack is initialized once for all tests: a test that ends unplugged leaves SETUPs dropped until the next
// bus reset, so it ends with one, as the host's next connection would start.
static void replug(void) {
  mscd_reset_Ignore();
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  tud_task();
}

static unsigned deferred_calls;

static void count_call(void* param) {
  (*(unsigned*) param)++;
}

// tud_task() until no work is left; bounded so a regression that keeps work pending fails instead of hanging
static void drain_events(void) {
  for (unsigned i = 0; i < (CFG_TUD_TASK_QUEUE_SZ / CFG_TUD_TASK_EVENTS_PER_RUN) + 2 && tud_task_event_ready(); i++) {
    tud_task();
  }
  TEST_ASSERT_FALSE(tud_task_event_ready());
}

//--------------------------------------------------------------------+
// Init
//--------------------------------------------------------------------+
// #4802: after a failed dcd_init() a retry starts the controller. The class drivers are set up only once, since
// another task may already use them.
void test_usbd_init_retries_after_dcd_init_failure(void) {
  dcd_disconnect_Expect(rhport);
  dcd_deinit_ExpectAndReturn(rhport, true);
  TEST_ASSERT_TRUE(tud_deinit(rhport));
  driver_init_count  = 0;
  driver_table_count = 0;

  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, &dev_init, false);
  TEST_ASSERT_FALSE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_FALSE(tud_inited());

  // a task may still use a class driver: its call is kept, and there is no controller to mask
  unsigned calls = 0;
  dcd_int_disable_StopIgnore();
  dcd_int_enable_StopIgnore();
  TEST_ASSERT_TRUE(usbd_defer_func(count_call, &calls, false));
  dcd_int_disable_Ignore();
  dcd_int_enable_Ignore();

  // no controller to reach: these must not call the DCD
  TEST_ASSERT_TRUE(tud_disconnect());
  TEST_ASSERT_TRUE(tud_connect());
  tud_sof_cb_enable(true);
  tud_sof_cb_enable(false);

  dcd_init_ExpectAndReturn(rhport, &dev_init, false);
  TEST_ASSERT_FALSE(tud_rhport_init(rhport, &dev_init));

  dcd_init_ExpectAndReturn(rhport, &dev_init, true);
  TEST_ASSERT_TRUE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_TRUE(tud_inited());
  TEST_ASSERT_EQUAL(1, driver_init_count);
  TEST_ASSERT_EQUAL(1, driver_table_count);

  drain_events();
  TEST_ASSERT_EQUAL(1, calls);

  dcd_disconnect_Expect(rhport);
  TEST_ASSERT_TRUE(tud_disconnect());
  dcd_connect_Expect(rhport);
  TEST_ASSERT_TRUE(tud_connect());
  dcd_sof_enable_Expect(rhport, true);
  tud_sof_cb_enable(true);
  dcd_sof_enable_Expect(rhport, false);
  tud_sof_cb_enable(false);
}

// tud_deinit() after a failed dcd_init() releases what the init set up. The DCD has nothing to stop.
void test_usbd_deinit_after_dcd_init_failure(void) {
  dcd_disconnect_Expect(rhport);
  dcd_deinit_ExpectAndReturn(rhport, true);
  TEST_ASSERT_TRUE(tud_deinit(rhport));
  driver_init_count   = 0;
  driver_deinit_count = 0;

  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, &dev_init, false);
  TEST_ASSERT_FALSE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_EQUAL(0, driver_deinit_count); // the failed init itself releases nothing

  unsigned calls = 0;
  TEST_ASSERT_TRUE(usbd_defer_func(count_call, &calls, false));

  dcd_int_disable_StopIgnore();
  dcd_int_enable_StopIgnore();
  TEST_ASSERT_TRUE(tud_deinit(rhport));
  TEST_ASSERT_EQUAL(1, driver_deinit_count);
  TEST_ASSERT_TRUE(tud_deinit(rhport)); // nothing left to release
  TEST_ASSERT_EQUAL(1, driver_deinit_count);
  dcd_int_disable_Ignore();
  dcd_int_enable_Ignore();

  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, &dev_init, true);
  TEST_ASSERT_TRUE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_EQUAL(2, driver_init_count);

  drain_events();
  TEST_ASSERT_EQUAL(0, calls);
}

// A class driver may submit a transfer after a failed init, e.g. tud_hid_n_report(): there is no controller to reach
void test_usbd_edpt_xfer_refused_after_dcd_init_failure(void) {
  uint8_t const ep_in = 0x81;
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) uint8_t report[8] = {0};
  static tu_fifo_t ff;

  dcd_disconnect_Expect(rhport);
  dcd_deinit_ExpectAndReturn(rhport, true);
  TEST_ASSERT_TRUE(tud_deinit(rhport));

  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, &dev_init, false);
  TEST_ASSERT_FALSE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, ep_in));
  TEST_ASSERT_FALSE(usbd_edpt_xfer(rhport, ep_in, report, sizeof(report), false));

  // each refusal ends the caller's claim
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, ep_in));
  TEST_ASSERT_FALSE(usbd_edpt_xfer_fifo(rhport, ep_in, &ff, sizeof(report), false));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, ep_in));

  // the retry drops a claim still held
  dcd_init_ExpectAndReturn(rhport, &dev_init, true);
  TEST_ASSERT_TRUE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, ep_in));
  TEST_ASSERT_TRUE(usbd_edpt_release(rhport, ep_in));
}

// A bad class driver table fails every init before any class driver or the controller is started
void test_usbd_init_fails_again_with_bad_driver_table(void) {
  dcd_disconnect_Expect(rhport);
  dcd_deinit_ExpectAndReturn(rhport, true);
  TEST_ASSERT_TRUE(tud_deinit(rhport));

  app_driver.init = NULL;
  TEST_ASSERT_FALSE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_FALSE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_FALSE(tud_inited());

  app_driver.init   = counting_init;
  driver_init_count = 0;
  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, &dev_init, true);
  TEST_ASSERT_TRUE(tud_rhport_init(rhport, &dev_init));
  TEST_ASSERT_EQUAL(1, driver_init_count);
}

// The port of a failed init gives its role back: tusb_deinit() on it must not stop a device started on another port.
void test_usbd_failed_init_releases_port_role(void) {
  dcd_disconnect_Expect(rhport);
  dcd_deinit_ExpectAndReturn(rhport, true);
  TEST_ASSERT_TRUE(tusb_deinit(rhport));

  mscd_init_Expect();
  dcd_init_ExpectAndReturn(rhport, &dev_init, false);
  TEST_ASSERT_FALSE(tusb_init(rhport, &dev_init));
  TEST_ASSERT_FALSE(tusb_deinit(rhport)); // before another port starts: tud_deinit() would refuse this one after

  dcd_init_ExpectAndReturn(1, &dev_init, true);
  TEST_ASSERT_TRUE(tud_rhport_init(1, &dev_init));
  TEST_ASSERT_FALSE(tusb_deinit(rhport));
  TEST_ASSERT_TRUE(tud_inited());

  // nor does a retry while the other port is active take the role again
  TEST_ASSERT_FALSE(tusb_init(rhport, &dev_init));
  TEST_ASSERT_FALSE(tusb_deinit(rhport));
  TEST_ASSERT_FALSE(tud_deinit(rhport));
  TEST_ASSERT_TRUE(tud_inited());
  TEST_ASSERT_TRUE(tud_rhport_init(1, &dev_init)); // the active port itself is already initialized

  dcd_disconnect_Expect(1);
  dcd_deinit_ExpectAndReturn(1, true);
  TEST_ASSERT_TRUE(tud_deinit(1)); // setUp() starts the device on its port again
}

//--------------------------------------------------------------------+
// Task
//--------------------------------------------------------------------+
void test_usbd_task_idle_does_not_mask_interrupts(void) {
  TEST_ASSERT_FALSE(tud_task_event_ready());
  dcd_int_disable_StopIgnore();
  dcd_int_enable_StopIgnore();

  // An empty task poll must not call either interrupt mock.
  TEST_ASSERT_FALSE(tud_task());
}

//--------------------------------------------------------------------+
// Get Descriptor
//--------------------------------------------------------------------+

//------------- Device -------------//
void test_usbd_get_device_descriptor(void)
{
  desc_device = (uint8_t const *) &data_desc_device;
  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_device, false);

  // data
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*)&data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, sizeof(tusb_desc_device_t), 0, false);

  // status
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_desc_device, 1);

  tud_task();
}

void test_usbd_get_device_descriptor_null(void)
{
  desc_device = NULL;

  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_device, false);

  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  tud_task();
}

//------------- Configuration -------------//

void test_usbd_get_configuration_descriptor(void)
{
  desc_configuration = data_desc_configuration;
  uint16_t total_len = ((tusb_desc_configuration_t const*) data_desc_configuration)->wTotalLength;

  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_configuration, false);

  // data
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) data_desc_configuration, total_len, total_len, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, total_len, 0, false);

  // status
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_desc_configuration, 1);

  tud_task();
}

void test_usbd_get_configuration_descriptor_null(void)
{
  desc_configuration = NULL;
  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_configuration, false);

  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  tud_task();
}

//--------------------------------------------------------------------+
// Control ZLP
//--------------------------------------------------------------------+

void test_usbd_control_in_zlp(void)
{
  // Total length = 2 * EP0 size with request length larger still: exactly two full transactions,
  // then a ZLP must be returned. Runs at SuperSpeed, whose EP0 transaction is the whole CFG_TUD_ENDPOINT0_BUFSIZE
  // (at high/full speed usbd chunks EP0 at CFG_TUD_ENDPOINT0_SIZE, covered by
  // test_usbd_control_in_zlp in the FS/HS suite test_usbd_fshs.c).
  switch_to_superspeed();
  uint8_t zlp_desc_configuration[CFG_TUD_ENDPOINT0_BUFSIZE*2] =
  {
    // Config number, interface count, string index, total length, attribute, power in mA
    TUD_CONFIG_DESCRIPTOR(1, 0, 0, CFG_TUD_ENDPOINT0_BUFSIZE*2, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
  };

  desc_configuration = zlp_desc_configuration;

  tusb_control_request_t req = req_get_desc_configuration;
  req.wLength = CFG_TUD_ENDPOINT0_BUFSIZE * 4; // larger than the data: the ZLP signals the end

  // request, then 1st, 2nd xact + ZLP + status
  dcd_event_setup_received(rhport, (uint8_t*) &req, false);

  // 1st transaction
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN,
                                         zlp_desc_configuration, CFG_TUD_ENDPOINT0_BUFSIZE, CFG_TUD_ENDPOINT0_BUFSIZE, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, CFG_TUD_ENDPOINT0_BUFSIZE, 0, false);

  // 2nd transaction
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN,
                                         zlp_desc_configuration + CFG_TUD_ENDPOINT0_BUFSIZE, CFG_TUD_ENDPOINT0_BUFSIZE, CFG_TUD_ENDPOINT0_BUFSIZE, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, CFG_TUD_ENDPOINT0_BUFSIZE, 0, false);

  // Expect Zero length Packet
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);

  // Status
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req, 1);

  tud_task();
}

static void switch_to_highspeed(void) {
  mscd_reset_Expect(0);
  dcd_event_bus_reset(rhport, TUSB_SPEED_HIGH, false);
  tud_task();
}

// A SuperSpeed build enumerated on a USB2 link must chunk EP0 at CFG_TUD_ENDPOINT0_SIZE (64), not the
// SuperSpeed 512 (ep0_xact_limit's non-SUPER branch) - the USB2-fallback enumeration path.
void test_usbd_control_in_zlp_highspeed(void)
{
  switch_to_highspeed();
  uint8_t zlp_desc_configuration[128] =
  {
    // Config number, interface count, string index, total length, attribute, power in mA
    TUD_CONFIG_DESCRIPTOR(1, 0, 0, 128, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
  };
  desc_configuration = zlp_desc_configuration;

  // wLength 256 > 128 total: exactly two full 64-byte transactions, then a ZLP
  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_configuration, false);

  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, zlp_desc_configuration, 64, 64, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 64, 0, false);

  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, zlp_desc_configuration + 64, 64, 64, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 64, 0, false);

  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);

  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_desc_configuration, 1);

  tud_task();
}

//--------------------------------------------------------------------+
// SETUP dropped by full event queue
//--------------------------------------------------------------------+

// When the event queue is full, queue_event() drops the SETUP event. Nothing may be left behind that
// makes the handler skip every later SETUP and leaves EP0 permanently deaf.
void test_usbd_setup_dropped_by_full_queue_recovers(void)
{
  // fillers drain through usbd_reset -> class reset
  mscd_reset_Ignore();

  // fill the queue to the brim, then post one more SETUP: queue_event() drops it
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);
  }
  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_device, false);

  // drain all fillers (each tud_task pass handles at most CFG_TUD_TASK_EVENTS_PER_RUN
  // events); the dropped SETUP never arrives
  for (unsigned i = 0; i < (CFG_TUD_TASK_QUEUE_SZ / CFG_TUD_TASK_EVENTS_PER_RUN) + 1; i++) {
    tud_task();
  }

  // the next SETUP must still be answered (the fillers were unplugs, so the host resets first)
  desc_device = (uint8_t const*) &data_desc_device;
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  tud_task();
  dcd_event_setup_received(rhport, (uint8_t*) &req_get_desc_device, false);

  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) &data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, sizeof(tusb_desc_device_t), 0, false);

  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_desc_device, 1);

  tud_task();
}

//--------------------------------------------------------------------+
// dcd_edpt0_setup_begin
//--------------------------------------------------------------------+

// called once per SETUP usbd processes, with the DCD's tag; a SETUP skipped for a newer one is not
void test_usbd_setup_begin_once_per_processed_setup(void) {
  dcd_edpt0_setup_begin_StopIgnore();
  desc_device = NULL;
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 7, false);
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 8, false);

  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 8, true);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  tud_task();
}

// a SETUP the DCD reports superseded is dropped unprocessed: no data, status or stall for it, and the
// next one is served as usual
void test_usbd_setup_begin_rejected_is_not_processed(void) {
  dcd_edpt0_setup_begin_StopIgnore();
  desc_device = (uint8_t const*) &data_desc_device;
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 9, false);
  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 9, false);
  tud_task();

  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 10, false);
  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 10, true);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) &data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, sizeof(tusb_desc_device_t), 0, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_desc_device, 1);
  tud_task();
}

// a SETUP queued behind a bus reset is the newest one, so it is served after the reset is processed
void test_usbd_setup_queued_after_bus_reset_is_processed(void) {
  mscd_reset_Ignore();
  dcd_edpt0_setup_begin_StopIgnore();
  desc_device = (uint8_t const*) &data_desc_device;

  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 11, false);

  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 11, true);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) &data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  tud_task();
}

// a SETUP queued before the bus reset is still dropped (the post-reset one is newer), and the post-reset
// one is served
void test_usbd_setup_queued_before_bus_reset_is_dropped(void) {
  mscd_reset_Ignore();
  dcd_edpt0_setup_begin_StopIgnore();
  desc_device = (uint8_t const*) &data_desc_device;

  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 12, false);
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 13, false);

  // only the post-reset SETUP reaches the DCD
  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 13, true);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) &data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  tud_task();
}

// a SETUP reported behind an unplug with no bus reset in between was received before the unplug: it is dropped
// and the device stays disconnected
void test_usbd_setup_queued_behind_unplug_is_dropped(void) {
  mscd_reset_Ignore();
  dcd_edpt0_setup_begin_StopIgnore();

  dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 14, false);

  // the SETUP never reaches the DCD
  tud_task();
  TEST_ASSERT_FALSE(tud_connected());
  replug();
}

// a SETUP queued before an unplug that a full queue drops is still stale: it never reaches the DCD and the device
// stays disconnected
void test_usbd_setup_queued_before_dropped_unplug_is_stale(void) {
  mscd_reset_Ignore();
  dcd_edpt0_setup_begin_StopIgnore();

  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 18, false);
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ - 1; i++) {
    dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  }
  dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);  // dropped: the queue is full

  // draining the queue never begins tag 18
  for (unsigned i = 0; i < (CFG_TUD_TASK_QUEUE_SZ / CFG_TUD_TASK_EVENTS_PER_RUN) + 1; i++) {
    tud_task();
  }
  TEST_ASSERT_FALSE(tud_connected());
  replug();
}

// the next connection starts with a bus reset: its SETUP, queued behind the unplug and that reset, is served
void test_usbd_setup_queued_behind_unplug_and_bus_reset_is_processed(void) {
  mscd_reset_Ignore();
  dcd_edpt0_setup_begin_StopIgnore();
  desc_device = (uint8_t const*) &data_desc_device;

  dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 14, false);

  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 14, true);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) &data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  tud_task();
  TEST_ASSERT_TRUE(tud_connected());
}

// the newest SETUP dropped by a full queue still supersedes the older one already queued: that one is skipped,
// and the host's retry is served
void test_usbd_setup_older_skipped_when_newest_dropped(void) {
  mscd_reset_Ignore();
  dcd_edpt0_setup_begin_StopIgnore();
  desc_device = (uint8_t const*) &data_desc_device;

  // an older SETUP, then fillers up to the brim, then the newest SETUP, which queue_event() drops
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 15, false);
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ - 1; i++) {
    dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  }
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 16, false);

  // draining the queue never begins tag 15 (nor the dropped 16)
  for (unsigned i = 0; i < (CFG_TUD_TASK_QUEUE_SZ / CFG_TUD_TASK_EVENTS_PER_RUN) + 1; i++) {
    tud_task();
  }

  // the retry is served
  dcd_event_setup_received_tagid(rhport, (uint8_t const*) &req_get_desc_device, 17, false);
  dcd_edpt0_setup_begin_ExpectAndReturn(rhport, 17, true);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*) &data_desc_device, sizeof(tusb_desc_device_t), sizeof(tusb_desc_device_t), false, true);
  tud_task();
}

//--------------------------------------------------------------------+
// Transfer completion dropped by full event queue
//--------------------------------------------------------------------+

// When the event queue is full, queue_event() drops the XFER_COMPLETE event. The endpoint's
// busy/claimed state must not survive the dropped completion: a leaked BUSY makes every later
// usbd_edpt_claim()/usbd_edpt_xfer() on that endpoint fail, so the class never re-arms it.
void test_usbd_xfer_complete_dropped_by_full_queue_recovers(void)
{
  // fillers drain through usbd_reset -> class reset
  mscd_reset_Ignore();

  // open + claim + arm a bulk OUT endpoint the way a class driver would
  tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x01,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64,
    .bInterval        = 0
  };
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) static uint8_t xfer_buf[64];

  dcd_edpt_open_ExpectAndReturn(rhport, &desc_ep, true);
  TEST_ASSERT_TRUE(usbd_edpt_open(rhport, &desc_ep));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, 0x01));
  dcd_edpt_xfer_ExpectAndReturn(rhport, 0x01, xfer_buf, 64, false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, 0x01, xfer_buf, 64, false));

  // fill the queue to the brim, then complete the transfer: queue_event() drops it
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);
  }
  dcd_event_xfer_complete(rhport, 0x01, 64, XFER_RESULT_SUCCESS, false);

  // the endpoint must be re-armable: the dropped completion must not leak busy/claimed
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, 0x01));
  dcd_edpt_xfer_ExpectAndReturn(rhport, 0x01, xfer_buf, 64, false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, 0x01, xfer_buf, 64, false));

  // drain the fillers so later tests start from an empty queue
  drain_events();
  replug();
}

//--------------------------------------------------------------------+
// Control OUT data stage host overrun
//--------------------------------------------------------------------+

// A non-compliant host sends an OUT data packet larger than the buffer the class offered:
// wLength = 8, but the DCD reports a full CFG_TUD_ENDPOINT0_SIZE packet. usbd must clamp the
// copy/accounting to the 8-byte capacity so total_xferred reaches wLength, ends the data stage,
// and queues the IN status stage. Without the clamp total_xferred overshoots wLength and usbd
// re-arms an OUT data packet (EDPT_CTRL_OUT) instead, failing the EDPT_CTRL_IN expectation below.
void test_usbd_control_out_overrun_clamp(void)
{
  dcd_event_setup_received(rhport, (uint8_t*) &req_vendor_out, false);

  // Data stage: usbd arms an 8-byte OUT into its internal bounce buffer (buffer ptr is internal)
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 8, false, true);
  dcd_edpt_xfer_IgnoreArg_buffer();
  // Host overrun: DCD reports a full max packet, larger than the 8-byte capacity
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, CFG_TUD_ENDPOINT0_SIZE, XFER_RESULT_SUCCESS, false);

  // Clamp -> total_xferred == wLength -> data stage done -> IN status stage queued
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_vendor_out, 1);

  tud_task();
}

//--------------------------------------------------------------------+
// OUT endpoint held by RX_PENDING until its buffer is consumed (#1292)
//--------------------------------------------------------------------+
enum {
  EDPT_MSC_OUT = 0x01,
  EDPT_MSC_IN  = 0x81
};

uint8_t const msc_desc_configuration[] = {
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN, 0, 100),
  TUD_MSC_DESCRIPTOR(0, 0, EDPT_MSC_OUT, EDPT_MSC_IN, 64),
};

tusb_control_request_t const req_set_configuration = {
  .bmRequestType = 0x00,
  .bRequest      = TUSB_REQ_SET_CONFIGURATION,
  .wValue        = 1,
  .wIndex        = 0,
  .wLength       = 0
};

TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) static uint8_t msc_out_buf[64]; // usbd_edpt_xfer() checks the alignment

// Bind the bulk endpoints to the (mocked) MSC driver
static void msc_configured(void) {
  mscd_reset_Ignore();
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  tud_task();

  desc_configuration = msc_desc_configuration;
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_configuration, false);
  mscd_open_ExpectAndReturn(rhport, (tusb_desc_interface_t const*) (msc_desc_configuration + TUD_CONFIG_DESC_LEN),
                            TUD_MSC_DESC_LEN, TUD_MSC_DESC_LEN);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_configuration, 1);
  tud_task();
}

// Bind the bulk endpoints to the (mocked) MSC driver, then claim and arm the OUT endpoint
static void msc_out_armed(void) {
  msc_configured();

  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_MSC_OUT, msc_out_buf, sizeof(msc_out_buf), false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, EDPT_MSC_OUT, msc_out_buf, sizeof(msc_out_buf), false));
}

//--------------------------------------------------------------------+
// GET_INTERFACE answered by the core
//--------------------------------------------------------------------+

// A class without alternate settings leaves GET_INTERFACE to the core, which answers 0 (USB 2.0 9.4.4)
void test_usbd_get_interface_default_answers_zero(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x81, .bRequest = TUSB_REQ_GET_INTERFACE, .wValue = 0, .wIndex = 0, .wLength = 1
  };
  static const uint8_t zero = 0;
  msc_configured();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, (uint8_t*) &zero, 1, 1, false, true);
  tud_task();
}

// GET_INTERFACE is device-to-host: an OUT one is a Request Error. Its data stage must not be armed, by the core or by a
// class driver: the core's answer lives in a stack local, a driver's in its alternate setting (NCM's itf_data_alt), and
// the host data would be written into either. So the core stalls it before the class driver sees it: no
// mscd_control_xfer_cb() expectation is set, and CMock fails the test if it is called.
void test_usbd_get_interface_out_is_stalled(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_GET_INTERFACE, .wValue = 0, .wIndex = 0, .wLength = 1
  };
  msc_configured();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  tud_task();
}

static void msc_out_complete(CMOCK_mscd_xfer_cb_CALLBACK xfer_cb) {
  mscd_xfer_cb_Stub(xfer_cb);
  dcd_event_xfer_complete(rhport, EDPT_MSC_OUT, sizeof(msc_out_buf), XFER_RESULT_SUCCESS, false);
  tud_task();
}

static bool xfer_cb_claim_after_consume(uint8_t rhport_, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes,
                                        int num_calls) {
  (void) result; (void) xferred_bytes; (void) num_calls;
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport_, ep_addr));
  TEST_ASSERT_FALSE(usbd_edpt_claim(rhport_, ep_addr)); // buffer not yet consumed

  usbd_edpt_rx_consume(rhport_, ep_addr);
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport_, ep_addr));
  TEST_ASSERT_TRUE(usbd_edpt_release(rhport_, ep_addr));
  return true;
}

// A DCD may queue the unplug ahead of an endpoint completion latched in the same ISR run (dwc2 handles OTGINT before
// the endpoint interrupts). The unplug unbinds the endpoint, so the completion that follows is stale: it is dropped
// without reaching the class (mscd_xfer_cb has no expectation) and the run goes on to the next event.
void test_usbd_xfer_complete_after_unplug_is_dropped(void) {
  msc_out_armed();

  dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);
  dcd_event_xfer_complete(rhport, EDPT_MSC_OUT, sizeof(msc_out_buf), XFER_RESULT_SUCCESS, false);

  // an event queued behind the stale completion is still processed in the same tud_task() run
  unsigned calls = 0;
  usbd_defer_func(count_call, &calls, false);

  tud_task();
  TEST_ASSERT_EQUAL_UINT(1, calls);
  replug();
}

// Without dcd_edpt_abort_xfer() in the DCD, usbd_edpt_abort() drops the in-flight transfer (stall + clear-stall) and
// releases the claim
void test_usbd_edpt_abort_releases_busy_endpoint(void) {
  msc_out_armed();
  TEST_ASSERT_TRUE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_FALSE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));

  dcd_edpt_abort_xfer_ExpectAndReturn(rhport, EDPT_MSC_OUT, false);
  dcd_edpt_stall_Expect(rhport, EDPT_MSC_OUT);
  dcd_edpt_clear_stall_Expect(rhport, EDPT_MSC_OUT);
  usbd_edpt_abort(rhport, EDPT_MSC_OUT);

  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_FALSE(usbd_edpt_stalled(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_MSC_OUT, msc_out_buf, sizeof(msc_out_buf), false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, EDPT_MSC_OUT, msc_out_buf, sizeof(msc_out_buf), false));
}

// A transfer buffer that misses the device controller's alignment (TUP_DCD_MEM_ALIGN) never reaches the DCD
void test_usbd_xfer_unaligned_buffer_refused(void) {
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) static uint8_t xfer_buf[2 * TUP_DCD_MEM_ALIGN];

  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, 0x87));
  TEST_ASSERT_FALSE(usbd_edpt_xfer(rhport, 0x87, xfer_buf + 1, 8, false));
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, 0x87));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, 0x87)); // the refused transfer ended the claim

  dcd_edpt_xfer_ExpectAndReturn(rhport, 0x87, xfer_buf, 8, false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, 0x87, xfer_buf, 8, false));
}

// A zero-length packet moves no data: its buffer is not checked. EP 0x86, as the test above leaves 0x87 busy and
// usbd is initialized once for all tests.
void test_usbd_xfer_zlp_unaligned_buffer_accepted(void) {
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) static uint8_t xfer_buf[2 * TUP_DCD_MEM_ALIGN];

  dcd_edpt_xfer_ExpectAndReturn(rhport, 0x86, xfer_buf + 1, 0, false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, 0x86, xfer_buf + 1, 0, false));
}

// an idle endpoint: the same dcd sequence, and it stays claimable
void test_usbd_edpt_abort_idle_endpoint(void) {
  msc_out_armed();
  dcd_event_xfer_complete(rhport, EDPT_MSC_OUT, sizeof(msc_out_buf), XFER_RESULT_SUCCESS, false);
  mscd_xfer_cb_IgnoreAndReturn(true);
  tud_task();
  usbd_edpt_rx_consume(rhport, EDPT_MSC_OUT);
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));

  dcd_edpt_abort_xfer_ExpectAndReturn(rhport, EDPT_MSC_OUT, false);
  dcd_edpt_stall_Expect(rhport, EDPT_MSC_OUT);
  dcd_edpt_clear_stall_Expect(rhport, EDPT_MSC_OUT);
  usbd_edpt_abort(rhport, EDPT_MSC_OUT);
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

// A DCD with dcd_edpt_abort_xfer() drops the in-flight transfer without stalling the endpoint, and the claim is
// released
void test_usbd_edpt_abort_uses_dcd_abort(void) {
  msc_out_armed();

  dcd_edpt_abort_xfer_ExpectAndReturn(rhport, EDPT_MSC_OUT, true);
  usbd_edpt_abort(rhport, EDPT_MSC_OUT);

  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_FALSE(usbd_edpt_stalled(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_MSC_OUT, msc_out_buf, sizeof(msc_out_buf), false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport, EDPT_MSC_OUT, msc_out_buf, sizeof(msc_out_buf), false));
}

// A stalled endpoint is still stalled and cleared, which clears the stall: the DCD abort is only for a transfer
void test_usbd_edpt_abort_clears_a_stall(void) {
  msc_out_armed();
  dcd_edpt_stall_Expect(rhport, EDPT_MSC_OUT);
  usbd_edpt_stall(rhport, EDPT_MSC_OUT);

  dcd_edpt_stall_Expect(rhport, EDPT_MSC_OUT);
  dcd_edpt_clear_stall_Expect(rhport, EDPT_MSC_OUT);
  usbd_edpt_abort(rhport, EDPT_MSC_OUT);

  TEST_ASSERT_FALSE(usbd_edpt_stalled(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

void test_usbd_out_complete_refuses_claim_until_consumed(void) {
  msc_out_armed();
  msc_out_complete(xfer_cb_claim_after_consume);
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

static bool xfer_cb_no_consume(uint8_t rhport_, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes,
                               int num_calls) {
  (void) result; (void) xferred_bytes; (void) num_calls;
  TEST_ASSERT_FALSE(usbd_edpt_claim(rhport_, ep_addr));
  return true;
}

// xfer_cb that neither consumes nor re-arms: the hold outlives xfer_cb until the class consumes
void test_usbd_out_complete_held_after_xfer_cb_until_consumed(void) {
  msc_out_armed();
  msc_out_complete(xfer_cb_no_consume);
  TEST_ASSERT_FALSE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
  usbd_edpt_rx_consume(rhport, EDPT_MSC_OUT);
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

static bool xfer_cb_consume_rearm(uint8_t rhport_, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes,
                                  int num_calls) {
  (void) result; (void) xferred_bytes; (void) num_calls;
  usbd_edpt_rx_consume(rhport_, ep_addr);
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport_, ep_addr));
  dcd_edpt_xfer_ExpectAndReturn(rhport_, ep_addr, msc_out_buf, sizeof(msc_out_buf), false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport_, ep_addr, msc_out_buf, sizeof(msc_out_buf), false));
  return true;
}

// a transfer re-armed inside xfer_cb stays BUSY and is not held by RX_PENDING
void test_usbd_out_rearmed_in_xfer_cb_stays_busy(void) {
  msc_out_armed();
  msc_out_complete(xfer_cb_consume_rearm);
  TEST_ASSERT_TRUE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_FALSE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

static bool xfer_cb_rearm_refused(uint8_t rhport_, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes,
                                  int num_calls) {
  (void) result; (void) xferred_bytes; (void) num_calls;
  // direct re-arm without claim, as MSC does; the DCD refuses it
  dcd_edpt_xfer_ExpectAndReturn(rhport_, ep_addr, msc_out_buf, sizeof(msc_out_buf), false, false);
  TEST_ASSERT_FALSE(usbd_edpt_xfer(rhport_, ep_addr, msc_out_buf, sizeof(msc_out_buf), false));
  return true;
}

// a failed re-arm leaves the endpoint idle: neither BUSY nor still held by RX_PENDING
void test_usbd_out_failed_rearm_in_xfer_cb_stays_idle(void) {
  msc_out_armed();
  msc_out_complete(xfer_cb_rearm_refused);
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

static bool xfer_cb_rearm_dropped(uint8_t rhport_, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes,
                                  int num_calls) {
  (void) result; (void) xferred_bytes; (void) num_calls;
  dcd_edpt_xfer_ExpectAndReturn(rhport_, ep_addr, msc_out_buf, sizeof(msc_out_buf), false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer(rhport_, ep_addr, msc_out_buf, sizeof(msc_out_buf), false));

  // fill the queue with events that leave endpoints alone, so the re-armed completion is dropped
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    dcd_event_bus_signal(rhport_, DCD_EVENT_SUSPEND, false);
  }
  dcd_event_xfer_complete(rhport_, ep_addr, sizeof(msc_out_buf), XFER_RESULT_SUCCESS, false);
  return true;
}

// a re-armed transfer whose completion is dropped leaves the endpoint idle
void test_usbd_out_dropped_rearm_in_xfer_cb_stays_idle(void) {
  msc_out_armed();
  msc_out_complete(xfer_cb_rearm_dropped);
  drain_events();
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, EDPT_MSC_OUT));
  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_OUT));
}

//--------------------------------------------------------------------+
// Malformed configuration descriptor (#4387)
//--------------------------------------------------------------------+

// A trailing bLength 1 descriptor at wTotalLength - 1 is not walkable: its bDescriptorType would be the byte past
// wTotalLength. Here that byte is an INTERFACE guard; reading it would hand a 1-byte "interface" to the drivers
// (mscd_open has no expectation for it). The walk stops and SET_CONFIGURATION completes with the MSC interface.
void test_usbd_set_config_trailing_blength1_not_walked(void) {
  static const uint8_t desc_cfg[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN + 1, 0, 100),
    TUD_MSC_DESCRIPTOR(0, 0, EDPT_MSC_OUT, EDPT_MSC_IN, 64),
    1,                  // bLength 1, last byte within wTotalLength
    TUSB_DESC_INTERFACE // guard byte past wTotalLength
  };

  mscd_reset_Ignore();
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  tud_task();

  desc_configuration = desc_cfg;
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_configuration, false);
  mscd_open_ExpectAndReturn(rhport, (tusb_desc_interface_t const*) (desc_cfg + TUD_CONFIG_DESC_LEN),
                            TUD_MSC_DESC_LEN + 1, TUD_MSC_DESC_LEN);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_configuration, 1);
  tud_task();

  TEST_ASSERT_TRUE(tud_mounted());
}

// usbd_open_edpt_pair() must not open an endpoint whose bLength is shorter than an endpoint descriptor: usbd_edpt_open
// would read wMaxPacketSize and bInterval past it (no dcd_edpt_open expectation)
void test_usbd_open_edpt_pair_short_blength(void) {
  const uint8_t desc_ep[] = {
    6, TUSB_DESC_ENDPOINT, 0x02, TUSB_XFER_BULK, U16_TO_U8S_LE(64), // bLength 6, wMaxPacketSize still in the buffer
    0                                                                 // bInterval, outside bLength
  };
  uint8_t ep_out = 0;
  uint8_t ep_in  = 0;

  TEST_ASSERT_FALSE(
    usbd_open_edpt_pair(rhport, desc_ep, desc_ep + sizeof(desc_ep), 1, TUSB_XFER_BULK, &ep_out, &ep_in));
  TEST_ASSERT_EQUAL_HEX8(0, ep_out);
}

//--------------------------------------------------------------------+
// Endpoint stream ZLP
//--------------------------------------------------------------------+

// A host read asking for more than the stream has sent only ends on a short packet, so a
// stream whose last transfer was a non-zero multiple of mps must follow it with a ZLP. With a
// one-packet ep buffer every transfer is at most mps, so the condition must not exclude mps
// itself: excluding it leaves such a read waiting after every 64-byte write.
void test_usbd_stream_write_zlp_after_full_packet(void)
{
  uint8_t ff_buf[64];
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) uint8_t ep_buf[64];
  tu_edpt_stream_t stream;
  tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x82,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64,
    .bInterval        = 0
  };

  TEST_ASSERT_TRUE(tu_edpt_stream_init(&stream, false, true, false, ff_buf, sizeof(ff_buf), ep_buf));
  tu_edpt_stream_open(&stream, rhport, &desc_ep, sizeof(ep_buf));

  // nothing sent, or a short last packet: the host already saw the end of the transfer
  TEST_ASSERT_FALSE(tu_edpt_stream_write_zlp_if_needed(&stream, 0));
  TEST_ASSERT_FALSE(tu_edpt_stream_write_zlp_if_needed(&stream, 63));

  // data still pending: the next data transfer terminates it, not a ZLP
  TEST_ASSERT_EQUAL(1, tu_edpt_stream_write(&stream, "x", 1));
  TEST_ASSERT_FALSE(tu_edpt_stream_write_zlp_if_needed(&stream, 64));
  tu_fifo_clear(&stream.ff);

  // one full packet and nothing left to send
  dcd_edpt_xfer_ExpectAndReturn(rhport, 0x82, NULL, 0, false, true);
  TEST_ASSERT_TRUE(tu_edpt_stream_write_zlp_if_needed(&stream, 64));
}

//--------------------------------------------------------------------+
// Endpoint stream: refused transfer submission (#4449)
//--------------------------------------------------------------------+

// tu_edpt_stream_write() reports the bytes it queued. When the DCD refuses the transfer, the packet already moved into
// ep_buf must not be lost: the next write submits it again, ahead of the newly queued byte.
void test_usbd_stream_write_refused_xfer_keeps_data(void) {
  uint8_t ff_buf[128];
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) uint8_t ep_buf[64];
  uint8_t src[64];
  tu_edpt_stream_t stream;
  tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x83,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64,
    .bInterval        = 0
  };

  for (unsigned i = 0; i < sizeof(src); i++) {
    src[i] = (uint8_t) (i + 1);
  }

  memset(&stream, 0, sizeof(stream));
  TEST_ASSERT_TRUE(tu_edpt_stream_init(&stream, false, true, false, ff_buf, sizeof(ff_buf), ep_buf));
  tu_edpt_stream_open(&stream, rhport, &desc_ep, sizeof(ep_buf));

  // a full packet flushes; the DCD refuses it, the bytes stay queued in ep_buf
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x83, src, sizeof(src), sizeof(src), false, false);
  TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_write(&stream, src, sizeof(src)));
  TEST_ASSERT_EQUAL_UINT16(64, stream.tx_pending);
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, 0x83));

  // nothing new to send yet beyond the kept packet: no ZLP in its place
  TEST_ASSERT_FALSE(tu_edpt_stream_write_zlp_if_needed(&stream, 64));

  // the next write resends the kept packet first; the new byte waits in the FIFO
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x83, src, sizeof(src), sizeof(src), false, true);
  TEST_ASSERT_EQUAL_UINT32(1, tu_edpt_stream_write(&stream, "y", 1));
  TEST_ASSERT_EQUAL_UINT16(0, stream.tx_pending);
  TEST_ASSERT_EQUAL_UINT16(1, tu_fifo_count(&stream.ff));
  TEST_ASSERT_TRUE(usbd_edpt_busy(rhport, 0x83));
}

// A short refused packet is topped up from the FIFO when it is resent, keeping the byte order
void test_usbd_stream_write_xfer_refused_short_packet_topped_up(void) {
  uint8_t ff_buf[128];
  TU_ATTR_ALIGNED(TUP_DCD_MEM_ALIGN) uint8_t ep_buf[64];
  tu_edpt_stream_t stream;
  tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x84,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64,
    .bInterval        = 0
  };

  memset(&stream, 0, sizeof(stream));
  TEST_ASSERT_TRUE(tu_edpt_stream_init(&stream, false, true, false, ff_buf, sizeof(ff_buf), ep_buf));
  tu_edpt_stream_open(&stream, rhport, &desc_ep, sizeof(ep_buf));

  // below a packet: queued without a transfer, then an explicit flush is refused
  TEST_ASSERT_EQUAL_UINT32(3, tu_edpt_stream_write(&stream, "abc", 3));
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x84, (uint8_t*) "abc", 3, 3, false, false);
  TEST_ASSERT_EQUAL_UINT32(0, tu_edpt_stream_write_xfer(&stream));
  TEST_ASSERT_EQUAL_UINT16(3, stream.tx_pending);
  TEST_ASSERT_EQUAL_UINT16(0, tu_fifo_count(&stream.ff));

  // the next write retries: the kept bytes go first, followed by the new ones
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x84, (uint8_t*) "abcde", 5, 5, false, true);
  TEST_ASSERT_EQUAL_UINT32(2, tu_edpt_stream_write(&stream, "de", 2));
  TEST_ASSERT_EQUAL_UINT16(0, stream.tx_pending);
  TEST_ASSERT_EQUAL_UINT16(0, tu_fifo_count(&stream.ff));

  // a cleared stream drops what a refused transfer left
  stream.tx_pending = 3;
  tu_edpt_stream_clear(&stream);
  TEST_ASSERT_EQUAL_UINT16(0, stream.tx_pending);
}

// Without ep_buf the transfer reads the FIFO itself: a refused one leaves the bytes queued
void test_usbd_stream_write_refused_xfer_fifo_keeps_data(void) {
  uint8_t ff_buf[128];
  uint8_t src[64] = { 0 };
  tu_edpt_stream_t stream;
  tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x85,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64,
    .bInterval        = 0
  };

  memset(&stream, 0, sizeof(stream));
  TEST_ASSERT_TRUE(tu_edpt_stream_init(&stream, false, true, false, ff_buf, sizeof(ff_buf), NULL));
  tu_edpt_stream_open(&stream, rhport, &desc_ep, 64);

  dcd_edpt_xfer_fifo_ExpectAndReturn(rhport, 0x85, &stream.ff, 64, false, false);
  TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_write(&stream, src, sizeof(src)));
  TEST_ASSERT_EQUAL_UINT16(64, tu_fifo_count(&stream.ff));
  TEST_ASSERT_EQUAL_UINT16(0, stream.tx_pending);
}

//--------------------------------------------------------------------+
// Endpoint stream wide requests
//--------------------------------------------------------------------+

// The stream API takes a uint32_t request but the fifo API is uint16_t: narrowed, 65536 becomes 0
// and 65537 becomes 1, so the request must be clamped to UINT16_MAX first. A closed stream
// (ep_addr 0) never claims an endpoint, so no DCD expectation is needed.
enum { WIDE_REQ_MAX = 65537 };
static uint8_t wide_src[WIDE_REQ_MAX];
static uint8_t wide_dst[WIDE_REQ_MAX];

static void wide_stream_setup(tu_edpt_stream_t *stream, bool overwritable, uint8_t *ff_buf) {
  memset(stream, 0, sizeof(*stream));
  TEST_ASSERT_TRUE(tu_edpt_stream_init(stream, false, true, overwritable, ff_buf, 64, NULL));
}

void test_usbd_stream_wide_request(void)
{
  static const uint32_t sizes[] = { 65535, 65536, WIDE_REQ_MAX };
  uint8_t ff_buf[64];
  tu_edpt_stream_t stream;

  for (uint32_t i = 0; i < WIDE_REQ_MAX; i++) {
    wide_src[i] = (uint8_t) (i * 7u + 3u);
  }

  for (size_t i = 0; i < TU_ARRAY_SIZE(sizes); i++) {
    // write: the fifo takes the first 64 bytes of the request
    wide_stream_setup(&stream, false, ff_buf);
    TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_write(&stream, wide_src, sizes[i]));
    TEST_ASSERT_EQUAL_UINT16(64, tu_fifo_count(&stream.ff));
    TEST_ASSERT_EQUAL_MEMORY(wide_src, ff_buf, 64);

    // read: the 64 queued bytes come out and nothing past them is written
    memset(wide_dst, 0xA5, sizeof(wide_dst));
    TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_read(&stream, wide_dst, sizes[i]));
    TEST_ASSERT_EQUAL_UINT16(0, tu_fifo_count(&stream.ff));
    TEST_ASSERT_EQUAL_MEMORY(wide_src, wide_dst, 64);
    TEST_ASSERT_EQUAL_UINT8(0xA5, wide_dst[64]);
  }

  // overwritable: the fifo keeps the tail of the clamped 65535-byte request, not of the whole one
  wide_stream_setup(&stream, true, ff_buf);
  TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_write(&stream, wide_src, 65536));
  TEST_ASSERT_EQUAL_UINT16(64, tu_fifo_count(&stream.ff));
  TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_read(&stream, wide_dst, 64));
  TEST_ASSERT_EQUAL_MEMORY(wide_src + 65535 - 64, wide_dst, 64);
}

//--------------------------------------------------------------------+
// usbd_defer_func_after_queue
//--------------------------------------------------------------------+
static unsigned after_queue_runs;
static unsigned deferred_calls_at_after_queue;

static void after_queue_call(void* param) {
  (void) param;
  after_queue_runs++;
  deferred_calls_at_after_queue = deferred_calls;
}

// runs after every event queued before it, although the queue is full and takes more than one run
void test_usbd_defer_func_after_queue_runs_after_queued_events(void) {
  deferred_calls = after_queue_runs = 0;
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    usbd_defer_func(count_call, &deferred_calls, false);
  }
  TEST_ASSERT_TRUE(usbd_defer_func_after_queue(after_queue_call, NULL));

  drain_events();
  TEST_ASSERT_EQUAL(1, after_queue_runs);
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_QUEUE_SZ, deferred_calls_at_after_queue);
}

// one call is held at a time: the same one again is already held, a different one is refused. A
// held call is work for tud_task() although the queue is empty.
void test_usbd_defer_func_after_queue_holds_one_call(void) {
  deferred_calls = after_queue_runs = 0;
  TEST_ASSERT_FALSE(tud_task_event_ready());
  TEST_ASSERT_TRUE(usbd_defer_func_after_queue(after_queue_call, NULL));
  TEST_ASSERT_TRUE(tud_task_event_ready());
  TEST_ASSERT_TRUE(usbd_defer_func_after_queue(after_queue_call, NULL));
  TEST_ASSERT_FALSE(usbd_defer_func_after_queue(count_call, &deferred_calls));
  TEST_ASSERT_FALSE(usbd_defer_func_after_queue(after_queue_call, &after_queue_runs));

  tud_task();
  TEST_ASSERT_EQUAL(1, after_queue_runs);
  TEST_ASSERT_EQUAL(0, deferred_calls);
  TEST_ASSERT_FALSE(tud_task_event_ready());

  TEST_ASSERT_TRUE(usbd_defer_func_after_queue(count_call, &deferred_calls));
  tud_task();
  TEST_ASSERT_EQUAL(1, deferred_calls);
}

//--------------------------------------------------------------------+
// tud_task_stop
//--------------------------------------------------------------------+

// events queued before the stop run first, then tud_task() returns true once; later events wait for the next run
void test_usbd_task_stop_after_queued_events(void) {
  deferred_calls = 0;
  usbd_defer_func(count_call, &deferred_calls, false);
  TEST_ASSERT_TRUE(tud_task_stop());
  usbd_defer_func(count_call, &deferred_calls, false);

  TEST_ASSERT_TRUE(tud_task());
  TEST_ASSERT_EQUAL(1, deferred_calls);

  TEST_ASSERT_FALSE(tud_task());
  TEST_ASSERT_EQUAL(2, deferred_calls);
  TEST_ASSERT_FALSE(tud_task_event_ready());
}

// without an RTOS a full queue refuses the stop and nothing stops; a retry once it drained is taken
void test_usbd_task_stop_full_queue(void) {
  deferred_calls = 0;
  for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
    usbd_defer_func(count_call, &deferred_calls, false);
  }
  TEST_ASSERT_FALSE(tud_task_stop());

  for (unsigned i = 0; i < (CFG_TUD_TASK_QUEUE_SZ / CFG_TUD_TASK_EVENTS_PER_RUN) + 1; i++) {
    TEST_ASSERT_FALSE(tud_task());
  }
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_QUEUE_SZ, deferred_calls);

  TEST_ASSERT_TRUE(tud_task_stop());
  TEST_ASSERT_TRUE(tud_task());
}

// a stop that is the last event of a full run is reported by that run, not left for the idle fast path to hide
void test_usbd_task_stop_last_event_of_run(void) {
  deferred_calls = 0;
  for (unsigned i = 0; i < CFG_TUD_TASK_EVENTS_PER_RUN - 1; i++) {
    usbd_defer_func(count_call, &deferred_calls, false);
  }
  TEST_ASSERT_TRUE(tud_task_stop());

  TEST_ASSERT_TRUE(tud_task());
  TEST_ASSERT_EQUAL(CFG_TUD_TASK_EVENTS_PER_RUN - 1, deferred_calls);
  TEST_ASSERT_FALSE(tud_task_event_ready());
}

//--------------------------------------------------------------------+
// SOF callback: a bus reset or leaving a configuration turns it off, the application enables it again from
// tud_mount_cb() (#2973)
//--------------------------------------------------------------------+
static unsigned sof_cb_count;
static bool     sof_on_mount;

void tud_sof_cb(uint32_t frame_count) {
  (void) frame_count;
  sof_cb_count++;
}

void tud_mount_cb(void) {
  if (sof_on_mount) {
    tud_sof_cb_enable(true);
  }
}

static unsigned umount_cb_count;

void tud_umount_cb(void) {
  umount_cb_count++;
}

static void bus_reset_to(tusb_speed_t speed) {
  mscd_reset_Ignore();
  dcd_event_bus_reset(rhport, speed, false);
  tud_task();
}

static void bus_reset(void) {
  bus_reset_to(TUSB_SPEED_FULL);
}

// SET_CONFIGURATION(cfg_num) of the configuration without interfaces, status stage included
static void set_configuration(uint8_t cfg_num, bool was_configured) {
  static tusb_control_request_t req; // read by the status-complete expectation during tud_task()
  req        = req_set_configuration;
  req.wValue = cfg_num;
  desc_configuration = data_desc_configuration;
  if (was_configured) {
    // leaving a configuration turns SOF and the endpoints off first
    dcd_sof_enable_Expect(rhport, false);
    dcd_edpt_close_all_Expect(rhport);
  }
  dcd_event_setup_received(rhport, (uint8_t*) &req, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req, 1);
  if (was_configured) {
    // the configuration reset clears the control request too, so the status stage reports a zeroed one
    dcd_edpt0_status_complete_IgnoreArg_request();
  }
  tud_task();
}

// SOF callbacks for n SOF interrupts
static unsigned sof_cb_after(unsigned n) {
  const unsigned before = sof_cb_count;
  for (unsigned i = 0; i < n; i++) {
    dcd_event_sof(rhport, i, false);
  }
  drain_events();
  return sof_cb_count - before;
}

// A bus reset turns the SOF callback off without touching the DCD. Enabling it again reaches the DCD, which may
// have turned its SOF interrupt off on bus reset.
void test_usbd_sof_cb_enable_again_after_bus_reset(void) {
  bus_reset();
  dcd_sof_enable_Expect(rhport, true);
  tud_sof_cb_enable(true);
  TEST_ASSERT_EQUAL(2, sof_cb_after(2));

  bus_reset();
  TEST_ASSERT_EQUAL(0, sof_cb_after(2));

  dcd_sof_enable_Expect(rhport, true);
  tud_sof_cb_enable(true);
  TEST_ASSERT_EQUAL(2, sof_cb_after(2));

  dcd_sof_enable_Expect(rhport, false);
  tud_sof_cb_enable(false);
}

// Leaving a configuration turns SOF off; enabling it from tud_mount_cb() turns it on again
void test_usbd_sof_cb_enabled_from_mount_cb_after_leaving_configuration(void) {
  bus_reset();
  sof_on_mount = true;

  dcd_sof_enable_Expect(rhport, true);
  set_configuration(1, false);
  TEST_ASSERT_EQUAL(1, sof_cb_after(1));

  set_configuration(0, true);
  TEST_ASSERT_EQUAL(0, sof_cb_after(1));

  dcd_sof_enable_Expect(rhport, true);
  set_configuration(1, false);
  TEST_ASSERT_EQUAL(1, sof_cb_after(1));

  sof_on_mount = false;
  dcd_sof_enable_Expect(rhport, false);
  tud_sof_cb_enable(false);
}

// The unplug interrupt fires while the drivers reset, with the queue full of stale completions: its event is dropped
static void mscd_reset_unplugged(uint8_t rhport_, int num_calls) {
  if (num_calls == 0) {
    for (unsigned i = 0; i < CFG_TUD_TASK_QUEUE_SZ; i++) {
      dcd_event_xfer_complete(rhport_, EDPT_MSC_OUT, 0, XFER_RESULT_SUCCESS, false);
    }
    dcd_event_bus_signal(rhport_, DCD_EVENT_UNPLUGGED, false);
  }
}

// Leaving a configuration keeps the link state live: an unplug during it is not undone
void test_usbd_unplug_while_leaving_configuration_stays_disconnected(void) {
  bus_reset();
  set_configuration(1, false);
  TEST_ASSERT_TRUE(tud_connected());

  mscd_reset_Stub(mscd_reset_unplugged);
  set_configuration(0, true);
  drain_events();

  TEST_ASSERT_FALSE(tud_connected());
  mscd_reset_Stub(NULL);
  replug();
}

static uint16_t mscd_open_suspended_refused(uint8_t rhport_, tusb_desc_interface_t const* desc_itf, uint16_t max_len,
                                            int num_calls) {
  (void) desc_itf;
  (void) max_len;
  (void) num_calls;
  dcd_event_bus_signal(rhport_, DCD_EVENT_SUSPEND, false);
  return 0;
}

// A refused configuration leaves the device in the Address state: connected, at its speed, a suspend meanwhile not lost
void test_usbd_configuration_refused_keeps_link_state(void) {
  mscd_reset_Ignore();
  dcd_event_bus_reset(rhport, TUSB_SPEED_HIGH, false); // full speed is 0, so it would hide a lost speed

  desc_configuration = msc_desc_configuration;
  mscd_open_Stub(mscd_open_suspended_refused);
  dcd_sof_enable_Expect(rhport, false);
  dcd_edpt_close_all_Expect(rhport);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_configuration, false);
  drain_events();

  TEST_ASSERT_FALSE(tud_mounted());
  TEST_ASSERT_TRUE(tud_connected());
  TEST_ASSERT_EQUAL(TUSB_SPEED_HIGH, tud_speed_get());
  TEST_ASSERT_TRUE(tud_suspended());
  bus_reset();
  TEST_ASSERT_FALSE(tud_suspended());
}

// SET_CONFIGURATION(cfg_num) refused by the class driver; returns how many times tud_umount_cb() ran
static unsigned umount_cb_after_refused_configuration(uint8_t cfg_num, bool was_configured) {
  tusb_control_request_t req = req_set_configuration;
  req.wValue         = cfg_num;
  desc_configuration = msc_desc_configuration;
  mscd_open_IgnoreAndReturn(0);

  // the previous configuration is closed first, then what the refused one opened
  for (unsigned i = 0; i < (was_configured ? 2u : 1u); i++) {
    dcd_sof_enable_Expect(rhport, false);
    dcd_edpt_close_all_Expect(rhport);
  }
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  const unsigned before = umount_cb_count;
  dcd_event_setup_received(rhport, (uint8_t*) &req, false);
  drain_events();
  TEST_ASSERT_FALSE(tud_mounted());
  return umount_cb_count - before;
}

// A refused configuration unmounts the device only if it was configured before
void test_usbd_configuration_refused_unmounts_previous_configuration(void) {
  bus_reset();
  set_configuration(1, false);
  TEST_ASSERT_TRUE(tud_mounted());

  TEST_ASSERT_EQUAL(1, umount_cb_after_refused_configuration(2, true));
  TEST_ASSERT_EQUAL(0, umount_cb_after_refused_configuration(2, false)); // already in the Address state
}

static void mscd_reset_suspended(uint8_t rhport_, int num_calls) {
  (void) num_calls;
  dcd_event_bus_signal(rhport_, DCD_EVENT_SUSPEND, false);
}

// Leaving a configuration keeps the link state live: a suspend during it is not lost
void test_usbd_suspend_while_leaving_configuration_stays_suspended(void) {
  bus_reset();
  set_configuration(1, false);
  TEST_ASSERT_FALSE(tud_suspended());

  mscd_reset_Stub(mscd_reset_suspended);
  set_configuration(0, true);

  TEST_ASSERT_TRUE(tud_connected());
  TEST_ASSERT_TRUE(tud_suspended());
  mscd_reset_Stub(NULL);
  bus_reset();
  TEST_ASSERT_FALSE(tud_suspended());
}

static bool connected_in_reset;
static bool ready_in_reset;

static void mscd_reset_record_connected(uint8_t rhport_, int num_calls) {
  (void) rhport_;
  (void) num_calls;
  connected_in_reset = tud_connected();
  ready_in_reset = tud_ready();
}

// A bus reset takes the link down before the drivers reset, so neither they nor an interrupt meanwhile see it connected.
// A suspended device does not turn ready on the way
void test_usbd_bus_reset_disconnects_before_driver_reset(void) {
  bus_reset();
  set_configuration(1, false);
  TEST_ASSERT_TRUE(tud_connected());

  dcd_event_bus_signal(rhport, DCD_EVENT_SUSPEND, false);
  drain_events();
  connected_in_reset = true;
  ready_in_reset = true;
  mscd_reset_Stub(mscd_reset_record_connected);
  dcd_event_bus_reset(rhport, TUSB_SPEED_FULL, false);
  tud_task();

  TEST_ASSERT_FALSE(connected_in_reset);
  TEST_ASSERT_FALSE(ready_in_reset);
  mscd_reset_Stub(NULL);
}

//--------------------------------------------------------------------+
// SuperSpeed
//--------------------------------------------------------------------+

static void switch_to_superspeed(void) {
  mscd_reset_Expect(0);
  dcd_event_bus_reset(rhport, TUSB_SPEED_SUPER, false);
  tud_task();
}

#define SS_BULK_EP_BARE(_ep)  7, TUSB_DESC_ENDPOINT, _ep, TUSB_XFER_BULK, U16_TO_U8S_LE(1024), 0
// configuration with one two-endpoint interface, whose endpoint descriptors start at PAIR_EP_OFS
#define PAIR_CONFIG(_ep_len) \
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, PAIR_EP_OFS + (_ep_len), 0, 100), \
  9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0
enum { PAIR_EP_OFS = TUD_CONFIG_DESC_LEN + 9 };

static uint8_t pair_ep_out, pair_ep_in;

static uint16_t mscd_open_pair(uint8_t rhport_, tusb_desc_interface_t const* desc_itf, uint16_t max_len,
                               int num_calls) {
  (void) num_calls;
  uint8_t const* p_itf = (uint8_t const*) desc_itf;
  pair_ep_out = pair_ep_in = 0;
  return usbd_open_edpt_pair(rhport_, tu_desc_next(p_itf), p_itf + max_len, 2, TUSB_XFER_BULK, &pair_ep_out,
                             &pair_ep_in) ? max_len : 0;
}

// SET_CONFIGURATION(cfg_num) with desc_cfg, whose driver opens a bulk pair
static void set_pair_configuration(uint8_t cfg_num, uint8_t const* desc_cfg, bool was_configured) {
  tusb_control_request_t req = req_set_configuration;
  req.wValue         = cfg_num;
  desc_configuration = desc_cfg;
  mscd_open_Stub(mscd_open_pair);
  if (was_configured) {
    dcd_sof_enable_Expect(rhport, false);
    dcd_edpt_close_all_Expect(rhport);
  }
  dcd_event_setup_received(rhport, (uint8_t*) &req, false);
}

static void expect_pair_configured(void) {
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  drain_events();
  TEST_ASSERT_TRUE(tud_mounted());
  TEST_ASSERT_EQUAL_HEX8(0x02, pair_ep_out);
  TEST_ASSERT_EQUAL_HEX8(0x82, pair_ep_in);
}

static void expect_pair_refused(void) {
  dcd_sof_enable_Expect(rhport, false);
  dcd_edpt_close_all_Expect(rhport);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  drain_events();
  TEST_ASSERT_FALSE(tud_mounted());
}

static void expect_ep_open(uint8_t const* desc_ep) {
  dcd_edpt_open_ExpectAndReturn(rhport, (tusb_desc_endpoint_t const*) desc_ep, true);
}

static uint8_t const desc_pair_ss[] = {
  PAIR_CONFIG(26), TUD_SS_BULK_EP_DESCRIPTOR(0x02, 0), TUD_SS_BULK_EP_DESCRIPTOR(0x82, 0)
};

// A second endpoint whose bLength is shorter than an endpoint descriptor must be rejected, not
// read past desc_end: the bytes after it look like a valid bulk IN endpoint
void test_usbd_open_edpt_pair_short_endpoint(void) {
  static uint8_t const desc_cfg[] = {
    PAIR_CONFIG(13 + 4), TUD_SS_BULK_EP_DESCRIPTOR(0x02, 0),
    4, TUSB_DESC_ENDPOINT, 0x82, TUSB_XFER_BULK, U16_TO_U8S_LE(1024), 0
  };
  bus_reset_to(TUSB_SPEED_SUPER);
  set_pair_configuration(1, desc_cfg, false);
  expect_ep_open(desc_cfg + PAIR_EP_OFS);
  expect_pair_refused();
  TEST_ASSERT_EQUAL_HEX8(0, pair_ep_in);
}

// At SuperSpeed the DCD reads the companion unchecked: an endpoint without a whole one right behind it is not opened
void test_usbd_edpt_open_ss_needs_companion(void) {
  // the first endpoint's is missing, or not the next descriptor
  static uint8_t const missing_first[]  = {PAIR_CONFIG(20), SS_BULK_EP_BARE(0x02), TUD_SS_BULK_EP_DESCRIPTOR(0x82, 0)};
  static uint8_t const not_next_first[] = {PAIR_CONFIG(29), SS_BULK_EP_BARE(0x02), 3, TUSB_DESC_CS_ENDPOINT, 0,
                                           TUD_SS_EP_COMP_DESCRIPTOR(0, 0, 0), TUD_SS_BULK_EP_DESCRIPTOR(0x82, 0)};
  uint8_t const* const first[] = {missing_first, not_next_first};
  for (size_t i = 0; i < TU_ARRAY_SIZE(first); i++) {
    bus_reset_to(TUSB_SPEED_SUPER);
    set_pair_configuration(1, first[i], false);
    expect_pair_refused(); // dcd_edpt_open() has no expectation
    TEST_ASSERT_EQUAL_HEX8(0, pair_ep_out);
  }

  // the last one's is missing, cut by the end of the configuration, or shorter than a companion
  static uint8_t const missing_last[] = {PAIR_CONFIG(20), TUD_SS_BULK_EP_DESCRIPTOR(0x02, 0),
                                         TUD_SS_BULK_EP_DESCRIPTOR(0x82, 0)};
  static uint8_t const cut_last[]     = {PAIR_CONFIG(25), TUD_SS_BULK_EP_DESCRIPTOR(0x02, 0),
                                         TUD_SS_BULK_EP_DESCRIPTOR(0x82, 0)};
  static uint8_t const short_last[]   = {PAIR_CONFIG(26), TUD_SS_BULK_EP_DESCRIPTOR(0x02, 0), SS_BULK_EP_BARE(0x82),
                                         5, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, 0, 0, 0, 0};
  uint8_t const* const last[] = {missing_last, cut_last, short_last};
  for (size_t i = 0; i < TU_ARRAY_SIZE(last); i++) {
    bus_reset_to(TUSB_SPEED_SUPER);
    set_pair_configuration(1, last[i], false);
    expect_ep_open(last[i] + PAIR_EP_OFS);
    expect_pair_refused();
    TEST_ASSERT_EQUAL_HEX8(0, pair_ep_in);
  }
}

// The USB 2.0 link of a SuperSpeed build has no companions
void test_usbd_edpt_open_hs_link_needs_no_companion(void) {
  static uint8_t const desc_cfg[] = {
    PAIR_CONFIG(14),
    7, TUSB_DESC_ENDPOINT, 0x02, TUSB_XFER_BULK, U16_TO_U8S_LE(512), 0,
    7, TUSB_DESC_ENDPOINT, 0x82, TUSB_XFER_BULK, U16_TO_U8S_LE(512), 0,
  };
  bus_reset_to(TUSB_SPEED_HIGH);
  set_pair_configuration(1, desc_cfg, false);
  expect_ep_open(desc_cfg + PAIR_EP_OFS);
  expect_ep_open(desc_cfg + PAIR_EP_OFS + 7);
  expect_pair_configured();
}

// A driver opens an alternate setting's endpoint long after SET_CONFIGURATION: the bound is the active configuration's,
// whatever the callback returns meanwhile
void test_usbd_edpt_open_ss_companion_bound_follows_configuration(void) {
  static uint8_t desc_other[sizeof(desc_pair_ss)];
  memcpy(desc_other, desc_pair_ss, sizeof(desc_other));
  tusb_desc_endpoint_t const* ep_in    = (tusb_desc_endpoint_t const*) (desc_pair_ss + PAIR_EP_OFS + 13);
  tusb_desc_endpoint_t const* ep_other = (tusb_desc_endpoint_t const*) (desc_other + PAIR_EP_OFS + 13);

  bus_reset_to(TUSB_SPEED_SUPER);
  set_pair_configuration(1, desc_pair_ss, false);
  expect_ep_open(desc_pair_ss + PAIR_EP_OFS);
  expect_ep_open((uint8_t const*) ep_in);
  expect_pair_configured();

  // same configuration again: not processed
  set_pair_configuration(1, NULL, false);
  expect_pair_configured();
  expect_ep_open((uint8_t const*) ep_in);
  TEST_ASSERT_TRUE(usbd_edpt_open(rhport, ep_in));

  set_pair_configuration(2, desc_other, true);
  expect_ep_open(desc_other + PAIR_EP_OFS);
  expect_ep_open((uint8_t const*) ep_other);
  expect_pair_configured();
  expect_ep_open((uint8_t const*) ep_other);
  TEST_ASSERT_TRUE(usbd_edpt_open(rhport, ep_other));
}

// SET_SEL (0x30): 6-byte OUT data stage, received and discarded
void test_usbd_set_sel(void)
{
  switch_to_superspeed(); // these requests are SuperSpeed-only: do not inherit a leaked speed
  tusb_control_request_t const req_set_sel = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_SEL,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 6
  };

  dcd_event_setup_received(rhport, (uint8_t*) &req_set_sel, false);

  // data stage into usbd's internal control buffer
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 6, false, true);
  dcd_edpt_xfer_IgnoreArg_buffer();
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 6, XFER_RESULT_SUCCESS, false);

  // status
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_sel, 1);

  tud_task();
}

// SET_SEL with a spoofed IN direction must stall: an IN request would otherwise transmit
// stale _ctrl_epbuf bytes to the host instead of receiving the 6-byte SEL payload.
void test_usbd_set_sel_malformed(void)
{
  switch_to_superspeed(); // these requests are SuperSpeed-only: do not inherit a leaked speed
  tusb_control_request_t const req_set_sel_in = {
    .bmRequestType = 0x80, // IN (spoofed) - has a data stage, must be OUT
    .bRequest = TUSB_REQ_SET_SEL,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 6
  };

  dcd_event_setup_received(rhport, (uint8_t*) &req_set_sel_in, false);

  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  tud_task();
}

// USB 3.2 9.3.1: the direction bit is ignored when wLength is 0, so an IN request is ACKed as the OUT one, with the IN
// status ZLP
static void expect_zero_data_request_acked(uint8_t recipient, uint8_t bRequest, uint16_t wValue, uint16_t wIndex) {
  for (uint8_t dir = 0; dir < 2; dir++) {
    tusb_control_request_t const req = {
      .bmRequestType = (uint8_t) ((dir << 7) | recipient), .bRequest = bRequest, .wValue = wValue, .wIndex = wIndex,
      .wLength = 0
    };
    dcd_event_setup_received(rhport, (uint8_t const*) &req, false);
    dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
    dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
    dcd_edpt0_status_complete_ExpectWithArray(rhport, &req, 1);
    tud_task();
  }
}

void test_usbd_set_isoch_delay_ignores_direction(void) {
  switch_to_superspeed();
  expect_zero_data_request_acked(TUSB_REQ_RCPT_DEVICE, TUSB_REQ_SET_ISOCH_DELAY, 1000, 0);
}

// SET_ISOCH_DELAY carries no data stage; a non-zero wLength is malformed and must stall.
void test_usbd_set_isoch_delay_malformed(void)
{
  switch_to_superspeed(); // these requests are SuperSpeed-only: do not inherit a leaked speed
  tusb_control_request_t const req_isoch_bad = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_ISOCH_DELAY,
    .wValue = 1000,
    .wIndex = 0,
    .wLength = 4 // must be 0
  };

  dcd_event_setup_received(rhport, (uint8_t*) &req_isoch_bad, false);

  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  tud_task();
}

// SET_CONFIGURATION(1): U1/U2_ENABLE is a Configured-state-only feature (USB 3.2 §9.4.9)
static void switch_to_configured(void) {
  desc_configuration = data_desc_configuration;
  tusb_control_request_t const req_set_config = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_CONFIGURATION,
    .wValue = 1,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_config, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_config, 1);
  tud_task();
}

// SET_FEATURE(U1_ENABLE) outside the Configured state is a Request Error (USB 3.2 §9.4.9)
void test_usbd_set_feature_u1_not_configured(void)
{
  switch_to_superspeed();

  tusb_control_request_t const req_set_feat_u1 = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_FEATURE,
    .wValue = TUSB_REQ_FEATURE_U1_ENABLE,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_feat_u1, false);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);

  tud_task();
}

// GET_STATUS(Device) must reflect U1 Enable (USB 3.2 bit 2) after SET_FEATURE(U1_ENABLE).
void test_usbd_get_status_u1_enable(void)
{
  // Bus reset to a known clean device state (clears dev_state_bm) and SuperSpeed operation
  switch_to_superspeed();
  switch_to_configured();

  // SET_FEATURE(U1_ENABLE): OUT, no data stage -> ACK with IN ZLP status
  tusb_control_request_t const req_set_feat_u1 = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_FEATURE,
    .wValue = TUSB_REQ_FEATURE_U1_ENABLE,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_feat_u1, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_feat_u1, 1);
  tud_task();

  // GET_STATUS(Device): 2-byte IN data stage with bit 2 (U1 Enable) set
  tusb_control_request_t const req_get_status = {
    .bmRequestType = 0x80,
    .bRequest = TUSB_REQ_GET_STATUS,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 2
  };
  uint8_t const expected_status[2] = { 0x04, 0x00 }; // little-endian: bit 2 = U1 Enable

  dcd_event_setup_received(rhport, (uint8_t*) &req_get_status, false);

  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, (uint8_t*) expected_status, 2, 2, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 2, 0, false);

  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_status, 1);

  tud_task();
}

void test_usbd_u1_u2_feature_ignores_direction(void) {
  switch_to_superspeed();
  switch_to_configured();
  expect_zero_data_request_acked(TUSB_REQ_RCPT_DEVICE, TUSB_REQ_SET_FEATURE, TUSB_REQ_FEATURE_U1_ENABLE, 0);
  expect_zero_data_request_acked(TUSB_REQ_RCPT_DEVICE, TUSB_REQ_SET_FEATURE, TUSB_REQ_FEATURE_U2_ENABLE, 0);
  expect_zero_data_request_acked(TUSB_REQ_RCPT_DEVICE, TUSB_REQ_CLEAR_FEATURE, TUSB_REQ_FEATURE_U1_ENABLE, 0);
  expect_zero_data_request_acked(TUSB_REQ_RCPT_DEVICE, TUSB_REQ_CLEAR_FEATURE, TUSB_REQ_FEATURE_U2_ENABLE, 0);
}

//--------------------------------------------------------------------+
// Per-function remote wake (USB 3.2 §9.4.9 / §9.4.5 / Table 9-10)
//--------------------------------------------------------------------+

// data_desc_configuration declares zero interfaces, but every interface-recipient request needs
// itf2drv[itf] bound to a driver, so use a config carrying one MSC interface for these.
uint8_t const data_desc_config_one_itf[] =
{
  TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + 9, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0
};

static void switch_to_configured_one_itf(void) {
  desc_configuration = data_desc_config_one_itf;
  tusb_control_request_t const req_set_config = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_CONFIGURATION,
    .wValue = 1,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_config, false);
  mscd_open_IgnoreAndReturn(9);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_config, 1);
  tud_task();
}

// SET_FEATURE(FUNCTION_SUSPEND): options is the wIndex high byte, bit 1 = remote wake enable
static void function_suspend(uint8_t itf, uint8_t options) {
  tusb_control_request_t const req = {
    .bmRequestType = 0x01, // host-to-device, standard, interface
    .bRequest = TUSB_REQ_SET_FEATURE,
    .wValue = 0,           // FUNCTION_SUSPEND selector
    .wIndex = (uint16_t) ((options << 8) | itf),
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req, 1);
  tud_task();
}

static void enable_function_remote_wake(uint8_t itf) {
  function_suspend(itf, 0x02);
}

// USB 3.2 9.4.5 Figure 9-5: interface GET_STATUS reports D0 Function Remote Wake Capable and
// D1 Function Remote Wakeup. 9.2.5.4 makes this the host's discovery mechanism, so returning a
// hardcoded zero told the host a wake-capable function was not capable.
void test_usbd_get_status_interface_reports_function_wakeup(void)
{
  switch_to_superspeed();
  switch_to_configured_one_itf();
  enable_function_remote_wake(0);

  tusb_control_request_t const req_get_status_itf = {
    .bmRequestType = 0x81, // device-to-host, standard, interface
    .bRequest = TUSB_REQ_GET_STATUS,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 2
  };
  uint8_t const expected[2] = { 0x03, 0x00 }; // D0 capable | D1 enabled

  dcd_event_setup_received(rhport, (uint8_t*) &req_get_status_itf, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*)expected, 2, 2, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 2, 0, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_status_itf, 1);

  tud_task();
}

// USB 3.2 Table 9-10: SetAddress(0) resets FUNCTION REMOTE WAKEUP. The aggregate authorization
// tud_remote_wakeup() gates on must drop with it.
void test_usbd_set_address_zero_clears_function_wakeup(void)
{
  switch_to_superspeed();
  switch_to_configured_one_itf();
  enable_function_remote_wake(0);

  // _usbd_dev is file-static, so probe through interface GET_STATUS: D1 is the per-function
  // bit this resets, D0 (capable) stays set because the configuration still advertises it.
  tusb_control_request_t const req_get_status_itf = {
    .bmRequestType = 0x81,
    .bRequest = TUSB_REQ_GET_STATUS,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 2
  };
  uint8_t const armed[2]   = { 0x03, 0x00 }; // capable | enabled
  uint8_t const cleared[2] = { 0x01, 0x00 }; // capable, no longer enabled

  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_event_setup_received(rhport, (uint8_t*) &req_get_status_itf, false);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*)armed, 2, 2, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 2, 0, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_status_itf, 1);
  tud_task();

  tusb_control_request_t const req_set_addr0 = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_ADDRESS,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_addr0, false);
  dcd_set_address_Expect(rhport, 0);
  tud_task();

  dcd_event_setup_received(rhport, (uint8_t*) &req_get_status_itf, false);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*)cleared, 2, 2, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 2, 0, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_status_itf, 1);
  tud_task();
}

// A function spanning two interfaces - CDC, UAC2, UVC, BTH and every other IAD-grouped class.
// USB 3.2 §9.4.9 addresses SET_FEATURE(FUNCTION_SUSPEND) to the function's FIRST interface,
// while SetInterface (Table 9-10) and GetStatus(Interface) may name any interface of it.
uint8_t const data_desc_config_two_itf[] =
{
  TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + 18, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0,
  9, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0
};

// claimed_len is what each driver->open() claims: 18 covers both interfaces, one function;
// 9 claims one interface per call, two functions each with its own wake bit
static void switch_to_configured_two_itf(uint16_t claimed_len) {
  desc_configuration = data_desc_config_two_itf;
  tusb_control_request_t const req_set_config = {
    .bmRequestType = 0x00,
    .bRequest = TUSB_REQ_SET_CONFIGURATION,
    .wValue = 1,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_config, false);
  mscd_open_IgnoreAndReturn(claimed_len);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_config, 1);
  tud_task();
}

// Interface GET_STATUS (USB 3.2 9.4.5 Figure 9-5) of a wake-capable function's first interface; its later ones are 0
enum {
  WAKE_CAPABLE = 0x01,
  WAKE_ARMED   = 0x03, // capable | enabled
};

// _usbd_dev is file-static: probe the function's wake bit through interface GET_STATUS
static void expect_itf_status(uint8_t itf, uint8_t status) {
  tusb_control_request_t const req_get_status_itf = {
    .bmRequestType = 0x81,
    .bRequest = TUSB_REQ_GET_STATUS,
    .wValue = 0,
    .wIndex = itf,
    .wLength = 2
  };
  uint8_t const expected[2] = { status, 0x00 };

  dcd_event_setup_received(rhport, (uint8_t*) &req_get_status_itf, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, 0x80, (uint8_t*)expected, 2, 2, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 2, 0, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_OUT, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_get_status_itf, 1);
  tud_task();
}

// USB 3.2 9.4.5: only the function's first interface reports its wake state, any other one returns all zeros
void test_usbd_function_wakeup_reported_for_first_interface_only(void)
{
  switch_to_superspeed();
  switch_to_configured_two_itf(18);
  expect_itf_status(0, WAKE_CAPABLE);
  expect_itf_status(1, 0);

  enable_function_remote_wake(0); // FUNCTION_SUSPEND(wake) on interface 0
  expect_itf_status(0, WAKE_ARMED);
  expect_itf_status(1, 0);
}

// FUNCTION_SUSPEND with Suspend Options bit 1 clear revokes the function's remote wake (§9.4.9)
void test_usbd_function_suspend_without_wake_clears_function_wakeup(void)
{
  switch_to_superspeed();
  switch_to_configured_one_itf();
  enable_function_remote_wake(0);
  expect_itf_status(0, WAKE_ARMED);

  function_suspend(0, 0x00);
  expect_itf_status(0, WAKE_CAPABLE);
}

void test_usbd_function_suspend_ignores_direction(void)
{
  switch_to_superspeed();
  switch_to_configured_one_itf();
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  expect_zero_data_request_acked(TUSB_REQ_RCPT_INTERFACE, TUSB_REQ_SET_FEATURE, 0, 0x0200); // wake enable
  expect_itf_status(0, WAKE_ARMED);
}

// USB 3.2 Table 9-10: SetInterface resets FUNCTION REMOTE WAKEUP for that FUNCTION. Addressed to
// the second interface it must still clear the bit the host armed on the first - keyed per
// interface it would clear an unset bit and leave the function armed after the host revoked it.
void test_usbd_set_interface_clears_wakeup_of_whole_function(void)
{
  switch_to_superspeed();
  switch_to_configured_two_itf(18);
  enable_function_remote_wake(0); // FUNCTION_SUSPEND(wake) on interface 0
  expect_itf_status(0, WAKE_ARMED);

  tusb_control_request_t const req_set_itf = {
    .bmRequestType = 0x01, // host-to-device, standard, interface
    .bRequest = TUSB_REQ_SET_INTERFACE,
    .wValue = 0,           // alt 0: the class does not implement altsettings
    .wIndex = 1,           // the function's SECOND interface
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_itf, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_itf, 1);
  tud_task();

  expect_itf_status(0, WAKE_CAPABLE);
  expect_itf_status(1, 0);
}

// §9.2.6: a Request Error must leave device state unchanged. A SetInterface naming an alternate
// setting the class does not implement stalls, so it must not drop the wake authorization on
// its way out - the host would still believe D1=1 while tud_remote_wakeup() is a no-op.
void test_usbd_rejected_set_interface_keeps_function_wakeup(void)
{
  switch_to_superspeed();
  switch_to_configured_two_itf(18);
  enable_function_remote_wake(0);

  tusb_control_request_t const req_set_itf_bad_alt = {
    .bmRequestType = 0x01,
    .bRequest = TUSB_REQ_SET_INTERFACE,
    .wValue = 1,           // alt 1: unimplemented -> Request Error
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_itf_bad_alt, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  tud_task();

  expect_itf_status(0, WAKE_ARMED); // still armed
}

// Interfaces claimed by separate driver->open() calls are separate functions: arming one must not
// arm, report or clear the other's FUNCTION REMOTE WAKEUP.
void test_usbd_function_wakeup_kept_per_function(void)
{
  switch_to_superspeed();
  switch_to_configured_two_itf(9);

  enable_function_remote_wake(0);
  expect_itf_status(0, WAKE_ARMED);
  expect_itf_status(1, WAKE_CAPABLE);

  enable_function_remote_wake(1);
  expect_itf_status(0, WAKE_ARMED);
  expect_itf_status(1, WAKE_ARMED);

  tusb_control_request_t const req_set_itf = {
    .bmRequestType = 0x01,
    .bRequest = TUSB_REQ_SET_INTERFACE,
    .wValue = 0,
    .wIndex = 0,
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_itf, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_itf, 1);
  tud_task();

  expect_itf_status(0, WAKE_CAPABLE);
  expect_itf_status(1, WAKE_ARMED);

  // function 1 still armed: the aggregate tud_remote_wakeup() gates on must stay set
  dcd_event_bus_signal(rhport, DCD_EVENT_SUSPEND, false);
  tud_task();
  dcd_remote_wakeup_Expect(rhport);
  TEST_ASSERT_TRUE(tud_remote_wakeup());
}

// An IAD defines the function (USB 3.2 §9.6.4) even when its driver opens each interface on its
// own (e.g. two vendor interfaces): both must share the wake bit of the IAD's first interface.
uint8_t const data_desc_config_iad_two_itf[] =
{
  TUD_CONFIG_DESCRIPTOR(1, 2, 0, TUD_CONFIG_DESC_LEN + 8 + 18, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
  8, TUSB_DESC_INTERFACE_ASSOCIATION, 0, 2, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0,
  9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0,
  9, TUSB_DESC_INTERFACE, 1, 0, 0, TUSB_CLASS_MSC, MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0
};

void test_usbd_function_wakeup_shared_across_iad_with_separate_claims(void)
{
  switch_to_superspeed();
  desc_configuration = data_desc_config_iad_two_itf;
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_configuration, false);
  mscd_open_IgnoreAndReturn(9); // one claim per interface
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_configuration, 1);
  tud_task();

  enable_function_remote_wake(0);
  expect_itf_status(0, WAKE_ARMED);
  expect_itf_status(1, 0);

  tusb_control_request_t const req_set_itf = {
    .bmRequestType = 0x01,
    .bRequest = TUSB_REQ_SET_INTERFACE,
    .wValue = 0,
    .wIndex = 1, // second interface of the IAD resets the whole function (Table 9-10)
    .wLength = 0
  };
  dcd_event_setup_received(rhport, (uint8_t*) &req_set_itf, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req_set_itf, 1);
  tud_task();

  expect_itf_status(0, WAKE_CAPABLE);
  expect_itf_status(1, 0);
}

//--------------------------------------------------------------------+
// GET_CONFIGURATION direction
//--------------------------------------------------------------------+
void test_usbd_get_configuration_in_answers_cfg_num(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x80, .bRequest = TUSB_REQ_GET_CONFIGURATION, .wValue = 0, .wIndex = 0, .wLength = 1
  };
  static const uint8_t zero = 0;
  bus_reset();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, (uint8_t*) &zero, 1, 1, false, true);
  tud_task();
}

// GET_CONFIGURATION is device-to-host: an OUT one is a Request Error. Its data stage must not be armed: the answer
// lives in a stack local the data would be written into after the handler returned.
void test_usbd_get_configuration_out_is_stalled(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x00, .bRequest = TUSB_REQ_GET_CONFIGURATION, .wValue = 0, .wIndex = 0, .wLength = 1
  };
  bus_reset();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  tud_task();
}

// GET_DESCRIPTOR is device-to-host (USB 2.0 9.4.3): an OUT data stage would be written into the descriptor
void test_usbd_get_descriptor_out_is_stalled(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x00, .bRequest = TUSB_REQ_GET_DESCRIPTOR, .wValue = (TUSB_DESC_DEVICE << 8), .wIndex = 0,
    .wLength = sizeof(tusb_desc_device_t)
  };
  desc_device = (uint8_t const *) &data_desc_device;
  bus_reset();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  tud_task();
}

// USB 2.0 9.3.1: with wLength 0 the direction bit is ignored, so an OUT GET_DESCRIPTOR has no data stage and is
// answered with the IN status ZLP, not stalled
void test_usbd_get_descriptor_out_zero_length_sends_status(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x00, .bRequest = TUSB_REQ_GET_DESCRIPTOR, .wValue = (TUSB_DESC_DEVICE << 8), .wIndex = 0,
    .wLength = 0
  };
  desc_device = (uint8_t const *) &data_desc_device;
  bus_reset();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req, 1);
  tud_task();
}

// The device-to-host rule is for standard requests only: a vendor OUT request numbered GET_DESCRIPTOR is dispatched
void test_usbd_vendor_out_request_6_is_dispatched(void) {
  static const tusb_control_request_t req = {
    .bmRequestType = 0x40, .bRequest = TUSB_REQ_GET_DESCRIPTOR, .wValue = 0, .wIndex = 0, .wLength = 8
  };
  bus_reset();

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_OUT, NULL, 8, false, true);
  dcd_edpt_xfer_IgnoreArg_buffer();
  tud_task();
}

//--------------------------------------------------------------------+
// Endpoint stream read: the ep buffer cap is rounded down to whole packets
//--------------------------------------------------------------------+
enum { EDPT_STREAM_OUT = 0x07 };

static void stream_rx_open(tu_edpt_stream_t *stream, uint8_t *ff_buf, uint16_t ff_size, uint8_t *ep_buf,
                           uint16_t xfer_len) {
  const tusb_desc_endpoint_t desc_ep = {
    .bLength          = sizeof(tusb_desc_endpoint_t),
    .bDescriptorType  = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = EDPT_STREAM_OUT,
    .bmAttributes     = { .xfer = TUSB_XFER_BULK },
    .wMaxPacketSize   = 64,
    .bInterval        = 0
  };
  bus_reset(); // endpoint idle and unclaimed
  memset(stream, 0, sizeof(*stream));
  TEST_ASSERT_TRUE(tu_edpt_stream_init(stream, false, false, false, ff_buf, ff_size, ep_buf));
  tu_edpt_stream_open(stream, rhport, &desc_ep, xfer_len);
}

// 256 bytes free, a 100-byte cap: one 64-byte packet, not 100 that a second packet would overrun
void test_usbd_stream_read_xfer_cap_rounded_to_packets(void) {
  uint8_t ff_buf[256];
  uint8_t ep_buf[100];
  tu_edpt_stream_t stream;
  stream_rx_open(&stream, ff_buf, sizeof(ff_buf), ep_buf, sizeof(ep_buf));

  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_STREAM_OUT, ep_buf, 64, false, true);
  TEST_ASSERT_EQUAL_UINT32(64, tu_edpt_stream_read_xfer(&stream));
}

//--------------------------------------------------------------------+
// Endpoint GET_STATUS: a Request Error for an endpoint no interface owns (USB 2.0 9.4.5)
//--------------------------------------------------------------------+
static void get_endpoint_status(uint8_t ep_addr) {
  static tusb_control_request_t req; // read by the expectation during tud_task()
  req = (tusb_control_request_t) {
    .bmRequestType = 0x82, .bRequest = TUSB_REQ_GET_STATUS, .wValue = 0, .wIndex = ep_addr, .wLength = 2
  };
  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
}

static void expect_endpoint_status_not_halted(void) {
  static const uint8_t not_halted[2] = {0, 0};
  dcd_edpt_xfer_ExpectWithArrayAndReturn(rhport, EDPT_CTRL_IN, (uint8_t*) not_halted, 2, 2, false, true);
}

void test_usbd_get_status_ep0(void) {
  bus_reset();
  get_endpoint_status(EDPT_CTRL_IN);
  expect_endpoint_status_not_halted();
  tud_task();
}

void test_usbd_get_status_owned_endpoint(void) {
  msc_configured();
  get_endpoint_status(EDPT_MSC_IN);
  expect_endpoint_status_not_halted();
  tud_task();
}

void test_usbd_get_status_unowned_endpoint_is_stalled(void) {
  msc_configured();
  get_endpoint_status(0x82);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  tud_task();
}

//--------------------------------------------------------------------+
// FIFO transfer refused by the DCD
//--------------------------------------------------------------------+

// a refusal (e.g. dwc2 on a closed endpoint) releases the endpoint, which can be claimed and armed again
void test_usbd_edpt_xfer_fifo_refused_releases_endpoint(void) {
  static tu_fifo_t ff;
  msc_configured();

  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_IN));
  dcd_edpt_xfer_fifo_ExpectAndReturn(rhport, EDPT_MSC_IN, &ff, 64, false, false);
  TEST_ASSERT_FALSE(usbd_edpt_xfer_fifo(rhport, EDPT_MSC_IN, &ff, 64, false));
  TEST_ASSERT_FALSE(usbd_edpt_busy(rhport, EDPT_MSC_IN));

  TEST_ASSERT_TRUE(usbd_edpt_claim(rhport, EDPT_MSC_IN));
  dcd_edpt_xfer_fifo_ExpectAndReturn(rhport, EDPT_MSC_IN, &ff, 64, false, true);
  TEST_ASSERT_TRUE(usbd_edpt_xfer_fifo(rhport, EDPT_MSC_IN, &ff, 64, false));
}

//--------------------------------------------------------------------+
// SET_INTERFACE answered by the core
//--------------------------------------------------------------------+

// USB 3.2 9.4.10: wValue is the whole Alternate Setting, so 0x0100 names a nonexistent one and is a
// Request Error that must also leave the function's remote wake armed (9.2.6). wValue 0 is still accepted.
void test_usbd_set_interface_wvalue_high_byte_is_stalled(void) {
  tusb_control_request_t req = {
    .bmRequestType = 0x01, .bRequest = TUSB_REQ_SET_INTERFACE, .wValue = 0x0100, .wIndex = 0, .wLength = 0
  };
  switch_to_superspeed();
  switch_to_configured_one_itf();
  enable_function_remote_wake(0);

  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  mscd_control_xfer_cb_IgnoreAndReturn(false);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_OUT);
  dcd_edpt_stall_Expect(rhport, EDPT_CTRL_IN);
  tud_task();
  expect_itf_status(0, WAKE_ARMED);

  req.wValue = 0;
  dcd_event_setup_received(rhport, (const uint8_t*) &req, false);
  dcd_edpt_xfer_ExpectAndReturn(rhport, EDPT_CTRL_IN, NULL, 0, false, true);
  dcd_event_xfer_complete(rhport, EDPT_CTRL_IN, 0, 0, false);
  dcd_edpt0_status_complete_ExpectWithArray(rhport, &req, 1);
  tud_task();
  expect_itf_status(0, WAKE_CAPABLE);
}
