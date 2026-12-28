/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2019 Ha Thach (tinyusb.org)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 */

/* This example demonstrates dynamic switching between device and host modes:
 * - Press button to switch between device and host modes
 * - Device mode: CDC echo (echoes input back to output)
 * - Host mode: Prints connected device information
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "bsp/board_api.h"
#include "tusb.h"

#if CFG_TUSB_OS == OPT_OS_FREERTOS
  #ifdef ESP_PLATFORM
    #define USBD_STACK_SIZE     4096
    #define USBH_STACK_SIZE     4096
  #else
    // Increase stack size when debug log or SYSVIEW instrumentation is enabled
    #define USBD_STACK_SIZE    (3*configMINIMAL_STACK_SIZE/2) * (BOARD_STACK_INSTRUMENTED ? 2 : 1)
    #define USBH_STACK_SIZE    (3*configMINIMAL_STACK_SIZE/2) * (BOARD_STACK_INSTRUMENTED ? 2 : 1)
  #endif

  #define CDC_STACK_SIZE      (configMINIMAL_STACK_SIZE * (BOARD_STACK_INSTRUMENTED ? 2 : 1))
  #define BLINKY_STACK_SIZE   configMINIMAL_STACK_SIZE
  #define BUTTON_STACK_SIZE   (configMINIMAL_STACK_SIZE * (BOARD_STACK_INSTRUMENTED ? 2 : 1))
#endif

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF PROTOTYPES
//--------------------------------------------------------------------+

// English
#define LANGUAGE_ID 0x0409

/* Blink pattern
 * - 250 ms  : not mounted
 * - 1000 ms : mounted
 * - 2500 ms : suspended
 */
enum {
  BLINK_NOT_MOUNTED = 250,
  BLINK_MOUNTED = 1000,
  BLINK_SUSPENDED = 2500,
};

#if CFG_TUSB_OS == OPT_OS_FREERTOS
// static task for FreeRTOS
#if configSUPPORT_STATIC_ALLOCATION
StackType_t blinky_stack[BLINKY_STACK_SIZE];
StaticTask_t blinky_taskdef;

StackType_t usb_stack[USBD_STACK_SIZE > USBH_STACK_SIZE ? USBD_STACK_SIZE : USBH_STACK_SIZE];
StaticTask_t usb_taskdef;

StackType_t cdc_stack[CDC_STACK_SIZE];
StaticTask_t cdc_taskdef;

StackType_t devinfo_stack[USBH_STACK_SIZE];
StaticTask_t devinfo_taskdef;

StackType_t button_stack[BUTTON_STACK_SIZE];
StaticTask_t button_taskdef;
#endif
#endif

static uint32_t blink_interval_ms = BLINK_NOT_MOUNTED;
static tusb_role_t current_role = TUSB_ROLE_DEVICE;

#if CFG_TUSB_OS == OPT_OS_FREERTOS
static void usb_task(void *param);
static void button_task(void *param);
#endif
void led_blinking_task(void *param);
void cdc_task(void *param);
void print_devinfo_task(void *param);

void usb_mode_switch(void);
static void print_one_device(uint8_t daddr);
static void print_utf16(uint16_t* temp_buf, size_t buf_len);

// Device descriptor and serial string, copied out of the transfer buffer
static tusb_desc_device_t desc_device;
static uint16_t desc_serial[64];

// Declare buffer for USB transfer: a control IN buffer holds whole 64-byte packets (TUH_CTRL_BUFSIZE)
typedef union {
  tusb_desc_device_t device;
  uint16_t str[128];
} desc_buf_t;

CFG_TUH_MEM_SECTION struct {
  TUH_EPBUF_TYPE_DEF(desc_buf_t, buf);
} desc;

//--------------------------------------------------------------------+
// Main
//--------------------------------------------------------------------+

