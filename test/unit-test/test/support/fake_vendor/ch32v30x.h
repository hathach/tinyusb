/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// The USBFS block is the CH32V20x one; only its interrupt has another name

#ifndef CH32V30X_H
#define CH32V30X_H

#include "ch32v20x.h"

#undef USBHD_IRQn // wch_usbfs_reg.h maps it
#define OTG_FS_IRQn USBFS_IRQn

#endif
