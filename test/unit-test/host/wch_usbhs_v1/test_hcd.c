// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"

// Software scheduling/DMA fixture; does not emulate wire timing or W1C writes.
static struct {
  uint8_t CONTROL, HOST_CTRL, INT_EN, DEV_AD;
  uint16_t FRAME_NO;
  uint8_t SPEED_TYPE, MIS_ST, INT_FG, INT_ST;
  uint16_t RX_LEN;
  uint32_t HOST_EP_CONFIG, HOST_EP_TYPE, HOST_RX_DMA, HOST_TX_DMA;
  uint16_t HOST_RX_MAX_LEN, HOST_TX_LEN, HOST_SPLIT_DATA;
  uint8_t HOST_EP_PID, HOST_RX_CTRL, HOST_TX_CTRL;
} regs;
static TU_ATTR_ALIGNED(4) uint8_t buffer[4096];
static uintptr_t dma_address(void const *ptr);
#define USBHS_DMA_ADDRESS(ptr) dma_address(ptr)
#define USBHSH (&regs)
#define USBHS_IRQn 0
#define NVIC_EnableIRQ(irq) ((void)(irq))
#define NVIC_DisableIRQ(irq) ((void)(irq))
#if CFG_TUH_HUB && TUH_OPT_HIGH_SPEED
static uint32_t irq_state;
static unsigned irq_depth, pair_polls;
static bool pair_ready;
static uint8_t pair_advance;
static bool pair_sof;
static uint32_t irq_save(void);
static void irq_restore(uint32_t state);
static bool split_ready(void);
#define USBHS_IRQ_SAVE() irq_save()
#define USBHS_IRQ_RESTORE(state) irq_restore(state)
#define USBHS_SPLIT_DONE() split_ready()
#endif
#include "portable/wch/usbhs_v1/hcd_wch_usbhs_v1.c"

static tuh_bus_info_t buses[128];
static hcd_event_t event;
static unsigned events;
static int8_t active_at_event;
#if CFG_TUH_HUB && TUH_OPT_HIGH_SPEED
static bool multi_tt;
bool hub_tt_multi(uint8_t hub_addr) { (void)hub_addr; return multi_tt; }
#endif

// Map fixture objects to 32-bit DMA register values and back.
static uintptr_t dma_address(void const *ptr) {
  uintptr_t const addr = (uintptr_t)ptr;
  if (addr >= (uintptr_t)buffer && addr < (uintptr_t)buffer + sizeof(buffer)) {
    return 0x20000000u + addr - (uintptr_t)buffer;
  }
  if (addr >= (uintptr_t)&_hcd && addr < (uintptr_t)&_hcd + sizeof(_hcd)) {
    return 0x20010000u + addr - (uintptr_t)&_hcd;
  }
  return addr;
}
static void *dma_pointer(uint32_t addr) {
  if (addr >= 0x20010000u) {
    assert(addr - 0x20010000u < sizeof(_hcd));
    return (uint8_t *)&_hcd + addr - 0x20010000u;
  }
  assert(addr >= 0x20000000u && addr - 0x20000000u < sizeof(buffer));
  return buffer + addr - 0x20000000u;
}
#if CFG_TUH_HUB && TUH_OPT_HIGH_SPEED
static uint32_t irq_save(void) {
  uint32_t const old = irq_state;
  irq_state &= ~0x88u;
  assert(irq_depth++ == 0);
  if (pair_advance) {
    regs.FRAME_NO = (regs.FRAME_NO & USBHS_FRAME_NO_NUM_MASK) |
                    ((uint16_t)pair_advance << USBHS_FRAME_NO_MICROFRAME_SHIFT);
    if (pair_sof) {
      regs.MIS_ST |= USBHS_SOF_PRES;
    }
    pair_advance = false;
  }
  return old;
}
static void irq_restore(uint32_t state) {
  assert(irq_depth-- == 1);
  irq_state = state;
}
static bool split_ready(void) {
  assert(irq_depth == 1 && !(irq_state & 0x88));
  assert(regs.HOST_EP_PID == 0x80 && regs.HOST_TX_CTRL == USBHS_UH_T_DATA_NO);
  pair_polls++;
  return pair_ready;
}
#endif
// No hub control/defer mocks: every matrix variant must link without them.
bool tuh_bus_info_get(uint8_t addr, tuh_bus_info_t *bus) { *bus = buses[addr]; return true; }
void tusb_time_delay_ms_api(uint32_t ms) { (void)ms; }
void hcd_event_handler(hcd_event_t const *e, bool in_isr) {
  (void)in_isr;
  event = *e;
  active_at_event = _hcd.active;
  events++;
}
static void reset(tusb_speed_t speed) {
  memset(&_hcd, 0, sizeof(_hcd));
  memset(&regs, 0, sizeof(regs));
  memset(buses, 0, sizeof(buses));
  memset(buffer, 0xa5, sizeof(buffer));
  _hcd.active = _hcd.last = -1;
#if CFG_TUH_HUB && TUH_OPT_HIGH_SPEED
  _hcd.split_owner = -1;
  multi_tt = false;
  irq_state = 0x1088;
  irq_depth = pair_polls = 0;
  pair_ready = true;
  pair_advance = pair_sof = false;
#endif
  _hcd.attached = true;
  _hcd.root_speed = speed;
  regs.MIS_ST = USBHS_SIE_FREE | USBHS_ATTACH;
  events = 0;
  active_at_event = -1;
  for (unsigned i = 0; i < TU_ARRAY_SIZE(buses); i++) { buses[i].speed = speed; }
}
static bool open_ep(uint8_t addr, uint8_t endpoint, uint8_t type, uint16_t mps, uint8_t interval) {
  tusb_desc_endpoint_t d = { .bLength = sizeof(d), .bDescriptorType = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = endpoint, .bmAttributes = { .xfer = type },
    .wMaxPacketSize = mps, .bInterval = interval };
  return hcd_edpt_open(0, addr, &d);
}
static void tick(uint32_t uf) {
  uint16_t const raw = (uint16_t)uf & 0x3fff;
  regs.FRAME_NO = (uint16_t)((raw >> 3) | ((raw & 7) << 13));
  regs.INT_FG = USBHS_HST_SOF_FLAG;
  hcd_int_handler(0, true);
}
static void done(uint8_t status, uint16_t received) {
  assert(_hcd.active >= 0);
  regs.INT_ST = status;
  regs.RX_LEN = received;
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  hcd_int_handler(0, true);
}
static void receive(uint8_t value, uint16_t len) {
  assert(len <= regs.HOST_RX_MAX_LEN);
  memset(dma_pointer(regs.HOST_RX_DMA), value, len);
}
static void test_dma_and_round_robin(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 512, 0));
  assert(open_ep(2, 1, TUSB_XFER_BULK, 512, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 516));
  assert(regs.HOST_RX_DMA == dma_address(buffer) && regs.HOST_RX_MAX_LEN == 512);
  assert(hcd_edpt_xfer(0, 2, 1, buffer + 1025, 8)); // TX has no4-byte requirement
  receive(0x21, 512);
  done(USBHS_TOGGLE_OK | 3, 512);
  assert(regs.DEV_AD == 2 && regs.HOST_TX_DMA == dma_address(buffer + 1025));
  done(USBHS_PID_ACK, 0);
  assert(regs.DEV_AD == 1 && regs.HOST_RX_DMA == dma_address(buffer + 512));
  // The next packet must already be launched when the completion event is posted.
  assert(active_at_event >= 0 && &_hcd.ep[active_at_event] == ep_find(1, 0x81));
  assert(regs.HOST_RX_MAX_LEN == 4);
  receive(0x22, 4);
  done(USBHS_TOGGLE_OK | 0xb, 4);
  assert(events == 2 && event.xfer_complete.len == 516);
  assert(buffer[511] == 0x21 && buffer[512] == 0x22 && buffer[516] == 0xa5);

  reset(TUSB_SPEED_FULL);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 3, 1));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 3));
  receive(7, 3); done(USBHS_TOGGLE_OK | 3, 3);
  assert(event.xfer_complete.len == 3 && buffer[3] == 0xa5);
}
static void test_rx_dma_alignment_refusal(void) {
  // HOST_RX_DMA truncates the low 2 bits, so a second IN packet at buffer + mps would corrupt
  // data when mps is not a multiple of 4: refuse the multi-packet IN, keep the rest working.
  reset(TUSB_SPEED_FULL);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 6, 1));
  assert(!hcd_edpt_xfer(0, 1, 0x81, buffer, 12));
  assert(!ep_find(1, 0x81)->pending && _hcd.active == -1);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 6)); // one packet at the aligned buffer start
  receive(7, 6); done(USBHS_TOGGLE_OK | 3, 6);
  assert(event.xfer_complete.len == 6 && buffer[6] == 0xa5);

  assert(open_ep(1, 1, TUSB_XFER_INTERRUPT, 6, 1));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 12)); // OUT: TX address needs no alignment
  assert(hcd_edpt_abort_xfer(0, 1, 1));

  // A non-compliant EP0 size reaches the same path through the control IN data stage.
  assert(open_ep(0, 0, TUSB_XFER_CONTROL, 10, 0));
  assert(!hcd_edpt_xfer(0, 0, 0x80, buffer, 18));
  assert(hcd_edpt_xfer(0, 0, 0x80, buffer, 10));
  assert(hcd_edpt_abort_xfer(0, 0, 0x80));
}
static void test_native_ping_and_rx_failure(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 1, TUSB_XFER_BULK, 512, 0));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 1024));
  done(USBHS_PID_NYET, 0);
  assert(ep_find(1, 1)->done == 512 && regs.HOST_EP_PID >> 4 == USBHS_PID_PING);
  assert(regs.HOST_TX_CTRL & USBHS_UH_T_DATA_NO);
  done(USBHS_PID_ACK, 0);
  assert(regs.HOST_EP_PID >> 4 == USBHS_PID_OUT && regs.HOST_TX_DMA == dma_address(buffer + 512));
  done(USBHS_PID_ACK, 0);
  assert(events == 1 && event.xfer_complete.len == 1024);
  assert(open_ep(2, 0x81, TUSB_XFER_BULK, 512, 0));
  assert(hcd_edpt_xfer(0, 2, 0x81, buffer, 4));
  assert(regs.HOST_RX_MAX_LEN == 4);
  done(USBHS_TOGGLE_OK | 3, 5); // reported overrun must not clamp-and-succeed
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_FAILED && event.xfer_complete.len == 0);
  // Hardware truncation/RX_LEN semantics are a capture question, not emulated here.
}

