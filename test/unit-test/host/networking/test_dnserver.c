// SPDX-License-Identifier: MIT
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "dnserver.h"
#include "lwip_fake.h"

enum { TYPE_A = 1, TYPE_AAAA = 28, CLASS_IN = 1, CLASS_CHAOS = 3 };

#define HEADER   12
#define QUESTION (HEADER + 10 + 4)       // "tiny.usb", type and class

static bool lookup(const char *name, ip4_addr_t *addr) {
  addr->addr = IP(192, 168, 7, 1);
  return strcmp(name, "tiny.usb") == 0;
}

static uint16_t count(uint8_t record) {
  return (uint16_t) ((reply.data[4 + 2 * record] << 8) | reply.data[5 + 2 * record]);
}

static void query(uint8_t type, uint8_t class, bool edns) {
  static const uint8_t opt[] = {0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, 0};
  uint8_t              msg[QUESTION + sizeof(opt)] =
    {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, edns, 4, 't', 'i', 'n', 'y', 3, 'u', 's', 'b', 0, 0, type, 0, class};
  memcpy(&msg[QUESTION], opt, sizeof(opt));
  deliver(msg, (uint16_t) (QUESTION + (edns ? sizeof(opt) : 0)));
  assert(reply.len >= QUESTION && (reply.data[2] & 0x80) != 0 && (reply.data[3] & 0x0f) == 0);
  assert(count(0) == 1 && count(2) == 0 && count(3) == 0);
}

int main(void) {
  static const uint8_t answer[] = {0xc0, 0x0c, 0, TYPE_A, 0, CLASS_IN, 0, 0, 0, 32, 0, 4, 192, 168, 7, 1};
  assert(dnserv_init(IP_ADDR_ANY, 53, lookup) == ERR_OK);

  for (int edns = 0; edns < 2; edns++) { // the additional record of the query is not in the reply
    query(TYPE_A, CLASS_IN, edns);
    assert(count(1) == 1 && reply.len == QUESTION + sizeof(answer));
    assert(memcmp(&reply.data[QUESTION], answer, sizeof(answer)) == 0);

    // the name exists, but has no such record
    query(TYPE_AAAA, CLASS_IN, edns);
    assert(count(1) == 0 && reply.len == QUESTION);
    query(TYPE_A, CLASS_CHAOS, edns);
    assert(count(1) == 0 && reply.len == QUESTION);
  }
  printf("dnserver: ok\n");
  return 0;
}
