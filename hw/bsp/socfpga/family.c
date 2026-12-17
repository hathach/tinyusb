/*
 * SPDX-FileCopyrightText: Copyright (C) 2026 Altera Corporation
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

/* metadata:
   manufacturer: Altera
*/

#include <stdio.h>

#include "bsp/board_api.h"
#include "tusb.h"
#include "socfpga_smmu.h"
#include "socfpga_console.h"
#include "socfpga_uart.h"
#include "socfpga_interrupt.h"

#include "FreeRTOSConfig.h"

//--------------------------------------------------------------------+
// setbuf() wrapper (linked with -Wl,--wrap=setbuf, see family.cmake)
//
// newlib's printf on an unbuffered (__SNBF) stream uses __sbprintf(), which
// passes an uninitialised on-stack FILE lock to __retarget_lock_init_recursive.
// The FreeRTOS wrapper keeps any non-NULL value, so the later lock acquire
// dereferences stack garbage and crashes. Instead of making stdout
// unbuffered, give it a 1-byte fully-buffered buffer: every byte is still
// flushed immediately, but printf takes the normal locked path.
//--------------------------------------------------------------------+
void __real_setbuf(FILE *fp, char *buf);
void __wrap_setbuf(FILE *fp, char *buf);

void __wrap_setbuf(FILE *fp, char *buf) {
  static char stdout_buf[1];

  if (fp == stdout && buf == NULL) {
    (void) setvbuf(fp, stdout_buf, _IOFBF, sizeof(stdout_buf));
    return;
  }

  __real_setbuf(fp, buf);
}

//--------------------------------------------------------------------+
// FPGA bitstream loading, same as samples/usb3/main.c. Configures the FPGA
// fabric from core.rbf on the SD card; essential in HPS first boot flow.
// Must be called from a task, before the USB3 ports are initialised.
//--------------------------------------------------------------------+
#if SOCFPGA_HCD_DWC3
#include "FreeRTOS.h"
#include "osal_log.h"
#include "socfpga_mmc.h"
#include "socfpga_fpga_manager.h"

#define RBF_FILENAME "/core.rbf"

void board_load_bitstream(void) {
  uint32_t file_size;
  uint8_t *rbf_ptr;

  PRINT("Reading the rbf file from sdmmc");
  rbf_ptr = mmc_read_file(SOURCE_SDMMC, RBF_FILENAME, &file_size);
  if (rbf_ptr == NULL) {
    ERROR("Unable to read bitstream from memory");
    return;
  }

  PRINT("Starting fpga configuration");
  if (load_fpga_bitstream(rbf_ptr, file_size) != 0) {
    ERROR("Failed to load bitstream");
    vPortFree(rbf_ptr);
    return;
  }

  vPortFree(rbf_ptr);

  PRINT("Loaded bitstream file successfully");
}
#else
void board_load_bitstream(void) {}
#endif

void board_init(void) {
  interrupt_init_gic();

  const int32_t smmu_ret = smmu_enable();

  // the console comes up even if the SMMU failed, so that the failure can be reported
  TU_ASSERT(console_init(configCONSOLE_UART_ID, "115200-8N1") == 0, );
  TU_ASSERT(smmu_ret == 0, );
}

void board_init_after_tusb(void) {}

void board_led_write(bool state) {
  (void) state;
}

//--------------------------------------------------------------------+
// Console input, non-blocking as board_api.h expects: board_getchar() returns -1 when no
// byte is available. console_read() blocks until a byte arrives, so instead keep a 1-byte
// asynchronous read pending on the console UART and collect it when its callback fires.
// The console itself never sets a UART callback (it writes synchronously/polled).
//--------------------------------------------------------------------+
extern uart_handle_t hconsole_uart; // opened by console_init()

static volatile bool _uart_rx_done;
static bool          _uart_rx_pending;
static bool          _uart_cb_set;
static uint8_t       _uart_rx_char;

static void board_uart_rx_cb(uart_op_status_t status, void *param) {
  (void) param;
  if (status == UART_RD_DONE) {
    _uart_rx_done = true;
  }
}

int board_getchar(void) {
  if (!_uart_cb_set) {
    // fails with -EBUSY while a console write is in progress: try again on the next call
    if (uart_set_callback(hconsole_uart, board_uart_rx_cb, NULL) != 0) {
      return -1;
    }
    _uart_cb_set = true;
  }

  if (!_uart_rx_done && !_uart_rx_pending && uart_read_async(hconsole_uart, &_uart_rx_char, 1) == 0) {
    _uart_rx_pending = true;
  }

  // a read can complete as soon as it is armed (a byte already received): return it now
  if (_uart_rx_done) {
    _uart_rx_done    = false;
    _uart_rx_pending = false;
    return _uart_rx_char;
  }

  return -1;
}

int board_uart_read(uint8_t *buf, int len) {
  int count = 0;
  while (count < len) {
    const int ch = board_getchar();
    if (ch < 0) {
      break;
    }
    buf[count++] = (uint8_t) ch;
  }
  return count;
}

void vApplicationMallocFailedHook(void) {
  taskDISABLE_INTERRUPTS();
  for (;;) {}
}

void vApplicationIdleHook(void) {}

void vApplicationTickHook(void) {}
