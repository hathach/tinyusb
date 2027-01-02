// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: the UCPD registers are in RAM. The driver initializes an uint32_t table with the DMA
// channel addresses, which no address of a C object may do: the linker puts test_dma at the real one.
#ifndef STM32G4XX_H_
#define STM32G4XX_H_
#include <stdint.h>

typedef struct {
  volatile uint32_t CFG1, CFG2, RESERVED0, CR, IMR, SR, ICR, TX_ORDSET, TX_PAYSZ, TXDR, RX_ORDSET, RX_PAYSZ, RXDR;
} UCPD_TypeDef;

typedef struct {
  volatile uint32_t CCR, CNDTR, CPAR, CMAR;
} DMA_Channel_TypeDef;

typedef struct {
  volatile uint32_t CCR;
} DMAMUX_Channel_TypeDef;

typedef struct {
  volatile uint32_t CR3;
} PWR_TypeDef;

extern UCPD_TypeDef           test_ucpd;
extern uint32_t               test_dma[12];
extern DMAMUX_Channel_TypeDef test_dmamux[2];
extern PWR_TypeDef            test_pwr;

#define UCPD1              (&test_ucpd)
#define DMA1_BASE          0x40020000u
#define DMA1               test_dma
#define DMA1_Channel1_BASE (DMA1_BASE + 0x08u)
#define DMA1_Channel2_BASE (DMA1_BASE + 0x1Cu)
#define DMA1_Channel1      ((DMA_Channel_TypeDef *) DMA1_Channel1_BASE)
#define DMA1_Channel2      ((DMA_Channel_TypeDef *) DMA1_Channel2_BASE)
#define DMAMUX1_Channel0   test_dmamux
#define PWR                (&test_pwr)

#define DMA_CCR_EN            0x1u
#define DMA_CCR_DIR           0x10u
#define DMA_CCR_MINC          0x80u
#define DMA_CCR_PL_1          0x2000u
#define DMAMUX_CxCR_DMAREQ_ID 0x7Fu
#define PWR_CR3_UCPD_DBDIS    0x4000u

#define UCPD_CFG1_HBITCLKDIV_Pos  0u
#define UCPD_CFG1_IFRGAP_Pos      6u
#define UCPD_CFG1_TRANSWIN_Pos    11u
#define UCPD_CFG1_PSC_UCPDCLK_Pos 17u
#define UCPD_CFG1_RXORDSETEN_Pos  20u
#define UCPD_CFG1_TXDMAEN         0x20000000u
#define UCPD_CFG1_RXDMAEN         0x40000000u
#define UCPD_CFG1_UCPDEN          0x80000000u

#define UCPD_CR_TXSEND      0x4u
#define UCPD_CR_PHYRXEN     0x20u
#define UCPD_CR_PHYCCSEL    0x40u
#define UCPD_CR_ANAMODE_Pos 9u
#define UCPD_CR_CCENABLE    0xC00u
#define UCPD_CR_CCENABLE_0  0x400u
#define UCPD_CR_CCENABLE_1  0x800u

#define UCPD_SR_TXMSGDISC            0x2u
#define UCPD_SR_TXMSGSENT            0x4u
#define UCPD_SR_TXMSGABT             0x8u
#define UCPD_SR_TXUND                0x40u
#define UCPD_SR_RXORDDET             0x200u
#define UCPD_SR_RXHRSTDET            0x400u
#define UCPD_SR_RXOVR                0x800u
#define UCPD_SR_RXMSGEND             0x1000u
#define UCPD_SR_RXERR                0x2000u
#define UCPD_SR_TYPECEVT1            0x4000u
#define UCPD_SR_TYPECEVT2            0x8000u
#define UCPD_SR_TYPEC_VSTATE_CC1_Pos 16u
#define UCPD_SR_TYPEC_VSTATE_CC2_Pos 18u

#define UCPD_IMR_TXMSGDISCIE UCPD_SR_TXMSGDISC
#define UCPD_IMR_TXMSGSENTIE UCPD_SR_TXMSGSENT
#define UCPD_IMR_TXMSGABTIE  UCPD_SR_TXMSGABT
#define UCPD_IMR_HRSTDISCIE  0x10u
#define UCPD_IMR_HRSTSENTIE  0x20u
#define UCPD_IMR_TXUNDIE     UCPD_SR_TXUND
#define UCPD_IMR_RXORDDETIE  UCPD_SR_RXORDDET
#define UCPD_IMR_RXHRSTDETIE UCPD_SR_RXHRSTDET
#define UCPD_IMR_RXOVRIE     UCPD_SR_RXOVR
#define UCPD_IMR_RXMSGENDIE  UCPD_SR_RXMSGEND
#define UCPD_IMR_TYPECEVT1IE UCPD_SR_TYPECEVT1
#define UCPD_IMR_TYPECEVT2IE UCPD_SR_TYPECEVT2
#define UCPD_IMR_FRSEVTIE    0x100000u

#define UCPD_ICR_TXMSGSENTCF UCPD_SR_TXMSGSENT
#define UCPD_ICR_RXORDDETCF  UCPD_SR_RXORDDET
#define UCPD_ICR_RXHRSTDETCF UCPD_SR_RXHRSTDET
#define UCPD_ICR_RXOVRCF     UCPD_SR_RXOVR
#define UCPD_ICR_RXMSGENDCF  UCPD_SR_RXMSGEND
#define UCPD_ICR_TYPECEVT1CF UCPD_SR_TYPECEVT1
#define UCPD_ICR_TYPECEVT2CF UCPD_SR_TYPECEVT2

#define UCPD_RX_ORDSET_RXORDSET 0x7u

typedef enum {
  UCPD1_IRQn = 63
} IRQn_Type;

static inline void NVIC_EnableIRQ(IRQn_Type irq) { (void) irq; }

extern void (*test_before_mask)(void); // interrupt that arrives just before the next mask
static inline void NVIC_DisableIRQ(IRQn_Type irq) {
  (void) irq;
  void (*isr)(void) = test_before_mask;
  test_before_mask  = 0;
  if (isr) {
    isr();
  }
}
#endif
