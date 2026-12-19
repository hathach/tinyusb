/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// The CH569 driver test calls the endpoint handlers directly.
#pragma once

#define PFIC_EnableIRQ(irq)       ((void) 0)
#define PFIC_DisableIRQ(irq)      ((void) 0)
#define PFIC_ClearPendingIRQ(irq) ((void) 0)