static void test_setup_zlp_cancel(void) {
  reset(TUSB_SPEED_FULL);
  assert(open_ep(0, 0, TUSB_XFER_CONTROL, 64, 0));
  uint8_t setup[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
  assert(hcd_setup_send(0, 0, setup));
  setup[1] = 0;
  assert(((uint8_t *)dma_pointer(regs.HOST_TX_DMA))[1] == 6);
  assert(regs.HOST_TX_LEN == 8);
  done(USBHS_PID_ACK, 0);
  assert(hcd_edpt_xfer(0, 0, 0x80, buffer, 18));
  assert(regs.HOST_RX_MAX_LEN == 18);
  receive(0x42, 18); done(USBHS_TOGGLE_OK | 0xb, 18);
  assert(buffer[18] == 0xa5 && event.xfer_complete.len == 18);
  assert(hcd_edpt_xfer(0, 0, 0, NULL, 0));
  assert(regs.HOST_TX_LEN == 0 && dma_pointer(regs.HOST_TX_DMA) == ep_find(0, 0)->setup);
  done(USBHS_PID_ACK, 0);
  assert(open_ep(1, 1, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 64));
  regs.INT_FG = 0;
  unsigned const count = events;
  assert(hcd_edpt_abort_xfer(0, 1, 1) && _hcd.active == -1 && events == count);
  hcd_device_close(0, 0);
  assert(ep_find(1, 1) && !ep_find(0, 0));
}
static void test_native_iso(tusb_speed_t speed) {
  reset(speed);
  uint16_t const mps = speed == TUSB_SPEED_HIGH ? 1024 : 1023;
  uint32_t const interval = speed == TUSB_SPEED_HIGH ? 2 : 16;
  assert(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, mps, 2));
  assert(ep_find(1, 0x81)->interval == interval);
  assert(!open_ep(1, 0x82, TUSB_XFER_ISOCHRONOUS, 1024 | 0x800, 1));
  assert(open_ep(1, 0x82, TUSB_XFER_ISOCHRONOUS, mps, 17));
  assert(ep_find(1, 0x82)->interval == (speed == TUSB_SPEED_HIGH ? 1u : 8u) << 15);
  assert(hcd_edpt_close(0, 1, 0x82));
  assert(!hcd_edpt_xfer(0, 1, 0x81, buffer, mps + 1));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, mps));
  assert(regs.HOST_EP_TYPE == USBHS_ENDP_RX_ISO && regs.HOST_RX_CTRL == USBHS_UH_R_RES_NO);
  assert(regs.HOST_RX_MAX_LEN == mps);
  receive(0x66, mps); done(USBHS_TOGGLE_OK | 3, mps);
  assert(event.xfer_complete.result == XFER_RESULT_SUCCESS && event.xfer_complete.len == mps);
  assert(!ep_find(1, 0x81)->toggle && buffer[mps] == 0xa5);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  assert(_hcd.active == -1); // no second transaction in the service interval
  tick(interval);
  done(USBHS_PID_NAK, 0);
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_FAILED && _hcd.active == -1);
  assert(!ep_find(1, 0x81)->ping && !ep_find(1, 0x81)->toggle);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  tick(2 * interval);
  done(0xb, 8); // unverified alternate-PID DMA retention is not accepted
  assert(events == 3 && event.xfer_complete.result == XFER_RESULT_FAILED);

  assert(open_ep(2, 1, TUSB_XFER_ISOCHRONOUS, mps, 1));
  assert(hcd_edpt_xfer(0, 2, 1, buffer + 1, mps));
  assert(regs.HOST_EP_TYPE == USBHS_ENDP_TX_ISO && regs.HOST_TX_CTRL == USBHS_UH_T_RES_NO);
  assert(regs.HOST_TX_LEN == mps && !(regs.HOST_TX_CTRL & USBHS_UH_T_DATA_NO));
  done(USBHS_TOGGLE_OK | 0x13, 0); // synchronous OUT retains the preceding RX status
  assert(event.xfer_complete.len == mps && event.xfer_complete.result == XFER_RESULT_SUCCESS);
  assert(hcd_edpt_xfer(0, 2, 1, NULL, 0));
  tick(2 * interval + (speed == TUSB_SPEED_HIGH ? 1 : 8));
  assert(regs.HOST_TX_LEN == 0 && !(regs.HOST_TX_CTRL & USBHS_UH_T_DATA_NO));
  done(USBHS_TOGGLE_OK | 0x1b, 0);
  assert(event.xfer_complete.result == XFER_RESULT_SUCCESS && !ep_find(2, 1)->toggle);
}
static void test_iso_cancel_interval(tusb_speed_t speed) {
  reset(speed);
  uint32_t const interval = speed == TUSB_SPEED_HIGH ? 1 : 8;
  assert(open_ep(1, 1, TUSB_XFER_ISOCHRONOUS, 64, 1));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 8));
  regs.INT_FG = 0;
  assert(hcd_edpt_abort_xfer(0, 1, 1));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 8));
  assert(_hcd.active == -1); // cancelling a launched packet does not refund its slot
  tick(interval);
  assert(_hcd.active >= 0);
  done(0, 0);

  reset(speed);
  assert(open_ep(1, 1, TUSB_XFER_ISOCHRONOUS, 64, 1));
  assert(open_ep(2, 1, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 2, 1, buffer, 8));
  assert(hcd_edpt_xfer(0, 1, 1, buffer + 64, 8));
  assert(hcd_edpt_abort_xfer(0, 1, 1)); // queued ISO was never launched
  done(USBHS_PID_ACK, 0);
  assert(hcd_edpt_xfer(0, 1, 1, buffer + 64, 8));
  assert(_hcd.active >= 0 && regs.DEV_AD == 1);
  done(0, 0);
}