int main(void) {
  board_init();

  printf("\r\n======================================\r\n");
  printf("TinyUSB Dynamic Switch Example\r\n");
  printf("Press button to switch between device and host modes\r\n");
  printf("Starting in DEVICE mode...\r\n");
  printf("======================================\r\n\r\n");

#if CFG_TUSB_OS == OPT_OS_FREERTOS
  // Create FreeRTOS tasks
#if configSUPPORT_STATIC_ALLOCATION
  xTaskCreateStatic(led_blinking_task, "blinky", BLINKY_STACK_SIZE, NULL, 1, blinky_stack, &blinky_taskdef);
  xTaskCreateStatic(usb_task, "usb", USBD_STACK_SIZE > USBH_STACK_SIZE ? USBD_STACK_SIZE : USBH_STACK_SIZE,
                    NULL, configMAX_PRIORITIES-1, usb_stack, &usb_taskdef);
  xTaskCreateStatic(cdc_task, "cdc", CDC_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, cdc_stack, &cdc_taskdef);
  xTaskCreateStatic(print_devinfo_task, "devinfo", USBH_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, devinfo_stack, &devinfo_taskdef);
  xTaskCreateStatic(button_task, "button", BUTTON_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, button_stack, &button_taskdef);
#else
  xTaskCreate(led_blinking_task, "blinky", BLINKY_STACK_SIZE, NULL, 1, NULL);
  xTaskCreate(usb_task, "usb", USBD_STACK_SIZE > USBH_STACK_SIZE ? USBD_STACK_SIZE : USBH_STACK_SIZE,
              NULL, configMAX_PRIORITIES - 1, NULL);
  xTaskCreate(cdc_task, "cdc", CDC_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, NULL);
  xTaskCreate(print_devinfo_task, "devinfo", USBH_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, NULL);
  xTaskCreate(button_task, "button", BUTTON_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, NULL);
#endif

#ifndef ESP_PLATFORM
  // only start scheduler for non-espressif mcu
  vTaskStartScheduler();
#endif

#else
  // Initialize in device mode by default
  tusb_rhport_init_t dev_init = {
    .role = TUSB_ROLE_DEVICE,
    .speed = TUSB_SPEED_AUTO
  };
  tusb_init(BOARD_RHPORT, &dev_init);
  current_role = TUSB_ROLE_DEVICE;

  board_init_after_tusb();

  while (1) {
    // Check for button press to switch modes
    static bool pending_switch = false;
    if (board_button_read()) {
      if (!pending_switch) {
        pending_switch = true;
        usb_mode_switch();
      }
    } else {
      pending_switch = false;
    }

    // Process USB tasks based on current mode
    if (current_role == TUSB_ROLE_DEVICE) {
      tud_task();
      cdc_task(NULL);
    } else {
      tuh_task();
      print_devinfo_task(NULL);
    }

    led_blinking_task(NULL);
  }
#endif
}

#ifdef ESP_PLATFORM
void app_main(void) {
  main();
}
#endif

