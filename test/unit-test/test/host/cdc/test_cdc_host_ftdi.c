/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "cdc_host_test.h"

TEST_SOURCE_FILE("cdc_host.c")
TEST_SOURCE_FILE("tusb_fifo.c")

enum { DEV_ADDR = 1, EP_OUT = 0x02, EP_IN = 0x81, EP_NOTIF = 0x83, EP_SIZE = 64 };

static tusb_desc_device_t device_desc;
static tusb_control_request_t pending_setup;
static tuh_xfer_t pending_xfer;
static bool pending;
static unsigned request_count;
static unsigned callback_count;
static unsigned configured_count;
static unsigned opened_count;
static uint8_t  edpt_open_fail_addr; // tuh_edpt_open() fails for this endpoint, 0 for none
static unsigned umount_count;
static unsigned breakpoint_count; // TU_BREAKPOINT() hits, see CFG_TUSB_DEBUG_BREAKPOINT in project.yml
static xfer_result_t blocking_result; // result a blocking request completes with

void cdc_breakpoint_hook(void) {
  breakpoint_count++;
}

//--------------------------------------------------------------------+
// Host stack and bulk stream stubs. Control requests use the real CDC driver.
//--------------------------------------------------------------------+
bool tuh_vid_pid_get(uint8_t daddr, uint16_t *vid, uint16_t *pid) {
  TEST_ASSERT_EQUAL(DEV_ADDR, daddr);
  *vid = device_desc.idVendor;
  *pid = device_desc.idProduct;
  return true;
}

bool tuh_descriptor_get_device_local(uint8_t daddr, tusb_desc_device_t *desc) {
  TEST_ASSERT_EQUAL(DEV_ADDR, daddr);
  *desc = device_desc;
  return true;
}

// tusb.c's parser (tested in test_tu_edpt_pair_parse): linking tusb.c would clash with the stream stubs below
const uint8_t *tu_edpt_pair_parse(const uint8_t *p_desc, const uint8_t *desc_end, uint8_t ep_count, uint8_t xfer_type,
                                  const tusb_desc_endpoint_t **ep_out, const tusb_desc_endpoint_t **ep_in) {
  TU_ASSERT(ep_count == 1 || ep_count == 2, NULL);
  *ep_out = NULL;
  *ep_in  = NULL;
  for (uint8_t i = 0; i < ep_count; i++) {
    TU_VERIFY(tu_desc_len_valid(p_desc, desc_end, sizeof(tusb_desc_endpoint_t)), NULL);
    const tusb_desc_endpoint_t *desc_ep = (const tusb_desc_endpoint_t *)p_desc;
    TU_VERIFY(TUSB_DESC_ENDPOINT == desc_ep->bDescriptorType && xfer_type == desc_ep->bmAttributes.xfer, NULL);
    const tusb_desc_endpoint_t **slot = (TUSB_DIR_IN == tu_edpt_dir(desc_ep->bEndpointAddress)) ? ep_in : ep_out;
    TU_VERIFY(*slot == NULL, NULL);
    *slot = desc_ep;
    do {
      p_desc = tu_desc_next(p_desc);
    } while (tu_desc_in_bounds(p_desc, desc_end) && TUSB_DESC_ENDPOINT != tu_desc_type(p_desc) &&
             TUSB_DESC_INTERFACE != tu_desc_type(p_desc) && TUSB_DESC_INTERFACE_ASSOCIATION != tu_desc_type(p_desc));
  }
  return p_desc;
}

bool tuh_edpt_open(uint8_t daddr, const tusb_desc_endpoint_t *desc_ep) {
  TEST_ASSERT_EQUAL(DEV_ADDR, daddr);
  TEST_ASSERT_TRUE(desc_ep->bEndpointAddress == EP_IN || desc_ep->bEndpointAddress == EP_OUT ||
                   desc_ep->bEndpointAddress == EP_NOTIF);
  if (desc_ep->bEndpointAddress == edpt_open_fail_addr) {
    return false;
  }
  opened_count++;
  return true;
}