static void test_interrupt_cancel_interval(tusb_speed_t speed) {
  reset(speed);
  uint32_t const interval = speed == TUSB_SPEED_HIGH ? 4 : 16;
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, speed == TUSB_SPEED_HIGH ? 3 : 2));
  hcd_ep_t *ep = ep_find(1, 0x81);
  assert(ep->interval == interval);
  tick(8);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8) && _hcd.active >= 0);
  // The poll already returned data when the abort stops it: the re-arm waits for the next interval.
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  regs.INT_ST = USBHS_TOGGLE_OK | 3;
  assert(hcd_edpt_abort_xfer(0, 1, 0x81) && ep->toggle);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  assert(_hcd.active == -1 && ep->due == 8 + interval);
  tick(8 + interval - 1);
  assert(_hcd.active == -1);
  tick(8 + interval);
  assert(_hcd.active >= 0 && (regs.HOST_RX_CTRL & USBHS_UH_R_TOG_1));
  receive(0x61, 8); done(USBHS_TOGGLE_OK | 0xb, 8);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_SUCCESS && event.xfer_complete.len == 8);
}

static void test_iso_completion_at_boundary(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 1, TUSB_XFER_ISOCHRONOUS, 64, 1));
  tick(5);
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 8));
  assert(_hcd.active_started == 5);
  // Launch read the physical counter after software time was sampled. A fast
  // completion must not replace the reserved deadline with that stale time.
  _hcd.now = _hcd.frame_raw = 4;
  done(0, 0);
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 8));
  assert(_hcd.now == 5 && _hcd.active == -1 && ep_find(1, 1)->due == 6);
  tick(6);
  assert(_hcd.active >= 0);
}

static void test_iso_missing_completion(void) {
  reset(TUSB_SPEED_FULL);
  assert(open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 1023, 1));
  assert(open_ep(2, 1, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 1023));
  assert(hcd_edpt_xfer(0, 2, 1, buffer + 2048, 64));
  tick(8);
  assert(events == 0 && regs.DEV_AD == 1);
  tick(16);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED && event.xfer_complete.len == 0);
  assert(regs.DEV_AD == 2 && !ep_find(1, 0x81)->pending);
  done(USBHS_PID_ACK, 0);
  assert(events == 2);
}

