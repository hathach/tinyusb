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

/* Host example will get device descriptors of attached devices and print it out via uart/rtt (logger) as follows:
 *    Device 1: ID 046d:c52f SN 11223344
      Device Descriptor:
        bLength             18
        bDescriptorType     1
        bcdUSB              0200
        bDeviceClass        0
        bDeviceSubClass     0
        bDeviceProtocol     0
        bMaxPacketSize0     8
        idVendor            0x046d
        idProduct           0xc52f
        bcdDevice           2200
        iManufacturer       1     Logitech
        iProduct            2     USB Receiver
        iSerialNumber       0
        bNumConfigurations  1
 *
 */

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "bsp/board_api.h"
#include "tusb.h"

// English
#define LANGUAGE_ID 0x0409

//--------------------------------------------------------------------+
// MACRO CONSTANT TYPEDEF PROTYPES
//--------------------------------------------------------------------+
enum {
  BLINK_NOT_MOUNTED = 250,
  BLINK_MOUNTED = 1000,
  BLINK_SUSPENDED = 2500,
};
static uint32_t blink_interval_ms = BLINK_NOT_MOUNTED;

// Declare for buffer for usb transfer, may need to be in USB/DMA section and
// multiple of dcache line size if dcache is enabled (for some ports).
CFG_TUH_MEM_SECTION struct {
  TUH_EPBUF_DEF(serial, 64*sizeof(uint16_t));
  TUH_EPBUF_DEF(buf, 128*sizeof(uint16_t));
} desc;

static tusb_desc_device_t descriptor_device[CFG_TUH_DEVICE_MAX + 1];

void led_blinking_task(void* param);
void print_devinfo_task(void* param);
static void print_utf16(uint16_t* temp_buf, size_t buf_len);

// One flag per possible device address — set by tuh_mount_cb (host task) and
// cleared by print_devinfo_task (separate task / main loop) once the device's
// descriptor info has been printed.
static volatile bool need_devinfo[CFG_TUH_DEVICE_MAX + 1];

#if CFG_TUSB_OS == OPT_OS_FREERTOS
void init_freertos_task(void);
#endif

//--------------------------------------------------------------------
// Main
//--------------------------------------------------------------------
static void init_tinyusb(void) {
  // init host stack on configured roothub port
  tusb_rhport_init_t host_init = {
    .role = TUSB_ROLE_HOST,
    .speed = TUSB_SPEED_AUTO
  };
  tusb_init(BOARD_TUH_RHPORT, &host_init);

  board_init_after_tusb();
}

int main(void) {
  board_init();
  printf("TinyUSB Device Info Example\r\n");

#if CFG_TUSB_OS == OPT_OS_FREERTOS
  init_freertos_task();
#else
  board_delay(100); // wait for uart to be ready
  init_tinyusb();
  while (1) {
    tuh_task();     // tinyusb host task
    print_devinfo_task(NULL);
    led_blinking_task(NULL);
  }
#endif
}

/*------------- TinyUSB Callbacks -------------*/

// Invoked when device is mounted (configured). Runs in the host task — keep
// it minimal. The actual descriptor fetching/printing happens in
// print_devinfo_task() below, which runs in a different context (main loop
// on OS_NONE / dedicated task on RTOS) where the sync helpers are safe.
void tuh_mount_cb(uint8_t daddr) {
  blink_interval_ms = BLINK_MOUNTED;
  // Copy here: the stack clears the device record on unplug, which the print task could otherwise read
  if (daddr < TU_ARRAY_SIZE(need_devinfo) && tuh_descriptor_get_device_local(daddr, &descriptor_device[daddr])) {
    need_devinfo[daddr] = true;
  }
}

// Invoked when device is unmounted (bus reset/unplugged)
void tuh_umount_cb(uint8_t daddr) {
  blink_interval_ms = BLINK_NOT_MOUNTED;
  if (daddr < TU_ARRAY_SIZE(need_devinfo)) {
    need_devinfo[daddr] = false;
  }
  printf("Device removed, address = %d\r\n", daddr);
}

//--------------------------------------------------------------------+
// Print device info task — serialises descriptor fetching across all
// mounted devices using the sync helpers. Sync calls are safe here because
// this task runs outside the host-task callback context (main loop on
// OS_NONE / dedicated FreeRTOS task on RTOS).
//--------------------------------------------------------------------+