bool tuh_control_xfer(tuh_xfer_t *xfer) {
  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(DEV_ADDR, xfer->daddr);
  TEST_ASSERT_EQUAL(0, xfer->ep_addr);
  if (xfer->setup->wLength == 0) {
    TEST_ASSERT_NULL(xfer->buffer);
  }
  request_count++;
  if (xfer->complete_cb == NULL) {
    // blocking, as usbh: completed on return, its result also written to a non-zero user_data
    pending_setup = *xfer->setup;
    if (xfer->user_data != 0) {
      *((xfer_result_t *) xfer->user_data) = blocking_result;
    }
    xfer->result = blocking_result;
    return true;
  }
  pending_setup = *xfer->setup;
  pending_xfer = *xfer;
  pending_xfer.setup = &pending_setup;
  pending = true;
  return true;
}

void tuh_cdc_umount_cb(uint8_t idx) {
  (void) idx;
  umount_count++;
}

static bool device_connected; // false once usbh starts removing the device, ahead of its class close

bool tuh_connected(uint8_t daddr) {
  (void) daddr;
  return device_connected;
}

void usbh_driver_set_config_complete(uint8_t daddr, uint8_t itf_num) {
  TEST_ASSERT_EQUAL(DEV_ADDR, daddr);
  (void) itf_num;
  configured_count++;
}

void usbd_edpt_rx_consume(uint8_t rhport, uint8_t ep_addr) {
  (void) rhport;
  (void) ep_addr;
}

bool tu_edpt_stream_init(tu_edpt_stream_t *s, bool is_host, bool is_tx, bool overwritable, void *ff_buf,
                        uint16_t ff_bufsize, uint8_t *ep_buf) {
  s->is_host = is_host;
  s->ep_buf = ep_buf;
  (void) is_tx;
  return tu_fifo_config(&s->ff, ff_buf, ff_bufsize, overwritable);
}

uint32_t tu_edpt_stream_write(tu_edpt_stream_t *s, const void *buffer, uint32_t bufsize) {
  (void) s;
  (void) buffer;
  (void) bufsize;
  return 0;
}

uint32_t tu_edpt_stream_write_xfer(tu_edpt_stream_t *s) {
  (void) s;
  return 0;
}

bool tu_edpt_stream_write_zlp_if_needed(tu_edpt_stream_t *s, uint32_t last_xferred_bytes) {
  (void) s;
  (void) last_xferred_bytes;
  return false;
}

uint32_t tu_edpt_stream_write_available(tu_edpt_stream_t *s) {
  (void) s;
  return 0;
}

uint32_t tu_edpt_stream_read(tu_edpt_stream_t *s, void *buffer, uint32_t bufsize) {
  return tu_fifo_read_n(&s->ff, buffer, (uint16_t) bufsize);
}

uint32_t tu_edpt_stream_read_xfer(tu_edpt_stream_t *s) {
  (void) s;
  return 0;
}

//--------------------------------------------------------------------+
// Helpers
//--------------------------------------------------------------------+
static void complete_request_with(xfer_result_t result) {
  TEST_ASSERT_TRUE(pending);
  // A completion may queue another request, so keep this request on the stack.
  tusb_control_request_t setup = pending_setup;
  tuh_xfer_t xfer = pending_xfer;
  xfer.setup = &setup;
  xfer.result = result;
  xfer.actual_len = 0;
  pending = false;
  xfer.complete_cb(&xfer);
}

static void complete_request(void) {
  complete_request_with(XFER_RESULT_SUCCESS);
}

static void open_ftdi_unconfigured(uint16_t version, uint8_t itf_num) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = (version == 0x0500) ? 0x6010 : ((version == 0x1000) ? 0x6015 : 0x6001);
  device_desc.bcdDevice = version;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, itf_num, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
}

static uint8_t open_ftdi(uint16_t version, uint8_t itf_num) {
  open_ftdi_unconfigured(version, itf_num);
  TEST_ASSERT_TRUE(cdch_set_config(DEV_ADDR, itf_num));
  complete_request(); // RESET -> disable flow control
  complete_request(); // disable flow control -> mounted
  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(1, configured_count);
  const uint8_t idx = tuh_cdc_itf_get_index(DEV_ADDR, itf_num);
  TEST_ASSERT_TRUE(tuh_cdc_mounted(idx));
  request_count = 0;
  return idx;
}

