#include "bsp/board_api.h"
#include "tusb.h"
#include "socfpga_smmu.h"
#include "socfpga_console.h"
#include "socfpga_interrupt.h"

#include "FreeRTOSConfig.h"

#include <stdio.h>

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

  (void) smmu_enable();

  (void) console_init(configCONSOLE_UART_ID, "115200-8N1");
}

// The example initializes BOARD_TUH_RHPORT (USB3 SS port when DWC3 is used, it owns the xHCI controller init);
// initialize the other host ports here
void board_init_after_tusb(void) {
  const tusb_rhport_init_t host_init = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO};
  (void) host_init;
#if SOCFPGA_HCD_DWC3
  if (!tusb_init(SOCFPGA_USB3_HS_PORT, &host_init)) {
    printf("Failed to init USB3 HS port\r\n");
  }
#endif
#if SOCFPGA_HCD_DWC2 && SOCFPGA_HCD_DWC3
  if (!tusb_init(0, &host_init)) {
    printf("Failed to init USB2 OTG port\r\n");
  }
#endif
}

void board_led_write(bool state) {
  (void) state;
}

// Blocks until a byte is received. console_read() returns 0 on success, not a byte count.
int board_uart_read(uint8_t *buf, int len) {
  (void) len;
  return (console_read(buf, 1) == 0) ? 1 : 0;
}

int board_getchar(void) {
  uint8_t ch;
  return board_uart_read(&ch, 1) == 1 ? ch : -1;
}

void vApplicationMallocFailedHook(void) {
  taskDISABLE_INTERRUPTS();
  for (;;) {}
}

void vApplicationIdleHook(void) {}

void vApplicationTickHook(void) {}
