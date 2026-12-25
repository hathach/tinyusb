// SPDX-License-Identifier: MIT
// The Type-C stack and the UCPD driver on RAM registers. The fixture plays the port partner and the UCPD: it puts a
// received message where the RX DMA points, and takes a sent one from where the TX DMA points once TXSEND is set.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "tusb_option.h"
#include "stm32g4xx.h"
#include "typec/tcd.h"
#include "typec/usbc.h"

UCPD_TypeDef           test_ucpd;
uint32_t               test_dma[12] __attribute__((section(".test_dma")));
DMAMUX_Channel_TypeDef test_dmamux[2];
PWR_TypeDef            test_pwr;
void (*test_before_mask)(void);

static bool request_in_cb; // answer Source_Capabilities from the callback, as the example does
static bool request_result;

static bool send_request(uint8_t object_position) {
  const uint32_t rdo = (uint32_t) object_position << 28;
  return tuc_msg_request(0, &rdo);
}

bool tuc_pd_data_received_cb(uint8_t rhport, pd_header_t const *header, uint8_t const *dobj, uint8_t const *p_end) {
  (void) rhport;
  (void) header;
  (void) dobj;
  (void) p_end;
  if (request_in_cb) {
    request_result = send_request(1);
  }
  return true;
}

static void irq(uint32_t flags) {
  test_ucpd.SR = flags;
  tcd_int_handler(0);
  test_ucpd.SR = 0;
}

static void cc_level(uint32_t cc1) {
  irq(UCPD_SR_TYPECEVT1 | (cc1 << UCPD_SR_TYPEC_VSTATE_CC1_Pos));
}

static void attach(void) {
  cc_level(3);
  tuc_task_ext(0, false);
}

static void detach(void) {
  cc_level(0);
  tuc_task_ext(0, false);
}

// The partner's message ends, in one interrupt with other flags; the driver starts its GoodCRC
static void receive_irq(uint32_t flags, uint8_t type, uint8_t n_data_obj, uint8_t specs_rev) {
  const pd_header_t header = {
    .msg_type = type, .specs_rev = specs_rev, .n_data_obj = n_data_obj, .data_role = 1, .power_role = 1};
  assert(DMA1_Channel1->CCR & DMA_CCR_EN);
  uint8_t *rx_buf = (uint8_t *) (uintptr_t) DMA1_Channel1->CMAR;
  memset(rx_buf, 0, 2u + 4u * n_data_obj);
  memcpy(rx_buf, &header, sizeof(header));
  test_ucpd.RX_PAYSZ  = 2u + 4u * n_data_obj;
  test_ucpd.RX_ORDSET = 0;
  irq(UCPD_SR_RXORDDET | UCPD_SR_RXMSGEND | flags);
}

static void receive_with(uint32_t flags, uint8_t type, uint8_t n_data_obj, uint8_t specs_rev) {
  tuc_task_ext(0, false); // arms the reception again after an earlier message
  receive_irq(flags, type, n_data_obj, specs_rev);
}

static void receive(uint8_t type, uint8_t n_data_obj, uint8_t specs_rev) {
  receive_with(0, type, n_data_obj, specs_rev);
}

typedef struct {
  pd_header_t header;
  uint32_t    rdo;
} sent_t;

// The transmission ends with flag. Return the message that was on the wire
static sent_t tx_end(uint32_t flag) {
  sent_t sent = {0};
  assert(test_ucpd.CR & UCPD_CR_TXSEND);
  assert(DMA1_Channel2->CCR & DMA_CCR_EN);
  assert(DMA1_Channel2->CNDTR == test_ucpd.TX_PAYSZ);
  const uint8_t *tx_buf = (const uint8_t *) (uintptr_t) DMA1_Channel2->CMAR;
  memcpy(&sent.header, tx_buf, sizeof(sent.header));
  if (sent.header.n_data_obj) {
    memcpy(&sent.rdo, tx_buf + 2, 4);
  }
  assert(test_ucpd.TX_PAYSZ == 2u + 4u * sent.header.n_data_obj);

  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  irq(flag);
  return sent;
}

static bool tx_idle(void) {
  return !(test_ucpd.CR & UCPD_CR_TXSEND) && !(DMA1_Channel2->CCR & DMA_CCR_EN);
}

static void expect_good_crc(void) {
  const sent_t sent = tx_end(UCPD_SR_TXMSGSENT);
  assert(sent.header.msg_type == PD_CTRL_GOOD_CRC && sent.header.n_data_obj == 0);
}

