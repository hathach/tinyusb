/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

// Fuzz harness for the DHCP and DNS servers in lib/networking. It hands host-sent UDP payloads to the receive callbacks
// the servers register, over lwIP's own pbuf code; the UDP API is stubbed below.
//
// The input is a sequence of datagrams, so a DHCP DISCOVER can be followed by its REQUEST:
//   byte 0     bit 0: 0 = DHCP server, 1 = DNS server
//   byte 1-2   payload length, little endian, cut to what is left of the input
//   byte 3-    payload

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "dhserver.h"
#include "dnserver.h"
#include "lwip/netif.h"

#define DHCP_PORT 67
#define DNS_PORT  53

//--------------------------------------------------------------------+
// lwIP UDP stubs
//--------------------------------------------------------------------+
static struct netif   netif_fuzz;
static struct udp_pcb *pcbs[2]; // [0] DHCP, [1] DNS

static struct udp_pcb **pcb_slot(uint16_t port) {
  return &pcbs[port == DNS_PORT];
}

void udp_init(void) {
}

struct udp_pcb *udp_new(void) {
  return (struct udp_pcb *) calloc(1, sizeof(struct udp_pcb));
}

err_t udp_bind(struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port) {
  (void) ipaddr;
  pcb->local_port  = port;
  *pcb_slot(port) = pcb;
  return ERR_OK;
}

void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg) {
  pcb->recv     = recv;
  pcb->recv_arg = recv_arg;
}

void udp_remove(struct udp_pcb *pcb) {
  *pcb_slot(pcb->local_port) = NULL;
  free(pcb);
}

err_t udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst_ip, u16_t dst_port) {
  (void) pcb;
  (void) dst_ip;
  (void) dst_port;

  // both servers fill the reply as one block
  if (p->len != p->tot_len) {
    abort();
  }
  return ERR_OK;
}

struct netif *netif_get_by_index(u8_t idx) {
  (void) idx;
  return &netif_fuzz;
}

//--------------------------------------------------------------------+
// Servers
//--------------------------------------------------------------------+
static dhcp_entry_t entries[3];

static const dhcp_config_t dhcp_config = {
  .router    = {PP_HTONL(LWIP_MAKEU32(192, 168, 7, 1))},
  .port      = DHCP_PORT,
  .dns       = {PP_HTONL(LWIP_MAKEU32(192, 168, 7, 1))},
  .domain    = "usb",
  .num_entry = LWIP_ARRAYSIZE(entries),
  .entries   = entries,
};

static bool dns_query(const char *name, ip4_addr_t *addr) {
  IP4_ADDR(addr, 192, 168, 7, 1);
  return strlen(name) > 0;
}

int LLVMFuzzerInitialize(int *argc, char ***argv);
int LLVMFuzzerInitialize(int *argc, char ***argv) {
  (void) argc;
  (void) argv;
  IP4_ADDR(&netif_fuzz.ip_addr, 192, 168, 7, 1);
  IP4_ADDR(&netif_fuzz.netmask, 255, 255, 255, 0);

  for (uint8_t i = 0; i < LWIP_ARRAYSIZE(entries); i++) {
    IP4_ADDR(&entries[i].addr, 192, 168, 7, 2 + i);
    entries[i].lease = 24 * 60 * 60;
  }

  if (dhserv_init(&dhcp_config) != ERR_OK || dnserv_init(IP_ADDR_ANY, DNS_PORT, dns_query) != ERR_OK) {
    abort();
  }
  return 0;
}

static void deliver(struct udp_pcb *pcb, const uint8_t *data, uint16_t len) {
  // a heap block of exactly the datagram's size, so a read past it is caught
  uint8_t     *payload = (uint8_t *) malloc(len);
  struct pbuf *p       = pbuf_alloc(PBUF_RAW, len, PBUF_REF);
  if (payload == NULL || p == NULL) {
    abort();
  }
  memcpy(payload, data, len);
  p->payload = payload;

  ip_addr_t src;
  IP4_ADDR(&src, 192, 168, 7, 2);
  pcb->recv(pcb->recv_arg, pcb, p, &src, 1024); // frees p
  free(payload);
}

//--------------------------------------------------------------------+
// Fuzz entry
//--------------------------------------------------------------------+
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  // an input replays alone: no leases, and no earlier datagram in dhserver.c's dhcp_data
  for (uint8_t i = 0; i < LWIP_ARRAYSIZE(entries); i++) {
    memset(entries[i].mac, 0, sizeof(entries[i].mac));
  }
  static const uint8_t zeros[1024];
  deliver(pcbs[0], zeros, sizeof(zeros));

  while (size >= 3) {
    struct udp_pcb *pcb = pcbs[data[0] & 1];
    uint16_t        len = (uint16_t) (data[1] | (data[2] << 8));
    data += 3;
    size -= 3;
    if (len > size) {
      len = (uint16_t) size;
    }
    deliver(pcb, data, len);
    data += len;
    size -= len;
  }
  return 0;
}
