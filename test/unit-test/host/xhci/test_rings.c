// SPDX-License-Identifier: MIT
// xHCI transfer ring producer: control stage TRBs, bulk TRBs, ring wrap through the link TRB,
// endpoint number to DCI, and transfer event completion codes.
// Builds the real ring and endpoint code on plain RAM; doorbells and cache maintenance are stubs.
#include <assert.h>
#include <stdio.h>
#include <string.h>

// The ring code uses the controller base only in xhci_crcr_init(), which the fixture does not call
#define USBBASE 0u

#include "portable/xhci/xhci_rings.c"
#include "portable/xhci/xhci_endpoints.c"
#include "portable/xhci/xhci_events.h"

#define TRB_TYPE(trb)  (((trb)->control >> TRB_FIELD) & 0x3Fu)
#define TRB_CYCLE(trb) ((trb)->control & 1u)
#define TRB_BIT(trb, n) (((trb)->control >> (n)) & 1u)
#define TRB_DIR(trb)   (((trb)->control >> 16) & 3u) // setup TRT (2 bits), data/status DIR (bit 16)

static unsigned dcache_clean_calls;
static uint32_t dcache_clean_max; // largest single write-back
static int last_doorbell = -1;
static unsigned doorbell_clean_calls; // write-backs done when the endpoint doorbell was rung

#define CLEANED_MAX 8u
static void const *cleaned[CLEANED_MAX]; // addresses written back since the last reset, in order

bool hcd_dcache_clean(void const *addr, uint32_t data_size) {
  if (dcache_clean_calls < CLEANED_MAX) {
    cleaned[dcache_clean_calls] = addr;
  }
  dcache_clean_calls++;
  if (data_size > dcache_clean_max) {
    dcache_clean_max = data_size;
  }
  return true;
}

// true if the TRB was written back before the doorbell was rung
static bool cleaned_before_doorbell(void const *trb) {
  for (unsigned i = 0; (i < doorbell_clean_calls) && (i < CLEANED_MAX); i++) {
    if (cleaned[i] == trb) {
      return true;
    }
  }
  return false;
}

bool hcd_dcache_invalidate(void const *addr, uint32_t data_size) {
  (void) addr;
  (void) data_size;
  return true;
}

bool hcd_dcache_clean_invalidate(void const *addr, uint32_t data_size) {
  (void) addr;
  (void) data_size;
  return true;
}

void ring_xhci_host_db(void) {}

void ring_xhci_ep0_db(xhci_oper_reg_params_t *op_regs, uint8_t slot_id) {
  (void) op_regs;
  (void) slot_id;
}

void ring_xhci_ep_doorbell(xhci_oper_reg_params_t *op_regs, uint8_t slot_id, uint8_t db_target) {
  (void) op_regs;
  (void) slot_id;
  last_doorbell = db_target;
  doorbell_clean_calls = dcache_clean_calls;
}

static struct xhci_data xhci;
static xhci_trb_t ep0_ring[EP_TRB_SEG_LENGTH];
static uint8_t data_buf[512] TU_ATTR_ALIGNED(512); // aligned: it cannot cross a 64 KB boundary and split

static void ep0_reset(void) {
  memset(&xhci, 0, sizeof(xhci));
  xhci.ep0.ep_tr_enq_ptr = init_ring_segment(ep0_ring, EP_TRB_SEG_LENGTH);
  xhci.ep0.pcs_flag = 1U;
}

static uint64_t setup_bytes(usb_control_request_t const *req) {
  return (uint64_t) req->bmRequestType | ((uint64_t) req->bRequest << 8) | ((uint64_t) req->wValue << 16) |
         ((uint64_t) req->wIndex << 32) | ((uint64_t) req->wLength << 48);
}

static void check_setup_trb(xhci_trb_t const *trb, usb_control_request_t const *req, uint32_t trt) {
  assert(TRB_TYPE(trb) == SETUP_STAGE_TRB);
  assert(trb->buffer == setup_bytes(req));
  assert(trb->status == SETUP_STAGE_TRB_LEN);
  assert(TRB_BIT(trb, IDT_FLAG) == 1u);
  assert(TRB_BIT(trb, IOC_FLAG) == 0u);
  assert(TRB_DIR(trb) == trt);
  assert(TRB_CYCLE(trb) == 1u);
}

