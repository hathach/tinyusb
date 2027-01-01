/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Zero-copy reception of the NCM OUT path with two receive NTBs: tud_network_recv_hold() keeps an NTB off the free
// list until its last tud_network_recv_release(), across a bus reset too, and a reset nested in tud_network_recv_cb()
// stops the outer delivery before it reads the NDP16 of an NTB reused at the same address.

#include <string.h>

#include "unity.h"

#define NCM_DEVICE_TEST_FIXTURE
#include "ncm_device_test.h"

TEST_SOURCE_FILE("ncm_device.c")

enum {
  NTH16_LEN = sizeof(nth16_t),
  DG_LEN    = 60,
  NTB_LEN   = 0x98, // room for an NDP16 of two datagrams and both datagrams
  CB_MAX    = 8,
};

// NDP16 first, then the datagrams
enum { NDP_FIRST = NTH16_LEN, NDP_FIRST_DG0 = 0x20, NDP_FIRST_DG1 = 0x5C };
// datagrams first, then the NDP16: its entries sit where NDP_FIRST_DG0 starts
enum { NDP_LAST_DG0 = NTH16_LEN, NDP_LAST_DG1 = 0x48, NDP_LAST = 0x84 };

// what tud_network_recv_cb() does on each call
typedef enum {
  CB_ACCEPT = 0,
  CB_HOLD,         // tud_network_recv_hold()
  CB_HOLD_RELEASE, // tud_network_recv_hold(), then tud_network_recv_release() before returning
  CB_BUSY,         // return false: the glue logic cannot take the datagram yet
  CB_RESET,        // a bus reset in a nested tud_task(), then a reception into the NTB it re-armed
} cb_action_t;

static uint8_t *ntb_a; // armed first: ncm_epbuf.recv[0]
static uint8_t *ntb_b;

static cb_action_t cb_action[CB_MAX];
static uint16_t recv_count;
static const uint8_t *recv_src[CB_MAX];
static void *recv_held[CB_MAX];
static uint8_t *recv_armed[CB_MAX]; // armed OUT buffer when the callback ran

//--------------------------------------------------------------------+
// helpers
//--------------------------------------------------------------------+
static void put_u16(uint8_t *buf, uint16_t offset, uint16_t value) {
  buf[offset]     = TU_U16_LOW(value);
  buf[offset + 1] = TU_U16_HIGH(value);
}

static void put_u32(uint8_t *buf, uint16_t offset, uint32_t value) {
  put_u16(buf, offset, (uint16_t) value);
  put_u16(buf, offset + 2, (uint16_t) (value >> 16));
}

// an NTB of NTB_LEN bytes with its NDP16 at ndp_index and datagrams of DG_LEN bytes at dg0 and, unless 0, dg1
static void build_ntb(uint8_t *buf, uint16_t ndp_index, uint16_t dg0, uint16_t dg1) {
  const uint16_t n_dg    = dg1 ? 2 : 1;
  const uint16_t ndp_len = (uint16_t) (sizeof(ndp16_t) + (n_dg + 1) * sizeof(ndp16_datagram_t));

  memset(buf, 0, NTB_LEN);
  put_u32(buf, 0, NTH16_SIGNATURE);
  put_u16(buf, 4, NTH16_LEN);
  put_u16(buf, 8, NTB_LEN);
  put_u16(buf, 10, ndp_index);

  put_u32(buf, ndp_index, NDP16_SIGNATURE_NCM0);
  put_u16(buf, ndp_index + 4, ndp_len);
  put_u16(buf, ndp_index + sizeof(ndp16_t), dg0);
  put_u16(buf, ndp_index + sizeof(ndp16_t) + 2, DG_LEN);
  if (dg1) {
    put_u16(buf, ndp_index + sizeof(ndp16_t) + 4, dg1);
    put_u16(buf, ndp_index + sizeof(ndp16_t) + 6, DG_LEN);
  }
}

static void receive(void) {
  TEST_ASSERT_TRUE(netd_xfer_cb(0, EP_OUT, XFER_RESULT_SUCCESS, NTB_LEN));
}

static void bus_reset(void) {
  netd_init();
  activate();
}

static void release(uint16_t call) {
  TEST_ASSERT_NOT_NULL(recv_held[call]);
  void *handle    = recv_held[call];
  recv_held[call] = NULL;
  tud_network_recv_release(handle);
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
  (void) size;
  const uint16_t n = recv_count++;
  TEST_ASSERT_LESS_THAN(CB_MAX, n);
  recv_src[n]   = src;
  recv_armed[n] = out_buf;

  switch (cb_action[n]) {
    case CB_HOLD:
      recv_held[n] = tud_network_recv_hold();
      break;

    case CB_HOLD_RELEASE:
      recv_held[n] = tud_network_recv_hold();
      release(n);
      break;

    case CB_BUSY:
      return false;

    case CB_RESET:
      bus_reset();
      TEST_ASSERT_EQUAL_PTR(ntb_a, out_buf);
      build_ntb(out_buf, NDP_LAST, NDP_LAST_DG0, NDP_LAST_DG1);
      receive();
      break;

    default:
      break;
  }
  return true;
}

