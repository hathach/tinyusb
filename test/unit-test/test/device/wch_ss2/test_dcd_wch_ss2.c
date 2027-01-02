/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "unity.h"

// Compile the driver itself, against RAM registers (test/support/fake_vendor/ch32h417.h). Its bring-up is not run here:
// it writes PHY registers at absolute addresses.
#include "../../../../../src/portable/wch/wch_ss2/dcd_wch_ss2.c"

enum { RHPORT = 0 };

enum { LINK_CFG_OTHER = LINK_RX_EQ_EN | LINK_RX_TERM_EN, ISO_DLY_RESET = 0x28, ISO_DLY = 0x1230 };

USBSSD_TypeDef test_usbssd;
RCC_TypeDef    test_rcc;
TIM_TypeDef    test_tim12;

void NVIC_EnableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void NVIC_DisableIRQ(IRQn_Type IRQn) {
  (void) IRQn;
}

void RCC_GetClocksFreq(RCC_ClocksTypeDef* RCC_Clocks) {
  RCC_Clocks->HCLK_Frequency = 100000000;
}

void RCC_HBPeriphClockCmd(uint32_t RCC_HBPeriph, FunctionalState NewState) {
  (void) RCC_HBPeriph;
  (void) NewState;
}

void RCC_HB2PeriphClockCmd(uint32_t RCC_HB2Periph, FunctionalState NewState) {
  (void) RCC_HB2Periph;
  (void) NewState;
}

void RCC_PIPECmd(FunctionalState NewState) {
  (void) NewState;
}

void RCC_UTMIcmd(FunctionalState NewState) {
  (void) NewState;
}

static dcd_event_t last_event;
static uint8_t     event_count;

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  last_event = *event;
  event_count++;
}

void usbd_spin_lock(bool in_isr) {
  (void) in_isr;
}

void usbd_spin_unlock(bool in_isr) {
  (void) in_isr;
}

// a zero-length request whose status stage completed
static void request_acked(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue) {
  const tusb_control_request_t request = {
    .bmRequestType = bmRequestType,
    .bRequest      = bRequest,
    .wValue        = wValue,
  };
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_rcv_tagid));
  dcd_edpt0_status_complete(RHPORT, &request);
}

void setUp(void) {
  memset(&test_usbssd, 0, sizeof(test_usbssd));
  USBSSD->LINK_CFG     = LINK_CFG_OTHER;
  USBSSD->LINK_ISO_DLY = ISO_DLY_RESET;
  event_count          = 0;
}

void tearDown(void) {
}

//--------------------------------------------------------------------+
// Link settings applied at the status stage. Without a data stage bmRequestType's direction bit is ignored
// (USB 3.2 9.3.1), so usbd ACKs both encodings.
//--------------------------------------------------------------------+
static const uint8_t std_device[] = {0x00, 0x80};

static void check_u_state_feature(uint16_t feature, uint32_t allow) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(std_device); i++) {
    request_acked(std_device[i], TUSB_REQ_SET_FEATURE, feature);
    TEST_ASSERT_EQUAL_HEX32(LINK_CFG_OTHER | allow, USBSSD->LINK_CFG);
    request_acked(std_device[i], TUSB_REQ_CLEAR_FEATURE, feature);
    TEST_ASSERT_EQUAL_HEX32(LINK_CFG_OTHER, USBSSD->LINK_CFG);
  }
}

void test_u1_enable_sets_link_allow(void) {
  check_u_state_feature(TUSB_REQ_FEATURE_U1_ENABLE, LINK_U1_ALLOW);
}

void test_u2_enable_sets_link_allow(void) {
  check_u_state_feature(TUSB_REQ_FEATURE_U2_ENABLE, LINK_U2_ALLOW);
}

void test_isoch_delay_sets_link_iso_dly(void) {
  for (size_t i = 0; i < TU_ARRAY_SIZE(std_device); i++) {
    USBSSD->LINK_ISO_DLY = ISO_DLY_RESET;
    request_acked(std_device[i], TUSB_REQ_SET_ISOCH_DELAY, ISO_DLY);
    TEST_ASSERT_EQUAL_HEX16(ISO_DLY, USBSSD->LINK_ISO_DLY);
  }
}

