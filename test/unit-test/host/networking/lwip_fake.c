// SPDX-License-Identifier: MIT
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "lwip_fake.h"

reply_t reply;
err_t   send_result = ERR_OK;

static struct udp_pcb server;
static struct netif   netif_usb = {{IP(192, 168, 7, 1)}, {IP(255, 255, 255, 0)}};
static int            pbufs;

void udp_init(void) {
}

struct udp_pcb *udp_new(void) {
  return &server;
}

err_t udp_bind(struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port) {
  (void) pcb;
  (void) ipaddr;
  (void) port;
  return ERR_OK;
}

void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg) {
  (void) recv_arg;
  pcb->recv = recv;
}

void udp_remove(struct udp_pcb *pcb) {
  pcb->recv = NULL;
}

err_t udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst_ip, u16_t dst_port) {
  (void) pcb;
  (void) dst_port;
  if (send_result != ERR_OK) {
    return send_result;
  }
  assert(reply.len == 0 && p->len <= sizeof(reply.data));
  memcpy(reply.data, p->payload, p->len);
  reply.len = p->len;
  reply.dst = dst_ip->addr;
  return ERR_OK;
}

struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type) {
  (void) layer;
  (void) type;
  struct pbuf *p = calloc(1, sizeof(*p));
  assert(p != NULL);
  p->payload = malloc(length);
  p->len     = length;
  assert(p->payload != NULL);
  pbufs++;
  return p;
}

u8_t pbuf_free(struct pbuf *p) {
  free(p->payload);
  free(p);
  pbufs--;
  return 1;
}

struct netif *netif_get_by_index(u8_t idx) {
  (void) idx;
  return &netif_usb;
}

void deliver(const void *data, uint16_t len) {
  static const ip_addr_t host = {IP(192, 168, 7, 2)};
  struct pbuf           *p    = pbuf_alloc(PBUF_TRANSPORT, len, PBUF_POOL);
  memcpy(p->payload, data, len);
  reply.len = 0;
  server.recv(NULL, &server, p, &host, 1024);
  assert(pbufs == 0);
}
