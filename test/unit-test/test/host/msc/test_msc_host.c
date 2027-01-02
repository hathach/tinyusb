/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"
#include "tusb_option.h"
#include "host/usbh.h"
#include "host/usbh_pvt.h"
#include "class/msc/msc_host.h"

TEST_SOURCE_FILE("msc_host.c")

enum {
  DADDR     = 1,
  ITF_NUM   = 2, // not 0, so an interface number the driver loses or zeroes shows
  EP_OUT    = 0x01,
  EP_IN     = 0x81,
  MAX_XFERS = 8,
  MAX_CTRL  = 8,
  BULK_MPS  = 512, // the test's bulk endpoints: a CSW or a data tail is armed as one whole packet
};

static uint8_t  xfer_ep[MAX_XFERS];
static uint8_t *xfer_buf[MAX_XFERS];
static uint16_t xfer_len[MAX_XFERS];
static uint8_t  xfer_count;
static uint8_t  xfer_fail_index; // xfer_count value whose submission fails
static uint8_t  complete_count;
static uint8_t  set_config_count;
static uint8_t  set_config_daddr;
static uint8_t  set_config_itf;
static msc_csw_t complete_csw;
static uint32_t  last_cbw_tag; // the device echoes it in the CSW
static bool     retry_submitted;
static uint8_t  enum_buf[64];
static uint8_t  data[98304];

static uint8_t opened_ep[4];
static uint8_t opened_count;
static bool    parse_fail; // tu_desc_edpt_pair_parse() refuses the pair

// the common pair parse, tested in test_tu_desc_edpt_pair_parse
const uint8_t *tu_desc_edpt_pair_parse(const uint8_t *p_desc, const uint8_t *desc_end, uint8_t ep_count,
                                       uint8_t xfer_type, const tusb_desc_endpoint_t **ep_out,
                                       const tusb_desc_endpoint_t **ep_in) {
  TEST_ASSERT_EQUAL(2, ep_count);
  TEST_ASSERT_EQUAL(TUSB_XFER_BULK, xfer_type);
  TU_VERIFY(!parse_fail, NULL);
  const tusb_desc_endpoint_t *eps[2];
  for (uint8_t i = 0; i < 2; i++) {
    TU_VERIFY(tu_desc_len_valid(p_desc, desc_end, sizeof(tusb_desc_endpoint_t)), NULL);
    eps[i] = (const tusb_desc_endpoint_t *) p_desc;
    p_desc = tu_desc_next(p_desc);
  }
  const bool first_is_in = (TUSB_DIR_IN == tu_edpt_dir(eps[0]->bEndpointAddress));
  *ep_in  = eps[first_is_in ? 0 : 1];
  *ep_out = eps[first_is_in ? 1 : 0];
  return p_desc;
}

bool tuh_edpt_open(uint8_t daddr, const tusb_desc_endpoint_t *desc_ep) {
  (void) daddr;
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(opened_ep), opened_count);
  opened_ep[opened_count++] = desc_ep->bEndpointAddress;
  return true;
}

static tuh_xfer_t ctrl_xfer;
static tusb_control_request_t ctrl_req[MAX_CTRL]; // the caller's setup is on its stack
static uint8_t ctrl_count;                        // submissions attempted
static uint8_t ctrl_fail_index;                   // ctrl_count value whose submission fails

bool tuh_control_xfer(tuh_xfer_t *xfer) {
  TEST_ASSERT_LESS_THAN(MAX_CTRL, ctrl_count);
  const uint8_t index = ctrl_count++;
  ctrl_req[index]     = *xfer->setup;
  ctrl_xfer           = *xfer;
  ctrl_xfer.setup     = &ctrl_req[index];
  return index != ctrl_fail_index;
}

// complete the last control transfer; its callback may submit the next one
static void complete_ctrl(xfer_result_t result) {
  tuh_xfer_t ctrl = ctrl_xfer;
  ctrl.result = result;
  ctrl.complete_cb(&ctrl);
}

static uint8_t clear_stall_ep[MAX_CTRL];
static uint8_t clear_stall_count;
static uint8_t clear_stall_fail_ep;

bool usbh_edpt_clear_stall(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  TEST_ASSERT_LESS_THAN(TU_ARRAY_SIZE(clear_stall_ep), clear_stall_count);
  clear_stall_ep[clear_stall_count++] = ep_addr;
  return ep_addr != clear_stall_fail_ep;
}

static bool device_connected; // false once usbh starts removing the device, ahead of tuh_umount_cb()

bool tuh_connected(uint8_t daddr) {
  (void) daddr;
  return device_connected;
}

uint8_t *usbh_get_enum_buf(void) {
  return enum_buf;
}

static uint32_t now_ms;

uint32_t tusb_time_millis_api(void) {
  return now_ms;
}

void usbh_driver_set_config_complete(uint8_t dev_addr, uint8_t itf_num) {
  set_config_daddr = dev_addr;
  set_config_itf   = itf_num;
  set_config_count++;
}

static uint8_t busy_ep;
static uint8_t claimed_ep;              // claimed and not yet submitted or released, 0 for none
static void (*claim_preempt)(void);     // runs once inside the next claim, as another task would

bool usbh_edpt_claim(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  void (*preempt)(void) = claim_preempt;
  claim_preempt = NULL;
  if (preempt != NULL) {
    preempt();
  }
  if (ep_addr == claimed_ep || ep_addr == busy_ep) {
    return false;
  }
  claimed_ep = ep_addr;
  return true;
}

bool usbh_edpt_release(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  if (ep_addr != claimed_ep) {
    return false;
  }
  claimed_ep = 0;
  return true;
}

bool usbh_edpt_busy(uint8_t dev_addr, uint8_t ep_addr) {
  (void) dev_addr;
  return ep_addr == busy_ep;
}

bool usbh_edpt_xfer_with_callback(uint8_t dev_addr, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes,
                                  tuh_xfer_cb_t complete_cb, uintptr_t user_data) {
  (void) dev_addr;
  (void) complete_cb;
  (void) user_data;
  TEST_ASSERT_LESS_THAN(MAX_XFERS, xfer_count);
  if (ep_addr == claimed_ep) {
    claimed_ep = 0; // usbh drops it once the transfer ends, which these tests drive themselves
  }
  xfer_ep[xfer_count]  = ep_addr;
  xfer_buf[xfer_count] = buffer;
  xfer_len[xfer_count] = total_bytes;
  if (ep_addr == EP_OUT && total_bytes == sizeof(msc_cbw_t)) {
    last_cbw_tag = ((const msc_cbw_t *) buffer)->tag;
  }
  return xfer_count++ != xfer_fail_index;
}

static bool record_complete(uint8_t daddr, const tuh_msc_complete_data_t *cb_data) {
  (void) daddr;
  complete_count++;
  complete_csw = *cb_data->csw;
  return true;
}

static uint8_t desc_buf[64];
static uint16_t bulk_mps; // wMaxPacketSize of both bulk endpoints build_bot() makes, BULK_MPS unless a test changes it

// interface + two endpoint descriptors with the given bLength each, packed back to back; padding bytes are 0xA5
static uint16_t build_bot(uint8_t itf_len, uint8_t num_ep, uint8_t ep1_len, uint8_t ep1_addr, uint8_t ep2_len,
                          uint8_t ep2_addr) {
  memset(desc_buf, 0xA5, sizeof(desc_buf));
  const tusb_desc_interface_t itf = {itf_len, TUSB_DESC_INTERFACE, ITF_NUM, 0, num_ep, TUSB_CLASS_MSC,
                                     MSC_SUBCLASS_SCSI, MSC_PROTOCOL_BOT, 0};
  const tusb_desc_endpoint_t ep1 = {ep1_len, TUSB_DESC_ENDPOINT, ep1_addr, {.xfer = TUSB_XFER_BULK}, bulk_mps, 0};
  const tusb_desc_endpoint_t ep2 = {ep2_len, TUSB_DESC_ENDPOINT, ep2_addr, {.xfer = TUSB_XFER_BULK}, bulk_mps, 0};
  // each descriptor writes its standard fields, the next one starts at its bLength
  memcpy(desc_buf, &itf, sizeof(itf));
  uint16_t len = itf_len;
  memcpy(desc_buf + len, &ep1, sizeof(ep1));
  len += ep1_len;
  memcpy(desc_buf + len, &ep2, sizeof(ep2));
  return (uint16_t) (len + ep2_len);
}

// a rejected interface opens no endpoint, an accepted one opens both bulk endpoints, OUT then IN.
// Opens on a fresh device: an address that already has an interface refuses another one.
static void open_expect_at(uint8_t daddr, uint16_t max_len, uint16_t expected) {
  msch_close(daddr);
  opened_count = 0;
  TEST_ASSERT_EQUAL(expected, msch_open(0, daddr, (const tusb_desc_interface_t *) desc_buf, max_len));
  if (expected == 0) {
    TEST_ASSERT_EQUAL(0, opened_count);
  } else {
    const tusb_desc_endpoint_t *ep1 = (const tusb_desc_endpoint_t *) tu_desc_next(desc_buf);
    const tusb_desc_endpoint_t *ep2 = (const tusb_desc_endpoint_t *) tu_desc_next(ep1);
    TEST_ASSERT_EQUAL(2, opened_count);
    const bool ep1_is_in = (TUSB_DIR_IN == tu_edpt_dir(ep1->bEndpointAddress));
    TEST_ASSERT_EQUAL_HEX8((ep1_is_in ? ep2 : ep1)->bEndpointAddress, opened_ep[0]);
    TEST_ASSERT_EQUAL_HEX8((ep1_is_in ? ep1 : ep2)->bEndpointAddress, opened_ep[1]);
  }
}

static void open_expect(uint16_t max_len, uint16_t expected) {
  open_expect_at(DADDR, max_len, expected);
}