static void baudrate_complete(tuh_xfer_t *xfer) {
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, xfer->result);
  TEST_ASSERT_EQUAL_HEX32(0x1234, xfer->user_data);
  callback_count++;
}

static void check_baudrate(uint8_t idx, uint32_t baud, uint16_t value, uint16_t index) {
  TEST_ASSERT_TRUE(tuh_cdc_set_baudrate(idx, baud, baudrate_complete, 0x1234));
  TEST_ASSERT_TRUE(pending);
  TEST_ASSERT_EQUAL(1, request_count);
  TEST_ASSERT_EQUAL_HEX8(0x40, pending_setup.bmRequestType); // vendor, device, OUT
  TEST_ASSERT_EQUAL_HEX8(3, pending_setup.bRequest); // FTDI SET_BAUDRATE
  TEST_ASSERT_EQUAL_HEX16(value, tu_le16toh(pending_setup.wValue));
  TEST_ASSERT_EQUAL_HEX16(index, tu_le16toh(pending_setup.wIndex));
  TEST_ASSERT_EQUAL(0, pending_setup.wLength);
  TEST_ASSERT_EQUAL(0, callback_count);
  complete_request();
  TEST_ASSERT_EQUAL(1, callback_count);
  cdc_line_coding_t coding;
  TEST_ASSERT_TRUE(tuh_cdc_get_line_coding_local(idx, &coding));
  TEST_ASSERT_EQUAL_UINT32(baud, coding.bit_rate);
}

void setUp(void) {
  device_connected = true;
  memset(&device_desc, 0, sizeof(device_desc));
  pending = false;
  request_count = callback_count = configured_count = 0;
  opened_count = 0;
  edpt_open_fail_addr = 0;
  umount_count = 0;
  breakpoint_count = 0;
  blocking_result = XFER_RESULT_SUCCESS;
  TEST_ASSERT_TRUE(cdch_init());
}

void tearDown(void) {
  cdch_close(DEV_ADDR);
  TEST_ASSERT_TRUE(cdch_deinit());
}

// What the adapter sends is not the firmware's to assert on (tusb_verify.h): an endpoint it got wrong and a request it
// STALLs during configuration are refused, the interface left unopened or unmounted
void test_ftdi_device_faults_refused_not_asserted(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  desc[9 + 4] = 0; // some FT232R/FT245R are programmed with endpoint size 0
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  desc[9 + 4] = EP_SIZE;
  desc[9 + 3] = TUSB_XFER_INTERRUPT; // not the bulk pair
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, opened_count);

  open_ftdi_unconfigured(0x0600, 0);
  TEST_ASSERT_TRUE(cdch_set_config(DEV_ADDR, 0));
  complete_request_with(XFER_RESULT_STALLED); // RESET
  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(1, configured_count); // configuration goes on without it
  TEST_ASSERT_FALSE(tuh_cdc_mounted(0));

  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// CH34x: configuration starts by reading the chip version
static void open_ch34x_read_version(void) {
  device_desc.idVendor  = 0x1a86;
  device_desc.idProduct = 0x7523;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 3, TUSB_CLASS_VENDOR_SPECIFIC, 1, 2, 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_NOTIF, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 1,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_TRUE(cdch_set_config(DEV_ADDR, 0));
  TEST_ASSERT_TRUE(pending);
  TEST_ASSERT_EQUAL_HEX8(0xC0, pending_setup.bmRequestType); // vendor, device, IN
  TEST_ASSERT_EQUAL_HEX8(0x5F, pending_setup.bRequest);      // CH34X_REQ_READ_VERSION
  TEST_ASSERT_EQUAL(2, pending_setup.wLength);
  TEST_ASSERT_NOT_NULL(pending_xfer.buffer);
}

