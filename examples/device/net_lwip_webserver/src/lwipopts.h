/*
 * Copyright (c) 2001-2003 Swedish Institute of Computer Science.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
 * SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
 * OF SUCH DAMAGE.
 *
 * This file is part of the lwIP TCP/IP stack.
 *
 * Author: Simon Goldschmidt
 *
 */
#ifndef LWIPOPTS_H__
#define LWIPOPTS_H__

// Pulls in tusb_option.h → tusb_config.h, which defines LWIP_HIGH_THROUGHPUT
// based on the target MCU's SRAM tier.
#include "tusb_option.h"

#ifndef LWIP_HIGH_THROUGHPUT
  #define LWIP_HIGH_THROUGHPUT          0
#endif

/* Prevent having to link sys_arch.c (we don't test the API layers in unit tests) */
#define NO_SYS                          1
#define MEM_ALIGNMENT                   4
#define LWIP_RAW                        0
#define LWIP_NETCONN                    0
#define LWIP_SOCKET                     0
#define LWIP_DHCP                       0
#define LWIP_ICMP                       1
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define ETH_PAD_SIZE                    0
#define LWIP_IP_ACCEPT_UDP_PORT(p)      ((p) == PP_NTOHS(67))

// The only link is USB, whose CRC already protects every packet, so received frames are not re-verified: that
// checksum costs about a quarter of the CPU at HS throughput. Outgoing checksums are still generated for the host.
// DISCLAIMER: the USB CRC covers only the USB hop. Data corrupted before it (a frame the host routes or bridges from
// another network) or in memory is then accepted. Set these back to 1 (lwIP default) in any design that forwards
// traffic, adds another network interface or needs end-to-end integrity.
#define CHECKSUM_CHECK_IP               0
#define CHECKSUM_CHECK_UDP              0
#define CHECKSUM_CHECK_TCP              0
#define CHECKSUM_CHECK_ICMP             0

#define TCP_MSS                         (1500 /*mtu*/ - 20 /*iphdr*/ - 20 /*tcphhr*/)
#define TCP_SND_BUF                     (4 * TCP_MSS)
// CH569 lwIP in RAMX (arch/cc.h): SS reuses the USB2-fallback bounce RAM for a larger window; iperf is window-bound
#if CFG_TUSB_MCU == OPT_MCU_CH569
  #if CFG_TUD_WCH_USBIP_USB30
    #define PBUF_POOL_SIZE                9
    #define TCP_WND                       (9 * TCP_MSS)
    // USB already CRC32-protects every payload: skip software checksum VERIFICATION of
    // inbound frames (generation for outbound stays on). The 120 MHz core is the RX
    // bottleneck and this recovers the per-byte checksum cost
    #define CHECKSUM_CHECK_IP             0
    #define CHECKSUM_CHECK_UDP            0
    #define CHECKSUM_CHECK_TCP            0
  #elif CFG_TUD_WCH_USBIP_USBHS
    #define PBUF_POOL_SIZE                6
    #define TCP_WND                       (6 * TCP_MSS)
  #endif
#endif

#if LWIP_HIGH_THROUGHPUT
  #ifndef TCP_WND
    #define TCP_WND                     (8 * TCP_MSS)
  #endif
  #ifndef PBUF_POOL_SIZE
    #define PBUF_POOL_SIZE              8
  #endif
  // Must grow in step with TCP_SND_BUF (default MEMP_NUM_TCP_SEG=16 caps TCP_SND_BUF at 4*MSS).
  #define MEMP_NUM_TCP_SEG              16
  // TCP TX segments are allocated from the heap: the 1600 default cannot hold one full MSS segment
  // next to lwiperf's state, so iperf as client sends its header and then stalls.
  #define MEM_SIZE                      (TCP_SND_BUF + 2 * TCP_MSS)
  // 32-bit word checksum, the default 16-bit one costs about a quarter of the CPU at HS throughput
  #define LWIP_CHKSUM_ALGORITHM         3
  // NCM hands received frames to lwIP in place (PBUF_REF custom pbufs) instead of copying them
  #define LWIP_SUPPORT_CUSTOM_PBUF      1
#else
  #ifndef TCP_WND
    #define TCP_WND                     (4 * TCP_MSS)
  #endif
  #ifndef PBUF_POOL_SIZE
    #define PBUF_POOL_SIZE              4
  #endif
#endif

#define ETHARP_SUPPORT_STATIC_ENTRIES   1

#define LWIP_HTTPD_CGI                  0
#define LWIP_HTTPD_SSI                  0
#define LWIP_HTTPD_SSI_INCLUDE_TAG      0

#define LWIP_SINGLE_NETIF               1
#define LWIP_NETIF_LINK_CALLBACK        1

#define HTTPD_USE_CUSTOM_FSDATA         0

#define LWIP_MULTICAST_PING             1
#define LWIP_BROADCAST_PING             1
#define LWIP_IPV6_MLD                   0
#define LWIP_IPV6_SEND_ROUTER_SOLICIT   0

#endif /* __LWIPOPTS_H__ */
