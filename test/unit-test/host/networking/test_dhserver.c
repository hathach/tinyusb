// SPDX-License-Identifier: MIT
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "dhserver.h"
#include "lwip_fake.h"

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK };

#define OPTIONS   240                    // offset of the options in a DHCP message
#define NO_REPLY  0
#define SERVER_ID 54, 4, 192, 168, 7, 1

static dhcp_entry_t        entries[2];
static const dhcp_config_t config = {{IP(192, 168, 7, 1)}, 67, {IP(192, 168, 7, 1)}, "usb", 2, entries};

static uint8_t  msg[600];
static uint16_t msg_len;

// A client message whose options are exactly the given bytes.
#define MESSAGE(client, ciaddr, ...)                                                                                   \
  message(client, ciaddr, (const uint8_t[]) {__VA_ARGS__}, sizeof((const uint8_t[]) {__VA_ARGS__}))

static void message(uint8_t client, uint32_t ciaddr, const uint8_t *options, uint16_t options_len) {
  memset(msg, 0, sizeof(msg));
  msg[0] = 1;                            // op: BOOTREQUEST
  msg[1] = 1;                            // htype: Ethernet
  msg[2] = 6;                            // hlen
  memcpy(&msg[12], &ciaddr, 4);
  memset(&msg[28], client, 6);           // chaddr
  memcpy(&msg[236], (const uint8_t[]) {0x63, 0x82, 0x53, 0x63}, 4);
  memcpy(&msg[OPTIONS], options, options_len);
  msg_len = (uint16_t) (OPTIONS + options_len);
}

// The host part of the address the reply to msg hands out, NO_REPLY when there is none.
static uint8_t answer(uint8_t type) {
  deliver(msg, msg_len);
  if (reply.len == 0) {
    return NO_REPLY;
  }
  assert(reply.data[OPTIONS] == 53 && reply.data[OPTIONS + 2] == type);
  return reply.data[19];
}

static void setup(void) {
  memset(entries, 0, sizeof(entries));
  entries[0].addr.addr = IP(192, 168, 7, 2);
  entries[1].addr.addr = IP(192, 168, 7, 3);
  assert(dhserv_init(&config) == ERR_OK);
  // the server refuses client 0xee's REQUEST for .3, whose bytes stay in a buffer that is not cleared
  memset(entries[1].mac, 0xdd, 6);
  MESSAGE(0xee, 0, 53, 1, REQUEST, 50, 4, 192, 168, 7, 3, 255);
  assert(answer(ACK) == NO_REPLY);
  memset(entries[1].mac, 0, 6);
}

static void test_discover_then_request(void) {
  setup();
  MESSAGE(1, 0, 53, 1, DISCOVER, 255);
  assert(answer(OFFER) == 2);
  MESSAGE(1, 0, 53, 1, REQUEST, SERVER_ID, 50, 4, 192, 168, 7, 2, 255);
  assert(answer(ACK) == 2);
  assert(entries[0].mac[0] == 1);
}

// RFC 2131 4.3.2: a renewing client fills ciaddr and must not send option 50
static void test_renewal_is_acked_from_ciaddr(void) {
  setup();
  MESSAGE(1, 0, 53, 1, REQUEST, 50, 4, 192, 168, 7, 2, 255);
  assert(answer(ACK) == 2);
  MESSAGE(1, IP(192, 168, 7, 2), 53, 1, REQUEST, 255);
  assert(answer(ACK) == 2);
  assert(reply.dst == IP(192, 168, 7, 2));
  MESSAGE(2, IP(192, 168, 7, 2), 53, 1, REQUEST, 255);
  assert(answer(ACK) == NO_REPLY);       // another client's lease
  MESSAGE(2, 0, 53, 1, REQUEST, 255);
  assert(answer(ACK) == NO_REPLY);
}

static void test_a_refused_request_keeps_the_lease(void) {
  setup();
  MESSAGE(1, 0, 53, 1, REQUEST, 50, 4, 192, 168, 7, 2, 255);
  assert(answer(ACK) == 2);
  MESSAGE(1, 0, 53, 1, REQUEST, 50, 4, 10, 0, 0, 5, 255);
  assert(answer(ACK) == NO_REPLY);
  MESSAGE(2, 0, 53, 1, DISCOVER, 255);
  assert(answer(OFFER) == 3);            // .2 is still client 1's
  MESSAGE(1, 0, 53, 1, REQUEST, 50, 4, 192, 168, 7, 3, 255);
  assert(answer(ACK) == 3);              // a client that moves gives its old address back
  MESSAGE(2, 0, 53, 1, DISCOVER, 255);
  assert(answer(OFFER) == 2);
}