static void test_root_port(void) {
  reset(TUSB_SPEED_FULL);
  _hcd.attached = false;
  tusb_rhport_init_t const init = { .role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO };
  assert(hcd_init(0, &init));
  assert(regs.CONTROL == (USBHS_HOST_MODE | host_speed_bits(TUSB_SPEED_AUTO) | USBHS_INT_BUSY_EN | USBHS_DMA_EN));
  assert(regs.INT_EN == (USBHS_DETECT_EN | USBHS_TRANSFER_EN | USBHS_SOF_ACT_EN));
  assert(regs.HOST_EP_CONFIG == (USBHS_HOST_TX_EN | USBHS_HOST_RX_EN) && regs.HOST_CTRL == USBHS_PHY_SUSPENDM);
  // A device already attached at init produces no DETECT edge: report it from init.
  assert(events == 1 && event.event_id == HCD_EVENT_DEVICE_ATTACH);
  assert(_hcd.active == -1 && hcd_port_speed_get(0) == TUSB_SPEED_FULL && hcd_port_connect_status(0));
  regs.INT_FG = 0;

  hcd_port_reset(0);
  assert(_hcd.resetting && regs.DEV_AD == 0 && regs.HOST_CTRL == (USBHS_PHY_SUSPENDM | USBHS_SEND_BUS_RESET));
  regs.MIS_ST &= (uint8_t)~USBHS_ATTACH; // line state during reset is not a detach
  regs.INT_FG = USBHS_DETECT_FLAG;
  hcd_int_handler(0, true);
  assert(events == 1 && _hcd.attached);
  regs.MIS_ST |= USBHS_ATTACH;
  regs.SPEED_TYPE = USBHS_SPEED_TYPE_HIGH;
  hcd_port_reset_end(0);
  assert(!_hcd.resetting && hcd_port_speed_get(0) == TUSB_SPEED_HIGH && events == 1);
  assert(regs.HOST_CTRL == (USBHS_PHY_SUSPENDM | USBHS_SEND_SOF_EN));
  regs.INT_FG = 0;
  tick(16);
  assert(hcd_frame_number(0) == 2);

  hcd_port_reset(0);
  regs.SPEED_TYPE = USBHS_SPEED_TYPE_LOW;
  hcd_port_reset_end(0);
  assert(hcd_port_speed_get(0) == TUSB_SPEED_LOW);
  hcd_port_reset(0);
  regs.SPEED_TYPE = USBHS_SPEED_TYPE_FULL;
  regs.MIS_ST &= (uint8_t)~USBHS_ATTACH; // gone during reset: no SOF, report the removal
  hcd_port_reset_end(0);
  assert(hcd_port_speed_get(0) == TUSB_SPEED_FULL && regs.HOST_CTRL == USBHS_PHY_SUSPENDM);
  assert(events == 2 && event.event_id == HCD_EVENT_DEVICE_REMOVE);

  // Detach with a transaction in flight: stop it, report no transfer, only the removal.
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 512, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 512) && _hcd.active >= 0);
  regs.MIS_ST &= (uint8_t)~USBHS_ATTACH;
  regs.INT_FG = USBHS_DETECT_FLAG;
  hcd_int_handler(0, true);
  assert(events == 1 && event.event_id == HCD_EVENT_DEVICE_REMOVE);
  assert(_hcd.active == -1 && regs.HOST_EP_PID == 0 && !ep_find(1, 0x81)->pending);
  regs.MIS_ST |= USBHS_ATTACH;
  regs.INT_FG = USBHS_DETECT_FLAG;
  hcd_int_handler(0, true);
  assert(events == 2 && event.event_id == HCD_EVENT_DEVICE_ATTACH && _hcd.active == -1);
  regs.INT_FG = 0;

  assert(!hcd_configure(0, 0, NULL));
  assert(hcd_deinit(0) && regs.INT_EN == 0 && regs.CONTROL == (USBHS_FORCE_RST | USBHS_ALL_CLR));
}

static void test_native_nak_stall_error(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 1, TUSB_XFER_BULK, 512, 0));
  hcd_ep_t *out = ep_find(1, 1);
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 512) && regs.HOST_EP_PID >> 4 == USBHS_PID_OUT);
  done(USBHS_PID_NAK, 0); // high-speed bulk OUT NAK: continue with PING
  assert(regs.HOST_EP_PID >> 4 == USBHS_PID_PING && out->ping);
  done(USBHS_PID_NAK, 0);
  assert(regs.HOST_EP_PID >> 4 == USBHS_PID_PING);
  done(USBHS_PID_NAK, 0); // third NAK in this frame: wait for the next one
  assert(_hcd.active == -1 && out->due == 8);
  tick(8);
  assert(regs.HOST_EP_PID >> 4 == USBHS_PID_PING);
  done(USBHS_PID_ACK, 0);
  assert(regs.HOST_EP_PID >> 4 == USBHS_PID_OUT && !out->ping);
  done(USBHS_PID_STALL, 0);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_STALLED && event.xfer_complete.len == 0);

  // No handshake: retry in the next frame, fail after three in a row.
  assert(open_ep(1, 0x82, TUSB_XFER_BULK, 512, 0));
  hcd_ep_t *in = ep_find(1, 0x82);
  assert(hcd_edpt_xfer(0, 1, 0x82, buffer, 512));
  done(0, 0);
  assert(_hcd.active == -1 && in->errors == 1 && in->due == 16);
  tick(16); done(0, 0);
  assert(in->errors == 2 && in->due == 24);
  tick(24); done(0, 0);
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_FAILED && !in->pending);

  // Interrupt: NAK and errors keep the polling interval, NAK clears the error count.
  reset(TUSB_SPEED_FULL);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 2));
  hcd_ep_t *irq = ep_find(1, 0x81);
  assert(irq->interval == 16 && hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  done(USBHS_PID_NAK, 0);
  assert(_hcd.active == -1 && irq->due == 16 && !irq->ping && irq->naks == 0);
  tick(16); done(0, 0);
  assert(_hcd.active == -1 && irq->errors == 1 && irq->due == 32);
  tick(32); done(USBHS_PID_NAK, 0);
  assert(irq->errors == 0 && irq->pending && events == 0);
}

static void test_abort_completed_packet(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 1, TUSB_XFER_BULK, 512, 0));
  hcd_ep_t *out = ep_find(1, 1);
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 1024));
  // The packet finished with NYET before the ISR ran: keep its toggle and the PING state.
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  regs.INT_ST = USBHS_PID_NYET;
  assert(hcd_edpt_abort_xfer(0, 1, 1));
  assert(events == 0 && _hcd.active == -1 && out->toggle && out->ping && !out->pending);
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 512) && regs.HOST_EP_PID >> 4 == USBHS_PID_PING);
  done(USBHS_PID_ACK, 0);
  assert(regs.HOST_EP_PID >> 4 == USBHS_PID_OUT && (regs.HOST_TX_CTRL & USBHS_UH_T_TOG_1));
  // A NAKed packet was not accepted: the toggle stays.
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  regs.INT_ST = USBHS_PID_NAK;
  assert(hcd_edpt_abort_xfer(0, 1, 1) && out->toggle);

  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 512, 0));
  hcd_ep_t *in = ep_find(1, 0x81);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 512));
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  regs.INT_ST = USBHS_TOGGLE_OK | 3;
  assert(hcd_edpt_abort_xfer(0, 1, 0x81) && in->toggle && events == 0);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 512));
  regs.INT_FG = 0; // still on the wire: nothing to keep
  assert(hcd_edpt_abort_xfer(0, 1, 0x81) && in->toggle && events == 0);
}

