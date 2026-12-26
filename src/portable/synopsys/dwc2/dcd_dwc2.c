/*
 * SPDX-FileCopyrightText: Copyright (c) 2019 William D. Jones
 * SPDX-FileCopyrightText: Copyright (c) 2019 Ha Thach (tinyusb.org)
 * SPDX-FileCopyrightText: Copyright (c) 2020 Jan Duempelmann
 * SPDX-FileCopyrightText: Copyright (c) 2020 Reinhard Panhuber
 * SPDX-License-Identifier: MIT
 *
 * This file is part of the TinyUSB stack.
 */

#include "tusb_option.h"

#if CFG_TUD_ENABLED && defined(TUP_USBIP_DWC2)

#if !(CFG_TUD_DWC2_SLAVE_ENABLE || CFG_TUD_DWC2_DMA_ENABLE)
#error DWC2 require either CFG_TUD_DWC2_SLAVE_ENABLE or CFG_TUD_DWC2_DMA_ENABLE to be enabled
#endif

#if CFG_TUD_DWC2_PTI_ENABLE && !CFG_TUD_DWC2_DMA_ENABLE
#error CFG_TUD_DWC2_PTI_ENABLE requires CFG_TUD_DWC2_DMA_ENABLE (Buffer DMA)
#endif

// Debug level for DWC2
#define DWC2_DEBUG    2

#include "device/dcd.h"
#include "device/usbd.h"
#include "device/usbd_pvt.h"
#include "dwc2_common.h"

//--------------------------------------------------------------------+
// MACRO TYPEDEF CONSTANT ENUM
//--------------------------------------------------------------------+
typedef struct {
  uint8_t* buffer;
  tu_fifo_t* ff;
  uint16_t total_len;
  uint16_t max_size;
  uint16_t rx_remaining; // slave OUT: bytes the transfer has left, a longer packet is cut to it
  uint8_t interval;
  uint8_t iso_retry; // ISO retry counter
} xfer_ctl_t;

// This variable is modified from ISR context, so it must be protected by critical section
static xfer_ctl_t xfer_status[DWC2_EP_MAX][2];
#define XFER_CTL_BASE(_ep, _dir) (&xfer_status[_ep][_dir])

// Allocated OUT packets that size the shared RX FIFO, in words
typedef struct {
  uint16_t largest;      // largest OUT packet of any endpoint, EP0 included
  uint16_t bulk;         // largest bulk OUT packet
  uint16_t periodic[2];  // 2 largest periodic (isochronous, interrupt) OUT packets
  uint16_t periodic_sum; // sum of (packet + 1) of all periodic OUT endpoints
} dfifo_rx_t;

// Opt-in SETUP DMA guard, see CFG_TUD_DWC2_DMA_SETUP_GUARD_SIZE and the setup buffer layout below
#define DWC2_SETUP_GUARD_ENABLE (CFG_TUD_DWC2_DMA_ENABLE && CFG_TUD_DWC2_DMA_SETUP_GUARD_SIZE > 0)

typedef struct {
  #if DWC2_SETUP_GUARD_ENABLE
  tusb_rhport_init_t rh_init;
  bool setup_dma_recovery_pending;
  #endif

  // EP0 transfers are limited to 1 packet - larger sizes has to be split
  uint16_t ep0_pending[2];  // Index determines direction as tusb_dir_t type
  uint16_t dfifo_top;      // top free location in DFIFO in words
  uint16_t tx_allocated;   // bitmap of IN endpoints holding a TX FIFO in this configuration
  uint16_t rx_periodic;    // bitmap of periodic OUT endpoints counted in rx.periodic_sum
  uint8_t  tx_fifo_count;  // implemented TX FIFOs, 0 = not limited
  dfifo_rx_t rx;

  // SOF enabling flag - required for SOF to not get disabled in ISR when SOF was enabled by
  bool sof_en;

  // Tag bumped by every SETUP (up to twice in DMA mode) and bus reset, and the tag of the SETUP usbd is
  // serving (dcd_edpt0_setup_begin()). While they differ, EP0 arms and stalls belong to a superseded request and are
  // dropped. A uint8_t wrap (128 or more SETUPs while one is served) is accepted.
  volatile uint8_t setup_rcv_tagid;
  uint8_t          setup_served_tagid;
} dcd_data_t;

static dcd_data_t _dcd_data;

/*
 * DMA receives up to 3 back-to-back SETUP packets (3 x 8 bytes), Slave mode only needs 1 packet (8 bytes).
 *
 * Opt-in workaround (CFG_TUD_DWC2_DMA_SETUP_GUARD_SIZE > 0) for the Synopsys DWC2 Buffer-DMA erratum
 * "Device Controller does not drop short SETUP packets": more than three back-to-back SETUP packets, with at least
 * one malformed packet shorter than 5 bytes, can rewind DOEPDMA0 below the address programmed by software, so the
 * next SETUP is written before the DMA area, corrupting unrelated memory. A guard is reserved before the normal
 * three-packet area and DOEPDMA0 is programmed at setup_buffer_data:
 *
 *   setup_buffer:      [ GUARD_SIZE guard ][ 3 x 8-byte SETUP packets ]
 *                                            ^
 *                                            setup_buffer_data / DOEPDMA0
 *
 * The guard only absorbs the rewind until the Back2BackSETup interrupt is serviced: a finite guard cannot contain an
 * unbounded stream of malicious SETUP packets while the interrupt is blocked. Size it from the worst interrupt latency.
 */
#if CFG_TUD_DWC2_DMA_ENABLE
  #define DWC2_SETUP_BUFFER_OFFSET CFG_TUD_DWC2_DMA_SETUP_GUARD_SIZE
  #define DWC2_SETUP_BUFFER_SIZE   (DWC2_SETUP_BUFFER_OFFSET + 24)
  TU_VERIFY_STATIC(CFG_TUD_DWC2_DMA_SETUP_GUARD_SIZE % 8 == 0, "CFG_TUD_DWC2_DMA_SETUP_GUARD_SIZE must be a multiple of 8");
#else
  #define DWC2_SETUP_BUFFER_OFFSET 0
  #define DWC2_SETUP_BUFFER_SIZE   8
#endif

CFG_TUD_MEM_SECTION static struct {
  TUD_EPBUF_DEF(setup_buffer, DWC2_SETUP_BUFFER_SIZE);
} _dcd_usbbuf;
static uint8_t * const setup_buffer_data = _dcd_usbbuf.setup_buffer + DWC2_SETUP_BUFFER_OFFSET;

static tud_configure_dwc2_t _tud_cfg = CFG_TUD_CONFIGURE_DWC2_DEFAULT;

TU_ATTR_ALWAYS_INLINE static inline uint8_t dwc2_ep_count(const dwc2_regs_t* dwc2) {
  #if TU_CHECK_MCU(OPT_MCU_GD32VF103)
  (void) dwc2;
  return DWC2_EP_MAX;
  #else
  const dwc2_ghwcfg2_t ghwcfg2 = {.value = dwc2->ghwcfg2};
  return ghwcfg2.num_dev_ep + 1;
  #endif
}

//--------------------------------------------------------------------+
//
//--------------------------------------------------------------------+
TU_ATTR_ALWAYS_INLINE static inline bool edpt_is_enabled(dwc2_dep_t* dep) {
  return (dep->ctl & EPCTL_EPENA) != 0;
}

  #if CFG_TUD_DWC2_SLAVE_ENABLE
static uint16_t epin_write_tx_fifo(dwc2_regs_t *dwc2, uint8_t epnum);
  #endif

  //--------------------------------------------------------------------
  // DMA
  //--------------------------------------------------------------------
  #if CFG_TUD_MEM_DCACHE_ENABLE
bool dcd_dcache_clean(const void* addr, uint32_t data_size) {
  TU_VERIFY(addr && data_size);
  return dwc2_dcache_clean(addr, data_size);
}

bool dcd_dcache_invalidate(const void* addr, uint32_t data_size) {
  TU_VERIFY(addr && data_size);
  return dwc2_dcache_invalidate(addr, data_size);
}

bool dcd_dcache_clean_invalidate(const void* addr, uint32_t data_size) {
  TU_VERIFY(addr && data_size);
  return dwc2_dcache_clean_invalidate(addr, data_size);
}
#endif

TU_ATTR_ALWAYS_INLINE static inline bool dma_device_enabled(const dwc2_regs_t* dwc2) {
  (void) dwc2;
  // Internal DMA only
  const dwc2_ghwcfg2_t ghwcfg2 = {.value = dwc2->ghwcfg2};
  return CFG_TUD_DWC2_DMA_ENABLE && ghwcfg2.arch == GHWCFG2_ARCH_INTERNAL_DMA;
}

// Periodic Transfer Interrupt: DCTL.IgnrFrmNum in Buffer DMA only (not Slave, not thresholding)
TU_ATTR_ALWAYS_INLINE static inline bool pti_device_enabled(const dwc2_regs_t* dwc2) {
#if CFG_TUD_DWC2_PTI_ENABLE
  return dma_device_enabled(dwc2);
#else
  (void) dwc2;
  return false;
#endif
}

static void pti_configure(dwc2_regs_t* dwc2) {
#if CFG_TUD_DWC2_PTI_ENABLE
  if (!dma_device_enabled(dwc2)) {
    return;
  }
  dwc2->dctl |= DCTL_IGNRFRMNUM;
  const dwc2_ghwcfg4_t ghwcfg4 = {.value = dwc2->ghwcfg4};
  // Explicitly disable AHB thresholding (defensive programming only)
  if (ghwcfg4.dedicated_fifos) {
    dwc2->dthrctl &= (uint32_t) ~(DTHRCTL_NONISOTHREN | DTHRCTL_ISOTHREN | DTHRCTL_RXTHREN);
  }
#else
  (void) dwc2;
#endif
}

// DMA mode: STPKTRX comes when a SETUP is in memory, SETUP only after the next token. The core has set the NAKs of EP0
// by then: a CNAK for the previous request in between would open the data stage of the new one.
#define DOEPINT_SETUP_ANY (DOEPINT_STPKTRX | DOEPINT_SETUP)