//--------------------------------------------------------------------+
// setup
//--------------------------------------------------------------------+
void setUp(void) {
  out_buf    = NULL;
  ntb_b      = NULL;
  recv_count = 0;
  memset(cb_action, 0, sizeof(cb_action));
  memset(recv_src, 0, sizeof(recv_src));
  memset(recv_held, 0, sizeof(recv_held));
  memset(recv_armed, 0, sizeof(recv_armed));

  bus_reset();
  TEST_ASSERT_NOT_NULL(out_buf);
  ntb_a = out_buf;
}

void tearDown(void) {
  // holds outlive netd_init(): drop them so the next test starts with both NTBs free
  for (uint16_t i = 0; i < CB_MAX; i++) {
    if (recv_held[i] != NULL) {
      tud_network_recv_release(recv_held[i]);
      recv_held[i] = NULL;
    }
  }
}

// receive into the NTB armed first, which arms the other one
static void receive_into_a(uint16_t dg1) {
  build_ntb(ntb_a, NDP_FIRST, NDP_FIRST_DG0, dg1);
  receive();
  TEST_ASSERT_NOT_NULL(out_buf);
  TEST_ASSERT_NOT_EQUAL(ntb_a, out_buf);
  ntb_b = out_buf;
}

//--------------------------------------------------------------------+
// tests
//--------------------------------------------------------------------+
void test_release_of_glue_ntb_keeps_it_allocated(void) {
  cb_action[0] = CB_HOLD_RELEASE;
  receive_into_a(NDP_FIRST_DG1);
  TEST_ASSERT_EQUAL(1, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_a + NDP_FIRST_DG0, recv_src[0]);

  // A still has its second datagram to deliver: completing B must not re-arm reception into A
  build_ntb(ntb_b, NDP_FIRST, NDP_FIRST_DG0, 0);
  out_buf = NULL;
  receive();
  TEST_ASSERT_EQUAL(2, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_a + NDP_FIRST_DG1, recv_src[1]);
  TEST_ASSERT_NULL(recv_armed[1]);

  // its last datagram handed out with no hold left, A returns to the free list and is re-armed
  TEST_ASSERT_EQUAL_PTR(ntb_a, out_buf);
}

void test_last_release_frees_ntb_and_rearms(void) {
  cb_action[0] = CB_HOLD;
  receive_into_a(0);
  TEST_ASSERT_EQUAL(1, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_a, recv_held[0]);

  // B arrives while A is held and stays with the glue logic: no NTB is left to receive into
  cb_action[1] = CB_BUSY;
  build_ntb(ntb_b, NDP_FIRST, NDP_FIRST_DG0, 0);
  out_buf = NULL;
  receive();
  TEST_ASSERT_EQUAL(2, recv_count);
  TEST_ASSERT_NULL(out_buf);

  release(0);
  TEST_ASSERT_EQUAL_PTR(ntb_a, out_buf);
}

void test_hold_refused_when_no_ntb_would_be_left(void) {
  cb_action[0] = CB_HOLD;
  cb_action[1] = CB_HOLD;
  receive_into_a(0);
  TEST_ASSERT_EQUAL_PTR(ntb_a, recv_held[0]);

  // holding B too would leave no NTB to receive into: the glue logic must copy it, and B is re-armed
  build_ntb(ntb_b, NDP_FIRST, NDP_FIRST_DG0, 0);
  out_buf = NULL;
  receive();
  TEST_ASSERT_EQUAL(2, recv_count);
  TEST_ASSERT_NULL(recv_held[1]);
  TEST_ASSERT_EQUAL_PTR(ntb_b, out_buf);
}

void test_reset_keeps_held_ntb_off_free_list(void) {
  cb_action[0] = CB_HOLD;
  receive_into_a(0);
  TEST_ASSERT_EQUAL_PTR(ntb_a, recv_held[0]);

  // A is still held after the reset: reception re-arms into B
  out_buf = NULL;
  bus_reset();
  TEST_ASSERT_EQUAL_PTR(ntb_b, out_buf);

  release(0);
  TEST_ASSERT_EQUAL_PTR(ntb_b, out_buf);

  // the last release put A on the free list: completing B re-arms into A
  build_ntb(ntb_b, NDP_FIRST, NDP_FIRST_DG0, 0);
  out_buf = NULL;
  receive();
  TEST_ASSERT_EQUAL(2, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_b + NDP_FIRST_DG0, recv_src[1]);
  TEST_ASSERT_EQUAL_PTR(ntb_a, out_buf);
}

void test_nested_reset_stops_outer_delivery(void) {
  // the reset inside the first callback re-arms A, which receives an NTB with its NDP16 at the end; the nested
  // delivery leaves A with the glue logic, at the same address as before the reset
  cb_action[0] = CB_RESET;
  cb_action[1] = CB_BUSY;
  receive_into_a(NDP_FIRST_DG1);
  TEST_ASSERT_EQUAL(2, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_a + NDP_FIRST_DG0, recv_src[0]);
  TEST_ASSERT_EQUAL_PTR(ntb_a + NDP_LAST_DG0, recv_src[1]);

  // the outer delivery read nothing from the old NDP16 position, whose entries are now zero payload bytes: A still
  // holds the new NTB, from its first datagram on
  tud_network_recv_renew();
  TEST_ASSERT_EQUAL(3, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_a + NDP_LAST_DG0, recv_src[2]);
  tud_network_recv_renew();
  TEST_ASSERT_EQUAL(4, recv_count);
  TEST_ASSERT_EQUAL_PTR(ntb_a + NDP_LAST_DG1, recv_src[3]);
}
