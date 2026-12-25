/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include "tusb.h"

// Kept in a separate translation unit to override usbh.c's weak tuh_enum_failed_cb(), which the usbh suites include.
uint8_t enum_failed_count;
uint8_t enum_failed_rhport;
uint8_t enum_failed_hub_addr;
uint8_t enum_failed_hub_port;
uint8_t enum_failed_reason;
bool    enum_failed_busy; // an enumeration was still in progress when the callback ran

void enum_failed_reset(void) {
  enum_failed_count    = 0;
  enum_failed_rhport   = 0xff;
  enum_failed_hub_addr = 0xff;
  enum_failed_hub_port = 0xff;
  enum_failed_reason   = 0;
  enum_failed_busy     = true;
}

void tuh_enum_failed_cb(uint8_t rhport, uint8_t hub_addr, uint8_t hub_port, uint8_t reason) {
  enum_failed_count++;
  enum_failed_rhport   = rhport;
  enum_failed_hub_addr = hub_addr;
  enum_failed_hub_port = hub_port;
  enum_failed_reason   = reason;
  enum_failed_busy     = tuh_enum_busy(NULL, NULL);
}