static void check_status_trb(xhci_trb_t const *trb, uint32_t dir) {
  assert(TRB_TYPE(trb) == STATUS_STAGE_TRB);
  assert(trb->buffer == 0u); // no parameter
  assert(trb->status == 0u); // interrupter 0
  assert(TRB_BIT(trb, IOC_FLAG) == 1u);
  assert((TRB_DIR(trb) & 1u) == dir);
  assert(TRB_CYCLE(trb) == 1u);
}

// SET_CONFIGURATION: no data stage, status IN
static void test_control_no_data(void) {
  ep0_reset();
  usb_control_request_t req = {0x00, 0x09, 1, 0, 0};
  dcache_clean_calls = 0;
  configure_setup_stage(&xhci, NULL, &req);

  check_setup_trb(&ep0_ring[0], &req, SETUP_STAGE_NO_DATA);
  check_status_trb(&ep0_ring[1], STATUS_STAGE_DIR_IN);
  assert(ep0_ring[2].control == 0u); // nothing past the status stage
  assert(dcache_clean_calls > 0u);   // TRBs written back before the doorbell
}

// GET_DESCRIPTOR: IN data stage, status OUT
static void test_control_in(void) {
  ep0_reset();
  usb_control_request_t req = {0x80, 0x06, 0x0100, 0, 18};
  configure_setup_stage(&xhci, data_buf, &req);

  check_setup_trb(&ep0_ring[0], &req, SETUP_STAGE_DIR_IN);
  assert(TRB_TYPE(&ep0_ring[1]) == DATA_STAGE_TRB);
  assert(ep0_ring[1].buffer == (uint64_t) (uintptr_t) data_buf);
  assert(ep0_ring[1].status == 18u);
  assert((TRB_DIR(&ep0_ring[1]) & 1u) == DATA_STAGE_DIR_IN);
  assert(((ep0_ring[1].control >> ISP_FLAG) & 1u) == 1u); // a short reply reports its length
  assert(TRB_CYCLE(&ep0_ring[1]) == 1u);
  check_status_trb(&ep0_ring[2], STATUS_STAGE_DIR_OUT);
}

// class request with an OUT data stage, status IN
static void test_control_out(void) {
  ep0_reset();
  usb_control_request_t req = {0x21, 0x20, 0, 0, 7};
  configure_setup_stage(&xhci, data_buf, &req);

  check_setup_trb(&ep0_ring[0], &req, SETUP_STAGE_DIR_OUT);
  assert(TRB_TYPE(&ep0_ring[1]) == DATA_STAGE_TRB);
  assert(ep0_ring[1].status == 7u);
  assert((TRB_DIR(&ep0_ring[1]) & 1u) == 0u);
  assert(((ep0_ring[1].control >> ISP_FLAG) & 1u) == 0u);
  check_status_trb(&ep0_ring[2], STATUS_STAGE_DIR_IN);
}

// Producer model of one segment ring closed by a toggle-cycle link TRB
typedef struct {
  xhci_trb_t *ring;
  unsigned pos;
  uint32_t cycle;
} ring_model_t;

// Next TRB the producer must fill: steps over the link TRB, which then carries the old cycle
static xhci_trb_t *model_next(ring_model_t *m) {
  if (m->pos == EP_TRB_SEG_LENGTH - 1u) {
    xhci_trb_t *link = &m->ring[m->pos];
    assert(is_link_trb(link) == 1);
    assert(TRB_BIT(link, 1) == 1u); // toggle cycle
    assert(link->buffer == (uint64_t) (uintptr_t) m->ring);
    assert(TRB_CYCLE(link) == m->cycle);
    m->pos = 0;
    m->cycle ^= 1u;
  }
  return &m->ring[m->pos++];
}