// Whether an EP0 arm or stall now would belong to a SETUP that a newer one superseded, including one the core has
// latched but the ISR has not handled yet. Must be called with usbd_spin_lock held.
static bool ep0_superseded(const dwc2_regs_t* dwc2) {
  if (_dcd_data.setup_served_tagid != _dcd_data.setup_rcv_tagid) {
    return true;
  }
  if (dma_device_enabled(dwc2)) {
    return (dwc2->epout[0].doepint & DOEPINT_SETUP_ANY) != 0;
  }
  // GRXSTSR shows the top of the RX FIFO without a pop. With an empty FIFO the manuals say it reads 0, but STM32F407
  // was measured to show an old word, often an earlier SETUP: trust it only while RXFLVL is set. RXFLVL is masked while
  // the ISR reads the FIFO: the top can then be the data of a packet.
  const uint32_t gintmsk = dwc2->gintmsk;
  if (!(dwc2->gintsts & gintmsk & GINTSTS_RXFLVL)) {
    return false;
  }
  const dwc2_grxstsp_t grxstsr = {.value = dwc2->grxstsr};
  return grxstsr.packet_status == GRXSTS_PKTSTS_SETUP_RX;
}

static void ep0_supersede(void) {
  usbd_spin_lock(true);
  _dcd_data.setup_rcv_tagid++;
  usbd_spin_unlock(true);
}

// Enable EP0 OUT to receive SETUPs. With packet_count 1 it also takes the status packet of a control read, once the NAK
// that the core sets with each SETUP is cleared (edpt_schedule_packets).
static void dma_setup_prepare(uint8_t rhport, uint8_t packet_count) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

  if (dwc2->gsnpsid >= DWC2_CORE_REV_3_00a) {
    if(edpt_is_enabled(&dwc2->epout[0])) {
      return;
    }
  }

  // Receive back-to-back setup packets
  dwc2->epout[0].doeptsiz = (3 << DOEPTSIZ_STUPCNT_Pos) | ((uint32_t) packet_count << DOEPTSIZ_PKTCNT_Pos);
  dwc2->epout[0].doepdma = (uintptr_t) setup_buffer_data;
  dwc2->epout[0].doepctl |= DOEPCTL_EPENA | DOEPCTL_USBAEP;
}

//--------------------------------------------------------------------+
// Data FIFO
//--------------------------------------------------------------------+


/* Device Data FIFO scheme
  The controller has a single SPRAM of otg_dfifo_depth 32-bit words shared between all FIFOs and optional DMA metadata.
  otg_dfifo_depth = ghwcfg3.dfifo_depth + EP_LOC_CNT. It is split up into:

  - EPInfo: for storing DMA address registers (DxEPDMAn), only required when DMA is used.
    gdfifocfg.EPINFOBASE and gdfifocfg.GDFIFOCfg must be configured before gahbcfg.dmaen is set.
    The number of words needed per endpoint direction depends on the DMA mode used at runtime:
      - Buffer DMA mode: 1 word per endpoint direction
      - Scatter/Gather DMA mode: 4 words per endpoint direction
  - TX FIFO: one fifo for each IN endpoint. Size is dynamic depending on packet size, starting from top with EP0 IN.
  - Shared RX FIFO: a shared fifo for all OUT endpoints. Holds the largest packet, or the 2 largest bulk/periodic packets;
    in high-speed Slave mode also one packet of every periodic endpoint.

  We allocate TX FIFOs from top to bottom (using a top pointer), this to allow the RX FIFO to grow dynamically, which is
  possible since the free space is located between the RX and TX FIFOs.

   --------------- otg_dfifo_depth
  |  EPInfo      |   DxEPDMAn (DMA only, sized per runtime DMA mode)
  |-------------|-- gdfifocfg.EPINFOBASE (start of EPInfo; FIFO space sized by GDFIFOCFG)
  | IN FIFO 0   |       control EP
  |-------------|
  | IN FIFO 1   |
  |-------------|
  |   . . . .   |
  |-------------|
  | IN FIFO n   |
  |-------------|
  |    FREE     |
  |-------------|-- GRXFSIZ (expandable)
  |  OUT FIFO   |
  | ( Shared )  |
  --------------- 0

  According to "FIFO RAM allocation" section in RM, FIFO RAM are allocated as follows (each word 32-bits):
  - Each EP IN needs at least max packet size
  - All EP OUT shared a unique OUT FIFO which uses (for Slave or Buffer DMA, Scatt/Gather DMA use different formula):
    - 13 for setup packets + control words (up to 3 setup packets).
    - 1 for global NAK (not required/used here).
    - Largest-EPsize/4 + 1. (FS: 64 bytes, HS: 512 bytes). Recommended is  "2 x (Largest-EPsize/4 + 1)"
      and required with a high-bandwidth endpoint or multiple isochronous endpoints.
    - 2 for each OUT endpoint of the hardware configuration including EP0, not only the active ones.

  The core accepts an OUT packet only while the free space can hold that endpoint's max packet size, so the RX FIFO must
  hold at least the largest packet. 2 x Largest-EPsize is not always needed: a second packet is only reserved for
  packets that can arrive back-to-back. Periodic (isochronous, interrupt) endpoints are scheduled first in each
  (micro)frame so 2 of them can arrive back-to-back, and an isochronous packet refused for lack of space is lost. A bulk
  endpoint can receive back-to-back packets and counts twice for throughput. EP0 only needs to fit: control packets are
  scheduled after periodic ones and are assumed to be drained before the next (micro)frame, i.e. the USB interrupt is
  not blocked for that long. High-bandwidth OUT endpoints are not supported.

  In high-speed Slave mode the CPU pops the RX FIFO about as fast as the bus fills it (measured on STM32U5A5: 1024 bytes
  take ~18 us vs a ~21 us transaction), so 2 packets leave almost no margin when more periodic packets follow in the
  same microframe: a refused periodic packet is lost (isochronous) or only retried next interval (interrupt). It
  therefore reserves one packet of every periodic endpoint. At full speed a packet takes much longer on the bus than to
  pop, and 2 packets leave ~50 us for the USB interrupt (measured on STM32F407 OTG_FS), enough when its priority is
  right. With Buffer DMA, 2 packets measured as good as master.

  Therefore, in words with each packet = max packet size / 4 rounded up:

    GRXFSIZ = 13 + 1 + max(L + 1, (P1 + 1) + (P2 + 1), HS Slave mode ? S : 0) + 2 x EPOUTnum

    - L: largest OUT packet of any endpoint, EP0 included
    - P1, P2: the 2 largest of {B, B, I1, I2}, with B the largest bulk packet (counted twice) and I1, I2 the 2 largest
      periodic packets
    - S: sum of (packet + 1) over all periodic OUT endpoints
    - EPOUTnum: OUT endpoints of the hardware configuration (ep_count)

  As for TX FIFOs, each endpoint is allocated once per configuration: isochronous endpoints with alternate settings
  preallocate their largest packet with dcd_edpt_iso_alloc() and are switched with dcd_edpt_iso_activate().
*/

static uint16_t calc_device_grxfsiz(const dfifo_rx_t* rx, uint8_t ep_count, bool sum_periodic) {
  // 2 largest of {B, B, I1, I2}
  uint16_t p1 = rx->bulk;
  uint16_t p2 = rx->bulk;
  if (rx->periodic[0] > rx->bulk) {
    p1 = rx->periodic[0];
    p2 = tu_max16(rx->bulk, rx->periodic[1]);
  }
  const uint16_t pair = (uint16_t) ((p1 != 0 ? p1 + 1 : 0) + (p2 != 0 ? p2 + 1 : 0));

  uint16_t pkt_sz = tu_max16((uint16_t) (rx->largest + 1), pair);
  if (sum_periodic) {
    pkt_sz = tu_max16(pkt_sz, rx->periodic_sum);
  }
  return (uint16_t) (13 + 1 + pkt_sz + 2 * ep_count);
}

// Number of TX FIFOs, 0 = not limited. With dedicated TX FIFOs there is one per IN endpoint of the hardware
// configuration, GHWCFG4.INEps + 1 (DIEPTXFn exists for n = 1..INEps, Databook v4.20a), e.g. nRF54H20 has 8 IN of
// 16 endpoints. ep_in_count overrides a register that overstates it (ESP32-S2/S3: 5 FIFOs). GD32VF103 has no usable
// GHWCFG registers, and shared-FIFO cores (AT32F415) do not index a FIFO per endpoint.
static uint8_t dfifo_tx_count(uint8_t rhport) {
  uint8_t count = _dwc2_controller[rhport].ep_in_count;
  #if !TU_CHECK_MCU(OPT_MCU_GD32VF103)
  const dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const dwc2_ghwcfg4_t ghwcfg4 = {.value = dwc2->ghwcfg4};
  if (ghwcfg4.dedicated_fifos) {
    const uint8_t in_eps = (uint8_t) (ghwcfg4.num_dev_in_eps + 1);
    if (count == 0 || in_eps < count) {
      count = in_eps;
    }
  }
  #endif
  return count;
}

// TX FIFO number is the IN endpoint number
TU_ATTR_ALWAYS_INLINE static inline bool dfifo_tx_exists(uint8_t fnum) {
  return _dcd_data.tx_fifo_count == 0 || fnum < _dcd_data.tx_fifo_count;
}