static void check_open(uint8_t itf_len, uint8_t num_ep, uint8_t out_len, uint8_t in_len, uint16_t expected) {
  open_expect(build_bot(itf_len, num_ep, out_len, EP_OUT, in_len, EP_IN), expected);
}

// like the enumeration and msc_file_explorer, issue the next command straight from the callback
static bool retry_complete(uint8_t daddr, const tuh_msc_complete_data_t *cb_data) {
  (void) record_complete(daddr, cb_data);
  retry_submitted = tuh_msc_test_unit_ready(daddr, 0, record_complete, 0);
  return true;
}

static uint8_t mount_count;

void tuh_msc_mount_cb(uint8_t dev_addr) {
  (void) dev_addr;
  mount_count++;
}

void tuh_msc_umount_cb(uint8_t dev_addr) {
  (void) dev_addr;
}

static void open_bot_interface(void) {
  check_open(9, 2, 7, 7, 9 + 2 * 7);
}

// usbh resumes enumeration from the interface it is told completed
static void assert_config_completed(void) {
  TEST_ASSERT_EQUAL(1, set_config_count);
  TEST_ASSERT_EQUAL(DADDR, set_config_daddr);
  TEST_ASSERT_EQUAL(ITF_NUM, set_config_itf);
}

static void mount_bot_interface(void) {
  open_bot_interface();
  TEST_ASSERT_TRUE(msch_set_config(DADDR, ITF_NUM));
}

static void reply_csw_raw(const msc_csw_t *csw) {
  memcpy(xfer_buf[xfer_count - 1], csw, sizeof(*csw));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(msc_csw_t)));
}

static void reply_csw(uint8_t status) {
  const msc_csw_t csw = {.signature = MSC_CSW_SIGNATURE, .tag = last_cbw_tag, .status = status};
  reply_csw_raw(&csw);
}

static void reply_csw_passed(void) {
  reply_csw(MSC_CSW_STATUS_PASSED);
}

// msch_set_config() queues Get Max LUN; complete it with a chosen response byte / result. Test Unit Ready follows.
static void complete_get_maxlun(uint8_t resp_byte, xfer_result_t result) {
  enum_buf[0] = resp_byte;
  complete_ctrl(result);
}

// Get Max LUN STALLs (one LUN)
static void get_max_lun_stalled(void) {
  complete_get_maxlun(0x00, XFER_RESULT_STALLED);
}

// Get Max LUN reports one LUN; drop the Test Unit Ready that follows
static void get_max_lun_one(void) {
  complete_get_maxlun(0x00, XFER_RESULT_SUCCESS);
  xfer_count = 0;
}

// run Get Max LUN, Test Unit Ready and Read Capacity 10 to completion
static void enumerate(void) {
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw_passed();

  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  scsi_read_capacity10_resp_t cap;
  cap.last_lba   = tu_htonl(1023);
  cap.block_size = tu_htonl(512);
  memcpy(xfer_buf[xfer_count - 1], &cap, sizeof(cap));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(cap)));
  reply_csw_passed();

  TEST_ASSERT_TRUE(tuh_msc_mounted(DADDR));
  assert_config_completed();
  xfer_count = 0;
}

void setUp(void) {
  xfer_count      = 0;
  xfer_fail_index = UINT8_MAX;
  complete_count  = 0;
  set_config_count = 0;
  mount_count     = 0;
  retry_submitted = false;
  ctrl_count      = 0;
  ctrl_fail_index = UINT8_MAX;
  clear_stall_count   = 0;
  clear_stall_fail_ep = 0;
  busy_ep         = 0;
  claimed_ep      = 0;
  claim_preempt   = NULL;
  device_connected = true;
  now_ms          = 0;
  bulk_mps        = BULK_MPS;
  parse_fail      = false;
  msch_init();
  mount_bot_interface();
}

void tearDown(void) {}

void test_msc_host_open_valid(void) {
  check_open(9, 2, 7, 7, 9 + 2 * 7);
}

// USB 2.0 9.5: a longer descriptor is valid, its extra bytes are ignored and the next descriptor follows its bLength
void test_msc_host_open_accepts_longer_descriptors(void) {
  check_open(12, 2, 7, 7, 12 + 2 * 7);
  check_open(9, 2, 9, 9, 9 + 2 * 9);
}

// check_open lists OUT first; an IN-first interface still opens OUT first
void test_msc_host_open_in_first(void) {
  open_expect(build_bot(9, 2, 7, EP_IN, 7, EP_OUT), 9 + 2 * 7);
  open_expect(build_bot(12, 2, 9, EP_IN, 9, EP_OUT), 12 + 2 * 9);
}

// BOT allows 8-byte bulk endpoints: the 13-byte CSW spans two packets and is armed as 16 bytes, not one packet
void test_msc_host_csw_over_small_packets(void) {
  msch_close(DADDR);
  bulk_mps = 8;
  mount_bot_interface();
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t))); // TUR CBW
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[xfer_count - 1]);
  TEST_ASSERT_EQUAL(16, xfer_len[xfer_count - 1]);
  const uint8_t count = xfer_count;
  reply_csw_passed(); // 8 + 5 bytes, one transfer
  // the CSW was taken: enumeration goes on with READ CAPACITY's CBW, a rejected CSW desyncs instead
  TEST_ASSERT_EQUAL(count + 1, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[xfer_count - 1]);
}

// The endpoint buffers are per device: a second device opens beside the first, whatever CFG_TUH_MSC (1 here)
void test_msc_host_second_device_opens(void) {
  const uint16_t len = build_bot(9, 2, 7, EP_OUT, 7, EP_IN);
  open_expect_at(DADDR, len, len);
  open_expect_at(DADDR + 1, len, len);
}

void test_msc_host_open_rejects_bad_num_endpoints(void) {
  check_open(9, 1, 7, 7, 0);
  check_open(9, 3, 7, 7, 0);
}

void test_msc_host_open_rejects_short_interface(void) {
  check_open(8, 2, 7, 7, 0);
}

void test_msc_host_open_rejects_short_endpoint(void) {
  check_open(9, 2, 6, 7, 0);
  check_open(9, 2, 7, 6, 0);
  check_open(9, 2, 7, 3, 0); // last in the span: fits by its bLength, fields read past it

  // zero bLength: tu_desc_next() would not advance
  build_bot(9, 2, 7, EP_OUT, 7, EP_IN);
  desc_buf[9] = 0;
  open_expect(23, 0);
}

void test_msc_host_open_rejects_descriptor_past_end(void) {
  // interface claims the whole span, the endpoints start at its end
  build_bot(23, 2, 7, EP_OUT, 7, EP_IN);
  open_expect(23, 0);

  // second endpoint's bLength runs one byte past the end
  build_bot(9, 2, 7, EP_OUT, 8, EP_IN);
  open_expect(23, 0);

  // interface itself longer than the span
  build_bot(9, 2, 7, EP_OUT, 7, EP_IN);
  open_expect(8, 0);
}

// usbh addresses a hub-class device above CFG_TUH_DEVICE_MAX and still offers its interfaces to every driver
void test_msc_host_open_rejects_hub_address(void) {
  open_expect_at(CFG_TUH_DEVICE_MAX + 1, build_bot(9, 2, 7, EP_OUT, 7, EP_IN), 0);
}

// open without closing the address first, as usbh offers each interface of one device; returns the claimed length
static uint16_t open_on_device(uint8_t itf_num, uint8_t ep_out, uint8_t ep_in) {
  const uint16_t len = build_bot(9, 2, 7, ep_out, 7, ep_in);
  ((tusb_desc_interface_t *) desc_buf)->bInterfaceNumber = itf_num;
  opened_count = 0;
  return msch_open(0, DADDR, (const tusb_desc_interface_t *) desc_buf, len);
}

// The state is per device (#4480): a second Bulk-Only interface is left unclaimed, opening none of its endpoints, and
// the first one keeps its endpoints and interface number and still enumerates
void test_msc_host_open_second_interface_refused(void) {
  msch_close(DADDR);
  TEST_ASSERT_EQUAL(9 + 2 * 7, open_on_device(ITF_NUM, EP_OUT, EP_IN));
  TEST_ASSERT_EQUAL(0, open_on_device(ITF_NUM + 1, 0x02, 0x82));
  TEST_ASSERT_EQUAL(0, opened_count);

  TEST_ASSERT_TRUE(msch_set_config(DADDR, ITF_NUM));
  TEST_ASSERT_EQUAL(ITF_NUM, ctrl_req[ctrl_count - 1].wIndex); // Get Max LUN
  enumerate();
  // Test Unit Ready went out on the first interface's endpoints
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[0]);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[1]);
}

// usbh ignores set_config's result: an interface number the driver did not open still ends the configuration
void test_msc_host_set_config_unopened_interface_completes(void) {
  const uint8_t ctrl_before = ctrl_count;
  set_config_count = 0;
  TEST_ASSERT_FALSE(msch_set_config(DADDR, ITF_NUM + 1));
  TEST_ASSERT_EQUAL(1, set_config_count);
  TEST_ASSERT_EQUAL(DADDR, set_config_daddr);
  TEST_ASSERT_EQUAL(ITF_NUM + 1, set_config_itf);
  TEST_ASSERT_EQUAL(ctrl_before, ctrl_count);

  msch_close(DADDR);
  set_config_count = 0;
  TEST_ASSERT_FALSE(msch_set_config(DADDR, ITF_NUM));
  TEST_ASSERT_EQUAL(1, set_config_count);
  TEST_ASSERT_EQUAL(ctrl_before, ctrl_count);
}