// Each control request continues after the previous one, also once the ring has wrapped
static void test_control_ring_wrap(void) {
  ep0_reset();
  ring_model_t m = {ep0_ring, 0, 1u};

  for (unsigned i = 0; i < 3u * EP_TRB_SEG_LENGTH / 2u; i++) {
    usb_control_request_t req = {0x00, 0x09, (uint16_t) i, 0, 0};
    configure_setup_stage(&xhci, NULL, &req);

    xhci_trb_t *setup = model_next(&m);
    assert(TRB_TYPE(setup) == SETUP_STAGE_TRB);
    assert(setup->buffer == setup_bytes(&req));
    assert(TRB_CYCLE(setup) == m.cycle);

    xhci_trb_t *status = model_next(&m);
    assert(TRB_TYPE(status) == STATUS_STAGE_TRB);
    assert(status->buffer == 0u); // after the wrap this slot held a SETUP TRB: nothing of it may remain
    assert(status->status == 0u);
    assert(TRB_CYCLE(status) == m.cycle);
  }
  assert(xhci.ep0.pcs_flag == m.cycle);
}

// Bulk OUT on EP2: one Normal TRB and an Event Data TRB per transfer, continuing across wraps
static void test_bulk_ring_wrap(void) {
  memset(&xhci, 0, sizeof(xhci));
  usb_endpoint_descriptor_t desc = {7, 5, 0x02, 2, 512, 0};
  assert(xhci_parse_endpoint_descriptor(&xhci, &desc) == 0);
  assert(xhci.msc_eps.ep_out.ep_index == get_ep_dci(0x02) - 1u);

  ring_model_t m = {xhci.msc_eps.ep_out.ep_tr_enq_ptr, 0, 1u};

  for (unsigned i = 0; i < 3u * EP_TRB_SEG_LENGTH / 2u; i++) {
    const uint32_t len = 1u + (i % 512u);
    last_doorbell = -1;
    dcache_clean_max = 0;
    dcache_clean_calls = 0;
    doorbell_clean_calls = 0;
    assert(endpoint_transfer(&xhci, 2, 0, data_buf, len));
    assert(last_doorbell == get_ep_dci(0x02));
    assert(doorbell_clean_calls >= 2u);              // the Normal and Event Data TRBs, before the doorbell
    assert(dcache_clean_max <= sizeof(xhci_trb_t)); // only the TRBs written, not the whole ring

    if (m.pos == EP_TRB_SEG_LENGTH - 2u) {
      // one TRB left before the link, the TD takes two: a No Op fills it
      xhci_trb_t *noop = model_next(&m);
      assert(TRB_TYPE(noop) == NO_OP_TRB);
      assert(TRB_CYCLE(noop) == m.cycle);
    }

    xhci_trb_t *normal = model_next(&m);
    assert(TRB_TYPE(normal) == NORMAL_TRB);
    assert(cleaned_before_doorbell(normal));
    assert(normal->buffer == (uint64_t) (uintptr_t) data_buf);
    assert((normal->status & 0x1FFFFu) == len);
    assert((normal->status >> 17) == 0u); // TD size 0 on the last TRB
    assert(TRB_BIT(normal, CH_FLAG) == 1u); // chained to the Event Data TRB
    assert(TRB_CYCLE(normal) == m.cycle);

    xhci_trb_t *event = model_next(&m);
    assert(TRB_TYPE(event) == EVENT_DATA_TRB);
    assert(cleaned_before_doorbell(event));
    assert(TRB_BIT(event, IOC_FLAG) == 1u);
    assert(TRB_CYCLE(event) == m.cycle);
    assert(xhci.msc_eps.ep_out.ep_tr_enq_ptr == &m.ring[m.pos == EP_TRB_SEG_LENGTH - 1u ? 0u : m.pos]);
  }
}

// A buffer crossing a 64 KB boundary is split there into chained Normal TRBs, with the TD size
// (packets left after each TRB) counting a packet the boundary splits as remaining
static uint8_t span_buf[3u * 0x10000u];