static void test_busy_and_device_close(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 0, TUSB_XFER_CONTROL, 64, 0));
  uint8_t const setup[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
  assert(hcd_setup_send(0, 1, setup));
  assert(!hcd_setup_send(0, 1, setup));                // control pipe busy
  assert(!open_ep(1, 0, TUSB_XFER_CONTROL, 64, 0));      // a busy pipe cannot be reopened
  assert(open_ep(2, 0x81, TUSB_XFER_BULK, 512, 0));
  assert(hcd_edpt_xfer(0, 2, 0x81, buffer, 512) && regs.DEV_AD == 1);
  hcd_device_close(0, 1); // SETUP in flight: stop it and move on
  assert(!ep_find(1, 0) && events == 0 && _hcd.active >= 0 && regs.DEV_AD == 2);
  receive(0x11, 512); done(USBHS_TOGGLE_OK | 3, 512);
  assert(events == 1 && event.dev_addr == 2 && event.xfer_complete.result == XFER_RESULT_SUCCESS);
}

static void test_sof_guard_and_stale_transfer(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 512, 0));
  regs.MIS_ST |= USBHS_SOF_PRES;
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 512) && _hcd.active == -1); // SOF goes first
  regs.MIS_ST &= (uint8_t)~USBHS_SOF_PRES;
  tick(1);
  assert(_hcd.active >= 0);
  receive(0x12, 512); done(USBHS_TOGGLE_OK | 3, 512);
  assert(events == 1);
  // A TRANSFER flag with nothing launched is consumed without a completion.
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  hcd_int_handler(0, true);
  assert(events == 1 && _hcd.active == -1 && regs.HOST_EP_PID == 0);
}
#if CFG_TUH_HUB && TUH_OPT_HIGH_SPEED
static void child(uint8_t addr) { buses[addr].speed = TUSB_SPEED_FULL; buses[addr].hub_addr = 5; buses[addr].hub_port = 1; }
static void test_split_dma_and_cancel(void) {
  reset(TUSB_SPEED_HIGH);
  child(0); child(1);
  assert(open_ep(5, 0, TUSB_XFER_CONTROL, 64, 0));
  assert(open_ep(0, 0, TUSB_XFER_CONTROL, 64, 0));
  assert(open_ep(2, 0x83, TUSB_XFER_BULK, 512, 0));
  hcd_device_close(0, 0); assert(ep_find(5, 0) && ep_find(2, 0x83));
  assert(!open_ep(1, 0x81, TUSB_XFER_ISOCHRONOUS, 64, 1));
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(open_ep(2, 1, TUSB_XFER_BULK, 512, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 18));
  assert(irq_state == 0x1088 && irq_depth == 0 && pair_polls == 1);
  done(USBHS_PID_ACK, 0);
  assert(hcd_edpt_xfer(0, 2, 1, buffer + 512, 8)); done(USBHS_PID_ACK, 0);
  tick(2);
  assert(regs.HOST_EP_TYPE == USBHS_ENDP_RX_ISO && regs.HOST_RX_MAX_LEN == 18);
  done(USBHS_PID_NYET, 0); tick(3);
  receive(0x32, 18); done(USBHS_TOGGLE_OK | 3, 18);
  assert(events == 2 && event.xfer_complete.len == 18 && buffer[18] == 0xa5);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 18)); done(USBHS_PID_ACK, 0); tick(5);
  regs.INT_FG = 0;
  assert(hcd_edpt_abort_xfer(0, 1, 0x81));
  assert(_hcd.active == -1 && _hcd.split_owner == -1 && !ep_find(1, 0x81)->pending);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 18));
  assert(hcd_edpt_close(0, 1, 0x81));
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0)); // no global TT quarantine
  hcd_device_close(0, 5);
  assert(!ep_find(5, 0) && !ep_find(1, 0x81) && ep_find(2, 0x83));
}
static void test_split_periodic_and_watchdog(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 1));
  tick(8);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8)); done(0, 0);
  tick(10); done(USBHS_PID_NYET, 0);
  tick(11); done(USBHS_PID_MDATA, 4);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED && event.xfer_complete.len == 0);
  assert(ep_find(1, 0x81)->split_phase == SPLIT_IDLE && ep_find(1, 0x81)->due == 16);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  tick(16); done(0, 0);
  tick(18); done(0xb, 8); // TT already ACKed an abandoned DATA0: discard DATA1.
  assert(events == 1 && ep_find(1, 0x81)->pending);
  tick(24); done(0, 0);
  tick(26); receive(0x42, 8); done(USBHS_TOGGLE_OK | 3, 8);
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_SUCCESS);

  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64)); done(USBHS_PID_ACK, 0);
  tick(2); _hcd.active_started = _hcd.now + 1;
  split_maintenance(true); assert(ep_find(1, 0x81)->errors == 0);
  tick(4); assert(ep_find(1, 0x81)->errors == 0);
  tick(5); tick(7); tick(9);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED && _hcd.split_owner == -1);
  assert(_hcd.active == -1); // no control requests/deferred work linked into HCD
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
}
static void test_split_rearm_after_errors(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 1));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  for (unsigned frame = 1; frame <= 3; frame++) {
    tick(frame * 8); done(0, 0);
    tick(frame * 8 + 2); done(USBHS_PID_ERR, 0);
  }
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  tick(32); done(0, 0);
  tick(34); receive(0x51, 8); done(USBHS_TOGGLE_OK | 3, 8);
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_SUCCESS);

  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64)); done(USBHS_PID_ACK, 0);
  tick(2); done(USBHS_PID_NYET, 0);
  tick(256); // Nonperiodic TT watchdog.
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64));

  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 1, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 8)); done(USBHS_PID_ACK, 0);
  tick(2); regs.INT_FG = 0;
  assert(hcd_edpt_abort_xfer(0, 1, 1));
  assert(!hcd_edpt_xfer(0, 1, 1, buffer, 8)); // OUT still requires toggle recovery.
  assert(hcd_edpt_clear_stall(0, 1, 1));
  assert(hcd_edpt_xfer(0, 1, 1, buffer, 8));
}
static void test_split_deferred_scheduler(void) {
  for (unsigned sof = 0; sof < 2; sof++) {
    reset(TUSB_SPEED_HIGH); child(1);
    assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 1));
    assert(open_ep(2, 1, TUSB_XFER_BULK, 512, 0));
    _hcd.resetting = true; // Queue both before the scheduler runs.
    tick(8);
    assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
    assert(hcd_edpt_xfer(0, 2, 1, buffer + 64, 8));
    _hcd.resetting = false;
    pair_advance = true;
    pair_sof = sof != 0;
    engine_kick(); // The frame counter advances between selection and SPLIT launch.
    assert(pair_polls == 0 && ep_find(1, 0x81)->split_phase == SPLIT_IDLE);
    if (sof) {
      assert(_hcd.active == -1); // SOF must precede every other transaction.
    } else {
      assert(_hcd.active >= 0 && regs.DEV_AD == 2);
      done(USBHS_PID_ACK, 0);
      assert(events == 1 && ep_find(1, 0x81)->pending);
    }
  }
}
static void test_split_periodic_capacity(void) {
  reset(TUSB_SPEED_HIGH); child(1); child(2);
  // Each 64-byte FS interrupt reserves 63us including maximum TT think time.
  // Four independent microframe budgets on this TT, regardless of interval.
  for (uint8_t i = 1; i <= 4; i++) {
    assert(open_ep(1, 0x80 | i, TUSB_XFER_INTERRUPT, 64, 1));
    assert(ep_find(1, 0x80 | i)->split_slot == i - 1);
  }
  buses[2].hub_port = 2; // Another port of a single-TT hub still shares the budget.
  assert(!open_ep(2, 0x81, TUSB_XFER_INTERRUPT, 64, 1));
  assert(open_ep(2, 0x81, TUSB_XFER_INTERRUPT, 8, 1)); // Small reports can share a microframe.
  buses[2].hub_addr = 6; // An independent TT has its own full budget.
  assert(open_ep(2, 0x82, TUSB_XFER_INTERRUPT, 64, 1));
  assert(ep_find(2, 0x82)->split_slot == 0);
  assert(hcd_edpt_close(0, 1, 0x81));
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 64, 3));
  assert(ep_find(1, 0x81)->interval == 24); // Preserve bInterval, including non-powers of two.

  reset(TUSB_SPEED_HIGH); child(1); child(2);
  multi_tt = true;
  buses[2].hub_port = 2;
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 64, 1));
  assert(open_ep(2, 0x81, TUSB_XFER_INTERRUPT, 64, 1));
  assert(ep_find(1, 0x81)->split_slot == 0 && ep_find(2, 0x81)->split_slot == 0);
}

