// SPDX-License-Identifier: MIT
// What lib/networking's servers use of lwIP's UDP API, IPv4 only; lwip_fake.c implements it.
#ifndef LWIP_FAKE_UDP_H_
#define LWIP_FAKE_UDP_H_

#include <stdbool.h>
#include <stdint.h>

#ifndef BYTE_ORDER
  #define LITTLE_ENDIAN __ORDER_LITTLE_ENDIAN__
  #define BYTE_ORDER    __BYTE_ORDER__
#endif

typedef uint8_t  u8_t;
typedef uint16_t u16_t;
typedef uint32_t u32_t;
typedef int8_t   err_t;
enum { ERR_OK = 0, ERR_MEM = -1 };

#undef htons
#undef ntohs
#undef htonl
#if BYTE_ORDER == LITTLE_ENDIAN
  #define htons(x) __builtin_bswap16((uint16_t) (x))
  #define htonl(x) __builtin_bswap32((uint32_t) (x))
#else
  #define htons(x) ((uint16_t) (x))
  #define htonl(x) ((uint32_t) (x))
#endif
#define ntohs(x) htons(x)

typedef struct {
  u32_t addr;
} ip4_addr_t;
typedef ip4_addr_t ip_addr_t;

#define IP_ADDR_ANY                    ((const ip_addr_t *) 0)
#define ip4_addr_get_u32(ip)           ((ip)->addr)
#define ip_addr_set_ip4_u32(ip, value) ((ip)->addr = (value))
#define ip4_addr_isany_val(ip)         ((ip).addr == 0)
#define ip4_addr_isany(ip)             ((ip) == IP_ADDR_ANY || ip4_addr_isany_val(*(ip)))

struct netif {
  ip4_addr_t ip_addr;
  ip4_addr_t netmask;
};
#define netif_ip4_addr(netif)    (&(netif)->ip_addr)
#define netif_ip4_netmask(netif) (&(netif)->netmask)

struct pbuf {
  void *payload;
  u16_t len;
  u8_t  if_idx;
};
typedef enum { PBUF_TRANSPORT } pbuf_layer;
typedef enum { PBUF_POOL } pbuf_type;

struct udp_pcb;
typedef void (*udp_recv_fn)(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
struct udp_pcb {
  udp_recv_fn recv;
};

void            udp_init(void);
struct udp_pcb *udp_new(void);
err_t           udp_bind(struct udp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port);
void            udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *recv_arg);
void            udp_remove(struct udp_pcb *pcb);
err_t           udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst_ip, u16_t dst_port);
struct pbuf    *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type);
u8_t            pbuf_free(struct pbuf *p);
struct netif   *netif_get_by_index(u8_t idx);

#endif