static bool dfifo_alloc(uint8_t rhport, uint8_t ep_addr, uint16_t packet_size, uint8_t xfer_type) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const dwc2_controller_t* dwc2_controller = &_dwc2_controller[rhport];
  const uint8_t ep_count = dwc2_controller->ep_count;
  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir = tu_edpt_dir(ep_addr);

  TU_ASSERT(epnum < ep_count);

  uint16_t fifo_size = (uint16_t)tu_div_ceil(packet_size, 4);
  if (dir == TUSB_DIR_OUT) {
    // Calculate required size of RX FIFO
    dfifo_rx_t rx = _dcd_data.rx;
    rx.largest = tu_max16(rx.largest, fifo_size);
    if (xfer_type == TUSB_XFER_BULK) {
      rx.bulk = tu_max16(rx.bulk, fifo_size);
    } else if (xfer_type == TUSB_XFER_ISOCHRONOUS || xfer_type == TUSB_XFER_INTERRUPT) {
      // An endpoint re-opened without close (SET_INTERFACE) is counted once per configuration. Re-opening it with a
      // larger packet is not supported: an isochronous one reserves its largest with dcd_edpt_iso_alloc().
      if (!tu_bit_test(_dcd_data.rx_periodic, epnum)) {
        rx.periodic_sum = (uint16_t) (rx.periodic_sum + fifo_size + 1);
      }
      if (fifo_size > rx.periodic[0]) {
        rx.periodic[1] = rx.periodic[0];
        rx.periodic[0] = fifo_size;
      } else if (fifo_size > rx.periodic[1]) {
        rx.periodic[1] = fifo_size;
      }
    }
    const dwc2_dsts_t dsts = {.value = dwc2->dsts};
    const bool sum_periodic = !dma_device_enabled(dwc2) && dsts.enum_speed == DCFG_SPEED_HIGH;
    const uint16_t new_sz = calc_device_grxfsiz(&rx, ep_count, sum_periodic);

    // If size_rx needs to be extended check if there is enough free space
    if (dwc2->grxfsiz < new_sz) {
      if (new_sz > _dcd_data.dfifo_top) {
        // HS Slave mode reserves a packet of every periodic OUT endpoint, Buffer DMA only the 2 largest
        const dwc2_ghwcfg2_t ghwcfg2 = {.value = dwc2->ghwcfg2};
        const bool dma_hint = !dma_device_enabled(dwc2) && ghwcfg2.arch == GHWCFG2_ARCH_INTERNAL_DMA;
        TU_LOG1("DWC2: EP %02X needs %u words of RX FIFO, only %u free%s\r\n", ep_addr, new_sz, _dcd_data.dfifo_top,
                dma_hint ? ", try CFG_TUD_DWC2_DMA_ENABLE" : "");
        (void) dma_hint;
      }
      TU_ASSERT(new_sz <= _dcd_data.dfifo_top);
      dwc2->grxfsiz = new_sz; // Enlarge RX FIFO
    }
    _dcd_data.rx = rx;
    if (xfer_type == TUSB_XFER_ISOCHRONOUS || xfer_type == TUSB_XFER_INTERRUPT) {
      _dcd_data.rx_periodic |= (uint16_t) TU_BIT(epnum);
    }
  } else {
    if (!dfifo_tx_exists(epnum)) {
      // Only interrupt IN may open without one, e.g. arduino-esp32's never-sent CDC notification 0x85 on ESP32-S2/S3;
      // a bulk/iso data endpoint would accept bytes it can never send
      TU_ASSERT(xfer_type == TUSB_XFER_INTERRUPT);
      TU_LOG1("DWC2: EP %02X has no TX FIFO, transfers will be refused\r\n", ep_addr);
      return true;
    }

    // Enable double buffering if configured, only effective for non-periodic endpoints
    // Since we queue only 1 control transfer at a time, it's only applicable for bulk IN endpoints
    if (((_tud_cfg.bm_double_buffered & (1 << epnum)) != 0) && epnum > 0 && xfer_type == TUSB_XFER_BULK) {
      fifo_size *= 2;
    }

    // Both TXFD and TXSA are in unit of 32-bit words. DIEPTXF starts at FIFO #1.
    volatile uint32_t* txf = (epnum == 0) ? &dwc2->dieptxf0 : &dwc2->dieptxf[epnum - 1];

    // An endpoint re-opened without close (e.g. video SET_INTERFACE on a bulk endpoint) keeps its FIFO. Re-opening it
    // with a larger packet is not supported.
    if (tu_bit_test(_dcd_data.tx_allocated, epnum)) {
      TU_ASSERT(fifo_size <= (uint16_t) (*txf >> DIEPTXF_INEPTXFD_Pos));
      return true;
    }

    // Check if free space is available
    TU_ASSERT(_dcd_data.dfifo_top >= fifo_size + dwc2->grxfsiz);
    _dcd_data.dfifo_top -= fifo_size;
    _dcd_data.tx_allocated |= (uint16_t) TU_BIT(epnum);
    *txf = ((uint32_t) fifo_size << DIEPTXF_INEPTXFD_Pos) | _dcd_data.dfifo_top;
  }

  return true;
}

static void dfifo_device_init(uint8_t rhport) {
  const dwc2_controller_t* dwc2_controller = &_dwc2_controller[rhport];
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  tu_memclr(&_dcd_data.rx, sizeof(_dcd_data.rx));
  _dcd_data.rx.largest = CFG_TUD_ENDPOINT0_SIZE / 4;
  _dcd_data.rx_periodic = 0;
  _dcd_data.tx_allocated = 0;
  _dcd_data.tx_fifo_count = dfifo_tx_count(rhport);

  // Scatter/Gather DMA mode is not yet supported. Buffer DMA only need 1 words per endpoint direction
  const bool is_dma = dma_device_enabled(dwc2);
  dwc2->grxfsiz = calc_device_grxfsiz(&_dcd_data.rx, dwc2_controller->ep_count, false);
  _dcd_data.dfifo_top = dwc2_controller->otg_dfifo_depth;
  if (is_dma) {
    _dcd_data.dfifo_top -= 2 * dwc2_controller->ep_count;
  }
  dwc2->gdfifocfg = ((uint32_t) _dcd_data.dfifo_top << GDFIFOCFG_EPINFOBASE_SHIFT) | _dcd_data.dfifo_top;

  // Allocate FIFO for EP0 IN
  (void) dfifo_alloc(rhport, 0x80, CFG_TUD_ENDPOINT0_SIZE, TUSB_XFER_CONTROL);
}


//--------------------------------------------------------------------
// Endpoint
//--------------------------------------------------------------------
static void edpt_activate(uint8_t rhport, const tusb_desc_endpoint_t* p_endpoint_desc) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const uint8_t epnum = tu_edpt_number(p_endpoint_desc->bEndpointAddress);
  const uint8_t dir = tu_edpt_dir(p_endpoint_desc->bEndpointAddress);

  xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, dir);
  xfer->max_size = tu_edpt_packet_size(p_endpoint_desc);

  const dwc2_dsts_t dsts = {.value = dwc2->dsts};
  if (dsts.enum_speed == DCFG_SPEED_HIGH) {
    xfer->interval = 1 << (p_endpoint_desc->bInterval - 1);
  } else {
    xfer->interval =  p_endpoint_desc->bInterval;
  }

  // Endpoint control
  dwc2_depctl_t depctl = {.value = 0};
  depctl.mps = xfer->max_size;
  depctl.active = 1;
  depctl.type = p_endpoint_desc->bmAttributes.xfer;
  if (p_endpoint_desc->bmAttributes.xfer != TUSB_XFER_ISOCHRONOUS) {
    depctl.set_data0_iso_even = 1;
  }
  if (dir == TUSB_DIR_IN) {
    depctl.tx_fifo_num = epnum;
  }

  dwc2_dep_t* dep = &dwc2->ep[dir == TUSB_DIR_IN ? 0 : 1][epnum];
  dep->ctl = depctl.value;
  usbd_spin_lock(false);
  dwc2->daintmsk |= TU_BIT(epnum + DAINT_SHIFT(dir));
  usbd_spin_unlock(false);
}

static void edpt_disable(uint8_t rhport, uint8_t ep_addr, bool stall, bool is_isr) {
  (void) rhport;

  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const uint8_t epnum = tu_edpt_number(ep_addr);
  const uint8_t dir = tu_edpt_dir(ep_addr);
  dwc2_dep_t* dep = &dwc2->ep[dir == TUSB_DIR_IN ? 0 : 1][epnum];

  const uint32_t stall_mask = (stall ? EPCTL_STALL : 0);

  if (dir == TUSB_DIR_IN) {
    if (!edpt_is_enabled(dep)) {
      dep->diepctl |= DIEPCTL_SNAK | stall_mask;
    } else {
      // Stop transmitting packets and NAK IN xfers.
      dep->diepctl |= DIEPCTL_SNAK;
      while ((dep->diepint & DIEPINT_INEPNE) == 0) {}

      // Disable the endpoint.
      dep->diepctl |= DIEPCTL_EPDIS | stall_mask;
      while ((dep->diepint & DIEPINT_EPDISD_Msk) == 0) {}

      dep->diepint = DIEPINT_EPDISD;
    }

    // Flush the FIFO, and wait until we have confirmed it cleared.
    // TxFFlsh must not overlap another core's TX FIFO write (Databook v4.20a GRSTCTL.TxFFlsh)
    if (epnum == 0 && stall) {
      dfifo_flush_tx(dwc2, epnum); // dcd_edpt_stall() holds the lock
    } else if (dfifo_tx_exists(epnum)) {
      usbd_spin_lock(is_isr);
      dfifo_flush_tx(dwc2, epnum);
      usbd_spin_unlock(is_isr);
    }
  } else {
    if (!edpt_is_enabled(dep) || epnum == 0) {
      // non-control not-enabled: stall if set
      // For EP0 Out, keep it enabled to receive SETUP packets
      dep->doepctl |= stall_mask;
    } else {
      // Asserting GONAK is required to STALL an OUT endpoint.
      // Simpler to use polling here, we don't use the "B"OUTNAKEFF interrupt
      // anyway, and it can't be cleared by user code. If this while loop never
      // finishes, we have bigger problems than just the stack.
      dwc2->dctl |= DCTL_SGONAK;
      while ((dwc2->gintsts & GINTSTS_BOUTNAKEFF_Msk) == 0) {}

      // Ditto here disable the endpoint.
      dep->doepctl |= DOEPCTL_EPDIS | stall_mask;
      while ((dep->doepint & DOEPINT_EPDISD_Msk) == 0) {}

      dep->doepint = DOEPINT_EPDISD;

      // Allow other OUT endpoints to keep receiving.
      dwc2->dctl |= DCTL_CGONAK;
    }
  }

  // Clear ActEP
  if (!stall && epnum != 0) {
    dep->ctl &= ~EPCTL_USBAEP;
  }
}

