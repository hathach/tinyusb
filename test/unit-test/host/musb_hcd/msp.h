// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: hcd_musb.c's registers in RAM, bit values from the MSP432E4 SDK header.
#ifndef MSP_H_
#define MSP_H_
#include <stdint.h>

typedef struct {
  volatile uint8_t  POWER, IS, IE, EPIDX, DEVCTL, TXFIFOSZ, RXFIFOSZ;
  volatile uint8_t  CSRL0, CSRH0, COUNT0, TYPE0;
  volatile uint16_t TXIS, RXIS, TXIE, RXIE, FRAME, TXFIFOADD, RXFIFOADD;
  // the driver indexes endpoints 1..7 from these
  volatile uint32_t FIFO0_WORD, FIFO1_7_WORD[7];
  volatile uint8_t  TXFUNCADDR0, RESERVED0, TXHUBADDR0, TXHUBPORT0, RESERVED1[4], EP1_7_ADDR[7 * 8];
  volatile uint16_t TXMAXP1, EP1_7_CSR[7 * 8 - 1];
} USB0_Type;

extern USB0_Type test_usb0;
extern uint32_t SystemCoreClock;

#define USB0      (&test_usb0)
#define USB0_BASE ((uintptr_t) &test_usb0)

typedef enum {
  USB0_IRQn = 42
} IRQn_Type;

static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_DisableIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_ClearPendingIRQ(IRQn_Type irq) { (void) irq; }
static inline uint32_t NVIC_GetEnableIRQ(IRQn_Type irq) { (void) irq; return 0; }
static inline void __NOP(void) {}
#define __CLZ __builtin_clz

#define USB_CSRH0_FLUSH        0x1u
#define USB_CSRL0_ERROR        0x10u
#define USB_CSRL0_NAKTO        0x80u
#define USB_CSRL0_REQPKT       0x20u
#define USB_CSRL0_RXRDY        0x1u
#define USB_CSRL0_SETUP        0x8u
#define USB_CSRL0_STALLED      0x4u
#define USB_CSRL0_STATUS       0x40u
#define USB_CSRL0_TXRDY        0x2u
#define USB_DEVCTL_FSDEV       0x40u
#define USB_DEVCTL_HOST        0x4u
#define USB_DEVCTL_LSDEV       0x20u
#define USB_DEVCTL_SESSION     0x1u
#define USB_IE_BABBLE          0x4u
#define USB_IE_CONN            0x10u
#define USB_IE_DISCON          0x20u
#define USB_IE_RESUME          0x2u
#define USB_IS_BABBLE          0x4u
#define USB_IS_CONN            0x10u
#define USB_IS_DISCON          0x20u
#define USB_IS_RESUME          0x2u
#define USB_POWER_HSENAB       0x20u
#define USB_POWER_HSMODE       0x10u
#define USB_POWER_RESET        0x8u
#define USB_RXCSRL1_CLRDT      0x80u
#define USB_RXCSRL1_ERROR      0x4u
#define USB_RXCSRL1_FLUSH      0x10u
#define USB_RXCSRL1_REQPKT     0x20u
#define USB_RXCSRL1_RXRDY      0x1u
#define USB_RXCSRL1_STALLED    0x40u
#define USB_RXFIFOSZ_DPB       0x10u
#define USB_RXFIFOSZ_SIZE_M    0xFu
#define USB_TXCSRL1_CLRDT      0x40u
#define USB_TXCSRL1_ERROR      0x4u
#define USB_TXCSRL1_FLUSH      0x8u
#define USB_TXCSRL1_STALLED    0x20u
#define USB_TXCSRL1_TXRDY      0x1u
#define USB_TXFIFOSZ_DPB       0x10u
#define USB_TXFIFOSZ_SIZE_M    0xFu
#define USB_TXIE_EP0           0x1u
#define USB_TXTYPE1_PROTO_BULK 0x20u
#define USB_TXTYPE1_PROTO_INT  0x30u
#define USB_TXTYPE1_PROTO_ISOC 0x10u
#define USB_TXTYPE1_SPEED_FULL 0x80u
#define USB_TXTYPE1_SPEED_HIGH 0x40u
#define USB_TXTYPE1_SPEED_LOW  0xC0u
#define USB_TYPE0_SPEED_FULL   0x80u
#define USB_TYPE0_SPEED_HIGH   0x40u
#define USB_TYPE0_SPEED_LOW    0xC0u
#endif