// a device removed between open and set config is closed too, so the next device at its address opens
void test_msc_host_close_before_set_config_allows_reopen(void) {
  msch_close(DADDR);
  TEST_ASSERT_EQUAL(9 + 2 * 7, open_on_device(ITF_NUM, EP_OUT, EP_IN));
  msch_close(DADDR);
  TEST_ASSERT_EQUAL(9 + 2 * 7, open_on_device(ITF_NUM, EP_OUT, EP_IN));
  TEST_ASSERT_EQUAL(2, opened_count);
}

// A pair tu_desc_edpt_pair_parse() refuses leaves the interface unclaimed: no state published, the address opens later
void test_msc_host_open_pair_parse_refused_publishes_nothing(void) {
  parse_fail = true;
  check_open(9, 2, 7, 7, 0);
  parse_fail = false;
  TEST_ASSERT_EQUAL(9 + 2 * 7, open_on_device(ITF_NUM, EP_OUT, EP_IN));
}

static void start_data_in_cb(tuh_msc_complete_cb_t complete_cb) {
  const msc_cbw_t cbw = {
    .signature = MSC_CBW_SIGNATURE, .tag = 0x1234, .total_bytes = sizeof(data), .dir = TUSB_DIR_IN_MASK};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, data, complete_cb, 0));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
}

static void start_data_in(void) {
  start_data_in_cb(record_complete);
}

// The CBW and CSW share the endpoint buffer: a command submitted from the completion callback must not change the
// status the callback reads afterwards
static uint8_t resubmit_status;
static bool resubmit_then_read_status(uint8_t daddr, const tuh_msc_complete_data_t *cb_data) {
  const msc_cbw_t next = {.signature = MSC_CBW_SIGNATURE, .tag = 0x9999, .dir = TUSB_DIR_IN_MASK};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(daddr, &next, NULL, NULL, 0));
  resubmit_status = cb_data->csw->status;
  return true;
}

static void start_no_data_cb(tuh_msc_complete_cb_t complete_cb);

void test_msc_host_status_kept_across_resubmit_from_callback(void) {
  enumerate();
  resubmit_status = 0xFF;
  start_no_data_cb(resubmit_then_read_status);
  reply_csw(MSC_CSW_STATUS_FAILED);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_FAILED, resubmit_status);
}

static void start_no_data_cb(tuh_msc_complete_cb_t complete_cb) {
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x1234};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, NULL, complete_cb, 0));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
}

// usbh_edpt_xfer() takes a 16-bit length, so a data stage of 64 KiB or more must be split into
// packet-aligned transfers rather than narrowed (98304 would otherwise become 32768).
void test_msc_host_data_stage_over_64k(void) {
  enumerate();
  start_data_in();
  TEST_ASSERT_EQUAL(2, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[1]);
  TEST_ASSERT_EQUAL_PTR(data, xfer_buf[1]);
  const uint16_t first = xfer_len[1];
  TEST_ASSERT_TRUE(first > sizeof(data) - UINT16_MAX);
  TEST_ASSERT_EQUAL(0, first % 512);

  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, first));
  TEST_ASSERT_EQUAL(3, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[2]);
  TEST_ASSERT_EQUAL_PTR(data + first, xfer_buf[2]);
  TEST_ASSERT_EQUAL(sizeof(data) - first, xfer_len[2]);

  // last data transfer done: status stage reads the CSW
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, xfer_len[2]));
  TEST_ASSERT_EQUAL(4, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[3]);
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[3]);
}

// A short transfer ends the data stage early: go straight to the CSW
void test_msc_host_data_stage_short_ends_early(void) {
  enumerate();
  start_data_in();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512));

  TEST_ASSERT_EQUAL(3, xfer_count);
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[2]);
}

static void start_data_in_len(uint32_t len) {
  memset(data, 0xA5, sizeof(data));
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x1234, .total_bytes = len, .dir = TUSB_DIR_IN_MASK};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, data, record_complete, 0));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
}

// A reply shorter than a packet (a 36-byte INQUIRY) is armed as a whole packet into the endpoint buffer: a device
// answering a full packet cannot write past the caller's buffer, and only the asked bytes are kept
void test_msc_host_short_reply_through_bounce_buffer(void) {
  enumerate();
  start_data_in_len(36);
  TEST_ASSERT_EQUAL(2, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[1]);
  TEST_ASSERT_TRUE(xfer_buf[1] != data);
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[1]);

  memset(xfer_buf[1], 0x5A, BULK_MPS);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, BULK_MPS)); // over-answers with a full packet
  for (uint32_t i = 0; i < 36; i++) {
    TEST_ASSERT_EQUAL_HEX8(0x5A, data[i]);
  }
  TEST_ASSERT_EQUAL_HEX8(0xA5, data[36]);

  TEST_ASSERT_EQUAL(3, xfer_count); // CSW next
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[2]);
  reply_csw_passed();
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(0, complete_csw.data_residue);
}

// Whole packets go straight to the caller's buffer, the tail through the endpoint buffer
void test_msc_host_data_tail_through_bounce_buffer(void) {
  enumerate();
  start_data_in_len(600);
  TEST_ASSERT_EQUAL(2, xfer_count);
  TEST_ASSERT_EQUAL_PTR(data, xfer_buf[1]);
  TEST_ASSERT_EQUAL(512, xfer_len[1]);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512));

  TEST_ASSERT_EQUAL(3, xfer_count);
  TEST_ASSERT_TRUE(xfer_buf[2] != data + 512);
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[2]);
  memset(xfer_buf[2], 0x5A, BULK_MPS);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 88));
  TEST_ASSERT_EQUAL_HEX8(0x5A, data[599]);
  TEST_ASSERT_EQUAL_HEX8(0xA5, data[600]);

  TEST_ASSERT_EQUAL(4, xfer_count); // CSW next
  reply_csw_passed();
  TEST_ASSERT_EQUAL(0, complete_csw.data_residue);
}

// A CSW transfer that fails or comes up short must not complete the command with the previous command's CSW
static void assert_status_stage_failed(xfer_result_t result, uint32_t len) {
  enumerate();
  start_no_data_cb(record_complete);
  reply_csw_passed(); // leaves a passed CSW behind in the buffer
  TEST_ASSERT_EQUAL(1, complete_count);

  start_data_in();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, result, len));
  TEST_ASSERT_EQUAL(2, complete_count);
  // a CSW built for this command, not the stale one (tag 0) left in the buffer
  TEST_ASSERT_EQUAL_HEX32(MSC_CSW_SIGNATURE, complete_csw.signature);
  TEST_ASSERT_EQUAL_HEX32(0x1234, complete_csw.tag);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PHASE_ERROR, complete_csw.status);
  TEST_ASSERT_EQUAL(sizeof(data) - 512, complete_csw.data_residue);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
}

void test_msc_host_status_stage_failed_not_stale_csw(void) {
  assert_status_stage_failed(XFER_RESULT_FAILED, 0);
}

void test_msc_host_status_stage_short_csw_fails(void) {
  assert_status_stage_failed(XFER_RESULT_SUCCESS, sizeof(msc_csw_t) - 1);
}

// BOT 1.0 6.3: a CSW that is not valid (signature, tag) or not meaningful (status, residue) is not reported as the
// device sent it: the command fails with a Phase Error and the interface waits for Reset Recovery (6.5)
static void assert_bad_csw_fails(uint32_t signature, uint32_t tag, uint8_t status, uint32_t residue) {
  enumerate();
  start_no_data_cb(record_complete);
  const msc_csw_t csw = {.signature = signature, .tag = tag, .data_residue = residue, .status = status};
  reply_csw_raw(&csw);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL_HEX32(MSC_CSW_SIGNATURE, complete_csw.signature);
  TEST_ASSERT_EQUAL_HEX32(0x1234, complete_csw.tag);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PHASE_ERROR, complete_csw.status);
  TEST_ASSERT_EQUAL(0, complete_csw.data_residue);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
}

void test_msc_host_csw_bad_signature_fails(void) {
  assert_bad_csw_fails(MSC_CBW_SIGNATURE, 0x1234, MSC_CSW_STATUS_PASSED, 0);
}

void test_msc_host_csw_tag_mismatch_fails(void) {
  assert_bad_csw_fails(MSC_CSW_SIGNATURE, 0x1235, MSC_CSW_STATUS_PASSED, 0);
}

void test_msc_host_csw_reserved_status_fails(void) {
  assert_bad_csw_fails(MSC_CSW_SIGNATURE, 0x1234, 3, 0);
}

void test_msc_host_csw_residue_above_length_fails(void) {
  assert_bad_csw_fails(MSC_CSW_SIGNATURE, 0x1234, MSC_CSW_STATUS_FAILED, 1);
}

// A failed CBW transfer leaves nothing pending: the command must still complete
void test_msc_host_cbw_failed_completes(void) {
  enumerate();
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x1234, .total_bytes = sizeof(data), .dir = TUSB_DIR_IN_MASK};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, data, record_complete, 0));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_FAILED, 0));
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL_HEX32(MSC_CSW_SIGNATURE, complete_csw.signature);
  TEST_ASSERT_EQUAL_HEX32(0x1234, complete_csw.tag);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PHASE_ERROR, complete_csw.status);
  TEST_ASSERT_EQUAL(sizeof(data), complete_csw.data_residue);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
}

// The LUN count is the GET_MAX_LUN response plus one, clamped to CFG_TUH_MSC_MAXLUN; a STALL means one LUN
void test_msc_host_max_lun_count(void) {
  const struct {
    uint8_t       resp;
    xfer_result_t result;
    uint8_t       count;
  } cases[] = {
    {0x00, XFER_RESULT_SUCCESS, 1},
    {0x0A, XFER_RESULT_SUCCESS, CFG_TUH_MSC_MAXLUN},
    {0x00, XFER_RESULT_STALLED, 1},
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    msch_close(DADDR);
    mount_bot_interface();
    complete_get_maxlun(cases[i].resp, cases[i].result);
    TEST_ASSERT_EQUAL(cases[i].count, tuh_msc_get_maxlun(DADDR));
  }
}