// Since this function returns void, it is not possible to return a boolean success message
// We must make sure that this function is not called when the EP is disabled
// Must be called from critical section
static void edpt_schedule_packets(uint8_t rhport, const uint8_t epnum, const uint8_t dir) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  xfer_ctl_t* const xfer = XFER_CTL_BASE(epnum, dir);
  dwc2_dep_t* dep = &dwc2->ep[dir == TUSB_DIR_IN ? 0 : 1][epnum];

  uint16_t num_packets;
  uint16_t total_bytes;

  // EP0 is limited to one packet per xfer
  if (epnum == 0) {
    total_bytes = tu_min16(_dcd_data.ep0_pending[dir], CFG_TUD_ENDPOINT0_SIZE);
    _dcd_data.ep0_pending[dir] -= total_bytes;
    num_packets = 1;
  } else {
    total_bytes = xfer->total_len;
    num_packets = (uint16_t)tu_div_ceil(total_bytes, xfer->max_size);
    if (num_packets == 0) {
      num_packets = 1; // zero length packet still count as 1
    }
  }

  #if CFG_TUD_DWC2_DMA_ENABLE
  // Status stage of a control read: EP0 OUT is enabled since the SETUP, only the NAK is left to clear. EPENA is not
  // written back: a new SETUP can have cleared it since the read.
  if (epnum == 0 && dir == TUSB_DIR_OUT && total_bytes == 0 && dma_device_enabled(dwc2) && edpt_is_enabled(dep)) {
    dep->ctl = (dep->ctl & ~EPCTL_EPENA) | EPCTL_CNAK;
    return;
  }
  #endif

  // transfer size: A full OUT transfer (multiple packets, possibly) triggers XFRC.
  dwc2_ep_tsize_t deptsiz = {.value = 0};
  deptsiz.xfer_size = total_bytes;
  deptsiz.packet_count = num_packets;
  dep->tsiz = deptsiz.value;
  if (dir == TUSB_DIR_OUT) {
    xfer->rx_remaining = total_bytes;
  }

  // control
  dwc2_depctl_t depctl = {.value = dep->ctl};
  depctl.clear_nak = 1;
  depctl.enable = 1;
  if (depctl.type == DEPCTL_EPTYPE_ISOCHRONOUS) {
    const dwc2_dsts_t dsts = {.value = dwc2->dsts};
    const uint32_t odd_now = dsts.frame_number & 1u;
    if (odd_now != 0) {
      depctl.set_data0_iso_even = 1;
    } else {
      depctl.set_data1_iso_odd = 1;
    }
  }

  #if CFG_TUD_DWC2_DMA_ENABLE
  const bool is_dma = dma_device_enabled(dwc2);
  if(is_dma) {
    if (total_bytes != 0) {
      if (dir == TUSB_DIR_IN) {
        dcd_dcache_clean(xfer->buffer, total_bytes);
      } else {
        // a dirty line evicted while DMA is active would overwrite the received data
        dcd_dcache_invalidate(xfer->buffer, total_bytes);
      }
    }
    uintptr_t dma_addr = (uintptr_t) xfer->buffer;
    // EP0 OUT status stage has no buffer, but a SETUP received while it is armed is still DMA-written to DOEPDMA0,
    // which must always point to memory for SETUP packets (Programming Guide v4.20a): use the setup buffer
    if (epnum == 0 && dir == TUSB_DIR_OUT && total_bytes == 0) {
      dma_addr = (uintptr_t) setup_buffer_data;
    }
    dep->diepdma = dma_addr;
    dep->diepctl = depctl.value; // enable endpoint
  } else
  #endif
  {
  #if CFG_TUD_DWC2_SLAVE_ENABLE
    dep->diepctl = depctl.value; // enable endpoint

    if (dir == TUSB_DIR_IN && total_bytes != 0) {
      const uint16_t xferred_bytes = epin_write_tx_fifo(dwc2, epnum);

      // Enable TXFE interrupt if there are still data to be sent
      // EP0 only sends one packet at a time, so no need to check for EP0
      if ((epnum != 0) && (xfer->total_len - xferred_bytes > 0)) {
        // callers hold usbd_spin_lock, pairs with the clear in handle_epin_slave()
        dwc2->diepempmsk |= (1u << epnum);
      }
    }
  #endif
  }
}

//--------------------------------------------------------------------
// Controller API
//--------------------------------------------------------------------
// optional dcd configuration, called by tud_configure()
bool dcd_configure(uint8_t rhport, uint32_t cfg_id, const void* cfg_param) {
  (void) rhport;
  TU_VERIFY(cfg_id == TUD_CFGID_DWC2 && cfg_param != NULL);

  const tud_configure_param_t* const cfg = (const tud_configure_param_t*) cfg_param;
  _tud_cfg = cfg->dwc2;
  return true;
}

bool dcd_init(uint8_t rhport, const tusb_rhport_init_t* rh_init) {
  TU_ASSERT(dwc2_clock_init(rhport, rh_init->role));

  tu_memclr(&_dcd_data, sizeof(_dcd_data));
  #if DWC2_SETUP_GUARD_ENABLE
  _dcd_data.rh_init = *rh_init; // kept for re-initialization after a SETUP DMA rewind
  #endif

  // Core Initialization
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const bool is_hs_phy = dwc2_core_is_highspeed_phy(dwc2, TUD_OPT_HIGH_SPEED);
  const bool is_dma = dma_device_enabled(dwc2);
  TU_ASSERT(dwc2_core_init(rhport, is_hs_phy, is_dma));

  //------------- 7.1 Device Initialization -------------//
  // Set device max speed
  uint32_t dcfg = dwc2->dcfg & ~DCFG_DSPD_Msk;
  if (is_hs_phy) {
    // dcfg Highspeed's mask is 0, full speed is forced on HS PHY if requested (e.g. HS-only core with UTMI)
    if (rh_init->speed == TUSB_SPEED_FULL || !TUD_OPT_HIGH_SPEED) {
      dcfg |= DCFG_DSPD_FS_HSPHY << DCFG_DSPD_Pos;
    }

    // XCVRDLY: transceiver delay between xcvr_sel and txvalid during device chirp is required
    // when using with some PHYs such as USB334x (USB3341, USB3343, USB3346, USB3347)
    const dwc2_ghwcfg2_t ghwcfg2 = {.value = dwc2->ghwcfg2};
    if (ghwcfg2.hs_phy_type == GHWCFG2_HSPHY_ULPI) {
      dcfg |= DCFG_XCVRDLY;
    }
  } else {
    dcfg |= DCFG_DSPD_FS << DCFG_DSPD_Pos;
  }

  dcfg |= DCFG_NZLSOHSK; // send STALL back and discard if host send non-zlp during control status
  dwc2->dcfg = dcfg;

  pti_configure(dwc2); // No operation if !CFG_TUD_DWC2_PTI_ENABLE

  dcd_disconnect(rhport);

  // Force device mode
  dwc2->gusbcfg = (dwc2->gusbcfg & ~GUSBCFG_FHMOD) | GUSBCFG_FDMOD;

  // OTG Ctrl
  uint32_t gotgctl = dwc2->gotgctl & ~GOTGCTL_AVALOEN; // Clear A-override
  if (!_tud_cfg.vbus_sensing) {
    gotgctl |= GOTGCTL_BVALOEN | GOTGCTL_BVALOVAL;     // force B Valid if not sensing VBus
  }
  dwc2->gotgctl = gotgctl;

  #if defined(TUP_USBIP_DWC2_STM32) || defined(TUP_USBIP_DWC2_APM32)
  dwc2_stm32_gccfg_cfg(dwc2, _tud_cfg.vbus_sensing, false);
  #endif

  // Enable required interrupts
  dwc2->gintmsk |= GINTMSK_OTGINT | GINTMSK_USBRST | GINTMSK_ENUMDNEM | GINTMSK_WUIM;

  uint32_t gahbcfg = dwc2->gahbcfg;
  gahbcfg |= GAHBCFG_GINT; // Enable global interrupt
  dwc2->gahbcfg = gahbcfg;

  dcd_connect(rhport);
  return true;
}

bool dcd_deinit(uint8_t rhport) {
  dcd_disconnect(rhport);
  dwc2_core_deinit(rhport);
  return true;
}

#if DWC2_SETUP_GUARD_ENABLE
TU_ATTR_WEAK void tud_dwc2_setup_dma_error_cb(uint8_t rhport) {
  (void) rhport;
}

static void dma_setup_recover(void* param) {
  const uint8_t rhport = (uint8_t) (uintptr_t) param;
  const tusb_rhport_init_t rh_init = _dcd_data.rh_init;

  // Queued from task context so the ISR needs a single event slot (this deferred call) to start recovery
  dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, false);
  tud_dwc2_setup_dma_error_cb(rhport);

  // let the host observe the disconnect, then reset and re-initialize the core, which reconnects for enumeration
  tusb_time_delay_ms_api(10);
  if (!dcd_deinit(rhport) || !dcd_init(rhport, &rh_init)) {
    TU_LOG1("DWC2: SETUP DMA recovery failed\r\n");
    return;
  }
  dcd_int_enable(rhport);
}

static void dma_setup_error(uint8_t rhport) {
  if (_dcd_data.setup_dma_recovery_pending) {
    return;
  }
  _dcd_data.setup_dma_recovery_pending = true;
  TU_LOG1("DWC2: SETUP DMA address rewind\r\n");

  // Fail closed in the ISR so no further host traffic can extend the memory corruption; defer the blocking recovery.
  // Mask the core's global interrupt as well: queue and spinlock operations re-enable the port interrupt
  // (dcd_int_enable), but GAHBCFG.GINT stays cleared until dcd_init() sets it, so no stale interrupt, IN or OUT,
  // is serviced and an uncleared one cannot storm while recovery is pending. A failed dcd_init() leaves it masked.
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  dwc2->gahbcfg &= ~GAHBCFG_GINT;
  dcd_int_disable(rhport);
  dcd_disconnect(rhport);
  usbd_defer_func(dma_setup_recover, (void*) (uintptr_t) rhport, true);
}

// DOEPDMA0 inside the guard can only come from a rewind: the guard is never programmed as a DMA target. An address
// below setup_buffer_data alone is not enough, a SETUP received during a control OUT data stage advances DOEPDMA0
// from the data buffer, which may sit at a lower address.
TU_ATTR_ALWAYS_INLINE static inline bool dma_setup_rewound(const dwc2_regs_t* dwc2) {
  const uintptr_t doepdma = (uintptr_t) dwc2->epout[0].doepdma;
  return doepdma >= (uintptr_t) _dcd_usbbuf.setup_buffer && doepdma < (uintptr_t) setup_buffer_data;
}
#endif

