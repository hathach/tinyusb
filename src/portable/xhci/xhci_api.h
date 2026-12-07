/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Sourav Raj K K (sourav.raj@neurealm.com)
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#ifndef TUSB_XHCI_API_H_
#define TUSB_XHCI_API_H_

#ifdef __cplusplus
extern "C" {
#endif

  //--------------------------------------------------------------------+
  // API Implemented by XHCI
  //--------------------------------------------------------------------+

  // Initialize EHCI driver
  bool xhci_init(void);

#ifdef __cplusplus
}
#endif

#endif