// GET_MAX_LUN FAILED, as usbh now reports one the HCD refused to start: one LUN, and Test Unit Ready follows
void test_msc_host_max_lun_failed_falls_back_to_one_lun(void) {
  xfer_count = 0;
  complete_get_maxlun(0x05, XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(1, tuh_msc_get_maxlun(DADDR));
  TEST_ASSERT_EQUAL(1, xfer_count);
  TEST_ASSERT_EQUAL(EP_OUT, xfer_ep[0]);
  TEST_ASSERT_EQUAL(0, set_config_count);
}

// A device reporting more LUNs than CFG_TUH_MSC_MAXLUN is clamped, and LUNs past it are refused
void test_msc_host_max_lun_clamped(void) {
  complete_get_maxlun(255, XFER_RESULT_SUCCESS); // 256 LUNs, wraps to 0 in a uint8_t count
  TEST_ASSERT_EQUAL(CFG_TUH_MSC_MAXLUN, tuh_msc_get_maxlun(DADDR));

  TEST_ASSERT_EQUAL(0, tuh_msc_get_block_count(DADDR, CFG_TUH_MSC_MAXLUN));
  TEST_ASSERT_EQUAL(0, tuh_msc_get_block_size(DADDR, CFG_TUH_MSC_MAXLUN));
  xfer_count = 0;
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .lun = CFG_TUH_MSC_MAXLUN};
  TEST_ASSERT_FALSE(tuh_msc_scsi_command(DADDR, &cbw, NULL, NULL, 0));
  TEST_ASSERT_EQUAL(0, xfer_count);
}

void test_msc_host_lun_past_reported_count_refused(void) {
  get_max_lun_one();
  TEST_ASSERT_EQUAL(1, tuh_msc_get_maxlun(DADDR));
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .lun = 1};
  TEST_ASSERT_FALSE(tuh_msc_scsi_command(DADDR, &cbw, NULL, NULL, 0));
  TEST_ASSERT_EQUAL(0, xfer_count);
}

// Drives the enumeration's TEST UNIT READY and READ CAPACITY. The READ CAPACITY CBW is patched to `lun` so its
// geometry lands in that capacity[] slot, which enumeration (LUN 0 only) cannot otherwise reach.
static void complete_enumeration_capacity_as_lun(uint8_t lun, uint32_t block_count, uint32_t block_size) {
  get_max_lun_one();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t))); // TUR CBW
  reply_csw_passed();
  TEST_ASSERT_EQUAL(2, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[1]);
  ((msc_cbw_t*) xfer_buf[1])->lun = lun;
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));

  // the device answers into the transfer's buffer: an 8-byte reply is received through the driver's endpoint buffer
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[xfer_count - 1]);
  scsi_read_capacity10_resp_t resp;
  resp.last_lba   = tu_htonl(block_count - 1);
  resp.block_size = tu_htonl(block_size);
  memcpy(xfer_buf[xfer_count - 1], &resp, sizeof(resp));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(scsi_read_capacity10_resp_t)));
  reply_csw_passed();
  TEST_ASSERT_TRUE(tuh_msc_mounted(DADDR));
}

void test_msc_host_geometry_of_lun_0(void) {
  complete_enumeration_capacity_as_lun(0, 1000, 512);
  TEST_ASSERT_EQUAL(1000, tuh_msc_get_block_count(DADDR, 0));
  TEST_ASSERT_EQUAL(512, tuh_msc_get_block_size(DADDR, 0));
}

// Devices over 2^32 blocks report 0xFFFFFFFF as the last LBA, the block count must not wrap to 0
void test_msc_host_geometry_last_lba_max(void) {
  complete_enumeration_capacity_as_lun(0, 0, 512); // last_lba = 0 - 1 = 0xFFFFFFFF
  TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, tuh_msc_get_block_count(DADDR, 0));
  TEST_ASSERT_EQUAL(512, tuh_msc_get_block_size(DADDR, 0));
}

// capacity[1] holds geometry, but LUN 1 is past the one LUN the device reported
void test_msc_host_geometry_past_reported_count_is_zero(void) {
  complete_enumeration_capacity_as_lun(1, 1000, 512);
  TEST_ASSERT_EQUAL(1, tuh_msc_get_maxlun(DADDR));
  TEST_ASSERT_EQUAL(0, tuh_msc_get_block_count(DADDR, 1));
  TEST_ASSERT_EQUAL(0, tuh_msc_get_block_size(DADDR, 1));

  xfer_count = 0;
  TEST_ASSERT_FALSE(tuh_msc_read10(DADDR, 1, data, 0, 1, NULL, 0));
  TEST_ASSERT_FALSE(tuh_msc_write10(DADDR, 1, data, 0, 1, NULL, 0));
  TEST_ASSERT_EQUAL(0, xfer_count);
}

// refused from the completion callback and afterwards, with nothing submitted
static void assert_fenced(uint8_t submitted, uint8_t completed) {
  TEST_ASSERT_FALSE(retry_submitted);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x5678};
  TEST_ASSERT_FALSE(tuh_msc_scsi_command(DADDR, &cbw, NULL, record_complete, 0));
  TEST_ASSERT_FALSE(tuh_msc_read10(DADDR, 0, data, 0, 1, record_complete, 0));
  TEST_ASSERT_EQUAL(submitted, xfer_count);
  TEST_ASSERT_EQUAL(completed, complete_count);
}

// A stage that fails to submit leaves no transfer pending: the command must still complete, and only once.
// The device is then left mid-command, so no further CBW may reach it until it is re-enumerated.
static void assert_submit_fail_completed(uint8_t submitted, uint32_t residue) {
  TEST_ASSERT_EQUAL(submitted, xfer_count);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL_HEX32(MSC_CSW_SIGNATURE, complete_csw.signature);
  TEST_ASSERT_EQUAL_HEX32(0x1234, complete_csw.tag);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PHASE_ERROR, complete_csw.status);
  TEST_ASSERT_EQUAL(residue, complete_csw.data_residue);
  assert_fenced(submitted, 1);
}

void test_msc_host_data_stage_first_chunk_submit_fail_completes(void) {
  enumerate();
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));

  xfer_fail_index = 1; // CBW, then the first chunk fails
  start_data_in_cb(retry_complete);

  assert_submit_fail_completed(2, sizeof(data));
}

void test_msc_host_no_data_status_submit_fail_completes(void) {
  enumerate();
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));

  xfer_fail_index = 1; // CBW, then the CSW fails
  start_no_data_cb(retry_complete);

  assert_submit_fail_completed(2, 0);
}

// without a completion callback the failed command still fences the interface
void test_msc_host_submit_fail_without_callback(void) {
  enumerate();

  xfer_fail_index = 1; // CBW, then the CSW fails
  start_no_data_cb(NULL);

  assert_fenced(2, 0);
}

void test_msc_host_data_stage_status_submit_fail_completes(void) {
  enumerate();
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));

  xfer_fail_index = 2; // CBW, a short first chunk, then the CSW fails
  start_data_in_cb(retry_complete);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512));

  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[2]);
  assert_submit_fail_completed(3, sizeof(data) - 512);
}

void test_msc_host_data_stage_chunk_submit_fail_completes(void) {
  enumerate();
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));

  xfer_fail_index = 2; // CBW, first chunk, then the second chunk fails
  start_data_in_cb(retry_complete);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, xfer_len[1]));

  assert_submit_fail_completed(3, sizeof(data) - xfer_len[1]);
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x5678};

  // re-enumeration clears it: the next command runs through all its stages
  msch_close(DADDR);
  xfer_fail_index  = UINT8_MAX;
  set_config_count = 0;
  mount_bot_interface();
  enumerate();
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));

  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, NULL, record_complete, 0));
  TEST_ASSERT_EQUAL(1, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[0]);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_EQUAL(2, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[1]);

  const msc_csw_t csw = {.signature = MSC_CSW_SIGNATURE, .tag = 0x5678, .status = MSC_CSW_STATUS_PASSED};
  memcpy(xfer_buf[1], &csw, sizeof(csw));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(msc_csw_t)));
  TEST_ASSERT_EQUAL(2, complete_count);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PASSED, complete_csw.status);
  TEST_ASSERT_EQUAL_HEX32(0x5678, complete_csw.tag);
}

// A failed enumeration command leaves the interface unmounted, but usbh must still be told its configuration
// is done: until then it holds the enumeration, blocking this device's other interfaces and every later device.
static void assert_enum_ended_unmounted(uint8_t submitted) {
  TEST_ASSERT_EQUAL(submitted, xfer_count);
  assert_config_completed();
  TEST_ASSERT_FALSE(tuh_msc_mounted(DADDR));
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
}

// a device Phase Error (BOT 1.0 搂5.3.3.1) leaves the unmounted interface fenced: no further CBW reaches the device
static void assert_enum_fenced(uint8_t submitted) {
  assert_enum_ended_unmounted(submitted);
  assert_fenced(submitted, 0);
}

void test_msc_host_enum_tur_cbw_submit_fail(void) {
  xfer_fail_index = 0;
  get_max_lun_stalled();

  assert_enum_ended_unmounted(1);
}

// the synthesized PHASE_ERROR fails Test Unit Ready, and its Request Sense retry is refused
void test_msc_host_enum_tur_status_submit_fail(void) {
  xfer_fail_index = 1; // TUR CBW, then its CSW fails
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));

  assert_enum_fenced(2);
}


// Test Unit Ready fails and its Request Sense completes with `status` (5 transfers)
static void enum_tur_failed_request_sense_status(uint8_t status) {
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw(MSC_CSW_STATUS_FAILED);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 18));
  reply_csw(status);
}