static void expect_request(uint8_t object_position, uint8_t specs_rev) {
  const sent_t sent = tx_end(UCPD_SR_TXMSGSENT);
  assert(sent.header.msg_type == PD_DATA_REQUEST && sent.header.n_data_obj == 1);
  assert(sent.header.specs_rev == specs_rev);
  assert(sent.rdo == (uint32_t) object_position << 28);
}

static void expect_soft_reset(uint8_t specs_rev) {
  const sent_t sent = tx_end(UCPD_SR_TXMSGSENT);
  assert(sent.header.msg_type == PD_CTRL_SOFT_RESET && sent.header.n_data_obj == 0);
  assert(sent.header.specs_rev == specs_rev);
}

static void source_caps(uint8_t specs_rev) {
  receive(PD_DATA_SOURCE_CAP, 1, specs_rev);
  tuc_task_ext(0, false);
  expect_good_crc();
}

//--------------------------------------------------------------------+
// Revision
//--------------------------------------------------------------------+
static void test_request_in_callback_carries_the_source_revision(void) {
  attach();
  request_in_cb = true;
  source_caps(PD_REV_20);
  request_in_cb = false;
  assert(request_result);
  expect_request(1, PD_REV_20);
  detach();
}

static void test_revision_is_kept_until_detach_or_hard_reset(void) {
  attach();
  source_caps(PD_REV_20);
  assert(tuc_msg_soft_reset(0));
  expect_soft_reset(PD_REV_20);
  cc_level(2); // the source changes its Rp, still attached
  source_caps(PD_REV_30); // found already
  assert(send_request(1));
  expect_request(1, PD_REV_20);

  irq(UCPD_SR_RXHRSTDET);
  tuc_task_ext(0, false);
  source_caps(PD_REV_30);
  assert(send_request(1));
  expect_request(1, PD_REV_30);

  detach();
  attach();
  source_caps(PD_REV_20);
  assert(send_request(1));
  expect_request(1, PD_REV_20);
  detach();
}

// The event queue is full when the Hard Reset arrives
static void test_hard_reset_is_not_lost_in_a_full_queue(void) {
  attach();
  source_caps(PD_REV_20);
  for (unsigned i = 0; i <= CFG_TUC_TASK_QUEUE_SZ; i++) {
    cc_level(1 + (i & 1));
  }
  irq(UCPD_SR_RXHRSTDET);
  tuc_task_ext(0, false);
  source_caps(PD_REV_30);
  assert(send_request(1));
  expect_request(1, PD_REV_30);
  detach();
}

// Source_Capabilities arrive after the message is requested and before the interrupt is masked to send it
static void source_caps_before_mask(void) {
  receive_irq(0, PD_DATA_SOURCE_CAP, 1, PD_REV_20);
}

static void test_revision_is_taken_when_the_message_is_sent(void) {
  attach();
  test_before_mask = source_caps_before_mask;
  assert(send_request(1));
  assert(test_before_mask == NULL);
  expect_good_crc();
  expect_request(1, PD_REV_20);
  detach();
}

static void test_revision_is_not_above_ours(void) {
  attach();
  source_caps(3); // reserved
  assert(send_request(1));
  expect_request(1, PD_REV_30);
  detach();
}

//--------------------------------------------------------------------+
// One message at a time
//--------------------------------------------------------------------+
static void test_second_message_is_refused_until_the_first_is_sent(void) {
  attach();
  assert(send_request(1));
  assert(!send_request(2));
  assert(!tuc_msg_soft_reset(0));
  expect_request(1, PD_REV_30);
  assert(tx_idle());

  assert(tuc_msg_soft_reset(0));
  expect_soft_reset(PD_REV_30);
  detach();
}

// The end of the driver's GoodCRC is not the end of the message behind it. The STM32U5 DMA (dma_off) clears its enable
// bit after the last byte, while the UCPD still sends the CRC
static void check_message_behind_a_good_crc(bool dma_off) {
  attach();
  receive(PD_DATA_SOURCE_CAP, 1, PD_REV_30);
  if (dma_off) {
    DMA1_Channel2->CCR &= ~DMA_CCR_EN;
  }
  assert(send_request(1));
  assert(!tuc_msg_soft_reset(0));
  assert(test_ucpd.TX_PAYSZ == 2);
  irq(UCPD_SR_TXMSGSENT);
  assert(!send_request(2));
  expect_request(1, PD_REV_30);

  assert(send_request(2));
  expect_request(2, PD_REV_30);
  detach();
}

static void test_message_behind_a_good_crc_is_kept(void) {
  check_message_behind_a_good_crc(false);
  check_message_behind_a_good_crc(true);
}