void dcd_int_enable(uint8_t rhport) {
  dwc2_int_set(rhport, TUSB_ROLE_DEVICE, true);
}

void dcd_int_disable(uint8_t rhport) {
  dwc2_int_set(rhport, TUSB_ROLE_DEVICE, false);
}

void dcd_set_address(uint8_t rhport, uint8_t dev_addr) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  usbd_spin_lock(false);
  if (!ep0_superseded(dwc2)) {
    dwc2->dcfg = (dwc2->dcfg & ~DCFG_DAD_Msk) | (dev_addr << DCFG_DAD_Pos);
  }
  usbd_spin_unlock(false);

  // Response with status after changing device address
  dcd_edpt_xfer(rhport, tu_edpt_addr(0, TUSB_DIR_IN), NULL, 0, false);
}

void dcd_remote_wakeup(uint8_t rhport) {
  (void) rhport;

  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

  // set remote wakeup
  dwc2->dctl |= DCTL_RWUSIG;

  // enable SOF to detect bus resume
  usbd_spin_lock(false);
  dwc2->gintsts = GINTSTS_SOF;
  dwc2->gintmsk |= GINTMSK_SOFM;
  usbd_spin_unlock(false);

  // Per specs: remote wakeup signal bit must be clear within 1-15ms
  dwc2_remote_wakeup_delay();

  dwc2->dctl &= ~DCTL_RWUSIG;
}

void dcd_connect(uint8_t rhport) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

#if defined(TUP_USBIP_DWC2_ESP32) && !TU_CHECK_MCU(OPT_MCU_ESP32S31)
  // S31 is excluded at compile time (no USB_WRAP peripheral).
  // On P4, the HS PHY (port 1) must not touch USB_WRAP which belongs to the FS PHY.
  if (rhport == 0) {
    usb_wrap_otg_conf_reg_t conf = USB_WRAP.otg_conf;
    conf.pad_pull_override = 0;
    conf.dp_pullup = 0;
    conf.dp_pulldown = 0;
    conf.dm_pullup = 0;
    conf.dm_pulldown = 0;
    USB_WRAP.otg_conf = conf;
  }
#endif

  dwc2->dctl &= ~DCTL_SDIS;
}

void dcd_disconnect(uint8_t rhport) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

#if defined(TUP_USBIP_DWC2_ESP32) && !TU_CHECK_MCU(OPT_MCU_ESP32S31)
  // S31 is excluded at compile time (no USB_WRAP peripheral).
  // On P4, the HS PHY (port 1) must not touch USB_WRAP which belongs to the FS PHY.
  if (rhport == 0) {
    usb_wrap_otg_conf_reg_t conf = USB_WRAP.otg_conf;
    conf.pad_pull_override = 1;
    conf.dp_pullup = 0;
    conf.dp_pulldown = 1;
    conf.dm_pullup = 0;
    conf.dm_pulldown = 1;
    USB_WRAP.otg_conf = conf;
  }
#endif

  dwc2->dctl |= DCTL_SDIS;
}

// Be advised: audio, video and possibly other iso-ep classes use dcd_sof_enable() to enable/disable its corresponding ISR on purpose!
void dcd_sof_enable(uint8_t rhport, bool en) {
  (void) rhport;
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

  usbd_spin_lock(false);
  _dcd_data.sof_en = en;

  if (en) {
    dwc2->gintsts = GINTSTS_SOF;
    dwc2->gintmsk |= GINTMSK_SOFM;
  } else {
    dwc2->gintmsk &= ~GINTMSK_SOFM;
  }
  usbd_spin_unlock(false);
}

/*------------------------------------------------------------------*/
/* DCD Endpoint port
 *------------------------------------------------------------------*/

bool dcd_edpt_open(uint8_t rhport, tusb_desc_endpoint_t const* desc_edpt) {
  TU_ASSERT(dfifo_alloc(rhport, desc_edpt->bEndpointAddress, tu_edpt_packet_size(desc_edpt),
                       desc_edpt->bmAttributes.xfer));
  edpt_activate(rhport, desc_edpt);
  return true;
}

// Close all non-control endpoints, cancel all pending transfers if any.
void dcd_edpt_close_all(uint8_t rhport) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  uint8_t const ep_count = _dwc2_controller[rhport].ep_count;

  usbd_spin_lock(false);

  // Disable non-control interrupt
  dwc2->daintmsk = (1 << DAINTMSK_OEPM_Pos) | (1 << DAINTMSK_IEPM_Pos);
  dwc2->diepempmsk = 0;

  for (uint8_t n = 1; n < ep_count; n++) {
    for (uint8_t d = 0; d < 2; d++) {
      dwc2_dep_t* dep = &dwc2->ep[d][n];
      if (edpt_is_enabled(dep)) {
        dep->ctl |= EPCTL_SNAK | EPCTL_EPDIS;
      } else if (d == 0 && !dfifo_tx_exists(n)) {
        // No TX FIFO, so never enabled and never disabled above; deactivate it as edpt_disable() does
        dep->ctl &= ~EPCTL_USBAEP;
      }
      xfer_status[n][1-d].max_size = 0;
    }
  }

  dfifo_flush_tx(dwc2, 0x10); // all tx fifo
  dfifo_flush_rx(dwc2);
  dfifo_device_init(rhport); // re-init dfifo

  usbd_spin_unlock(false);
}

bool dcd_edpt_iso_alloc(uint8_t rhport, uint8_t ep_addr, uint16_t largest_packet_size) {
  TU_ASSERT(dfifo_alloc(rhport, ep_addr, largest_packet_size, TUSB_XFER_ISOCHRONOUS));
  return true;
}

bool dcd_edpt_iso_activate(uint8_t rhport,  tusb_desc_endpoint_t const * p_endpoint_desc) {
  // Disable EP to clear potential incomplete transfers
  edpt_disable(rhport, p_endpoint_desc->bEndpointAddress, false, false);
  edpt_activate(rhport, p_endpoint_desc);
  return true;
}

bool dcd_edpt0_setup_begin(uint8_t rhport, uint8_t setup_tagid) {
  usbd_spin_lock(false);
  _dcd_data.setup_served_tagid = setup_tagid;
  const bool current = !ep0_superseded(DWC2_REG(rhport));
  usbd_spin_unlock(false);
  return current;
}

bool dcd_edpt_xfer(uint8_t rhport, uint8_t ep_addr, uint8_t* buffer, uint16_t total_bytes, bool is_isr) {
  (void) is_isr;
  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);
  xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, dir);
  bool ret;

  usbd_spin_lock(is_isr);

  if (xfer->max_size == 0 || (dir == TUSB_DIR_IN && !dfifo_tx_exists(epnum))) {
    ret = false;  // Endpoint is closed or has no TX FIFO
  } else if (epnum == 0 && ep0_superseded(DWC2_REG(rhport))) {
    ret = true; // dropped, not refused: the newer SETUP resets EP0 in usbd
  } else {
    xfer->buffer = buffer;
    xfer->ff = NULL;
    xfer->total_len = total_bytes;
    xfer->iso_retry = xfer->interval; // Reset ISO retry counter to interval value

    // EP0 can only handle one packet
    if (epnum == 0) {
      _dcd_data.ep0_pending[dir] = total_bytes;
    }

    // Schedule packets to be sent within interrupt
    edpt_schedule_packets(rhport, epnum, dir);
    ret = true;
  }

  usbd_spin_unlock(is_isr);

  return ret;
}

// The number of bytes has to be given explicitly to allow more flexible control of how many
// bytes should be written and second to keep the return value free to give back a boolean
// success message. If total_bytes is too big, the FIFO will copy only what is available
// into the USB buffer!
bool dcd_edpt_xfer_fifo(uint8_t rhport, uint8_t ep_addr, tu_fifo_t* ff, uint16_t total_bytes, bool is_isr) {
  (void) is_isr;
  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);
  xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, dir);
  bool ret;

#if CFG_TUD_DWC2_DMA_ENABLE
  // Slave mode only: Buffer DMA needs a linear buffer, a NULL one would make the core DMA to address 0 (AHB error)
  TU_ASSERT(!dma_device_enabled(DWC2_REG(rhport)));
#endif

  usbd_spin_lock(is_isr);

  if (xfer->max_size == 0 || (dir == TUSB_DIR_IN && !dfifo_tx_exists(epnum))) {
    ret = false;  // Endpoint is closed or has no TX FIFO
  } else {
    xfer->buffer = NULL;
    xfer->ff = ff;
    xfer->total_len = total_bytes;
    xfer->iso_retry = xfer->interval; // Reset ISO retry counter to interval value

    // Schedule packets to be sent within interrupt
    edpt_schedule_packets(rhport, epnum, dir);
    ret = true;
  }

  usbd_spin_unlock(is_isr);

  return ret;
}

void dcd_edpt_stall(uint8_t rhport, uint8_t ep_addr) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  if (tu_edpt_number(ep_addr) != 0) {
    edpt_disable(rhport, ep_addr, true, false);
    return;
  }

  usbd_spin_lock(false);
  if (!ep0_superseded(dwc2)) { // a stall for an abandoned control transfer must not stall the newer one
    edpt_disable(rhport, ep_addr, true, false);
    if (dma_device_enabled(dwc2)) {
      dma_setup_prepare(rhport, 0); // prepare to receive the next SETUP
    }
  }
  usbd_spin_unlock(false);
}

void dcd_edpt_clear_stall(uint8_t rhport, uint8_t ep_addr) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  uint8_t const epnum = tu_edpt_number(ep_addr);
  uint8_t const dir = tu_edpt_dir(ep_addr);
  dwc2_dep_t* dep = &dwc2->ep[dir == TUSB_DIR_IN ? 0 : 1][epnum];

  // Clear stall and reset data toggle
  dep->ctl &= ~EPCTL_STALL;;
  dep->ctl |= EPCTL_SD0PID_SEVNFRM;
}

//--------------------------------------------------------------------
// Interrupt Handler
//--------------------------------------------------------------------