// ... and passes: enumeration retries Test Unit Ready
static void enum_tur_failed_request_sense_passed(void) {
  enum_tur_failed_request_sense_status(MSC_CSW_STATUS_PASSED);
}

void test_msc_host_enum_tur_phase_error(void) {
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw(MSC_CSW_STATUS_PHASE_ERROR);

  assert_enum_fenced(2); // TUR only, no Request Sense
}

void test_msc_host_enum_request_sense_phase_error(void) {
  enum_tur_failed_request_sense_status(MSC_CSW_STATUS_PHASE_ERROR);

  assert_enum_fenced(5); // no Test Unit Ready retry
}

static void enum_read_capacity_status(uint8_t status) {
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw_passed();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(scsi_read_capacity10_resp_t)));
  reply_csw(status);
}

void test_msc_host_enum_read_capacity_phase_error(void) {
  enum_read_capacity_status(MSC_CSW_STATUS_PHASE_ERROR);
  assert_enum_fenced(5);
}

// also once mounted, already in the completion callback, which gets the CSW as the device sent it: a Phase Error's
// residue is not meaningful (6.3.2)
void test_msc_host_mounted_phase_error_fences(void) {
  enumerate();
  start_no_data_cb(retry_complete);
  const msc_csw_t csw = {.signature = MSC_CSW_SIGNATURE, .tag = 0x1234, .data_residue = 7,
                         .status = MSC_CSW_STATUS_PHASE_ERROR};
  reply_csw_raw(&csw);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PHASE_ERROR, complete_csw.status);
  TEST_ASSERT_EQUAL(7, complete_csw.data_residue);
  assert_fenced(2, 1);
}

// a plain command failure is not a Phase Error: the device is in sync, so the interface is not fenced
void test_msc_host_enum_read_capacity_failed_not_fenced(void) {
  enum_read_capacity_status(MSC_CSW_STATUS_FAILED);
  assert_enum_ended_unmounted(5);
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, NULL, record_complete, 0));
}

void test_msc_host_enum_request_sense_submit_fail(void) {
  xfer_fail_index = 3; // TUR CBW and CSW, Request Sense CBW, then its data stage fails
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw(MSC_CSW_STATUS_FAILED);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));

  assert_enum_fenced(4);
}

void test_msc_host_enum_request_sense_passed_retries_tur(void) {
  enum_tur_failed_request_sense_passed();

  TEST_ASSERT_EQUAL(6, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[5]);
  TEST_ASSERT_EQUAL(sizeof(msc_cbw_t), xfer_len[5]);
  TEST_ASSERT_EQUAL_HEX8(SCSI_CMD_TEST_UNIT_READY, ((msc_cbw_t*) xfer_buf[5])->command[0]);
  TEST_ASSERT_EQUAL(0, set_config_count);
}

void test_msc_host_enum_request_sense_passed_tur_submit_fail(void) {
  xfer_fail_index = 5; // TUR, Request Sense, then the retried TUR CBW fails
  enum_tur_failed_request_sense_passed();

  assert_enum_ended_unmounted(6);
}

//------------- Test Unit Ready retry bound (#3898, #3985) -------------//
// fixed-format sense data: key in byte 2, ASC and ASCQ in bytes 12 and 13
static const uint8_t sense_becoming_ready[18] = {
    0x70, 0, SCSI_SENSE_NOT_READY, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x04, 0x01};
static const uint8_t sense_medium_not_present[18] = {
    0x70, 0, SCSI_SENSE_NOT_READY, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x3A, 0x00};
static const uint8_t sense_tray_closed[18] = {
    0x70, 0, SCSI_SENSE_NOT_READY, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x3A, 0x01};

// The queued Test Unit Ready CBW is sent and fails; its Request Sense returns `len` bytes of `sense` and passes.
// Transfers are counted from that CBW's completion: TUR CSW, Request Sense CBW, data and CSW, then a retried TUR.
static void tur_failed_with_sense(const uint8_t *sense, uint16_t len) {
  xfer_count = 0;
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw(MSC_CSW_STATUS_FAILED);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_EQUAL(3, xfer_count);
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[2]); // 18-byte sense: one whole packet into the endpoint buffer
  if (len > 0) {
    memcpy(xfer_buf[2], sense, len);
  }
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, len));
  reply_csw_passed();
}

static void assert_tur_retried(void) {
  TEST_ASSERT_EQUAL(5, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[4]);
  TEST_ASSERT_EQUAL_HEX8(SCSI_CMD_TEST_UNIT_READY, ((msc_cbw_t *) xfer_buf[4])->command[0]);
  TEST_ASSERT_EQUAL(0, set_config_count);
}

// a unit becoming ready is retried within the bound, then read and mounted once Test Unit Ready passes
void test_msc_host_enum_not_ready_retried_until_ready(void) {
  get_max_lun_stalled();
  for (uint8_t i = 0; i < 3; i++) {
    now_ms += CFG_TUH_MSC_READY_TIMEOUT_MS / 4;
    tur_failed_with_sense(sense_becoming_ready, sizeof(sense_becoming_ready));
    assert_tur_retried();
  }

  xfer_count = 0;
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw_passed(); // Test Unit Ready passes: Read Capacity follows
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  scsi_read_capacity10_resp_t cap = {.last_lba = tu_htonl(1023), .block_size = tu_htonl(512)};
  memcpy(xfer_buf[xfer_count - 1], &cap, sizeof(cap));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(cap)));
  reply_csw_passed();

  TEST_ASSERT_TRUE(tuh_msc_mounted(DADDR));
  assert_config_completed();
}

// the bound is measured from the first Test Unit Ready, across a wrap of the millisecond counter; once it has passed
// the enumeration ends with the interface unmounted, and the in-sync interface is not fenced
void test_msc_host_enum_not_ready_timeout(void) {
  now_ms = UINT32_MAX - CFG_TUH_MSC_READY_TIMEOUT_MS / 2;
  get_max_lun_stalled();
  now_ms += CFG_TUH_MSC_READY_TIMEOUT_MS - 1;
  tur_failed_with_sense(sense_becoming_ready, sizeof(sense_becoming_ready));
  assert_tur_retried();

  now_ms += 1;
  tur_failed_with_sense(sense_becoming_ready, sizeof(sense_becoming_ready));
  assert_enum_ended_unmounted(4);
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, NULL, record_complete, 0));
}

// NOT READY / MEDIUM NOT PRESENT, measured on an empty card reader slot in #3898: no retry, the enumeration ends
void test_msc_host_enum_medium_not_present_stops(void) {
  get_max_lun_stalled();
  tur_failed_with_sense(sense_medium_not_present, sizeof(sense_medium_not_present));
  assert_enum_ended_unmounted(4);
}

// only 02/3A/00 stops early: other sense data is retried within the bound
void test_msc_host_enum_other_not_ready_sense_retried(void) {
  get_max_lun_stalled();
  tur_failed_with_sense(sense_tray_closed, sizeof(sense_tray_closed));
  assert_tur_retried();
}

// a Request Sense returning no data must not be read as the sense an earlier response left in the buffer
void test_msc_host_enum_empty_sense_not_stale(void) {
  get_max_lun_stalled();
  memcpy(enum_buf, sense_medium_not_present, sizeof(sense_medium_not_present));
  tur_failed_with_sense(NULL, 0);
  assert_tur_retried();
}

void test_msc_host_enum_read_capacity_submit_fail(void) {
  xfer_fail_index = 3; // TUR CBW and CSW, Read Capacity CBW, then its data stage fails
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw_passed();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));

  assert_enum_fenced(4);
}

// usbh ignores set_config's result, so a Get Max LUN that fails to submit must end the configuration itself
void test_msc_host_enum_get_max_lun_submit_fail(void) {
  msch_close(DADDR);
  set_config_count = 0;
  ctrl_fail_index  = ctrl_count;
  open_bot_interface();
  TEST_ASSERT_TRUE(msch_set_config(DADDR, ITF_NUM));

  assert_enum_ended_unmounted(0);
}

// usbh fails the in-flight Get Max LUN before closing the driver, and has already ended the enumeration
void test_msc_host_enum_unplug_during_get_max_lun(void) {
  device_connected = false;
  complete_ctrl(XFER_RESULT_FAILED);
  msch_close(DADDR);

  TEST_ASSERT_EQUAL(0, xfer_count);
  TEST_ASSERT_EQUAL(0, set_config_count);
  TEST_ASSERT_FALSE(tuh_msc_mounted(DADDR));
}

//--------------------------------------------------------------------+
// Reset Recovery
//--------------------------------------------------------------------+
enum {
  RESET_ARG = 0x55,
};

static uint8_t reset_cb_count;
static bool    reset_success;
static bool    reset_retry_started;

static void record_reset(uint8_t daddr, bool success, uintptr_t arg) {
  TEST_ASSERT_EQUAL(DADDR, daddr);
  TEST_ASSERT_EQUAL(RESET_ARG, arg);
  reset_cb_count++;
  reset_success = success;
}

// a command straight from the success callback
static void reset_then_command(uint8_t daddr, bool success, uintptr_t arg) {
  record_reset(daddr, success, arg);
  retry_submitted = tuh_msc_test_unit_ready(daddr, 0, record_complete, 0);
}

// another attempt straight from the failure callback
static void reset_then_retry(uint8_t daddr, bool success, uintptr_t arg) {
  record_reset(daddr, success, arg);
  reset_retry_started = tuh_msc_reset(daddr, record_reset, RESET_ARG);
}

static void reset_counters(void) {
  xfer_count        = 0;
  complete_count    = 0;
  ctrl_count        = 0;
  clear_stall_count = 0;
  reset_cb_count    = 0;
  retry_submitted   = false;
  reset_retry_started = false;
}

static void enumerate_and_fence(void);