static void check_boundary_split(uint32_t offset, uint32_t len, uint32_t first_len, uint32_t first_td_size) {
  memset(&xhci, 0, sizeof(xhci));
  usb_endpoint_descriptor_t desc = {7, 5, 0x81, 2, 512, 0};
  assert(xhci_parse_endpoint_descriptor(&xhci, &desc) == 0);
  xhci_trb_t *ring = xhci.msc_eps.ep_in.ep_tr_enq_ptr;

  // a buffer address with the given offset below a 64 KB boundary
  uintptr_t base = ((uintptr_t) span_buf + 0xFFFFu) & ~(uintptr_t) 0xFFFFu;
  uint8_t *buf = (uint8_t *) (base + 0x10000u - offset);

  assert(endpoint_transfer(&xhci, 1, 1, buf, len));

  assert(TRB_TYPE(&ring[0]) == NORMAL_TRB);
  assert(ring[0].buffer == (uint64_t) (uintptr_t) buf);
  assert((ring[0].status & 0x1FFFFu) == first_len);
  assert((ring[0].status >> 17) == first_td_size);
  assert(TRB_BIT(&ring[0], CH_FLAG) == 1u);

  assert(TRB_TYPE(&ring[1]) == NORMAL_TRB);
  assert(ring[1].buffer == (uint64_t) (uintptr_t) (base + 0x10000u)); // starts on the boundary
  assert((ring[1].status & 0x1FFFFu) == len - first_len);
  assert((ring[1].status >> 17) == 0u); // last TRB of the TD
  assert(TRB_BIT(&ring[1], CH_FLAG) == 1u);

  assert(TRB_TYPE(&ring[2]) == EVENT_DATA_TRB);
  assert(xhci.msc_eps.ep_in.ep_tr_enq_ptr == &ring[3]);
}

static void test_bulk_64k_boundary(void) {
  check_boundary_split(0x800u, 4096u, 0x800u, 4u); // 4 of 8 packets left
  check_boundary_split(0x100u, 1024u, 0x100u, 2u); // boundary inside the first packet: 2 left

  // a buffer ending exactly on the boundary stays in one TRB
  memset(&xhci, 0, sizeof(xhci));
  usb_endpoint_descriptor_t desc = {7, 5, 0x81, 2, 512, 0};
  assert(xhci_parse_endpoint_descriptor(&xhci, &desc) == 0);
  xhci_trb_t *ring = xhci.msc_eps.ep_in.ep_tr_enq_ptr;
  uintptr_t base = ((uintptr_t) span_buf + 0xFFFFu) & ~(uintptr_t) 0xFFFFu;
  assert(endpoint_transfer(&xhci, 1, 1, (uint8_t *) (base + 0x10000u - 512u), 512u));
  assert((ring[0].status & 0x1FFFFu) == 512u);
  assert(TRB_TYPE(&ring[1]) == EVENT_DATA_TRB);
}

// A zero-length transfer (ZLP) is one zero-length Normal TRB followed by the Event Data TRB
// A TD never straddles the link TRB: one split at a 64 KB boundary can end inside a packet
static void check_td_at_ring_end(unsigned room, bool padded) {
  memset(&xhci, 0, sizeof(xhci));
  usb_endpoint_descriptor_t desc = {7, 5, 0x81, 2, 1024, 0};
  assert(xhci_parse_endpoint_descriptor(&xhci, &desc) == 0);
  xhci_trb_t *ring = xhci.msc_eps.ep_in.ep_tr_enq_ptr;
  const unsigned link = EP_TRB_SEG_LENGTH - 1u;
  xhci.msc_eps.ep_in.ep_tr_enq_ptr = &ring[link - room];

  // 0x3008 bytes before the boundary: the first Normal TRB ends inside a packet
  uintptr_t base = ((uintptr_t) span_buf + 0xFFFFu) & ~(uintptr_t) 0xFFFFu;
  assert(endpoint_transfer(&xhci, 1, 1, (uint8_t *) (base + 0x10000u - 0x3008u), 0xFC00u));

  xhci_trb_t *td = padded ? &ring[0] : &ring[link - room];
  const uint32_t cycle = padded ? 0u : 1u;
  if (padded) {
    for (unsigned i = link - room; i < link; i++) {
      assert(TRB_TYPE(&ring[i]) == NO_OP_TRB);
      assert(TRB_CYCLE(&ring[i]) == 1u);
    }
  }
  assert(TRB_TYPE(&td[0]) == NORMAL_TRB);
  assert((td[0].status & 0x1FFFFu) == 0x3008u);
  assert(TRB_CYCLE(&td[0]) == cycle);
  assert(TRB_TYPE(&td[1]) == NORMAL_TRB);
  assert((td[1].status & 0x1FFFFu) == 0xFC00u - 0x3008u);
  assert(TRB_TYPE(&td[2]) == EVENT_DATA_TRB);
  assert(TRB_CYCLE(&td[2]) == cycle);
  assert(TRB_CYCLE(&ring[link]) == 1u); // the link TRB was handed over with the first pass cycle
  assert(xhci.msc_eps.ep_in.ep_tr_enq_ptr == (padded ? &ring[3] : &ring[0]));
}