static void test_split_multiple_periodic(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  for (uint8_t i = 1; i <= 3; i++) {
    assert(open_ep(1, 0x80 | i, TUSB_XFER_INTERRUPT, 64, 1));
    assert(hcd_edpt_xfer(0, 1, 0x80 | i, buffer + 64 * i, 64));
  }
  assert(open_ep(2, 1, TUSB_XFER_BULK, 512, 0));
  for (unsigned frame = 1; frame <= 3; frame++) {
    for (unsigned uf = 0; uf <= 4; uf++) {
      tick(frame * 8 + uf);
      while (_hcd.active >= 0) {
        hcd_ep_t *ep = &_hcd.ep[_hcd.active];
        assert(ep->daddr == 1);
        if (ep->split_phase == SPLIT_START) {
          assert(uf == ep->split_slot);
          done(0, 0);
        } else {
          assert(uf == ep->split_slot + 2u);
          uint8_t const addr = ep->ep_addr;
          uint8_t *const data = ep->buffer;
          receive(addr, 64);
          done(USBHS_TOGGLE_OK | (ep->toggle ? 0xb : 3), 64);
          assert(hcd_edpt_xfer(0, 1, addr, data, 64));
        }
      }
    }
    assert(events == frame * 4 - 1); // Three periodic completions per frame.
    assert(hcd_edpt_xfer(0, 2, 1, buffer + 1024, 512));
    assert(regs.DEV_AD == 2); done(USBHS_PID_ACK, 0);
  }
}

static void test_split_completion_order(bool boundary) {
  reset(TUSB_SPEED_HIGH); child(1); child(2);
  for (uint8_t i = 1; i <= 5; i++) {
    assert(open_ep(1, 0x80 | i, TUSB_XFER_INTERRUPT, 8, 1));
  }
  // EP1 and EP5 share SS0. Round-robin would choose EP5 first at CS time.
  assert(ep_find(1, 0x81)->split_slot == 0 && ep_find(1, 0x85)->split_slot == 0);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  assert(hcd_edpt_xfer(0, 1, 0x85, buffer + 64, 8));
  tick(8); assert(regs.HOST_EP_PID == 0x91); done(0, 0);
  assert(regs.HOST_EP_PID == 0x95); done(0, 0);
  _hcd.last = 0;
  tick(10); assert(regs.HOST_EP_PID == 0x91);
  done(0, 0); // Transport error must retry before the later matching CS.
  assert(regs.HOST_EP_PID == 0x91);
  if (boundary) {
    pair_advance = 3;
  }
  done(USBHS_PID_NYET, 0); // NYET may yield until the next CS microframe.
  if (boundary) {
    assert(_hcd.now == 11 && regs.HOST_EP_PID == 0x91);
    receive(1, 8); done(USBHS_TOGGLE_OK | 3, 8);
    assert(regs.HOST_EP_PID == 0x95);
    receive(5, 8); done(USBHS_TOGGLE_OK | 3, 8);
    assert(events == 2);
    return;
  }
  assert(regs.HOST_EP_PID == 0x95);
  done(USBHS_PID_NYET, 0);
  _hcd.last = 0;
  tick(11); assert(regs.HOST_EP_PID == 0x91);
  receive(1, 8); done(USBHS_TOGGLE_OK | 3, 8);
  assert(regs.HOST_EP_PID == 0x95);
  receive(5, 8); done(USBHS_TOGGLE_OK | 3, 8);
  assert(events == 2);
}

