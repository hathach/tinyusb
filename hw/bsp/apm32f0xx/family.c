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
 * This file is part of the TinyUSB stack.
 */

/* metadata:
   manufacturer: Geehy
*/

#include "apm32f0xx.h"
#include "apm32f0xx_rcm.h"
#include "apm32f0xx_gpio.h"
#include "apm32f0xx_misc.h"
#include "bsp/board_api.h"
#include "board.h"

void USBD_IRQHandler(void);
#if CFG_TUSB_OS == OPT_OS_NONE
void SysTick_Handler(void);
void SVC_Handler(void);
void PendSV_Handler(void);
#endif
void HardFault_Handler(void);
void _init(void);

//--------------------------------------------------------------------+
// Forward USB interrupt events to TinyUSB IRQ Handler
//--------------------------------------------------------------------+
void USBD_IRQHandler(void) {
  tud_int_handler(0);
}

//--------------------------------------------------------------------+
// Board Init
//--------------------------------------------------------------------+
void board_init(void) {
  // Configure HSE and PLL for a 48 MHz system clock
  SystemClockConfig();

  // Route the 48 MHz PLL clock to USB
  RCM_ConfigUSBCLK(RCM_USBCLK_PLLCLK);

  // Enable USB peripheral clock
  RCM_EnableAPB1PeriphClock(RCM_APB1_PERIPH_USB);

#if CFG_TUSB_OS == OPT_OS_NONE
  // 1ms tick timer
  SysTick_Config(SystemCoreClock / 1000);
#elif CFG_TUSB_OS == OPT_OS_FREERTOS
  // Explicitly disable systick to prevent its ISR from running before scheduler start
  SysTick->CTRL &= ~1U;
#endif

  // LED
  LED_GPIO_CLK_EN();
  GPIO_Config_T gpio_config;
  GPIO_ConfigStructInit(&gpio_config);
  gpio_config.pin = LED_PIN;
  gpio_config.mode = GPIO_MODE_OUT;
  gpio_config.outtype = GPIO_OUT_TYPE_PP;
  gpio_config.speed = GPIO_SPEED_50MHz;
  GPIO_Config(LED_PORT, &gpio_config);

  board_led_write(false);
}

//--------------------------------------------------------------------+
// Board porting API
//--------------------------------------------------------------------+
void board_led_write(bool state) {
  if (state ^ (!LED_STATE_ON)) {
    GPIO_SetBit(LED_PORT, LED_PIN);
  } else {
    GPIO_ClearBit(LED_PORT, LED_PIN);
  }
}

uint32_t board_button_read(void) {
  return 0;
}

size_t board_get_unique_id(uint8_t id[], size_t max_len) {
  volatile uint32_t *apm32_uuid = ((volatile uint32_t *) 0x1FFFF7AC);
  uint32_t uid[3] = { apm32_uuid[0], apm32_uuid[1], apm32_uuid[2] };
  size_t const len = TU_MIN(max_len, sizeof(uid));
  memcpy(id, uid, len); // byte copy: id[] need not be 4-byte aligned
  return len;
}

int board_uart_read(uint8_t *buf, int len) {
  (void) buf;
  (void) len;
  return 0;
}

int board_uart_write(void const *buf, int len) {
  (void) buf;
  (void) len;
  return -1; // no UART: tells sys_write() to stop retrying
}

#if CFG_TUSB_OS == OPT_OS_NONE
volatile uint32_t system_ticks = 0;

void SysTick_Handler(void) {
  system_ticks++;
}

uint32_t tusb_time_millis_api(void) {
  return system_ticks;
}

void SVC_Handler(void) {
}

void PendSV_Handler(void) {
}
#endif

void HardFault_Handler(void) {
  __asm("BKPT #0\n");
}

void _init(void) {
}