static void print_one_device(uint8_t daddr, const tusb_desc_device_t *desc_device) {
  printf("Device %u: ID %04x:%04x SN ", daddr, desc_device->idVendor, desc_device->idProduct);

  uint8_t xfer_result = XFER_RESULT_FAILED;
  if (desc_device->iSerialNumber != 0) {
    xfer_result = tuh_descriptor_get_serial_string_sync(daddr, LANGUAGE_ID, desc.serial, sizeof(desc.serial));
  }
  if (XFER_RESULT_SUCCESS != xfer_result) {
    uint16_t* serial = (uint16_t*)(uintptr_t) desc.serial;
    serial[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * 1 + 2));
    serial[1] = '0';
    serial[2] = 0;
  }
  print_utf16((uint16_t*)(uintptr_t) desc.serial, sizeof(desc.serial)/2);
  printf("\r\n");

  printf("Device Descriptor:\r\n");
  printf("  bLength             %u\r\n", desc_device->bLength);
  printf("  bDescriptorType     %u\r\n", desc_device->bDescriptorType);
  printf("  bcdUSB              %04x\r\n", desc_device->bcdUSB);
  printf("  bDeviceClass        %u\r\n", desc_device->bDeviceClass);
  printf("  bDeviceSubClass     %u\r\n", desc_device->bDeviceSubClass);
  printf("  bDeviceProtocol     %u\r\n", desc_device->bDeviceProtocol);
  printf("  bMaxPacketSize0     %u\r\n", desc_device->bMaxPacketSize0);
  printf("  idVendor            0x%04x\r\n", desc_device->idVendor);
  printf("  idProduct           0x%04x\r\n", desc_device->idProduct);
  printf("  bcdDevice           %04x\r\n", desc_device->bcdDevice);

  printf("  iManufacturer       %u     ", desc_device->iManufacturer);
  if (desc_device->iManufacturer != 0) {
    if (XFER_RESULT_SUCCESS == tuh_descriptor_get_manufacturer_string_sync(daddr, LANGUAGE_ID, desc.buf, sizeof(desc.buf))) {
      print_utf16((uint16_t*)(uintptr_t) desc.buf, sizeof(desc.buf)/2);
    }
  }
  printf("\r\n");

  printf("  iProduct            %u     ", desc_device->iProduct);
  if (desc_device->iProduct != 0) {
    if (XFER_RESULT_SUCCESS == tuh_descriptor_get_product_string_sync(daddr, LANGUAGE_ID, desc.buf, sizeof(desc.buf))) {
      print_utf16((uint16_t*)(uintptr_t) desc.buf, sizeof(desc.buf)/2);
    }
  }
  printf("\r\n");

  printf("  iSerialNumber       %u     ", desc_device->iSerialNumber);
  print_utf16((uint16_t*)(uintptr_t) desc.serial, sizeof(desc.serial)/2);
  printf("\r\n");
  printf("  bNumConfigurations  %u\r\n", desc_device->bNumConfigurations);
}

void print_devinfo_task(void* param) {
  (void) param;

#if CFG_TUSB_OS == OPT_OS_FREERTOS
  while (1) {
#endif
    for (uint8_t daddr = 1; daddr < TU_ARRAY_SIZE(need_devinfo); daddr++) {
      if (need_devinfo[daddr]) {
        need_devinfo[daddr] = false;
        tusb_desc_device_t const desc_device = descriptor_device[daddr];
        print_one_device(daddr, &desc_device);
      }
    }
#if CFG_TUSB_OS == OPT_OS_FREERTOS
    vTaskDelay(pdMS_TO_TICKS(10));
  }
#endif
}

//--------------------------------------------------------------------+
// String Descriptor Helper
//--------------------------------------------------------------------+

// Stop before a character that would not fit in utf8_len with the terminator, return bytes written.
static size_t _convert_utf16le_to_utf8(const uint16_t* utf16, size_t utf16_len, uint8_t* utf8, size_t utf8_len) {
  size_t nbytes = 0;

  for (size_t i = 0; i < utf16_len; i++) {
    uint16_t chr = utf16[i];
    size_t const chr_len = (chr < 0x80) ? 1u : ((chr < 0x800) ? 2u : 3u);
    if (nbytes + chr_len >= utf8_len) {
      break;
    }
    nbytes += chr_len;

    if (chr < 0x80) {
      *utf8++ = chr & 0xffu;
    } else if (chr < 0x800) {
      *utf8++ = (uint8_t) (0xC0 | (chr >> 6 & 0x1F));
      *utf8++ = (uint8_t) (0x80 | (chr >> 0 & 0x3F));
    } else {
      // TODO: Verify surrogate.
      *utf8++ = (uint8_t) (0xE0 | (chr >> 12 & 0x0F));
      *utf8++ = (uint8_t) (0x80 | (chr >> 6 & 0x3F));
      *utf8++ = (uint8_t) (0x80 | (chr >> 0 & 0x3F));
    }
    // TODO: Handle UTF-16 code points that take two entries.
  }

  return nbytes;
}