#if CFG_TUSB_OS == OPT_OS_FREERTOS
// USB Task for FreeRTOS
// This top level thread processes all usb events and mode switching
static void usb_task(void *param) {
  (void) param;

  // init device stack on configured roothub port
  // This should be called after scheduler/kernel is started.
  // Otherwise it could cause kernel issue since USB IRQ handler does use RTOS queue API.
  tusb_rhport_init_t dev_init = {
    .role = TUSB_ROLE_DEVICE,
    .speed = TUSB_SPEED_AUTO
  };
  if (tusb_init(BOARD_RHPORT, &dev_init)) {
    current_role = TUSB_ROLE_DEVICE;
  } else {
    printf("Failed to start DEVICE mode\r\n");
    current_role = TUSB_ROLE_INVALID;
  }

  board_init_after_tusb();

  // RTOS forever loop: block until there are events. True means button_task() asked to stop: switch
  // here, since deinit must run in the task that runs tud_task()/tuh_task()
  while (1) {
    if (current_role == TUSB_ROLE_INVALID) {
      // tusb_init() failed: tud_task()/tuh_task() would return true at once, so idle instead of switching
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    const bool stopped = (current_role == TUSB_ROLE_DEVICE) ? tud_task() : tuh_task();
    if (stopped) {
      usb_mode_switch();
    }
  }
}

// Button Task for FreeRTOS: wakes the usb task to switch modes on a button press
static void button_task(void *param) {
  (void) param;
  bool pending_switch = false;

  while (1) {
    if (board_button_read()) {
      if (!pending_switch) {
        pending_switch = true;
        // ignored during a switch (role INVALID), or if the stack is already deinitialized
        if (current_role == TUSB_ROLE_DEVICE) {
          (void) tud_task_stop();
        } else if (current_role == TUSB_ROLE_HOST) {
          (void) tuh_task_stop();
        }
      }
    } else {
      pending_switch = false;
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}
#endif

//--------------------------------------------------------------------+
// Mode Switching
//--------------------------------------------------------------------+

void usb_mode_switch(void) {
  printf("\r\n--- Switching USB mode ---\r\n");

  // Snapshot then clear current_role BEFORE tusb_deinit() so concurrent
  // tasks (cdc_task / print_devinfo_task on RTOS) see the role-change
  // boundary and exit cleanly instead of calling host/device APIs against
  // a deinitialised stack.
  const tusb_role_t prev_role = current_role;
  current_role = TUSB_ROLE_INVALID;

  if (prev_role == TUSB_ROLE_DEVICE) {
    printf("Stopping DEVICE mode...\r\n");
  } else {
    printf("Stopping HOST mode...\r\n");
  }
  tusb_deinit(BOARD_RHPORT);

#if CFG_TUSB_OS == OPT_OS_FREERTOS
  vTaskDelay(pdMS_TO_TICKS(100)); // Small delay for clean transition
#else
  tusb_time_delay_ms_api(100);
#endif

  // Switch to the other mode
  if (prev_role == TUSB_ROLE_DEVICE) {
    printf("Starting HOST mode...\r\n");
    tusb_rhport_init_t host_init = {
      .role = TUSB_ROLE_HOST,
      .speed = TUSB_SPEED_AUTO
    };
    if (!tusb_init(BOARD_RHPORT, &host_init)) {
      printf("Failed to start HOST mode\r\n");
      return; // current_role stays INVALID
    }
    current_role = TUSB_ROLE_HOST;
  } else {
    printf("Starting DEVICE mode...\r\n");
    tusb_rhport_init_t dev_init = {
      .role = TUSB_ROLE_DEVICE,
      .speed = TUSB_SPEED_AUTO
    };
    if (!tusb_init(BOARD_RHPORT, &dev_init)) {
      printf("Failed to start DEVICE mode\r\n");
      return; // current_role stays INVALID
    }
    current_role = TUSB_ROLE_DEVICE;
  }

  blink_interval_ms = BLINK_NOT_MOUNTED;
  printf("Mode switch complete!\r\n\r\n");
}

//--------------------------------------------------------------------+
// Device Mode: CDC Task
//--------------------------------------------------------------------+

void cdc_task(void *param) {
  (void) param;
#if CFG_TUSB_OS == OPT_OS_FREERTOS
  while (1) {
#endif
    // Only touch device-CDC APIs while we're in device mode. After
    // usb_mode_switch() sets current_role to INVALID and tusb_deinit() runs,
    // calling tud_cdc_write_flush() here would hit a deinit'd device stack.
    if (current_role == TUSB_ROLE_DEVICE) {
      if (tud_cdc_available()) {
        uint8_t buf[64];
        const uint32_t count = tud_cdc_read(buf, sizeof(buf));
        if (count) {
          tud_cdc_write(buf, count);
        }
      }
      tud_cdc_write_flush();
    }
#if CFG_TUSB_OS == OPT_OS_FREERTOS
    vTaskDelay(pdMS_TO_TICKS(10));
  }
#endif
}

//--------------------------------------------------------------------+
// Device Callbacks
//--------------------------------------------------------------------+

// Invoked when device is mounted
void tud_mount_cb(void) {
  printf("[DEVICE] Mounted\r\n");
  blink_interval_ms = BLINK_MOUNTED;
}

// Invoked when device is unmounted
void tud_umount_cb(void) {
  printf("[DEVICE] Unmounted\r\n");
  blink_interval_ms = BLINK_NOT_MOUNTED;
}

// Invoked when usb bus is suspended
void tud_suspend_cb(bool remote_wakeup_en) {
  (void) remote_wakeup_en;
  printf("[DEVICE] Suspended\r\n");
  blink_interval_ms = BLINK_SUSPENDED;
}

// Invoked when usb bus is resumed
void tud_resume_cb(void) {
  printf("[DEVICE] Resumed\r\n");
  blink_interval_ms = tud_mounted() ? BLINK_MOUNTED : BLINK_NOT_MOUNTED;
}

//--------------------------------------------------------------------+
// Host Callbacks
//--------------------------------------------------------------------+

// One flag per possible device address — set by tuh_mount_cb (host task) and
// cleared by print_devinfo_task once the device's descriptors are printed.
static volatile bool need_devinfo[CFG_TUH_DEVICE_MAX + 1];

// Invoked when device is mounted (configured). Runs in the host task — keep
// minimal; descriptor fetching happens in print_devinfo_task (different
// context so sync helpers are safe).
void tuh_mount_cb(uint8_t daddr) {
  printf("[HOST] Device attached, address = %d\r\n", daddr);
  blink_interval_ms = BLINK_MOUNTED;
  if (daddr < TU_ARRAY_SIZE(need_devinfo)) {
    need_devinfo[daddr] = true;
  }
}

// Invoked when device is unmounted (unplugged)
void tuh_umount_cb(uint8_t daddr) {
  printf("[HOST] Device removed, address = %d\r\n", daddr);
  blink_interval_ms = BLINK_NOT_MOUNTED;
  if (daddr < TU_ARRAY_SIZE(need_devinfo)) {
    need_devinfo[daddr] = false;
  }
}

//--------------------------------------------------------------------+
// Host Device Info — serialises descriptor fetching across all mounted
// devices using sync helpers. Safe to call from main loop (OS_NONE) or a
// dedicated task (FreeRTOS) — but NOT from a host-stack callback.
//--------------------------------------------------------------------+

void print_devinfo_task(void *param) {
  (void) param;
#if CFG_TUSB_OS == OPT_OS_FREERTOS
  while (1) {
#endif
    if (current_role == TUSB_ROLE_HOST) {
      for (uint8_t daddr = 1; daddr < TU_ARRAY_SIZE(need_devinfo); daddr++) {
        if (need_devinfo[daddr]) {
          need_devinfo[daddr] = false;
          print_one_device(daddr);
        }
      }
    }
#if CFG_TUSB_OS == OPT_OS_FREERTOS
    vTaskDelay(pdMS_TO_TICKS(10));
  }
#endif
}

static void print_one_device(uint8_t daddr) {
  // Get Device Descriptor
  uint8_t xfer_result = tuh_descriptor_get_device_sync(daddr, &desc.buf.device, 18);
  if (XFER_RESULT_SUCCESS != xfer_result) {
    printf("Failed to get device descriptor\r\n");
    return;
  }
  desc_device = desc.buf.device;

  printf("Device %u: ID %04x:%04x SN ", daddr, desc_device.idVendor, desc_device.idProduct);

  xfer_result = XFER_RESULT_FAILED;
  if (desc_device.iSerialNumber != 0) {
    xfer_result = tuh_descriptor_get_serial_string_sync(daddr, LANGUAGE_ID, desc.buf.str, sizeof(desc_serial));
  }
  if (XFER_RESULT_SUCCESS == xfer_result) {
    memcpy(desc_serial, desc.buf.str, sizeof(desc_serial)); //-V1086 the shared buffer is larger than the serial string
  } else {
    desc_serial[0] = (uint16_t) ((TUSB_DESC_STRING << 8) | (2 * 3 + 2));
    desc_serial[1] = 'n';
    desc_serial[2] = '/';
    desc_serial[3] = 'a';
    desc_serial[4] = 0;
  }
  print_utf16(desc_serial, TU_ARRAY_SIZE(desc_serial));
  printf("\r\n");

  printf("Device Descriptor:\r\n");
  printf("  bLength             %u\r\n", desc_device.bLength);
  printf("  bDescriptorType     %u\r\n", desc_device.bDescriptorType);
  printf("  bcdUSB              %04x\r\n", desc_device.bcdUSB);
  printf("  bDeviceClass        %u\r\n", desc_device.bDeviceClass);
  printf("  bDeviceSubClass     %u\r\n", desc_device.bDeviceSubClass);
  printf("  bDeviceProtocol     %u\r\n", desc_device.bDeviceProtocol);
  printf("  bMaxPacketSize0     %u\r\n", desc_device.bMaxPacketSize0);
  printf("  idVendor            0x%04x\r\n", desc_device.idVendor);
  printf("  idProduct           0x%04x\r\n", desc_device.idProduct);
  printf("  bcdDevice           %04x\r\n", desc_device.bcdDevice);

  // Get Manufacturer string
  if (desc_device.iManufacturer) {
    if (XFER_RESULT_SUCCESS == tuh_descriptor_get_manufacturer_string_sync(daddr, LANGUAGE_ID, desc.buf.str, sizeof(desc.buf.str))) {
      printf("  iManufacturer       %u     ", desc_device.iManufacturer);
      print_utf16(desc.buf.str, TU_ARRAY_SIZE(desc.buf.str));
      printf("\r\n");
    }
  }

  // Get Product string
  if (desc_device.iProduct) {
    if (XFER_RESULT_SUCCESS == tuh_descriptor_get_product_string_sync(daddr, LANGUAGE_ID, desc.buf.str, sizeof(desc.buf.str))) {
      printf("  iProduct            %u     ", desc_device.iProduct);
      print_utf16(desc.buf.str, TU_ARRAY_SIZE(desc.buf.str));
      printf("\r\n");
    }
  }

  // Get Serial string
  if (desc_device.iSerialNumber) {
    printf("  iSerialNumber       %u     ", desc_device.iSerialNumber);
    print_utf16(desc_serial, TU_ARRAY_SIZE(desc_serial));
    printf("\r\n");
  } else {
    printf("  iSerialNumber       0\r\n");
  }

  printf("  bNumConfigurations  %u\r\n", desc_device.bNumConfigurations);
  printf("\r\n");
}

static void print_utf16(uint16_t* temp_buf, size_t buf_len) {
  if (temp_buf[0] == 0 || (temp_buf[0] >> 8) != TUSB_DESC_STRING) {
    printf("(invalid)");
    return;
  }

  size_t chr_count = (temp_buf[0] & 0xff) / 2 - 1;
  if (chr_count > buf_len - 1) {
    chr_count = buf_len - 1;
  }

  for (size_t i = 0; i < chr_count; i++) {
    uint16_t ch = temp_buf[1 + i];
    if (ch <= 0x7F) {
      putchar((char) ch);
    } else {
      // TODO support UTF16 to UTF8 conversion
      putchar('?');
    }
  }
}

//--------------------------------------------------------------------+
// Blinking Task
//--------------------------------------------------------------------+

void led_blinking_task(void *param) {
  (void) param;
  static uint32_t start_ms = 0;
  static bool led_state = false;
#if CFG_TUSB_OS == OPT_OS_FREERTOS
  while (1) { //-V776 an RTOS task never returns
    vTaskDelay(pdMS_TO_TICKS(blink_interval_ms));
    start_ms += blink_interval_ms;
    board_led_write(led_state);
    led_state = 1 - led_state;
  }
#else
  if (tusb_time_millis_api() - start_ms < blink_interval_ms) {
    return; // not enough time
  }
  start_ms += blink_interval_ms;
  board_led_write(led_state);
  led_state = 1 - led_state;
#endif
}
