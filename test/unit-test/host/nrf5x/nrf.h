// SPDX-License-Identifier: MIT
// Stand-in for the vendor headers: dcd_nrf5x.c's registers in RAM, events in the order of their INTEN bits, bit values
// from the nRF5340 MDK header. A fixture's test_hw_step() plays the hardware before every register access.
#ifndef NRF_H_
#define NRF_H_
#include <stdbool.h>
#include <stdint.h>

typedef struct {
  volatile uint32_t PTR, MAXCNT, AMOUNT;
} test_usbd_ep_t;

typedef struct {
  volatile uint32_t TASKS_STARTEPIN[8], TASKS_STARTISOIN, TASKS_STARTEPOUT[8], TASKS_STARTISOOUT;
  volatile uint32_t TASKS_EP0RCVOUT, TASKS_EP0STATUS, TASKS_EP0STALL, TASKS_DPDMDRIVE;
  volatile uint32_t EVENTS_USBRESET, EVENTS_STARTED, EVENTS_ENDEPIN[8], EVENTS_EP0DATADONE, EVENTS_ENDISOIN;
  volatile uint32_t EVENTS_ENDEPOUT[8], EVENTS_ENDISOOUT, EVENTS_SOF, EVENTS_USBEVENT, EVENTS_EP0SETUP, EVENTS_EPDATA;
  volatile uint32_t INTEN, INTENSET, INTENCLR, EVENTCAUSE, EPDATASTATUS, USBADDR;
  volatile uint32_t BMREQUESTTYPE, BREQUEST, WVALUEL, WVALUEH, WINDEXL, WINDEXH, WLENGTHL, WLENGTHH;
  struct {
    volatile uint32_t EPOUT[8], ISOOUT;
  } SIZE;
  volatile uint32_t ENABLE, USBPULLUP, DPDMVALUE, DTOGGLE, EPINEN, EPOUTEN, EPSTALL, ISOSPLIT, FRAMECNTR, LOWPOWER;
  // the driver reaches ISO as endpoint 8 too
  union {
    test_usbd_ep_t EPIN[9];
    struct {
      test_usbd_ep_t EPIN0_7[8], ISOIN;
    };
  };
  union {
    test_usbd_ep_t EPOUT[9];
    struct {
      test_usbd_ep_t EPOUT0_7[8], ISOOUT;
    };
  };
  uint32_t RESERVED[0x900 / 4]; // the test registers at 0x800
} NRF_USBD_Type;

typedef struct {
  volatile uint32_t ICSR;
} SCB_Type;

extern NRF_USBD_Type test_usbd;
extern SCB_Type test_scb;
extern uint32_t SystemCoreClock;
void test_hw_step(void);

static inline NRF_USBD_Type *test_usbd_access(void) {
  test_hw_step();
  return &test_usbd;
}

#define NRF_USBD                (test_usbd_access())
#define SCB                     (&test_scb)
#define SCB_ICSR_VECTACTIVE_Msk 0x1FFu

typedef enum {
  USBD_IRQn = 54
} IRQn_Type;

static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_DisableIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_ClearPendingIRQ(IRQn_Type irq) { (void) irq; }
static inline void NVIC_SetPendingIRQ(IRQn_Type irq) { (void) irq; }
static inline void __ISB(void) {}
static inline void __DSB(void) {}

// Only ever used as __CLZ(__RBIT(x)), the lowest set bit
static inline uint32_t __RBIT(uint32_t x) { return x; }
#define __CLZ __builtin_ctz

#define USBD_DPDMVALUE_STATE_Resume      0x1u
#define USBD_DTOGGLE_VALUE_Data0         0x1u
#define USBD_DTOGGLE_VALUE_Pos           0x8u
#define USBD_EPINEN_ISOIN_Msk            0x100u
#define USBD_EPOUTEN_ISOOUT_Msk          0x100u
#define USBD_EPSTALL_STALL_Pos           0x8u
#define USBD_EPSTALL_STALL_Stall         0x1u
#define USBD_EPSTALL_STALL_UnStall       0x0u
#define USBD_EVENTCAUSE_ISOOUTCRC_Msk    0x1u
#define USBD_EVENTCAUSE_READY_Msk        0x800u
#define USBD_EVENTCAUSE_RESUME_Msk       0x200u
#define USBD_EVENTCAUSE_SUSPEND_Msk      0x100u
#define USBD_EVENTCAUSE_USBWUALLOWED_Msk 0x400u
#define USBD_INTENCLR_SOF_Msk            0x200000u
#define USBD_INTENSET_SOF_Msk            0x200000u
#define USBD_INTEN_ENDEPIN0_Pos          0x2u
#define USBD_INTEN_ENDEPOUT0_Pos         0xCu
#define USBD_INTEN_ENDISOIN_Msk          0x800u
#define USBD_INTEN_ENDISOOUT_Msk         0x100000u
#define USBD_INTEN_ENDISOOUT_Pos         0x14u
#define USBD_INTEN_EP0DATADONE_Msk       0x400u
#define USBD_INTEN_EP0SETUP_Msk          0x800000u
#define USBD_INTEN_EPDATA_Msk            0x1000000u
#define USBD_INTEN_EPDATA_Pos            0x18u
#define USBD_INTEN_SOF_Msk               0x200000u
#define USBD_INTEN_USBEVENT_Msk          0x400000u
#define USBD_INTEN_USBRESET_Msk          0x1u
#define USBD_ISOSPLIT_SPLIT_HalfIN       0x80u
#define USBD_ISOSPLIT_SPLIT_OneDir       0x0u
#define USBD_SIZE_ISOOUT_ZERO_Msk        0x10000u
#endif
