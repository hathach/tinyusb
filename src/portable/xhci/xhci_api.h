/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef TUSB_XHCI_API_H_
#define TUSB_XHCI_API_H_

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

//--------------------------------------------------------------------+
// API Implemented by XHCI
//--------------------------------------------------------------------+

// Initialize xHCI driver
bool xhci_init(void);

#ifdef __cplusplus
}
#endif

#endif