// One interrupt reports the end of our transmission and a received message: the GoodCRC starts after the first is done
static void test_transmission_and_reception_end_in_one_interrupt(void) {
  const uint32_t flags[] = {UCPD_SR_TXMSGSENT, UCPD_SR_TXMSGDISC};
  attach();
  for (unsigned i = 0; i < TU_ARRAY_SIZE(flags); i++) {
    assert(send_request(1));
    test_ucpd.CR &= ~UCPD_CR_TXSEND;
    receive_with(flags[i], PD_DATA_SOURCE_CAP, 1, PD_REV_30);
    assert(send_request(2)); // waits behind the GoodCRC
    expect_good_crc();
    expect_request(2, PD_REV_30);
  }

  // the same with a message pending behind an earlier GoodCRC: it stays behind the new one
  receive(PD_DATA_SOURCE_CAP, 1, PD_REV_30);
  assert(send_request(1));
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  receive_with(UCPD_SR_TXMSGSENT, PD_DATA_SOURCE_CAP, 1, PD_REV_30);
  assert(!send_request(2));
  expect_good_crc();
  expect_request(1, PD_REV_30);
  detach();
}

static void test_hard_reset_drops_the_message(void) {
  attach();
  assert(send_request(1)); // being sent
  irq(UCPD_SR_RXHRSTDET);
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  assert(tx_idle());

  receive(PD_DATA_SOURCE_CAP, 1, PD_REV_30);
  assert(send_request(1)); // pending
  irq(UCPD_SR_RXHRSTDET);
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  irq(UCPD_SR_TXUND); // raised by the abort
  assert(tx_idle());

  assert(send_request(2));
  expect_request(2, PD_REV_30);
  detach();
}

static void test_failed_transmission_frees_the_buffer(void) {
  const uint32_t flags[] = {UCPD_SR_TXMSGDISC, UCPD_SR_TXMSGABT, UCPD_SR_TXUND};
  attach();
  for (unsigned i = 0; i < TU_ARRAY_SIZE(flags); i++) {
    assert(send_request(1));
    (void) tx_end(flags[i]);
    assert(tx_idle());
  }
  assert(send_request(2));
  expect_request(2, PD_REV_30);

  // more ends than the event queue holds
  for (unsigned i = 0; i < 2 * CFG_TUC_TASK_QUEUE_SZ; i++) {
    assert(send_request(1));
    expect_request(1, PD_REV_30);
  }
  detach();
}

// The partner's message overtakes ours, whose end the UCPD reports only once the line is idle
static void test_received_message_during_a_send_frees_the_buffer(void) {
  attach();
  assert(send_request(1));
  receive(PD_CTRL_PING, 0, PD_REV_30);
  irq(UCPD_SR_TXMSGDISC);
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  assert(send_request(2));
  expect_request(2, PD_REV_30);
  detach();
}

static void test_detach_drops_the_message(void) {
  attach();
  assert(send_request(1));
  detach();
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  assert(tx_idle());
  assert(!send_request(1)); // nothing attached

  attach();
  receive(PD_DATA_SOURCE_CAP, 1, PD_REV_30);
  assert(send_request(1)); // pending
  detach();
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  attach();
  irq(UCPD_SR_TXUND); // raised by the abort, masked until the attach
  assert(tx_idle());
  assert(send_request(2));
  expect_request(2, PD_REV_30);

  assert(send_request(1));
  assert(tuc_disconnect(0));
  tuc_task_ext(0, false);
  test_ucpd.CR &= ~UCPD_CR_TXSEND;
  assert(!send_request(1));
  assert(tuc_connect(0));
  attach();
  assert(send_request(2));
  expect_request(2, PD_REV_30);
  detach();
}

int main(void) {
  assert((uintptr_t) test_dma == DMA1_BASE);
  assert(tuc_init(0, TUSB_TYPEC_PORT_SNK));

  test_request_in_callback_carries_the_source_revision();
  test_revision_is_kept_until_detach_or_hard_reset();
  test_hard_reset_is_not_lost_in_a_full_queue();
  test_revision_is_taken_when_the_message_is_sent();
  test_revision_is_not_above_ours();
  test_second_message_is_refused_until_the_first_is_sent();
  test_message_behind_a_good_crc_is_kept();
  test_transmission_and_reception_end_in_one_interrupt();
  test_failed_transmission_frees_the_buffer();
  test_received_message_during_a_send_frees_the_buffer();
  test_hard_reset_drops_the_message();
  test_detach_drops_the_message();

  assert(tx_idle());
  printf("typec_stm32: ok\n");
  return 0;
}