// A chip version below 0x30 is the adapter's, not a firmware bug: it is refused and configuration goes on without the
// interface, instead of leaving set config uncompleted and enumeration stalled until unplug
void test_ch34x_old_chip_version_refused_completes_set_config(void) {
  open_ch34x_read_version();
  pending_xfer.buffer[0] = 0x27;
  pending_xfer.buffer[1] = 0x00;
  complete_request();

  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(1, configured_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// Version 0x30 and later go on with SERIAL_INIT
void test_ch34x_chip_version_0x30_sends_serial_init(void) {
  open_ch34x_read_version();
  pending_xfer.buffer[0] = 0x30;
  pending_xfer.buffer[1] = 0x00;
  complete_request();

  TEST_ASSERT_TRUE(pending);
  TEST_ASSERT_EQUAL_HEX8(0x40, pending_setup.bmRequestType); // vendor, device, OUT
  TEST_ASSERT_EQUAL_HEX8(0xA1, pending_setup.bRequest);      // CH34X_REQ_SERIAL_INIT
  TEST_ASSERT_EQUAL(0, configured_count);
  TEST_ASSERT_EQUAL(0, breakpoint_count);
}

// usbh does not close an interface it did not bind: a failed open releases the slot it reserved (CFG_TUH_CDC = 1)
void test_failed_open_releases_slot(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  edpt_open_fail_addr = EP_IN;
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));

  // the freed slot takes the next adapter
  edpt_open_fail_addr = 0;
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, tuh_cdc_itf_get_index(DEV_ADDR, 0));
}

// Two bulk endpoints of one direction are not opened: the stream pair records one endpoint per direction
void test_open_rejects_same_direction_pair(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(0, opened_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));
  TEST_ASSERT_EQUAL(0, breakpoint_count); // the device's malformed descriptor is refused, not asserted
}

// usbh offers alternate setting 1 after setting 0 is open: rejecting it before reserving a slot must not release the
// slot setting 0 holds, since configuration starts only after every interface is parsed
void test_failed_alt_open_keeps_open_interface(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t alt0[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  const uint8_t alt1[] = {9, TUSB_DESC_INTERFACE, 0, 1, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0};

  TEST_ASSERT_EQUAL(sizeof(alt0), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) alt0, sizeof(alt0)));
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) alt1, sizeof(alt1)));
  TEST_ASSERT_EQUAL(0, tuh_cdc_itf_get_index(DEV_ADDR, 0));
}

// USB 2.0 9.5: a descriptor longer than defined is valid, its extra bytes skipped. ACM with a 9-byte notification
// endpoint, a 10-byte data interface and 9-byte (audio-style) bulk endpoints, then the next function's interface.
static const uint8_t acm_extended[] = {
  9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
  5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_HEADER, U16_TO_U8S_LE(0x0120),
  4, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_ABSTRACT_CONTROL_MANAGEMENT, 0x02,
  9, TUSB_DESC_ENDPOINT, EP_NOTIF, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 16, 0xA5, 0xA5,
  10, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0, 0xA5,
  9, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0, 0xA5, 0xA5,
  9, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0, 0xA5, 0xA5,
};
#define ACM_EXTENDED_LEN (sizeof(acm_extended))

void test_acm_open_walks_extended_descriptors(void) {
  // trailing bytes of another function are not consumed
  uint8_t desc[ACM_EXTENDED_LEN + 9];
  memcpy(desc, acm_extended, ACM_EXTENDED_LEN);
  const uint8_t next_itf[9] = {9, TUSB_DESC_INTERFACE, 2, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0};
  memcpy(desc + ACM_EXTENDED_LEN, next_itf, sizeof(next_itf));
  TEST_ASSERT_EQUAL(ACM_EXTENDED_LEN, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_EQUAL(3, opened_count);
}

// A descriptor whose bLength runs past the span is not opened, wherever it sits
void test_acm_open_rejects_truncated_descriptors(void) {
  const uint16_t cut[] = {
    ACM_EXTENDED_LEN - 1,      // last bulk endpoint
    ACM_EXTENDED_LEN - 9 - 1,  // first bulk endpoint
    9 + 5 + 4 + 9 - 1,         // notification endpoint
  };
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(cut); i++) {
    TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) acm_extended, cut[i]));
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));
  }
}