// usbh closes the driver, then clears the device's endpoint states
static void unplug(void) {
  msch_close(DADDR);
  claimed_ep = 0;
}

static void remount_and_fence(void) {
  msch_close(DADDR);
  set_config_count = 0;
  mount_bot_interface();
  enumerate_and_fence();
}

static void enumerate_and_fence(void) {
  enumerate();
  xfer_fail_index = 1; // CBW, then the CSW fails
  start_no_data_cb(record_complete);
  xfer_fail_index = UINT8_MAX;
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
  reset_counters();
}

static void assert_request(uint8_t index, uint8_t bm_request_type, uint8_t b_request, uint16_t w_value,
                           uint16_t w_index) {
  TEST_ASSERT_EQUAL_HEX8(bm_request_type, ctrl_req[index].bmRequestType);
  TEST_ASSERT_EQUAL_HEX8(b_request, ctrl_req[index].bRequest);
  TEST_ASSERT_EQUAL_HEX16(w_value, ctrl_req[index].wValue);
  TEST_ASSERT_EQUAL_HEX16(w_index, ctrl_req[index].wIndex);
  TEST_ASSERT_EQUAL(0, ctrl_req[index].wLength);
}

// the interface takes a command again and runs it from its CBW
static void assert_unfenced(void) {
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));
  const uint8_t submitted = xfer_count;
  TEST_ASSERT_TRUE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
  TEST_ASSERT_EQUAL(submitted + 1, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[submitted]);
}

static void assert_reset_failed(void) {
  TEST_ASSERT_EQUAL(1, reset_cb_count);
  TEST_ASSERT_FALSE(reset_success);
  assert_fenced(0, 0);
}

static void complete_recovery(void) {
  complete_ctrl(XFER_RESULT_SUCCESS); // Bulk-Only Mass Storage Reset
  complete_ctrl(XFER_RESULT_SUCCESS); // Clear HALT Bulk-In
  complete_ctrl(XFER_RESULT_SUCCESS); // Clear HALT Bulk-Out
}

// BOT 1.0 搂5.3.4 order, each Clear HALT followed by its host toggle reset; the fence holds until the last one
void test_msc_host_reset_recovers_fenced_interface(void) {
  enumerate_and_fence();

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  TEST_ASSERT_EQUAL(1, ctrl_count);
  TEST_ASSERT_EQUAL_PTR(NULL, ctrl_xfer.buffer);
  assert_request(0, 0x21, MSC_REQ_RESET, 0, ITF_NUM);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));

  complete_ctrl(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(2, ctrl_count);
  assert_request(1, 0x02, TUSB_REQ_CLEAR_FEATURE, TUSB_REQ_FEATURE_EDPT_HALT, EP_IN);
  TEST_ASSERT_EQUAL(0, clear_stall_count);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));

  complete_ctrl(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(3, ctrl_count);
  assert_request(2, 0x02, TUSB_REQ_CLEAR_FEATURE, TUSB_REQ_FEATURE_EDPT_HALT, EP_OUT);
  TEST_ASSERT_EQUAL(1, clear_stall_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, clear_stall_ep[0]);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));

  complete_ctrl(XFER_RESULT_SUCCESS);
  TEST_ASSERT_EQUAL(3, ctrl_count);
  TEST_ASSERT_EQUAL(2, clear_stall_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, clear_stall_ep[1]);
  TEST_ASSERT_EQUAL(1, reset_cb_count);
  TEST_ASSERT_TRUE(reset_success);
  TEST_ASSERT_EQUAL(0, xfer_count);
  TEST_ASSERT_TRUE(tuh_msc_mounted(DADDR));
  TEST_ASSERT_EQUAL(1024, tuh_msc_get_block_count(DADDR, 0));
  assert_unfenced();
}

void test_msc_host_reset_idle_interface_then_command_from_callback(void) {
  enumerate();
  reset_counters();

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, reset_then_command, RESET_ARG));
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR)); // fenced while it runs
  complete_recovery();

  TEST_ASSERT_TRUE(reset_success);
  TEST_ASSERT_TRUE(retry_submitted);
  TEST_ASSERT_EQUAL(1, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_OUT, xfer_ep[0]);
}

void test_msc_host_reset_without_callback(void) {
  enumerate_and_fence();

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, NULL, 0));
  complete_recovery();

  assert_unfenced();
}

// any failed step ends the attempt fenced, with no further request
typedef struct {
  uint8_t       ok_steps;     // requests completed successfully first
  xfer_result_t result;       // how the next request completes; XFER_RESULT_INVALID: it fails to submit
  uint8_t       toggle_fail;  // endpoint whose host toggle reset fails, 0 for none
  uint8_t       requests;     // submissions attempted
  uint8_t       toggle_resets;
} reset_failure_t;

static void check_reset_failure(const reset_failure_t* tc) {
  remount_and_fence();
  clear_stall_fail_ep = tc->toggle_fail;
  if (tc->result == XFER_RESULT_INVALID) {
    ctrl_fail_index = tc->ok_steps; // the request submitted after them
  }

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  for (uint8_t i = 0; i < tc->ok_steps; i++) {
    complete_ctrl(XFER_RESULT_SUCCESS);
  }
  if (tc->result != XFER_RESULT_INVALID) {
    complete_ctrl(tc->result);
  }

  ctrl_fail_index     = UINT8_MAX;
  clear_stall_fail_ep = 0;
  TEST_ASSERT_EQUAL(tc->requests, ctrl_count);
  TEST_ASSERT_EQUAL(tc->toggle_resets, clear_stall_count);
  assert_reset_failed();
}

void test_msc_host_reset_request_failure_keeps_fence(void) {
  const reset_failure_t cases[] = {
    {0, XFER_RESULT_STALLED, 0, 1, 0}, // Bulk-Only Mass Storage Reset
    {0, XFER_RESULT_FAILED,  0, 1, 0},
    {0, XFER_RESULT_TIMEOUT, 0, 1, 0},
    {1, XFER_RESULT_STALLED, 0, 2, 0}, // Clear HALT Bulk-In
    {1, XFER_RESULT_FAILED,  0, 2, 0},
    {1, XFER_RESULT_TIMEOUT, 0, 2, 0},
    {2, XFER_RESULT_STALLED, 0, 3, 1}, // Clear HALT Bulk-Out
    {2, XFER_RESULT_FAILED,  0, 3, 1},
    {2, XFER_RESULT_TIMEOUT, 0, 3, 1},
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    check_reset_failure(&cases[i]);
  }
}

void test_msc_host_reset_submit_failure_keeps_fence(void) {
  const reset_failure_t cases[] = {
    {1, XFER_RESULT_INVALID, 0, 2, 0}, // Clear HALT Bulk-In not submitted
    {2, XFER_RESULT_INVALID, 0, 3, 1}, // Clear HALT Bulk-Out not submitted
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    check_reset_failure(&cases[i]);
  }
}

// a host controller that cannot reset the toggle fails the attempt, even after the device took the request
void test_msc_host_reset_in_toggle_reset_failure_keeps_fence(void) {
  const reset_failure_t tc = {1, XFER_RESULT_SUCCESS, EP_IN, 2, 1};
  check_reset_failure(&tc);
}

void test_msc_host_reset_out_toggle_reset_failure_keeps_fence(void) {
  const reset_failure_t tc = {2, XFER_RESULT_SUCCESS, EP_OUT, 3, 2};
  check_reset_failure(&tc);
}

// a healthy interface fenced by an accepted attempt that then fails
void test_msc_host_reset_idle_interface_failure_fences(void) {
  enumerate();
  reset_counters();

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  complete_ctrl(XFER_RESULT_STALLED);

  assert_reset_failed();
}

void test_msc_host_reset_first_submit_rejected_keeps_state(void) {
  enumerate();
  reset_counters();
  ctrl_fail_index = 0;

  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  TEST_ASSERT_EQUAL(0, reset_cb_count);
  ctrl_fail_index = UINT8_MAX;
  assert_unfenced(); // still healthy

  remount_and_fence();
  ctrl_fail_index = 0;
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  ctrl_fail_index = UINT8_MAX;
  TEST_ASSERT_EQUAL(0, reset_cb_count);
  assert_fenced(0, 0);

  // and may be retried
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  complete_recovery();
  TEST_ASSERT_TRUE(reset_success);
}

// a failed attempt can be retried, also straight from its callback
void test_msc_host_reset_retry_from_failure_callback(void) {
  enumerate_and_fence();

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, reset_then_retry, RESET_ARG));
  complete_ctrl(XFER_RESULT_STALLED);
  TEST_ASSERT_EQUAL(1, reset_cb_count);
  TEST_ASSERT_FALSE(reset_success);
  TEST_ASSERT_TRUE(reset_retry_started);
  TEST_ASSERT_EQUAL(2, ctrl_count);
  assert_request(1, 0x21, MSC_REQ_RESET, 0, ITF_NUM);

  complete_recovery();
  TEST_ASSERT_EQUAL(2, reset_cb_count);
  TEST_ASSERT_TRUE(reset_success);
  assert_unfenced();
}

void test_msc_host_reset_refused(void) {
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG)); // configured, not yet mounted
  TEST_ASSERT_EQUAL(1, ctrl_count);                                  // Get Max LUN only

  enumerate();
  reset_counters();
  TEST_ASSERT_FALSE(tuh_msc_reset(0, record_reset, RESET_ARG));
  TEST_ASSERT_FALSE(tuh_msc_reset(CFG_TUH_DEVICE_MAX + 1, record_reset, RESET_ARG));

  const uint8_t eps[] = {EP_IN, EP_OUT};
  for (size_t i = 0; i < TU_ARRAY_SIZE(eps); i++) {
    busy_ep = eps[i];
    TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  }
  busy_ep = 0;

  // a command in flight
  start_no_data_cb(record_complete);
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  reply_csw_passed();

  // a recovery in flight
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  TEST_ASSERT_EQUAL(1, ctrl_count);
  TEST_ASSERT_EQUAL(0, reset_cb_count);
}