// the same bRequest and wValue of another type or recipient is not a link setting
void test_other_type_or_recipient_leaves_link_alone(void) {
  static const uint8_t others[] = {
    0x01, 0x81, // standard, interface
    0x02, 0x82, // standard, endpoint
    0x20, 0xA0, // class, device
    0x40, 0xC0, // vendor, device
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(others); i++) {
    request_acked(others[i], TUSB_REQ_SET_FEATURE, TUSB_REQ_FEATURE_U1_ENABLE);
    request_acked(others[i], TUSB_REQ_SET_FEATURE, TUSB_REQ_FEATURE_U2_ENABLE);
    request_acked(others[i], TUSB_REQ_SET_ISOCH_DELAY, ISO_DLY);
    TEST_ASSERT_EQUAL_HEX32(LINK_CFG_OTHER, USBSSD->LINK_CFG);
    TEST_ASSERT_EQUAL_HEX16(ISO_DLY_RESET, USBSSD->LINK_ISO_DLY);
  }
}

//--------------------------------------------------------------------+
// OUT chains: as many whole packets as the companion's burst and the buffer allow, the tail through the bounce buffer
//--------------------------------------------------------------------+
enum { EP_OUT = 0x01, MPS = 1024 };

static uint8_t rx_buf[20 * MPS];

static void open_out_ep(uint8_t xfer_type, uint16_t mps, uint8_t max_burst) {
  const uint8_t desc[] = {
    7, TUSB_DESC_ENDPOINT, EP_OUT, xfer_type, U16_TO_U8S_LE(mps), 1,
    6, TUSB_DESC_SUPERSPEED_ENDPOINT_COMPANION, max_burst, 0, 0, 0
  };
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, (const tusb_desc_endpoint_t*) desc));
}

static void open_out(uint8_t max_burst) {
  open_out_ep(TUSB_XFER_BULK, MPS, max_burst);
}

static void check_armed(uint8_t npkt, const void* dma) {
  TEST_ASSERT_EQUAL_UINT8(npkt, USBSSD->EP1_RX.UEP_RX_CHAIN_MAX_NUMP);
  TEST_ASSERT_EQUAL_UINT8(npkt, USBSSD->EP1_RX.UEP_RX_CR & 0x1F);
  TEST_ASSERT_EQUAL_UINT16(MPS, USBSSD->EP1_RX.UEP_RX_DMA_OFS);
  TEST_ASSERT_EQUAL_HEX32((uint32_t) (uintptr_t) dma, USBSSD->EP1_RX.UEP_RX_DMA);
}

static void chain_done(uint8_t npkt, uint16_t last_len) {
  USBSSD->EP1_RX.UEP_RX_CHAIN_NUMP = npkt;
  USBSSD->EP1_RX.UEP_RX_CHAIN_LEN  = last_len;
  handle_ep_out(RHPORT, EP_OUT);
}

static void check_complete(uint32_t len) {
  TEST_ASSERT_EQUAL_UINT8(1, event_count);
  TEST_ASSERT_EQUAL_UINT32(len, last_event.xfer_complete.len);
}

void test_out_burst_is_the_companions(void) {
  open_out(3);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 10 * MPS, false));
  check_armed(4, rx_buf);
}

void test_out_chain_takes_sixteen_packets(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 20 * MPS, false));
  check_armed(16, rx_buf);
}

// bMaxBurst is 0..15, but usbd does not check it
void test_out_burst_is_clamped(void) {
  open_out(255);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 20 * MPS, false));
  check_armed(16, rx_buf);
}

// only 1024-byte bulk says that usbd saw a SuperSpeed link and checked the companion: nothing else is read as one
void test_out_burst_is_one_without_a_checked_companion(void) {
  open_out_ep(TUSB_XFER_BULK, 512, 15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 10 * 512, false));
  TEST_ASSERT_EQUAL_UINT8(1, USBSSD->EP1_RX.UEP_RX_CHAIN_MAX_NUMP);

  const uint8_t periodic[] = {TUSB_XFER_ISOCHRONOUS, TUSB_XFER_INTERRUPT};
  for (size_t i = 0; i < TU_ARRAY_SIZE(periodic); i++) {
    open_out_ep(periodic[i], MPS, 15);
    TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 10 * MPS, false));
    check_armed(1, rx_buf);
  }
}