// The notification endpoint must be interrupt: any other type is not opened
void test_acm_open_notification_endpoint_type(void) {
  uint8_t desc[ACM_EXTENDED_LEN];
  memcpy(desc, acm_extended, ACM_EXTENDED_LEN);
  uint8_t *notif_xfer = &desc[9 + 5 + 4 + 3];

  const uint8_t types[] = {TUSB_XFER_ISOCHRONOUS, TUSB_XFER_BULK};
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(types); i++) {
    *notif_xfer = types[i];
    TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));
    TEST_ASSERT_EQUAL(0, opened_count);
  }
}

void test_ftdi_open_walks_extended_endpoints(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    9, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0, 0xA5, 0xA5,
    9, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0, 0xA5, 0xA5,
  };
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc) - 1));
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
}

// A span ending inside the second endpoint is rejected before either endpoint is opened
void test_ftdi_open_truncated_second_endpoint_opens_none(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc) - 3));
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));
  TEST_ASSERT_EQUAL(0, opened_count);
}

#define VENDOR_ITF        9, TUSB_DESC_INTERFACE, 0, 0, 3, TUSB_CLASS_VENDOR_SPECIFIC, 0, 0, 0
#define VENDOR_EP_OUT     7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0
#define VENDOR_EP_IN      7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0
#define VENDOR_EP_NOTIF   7, TUSB_DESC_ENDPOINT, EP_NOTIF, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 1

// CH34x and PL2303 open each endpoint as they parse it: a span short of three minimum-size endpoints opens none
void test_vendor_open_short_span_opens_none(void) {
  static const struct {
    uint16_t vid, pid;
    uint8_t desc[9 + 3 * 7];
  } vendor[] = {
    {0x1a86, 0x7523, {VENDOR_ITF, VENDOR_EP_OUT, VENDOR_EP_IN, VENDOR_EP_NOTIF}}, // CH34x: bulk pair first
    {0x067b, 0x2303, {VENDOR_ITF, VENDOR_EP_NOTIF, VENDOR_EP_OUT, VENDOR_EP_IN}}, // PL2303: notification first
  };
  for (uint8_t i = 0; i < TU_ARRAY_SIZE(vendor); i++) {
    device_desc.idVendor  = vendor[i].vid;
    device_desc.idProduct = vendor[i].pid;
    const tusb_desc_interface_t *itf = (const tusb_desc_interface_t *) vendor[i].desc;
    const uint16_t len = sizeof(vendor[i].desc);

    opened_count = 0;
    TEST_ASSERT_EQUAL(0, cdch_open(0, DEV_ADDR, itf, len - 7));
    TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));
    TEST_ASSERT_EQUAL(0, opened_count);

    TEST_ASSERT_EQUAL(len, cdch_open(0, DEV_ADDR, itf, len));
    TEST_ASSERT_EQUAL(3, opened_count);
    cdch_close(DEV_ADDR);
  }
}

// usbh closes the drivers of a device whose configuration failed to parse: an interface the application never got
// tuh_cdc_mount_cb() for gets no tuh_cdc_umount_cb()
void test_close_unmounted_interface_skips_umount_cb(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  cdch_close(DEV_ADDR);
  TEST_ASSERT_EQUAL(0, umount_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));

  open_ftdi(0x0600, 0);
  cdch_close(DEV_ADDR);
  TEST_ASSERT_EQUAL(1, umount_count);
}

// A slot freed by one device starts clean for the next: the ACM notification endpoint must not route a completion
// on that address to the FTDI interface now in the slot
void test_reused_slot_drops_previous_notification_endpoint(void) {
  const uint8_t acm[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    7, TUSB_DESC_ENDPOINT, EP_NOTIF, TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(8), 16,
    9, TUSB_DESC_INTERFACE, 1, 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  TEST_ASSERT_EQUAL(sizeof(acm), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) acm, sizeof(acm)));
  cdch_close(DEV_ADDR);

  open_ftdi(0x0600, 0);
  TEST_ASSERT_FALSE(cdch_xfer_cb(DEV_ADDR, EP_NOTIF, XFER_RESULT_SUCCESS, 0));
}

