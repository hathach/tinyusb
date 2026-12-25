// SPDX-License-Identifier: MIT
#ifndef LWIP_FAKE_H_
#define LWIP_FAKE_H_

#include "lwip/udp.h"

#define IP(a, b, c, d) htonl(((uint32_t) (a) << 24) | ((b) << 16) | ((c) << 8) | (d))

// The last reply the server sent to deliver()'s datagram; len 0 when it sent none.
typedef struct {
  uint8_t  data[1024];
  uint16_t len;
  uint32_t dst;
} reply_t;
extern reply_t reply;

// What udp_sendto() returns; anything but ERR_OK sends nothing.
extern err_t send_result;

// Hands `len` bytes to the server under test as one datagram.
void deliver(const void *data, uint16_t len);

#endif