// a CBW that fails to submit leaves the interface idle, so a recovery may still start
void test_msc_host_reset_after_cbw_submit_fail(void) {
  enumerate();
  reset_counters();
  xfer_fail_index = 0;
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE};
  TEST_ASSERT_FALSE(tuh_msc_scsi_command(DADDR, &cbw, NULL, record_complete, 0));
  xfer_fail_index = UINT8_MAX;

  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
}

// unplugged mid-recovery: usbh fails the request before closing the driver; no callback, the umount callback reports it
void test_msc_host_reset_unplug_discards(void) {
  enumerate_and_fence();
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  complete_ctrl(XFER_RESULT_SUCCESS);

  device_connected = false;
  complete_ctrl(XFER_RESULT_FAILED);
  unplug();

  TEST_ASSERT_EQUAL(0, reset_cb_count);
  TEST_ASSERT_EQUAL(2, ctrl_count);
  TEST_ASSERT_EQUAL(0, clear_stall_count);
}

// a completion of the recovery's last request while the device is already removing (usbh fails it before
// tuh_umount_cb() and msch_close()) must neither call back nor let the callback start a command
void test_msc_host_reset_completion_while_removing_discarded(void) {
  const xfer_result_t results[] = {XFER_RESULT_SUCCESS, XFER_RESULT_TIMEOUT};
  for (size_t i = 0; i < TU_ARRAY_SIZE(results); i++) {
    device_connected = true;
    remount_and_fence();
    TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, reset_then_command, RESET_ARG));
    complete_ctrl(XFER_RESULT_SUCCESS); // Bulk-Only Mass Storage Reset
    complete_ctrl(XFER_RESULT_SUCCESS); // Clear HALT Bulk-In

    device_connected = false;
    complete_ctrl(results[i]); // Clear HALT Bulk-Out, while removing

    TEST_ASSERT_EQUAL(0, reset_cb_count);
    TEST_ASSERT_FALSE(retry_submitted);
    TEST_ASSERT_EQUAL(3, ctrl_count);
    TEST_ASSERT_EQUAL(1, clear_stall_count);
    TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
    TEST_ASSERT_EQUAL(0, xfer_count);

    unplug();
    TEST_ASSERT_EQUAL(0, reset_cb_count);
  }
}

// A command and a recovery are each admitted only with the Bulk-Out claim. The hooks below run inside the other
// one's claim, as a task preempting it right after its own checks would.
static void preempt_reset(void) {
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
}

static void preempt_command(void) {
  TEST_ASSERT_TRUE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
}

static void unexpected_reset(uint8_t daddr, bool success, uintptr_t arg) {
  (void) daddr;
  (void) success;
  (void) arg;
  TEST_FAIL_MESSAGE("a refused recovery called back");
}

// the command is refused; the recovery keeps its stage and callback and lifts the fence
void test_msc_host_reset_preempts_command_admission(void) {
  enumerate();
  reset_counters();

  claim_preempt = preempt_reset;
  TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
  TEST_ASSERT_EQUAL(0, xfer_count);
  TEST_ASSERT_EQUAL(1, ctrl_count);

  complete_recovery();
  TEST_ASSERT_EQUAL(1, reset_cb_count);
  TEST_ASSERT_TRUE(reset_success);
  TEST_ASSERT_EQUAL(0, complete_count);
  assert_unfenced();
}

// the later recovery is refused and cannot replace the running one's callback or argument
void test_msc_host_reset_preempts_reset_admission(void) {
  enumerate_and_fence();

  claim_preempt = preempt_reset;
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, unexpected_reset, 0));
  TEST_ASSERT_EQUAL(1, ctrl_count);

  complete_recovery();
  TEST_ASSERT_EQUAL(1, reset_cb_count);
  TEST_ASSERT_TRUE(reset_success);
  assert_unfenced();
}

static void preempt_failing_reset(void) {
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  complete_ctrl(XFER_RESULT_STALLED);
}

void test_msc_host_failed_reset_preempts_command_admission(void) {
  enumerate();
  reset_counters();

  claim_preempt = preempt_failing_reset;
  TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
  TEST_ASSERT_EQUAL(0, claimed_ep);
  assert_reset_failed();
}

// usbh drops the Bulk-Out claim once the CBW is sent: a second command must still wait for the first to complete
void test_msc_host_command_refused_while_another_runs(void) {
  enumerate();
  reset_counters();
  start_data_in();
  TEST_ASSERT_EQUAL(0, claimed_ep);

  TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
  TEST_ASSERT_EQUAL(0, claimed_ep);
  TEST_ASSERT_EQUAL(2, xfer_count);

  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512));
  reply_csw_passed();
  TEST_ASSERT_EQUAL(1, complete_count);
  assert_unfenced();
}

// #4481: between stages usbh has freed both endpoints, but the command is still running. A task preempting the usbh
// task there is told the interface is not ready and its command is refused, at each stage.
static bool ready_in_callback;

static bool record_ready_complete(uint8_t daddr, const tuh_msc_complete_data_t *cb_data) {
  ready_in_callback = tuh_msc_ready(daddr);
  return record_complete(daddr, cb_data);
}

void test_msc_host_ready_false_while_command_runs(void) {
  enumerate();
  reset_counters();
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));

  start_data_in_cb(record_ready_complete); // CBW sent, data stage queued
  TEST_ASSERT_EQUAL(0, claimed_ep);
  TEST_ASSERT_EQUAL(0, busy_ep);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
  TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));

  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512)); // status stage queued
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
  TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
  TEST_ASSERT_EQUAL(3, xfer_count);

  // ready again once completed, already in its own callback
  reply_csw_passed();
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_TRUE(ready_in_callback);
  TEST_ASSERT_TRUE(tuh_msc_ready(DADDR));
}

// the recovery is refused and frees the claim: the command completes, and a recovery may start after it
void test_msc_host_command_preempts_reset_admission(void) {
  enumerate();
  reset_counters();

  claim_preempt = preempt_command;
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, unexpected_reset, 0));
  TEST_ASSERT_EQUAL(0, ctrl_count);
  TEST_ASSERT_EQUAL(1, xfer_count);

  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw_passed();
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
}

//--------------------------------------------------------------------+
// STALLed data and status stage (BOT 1.0 6.7.2, 6.7.3, Figure 2)
//--------------------------------------------------------------------+
enum {
  STALL_LEN = 4096,
};

// a command whose data stage STALLs after `received` bytes: the last of 2 transfers
static void start_data_stalled(uint8_t dir, uint32_t received, tuh_msc_complete_cb_t complete_cb) {
  const msc_cbw_t cbw = {.signature = MSC_CBW_SIGNATURE, .tag = 0x1234, .total_bytes = STALL_LEN, .dir = dir};
  TEST_ASSERT_TRUE(tuh_msc_scsi_command(DADDR, &cbw, data, complete_cb, 0));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, dir ? EP_IN : EP_OUT, XFER_RESULT_STALLED, received));
}

static void enumerate_for_stall(void) {
  enumerate();
  reset_counters();
}

static void csw_stalled(void) {
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_STALLED, 0));
}

// nothing but the Clear HALT is pending: no CSW read, no completion, no other command or recovery
static void assert_clearing(uint8_t requests, uint8_t ep_addr, uint8_t submitted) {
  TEST_ASSERT_EQUAL(requests, ctrl_count);
  assert_request((uint8_t) (requests - 1), 0x02, TUSB_REQ_CLEAR_FEATURE, TUSB_REQ_FEATURE_EDPT_HALT, ep_addr);
  TEST_ASSERT_EQUAL(requests - 1, clear_stall_count); // the host's toggle only once the device took the request
  TEST_ASSERT_EQUAL(submitted, xfer_count);
  TEST_ASSERT_EQUAL(0, complete_count);
  TEST_ASSERT_FALSE(tuh_msc_ready(DADDR));
  TEST_ASSERT_FALSE(tuh_msc_test_unit_ready(DADDR, 0, record_complete, 0));
  TEST_ASSERT_FALSE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
}

// the halt is cleared on both sides and the CSW is read
static void assert_cleared(uint8_t requests, uint8_t ep_addr, uint8_t submitted) {
  TEST_ASSERT_EQUAL(requests, ctrl_count);
  TEST_ASSERT_EQUAL(requests, clear_stall_count);
  TEST_ASSERT_EQUAL_HEX8(ep_addr, clear_stall_ep[requests - 1]);
  TEST_ASSERT_EQUAL(submitted, xfer_count);
  TEST_ASSERT_EQUAL_HEX8(EP_IN, xfer_ep[submitted - 1]);
  TEST_ASSERT_EQUAL(BULK_MPS, xfer_len[submitted - 1]);
}

static void check_data_stall(uint8_t dir, uint8_t ep_addr, uint8_t status) {
  start_data_stalled(dir, 512, record_complete);
  assert_clearing(1, ep_addr, 2);
  complete_ctrl(XFER_RESULT_SUCCESS);
  assert_cleared(1, ep_addr, 3);

  const msc_csw_t csw = {.signature = MSC_CSW_SIGNATURE, .tag = 0x1234, .data_residue = STALL_LEN - 512,
                         .status = status};
  reply_csw_raw(&csw);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(status, complete_csw.status);
  TEST_ASSERT_EQUAL(STALL_LEN - 512, complete_csw.data_residue);
  assert_unfenced();
}

void test_msc_host_data_in_stall_cleared_before_csw(void) {
  enumerate_for_stall();
  check_data_stall(TUSB_DIR_IN_MASK, EP_IN, MSC_CSW_STATUS_FAILED);
}