static void test_split_cancel_peer(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 64, 1));
  assert(open_ep(1, 0x82, TUSB_XFER_INTERRUPT, 64, 1));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
  assert(hcd_edpt_xfer(0, 1, 0x82, buffer + 64, 64));
  tick(8); done(0, 0);
  tick(9); done(0, 0);
  assert(hcd_edpt_abort_xfer(0, 1, 0x81));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
  assert(ep_find(1, 0x81)->due == 16);
  assert(hcd_edpt_close(0, 1, 0x81));
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 64, 1));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
  assert(ep_find(1, 0x81)->due == 16 && _hcd.active == -1);
  tick(11); assert(regs.HOST_EP_PID == 0x92);
  receive(2, 64); done(USBHS_TOGGLE_OK | 3, 64);
  assert(events == 1 && event.xfer_complete.ep_addr == 0x82);
  tick(16); assert(regs.HOST_EP_PID == 0x91); done(0, 0);
  tick(18); receive(1, 64); done(USBHS_TOGGLE_OK | 3, 64);
  assert(events == 2);
}

static void test_split_open_frame_offset(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  // Port reset can rebase the hardware counter independently of monotonic time.
  _hcd.now = 6;
  for (uint8_t i = 1; i <= 4; i++) {
    assert(open_ep(1, 0x80 | i, TUSB_XFER_INTERRUPT, 64, 1));
    assert(hcd_edpt_xfer(0, 1, 0x80 | i, buffer + 64 * i, 64));
  }
  tick(2); assert(_hcd.active == -1);
  tick(3); assert(_hcd.active == -1);
  tick(8); assert(regs.HOST_EP_PID == 0x91);
}

static void test_split_start_nak_and_errors(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  hcd_ep_t *ep = ep_find(1, 0x81);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64) && ep->split_phase == SPLIT_START);
  done(USBHS_PID_NAK, 0); // TT buffer busy: issue the SS again now
  assert(_hcd.active >= 0 && ep->split_phase == SPLIT_START);
  done(USBHS_PID_NAK, 0);
  done(USBHS_PID_NAK, 0); // third NAK in this frame
  assert(_hcd.active == -1 && ep->split_phase == SPLIT_IDLE && ep->due == 8 && _hcd.split_owner == -1);
  tick(8);
  assert(_hcd.active >= 0 && ep->split_phase == SPLIT_START);
  done(0, 0); // SS transport error: repeat the same SS, keep TT ownership
  assert(_hcd.active == -1 && ep->split_phase == SPLIT_START && ep->errors == 1 && ep->due == 9);
  assert(_hcd.split_owner == (int8_t)(ep - _hcd.ep));
  tick(9); done(0, 0);
  tick(10); done(0, 0);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(!ep->toggle_unknown && _hcd.split_owner == -1 && ep->split_phase == SPLIT_IDLE);
}

static void test_split_complete_nak_stall_babble(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  hcd_ep_t *ep = ep_find(1, 0x81);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64)); done(USBHS_PID_ACK, 0);
  tick(2);
  assert(_hcd.active >= 0 && ep->split_phase == SPLIT_COMPLETE);
  done(USBHS_PID_NAK, 0); // the device NAKed behind the TT: start over with a new SS
  assert(_hcd.active >= 0 && ep->split_phase == SPLIT_START && ep->split_start == 2);
  done(USBHS_PID_ACK, 0);
  tick(4); done(USBHS_PID_STALL, 0);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_STALLED);
  assert(_hcd.split_owner == -1 && !ep->toggle_unknown);

  assert(hcd_edpt_clear_stall(0, 1, 0x81));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64)); done(USBHS_PID_ACK, 0);
  tick(6);
  done(USBHS_TOGGLE_OK | 3, 65); // longer than wMaxPacketSize
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_FAILED && !ep->toggle);
  assert(_hcd.split_owner == -1);
}

static void test_split_periodic_windows(void) {
  // Interrupt SS OUT carries the data and has no handshake; its CS is a bare token.
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 2, TUSB_XFER_INTERRUPT, 8, 1));
  tick(8);
  assert(hcd_edpt_xfer(0, 1, 2, buffer, 8));
  assert(regs.HOST_EP_PID == 0x12 && regs.HOST_TX_LEN == 8 && (regs.HOST_TX_CTRL & USBHS_UH_T_RES_NO));
  done(0, 0);
  tick(10);
  assert(regs.HOST_EP_PID == 0x12 && regs.HOST_TX_LEN == 0 && regs.HOST_TX_CTRL == USBHS_UH_T_DATA_NO);
  done(USBHS_PID_ACK, 0);
  assert(events == 1 && event.xfer_complete.len == 8 && ep_find(1, 2)->toggle);

  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 1));
  hcd_ep_t *ep = ep_find(1, 0x81);
  tick(8);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8)); done(0, 0);
  tick(10); done(USBHS_PID_NYET, 0);
  tick(11); done(USBHS_PID_NYET, 0);
  tick(12); done(USBHS_PID_NYET, 0); // NYET in the last CS microframe: this poll is lost
  assert(_hcd.active == -1 && ep->errors == 1 && ep->split_phase == SPLIT_IDLE && ep->due == 16);

  tick(16); done(0, 0);
  tick(21); // the CS never got its microframes 2..4
  assert(_hcd.active == -1 && ep->errors == 2 && ep->split_phase == SPLIT_IDLE && ep->due == 24);

  tick(24); done(0, 0);
  tick(28); // CS launched in its last window, then no TRANSFER (RM22.2.1.8 CRC error)
  assert(_hcd.active >= 0 && ep->split_phase == SPLIT_COMPLETE);
  tick(29);
  assert(_hcd.active >= 0); // a near-SOF launch gets one full microframe
  tick(30);
  assert(_hcd.active == -1 && events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(ep->split_phase == SPLIT_IDLE && ep->due == 32);
}

