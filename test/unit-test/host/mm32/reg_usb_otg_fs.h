// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: the fixture keeps the register block in RAM.
#ifndef REG_USB_OTG_FS_H_
#define REG_USB_OTG_FS_H_
#include <stdint.h>

typedef struct {
  volatile uint32_t INT_STAT, INT_ENB, ERR_STAT, STAT, CTL, ADDR, BDT_PAGE_01, BDT_PAGE_02, BDT_PAGE_03;
  volatile uint32_t EP_CTL[16];
} USB_OTG_FS_TypeDef;

extern USB_OTG_FS_TypeDef test_usb_regs;
#define USB_OTG_FS (&test_usb_regs)

#define USB_ISTAT_USBRST_MASK  0x01u
#define USB_ISTAT_ERROR_MASK   0x02u
#define USB_ISTAT_SOFTOK_MASK  0x04u
#define USB_ISTAT_TOKDNE_MASK  0x08u
#define USB_ISTAT_SLEEP_MASK   0x10u
#define USB_ISTAT_RESUME_MASK  0x20u
#define USB_ISTAT_STALL_MASK   0x80u

#define USB_INTEN_USBRSTEN_MASK 0x01u
#define USB_INTEN_ERROREN_MASK  0x02u
#define USB_INTEN_TOKDNEEN_MASK 0x08u
#define USB_INTEN_SLEEPEN_MASK  0x10u
#define USB_INTEN_RESUMEEN_MASK 0x20u
#define USB_INTEN_STALLEN_MASK  0x80u

#define USB_STAT_ODD_MASK   0x04u
#define USB_STAT_TX_MASK    0x08u
#define USB_STAT_ENDP_MASK  0xF0u
#define USB_STAT_ENDP_SHIFT 4u

#define USB_CTL_USBENSOFEN_MASK         0x01u
#define USB_CTL_ODDRST_MASK             0x02u
#define USB_CTL_RESUME_MASK             0x04u
#define USB_CTL_TXSUSPENDTOKENBUSY_MASK 0x20u

#define USB_ENDPT_EPHSHK_MASK   0x01u
#define USB_ENDPT_EPSTALL_MASK  0x02u
#define USB_ENDPT_EPTXEN_MASK   0x04u
#define USB_ENDPT_EPRXEN_MASK   0x08u
#define USB_ENDPT_EPCTLDIS_MASK 0x10u
#endif