// Each 232BM-type chip encodes 3 Mbaud with divisor zero; channel encoding differs.
void test_ft232b_3mbaud_sends_zero_divisor(void) {
  check_baudrate(open_ftdi(0x0400, 0), 3000000, 0, 0);
}

void test_ft2232c_3mbaud_keeps_channel_b_with_zero_divisor(void) {
  check_baudrate(open_ftdi(0x0500, 1), 3000000, 0, 2);
}

void test_ft232r_3mbaud_sends_zero_divisor(void) {
  check_baudrate(open_ftdi(0x0600, 0), 3000000, 0, 0);
}

void test_ftx_3mbaud_keeps_channel_a_with_zero_divisor(void) {
  check_baudrate(open_ftdi(0x1000, 0), 3000000, 0, 1);
}

void test_sio_300baud_sends_zero_divisor(void) {
  check_baudrate(open_ftdi(0x0100, 0), 300, 0, 0);
}

void test_ft232b_rate_rounding_to_3mbaud_sends_zero_divisor(void) {
  check_baudrate(open_ftdi(0x0400, 0), 2900000, 0, 0);
}

void test_ft232b_nonzero_divisor_still_works(void) {
  check_baudrate(open_ftdi(0x0400, 0), 1000000, 3, 0);
}

void test_ft232b_invalid_rates_send_no_request(void) {
  const uint8_t idx = open_ftdi(0x0400, 0);
  TEST_ASSERT_FALSE(tuh_cdc_set_baudrate(idx, 0, baudrate_complete, 0x1234));
  TEST_ASSERT_FALSE(tuh_cdc_set_baudrate(idx, 3000001, baudrate_complete, 0x1234));
  TEST_ASSERT_EQUAL(0, request_count);
  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(0, callback_count);
}

static xfer_result_t line_coding_result;

static void line_coding_complete(tuh_xfer_t *xfer) {
  TEST_ASSERT_EQUAL_HEX32(0x5678, xfer->user_data);
  line_coding_result = xfer->result;
  callback_count++;
}

// the data format stage fails to queue after the baudrate stage: the caller still gets a failed completion, as
// enumeration does when it sets the line coding on mount (#4064)
void test_line_coding_data_format_not_queued_completes_failed(void) {
  const uint8_t idx = open_ftdi(0x0400, 0);
  const cdc_line_coding_t coding = {.bit_rate = 9600, .stop_bits = 0, .parity = 0, .data_bits = 5};
  line_coding_result = XFER_RESULT_SUCCESS;

  TEST_ASSERT_TRUE(tuh_cdc_set_line_coding(idx, &coding, line_coding_complete, 0x5678));
  TEST_ASSERT_EQUAL(1, request_count);
  TEST_ASSERT_EQUAL_HEX8(3, pending_setup.bRequest); // FTDI SET_BAUDRATE
  complete_request();

  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(1, request_count);
  TEST_ASSERT_EQUAL(1, callback_count);
  TEST_ASSERT_EQUAL(XFER_RESULT_FAILED, line_coding_result);
}

void test_sio_unsupported_rate_sends_no_request(void) {
  const uint8_t idx = open_ftdi(0x0100, 0);
  TEST_ASSERT_FALSE(tuh_cdc_set_baudrate(idx, 12345, baudrate_complete, 0x1234));
  TEST_ASSERT_EQUAL(0, request_count);
  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(0, callback_count);
}

// usbh fails the in-flight configuration request on unplug before closing the driver: configuration stops there and
// the interface stays for cdch_close() to release
void test_set_config_unplug_stops_configuration(void) {
  device_desc.idVendor = 0x0403;
  device_desc.idProduct = 0x6001;
  device_desc.bcdDevice = 0x0600;
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 2, TUSB_CLASS_VENDOR_SPECIFIC, 0xff, 0xff, 0,
    7, TUSB_DESC_ENDPOINT, EP_OUT, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
    7, TUSB_DESC_ENDPOINT, EP_IN, TUSB_XFER_BULK, U16_TO_U8S_LE(EP_SIZE), 0,
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_TRUE(cdch_set_config(DEV_ADDR, 0));

  device_connected = false;
  tuh_xfer_t xfer = pending_xfer;
  xfer.result = XFER_RESULT_FAILED;
  pending = false;
  xfer.complete_cb(&xfer);

  TEST_ASSERT_FALSE(pending);
  TEST_ASSERT_EQUAL(0, configured_count);
  TEST_ASSERT_EQUAL(0, tuh_cdc_itf_get_index(DEV_ADDR, 0));
  TEST_ASSERT_FALSE(tuh_cdc_mounted(0));
}