static void test_split_prefix_timeout(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(open_ep(2, 0x81, TUSB_XFER_BULK, 512, 0));
  pair_ready = false; // the SPLIT prefix never completes
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
  assert(_hcd.active == -1 && pair_polls == 128 && regs.HOST_EP_PID == 0 && irq_depth == 0);
  assert(ep_find(1, 0x81)->errors == ERROR_MAX && events == 0);
  pair_ready = true;
  assert(hcd_edpt_xfer(0, 2, 0x81, buffer + 512, 512) && regs.DEV_AD == 2); // failed pipe is skipped
  receive(0x13, 512); done(USBHS_TOGGLE_OK | 3, 512);
  // The ISR fails the split pipe once it is past the launch path.
  assert(events == 2 && event.dev_addr == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(_hcd.split_owner == -1 && ep_find(1, 0x81)->split_phase == SPLIT_IDLE);
}

static void test_split_hub_close_in_flight(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  buses[3].speed = TUSB_SPEED_FULL; buses[3].hub_addr = 6; buses[3].hub_port = 1;
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(open_ep(3, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64) && regs.DEV_AD == 1);
  assert(hcd_edpt_xfer(0, 3, 0x81, buffer + 64, 64)); // waits for the nonperiodic split owner
  hcd_device_close(0, 5); // hub 5 removed with its child's SS in flight
  assert(!ep_find(1, 0x81) && events == 0);
  assert(_hcd.active >= 0 && regs.DEV_AD == 3 && _hcd.split_owner == (int8_t)(ep_find(3, 0x81) - _hcd.ep));

  // One nonperiodic split at a time: another TT's pipe waits while device 3 awaits its CS.
  done(USBHS_PID_ACK, 0);
  buses[4] = buses[3]; buses[4].hub_port = 2;
  assert(open_ep(4, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 4, 0x81, buffer + 128, 64) && _hcd.active == -1);
  tick(2);
  assert(regs.DEV_AD == 3 && ep_find(3, 0x81)->split_phase == SPLIT_COMPLETE);
  receive(3, 64); done(USBHS_TOGGLE_OK | 3, 64);
  assert(events == 1 && event.dev_addr == 3 && regs.DEV_AD == 4 && ep_find(4, 0x81)->split_phase == SPLIT_START);
}

static void test_split_abort_completed_cs(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_INTERRUPT, 8, 1));
  hcd_ep_t *irq = ep_find(1, 0x81);
  tick(8);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8)); done(0, 0);
  tick(10);
  assert(_hcd.active >= 0 && irq->split_phase == SPLIT_COMPLETE);
  // The CS returned valid DATA0 before the abort: keep the toggle and the next poll slot.
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  regs.INT_ST = USBHS_TOGGLE_OK | 3;
  assert(hcd_edpt_abort_xfer(0, 1, 0x81));
  assert(irq->toggle && irq->split_phase == SPLIT_IDLE && irq->due == 16 && !irq->pending && events == 0);

  assert(open_ep(1, 2, TUSB_XFER_BULK, 64, 0));
  hcd_ep_t *out = ep_find(1, 2);
  assert(hcd_edpt_xfer(0, 1, 2, buffer, 8)); done(USBHS_PID_ACK, 0);
  tick(12);
  assert(_hcd.active >= 0 && out->split_phase == SPLIT_COMPLETE);
  regs.INT_FG = USBHS_TRANSFER_FLAG;
  regs.INT_ST = USBHS_PID_ACK; // CS ACK: the OUT was delivered, its toggle is known
  assert(hcd_edpt_abort_xfer(0, 1, 2));
  assert(out->toggle && !out->toggle_unknown && _hcd.split_owner == -1);
  assert(hcd_edpt_xfer(0, 1, 2, buffer, 8));
}

static void test_split_detach(void) {
  reset(TUSB_SPEED_HIGH); child(1);
  assert(open_ep(1, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64) && _hcd.split_owner >= 0);
  regs.MIS_ST &= (uint8_t)~USBHS_ATTACH;
  regs.INT_FG = USBHS_DETECT_FLAG;
  hcd_int_handler(0, true);
  assert(events == 1 && event.event_id == HCD_EVENT_DEVICE_REMOVE);
  assert(_hcd.split_owner == -1 && ep_find(1, 0x81)->split_phase == SPLIT_IDLE && !ep_find(1, 0x81)->pending);
}

#if CFG_TUH_HUB >= 2
static void test_split_tt_behind_fs_hub(void) {
  reset(TUSB_SPEED_HIGH);
  // device 3 -> full-speed hub 7 port 4 -> high-speed hub 5 port 2: the TT is hub 5's port 2
  buses[7].speed = TUSB_SPEED_FULL; buses[7].hub_addr = 5; buses[7].hub_port = 2;
  buses[3].speed = TUSB_SPEED_FULL; buses[3].hub_addr = 7; buses[3].hub_port = 4;
  assert(open_ep(3, 0x81, TUSB_XFER_BULK, 64, 0));
  assert(ep_find(3, 0x81)->tt_hub == 5 && ep_find(3, 0x81)->tt_port == 2);
}
#endif
#endif
int main(void) {
  assert(host_speed_bits(TUSB_SPEED_AUTO) == (TUH_OPT_HIGH_SPEED ? USBHS_HIGH_SPEED : USBHS_FULL_SPEED));
  test_dma_and_round_robin();
  test_rx_dma_alignment_refusal();
  test_setup_zlp_cancel();
  test_native_ping_and_rx_failure();
  test_native_iso(TUSB_SPEED_FULL);
  test_native_iso(TUSB_SPEED_HIGH);
  test_iso_completion_at_boundary();
  test_iso_missing_completion();
  test_iso_cancel_interval(TUSB_SPEED_FULL);
  test_iso_cancel_interval(TUSB_SPEED_HIGH);
  test_interrupt_cancel_interval(TUSB_SPEED_FULL);
  test_interrupt_cancel_interval(TUSB_SPEED_HIGH);
  test_root_port();
  test_native_nak_stall_error();
  test_abort_completed_packet();
  test_busy_and_device_close();
  test_sof_guard_and_stale_transfer();
#if CFG_TUH_HUB && TUH_OPT_HIGH_SPEED
  test_split_dma_and_cancel();
  test_split_periodic_and_watchdog();
  test_split_rearm_after_errors();
  test_split_deferred_scheduler();
  test_split_periodic_capacity();
  test_split_multiple_periodic();
  test_split_completion_order(false);
  test_split_completion_order(true);
  test_split_cancel_peer();
  test_split_open_frame_offset();
  test_split_start_nak_and_errors();
  test_split_complete_nak_stall_babble();
  test_split_periodic_windows();
  test_split_prefix_timeout();
  test_split_hub_close_in_flight();
  test_split_abort_completed_cs();
  test_split_detach();
#if CFG_TUH_HUB >= 2
  test_split_tt_behind_fs_hub();
#endif
#endif
  puts("WCH USBHS v1 direct DMA / ISO scheduling tests passed");
  return 0;
}