// 7.4.1 Initialization on USB Reset
// Must be called from critical section
static void handle_bus_reset(uint8_t rhport) {
  dwc2_regs_t *dwc2 = DWC2_REG(rhport);
  const uint8_t ep_count =  dwc2_ep_count(dwc2);

  dwc2->diepempmsk = 0;
  tu_memclr(xfer_status, sizeof(xfer_status));

  _dcd_data.ep0_pending[TUSB_DIR_OUT] = 0;
  _dcd_data.ep0_pending[TUSB_DIR_IN] = 0;
  _dcd_data.sof_en = false;
  _dcd_data.setup_rcv_tagid++; // a reset supersedes any control transfer usbd is still on

  // 1. NAK for all OUT endpoints
  for (uint8_t n = 0; n < ep_count; n++) {
    dwc2->epout[n].doepctl |= DOEPCTL_SNAK;
  }

  // Disable all IN endpoints
  for (uint8_t n = 0; n < ep_count; n++) {
    dwc2_dep_t* dep = &dwc2->epin[n];
    if (edpt_is_enabled(dep)) {
      dep->diepctl |= DIEPCTL_SNAK | DIEPCTL_EPDIS;
    }
  }

  // 2. Set up interrupt mask for EP0
  dwc2->daintmsk = TU_BIT(DAINTMSK_OEPM_Pos) | TU_BIT(DAINTMSK_IEPM_Pos);
  dwc2->doepmsk = DOEPMSK_STUPM | DOEPMSK_XFRCM;
  dwc2->diepmsk = DIEPMSK_TOM | DIEPMSK_XFRCM;

  // 4. Set up DFIFO
  dfifo_flush_tx(dwc2, 0x10); // all tx fifo
  dfifo_flush_rx(dwc2);
  dfifo_device_init(rhport);

  // 5. Reset device address
  dwc2_dcfg_t dcfg = {.value = dwc2->dcfg};
  dcfg.address = 0;
  dwc2->dcfg = dcfg.value;

  pti_configure(dwc2); // No operation if !CFG_TUD_DWC2_PTI_ENABLE

  // 6. Configure maximum packet size for EP0
  uint8_t mps = 0;
  switch (CFG_TUD_ENDPOINT0_SIZE) {
    case 8: mps = 3; break;
    case 16: mps = 2; break;
    case 32: mps = 1; break;
    case 64: mps = 0; break;
    default: mps = 0; break;
  }

  dwc2->epin[0].ctl &= ~DIEPCTL0_MPSIZ_Msk;
  dwc2->epout[0].ctl &= ~DOEPCTL0_MPSIZ_Msk;
  dwc2->epin[0].ctl |= mps << DIEPCTL0_MPSIZ_Pos;
  dwc2->epout[0].ctl |= mps << DOEPCTL0_MPSIZ_Pos;

  xfer_status[0][TUSB_DIR_OUT].max_size = CFG_TUD_ENDPOINT0_SIZE;
  xfer_status[0][TUSB_DIR_IN].max_size = CFG_TUD_ENDPOINT0_SIZE;

  uint32_t gintmsk = GINTMSK_OTGINT | GINTMSK_IEPINT;
  // PTI carries missed ISOC IN data to the next frame; IncompISOCIN must stay masked
  if (!pti_device_enabled(dwc2)) {
    gintmsk |= GINTMSK_IISOIXFRM;
  }
  if(dma_device_enabled(dwc2)) {
    #if DWC2_SETUP_GUARD_ENABLE
    // Do not rely on Setup Phase Done to detect a SETUP DMA rewind: the same short-packet erratum can suppress it
    dwc2->doepmsk |= DOEPMSK_B2BSTUP;
    #endif
    gintmsk |= GINTMSK_OEPINT;
    dma_setup_prepare(rhport, 0);
  } else {
    dwc2->epout[0].doeptsiz |= (3 << DOEPTSIZ_STUPCNT_Pos);
  }

  dwc2->gintmsk |= gintmsk;
}

static void handle_enum_done(uint8_t rhport) {
  dwc2_regs_t *dwc2 = DWC2_REG(rhport);
  const dwc2_dsts_t dsts = {.value = dwc2->dsts};
  tusb_speed_t speed;
  switch (dsts.enum_speed) {
    case DCFG_SPEED_HIGH:
      speed = TUSB_SPEED_HIGH;
    break;

    case DCFG_SPEED_LOW:
      speed = TUSB_SPEED_LOW;
    break;

    case DCFG_SPEED_FULL_30_60MHZ:
    case DCFG_SPEED_FULL_48MHZ:
    default:
      speed = TUSB_SPEED_FULL;
    break;
  }

  // TODO must update GUSBCFG_TRDT according to link speed
  dcd_event_bus_reset(rhport, speed, true);
}

#if 0
TU_ATTR_ALWAYS_INLINE static inline void print_doepint(uint32_t doepint) {
  const char* str[] = {
    "XFRC", "DIS", "AHBERR", "SETUP_DONE",
    "ORXED", "STATUS_RX", "SETUP_B2B", "RSV7",
    "OPERR", "BNA", "RSV10", "ISODROP",
    "BBLERR", "NAK", "NYET", "SETUP_RX"
  };

  for(uint32_t i=0; i<TU_ARRAY_SIZE(str); i++) {
    if (doepint & TU_BIT(i)) {
      TU_LOG1("%s ", str[i]);
    }
  }
  TU_LOG1("\r\n");
}
#endif

#if CFG_TUD_DWC2_SLAVE_ENABLE
static uint16_t epin_write_tx_fifo(dwc2_regs_t *dwc2, uint8_t epnum) {
  dwc2_dep_t *const epin = &dwc2->ep[0][epnum];
  xfer_ctl_t *const xfer = XFER_CTL_BASE(epnum, TUSB_DIR_IN);

  dwc2_ep_tsize_t tsiz           = {.value = epin->tsiz};
  const uint16_t  remain_packets = tsiz.packet_count;

  uint16_t total_bytes_written = 0;
  // Process every single packet (only whole packets can be written to fifo)
  for (uint16_t i = 0; i < remain_packets; i++) {
    tsiz.value                  = epin->tsiz;
    const uint16_t remain_bytes = (uint16_t)tsiz.xfer_size;
    const uint16_t xact_bytes   = tu_min16(remain_bytes, xfer->max_size);

    // Check if dtxfsts has enough space available
    if (xact_bytes > ((epin->dtxfsts & DTXFSTS_INEPTFSAV_Msk) << 2)) {
      break;
    }

    // Push packet to Tx-FIFO
    volatile uint32_t *tx_fifo = dwc2->fifo[epnum];
    // #if, not if (CFG_TUD_EDPT_XFER_FIFO && ...): clang's -Wunreachable-code rejects the constant-false branch
  #if CFG_TUD_EDPT_XFER_FIFO
    if (xfer->ff) {
      tu_hwfifo_write_from_fifo(tx_fifo, xfer->ff, xact_bytes, NULL);
    } else
  #endif
    {
      tu_hwfifo_write(tx_fifo, xfer->buffer, xact_bytes, NULL);
      xfer->buffer += xact_bytes;
    }
    total_bytes_written += xact_bytes;
  }
  return total_bytes_written;
}

// Process shared receive FIFO, this interrupt is only used in Slave mode
static void handle_rxflvl_irq(uint8_t rhport) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const volatile uint32_t* rx_fifo = dwc2->fifo[0];

  // DWC2 v3.10a (e.g. STM32L476) emits an extra EP0 RX_COMPLETE that is NOT a real OUT data transfer completion, in two
  // situations - each flagged by a DOEPINT bit set on that word:
  // - DOEPINT.STPKTRX (Setup Packet Received): pushed between SETUP_RX and SETUP_DONE of every control transfer.
  // - DOEPINT.STSPHSRX (Status Phase Received for control write): pushed after the OUT data stage when the host
  //   starts the IN status phase.
  // Both are dropped in the RX_COMPLETE case below, clearing the flag (W1C) so a latched STSPHSRX
  // does not block the core from emitting the next SETUP_DONE. usbd still processes the real OUT data
  // and queues the IN status ZLP itself - the core does not auto-complete the control-write status.
  const bool quirk_v310a = (dwc2->gsnpsid == DWC2_CORE_REV_3_10a);

  // Pop control word off FIFO
  const dwc2_grxstsp_t grxstsp = {.value = dwc2->grxstsp};
  const uint8_t packet_status = grxstsp.packet_status;
  const uint8_t epnum = grxstsp.ep_ch_num;

  dwc2_dep_t* epout = &dwc2->epout[epnum];

  switch (packet_status) {
    case GRXSTS_PKTSTS_GLOBAL_OUT_NAK:
      // Global OUT NAK: do nothing
      break;

    case GRXSTS_PKTSTS_SETUP_RX: {
      // Setup packet received
      ep0_supersede();
      uint32_t * setup = (uint32_t*)(uintptr_t) setup_buffer_data;
      // We can receive up to three setup packets in succession, but only the last one is valid.
      setup[0] = (*rx_fifo);
      setup[1] = (*rx_fifo);
      break;
    }

    case GRXSTS_PKTSTS_SETUP_DONE: {
      // Pop this word causes the Setup interrupt
      epout->doeptsiz |= (3 << DOEPTSIZ_STUPCNT_Pos);
      epout->doepint = DOEPINT_SETUP | DOEPINT_STPKTRX; // Clear SETUP interrupt, required for core to re-write this control word
      if (edpt_is_enabled(&dwc2->epin[0])) {
        edpt_disable(rhport, 0x80, false, true);
      }
      dcd_event_setup_received_tagid(rhport, setup_buffer_data, _dcd_data.setup_rcv_tagid, true);
      break;
    }

    case GRXSTS_PKTSTS_RX_DATA: {
      // Out packet received
      const uint16_t byte_count = grxstsp.byte_count;
      xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, TUSB_DIR_OUT);

      if (byte_count != 0) {
        // Read packet off RxFIFO. The core takes a full packet whatever the transfer has left: keep what fits, drain
        // the rest
        const uint16_t xact_len = tu_min16(byte_count, xfer->rx_remaining);
        if (xact_len > 0) {
        #if CFG_TUD_EDPT_XFER_FIFO
          if (xfer->ff != NULL) {
            tu_hwfifo_read_to_fifo(rx_fifo, xfer->ff, xact_len, NULL);
          } else
        #endif
          {
            tu_hwfifo_read(rx_fifo, xfer->buffer, xact_len, NULL);
            xfer->buffer += xact_len;
          }
          xfer->rx_remaining -= xact_len;
        }
        for (uint16_t count = (uint16_t) tu_round_up(xact_len, sizeof(uint32_t)); count < byte_count;
             count += sizeof(uint32_t)) {
          (void) *rx_fifo;
        }
      }

      // short packet (including ZLP when byte_count == 0) ends the transfer: report what was stored, not
      // total_len - XFRSIZ, which wraps on a packet longer than the transfer has left. EP0 also never armed its pending
      // bytes
      if (byte_count < xfer->max_size) {
        xfer->total_len -= xfer->rx_remaining;
        if (epnum == 0) {
          xfer->total_len -= _dcd_data.ep0_pending[TUSB_DIR_OUT];
          _dcd_data.ep0_pending[TUSB_DIR_OUT] = 0;
        }
      }
      break;
    }

    case GRXSTS_PKTSTS_RX_COMPLETE: {
      // Pop this word causes the xfer complete interrupt
      const uint32_t doepint = epout->doepint;
      epout->doepint = DOEPINT_XFRC;

      // v3.10a quirk (see top of function): the extra RX_COMPLETE flagged with Setup Packet Received (STPKTRX) or
      // Status Phase Received for control write (STSPHSRX) is not a real OUT completion. Drop it
      if (quirk_v310a) {
        if (doepint & (DOEPINT_STPKTRX | DOEPINT_STSPHSRX)) {
          epout->doepint = DOEPINT_STPKTRX | DOEPINT_STSPHSRX;
          break;
        }
      }

      xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, TUSB_DIR_OUT);
      if (epnum == 0 && _dcd_data.ep0_pending[TUSB_DIR_OUT] > 0) {
        // EP0 can only handle one packet, schedule another packet to be received.
        edpt_schedule_packets(rhport, 0, TUSB_DIR_OUT);
      } else {
        dcd_event_xfer_complete(rhport, epnum, xfer->total_len, XFER_RESULT_SUCCESS, true);
      }
      break;
    }

    default: break; // nothing to do
  }
}