// usbh closes every driver when a later interface fails to bind: an interface never configured was never reported
// mounted, so its close reports no unmount either, while a mounted one does
void test_close_reports_umount_only_for_mounted_interface(void) {
  open_ftdi_unconfigured(0x0600, 0);
  cdch_close(DEV_ADDR);
  TEST_ASSERT_EQUAL(0, umount_count);
  TEST_ASSERT_EQUAL(TUSB_INDEX_INVALID_8, tuh_cdc_itf_get_index(DEV_ADDR, 0));

  open_ftdi(0x0600, 0);
  cdch_close(DEV_ADDR);
  TEST_ASSERT_EQUAL(1, umount_count);
}

//--------------------------------------------------------------------+
// Blocking setters
//--------------------------------------------------------------------+
enum { SET_CONTROL_LINE_STATE, SET_BAUDRATE, SET_DATA_FORMAT, SET_LINE_CODING };

static const cdc_line_coding_t new_coding = {.bit_rate = 115200, .stop_bits = 2, .parity = 1, .data_bits = 7};
static const uint16_t new_line_state = CDC_CONTROL_LINE_STATE_DTR | CDC_CONTROL_LINE_STATE_RTS;

static bool set_blocking(uint8_t idx, uint8_t setter, uintptr_t user_data) {
  switch (setter) {
    case SET_CONTROL_LINE_STATE:
      return tuh_cdc_set_control_line_state(idx, new_line_state, NULL, user_data);
    case SET_BAUDRATE:
      return tuh_cdc_set_baudrate(idx, new_coding.bit_rate, NULL, user_data);
    case SET_DATA_FORMAT:
      return tuh_cdc_set_data_format(idx, new_coding.stop_bits, new_coding.parity, new_coding.data_bits, NULL,
                                     user_data);
    default:
      return tuh_cdc_set_line_coding(idx, &new_coding, NULL, user_data);
  }
}

// the line state the setter caches once its request succeeded
static void apply_setter(uint8_t setter, cdc_line_coding_t *coding, uint16_t *line_state) {
  switch (setter) {
    case SET_CONTROL_LINE_STATE:
      *line_state = new_line_state;
      break;
    case SET_BAUDRATE:
      coding->bit_rate = new_coding.bit_rate;
      break;
    case SET_DATA_FORMAT:
      coding->stop_bits = new_coding.stop_bits;
      coding->parity    = new_coding.parity;
      coding->data_bits = new_coding.data_bits;
      break;
    default:
      *coding = new_coding;
      break;
  }
}

static void assert_line(uint8_t idx, const cdc_line_coding_t *coding, uint16_t line_state) {
  cdc_line_coding_t actual_coding;
  uint16_t actual_state;
  TEST_ASSERT_TRUE(tuh_cdc_get_line_coding_local(idx, &actual_coding));
  TEST_ASSERT_TRUE(tuh_cdc_get_control_line_state_local(idx, &actual_state));
  TEST_ASSERT_EQUAL_MEMORY(coding, &actual_coding, sizeof(cdc_line_coding_t));
  TEST_ASSERT_EQUAL_HEX16(line_state, actual_state);
}

