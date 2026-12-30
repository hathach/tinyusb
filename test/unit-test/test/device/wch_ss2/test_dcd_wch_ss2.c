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

void dcd_event_handler(dcd_event_t const* event, bool in_isr) {
  (void) event;
  (void) in_isr;
}

static unsigned critical_depth;
static unsigned critical_depth_max;
static unsigned critical_enters;

void usbd_critical_enter(bool in_isr) {
  (void) in_isr;
  critical_enters++;
  critical_depth++;
  critical_depth_max = TU_MAX(critical_depth_max, critical_depth);
}

void usbd_critical_exit(bool in_isr) {
  (void) in_isr;
  TEST_ASSERT_NOT_EQUAL(0, critical_depth);
  critical_depth--;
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
  critical_depth = critical_depth_max = critical_enters = 0;
}

void tearDown(void) {
  // the critical section does not nest on every OSAL port
  TEST_ASSERT_EQUAL(0, critical_depth);
  TEST_ASSERT_LESS_OR_EQUAL(1, critical_depth_max);
}

// arms the status ZLP inside its own section rather than through dcd_edpt_xfer(), which takes it again
void test_set_address_arms_status_in_one_section(void) {
  TEST_ASSERT_TRUE(dcd_edpt0_setup_begin(RHPORT, setup_rcv_tagid));
  critical_enters = 0;
  dcd_set_address(RHPORT, 5);
  TEST_ASSERT_EQUAL(1, critical_enters);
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