static void handle_epin_slave(uint8_t rhport, uint8_t epnum, dwc2_diepint_t diepint_bm) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  dwc2_dep_t* epin = &dwc2->epin[epnum];
  xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, TUSB_DIR_IN);

  if (diepint_bm.xfer_complete) {
    if ((epnum == 0) && (0 != _dcd_data.ep0_pending[TUSB_DIR_IN])) {
      // EP0 can only handle one packet. Schedule another packet to be transmitted.
      usbd_spin_lock(true);
      if (!ep0_superseded(dwc2)) {
        edpt_schedule_packets(rhport, epnum, TUSB_DIR_IN);
      }
      usbd_spin_unlock(true);
    } else {
      dcd_event_xfer_complete(rhport, epnum | TUSB_DIR_IN_MASK, xfer->total_len, XFER_RESULT_SUCCESS, true);
    }
  }

  // TX FIFO empty bit is read-only. It will only be cleared by hardware when written bytes is more than
  // - 64 bytes or
  // - Half/Empty of TX FIFO size (configured by GAHBCFG.TXFELVL)
  if (diepint_bm.txfifo_empty && tu_bit_test(dwc2->diepempmsk, epnum)) {
    // No interleaving with another core's TX FIFO write (Programming Guide v4.20a 1.1.2.1); also guards tsiz vs re-arm
    usbd_spin_lock(true);
    epin_write_tx_fifo(dwc2, epnum);

    // Turn off TXFE if all bytes are written
    dwc2_ep_tsize_t tsiz = {.value = epin->tsiz};
    if (tsiz.xfer_size == 0) {
      dwc2->diepempmsk &= ~(1u << epnum);
    }
    usbd_spin_unlock(true);
  }
}
#endif

#if CFG_TUD_DWC2_DMA_ENABLE
static void handle_epout_dma(uint8_t rhport, uint8_t epnum, dwc2_doepint_t doepint_bm) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

  dwc2_dep_t* epout0 = &dwc2->epout[0];

  #if DWC2_SETUP_GUARD_ENABLE
  // Check on Back2BackSETup itself because a malformed SETUP can suppress the later Setup Phase Done interrupt,
  // and keep Setup Phase Done as a fallback for an already-latched rewind
  if (epnum == 0 && (doepint_bm.setup_b2b || doepint_bm.setup_phase_done) && dma_setup_rewound(dwc2)) {
    dma_setup_error(rhport);
    return;
  }
  #endif

  if (doepint_bm.setup_phase_done) {
    // Cleanup previous pending EP0 IN transfer if any
    dwc2_dep_t* epin0 = &dwc2->epin[0];
    if (edpt_is_enabled(epin0)) {
      edpt_disable(rhport, 0x80, false, true);
    }
    // a new SETUP aborts any in-progress control transfer: drop leftover EP0 chunking state so a
    // stale latched completion cannot re-arm from it
    _dcd_data.ep0_pending[TUSB_DIR_OUT] = 0;
    _dcd_data.ep0_pending[TUSB_DIR_IN] = 0;

    dcd_dcache_invalidate(_dcd_usbbuf.setup_buffer, sizeof(_dcd_usbbuf.setup_buffer));

    // DOEPDMA0 has advanced past the last received SETUP packet; back up one packet to the latest valid one
    // (Programming Guide v4.20a section 9.1.2.1: "DOEPDMAn-8 provides the pointer to the last valid SETUP data")
    tusb_control_request_t *setup_packet = (tusb_control_request_t *) (uintptr_t) (epout0->doepdma - sizeof(tusb_control_request_t));
    dcd_event_setup_received_tagid(rhport, (uint8_t*)setup_packet, _dcd_data.setup_rcv_tagid, true);

    // Prepare EP0 for next setup, unless this one has an OUT data stage: that enables EP0 OUT on its own buffer.
    // With an IN data stage, a SETUP that abandons it would else stay in the RX FIFO (Programming Guide v4.20a
    // 9.1.2.1). Cores up to 3.00a are left out, as in ST's HAL (PCD_EP_OutSetupPacket_int): they keep that SETUP in the
    // FIFO too (XMC4500 manual 16.10.2.1), but enabling EP0 OUT here is not verified on them.
    if (setup_packet->wLength == 0) {
      dma_setup_prepare(rhport, 0);
    } else if (setup_packet->bmRequestType_bit.direction == TUSB_DIR_IN && dwc2->gsnpsid > DWC2_CORE_REV_3_00a) {
      dma_setup_prepare(rhport, 1);
    }
    return;
  }

  // OUT XFER complete
  if (doepint_bm.xfer_complete) {
    // only handle data skip if it is setup or status related
    // Normal OUT transfer complete
    if (!doepint_bm.status_phase_rx && !doepint_bm.setup_packet_rx) {
      xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, TUSB_DIR_OUT);
      dwc2_dep_t* epout = &dwc2->epout[epnum];

#if CFG_TUD_DWC2_PTI_ENABLE
      // PTI: XferCompl can mean a dropped ISOC OUT packet (CRC/RxFIFO), not a good payload
      if (doepint_bm.iso_packet_drop) {
        const dwc2_depctl_t depctl = {.value = epout->doepctl};
        if (depctl.type == DEPCTL_EPTYPE_ISOCHRONOUS) {
          dcd_event_xfer_complete(rhport, epnum, 0, XFER_RESULT_FAILED, true);
          return;
        }
      }
#endif

      if ((epnum == 0) && _dcd_data.ep0_pending[TUSB_DIR_OUT]) {
        // EP0 can only handle one packet: invalidate and advance past the received bytes, then
        // schedule the next.
        if (xfer->buffer != NULL) {
          dcd_dcache_invalidate(xfer->buffer, CFG_TUD_ENDPOINT0_SIZE);
          xfer->buffer += CFG_TUD_ENDPOINT0_SIZE;
        }
        edpt_schedule_packets(rhport, epnum, TUSB_DIR_OUT);
      } else {
        // determine actual received bytes
        const dwc2_ep_tsize_t tsiz = {.value = epout->tsiz};
        const uint16_t remain = tsiz.xfer_size;
        xfer->total_len -= remain;

        // EP0 invalidates only this (final) chunk's DMA-written bytes: DOEPDMA "is incremented on
        // every AHB transaction" (databook 7.1.83), i.e. it points past the last word written.
        // Read it before dma_setup_prepare() re-targets it at the setup buffer. A zero-length xfer was armed
        // at the setup buffer instead (edpt_schedule_packets), nothing to invalidate
        uint16_t inval_len = xfer->total_len;
        if (epnum == 0 && xfer->total_len != 0) {
          inval_len = (uint16_t)(epout->doepdma - (uintptr_t)xfer->buffer);
        }

        // prepare EP0 for next setup
        if(epnum == 0) {
          dma_setup_prepare(rhport, 0);
        }

        dcd_dcache_invalidate(xfer->buffer, inval_len);
        dcd_event_xfer_complete(rhport, epnum, xfer->total_len, XFER_RESULT_SUCCESS, true);
      }
    }
  }
}

static void handle_epin_dma(uint8_t rhport, uint8_t epnum, dwc2_diepint_t diepint_bm) {
  xfer_ctl_t* xfer = XFER_CTL_BASE(epnum, TUSB_DIR_IN);

  if (diepint_bm.xfer_complete) {
    if ((epnum == 0) && _dcd_data.ep0_pending[TUSB_DIR_IN]) {
      // EP0 can only handle one packet: advance past the sent bytes, then schedule the next.
      if (xfer->buffer != NULL) {
        xfer->buffer += CFG_TUD_ENDPOINT0_SIZE;
      }
      usbd_spin_lock(true);
      if (!ep0_superseded(DWC2_REG(rhport))) {
        edpt_schedule_packets(rhport, epnum, TUSB_DIR_IN);
      }
      usbd_spin_unlock(true);
    } else {
      dcd_event_xfer_complete(rhport, epnum | TUSB_DIR_IN_MASK, xfer->total_len, XFER_RESULT_SUCCESS, true);
    }
  }
}
#endif

