/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

#include <stdbool.h>
#include <stdint.h>

// Kept in a separate translation unit to override usbh.c's weak functions, which test_usbh_remove_tree.c includes.
void remove_tree_umount_observer(uint8_t daddr);
void remove_tree_hcd_deinit_observer(void);

void tuh_umount_cb(uint8_t daddr) {
  remove_tree_umount_observer(daddr);
}

bool hcd_deinit(uint8_t rhport) {
  (void) rhport;
  remove_tree_hcd_deinit_observer();
  return true;
}
