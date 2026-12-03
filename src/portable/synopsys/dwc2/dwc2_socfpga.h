/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2021, Ha Thach (tinyusb.org)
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

#ifndef DWC2_SOCFPGA_H_
#define DWC2_SOCFPGA_H_

#ifdef __cplusplus
extern "C" {
#endif

#if CFG_TUSB_MCU == OPT_MCU_SOCFPGA
  #include "socfpga_rst_mngr.h"
  #include "socfpga_interrupt.h"
  #include "socfpga_cache.h"
  #include "socfpga_gpio.h"
  #include "osal_log.h"
  //toggle gpio for usb2 reset
  #define USB_GPIO_TOGGLE 1
  #define USBOTG_BASE_ADDR (0x10B00000U)
#else
  #error "Unsupported MCUs"
#endif

// OTG HS always has higher number of endpoints than FS
#ifdef USB_OTG_HS_PERIPH_BASE
  #define DWC2_EP_MAX   EP_MAX_HS
#else
  #define DWC2_EP_MAX   EP_MAX_FS
#endif

// On Agilex5 socfpga, we associate:
// - Port0 to USB_OTG
static const dwc2_controller_t _dwc2_controller[] = {
    { .reg_base = USBOTG_BASE_ADDR, .irqnum = USB0IRQ, .ep_count = 15, .otg_dfifo_depth = 2048 },
};

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+

static void dwc2_int_handler_wrap() {
  hcd_int_handler(0, true);
}

TU_ATTR_ALWAYS_INLINE static inline void dwc2_int_set(uint8_t rhport, tusb_role_t role, bool enabled) {
  (void) role;
  (void) rhport;
  (void) enabled;
  int intr_ret;

  intr_ret = interrupt_register_isr(USB0IRQ, dwc2_int_handler_wrap, NULL);
  if (intr_ret != 0)
  {
      ERROR("Failed to enable interrupt");
      return;
  }

  intr_ret = interrupt_enable(USB0IRQ, GIC_INTERRUPT_PRIORITY_USB2);
  if (intr_ret != 0)
  {
      ERROR("Failed to enable interrupt");
      return;
  }

  INFO("Interrupt handler registered successfully");

}

#define dwc2_dcd_int_enable(_rhport)  dwc2_int_set(_rhport, TUSB_ROLE_DEVICE, true)
#define dwc2_dcd_int_disable(_rhport) dwc2_int_set(_rhport, TUSB_ROLE_DEVICE, false)


TU_ATTR_ALWAYS_INLINE static inline void dwc2_remote_wakeup_delay(void) {
  // try to delay for 1 ms
  osal_task_delay(1);
}

// MCU specific PHY init, called BEFORE core reset
// - dwc2 3.30a (H5) use USB_HS_PHYC
// - dwc2 4.11a (U5) use femtoPHY
static inline void dwc2_phy_init(dwc2_regs_t* dwc2, uint8_t hs_phy_type) {
  if (hs_phy_type == GHWCFG2_HSPHY_NOT_SUPPORTED) {
    // Enable on-chip FS PHY
    dwc2->stm32_gccfg |= STM32_GCCFG_PWRDWN;

    // https://community.st.com/t5/stm32cubemx-mcus/why-stm32h743-usb-fs-doesn-t-work-if-freertos-tickless-idle/m-p/349480#M18867
    // H7 running on full-speed phy need to disable ULPI clock in sleep mode.
    // Otherwise, USB won't work when mcu executing WFI/WFE instruction i.e tick-less RTOS.
    // Note: there may be other family that is affected by this, but only H7 and F7 is tested so far
    #if defined(USB_OTG_FS_PERIPH_BASE) && defined(RCC_AHB1LPENR_USB2OTGFSULPILPEN)
    if ( USB_OTG_FS_PERIPH_BASE == (uint32_t) dwc2 ) {
      RCC->AHB1LPENR &= ~RCC_AHB1LPENR_USB2OTGFSULPILPEN;
    }
    #endif

    #if defined(USB_OTG_HS_PERIPH_BASE) && defined(RCC_AHB1LPENR_USB1OTGHSULPILPEN)
    if ( USB_OTG_HS_PERIPH_BASE == (uint32_t) dwc2 ) {
      RCC->AHB1LPENR &= ~RCC_AHB1LPENR_USB1OTGHSULPILPEN;
    }
    #endif

    #if defined(USB_OTG_HS_PERIPH_BASE) && defined(RCC_AHB1LPENR_OTGHSULPILPEN)
    if ( USB_OTG_HS_PERIPH_BASE == (uint32_t) dwc2 ) {
      RCC->AHB1LPENR &= ~RCC_AHB1LPENR_OTGHSULPILPEN;
    }
    #endif

  } else {
#if CFG_TUSB_MCU != OPT_MCU_STM32U5
    // Disable FS PHY, TODO on U5A5 (dwc2 4.11a) 16th bit is 'Host CDP behavior enable'
    dwc2->stm32_gccfg &= ~STM32_GCCFG_PWRDWN;
#endif

    // Enable on-chip HS PHY
    if (hs_phy_type == GHWCFG2_HSPHY_UTMI || hs_phy_type == GHWCFG2_HSPHY_UTMI_ULPI) {
      #ifdef USB_HS_PHYC
      // Enable UTMI HS PHY
      dwc2->stm32_gccfg |= STM32_GCCFG_PHYHSEN;

      // Enable LDO
      USB_HS_PHYC->USB_HS_PHYC_LDO |= USB_HS_PHYC_LDO_ENABLE;

      // Wait until LDO ready
      while ( 0 == (USB_HS_PHYC->USB_HS_PHYC_LDO & USB_HS_PHYC_LDO_STATUS) ) {}

      uint32_t phyc_pll = 0;

      // TODO Try to get HSE_VALUE from registers instead of depending CFLAGS
      switch ( HSE_VALUE )
      {
        case 12000000: phyc_pll = USB_HS_PHYC_PLL1_PLLSEL_12MHZ   ; break;
        case 12500000: phyc_pll = USB_HS_PHYC_PLL1_PLLSEL_12_5MHZ ; break;
        case 16000000: phyc_pll = USB_HS_PHYC_PLL1_PLLSEL_16MHZ   ; break;
        case 24000000: phyc_pll = USB_HS_PHYC_PLL1_PLLSEL_24MHZ   ; break;
        case 25000000: phyc_pll = USB_HS_PHYC_PLL1_PLLSEL_25MHZ   ; break;
        case 32000000: phyc_pll = USB_HS_PHYC_PLL1_PLLSEL_Msk     ; break; // Value not defined in header
        default:
          TU_ASSERT(false, );
      }
      USB_HS_PHYC->USB_HS_PHYC_PLL = phyc_pll;

      // Control the tuning interface of the High Speed PHY
      // Use magic value (USB_HS_PHYC_TUNE_VALUE) from ST driver for F7
      USB_HS_PHYC->USB_HS_PHYC_TUNE |= 0x00000F13U;

      // Enable PLL internal PHY
      USB_HS_PHYC->USB_HS_PHYC_PLL |= USB_HS_PHYC_PLL_PLLEN;
      #else

      #endif
    }
  }
}

// MCU specific PHY deinit
static inline void dwc2_phy_deinit(dwc2_regs_t* dwc2, uint8_t hs_phy_type) {
  (void) dwc2;
  (void) hs_phy_type;
}

// MCU specific PHY update, it is called AFTER init() and core reset
static inline void dwc2_phy_update(dwc2_regs_t* dwc2, uint8_t hs_phy_type) {
  // used to set turnaround time for fullspeed, nothing to do in highspeed mode
  (void)dwc2;
  if (hs_phy_type == GHWCFG2_HSPHY_NOT_SUPPORTED) {
    // Turnaround timeout depends on the AHB clock dictated by STM32 Reference Manual
  }
}

#if( USB_GPIO_TOGGLE == 1 )
static inline bool is_pin_gpio(uint8_t pin)
{
  uint32_t val;
  val = RD_REG32(PINMUX_REG(pin));
  val &= PINMUX_MASK;
  return (val == PINMUX_GPIO);
}

/*
 * @brief Configure the pin as gpio in pinmux
 */
static inline void config_pinmux(uint8_t pin)
{
  uint32_t reg_val;
  if (is_pin_gpio(pin) == false)
  {
    /* Change pin functionality to gpio */
    reg_val = RD_REG32(PINMUX_REG(pin));
    reg_val = (reg_val & ~PINMUX_MASK) | PINMUX_GPIO;
    WR_REG32(PINMUX_REG(pin), reg_val);
  }
}

// gpio reset for socfpga usb2 controller
static inline int usb2_gpio_reset()
{
  #define GPIO_USB_RESET GPIO1_PIN4

  gpio_handle_t led;
  int led_config = GPIO_DIR_OUT;
  int ret;

  config_pinmux(GPIO_USB_RESET);
  led = gpio_open(GPIO_USB_RESET);

  ret = gpio_ioctl(led, SET_GPIO_DIR, &led_config);

  if( ret != 0 )
  {
    gpio_close(led);
    return -1;
  }

  gpio_write_sync(led, 1);

  osal_task_delay(10);

  return 0;
}
#endif

// Called by hcd_init()/dcd_init() before core init: reset the USB0 controller and take it out of reset
TU_ATTR_ALWAYS_INLINE static inline void dwc2_clock_init(uint8_t rhport, tusb_role_t role) {
  (void) rhport;
  (void) role;
#if USB_GPIO_TOGGLE == 1
  TU_ASSERT(usb2_gpio_reset() == 0, );
#endif
  TU_ASSERT(rstmgr_assert_reset(RST_USB0) == 0, );
  TU_ASSERT(rstmgr_deassert_reset(RST_USB0) == 0, );
  TU_ASSERT(rstmgr_deassert_reset(RST_USB0ECC) == 0, );
}

//------------- DCache -------------//
#if CFG_TUD_MEM_DCACHE_ENABLE || CFG_TUH_MEM_DCACHE_ENABLE

TU_ATTR_ALWAYS_INLINE static inline uint32_t round_up_to_cache_line_size(uint32_t size) {
  if (size & (CFG_TUSB_MEM_DCACHE_LINE_SIZE_DEFAULT-1)) {
    size = (size & ~(CFG_TUSB_MEM_DCACHE_LINE_SIZE_DEFAULT-1)) + CFG_TUSB_MEM_DCACHE_LINE_SIZE_DEFAULT;
  }
  return size;
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc2_dcache_clean(void const* addr, uint32_t data_size) {
  const uintptr_t addr32 = (uintptr_t) addr;
    data_size = round_up_to_cache_line_size(data_size);
    cache_force_write_back((uint32_t *) addr32, (int32_t) data_size);
  return true;
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc2_dcache_invalidate(void const* addr, uint32_t data_size) {
  const uintptr_t addr32 = (uintptr_t) addr;
    data_size = round_up_to_cache_line_size(data_size);
    cache_force_invalidate((uint32_t *) addr32, (int32_t) data_size);
  return true;
}

TU_ATTR_ALWAYS_INLINE static inline bool dwc2_dcache_clean_invalidate(void const* addr, uint32_t data_size) {
  const uintptr_t addr32 = (uintptr_t) addr;
    data_size = round_up_to_cache_line_size(data_size);
    cache_force_invalidate((uint32_t *) addr32, (int32_t) data_size);
    cache_force_write_back((uint32_t *) addr32, (int32_t) data_size);
  return true;
}
#endif

#ifdef __cplusplus
}
#endif

#endif