static void test_an_unsent_ack_changes_no_lease(void) {
  setup();
  MESSAGE(1, 0, 53, 1, REQUEST, 50, 4, 192, 168, 7, 2, 255);
  assert(answer(ACK) == 2);
  MESSAGE(1, 0, 53, 1, REQUEST, 50, 4, 192, 168, 7, 3, 255);
  send_result = ERR_MEM;
  assert(answer(ACK) == NO_REPLY);
  send_result = ERR_OK;
  assert(entries[0].mac[0] == 1 && entries[1].mac[0] == 0);
}

static void test_a_request_to_another_server_is_ignored(void) {
  setup();
  MESSAGE(1, 0, 53, 1, REQUEST, 54, 4, 192, 168, 7, 9, 50, 4, 192, 168, 7, 2, 255);
  assert(answer(ACK) == NO_REPLY);
  assert(entries[0].mac[0] == 0);
}

static void test_only_what_was_received_is_parsed(void) {
  setup();
  MESSAGE(1, 0, 53, 1, DISCOVER, 255);
  msg_len = 34;                          // chaddr, then nothing
  assert(answer(ACK) == NO_REPLY);
  setup();
  MESSAGE(1, 0, 255);
  msg_len = OPTIONS;                     // no options at all
  assert(answer(ACK) == NO_REPLY);
  setup();
  MESSAGE(1, 0, 53, 1, REQUEST);         // the option that would follow is the earlier client's
  assert(answer(ACK) == NO_REPLY);
  setup();
  MESSAGE(1, 0, 53, 1, DISCOVER, 255);
  msg[236] = 0;                          // no magic cookie
  assert(answer(OFFER) == NO_REPLY);
}

static void test_option_encoding(void) {
  setup();
  MESSAGE(1, 0, 0, 0, 0, 53, 1, DISCOVER, 0, 255);
  assert(answer(OFFER) == 2);            // PAD has no length byte
  MESSAGE(1, 0, 255, 53, 1, DISCOVER);
  assert(answer(OFFER) == NO_REPLY);     // nothing counts behind END
  MESSAGE(1, 0, 53, 0, DISCOVER, 255);
  assert(answer(OFFER) == NO_REPLY);     // a message type of no length
  MESSAGE(1, 0, 53);
  assert(answer(OFFER) == NO_REPLY);

  // an address or server that is there but cannot be read is not one that is absent: no renewal from ciaddr
  const uint32_t own = IP(192, 168, 7, 2);
  MESSAGE(1, own, 53, 1, REQUEST, 50, 3, 192, 168, 7, 255);
  assert(answer(ACK) == NO_REPLY);
  MESSAGE(1, own, 53, 1, REQUEST, 50, 4, 192, 168, 7);
  assert(answer(ACK) == NO_REPLY);
  MESSAGE(1, own, 53, 1, REQUEST, 54, 3, 192, 168, 7, 255);
  assert(answer(ACK) == NO_REPLY);
  MESSAGE(1, own, 53, 1, REQUEST, 12, 9, 'c', 'u', 't');
  assert(answer(ACK) == NO_REPLY);
  assert(entries[0].mac[0] == 0);

  // options behind the 275 bytes the server sends itself
  uint8_t options[300] = {60, 200};
  options[202]         = 60;
  options[203]         = 80;
  memcpy(&options[284], (const uint8_t[]) {53, 1, DISCOVER}, 3);
  message(1, 0, options, sizeof(options));
  assert(answer(OFFER) == 2);
}

int main(void) {
  test_discover_then_request();
  test_renewal_is_acked_from_ciaddr();
  test_a_refused_request_keeps_the_lease();
  test_an_unsent_ack_changes_no_lease();
  test_a_request_to_another_server_is_ignored();
  test_only_what_was_received_is_parsed();
  test_option_encoding();
  printf("dhserver: ok\n");
  return 0;
}