static void test_bulk_td_at_ring_end(void) {
  check_td_at_ring_end(3u, false); // fits exactly before the link
  check_td_at_ring_end(2u, true);
  check_td_at_ring_end(1u, true);
}

static void test_bulk_zero_length(void) {
  memset(&xhci, 0, sizeof(xhci));
  usb_endpoint_descriptor_t desc = {7, 5, 0x02, 2, 512, 0};
  assert(xhci_parse_endpoint_descriptor(&xhci, &desc) == 0);
  xhci_trb_t *ring = xhci.msc_eps.ep_out.ep_tr_enq_ptr;

  assert(endpoint_transfer(&xhci, 2, 0, data_buf, 0));
  assert(TRB_TYPE(&ring[0]) == NORMAL_TRB);
  assert(ring[0].status == 0u); // length 0, TD size 0
  assert(TRB_BIT(&ring[0], CH_FLAG) == 1u);
  assert(TRB_TYPE(&ring[1]) == EVENT_DATA_TRB);
  assert(xhci.msc_eps.ep_out.ep_tr_enq_ptr == &ring[2]);

  // the next transfer follows it
  assert(endpoint_transfer(&xhci, 2, 0, data_buf, 31));
  assert(TRB_TYPE(&ring[2]) == NORMAL_TRB);
  assert((ring[2].status & 0x1FFFFu) == 31u);
}

// DCI = 1 for EP0, 2 * n + direction otherwise, for every endpoint number
static void test_ep_dci(void) {
  assert(get_ep_dci(0x00) == 1u);
  assert(get_ep_dci(0x80) == 1u);
  for (uint8_t n = 1; n < 16u; n++) {
    assert(get_ep_dci(n) == 2u * n);
    assert(get_ep_dci((uint8_t) (0x80u | n)) == 2u * n + 1u);
  }
}

// Every completion code ends the transfer: success, stalled, or failed
static void test_xfer_result(void) {
  assert(xhci_xfer_result(EVENT_SUCCESS) == XFER_RESULT_SUCCESS);
  assert(xhci_xfer_result(EVENT_SHORT_PACKET) == XFER_RESULT_SUCCESS);
  assert(xhci_xfer_result(STALL_ERROR) == XFER_RESULT_STALLED);
  assert(xhci_xfer_result(DATA_BUFFER_ERROR) == XFER_RESULT_FAILED);
  assert(xhci_xfer_result(BABBLE_DETECTED_ERROR) == XFER_RESULT_FAILED);
  assert(xhci_xfer_result(USB_TRANSACTION_ERROR) == XFER_RESULT_FAILED);
  assert(xhci_xfer_result(TRB_ERROR) == XFER_RESULT_FAILED);
  assert(xhci_xfer_result(0u) == XFER_RESULT_FAILED); // invalid
}

int main(void) {
  test_control_no_data();
  test_control_in();
  test_control_out();
  test_control_ring_wrap();
  test_bulk_ring_wrap();
  test_bulk_64k_boundary();
  test_bulk_td_at_ring_end();
  test_bulk_zero_length();
  test_ep_dci();
  test_xfer_result();
  puts("xhci rings: all tests passed");
  return 0;
}