static void handle_ep_irq(uint8_t rhport, uint8_t dir) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const bool is_dma = dma_device_enabled(dwc2);
  const uint8_t ep_count = dwc2_ep_count(dwc2);
  const uint8_t daint_offset = (dir == TUSB_DIR_IN) ? DAINT_IEPINT_Pos : DAINT_OEPINT_Pos;
  dwc2_dep_t* ep_base = &dwc2->ep[dir == TUSB_DIR_IN ? 0 : 1][0];

  // DAINT for a given EP clears when DEPINTx is cleared.
  // EPINT will be cleared when DAINT bits are cleared.
  for (uint8_t epnum = 0; epnum < ep_count; epnum++) {
    if (tu_bit_test(dwc2->daint,daint_offset + epnum)) {
      dwc2_dep_t* epout = &ep_base[epnum];
      union {
        uint32_t value;
        dwc2_diepint_t diepint_bm;
        dwc2_doepint_t doepint_bm;
      } intr;
      intr.value = epout->intr;

      if (is_dma && dir == TUSB_DIR_OUT && epnum == 0 && (intr.value & DOEPINT_SETUP_ANY)) {
        ep0_supersede(); // before the clear, which hides this SETUP from ep0_superseded()
      }
      epout->intr = intr.value; // Clear interrupt //-V::2584::{otg_int}

      if (is_dma) {
        #if CFG_TUD_DWC2_DMA_ENABLE
        if (dir == TUSB_DIR_IN) {
          handle_epin_dma(rhport, epnum, intr.diepint_bm);
        } else {
          handle_epout_dma(rhport, epnum, intr.doepint_bm);
          #if DWC2_SETUP_GUARD_ENABLE
          if (_dcd_data.setup_dma_recovery_pending) {
            return; // stale completions must not reach usbd before the core is reset
          }
          #endif
        }
        #endif
      } else {
        #if CFG_TUD_DWC2_SLAVE_ENABLE
        if (dir == TUSB_DIR_IN) {
          handle_epin_slave(rhport, epnum, intr.diepint_bm);
        } else {
          // epout is handled in handle_rxflvl_irq
        }
        #endif
      }
    }
  }
}

static void handle_incomplete_iso_in(uint8_t rhport) {
  dwc2_regs_t      *dwc2    = DWC2_REG(rhport);
  const dwc2_dsts_t dsts    = {.value = dwc2->dsts};
  const uint32_t    odd_now = dsts.frame_number & 1u;

  // Loop over all IN endpoints
  const uint8_t ep_count = dwc2_ep_count(dwc2);
  for (uint8_t epnum = 0; epnum < ep_count; epnum++) {
    dwc2_dep_t   *epin   = &dwc2->epin[epnum];
    dwc2_depctl_t depctl = {.value = epin->diepctl};
    // Read DSTS and DIEPCTLn for all isochronous endpoints. If the current EP is enabled and the read value of
    // DSTS.SOFFN is the targeted uframe number for this EP, then this EP has an incomplete transfer.
    if (depctl.enable && depctl.type == DEPCTL_EPTYPE_ISOCHRONOUS && depctl.dpid_iso_odd == odd_now) {
      xfer_ctl_t *xfer = XFER_CTL_BASE(epnum, TUSB_DIR_IN);
      if (xfer->iso_retry > 0) {
        xfer->iso_retry--;
        // Restart ISO transfer: re-write DMA address, TSIZ, and CTL
        #if CFG_TUD_DWC2_DMA_ENABLE
        if (dma_device_enabled(dwc2)) {
          epin->diepdma = (uintptr_t) xfer->buffer;
        }
        #endif
        dwc2_ep_tsize_t deptsiz = {.value = 0};
        deptsiz.xfer_size       = xfer->total_len;
        deptsiz.packet_count    = tu_div_ceil(xfer->total_len, xfer->max_size);
        epin->tsiz              = deptsiz.value;

        if (odd_now) {
          depctl.set_data0_iso_even = 1;
        } else {
          depctl.set_data1_iso_odd = 1;
        }
        epin->diepctl = depctl.value;
      } else {
        // too many retries, give up, but keep endpoint activated
        edpt_disable(rhport, epnum | TUSB_DIR_IN_MASK, false, true);
        epin->diepctl |= DIEPCTL_USBAEP;
        dcd_event_xfer_complete(rhport, epnum | TUSB_DIR_IN_MASK, 0, XFER_RESULT_FAILED, true);
      }
    }
  }
}

/* Interrupt Hierarchy
                 DIEPINT  DIEPINT
                    \       /
                     \     /
                      DAINT
                     /     \
                    /       \
     GINTSTS:    OEPInt    IEPInt | USBReset | EnumDone | USBSusp | WkUpInt | OTGInt | SOF | RXFLVL

  Note: when OTG_MULTI_PROC_INTRPT = 1, Device Each endpoint interrupt deachint/deachmsk/diepeachmsk/doepeachmsk
  are combined to generate dedicated interrupt line for each endpoint.
 */
void dcd_int_handler(uint8_t rhport) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);
  const uint32_t gintmask = dwc2->gintmsk;
  const uint32_t gintsts = dwc2->gintsts & gintmask;

  if (gintsts & GINTSTS_USBRST) {
    // USBRST is start of reset.
    dwc2->gintsts = GINTSTS_USBRST;

    usbd_spin_lock(true);
    handle_bus_reset(rhport);
    usbd_spin_unlock(true);
  }

  if (gintsts & GINTSTS_ENUMDNE) {
    // ENUMDNE is the end of reset where speed of the link is detected
    dwc2->gintsts = GINTSTS_ENUMDNE;
    // There may be a pending suspend event, so we clear it first
    dwc2->gintsts = GINTSTS_USBSUSP;
    usbd_spin_lock(true);
    dwc2->gintmsk |= GINTMSK_USBSUSPM;
    usbd_spin_unlock(true);
    handle_enum_done(rhport);
  }

  if (gintsts & GINTSTS_USBSUSP) {
    dwc2->gintsts = GINTSTS_USBSUSP;
    // A pending suspend interrupt can outlive the bus suspend condition.
    if (dwc2->dsts & DSTS_SUSPSTS) {
      usbd_spin_lock(true);
      dwc2->gintmsk &= ~GINTMSK_USBSUSPM;
      usbd_spin_unlock(true);
      dcd_event_bus_signal(rhport, DCD_EVENT_SUSPEND, true);
    }
  }

  if (gintsts & GINTSTS_WKUINT) {
    dwc2->gintsts = GINTSTS_WKUINT;
    usbd_spin_lock(true);
    dwc2->gintmsk |= GINTMSK_USBSUSPM;
    usbd_spin_unlock(true);
    dcd_event_bus_signal(rhport, DCD_EVENT_RESUME, true);
  }

  // TODO check GINTSTS_DISCINT for disconnect detection
  // if(int_status & GINTSTS_DISCINT)

  if (gintsts & GINTSTS_OTGINT) {
    // OTG INT bit is read-only
    const uint32_t otg_int = dwc2->gotgint;

    if (otg_int & GOTGINT_SEDET) {
      usbd_spin_lock(true);
      dwc2->gintmsk &= ~GINTMSK_OTGINT;
      usbd_spin_unlock(true);
      dcd_event_bus_signal(rhport, DCD_EVENT_UNPLUGGED, true);
    }

    dwc2->gotgint = otg_int;
  }

  if(gintsts & GINTSTS_SOF && dwc2->gintmsk & GINTMSK_SOFM) {
    dwc2->gintsts = GINTSTS_SOF;
    usbd_spin_lock(true);
    dwc2->gintmsk |= GINTMSK_USBSUSPM;
    const uint32_t frame = (dwc2->dsts & DSTS_FNSOF) >> DSTS_FNSOF_Pos;

    // Disable SOF interrupt if SOF was not explicitly enabled since SOF was used for remote wakeup detection
    if (!_dcd_data.sof_en) {
      dwc2->gintmsk &= ~GINTMSK_SOFM;
    }
    usbd_spin_unlock(true);

    dcd_event_sof(rhport, frame, true);
  }

  // IN endpoint interrupt handling.
  if (gintsts & GINTSTS_IEPINT) {
    // IEPINT bit read-only, clear using DIEPINTn
    handle_ep_irq(rhport, TUSB_DIR_IN);
  }

#if CFG_TUD_DWC2_SLAVE_ENABLE
  // RxFIFO non-empty interrupt handling.
  if (gintsts & GINTSTS_RXFLVL) {
    // RXFLVL bit is read-only
    usbd_spin_lock(true);
    dwc2->gintmsk &= ~GINTMSK_RXFLVLM; // disable RXFLVL interrupt while reading
    usbd_spin_unlock(true);

    do {
      handle_rxflvl_irq(rhport); // read all packets
    } while(dwc2->gintsts & GINTSTS_RXFLVL);

    usbd_spin_lock(true);
    dwc2->gintmsk |= GINTMSK_RXFLVLM;
    usbd_spin_unlock(true);
  }
#endif

#if CFG_TUD_DWC2_DMA_ENABLE
  // OUT endpoint interrupt handling.
  if (gintsts & GINTSTS_OEPINT) {
    // OEPINT is read-only, clear using DOEPINTn
    handle_ep_irq(rhport, TUSB_DIR_OUT);
  }

  #if DWC2_SETUP_GUARD_ENABLE
  if (_dcd_data.setup_dma_recovery_pending) {
    return; // core is reset by the deferred recovery
  }
  #endif
#endif

  // Incomplete isochronous IN transfer interrupt handling (masked when PTI is enabled).
  if (gintsts & GINTSTS_IISOIXFR) {
    dwc2->gintsts = GINTSTS_IISOIXFR;
    if (!pti_device_enabled(dwc2)) {
      handle_incomplete_iso_in(rhport);
    }
  }
}

#if CFG_TUD_TEST_MODE
void dcd_enter_test_mode(uint8_t rhport, tusb_feature_test_mode_t test_selector) {
  dwc2_regs_t* dwc2 = DWC2_REG(rhport);

  // Enable the test mode
  dwc2->dctl = (dwc2->dctl & ~DCTL_TCTL_Msk) | (((uint8_t) test_selector) << DCTL_TCTL_Pos);
}
#endif

#endif