// a chain never takes more whole packets than the buffer holds; the tail lands in the bounce buffer
void test_out_tail_goes_through_the_bounce_buffer(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 2 * MPS + 100, false));
  check_armed(2, rx_buf);
  chain_done(2, MPS);
  TEST_ASSERT_EQUAL_UINT8(0, event_count);
  check_armed(1, rx_bounce[0]);

  memset(rx_buf, 0, sizeof(rx_buf));
  memset(rx_bounce[0], 0xA5, MPS);
  chain_done(1, MPS); // the host sent more than the transfer has left
  check_complete(2 * MPS + 100);
  TEST_ASSERT_EACH_EQUAL_HEX8(0xA5, rx_buf + 2 * MPS, 100);
  TEST_ASSERT_EQUAL_HEX8(0, rx_buf[2 * MPS + 100]);
}

void test_out_short_packet_ends_the_transfer(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 16 * MPS, false));
  chain_done(3, 10);
  check_complete(2 * MPS + 10);
}

void test_out_zlp_after_full_packets_ends_the_transfer(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 16 * MPS, false));
  chain_done(3, 0);
  check_complete(2 * MPS);
}

// the host ended the burst with a full packet: the transfer goes on where the data stopped
void test_out_chain_ended_early_by_a_full_packet_is_rearmed(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 16 * MPS, false));
  chain_done(3, MPS);
  TEST_ASSERT_EQUAL_UINT8(0, event_count);
  check_armed(13, rx_buf + 3 * MPS);
}

// clear-halt on a running endpoint resets the chain: the packets it took stay received
void test_out_clear_stall_keeps_the_running_chains_packets(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 16 * MPS, false));
  USBSSD->EP1_RX.UEP_RX_ST         = 0;
  USBSSD->EP1_RX.UEP_RX_CHAIN_NUMP = 3;
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  TEST_ASSERT_EQUAL_UINT8(0, event_count);
  check_armed(13, rx_buf + 3 * MPS);
}

void test_out_clear_stall_completes_a_finished_chain(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 16 * MPS, false));
  USBSSD->EP1_RX.UEP_RX_ST         = USBSS_EP_RX_INT_FLAG;
  USBSSD->EP1_RX.UEP_RX_CHAIN_NUMP = 3;
  USBSSD->EP1_RX.UEP_RX_CHAIN_LEN  = 10;
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  check_complete(2 * MPS + 10);
}

void test_out_clear_stall_after_stall_does_not_rearm(void) {
  open_out(15);
  TEST_ASSERT_TRUE(dcd_edpt_xfer(RHPORT, EP_OUT, rx_buf, 16 * MPS, false));
  dcd_edpt_stall(RHPORT, EP_OUT);
  USBSSD->EP1_RX.UEP_RX_CHAIN_NUMP     = 3;
  USBSSD->EP1_RX.UEP_RX_CHAIN_MAX_NUMP = 0;
  dcd_edpt_clear_stall(RHPORT, EP_OUT);
  TEST_ASSERT_EQUAL_UINT8(0, event_count);
  TEST_ASSERT_EQUAL_UINT8(0, USBSSD->EP1_RX.UEP_RX_CHAIN_MAX_NUMP);
}

// EOB_MODE makes the host fail every full-size isochronous packet below 1024 bytes (#4693); bulk needs it
void test_in_eob_mode_is_off_for_isochronous_only(void) {
  static const uint8_t bulk[] = {7, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_BULK, U16_TO_U8S_LE(MPS), 0};
  static const uint8_t iso[]  = {7, TUSB_DESC_ENDPOINT, 0x82, TUSB_XFER_ISOCHRONOUS, U16_TO_U8S_LE(512), 1};
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, (const tusb_desc_endpoint_t*) bulk));
  TEST_ASSERT_TRUE(dcd_edpt_open(RHPORT, (const tusb_desc_endpoint_t*) iso));
  TEST_ASSERT_BITS(USBSS_EP_TX_EOB_MODE | USBSS_EP_TX_ISO_MODE, USBSS_EP_TX_EOB_MODE, USBSSD->EP1_TX.UEP_TX_CFG);
  TEST_ASSERT_BITS(USBSS_EP_TX_EOB_MODE | USBSS_EP_TX_ISO_MODE, USBSS_EP_TX_ISO_MODE, USBSSD->EP2_TX.UEP_TX_CFG);
}
