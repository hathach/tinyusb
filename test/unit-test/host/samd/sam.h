// SPDX-License-Identifier: MIT
// Stand-in for the vendor header: the fixture maps the host registers of the SAMD51 to RAM.
#ifndef SAM_H_
#define SAM_H_
#include <stdint.h>

#define USB_PIPE_NUM 8

#define TEST_REG(type, ...) union { struct { __VA_ARGS__ } bit; type reg; }

typedef struct {
  struct {
    TEST_REG(uint8_t, uint8_t SWRST : 1; uint8_t ENABLE : 1;) CTRLA, SYNCBUSY;
    TEST_REG(uint8_t, uint8_t CQOS : 2; uint8_t DQOS : 2;) QOSCTRL;
    TEST_REG(uint16_t, uint16_t SOFE : 1; uint16_t BUSRESET : 1;) CTRLB;
    TEST_REG(uint8_t, uint8_t : 2; uint8_t SPEED : 2; uint8_t : 2; uint8_t LINESTATE : 2;) STATUS;
    TEST_REG(uint16_t, uint16_t : 3; uint16_t FNUM : 11;) FNUM;
    TEST_REG(uint16_t, uint16_t : 2; uint16_t RST : 1;) INTFLAG;
    TEST_REG(uint16_t, uint16_t TRANSP : 5; uint16_t : 1; uint16_t TRANSN : 5; uint16_t : 1; uint16_t TRIM : 3;) PADCAL;
    struct { uint16_t reg; } INTENCLR, INTENSET;
    struct { uint32_t reg; } DESCADD;
    struct {
      TEST_REG(uint8_t, uint8_t PTOKEN : 2; uint8_t BK : 1; uint8_t PTYPE : 3;) PCFG;
      TEST_REG(uint8_t, uint8_t DTGL : 1; uint8_t : 3; uint8_t PFREEZE : 1; uint8_t : 1; uint8_t BK0RDY : 1;) PSTATUS;
      struct { uint8_t reg; } BINTERVAL, PSTATUSCLR, PSTATUSSET, PINTFLAG, PINTENCLR, PINTENSET;
    } HostPipe[USB_PIPE_NUM];
  } HOST;
} Usb;
Usb* test_usb(void); // called for every register access
#define USB test_usb()

typedef struct {
  struct {
    struct { uint32_t reg; } ADDR;
    TEST_REG(uint32_t, uint32_t BYTE_COUNT : 14; uint32_t MULTI_PACKET_SIZE : 14; uint32_t SIZE : 3; uint32_t AUTO_ZLP : 1;) PCKSIZE;
    struct { uint8_t reg; } STATUS_BK;
    TEST_REG(uint16_t, uint16_t PDADDR : 7; uint16_t : 1; uint16_t PEPNUM : 4;) CTRL_PIPE;
    TEST_REG(uint16_t, uint16_t : 5; uint16_t ERCNT : 3;) STATUS_PIPE;
  } HostDescBank[2];
} UsbHostDescriptor;

#define USB_CTRLA_ENABLE              0x02u
#define USB_CTRLA_RUNSTDBY            0x04u
#define USB_CTRLA_MODE_HOST           0x80u
#define USB_HOST_CTRLB_SPDCONF_NORMAL 0u
#define USB_HOST_CTRLB_VBUSOK         0x400u
#define USB_HOST_INTFLAG_HSOF         0x4u
#define USB_HOST_INTFLAG_RST          0x8u
#define USB_HOST_INTFLAG_WAKEUP       0x10u
#define USB_HOST_INTFLAG_DNRSM        0x20u
#define USB_HOST_INTFLAG_UPRSM        0x40u
#define USB_HOST_INTFLAG_RAMACER      0x80u
#define USB_HOST_INTFLAG_DCONN        0x100u
#define USB_HOST_INTFLAG_DDISC        0x200u
#define USB_HOST_INTENCLR_MASK        0x3fcu
#define USB_HOST_INTENSET_RST         USB_HOST_INTFLAG_RST
#define USB_HOST_INTENSET_WAKEUP      USB_HOST_INTFLAG_WAKEUP
#define USB_HOST_INTENSET_DCONN       USB_HOST_INTFLAG_DCONN
#define USB_HOST_INTENSET_DDISC       USB_HOST_INTFLAG_DDISC

#define USB_HOST_PCFG_PTYPE_Msk       0x38u
#define USB_HOST_PSTATUSCLR_DTGL      0x01u
#define USB_HOST_PSTATUSSET_DTGL      0x01u
#define USB_HOST_PSTATUSCLR_PFREEZE   0x10u
#define USB_HOST_PSTATUSSET_PFREEZE   0x10u
#define USB_HOST_PSTATUSCLR_BK0RDY    0x40u
#define USB_HOST_PSTATUSSET_BK0RDY    0x40u
#define USB_HOST_PINTFLAG_TRCPT0      0x01u
#define USB_HOST_PINTFLAG_TRCPT1      0x02u
#define USB_HOST_PINTFLAG_TRFAIL      0x04u
#define USB_HOST_PINTFLAG_PERR        0x08u
#define USB_HOST_PINTFLAG_TXSTP       0x10u
#define USB_HOST_PINTFLAG_STALL       0x20u
#define USB_HOST_PINTENSET_TRCPT_Msk  0x03u
#define USB_HOST_PINTENSET_TRFAIL     USB_HOST_PINTFLAG_TRFAIL
#define USB_HOST_PINTENSET_PERR       USB_HOST_PINTFLAG_PERR
#define USB_HOST_PINTENSET_TXSTP      USB_HOST_PINTFLAG_TXSTP
#define USB_HOST_PINTENSET_STALL      USB_HOST_PINTFLAG_STALL
#define USB_HOST_PINTENCLR_MASK       0x3fu

#define USB_HOST_STATUS_BK_CRCERR     0x1u
#define USB_HOST_STATUS_BK_ERRORFLOW  0x2u
#define USB_HOST_STATUS_PIPE_DTGLER   0x1u
#define USB_HOST_STATUS_PIPE_DAPIDER  0x2u
#define USB_HOST_STATUS_PIPE_PIDER    0x4u
#define USB_HOST_STATUS_PIPE_TOUTER   0x8u
#define USB_HOST_STATUS_PIPE_CRC16ER  0x10u

extern uint32_t test_fuses;
#define USB_FUSES_TRANSN_ADDR (&test_fuses)
#define USB_FUSES_TRANSN_Msk  0x1fu
#define USB_FUSES_TRANSN_Pos  0
#define USB_FUSES_TRANSP_ADDR (&test_fuses)
#define USB_FUSES_TRANSP_Msk  0x3e0u
#define USB_FUSES_TRANSP_Pos  5
#define USB_FUSES_TRIM_ADDR   (&test_fuses)
#define USB_FUSES_TRIM_Msk    0x1c00u
#define USB_FUSES_TRIM_Pos    10

#define NVIC_EnableIRQ(irq)
#define NVIC_DisableIRQ(irq)
#endif