void test_msc_host_data_out_stall_cleared_before_csw(void) {
  enumerate_for_stall();
  check_data_stall(TUSB_DIR_OUT, EP_OUT, MSC_CSW_STATUS_PASSED); // a device may take less than offered
}

// the data received before the STALL counts, also of a tail received through the endpoint buffer
void test_msc_host_data_stall_keeps_bounced_tail(void) {
  enumerate_for_stall();
  start_data_in_len(36);
  memset(xfer_buf[1], 0x5A, 8);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_STALLED, 8));
  TEST_ASSERT_EQUAL_HEX8(0x5A, data[7]);
  TEST_ASSERT_EQUAL_HEX8(0xA5, data[8]);

  complete_ctrl(XFER_RESULT_FAILED);
  TEST_ASSERT_EQUAL(28, complete_csw.data_residue);
}

// a Passed CSW claiming no residue after a short data stage: the bytes that never arrived are reported
static void assert_short_data_residue(uint32_t reported, uint32_t expected) {
  const msc_csw_t csw = {.signature = MSC_CSW_SIGNATURE, .tag = 0x1234, .data_residue = reported,
                         .status = MSC_CSW_STATUS_PASSED};
  reply_csw_raw(&csw);
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PASSED, complete_csw.status);
  TEST_ASSERT_EQUAL(expected, complete_csw.data_residue);
  assert_unfenced();
}

void test_msc_host_short_data_passed_reports_missing_bytes(void) {
  enumerate_for_stall();
  start_data_in_len(STALL_LEN);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, 512));
  assert_short_data_residue(0, STALL_LEN - 512);
}

void test_msc_host_stalled_data_passed_reports_missing_bytes(void) {
  enumerate_for_stall();
  start_data_stalled(TUSB_DIR_IN_MASK, 512, record_complete);
  complete_ctrl(XFER_RESULT_SUCCESS);
  assert_short_data_residue(0, STALL_LEN - 512);
}

// all bytes moved, but the device processed or padded fewer (BOT 1.0 5.2)
void test_msc_host_larger_device_residue_kept(void) {
  enumerate_for_stall();
  start_data_in_len(STALL_LEN);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, STALL_LEN));
  assert_short_data_residue(100, 100);
}

void test_msc_host_csw_stall_cleared_and_read_again(void) {
  enumerate_for_stall();
  start_no_data_cb(record_complete);
  csw_stalled();
  assert_clearing(1, EP_IN, 2);
  complete_ctrl(XFER_RESULT_SUCCESS);
  assert_cleared(1, EP_IN, 3);

  reply_csw_passed();
  TEST_ASSERT_EQUAL(1, complete_count);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_PASSED, complete_csw.status);
  assert_unfenced();
}

// a STALLed data stage does not use up the CSW's second read (6.7.2 steps 3 and 5)
void test_msc_host_data_and_csw_stall_then_csw(void) {
  enumerate_for_stall();
  start_data_stalled(TUSB_DIR_OUT, 0, record_complete);
  complete_ctrl(XFER_RESULT_SUCCESS);
  csw_stalled();
  assert_clearing(2, EP_IN, 3);
  complete_ctrl(XFER_RESULT_SUCCESS);
  assert_cleared(2, EP_IN, 4);
  reply_csw(MSC_CSW_STATUS_FAILED);
  TEST_ASSERT_EQUAL(MSC_CSW_STATUS_FAILED, complete_csw.status);
  assert_unfenced();
}

// the second read is the last one, and each command has its own
void test_msc_host_csw_stalled_twice_fences(void) {
  enumerate_for_stall();
  start_no_data_cb(record_complete);
  csw_stalled();
  complete_ctrl(XFER_RESULT_SUCCESS);
  reply_csw_passed();
  reset_counters();

  start_no_data_cb(retry_complete);
  csw_stalled();
  TEST_ASSERT_EQUAL(1, ctrl_count);
  complete_ctrl(XFER_RESULT_SUCCESS);
  csw_stalled();
  TEST_ASSERT_EQUAL(1, ctrl_count);
  assert_submit_fail_completed(3, 0);

  // and Reset Recovery still brings the interface back
  reset_counters();
  TEST_ASSERT_TRUE(tuh_msc_reset(DADDR, record_reset, RESET_ARG));
  complete_recovery();
  TEST_ASSERT_TRUE(reset_success);
  assert_unfenced();
}

// A Clear HALT that is not accepted or fails, or whose host toggle reset or CSW read is refused, completes the command
// and fences the interface
void test_msc_host_stall_not_cleared_fences(void) {
  enum { DATA_IN, DATA_OUT, CSW };
  const struct {
    uint8_t       stalled;
    uint8_t       ctrl_fail;   // ctrl_count value refused
    xfer_result_t result;      // XFER_RESULT_INVALID: the request was refused
    uint8_t       toggle_fail; // endpoint whose host toggle reset fails
    uint8_t       xfer_fail;   // xfer_count value refused
    uint8_t       submitted;
  } cases[] = {
    {CSW,      0,         XFER_RESULT_INVALID, 0,      UINT8_MAX, 2},
    {DATA_IN,  UINT8_MAX, XFER_RESULT_FAILED,  0,      UINT8_MAX, 2},
    {CSW,      UINT8_MAX, XFER_RESULT_ABORTED, 0,      UINT8_MAX, 2}, // the application aborted EP0
    {DATA_OUT, UINT8_MAX, XFER_RESULT_SUCCESS, EP_OUT, UINT8_MAX, 2},
    {DATA_IN,  UINT8_MAX, XFER_RESULT_SUCCESS, 0,      2,         3},
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    msch_close(DADDR);
    set_config_count = 0;
    mount_bot_interface();
    enumerate_for_stall();
    ctrl_fail_index     = cases[i].ctrl_fail;
    clear_stall_fail_ep = cases[i].toggle_fail;
    xfer_fail_index     = cases[i].xfer_fail;
    if (cases[i].stalled == CSW) {
      start_no_data_cb(retry_complete);
      csw_stalled();
    } else {
      start_data_stalled(cases[i].stalled == DATA_IN ? TUSB_DIR_IN_MASK : TUSB_DIR_OUT, 512, retry_complete);
    }
    if (cases[i].result != XFER_RESULT_INVALID) {
      complete_ctrl(cases[i].result);
    }
    ctrl_fail_index     = UINT8_MAX;
    clear_stall_fail_ep = 0;
    xfer_fail_index     = UINT8_MAX;
    assert_submit_fail_completed(cases[i].submitted, cases[i].stalled == CSW ? 0 : STALL_LEN - 512);
  }
}

// a transaction error is no STALL: whether the device sent its last packets is unknown, so no CSW is trusted
void test_msc_host_data_stage_failed_fences(void) {
  enumerate_for_stall();
  start_data_in_cb(retry_complete);
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_FAILED, 512));
  TEST_ASSERT_EQUAL(0, ctrl_count);
  assert_submit_fail_completed(2, sizeof(data) - 512);
}

// usbh fails the request before closing the driver; the command goes with the interface
void test_msc_host_unplug_during_stall_clear(void) {
  enumerate_for_stall();
  start_data_stalled(TUSB_DIR_IN_MASK, 0, record_complete);
  device_connected = false;
  complete_ctrl(XFER_RESULT_FAILED);
  unplug();
  TEST_ASSERT_EQUAL(2, xfer_count);
  TEST_ASSERT_EQUAL(0, clear_stall_count);
  TEST_ASSERT_EQUAL(0, complete_count);
}

// Read Capacity STALLs its data and fails: the enumeration ends unmounted, not fenced
void test_msc_host_enum_read_capacity_data_stall(void) {
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  reply_csw_passed();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_STALLED, 0));
  TEST_ASSERT_EQUAL(0, set_config_count);
  complete_ctrl(XFER_RESULT_SUCCESS);
  reply_csw(MSC_CSW_STATUS_FAILED);
  assert_enum_ended_unmounted(5);
}

// Read Capacity's data ends short, STALLed or not, and yet the command passes: what the buffer held before is no
// capacity, so the interface is left unmounted
void test_msc_host_enum_read_capacity_short_data_not_mounted(void) {
  const struct {
    xfer_result_t result;
    uint8_t       received;
  } cases[] = {
    {XFER_RESULT_STALLED, 0},
    {XFER_RESULT_STALLED, 4},
    {XFER_RESULT_SUCCESS, 0},
    {XFER_RESULT_SUCCESS, 4},
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(cases); i++) {
    xfer_count       = 0;
    ctrl_count       = 0;
    set_config_count = 0;
    mount_count      = 0;
    mount_bot_interface();
    get_max_lun_stalled();
    TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
    reply_csw_passed();
    TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
    TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, cases[i].result, cases[i].received));
    if (cases[i].result == XFER_RESULT_STALLED) {
      complete_ctrl(XFER_RESULT_SUCCESS);
    }
    TEST_ASSERT_EQUAL(0, set_config_count);
    reply_csw_passed();
    assert_enum_ended_unmounted(5);
    TEST_ASSERT_EQUAL(0, mount_count);
  }
}

// Test Unit Ready's CSW STALLs once: the enumeration goes on and mounts
void test_msc_host_enum_csw_stall_mounts(void) {
  get_max_lun_stalled();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  csw_stalled();
  complete_ctrl(XFER_RESULT_SUCCESS);
  reply_csw_passed();
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_OUT, XFER_RESULT_SUCCESS, sizeof(msc_cbw_t)));
  TEST_ASSERT_TRUE(msch_xfer_cb(DADDR, EP_IN, XFER_RESULT_SUCCESS, sizeof(scsi_read_capacity10_resp_t)));
  reply_csw_passed();
  TEST_ASSERT_TRUE(tuh_msc_mounted(DADDR));
  TEST_ASSERT_EQUAL(1, mount_count);
  assert_config_completed();
}