static void print_utf16(uint16_t* temp_buf, size_t buf_len) {
  // bLength comes from the device: below 2 it holds no character, and it may claim more than temp_buf holds
  size_t const desc_len = (size_t) (temp_buf[0] & 0xffu);
  size_t utf16_len = (desc_len >= 2) ? (desc_len - 2) / sizeof(uint16_t) : 0;
  if (utf16_len > buf_len - 1) {
    utf16_len = buf_len - 1;
  }

  // Convert through a separate chunk buffer: UTF-8 written back into temp_buf would overwrite UTF-16 not read yet
  enum { CHUNK_CHARS = 8 };
  uint8_t utf8[3 * CHUNK_CHARS + 1];
  for (size_t i = 0; i < utf16_len; i += CHUNK_CHARS) {
    size_t const nchars = TU_MIN(utf16_len - i, (size_t) CHUNK_CHARS); //-V658 i < utf16_len
    size_t const utf8_len = _convert_utf16le_to_utf8(temp_buf + 1 + i, nchars, utf8, sizeof(utf8));
    utf8[utf8_len] = '\0';
    printf("%s", (char*) utf8);
  }
}

//--------------------------------------------------------------------+
// Blinking Task
//--------------------------------------------------------------------+
void led_blinking_task(void* param) {
  (void) param;
  static uint32_t start_ms = 0;
  static bool led_state = false;

  while (1) { //-V776 an RTOS task never returns
#if CFG_TUSB_OS == OPT_OS_FREERTOS
    vTaskDelay(blink_interval_ms / portTICK_PERIOD_MS);
#else
    if (tusb_time_millis_api() - start_ms < blink_interval_ms) {
      return; // not enough time
    }
#endif

    start_ms += blink_interval_ms;
    board_led_write(led_state);
    led_state = 1 - led_state; // toggle
  }
}

//--------------------------------------------------------------------+
// FreeRTOS
//--------------------------------------------------------------------+
#if CFG_TUSB_OS == OPT_OS_FREERTOS

#define BLINKY_STACK_SIZE   configMINIMAL_STACK_SIZE

#ifdef ESP_PLATFORM
  #define USB_STACK_SIZE     4096
#else
  // Increase stack size when debug log or SYSVIEW instrumentation is enabled
  #define USB_STACK_SIZE    (3*configMINIMAL_STACK_SIZE/2) * (BOARD_STACK_INSTRUMENTED ? 2 : 1)
#endif


// static task
#if configSUPPORT_STATIC_ALLOCATION
StackType_t blinky_stack[BLINKY_STACK_SIZE];
StaticTask_t blinky_taskdef;

StackType_t  usb_stack[USB_STACK_SIZE];
StaticTask_t usb_taskdef;

StackType_t  devinfo_stack[USB_STACK_SIZE];
StaticTask_t devinfo_taskdef;
#endif

#ifdef ESP_PLATFORM
void app_main(void) {
  main();
}
#endif

void usb_host_task(void *param) {
  (void) param;
  board_delay(100); // wait for uart to be ready
  init_tinyusb();
  while (1) {
    tuh_task();
  }
}

void init_freertos_task(void) {
#if configSUPPORT_STATIC_ALLOCATION
  xTaskCreateStatic(led_blinking_task, "blinky", BLINKY_STACK_SIZE, NULL, 1, blinky_stack, &blinky_taskdef);
  xTaskCreateStatic(usb_host_task, "usbh", USB_STACK_SIZE, NULL, configMAX_PRIORITIES-1, usb_stack, &usb_taskdef);
  xTaskCreateStatic(print_devinfo_task, "devinfo", USB_STACK_SIZE, NULL, configMAX_PRIORITIES-2, devinfo_stack, &devinfo_taskdef);
#else
  xTaskCreate(led_blinking_task, "blinky", BLINKY_STACK_SIZE, NULL, 1, NULL);
  xTaskCreate(usb_host_task, "usbh", USB_STACK_SIZE, NULL, configMAX_PRIORITIES - 1, NULL);
  xTaskCreate(print_devinfo_task, "devinfo", USB_STACK_SIZE, NULL, configMAX_PRIORITIES - 2, NULL);
#endif

  // only start scheduler for non-espressif mcu
#ifndef ESP_PLATFORM
  vTaskStartScheduler();
#endif
}

#endif
