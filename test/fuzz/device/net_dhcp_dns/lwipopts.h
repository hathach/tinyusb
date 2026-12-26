/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Ha Thach (tinyusb.org)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef LWIPOPTS_H_
#define LWIPOPTS_H_

#define NO_SYS                1
#define SYS_LIGHTWEIGHT_PROT  0
#define MEM_ALIGNMENT         4
#define LWIP_NETCONN          0
#define LWIP_SOCKET           0
#define LWIP_TCP              0

// one malloc per pbuf, so AddressSanitizer sees an overrun, a use after free and a leak
#define MEM_LIBC_MALLOC       1
#define MEMP_MEM_MALLOC       1

#endif