// a blocking setter caches the line state only once its request succeeded, a STALL or a request the HCD refused
// (FAILED) leaves it; the result reaches a non-zero user_data either way
static void check_blocking_setter(uint8_t idx, uint8_t setter) {
  cdc_line_coding_t coding;
  uint16_t line_state;
  TEST_ASSERT_TRUE(tuh_cdc_get_line_coding_local(idx, &coding));
  TEST_ASSERT_TRUE(tuh_cdc_get_control_line_state_local(idx, &line_state));

  static const xfer_result_t failures[] = {XFER_RESULT_FAILED, XFER_RESULT_STALLED};
  for (size_t i = 0; i < TU_ARRAY_SIZE(failures); i++) {
    blocking_result = failures[i];
    xfer_result_t result = XFER_RESULT_INVALID;
    TEST_ASSERT_TRUE(set_blocking(idx, setter, (uintptr_t) &result));
    TEST_ASSERT_EQUAL(failures[i], result);
    assert_line(idx, &coding, line_state);
  }

  blocking_result = XFER_RESULT_FAILED;
  TEST_ASSERT_TRUE(set_blocking(idx, setter, 0));
  assert_line(idx, &coding, line_state);

  blocking_result = XFER_RESULT_SUCCESS;
  xfer_result_t result = XFER_RESULT_INVALID;
  TEST_ASSERT_TRUE(set_blocking(idx, setter, (uintptr_t) &result));
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, result);
  apply_setter(setter, &coding, &line_state);
  assert_line(idx, &coding, line_state);
  TEST_ASSERT_FALSE(pending);
}

// ACM sends the whole line coding for a baudrate or data format: start from a valid one
static uint8_t open_acm(void) {
  const uint8_t desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 0, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, 0, 0,
    4, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_ABSTRACT_CONTROL_MANAGEMENT, 0x02, // supports line requests
  };
  TEST_ASSERT_EQUAL(sizeof(desc), cdch_open(0, DEV_ADDR, (const tusb_desc_interface_t *) desc, sizeof(desc)));
  TEST_ASSERT_TRUE(cdch_set_config(DEV_ADDR, 0));
  TEST_ASSERT_FALSE(pending);
  const uint8_t idx = tuh_cdc_itf_get_index(DEV_ADDR, 0);
  TEST_ASSERT_TRUE(tuh_cdc_mounted(idx));

  const cdc_line_coding_t coding = {.bit_rate = 9600, .stop_bits = 0, .parity = 0, .data_bits = 8};
  TEST_ASSERT_TRUE(tuh_cdc_set_line_coding(idx, &coding, NULL, 0));
  assert_line(idx, &coding, 0);
  request_count = 0;
  return idx;
}

// ACM sends SET_LINE_CODING for each line coding setter, through the driver's set_line_coding for the last
void test_acm_blocking_setters_cache_line_on_success_only(void) {
  for (uint8_t setter = SET_CONTROL_LINE_STATE; setter <= SET_LINE_CODING; setter++) {
    if (setter != SET_CONTROL_LINE_STATE) {
      tearDown();
      setUp();
    }
    check_blocking_setter(open_acm(), setter);
  }
}

void test_ftdi_blocking_setters_cache_line_on_success_only(void) {
  for (uint8_t setter = SET_CONTROL_LINE_STATE; setter <= SET_DATA_FORMAT; setter++) {
    if (setter != SET_CONTROL_LINE_STATE) {
      tearDown();
      setUp();
    }
    check_blocking_setter(open_ftdi(0x0600, 0), setter);
  }
}

// FTDI sets the line coding in two requests: a failed first stage stops there, uncached, and reports false
void test_ftdi_blocking_line_coding_caches_on_success_only(void) {
  const uint8_t idx = open_ftdi(0x0600, 0);
  const cdc_line_coding_t zero_coding = {0};

  blocking_result = XFER_RESULT_STALLED;
  xfer_result_t result = XFER_RESULT_INVALID;
  TEST_ASSERT_FALSE(set_blocking(idx, SET_LINE_CODING, (uintptr_t) &result));
  TEST_ASSERT_EQUAL(XFER_RESULT_STALLED, result);
  TEST_ASSERT_EQUAL(1, request_count);
  assert_line(idx, &zero_coding, 0);

  blocking_result = XFER_RESULT_SUCCESS;
  TEST_ASSERT_TRUE(set_blocking(idx, SET_LINE_CODING, (uintptr_t) &result));
  TEST_ASSERT_EQUAL(XFER_RESULT_SUCCESS, result);
  TEST_ASSERT_EQUAL(3, request_count);
  assert_line(idx, &new_coding, 0);
}
