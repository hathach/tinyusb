// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"

// The QH software tail and ISO state contain native pointers. On a 64-bit test
// host their sizes differ from the target ABI. Recheck hardware layouts below.
#pragma push_macro("TU_VERIFY_STATIC")
#undef TU_VERIFY_STATIC
#define TU_VERIFY_STATIC(condition, ...) \
  enum { TU_XSTRCAT(_verify_static_, TU_COUNTER) = 1 / (!!((condition) || sizeof(void*) == 8)) }
#include "portable/ehci/ehci.h"
// Every FRINDEX read in the driver calls controller_tick(), which returns 1, so a test can run the controller.
static uint32_t controller_tick(void);
#define frame_index frame_index * controller_tick()
#include "portable/ehci/ehci.c"
#undef frame_index

// Hub addresses as the stack assigns them. Fixture hubs are opened through the
// real hub driver, linked only into ISO builds with hubs.
#define HUB_A (CFG_TUH_DEVICE_MAX + 1)
#define HUB_B (CFG_TUH_DEVICE_MAX + 2)
#define EHCI_ISO_FIXTURE_HUBS (EHCI_ISO_ENABLED && CFG_TUH_HUB)
#pragma pop_macro("TU_VERIFY_STATIC")

TU_VERIFY_STATIC(sizeof(ehci_link_t) == 4, "link ABI");
TU_VERIFY_STATIC(sizeof(ehci_qtd_t) == 32, "qTD ABI");
TU_VERIFY_STATIC(offsetof(ehci_qhd_t, qtd_overlay) == 16, "QH hardware prefix");
TU_VERIFY_STATIC(sizeof(ehci_itd_t) == 64, "iTD ABI");
TU_VERIFY_STATIC(sizeof(ehci_sitd_t) == 32, "siTD ABI");
TU_VERIFY_STATIC(sizeof(ehci_cap_registers_t) == 16, "capability register ABI");

extern unsigned test_cache_calls[3];

// Cache hooks may touch application buffers, never uncached controller storage.
void test_cache_buffer(void const* addr, uint32_t size) {
  uintptr_t const start = (uintptr_t) addr;
  uintptr_t const descriptors = (uintptr_t) &ehci_data;
  assert(start + size <= descriptors || start >= descriptors + sizeof(ehci_data));
}

static ehci_registers_t regs;
static ehci_cap_registers_t caps;
static tuh_bus_info_t buses[8];
static hcd_event_t event;
static unsigned events;
static hcd_event_t terminal_events[16];
static uint8_t buffer[8192] TU_ATTR_ALIGNED(4096);
static bool controller_running;
static unsigned doorbell_delay;           // FRINDEX reads until a rung doorbell is answered; 0 never answers
static unsigned doorbell_reads;
static unsigned doorbell_answers;
static bool isr_on_answer;                // the ISR handles and acknowledges IAA as soon as it is set
static ehci_qhd_t const* watched_qhd;     // records whether it was unlinked when the first doorbell was answered
static bool watched_unlinked_at_first_answer;

// While running, each FRINDEX read moves one microframe and a rung doorbell is answered after doorbell_delay reads,
// so a wait has to poll for it.
static uint32_t controller_tick(void) {
  if (controller_running) {
    if (regs.command_bm.async_adv_doorbell && doorbell_delay && ++doorbell_reads == doorbell_delay) {
      doorbell_reads = 0;
      if (doorbell_answers++ == 0 && watched_qhd != NULL) {
        watched_unlinked_at_first_answer = watched_qhd->removing;
      }
      regs.command_bm.async_adv_doorbell = 0;
      regs.status_bm.async_adv = 1;
      if (isr_on_answer) {
        async_advance_isr(0);
        regs.status_bm.async_adv = 0;
      }
    }
    regs.frame_index++;
  }
  return 1;
}

void hcd_int_enable(uint8_t rhport) { (void) rhport; }
void hcd_int_disable(uint8_t rhport) { (void) rhport; }
void usbh_spin_lock(bool in_isr) { (void) in_isr; }
void usbh_spin_unlock(bool in_isr) { (void) in_isr; }
bool tuh_bus_info_get(uint8_t daddr, tuh_bus_info_t* bus) {
  memset(bus, 0, sizeof(*bus));
  if (daddr >= TU_ARRAY_SIZE(buses)) {
    return false;
  }
  *bus = buses[daddr];
  return true;
}
void hcd_event_handler(hcd_event_t const* e, bool in_isr) {
  (void) in_isr;
  event = *e;
  assert(events < TU_ARRAY_SIZE(terminal_events));
  terminal_events[events++] = *e;
}

#if EHCI_ISO_FIXTURE_HUBS
extern uint8_t test_hub_protocol;

// Open a HS hub through the hub class driver, single-TT or multi-TT.
static void open_hub(uint8_t addr, bool mtt) {
  static uint8_t const desc[] = {
    9, TUSB_DESC_INTERFACE, 0, 0, 1, TUSB_CLASS_HUB, 0, HUB_PROTOCOL_HIGH_SPEED_STT, 0,
    7, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_INTERRUPT, 1, 0, 12,
    9, TUSB_DESC_INTERFACE, 0, 1, 1, TUSB_CLASS_HUB, 0, HUB_PROTOCOL_HIGH_SPEED_MTT, 0,
    7, TUSB_DESC_ENDPOINT, 0x81, TUSB_XFER_INTERRUPT, 1, 0, 12,
  };
  hub_close(addr);
  test_hub_protocol = mtt ? HUB_PROTOCOL_HIGH_SPEED_MTT : HUB_PROTOCOL_HIGH_SPEED_STT;
  buses[addr].speed = TUSB_SPEED_HIGH;
  assert(hub_open(0, addr, (tusb_desc_interface_t const*) desc, sizeof(desc)) == (mtt ? sizeof(desc) : 16u));
  assert(hub_tt_multi(addr) == mtt);
}
#endif

static void reset(uint8_t root_speed) {
  memset(&ehci_data, 0, sizeof(ehci_data));
  memset((void*)&regs, 0, sizeof(regs));
  memset((void*)&caps, 0, sizeof(caps));
  memset(buses, 0, sizeof(buses));
  ehci_data.regs = &regs;
  ehci_data.cap_regs = &caps;
  regs.portsc = (uint32_t)root_speed << 26;
  regs.frame_index = 800;
  regs.command_bm.int_threshold = 8;
  init_periodic_list(0);
  events = 0;
  controller_running = false;
  doorbell_delay = 2;
  doorbell_reads = 0;
  doorbell_answers = 0;
  isr_on_answer = false;
  watched_qhd = NULL;
  watched_unlinked_at_first_answer = false;
#if EHCI_ISO_FIXTURE_HUBS
  // Hubs are multi-TT unless a test reopens one as single-TT.
  open_hub(HUB_A, true);
  open_hub(HUB_B, true);
#endif
}

static void test_attach_debounce(void) {
  reset(TUSB_SPEED_FULL);
  regs.portsc |= EHCI_PORTSC_MASK_CURRENT_CONNECT_STATUS;
  uint32_t const before = regs.portsc;
  port_connect_status_change_isr(0);
  assert(events == 1 && event.event_id == HCD_EVENT_DEVICE_ATTACH);
  assert(regs.portsc == before); // Attach must not reset the port before USBH debounces it.
}

static void test_endpoint_lookup(void) {
  reset(TUSB_SPEED_HIGH);
  // Same endpoint number in both directions, and the same address on another device.
  uint8_t const dev[] = {1, 1, 2};
  uint8_t const addr[] = {1, 0x81, 0x81};
  ehci_qhd_t* qhd[3];
  for (unsigned i = 0; i < TU_ARRAY_SIZE(dev); i++) {
    buses[dev[i]].speed = TUSB_SPEED_HIGH;
    tusb_desc_endpoint_t const desc = {
      .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT,
      .bEndpointAddress = addr[i], .bmAttributes = {.xfer = TUSB_XFER_INTERRUPT},
      .wMaxPacketSize = 64, .bInterval = 1
    };
    assert(hcd_edpt_open(0, dev[i], &desc));
    qhd[i] = &ehci_data.qhd_pool[i].qhd;
    ehci_edpt_t const found = edpt_find(dev[i], addr[i]);
    assert(found.qhd == qhd[i]);
#if EHCI_ISO_ENABLED
    assert(found.iso == NULL);
#endif
  }
  for (unsigned i = 0; i < TU_ARRAY_SIZE(ehci_data.control); i++) {
    assert(edpt_find(i, 0).qhd == qhd_control(i));
    assert(edpt_find(i, 0x80).qhd == qhd_control(i));
  }
  assert(edpt_find(1, 0x82).qhd == NULL);
  qhd[1]->removing = 1;
  assert(edpt_find(1, 0x81).qhd == NULL);
  qhd[1]->removing = 0;
  qhd[1]->used = 0;
  assert(edpt_find(1, 0x81).qhd == NULL); // A stale key cannot match a free slot.
  assert(edpt_find(1, 1).qhd == qhd[0]);
  assert(edpt_find(2, 0x81).qhd == qhd[2]);
}

#if EHCI_ISO_ENABLED
#define TEST_ISO_STREAM_EP_COUNT 4

static iso_ep_t* iso_ep_find(uint8_t daddr, uint8_t ep_addr) {
  return edpt_find(daddr, ep_addr).iso;
}

static ehci_qhd_t* qhd_get_from_addr(uint8_t daddr, uint8_t ep_addr) {
  return edpt_find(daddr, ep_addr).qhd;
}

static bool open_ep(uint8_t addr, uint8_t speed, uint16_t size, uint8_t interval) {
  buses[1].speed = speed;
  tusb_desc_endpoint_t desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = addr, .bmAttributes = {.xfer = TUSB_XFER_ISOCHRONOUS},
    .wMaxPacketSize = size, .bInterval = interval
  };
  return iso_ep_open(0, 1, &desc);
}

static bool td_linked(iso_ep_t const* ep) {
  ehci_link_t const* link = &ehci_data.period_framelist[(ep->uframe >> 3) % FRAMELIST_SIZE];
  while (!link->terminate) {
    if (tu_align32(link->address) == (uint32_t) (uintptr_t) ep->td) {
      return true;
    }
    link = list_next(link);
  }
  return false;
}

// Move the simulated controller clock so iso_now() returns now.
static void set_now(uint32_t now) {
  ehci_data.iso_uframe = now + ehci_data.iso_frame_offset;
  ehci_data.iso_last_frindex = (uint16_t) (ehci_data.iso_uframe & 0x3fff);
  regs.frame_index = ehci_data.iso_last_frindex;
}

static void test_shared_pools(void) {
  reset(TUSB_SPEED_HIGH);
  buses[1].speed = TUSB_SPEED_HIGH;
  tusb_desc_endpoint_t const intr_desc = {
    .bLength = sizeof(intr_desc), .bDescriptorType = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x83, .bmAttributes = {.xfer = TUSB_XFER_INTERRUPT},
    .wMaxPacketSize = 64, .bInterval = 1
  };
  assert(hcd_edpt_open(0, 1, &intr_desc));
  assert(hcd_edpt_xfer(0, 1, 0x83, buffer, 64));
  ehci_qhd_t* qhd = qhd_get_from_addr(1, 0x83);
  ehci_qtd_t* qtd = qhd->attached_qtd;
  assert(qtd == &ehci_data.qtd_pool[0].qtd);

  // ISO uses one free QH for its TD and one free qTD for its state.
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  assert(qhd_get_from_addr(1, 0x81) == NULL);
  assert(qtd_find_free() == &ehci_data.qtd_pool[2].qtd);
  assert(ep->td == &ehci_data.qhd_pool[1].iso);
  assert(((uintptr_t) ep->td & 63) == 0);
  // Async reclamation must not interpret an ISO descriptor as a QH.
  iso_ep_t const saved = *ep;
  async_advance_isr(0);
  assert(memcmp(ep, &saved, sizeof(saved)) == 0);
  assert(qhd_get_from_addr(1, 0x83) == qhd);

  // Release unpublished ISO descriptors and reuse their space as qTDs.
  iso_ep_free(ep);
  assert(iso_ep_find(1, 0x81) == NULL);
  ehci_qtd_t* second = qtd_find_free();
  qtd_init(second, buffer + 64, 32);
  ehci_qtd_t* recycled = qtd_find_free();
  assert(recycled == &ehci_data.qtd_pool[2].qtd);
  qtd_init(recycled, buffer + 128, 16);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  assert(iso_ep_find(1, 0x81) == &ehci_data.qtd_pool[3].iso);
  assert(iso_ep_find(1, 0x81)->td == &ehci_data.qhd_pool[1].iso);
  assert(second->active && recycled->active && qtd->active);
  qtd->active = 0;
  qtd->total_bytes = 0;
  qhd_xfer_complete_isr(qhd);
  assert(events == 1 && event.xfer_complete.len == 64 && !qtd->used);
  assert(second->active && recycled->active);

  // Exhaust the TD pool and check that failed open releases its QH slot.
  reset(TUSB_SPEED_HIGH);
  for (size_t i = 0; i < QTD_MAX; i++) {
    qtd = qtd_find_free();
    assert(qtd != NULL);
    qtd_init(qtd, buffer, 64);
  }
  assert(qtd_find_free() == NULL);
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  assert(iso_ep_find(1, 0x81) == NULL);
  assert(qhd_find_free() == &ehci_data.qhd_pool[0].qhd);
  for (size_t i = 0; i < TU_ARRAY_SIZE(ehci_data.qtd_is_iso); i++) {
    assert(!ehci_data.qtd_is_iso[i]);
  }
  for (size_t i = 0; i < QTD_MAX; i++) {
    qtd = &ehci_data.qtd_pool[i].qtd;
    assert(qtd->used && qtd->active && qtd->expected_bytes == 64);
  }
}

// Several ISO endpoints on a native FS port share a small per-frame budget;
// one endpoint alone may use the full packet size.
static void test_native_fs_shared(void) {
  reset(TUSB_SPEED_FULL);
  assert(open_ep(0x01, TUSB_SPEED_FULL, 1023, 1));
  assert(!open_ep(0x82, TUSB_SPEED_FULL, 64, 1)); // a second one with a large first
  assert(iso_ep_find(1, 0x82) == NULL);

  reset(TUSB_SPEED_FULL);
  assert(open_ep(0x01, TUSB_SPEED_FULL, 220, 1));
  assert(!open_ep(0x82, TUSB_SPEED_FULL, 221, 1)); // each packet at most 220 bytes
  assert(open_ep(0x82, TUSB_SPEED_FULL, 220, 1));  // 440 bytes, IN and OUT together
  assert(!open_ep(0x03, TUSB_SPEED_FULL, 1, 1));   // at most 440 bytes per frame
  assert(open_ep(0x01, TUSB_SPEED_FULL, 220, 1));  // reopening is not a new endpoint

  reset(TUSB_SPEED_FULL);
  for (uint8_t i = 1; i <= 4; i++) {
    assert(open_ep(i, TUSB_SPEED_FULL, 64, 1));
  }

  // Behind a HS hub the hub's TT and the split windows apply instead.
  reset(TUSB_SPEED_HIGH);
#if EHCI_ISO_FIXTURE_HUBS
  buses[1].hub_addr = HUB_A;
  buses[1].hub_port = 1;
  buses[HUB_A].speed = TUSB_SPEED_HIGH;
  assert(open_ep(0x01, TUSB_SPEED_FULL, 376, 1));
  assert(open_ep(0x02, TUSB_SPEED_FULL, 376, 1));
#endif
}

static void test_native_fs(void) {
  reset(TUSB_SPEED_FULL);
  assert(open_ep(0x81, TUSB_SPEED_FULL, 1023, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  assert(iso_xfer(0, ep, buffer + 4090, 1023));
  ehci_sitd_t* td = &ep->td->sitd;
  assert(ep->uframe == 800);
  assert(td->active && td->int_on_complete && td->total_bytes == 1023);
  assert(td->int_smask == 0 && td->fl_int_cmask == 0);
  assert(td->buffer[0] == (uint32_t)(uintptr_t)(buffer + 4090));
  assert(td->buffer[1] == (uint32_t)(uintptr_t)(buffer + 4096));

  td->active = 0;
  td->total_bytes = 23;
  regs.frame_index = 808;
  iso_process(true);
  assert(events == 1 && event.xfer_complete.len == 1000);
  assert(event.xfer_complete.result == XFER_RESULT_SUCCESS);
  iso_process(true);
  assert(events == 1);
  assert(iso_xfer(0, ep, buffer, 0));
  td = &ep->td->sitd;
  td->active = 0;
  regs.frame_index += 8;
  iso_process(true);
  assert(events == 2 && event.xfer_complete.len == 0);
  assert(event.xfer_complete.result == XFER_RESULT_SUCCESS);
}

static void test_sparse_iso_pool(void) {
  reset(TUSB_SPEED_HIGH);
  // Keep the first 31 QHs/qTDs occupied by other endpoint types. ISO lookup and
  // completion must handle both sides of the ownership bitmap boundary.
  TU_VERIFY_STATIC(QHD_MAX > 32, "fixture must exercise multiple bitmap words");
  for (size_t i = 0; i < 31; i++) {
    ehci_data.qhd_pool[i].qhd.used = 1;
    ehci_data.qtd_pool[i].qtd.used = 1;
  }
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  assert(open_ep(0x82, TUSB_SPEED_HIGH, 64, 1));
  iso_ep_t* first = iso_ep_find(1, 0x81);
  iso_ep_t* second = iso_ep_find(1, 0x82);
  assert(first == &ehci_data.qtd_pool[31].iso);
  assert(second == &ehci_data.qtd_pool[32].iso);
  assert(iso_xfer(0, first, buffer, 64));
  assert(iso_xfer(0, second, buffer + 64, 64));
  first->td->itd.xact[first->uframe & 7].active = 0;
  second->td->itd.xact[second->uframe & 7].active = 0;
  regs.frame_index = first->uframe;
  iso_process(true);
  assert(events == 2 && !first->busy && !second->busy);
  assert(terminal_events[0].xfer_complete.ep_addr == 0x81);
  assert(terminal_events[1].xfer_complete.ep_addr == 0x82);
  iso_ep_free(first);
  assert(iso_ep_find(1, 0x81) == NULL);
  assert(iso_ep_find(1, 0x82) == second);
  assert(qhd_find_free() == &ehci_data.qhd_pool[31].qhd);
  iso_ep_free(second);
  assert(iso_ep_next(0) == QHD_MAX);
}

#if CFG_TUH_HUB
static void test_split(void) {
  reset(TUSB_SPEED_HIGH);
  buses[1].hub_addr = HUB_A;
  buses[1].hub_port = 3;
  buses[HUB_A].speed = TUSB_SPEED_FULL;
  buses[HUB_A].hub_addr = HUB_B;
  buses[HUB_A].hub_port = 4;
  buses[HUB_B].speed = TUSB_SPEED_HIGH;
  assert(!open_ep(0x81, TUSB_SPEED_FULL, 565, 1));
  assert(open_ep(0x81, TUSB_SPEED_FULL, 564, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  assert(iso_xfer(0, ep, buffer, 564));
  ehci_sitd_t* td = &ep->td->sitd;
  assert(td->hub_addr == HUB_B && td->port_number == 4);
  assert(td->int_smask == 2 && td->fl_int_cmask == 0xf8);
  assert(!open_ep(1, TUSB_SPEED_FULL, 1023, 1));
  assert(iso_ep_find(1, 1) == NULL);
  // A different upstream MTT port has an independent budget.
  buses[HUB_A].hub_port = 5;
  assert(open_ep(1, TUSB_SPEED_FULL, 1023, 1));
  ep = iso_ep_find(1, 1);
  assert(iso_xfer(0, ep, buffer, 1023));
  td = &ep->td->sitd;
  assert(td->int_smask == 0x3f && td->fl_int_cmask == 0);
  assert((td->buffer[1] & 0xfff) == (6 | 8));
}

static void test_split_audio(void) {
  reset(TUSB_SPEED_HIGH);
  buses[1].hub_addr = HUB_A;
  buses[1].hub_port = 1;
  buses[HUB_A].speed = TUSB_SPEED_HIGH;
  assert(open_ep(0x81, TUSB_SPEED_FULL, 98, 1));
  assert(open_ep(0x01, TUSB_SPEED_FULL, 196, 1));
  iso_ep_t* in = iso_ep_find(1, 0x81);
  iso_ep_t* out = iso_ep_find(1, 0x01);
  assert(iso_xfer(0, in, buffer, 98));
  assert(iso_xfer(0, out, buffer + 128, 192));
  ehci_sitd_t* in_td = &in->td->sitd;
  ehci_sitd_t* out_td = &out->td->sitd;
  // 48 kHz stereo needs two start-splits. Do not interleave an IN start
  // with the OUT Begin/End sequence on the same transaction translator, and
  // keep the sequence clear of microframe 0, where interrupt splits start.
  assert(out_td->int_smask == 6);
  assert((out_td->buffer[1] & 0x1f) == (2 | 8));
  assert((in_td->int_smask & out_td->int_smask) == 0);
  assert(in_td->int_smask > out_td->int_smask);
}

static void test_split_allocation(void) {
  // Both open orders fit three OUT slots and one IN slot. OUT first keeps clear
  // of slot 0; an IN opened first takes the last slot and OUT falls back to 0.
  for (unsigned in_first = 0; in_first < 2; in_first++) {
    reset(TUSB_SPEED_HIGH);
    buses[1].hub_addr = HUB_A;
    buses[1].hub_port = 1;
    buses[HUB_A].speed = TUSB_SPEED_HIGH;
    if (in_first) { assert(open_ep(0x81, TUSB_SPEED_FULL, 100, 1)); }
    assert(open_ep(0x01, TUSB_SPEED_FULL, 384, 1));
    if (!in_first) { assert(open_ep(0x81, TUSB_SPEED_FULL, 100, 1)); }
    iso_ep_t* in = iso_ep_find(1, 0x81);
    iso_ep_t* out = iso_ep_find(1, 0x01);
    uint8_t const in_slot = in_first ? 3 : 0;
    assert(out->split_slot == (in_first ? 0 : 1) && in->split_slot == in_slot);
    assert(in->td->sitd.int_smask == (1u << in_slot) && in->td->sitd.fl_int_cmask == (0x7u << (in_slot + 2)));
    assert(!open_ep(0x82, TUSB_SPEED_FULL, 4, 1));
    assert(iso_ep_find(1, 0x82) == NULL);
    // Closing an idle endpoint releases its reservation.
    iso_ep_free(out);
    assert(open_ep(0x82, TUSB_SPEED_FULL, 4, 1));
    assert(iso_ep_find(1, 0x82)->split_slot == (in_first ? 2 : 3));
  }

  reset(TUSB_SPEED_HIGH);
  buses[1].hub_addr = HUB_A;
  buses[1].hub_port = 1;
  buses[HUB_A].speed = TUSB_SPEED_HIGH;
  assert(open_ep(0x01, TUSB_SPEED_FULL, 192, 1));
  assert(open_ep(0x81, TUSB_SPEED_FULL, 100, 1));
  assert(open_ep(0x82, TUSB_SPEED_FULL, 4, 1));
  assert(iso_ep_find(1, 0x82)->split_slot == 0);
  assert(open_ep(0x02, TUSB_SPEED_FULL, 376, 1));
  iso_ep_t* out = iso_ep_find(1, 0x02);
  assert(out->split_slot == 4);
  uint16_t const lengths[] = {376, 189, 188, 1, 0};
  uint8_t const masks[] = {0x30, 0x30, 0x10, 0x10, 0x10};
  for (unsigned i = 0; i < TU_ARRAY_SIZE(lengths); i++) {
    assert(iso_xfer(0, out, buffer, lengths[i]));
    assert(out->td->sitd.int_smask == masks[i]);
    // Short/ZLP requests do not release the maximum-packet reservation.
    assert(!open_ep(0x03, TUSB_SPEED_FULL, 1, 1));
    iso_td_unlink(out);
    out->busy = false;
  }
  buses[1].hub_port = 2;
  assert(open_ep(0x03, TUSB_SPEED_FULL, 1023, 1));
  assert(iso_ep_find(1, 0x03)->split_slot == 0);
  buses[1].hub_addr = HUB_B;
  buses[1].hub_port = 1;
  buses[HUB_B].speed = TUSB_SPEED_HIGH;
  assert(open_ep(0x04, TUSB_SPEED_FULL, 1023, 1));
  assert(iso_ep_find(1, 0x04)->split_slot == 0);
}

// A single-TT hub has one transaction translator for all its ports, so their
// windows compete; each port of a multi-TT hub has its own.
static void test_split_single_tt(void) {
  for (unsigned mtt = 0; mtt < 2; mtt++) {
    reset(TUSB_SPEED_HIGH);
    open_hub(HUB_A, mtt != 0);
    buses[1].hub_addr = HUB_A;
    buses[1].hub_port = 1;
    assert(open_ep(0x01, TUSB_SPEED_FULL, 1023, 1)); // start-splits in all six OUT slots
    buses[1].hub_port = 2;
    assert(open_ep(0x02, TUSB_SPEED_FULL, 188, 1) == (mtt != 0));
    assert(open_ep(0x81, TUSB_SPEED_FULL, 188, 1) == (mtt != 0));
    // Another hub always has its own translator.
    buses[1].hub_addr = HUB_B;
    assert(open_ep(0x03, TUSB_SPEED_FULL, 188, 1));
  }
}

#endif

static void test_hs(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(0x82, TUSB_SPEED_HIGH, 1024 | (2 << 11), 1));
  iso_ep_t* ep = iso_ep_find(1, 0x82);
  assert(!iso_xfer(0, ep, buffer, 3073));
  assert(iso_xfer(0, ep, buffer + 4095, 3072));
  assert(!iso_xfer(0, ep, buffer, 64));
  assert(ep->buffer == buffer + 4095);
  ehci_itd_t* td = &ep->td->itd;
  uint8_t slot = ep->uframe & 7;
  assert(ep->uframe == 801);
  assert(((uintptr_t)td & 63) == 0);
  assert(td->xact[slot].offset == 4095 && td->xact[slot].length == 3072);
  assert((td->BufferPointer[0] & 0xfff) == 0x201);
  assert((td->BufferPointer[1] & 0xfff) == 0xc00);
  assert((td->BufferPointer[2] & 0xfff) == 3);
  assert((td->BufferPointer[0] & ~0xfffu) == (uint32_t)(uintptr_t)buffer);
  assert((td->BufferPointer[1] & ~0xfffu) == (uint32_t)(uintptr_t)(buffer + 4096));
  // Even the largest transfer at the last byte of a page only needs two pages.
  assert(td->BufferPointer[2] == 3);
  for (unsigned i = 0; i < 8; i++) {
    assert(td->xact[i].active == (i == slot));
  }
  td->xact[slot].active = 0;
  td->xact[slot].length = 2048;
  regs.frame_index = 803;
  iso_process(true);
  assert(events == 1 && event.xfer_complete.len == 2048);
  assert(iso_xfer(0, ep, buffer, 10));
  td = &ep->td->itd;
  slot = ep->uframe & 7;
  td->xact[slot].active = 0;
  td->xact[slot].babble_err = 1;
  regs.frame_index = ep->uframe + 1;
  iso_process(true);
  assert(events == 2 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(event.xfer_complete.len == 0);
}

// Service intervals are limited to 4 ms, so every TD is linked at submission.
static void test_interval_limit_and_wrap(void) {
  reset(TUSB_SPEED_HIGH);
  assert(!open_ep(1, TUSB_SPEED_HIGH, 64, 7));
  assert(open_ep(1, TUSB_SPEED_HIGH, 64, 6)); // 32 microframes
  iso_ep_t* ep = iso_ep_find(1, 1);
  assert(iso_xfer(0, ep, buffer, 64));
  assert(td_linked(ep) && ep->uframe == 832);
  ep->td->itd.xact[0].active = 0;
  regs.frame_index = 833;
  iso_process(true);
  assert(events == 1 && event.xfer_complete.len == 64);
  // A slot that passed before the next submission moves on in phase, still
  // inside the 8-frame list.
  regs.frame_index = 900;
  assert(iso_xfer(0, ep, buffer, 64) && td_linked(ep) && ep->uframe == 928);
  assert(iso_stop(0, ep, false) && !ep->busy && events == 1);
  ehci_data.iso_last_frindex = 16380;
  ehci_data.iso_uframe = 0xfffffffcu;
  regs.frame_index = 4;
  assert(iso_now() == 4);
  reset(TUSB_SPEED_FULL);
  assert(!open_ep(1, TUSB_SPEED_FULL, 64, 4));
  assert(open_ep(1, TUSB_SPEED_FULL, 64, 3)); // 4 frames
}

static void test_iso_status_errors(void) {
  for (unsigned hs = 0; hs < 2; hs++) {
    for (unsigned err = 0; err < (hs ? 3u : 5u); err++) {
      reset(hs ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL);
      assert(open_ep(0x81, hs ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL, 64, 1));
      iso_ep_t* ep = iso_ep_find(1, 0x81);
      assert(iso_xfer(0, ep, buffer, 64));
      iso_td_t* td = ep->td;
      // Active work must remain queued, even if status bits are already set.
      if (hs) {
        unsigned const slot = ep->uframe & 7;
        switch (err) {
          case 0: td->itd.xact[slot].error = 1; break;
          case 1: td->itd.xact[slot].babble_err = 1; break;
          case 2: td->itd.xact[slot].buffer_err = 1; break;
        }
        iso_process(true);
        assert(events == 0);
        td->itd.xact[slot].active = 0;
      } else {
        switch (err) {
          case 0: td->sitd.error = 1; break;
          case 1: td->sitd.buffer_err = 1; break;
          case 2: td->sitd.babble_err = 1; break;
          case 3: td->sitd.xact_err = 1; break;
          case 4: td->sitd.missed_uframe = 1; break;
        }
        iso_process(true);
        assert(events == 0);
        td->sitd.active = 0;
      }
      regs.frame_index = (ep->uframe + ehci_data.iso_frame_offset) & 0x3fff;
      iso_process(true);
      assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
      assert(event.xfer_complete.len == 0);
    }
  }
}

static void test_iso_clock_config(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  assert(iso_now() == 800 && iso_earliest(iso_now()) == 801);
  // Model completed teardown; this fixture cannot emulate the DMA stop/start handshake.
  iso_ep_free(iso_ep_find(1, 0x81));
  init_periodic_list(0);
  // A new root connection must refresh the native-FS frame offset.
  regs.portsc = (uint32_t) TUSB_SPEED_FULL << 26;
  assert(open_ep(0x81, TUSB_SPEED_FULL, 64, 1));
  assert(iso_now() == 792 && iso_earliest(iso_now()) == 793);
}

#endif

static void test_qtd_retirement(void) {
  reset(TUSB_SPEED_FULL);
  ehci_qhd_t* qh = &ehci_data.control[1].qhd;
  ehci_qtd_t* td = &ehci_data.control[1].qtd;
  qh->dev_addr = 1;
  qh->attached_qtd = td;
  td->active = 1;
  td->expected_bytes = 3;
  qhd_xfer_complete_isr(qh);
  assert(events == 0 && qh->attached_qtd == td);
  td->active = 0;
  qhd_xfer_complete_isr(qh);
  assert(events == 1 && event.xfer_complete.len == 3);
  qhd_xfer_complete_isr(qh);
  assert(events == 1);
}

static tusb_desc_endpoint_t const bulk_desc = {
  .bLength = sizeof(tusb_desc_endpoint_t), .bDescriptorType = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = 0x02, .bmAttributes = {.xfer = TUSB_XFER_BULK},
  .wMaxPacketSize = 512, .bInterval = 0
};

static tusb_desc_endpoint_t const intr_desc = {
  .bLength = sizeof(tusb_desc_endpoint_t), .bDescriptorType = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = 0x81, .bmAttributes = {.xfer = TUSB_XFER_INTERRUPT},
  .wMaxPacketSize = 64, .bInterval = 4
};

// High-speed device 1 and an empty async list, which hcd_init() would otherwise set up.
static void async_fixture(void) {
  reset(TUSB_SPEED_HIGH);
  ehci_qhd_t* async_head = list_get_async_head(0);
  async_head->next.address = (uint32_t) (uintptr_t) async_head | (EHCI_QTYPE_QHD << 1);
  buses[1].speed = TUSB_SPEED_HIGH;
}

// Closing a device or endpoint with a transfer in flight frees its qTD.
static void test_close_frees_qtd(void) {
  async_fixture();
  // More attach/detach cycles than there are qTDs.
  for (size_t i = 0; i <= QTD_MAX; i++) {
    assert(hcd_edpt_open(0, 1, &intr_desc) && hcd_edpt_open(0, 1, &bulk_desc));
    assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 64) && hcd_edpt_xfer(0, 1, 0x02, buffer + 64, 512));
    ehci_qtd_t* intr_qtd = edpt_find(1, 0x81).qhd->attached_qtd;
    ehci_qtd_t* bulk_qtd = edpt_find(1, 0x02).qhd->attached_qtd;
    regs.command_bm.async_adv_doorbell = 0;
    // nothing models the controller answering or FRINDEX, so the waits end on their guard
    hcd_device_close(0, 1);
    assert(regs.command_bm.async_adv_doorbell);
    assert(intr_qtd->used && bulk_qtd->used); // async waits for the async advance, periodic for a frame
    async_advance_isr(0);
    assert(intr_qtd->used && !bulk_qtd->used);
    // Allocation reclaims the periodic qTD only once FRINDEX is past a whole frame.
    regs.frame_index += 8;
    assert(qtd_find_free() != NULL && intr_qtd->used);
    regs.frame_index += 1;
    assert(qtd_find_free() != NULL && !intr_qtd->used);
  }

  // Endpoint close of a bulk endpoint rings the doorbell to free its QH and qTD.
  assert(hcd_edpt_open(0, 1, &bulk_desc) && hcd_edpt_xfer(0, 1, 0x02, buffer, 512));
  ehci_qhd_t* qhd = edpt_find(1, 0x02).qhd;
  ehci_qtd_t* qtd = qhd->attached_qtd;
  regs.command_bm.async_adv_doorbell = 0;
  assert(hcd_edpt_close(0, 1, 0x02));
  assert(regs.command_bm.async_adv_doorbell && qhd->removing && qtd->used);
  async_advance_isr(0);
  assert(!qhd->used && !qtd->used);

  // A closed interrupt endpoint outlives the async advance, and stays reserved
  // while FRINDEX does not advance on a running controller; halted, it is freed.
  assert(hcd_edpt_open(0, 1, &intr_desc) && hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
  qhd = edpt_find(1, 0x81).qhd;
  qtd = qhd->attached_qtd;
  assert(hcd_edpt_close(0, 1, 0x81));
  assert(qhd->removing && edpt_find(1, 0x81).qhd == NULL);
  async_advance_isr(0);
  assert(qhd_find_free() != NULL && qtd_find_free() != NULL);
  assert(qhd->used && qhd->removing && qtd->used);
  regs.status_bm.hc_halted = 1;
  assert(qhd_find_free() != NULL);
  regs.status_bm.hc_halted = 0;
  assert(!qhd->used && !qhd->removing && !qtd->used);
  assert(events == 0);
}

static tusb_desc_endpoint_t const ep0_desc = {
  .bLength = sizeof(tusb_desc_endpoint_t), .bDescriptorType = TUSB_DESC_ENDPOINT,
  .bEndpointAddress = 0x00, .bmAttributes = {.xfer = TUSB_XFER_CONTROL},
  .wMaxPacketSize = 64, .bInterval = 0
};

// Device close returns only once the controller answered a doorbell rung after the unlink and, for periodic QHs, a
// whole frame has passed. It frees nothing itself: the ISR and allocation reclaim as before.
static void test_close_waits(void) {
  // async only, answer delayed: the close polls for it
  async_fixture();
  assert(hcd_edpt_open(0, 1, &bulk_desc) && hcd_edpt_xfer(0, 1, 0x02, buffer, 512));
  ehci_qhd_t* bulk_qhd = edpt_find(1, 0x02).qhd;
  ehci_qtd_t* bulk_qtd = bulk_qhd->attached_qtd;
  controller_running = true;
  doorbell_delay = 5;
  hcd_device_close(0, 1);
  assert(doorbell_answers == 1 && !regs.command_bm.async_adv_doorbell && regs.status_bm.async_adv);
  assert(bulk_qhd->removing && bulk_qhd->used && bulk_qtd->used && events == 0);
  async_advance_isr(0);
  assert(!bulk_qhd->used && !bulk_qtd->used);

  // ep0 control IN in flight: its dedicated QH is unlinked and the close waits the same way
  async_fixture();
  uint8_t const setup[8] = {0x80, TUSB_REQ_GET_DESCRIPTOR, 0x00, TUSB_DESC_STRING, 0x09, 0x04, 64, 0};
  assert(hcd_edpt_open(0, 1, &ep0_desc) && hcd_setup_send(0, 1, setup));
  assert(hcd_edpt_xfer(0, 1, 0x80, buffer, 64));
  controller_running = true;
  doorbell_delay = 5;
  hcd_device_close(0, 1);
  assert(doorbell_answers == 1 && !regs.command_bm.async_adv_doorbell);
  assert(qhd_control(1)->removing && list_get_async_head(0)->next.address ==
                                         ((uint32_t) (uintptr_t) list_get_async_head(0) | (EHCI_QTYPE_QHD << 1)));

  // a doorbell still pending at entry is answered before the unlink, then one rung after it is answered
  async_fixture();
  assert(hcd_edpt_open(0, 1, &bulk_desc));
  watched_qhd = edpt_find(1, 0x02).qhd;
  regs.command_bm.async_adv_doorbell = 1;
  controller_running = true;
  hcd_device_close(0, 1);
  assert(doorbell_answers == 2 && !watched_unlinked_at_first_answer && watched_qhd->removing);
  assert(!regs.command_bm.async_adv_doorbell);

  // the ISR acknowledging IAA before the close polls: the wait reads the doorbell bit, not the IAA status
  async_fixture();
  assert(hcd_edpt_open(0, 1, &bulk_desc));
  bulk_qhd = edpt_find(1, 0x02).qhd;
  controller_running = true;
  isr_on_answer = true;
  hcd_device_close(0, 1);
  assert(doorbell_answers == 1 && !regs.status_bm.async_adv && !bulk_qhd->used);

  // periodic only, doorbell answered at once: the close still waits until FRINDEX is past a whole frame
  async_fixture();
  assert(hcd_edpt_open(0, 1, &intr_desc) && hcd_edpt_xfer(0, 1, 0x81, buffer, 64));
  ehci_qhd_t* intr_qhd = edpt_find(1, 0x81).qhd;
  ehci_qtd_t* intr_qtd = intr_qhd->attached_qtd;
  controller_running = true;
  doorbell_delay = 1;
  hcd_device_close(0, 1);
  controller_running = false;
  assert(period_unlink_settled(&regs));
  assert(intr_qhd->used && intr_qtd->used); // reclaimed by the next allocation
  assert(qtd_find_free() != NULL && !intr_qhd->used && !intr_qtd->used);

  // no periodic removal pending, or one already settled: no frame wait
  async_fixture();
  controller_running = true;
  doorbell_delay = 1;
  uint32_t frindex = regs.frame_index;
  hcd_device_close(0, 1);
  assert(regs.frame_index - frindex < 8u); // the doorbell waits' reads only
  ehci_data.period_unlink_pending = true;
  ehci_data.period_unlink_frindex = (uint16_t) (regs.frame_index - 9u);
  frindex = regs.frame_index;
  hcd_device_close(0, 1);
  assert(regs.frame_index - frindex < 8u);
  // another device's unsettled removal is waited out too
  ehci_data.period_unlink_frindex = (uint16_t) (regs.frame_index - 3u);
  hcd_device_close(0, 1);
  assert(period_unlink_settled(&regs));

  // bounds: no answer while FRINDEX moves; FRINDEX frozen; halted
  async_fixture();
  regs.command_bm.async_adv_doorbell = 1;
  controller_running = true;
  doorbell_delay = 0;
  frindex = regs.frame_index;
  assert(!async_doorbell_wait(&regs) && regs.frame_index - frindex > 16u && regs.frame_index - frindex < 20u);
  controller_running = false;
  assert(!async_doorbell_wait(&regs));
  regs.status_bm.hc_halted = 1;
  assert(async_doorbell_wait(&regs));
  regs.status_bm.hc_halted = 0;
  regs.command_bm.async_adv_doorbell = 0;
  assert(async_doorbell_wait(&regs));

  // periodic settling: past a whole frame, across the FRINDEX wrap, or halted
  ehci_data.period_unlink_frindex = (uint16_t) (regs.frame_index - 8u);
  assert(!period_unlink_settled(&regs));
  ehci_data.period_unlink_frindex = (uint16_t) (regs.frame_index - 9u);
  assert(period_unlink_settled(&regs));
  regs.frame_index = 5;
  ehci_data.period_unlink_frindex = 0x3ffd;
  assert(!period_unlink_settled(&regs));
  ehci_data.period_unlink_frindex = 0x3ffc;
  assert(period_unlink_settled(&regs));
  ehci_data.period_unlink_frindex = (uint16_t) regs.frame_index;
  regs.status_bm.hc_halted = 1;
  assert(period_unlink_settled(&regs));
}

#if EHCI_ISO_ENABLED
static void test_limits_and_late_completion(void) {
  reset(TUSB_SPEED_HIGH);
  assert(!open_ep(0x80, TUSB_SPEED_HIGH, 64, 1));
  assert(!open_ep(0x81, TUSB_SPEED_LOW, 64, 1));
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 64, 0));
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 64, 7)); // longer than 4 ms
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 0, 1));
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 1025, 1));
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 64 | (3 << 11), 1));
  // Every slot, including the odd final slot, can serve an ISO endpoint.
  for (unsigned i = 0; i <= QTD_MAX; i++) {
    uint8_t const daddr = (uint8_t)(i / 30 + 1);
    buses[daddr].speed = TUSB_SPEED_HIGH;
    tusb_desc_endpoint_t const desc = {
      .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT,
      .bEndpointAddress = tu_edpt_addr(i % 15 + 1, (i % 30) / 15),
      .bmAttributes = {.xfer = TUSB_XFER_ISOCHRONOUS},
      .wMaxPacketSize = 64, .bInterval = 1
    };
    assert(iso_ep_open(0, daddr, &desc) == (i < QTD_MAX));
    if (i < QTD_MAX) {
      iso_td_t* td = iso_ep_find(daddr, desc.bEndpointAddress)->td;
      assert(((uintptr_t)td & 63) == 0); // Every iTD stays within a 4 KiB page.
    }
  }
  assert(qhd_find_free() == NULL && qtd_find_free() == NULL);
  iso_ep_t* ep = iso_ep_find(1, 1);
  assert(iso_xfer(0, ep, buffer, 64));
  ep->td->itd.xact[ep->uframe & 7].active = 0;
  regs.frame_index = (ep->uframe & ~7u) + FRAMELIST_SIZE * 8u;
  iso_process(true);
  assert(events == 1 && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(!ep->busy);
  for (size_t i = 0; i < QTD_MAX; i++) {
    iso_ep_free(&ehci_data.qtd_pool[i].iso);
  }
  assert(iso_ep_next(0) == QTD_MAX);
  assert(qhd_find_free() == &ehci_data.qhd_pool[0].qhd);
  assert(qtd_find_free() == &ehci_data.qtd_pool[0].qtd);
}


static void test_schedule_sweep(void) {
  // Exercise every descriptor slot, all intervals and frame-counter wrap.
  for (uint8_t interval = 1; interval <= 6; interval++) {
    for (uint32_t start = 16368; start < 16400; start++) {
      reset(TUSB_SPEED_HIGH);
      regs.frame_index = start & 0x3fff;
      assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, interval));
      iso_ep_t* ep = iso_ep_find(1, 0x81);
      assert(iso_xfer(0, ep, buffer, 64));
      uint32_t const due = ep->uframe;
      uint32_t const now = iso_now();
      assert((int32_t)(due - now) >= 1);
      assert((due - now) % ep->interval == 0);
      assert(td_linked(ep) && due - now < FRAMELIST_SIZE * 8);
      ep->td->itd.xact[due & 7].active = 0;
      regs.frame_index = (due + 1) & 0x3fff;
      iso_process(true);
      assert(events == 1 && event.xfer_complete.result == XFER_RESULT_SUCCESS);
    }
  }
}

static void test_descriptor_reuse(void) {
  // Revisit the same descriptor with new lengths/pages and (for HS) microframes.
  for (unsigned mode = 0; mode < (CFG_TUH_HUB ? 3u : 2u); mode++) {
    for (unsigned dir = 0; dir < 2; dir++) {
      bool const hs = mode == 0;
      reset(mode == 1 ? TUSB_SPEED_FULL : TUSB_SPEED_HIGH);
      if (mode == 2) {
        buses[1].hub_addr = HUB_A;
        buses[1].hub_port = 3;
        buses[HUB_A].speed = TUSB_SPEED_HIGH;
      }
      uint8_t const addr = tu_edpt_addr(1, dir);
      uint16_t const mps = hs ? 1024 : (dir ? 564 : 1023);
      assert(open_ep(addr, hs ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL,
                     hs ? mps | (2 << 11) : mps, 1));
      iso_ep_t* ep = iso_ep_find(1, addr);
      for (unsigned round = 0; round < 16; round++) {
        ep->uframe = round * FRAMELIST_SIZE * 8 + (hs ? round & 7 : 0);
        ep->buffer = buffer + ((round & 1) ? 0 : 4095);
        ep->buflen = round % 3 == 0 ? mps * (hs ? 3 : 1) : (round % 3 == 1 ? 192 : 0);
        set_now(ep->uframe - 2);
        iso_arm(ep);
        assert(td_linked(ep));
        iso_td_t* td = ep->td;
        uint32_t const ptr = (uint32_t)(uintptr_t)ep->buffer;
        uint32_t const page = ptr & ~0xfffu;
        if (hs) {
          unsigned const slot = ep->uframe & 7;
          for (unsigned i = 0; i < 8; i++) {
            assert(td->itd.xact[i].active == (i == slot));
            if (i != slot) { assert(td->words[1 + i] == 0); }
          }
          assert(td->itd.xact[slot].length == ep->buflen);
          assert(td->itd.xact[slot].offset == (ptr & 0xfff));
          assert(td->itd.xact[slot].page_select == 0 && td->itd.xact[slot].int_on_complete);
          assert(td->itd.BufferPointer[0] == (page | 0x101));
          assert(td->itd.BufferPointer[1] == ((page + 4096) | mps | (dir << 11)));
          assert(td->itd.BufferPointer[2] == 3);
          // Retired hardware status, including changed page/offset and errors.
          td->words[1 + slot] = 0x7fffffff;
        } else {
          ehci_sitd_t* s = &td->sitd;
          assert(s->dev_addr == 1 && s->ep_number == 1 && s->direction == dir);
          assert(s->hub_addr == (mode == 2 ? HUB_A : 0));
          assert(s->port_number == (mode == 2 ? 3 : 0));
          assert(s->back.terminate && s->active && s->int_on_complete);
          assert(s->total_bytes == ep->buflen && !s->cmask_progress && !s->page_select);
          assert(!s->split_state && !s->missed_uframe && !s->xact_err && !s->error);
          assert(!s->buffer_err && !s->babble_err && s->buffer[0] == ptr);
          unsigned const count = ep->buflen ? (ep->buflen + 187) / 188 : 1;
          assert(s->int_smask == (mode == 1 ? 0 : (dir ? 2 : (1u << count) - 1)));
          assert(s->fl_int_cmask == (mode == 2 && dir ? 0xf8 : 0));
          assert(s->buffer[1] == ((page + 4096) |
                 (mode == 2 && !dir ? count | (count > 1 ? 8 : 0) : 0)));
          td->words[3] = 0xffffff7f; // retired, all other status/progress bits set
          s->buffer[0] += 100;
          s->buffer[1] ^= 0x1f; // hardware advances OUT split count/position
        }
        iso_td_unlink(ep);
      }
    }
  }
}

static void test_late_schedule_phase(void) {
  uint32_t const starts[] = {800, 16383, 0xfffffffe};
  uint32_t const delays[] = {0, 1, 19, 1031};
  for (unsigned interval = 1; interval <= 6; interval++) {
    for (unsigned s = 0; s < TU_ARRAY_SIZE(starts); s++) {
      for (unsigned d = 0; d < TU_ARRAY_SIZE(delays); d++) {
        reset(TUSB_SPEED_HIGH);
        assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, interval));
        iso_ep_t* ep = iso_ep_find(1, 0x81);
        uint32_t const now = starts[s];
        ehci_data.iso_uframe = now;
        ehci_data.iso_last_frindex = now & 0x3fff;
        regs.frame_index = now & 0x3fff;
        ep->uframe = now - delays[d];
        // Reference: advance one endpoint interval at a time, including wrap.
        uint32_t expected = ep->uframe;
        while ((int32_t)(expected - (now + 1)) < 0) {
          expected += ep->interval;
        }
        assert(iso_xfer(0, ep, buffer, 64));
        assert(ep->uframe == expected);
      }
    }
  }
}

static void test_pool_hs_interval(uint8_t interval) {
  // Walk the actual DMA chains while four endpoints reuse TDs across both
  // frame-list and extended-clock wrap. This also detects orphaned active TDs.
  reset(TUSB_SPEED_HIGH);
  for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
    assert(open_ep((uint8_t)(0x81 + i), TUSB_SPEED_HIGH, 64, interval));
  }
  uint32_t const start = 0xfffffff0;
  ehci_data.iso_uframe = start;
  ehci_data.iso_last_frindex = start & 0x3fff;
  regs.frame_index = start & 0x3fff;
  for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
    ehci_data.qtd_pool[i].iso.uframe = start;
  }
  unsigned transferred = 0;
  unsigned const ticks = tu_max32(1024, (1u << (interval - 1)) * 8);
  for (unsigned tick = 0; tick < ticks; tick++) {
    uint32_t const now = start + tick;
    regs.frame_index = now & 0x3fff;
    ehci_link_t link = ehci_data.period_framelist[(now >> 3) % FRAMELIST_SIZE];
    unsigned visited = 0, completed = 0;
    while (!link.terminate && link.type != EHCI_QTYPE_QHD) {
      assert(link.type == EHCI_QTYPE_ITD);
      assert(++visited <= TEST_ISO_STREAM_EP_COUNT);
      iso_td_t* td = (iso_td_t*)(uintptr_t)tu_align32(link.address);
      if (td->itd.xact[now & 7].active) {
        unsigned owners = 0;
        for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
          iso_ep_t* ep = &ehci_data.qtd_pool[i].iso;
          if (ep->busy && ep->td == td) {
            assert(ep->uframe == now);
            owners++;
          }
        }
        assert(owners == 1);
        td->itd.xact[now & 7].active = 0;
        td->itd.xact[now & 7].length = 24;
        completed++;
      }
      link = td->itd.next;
    }
    assert(link.terminate || link.type == EHCI_QTYPE_QHD);
    events = 0;
    iso_process(true);
    assert(events == completed);
    for (unsigned i = 0; i < events; i++) {
      assert(terminal_events[i].xfer_complete.result == XFER_RESULT_SUCCESS);
      assert(terminal_events[i].xfer_complete.len == 24);
    }
    transferred += completed;
    for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
      iso_ep_t* ep = &ehci_data.qtd_pool[i].iso;
      if (!ep->busy) {
        assert(iso_xfer(0, ep, buffer + i * 128, 24));
      }
    }
  }
  // Immediate completion/refill sustains every microframe even with one TD.
  if (interval == 1) {
    assert(transferred == (ticks - 1) * TEST_ISO_STREAM_EP_COUNT);
  }
  assert(transferred != 0);
}

static void test_pool_fs_interval(uint8_t interval) {
  for (unsigned hub = 0; hub < (CFG_TUH_HUB ? 2u : 1u); hub++) {
    reset(hub ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL);
    for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
      if (hub) {
        buses[1].hub_addr = HUB_A;
        buses[1].hub_port = 3;
        buses[HUB_A].speed = TUSB_SPEED_HIGH;
      }
      assert(open_ep((uint8_t)(0x81 + i), TUSB_SPEED_FULL, 64, interval));
    }
    uint32_t const start = iso_now();
    unsigned transferred = 0;
    unsigned const ticks = tu_max32(512, (1u << (interval - 1)) * 64);
    for (unsigned tick = 0; tick < ticks; tick += hub ? 1 : 8) {
      uint32_t const now = start + tick;
      regs.frame_index = (now + (hub ? 0 : 8)) & 0x3fff;
      unsigned completed = 0;
      if (!hub || (now & 7) == 7) {
        ehci_link_t link = ehci_data.period_framelist[(now >> 3) % FRAMELIST_SIZE];
        unsigned visited = 0;
        while (!link.terminate && link.type != EHCI_QTYPE_QHD) {
          assert(link.type == EHCI_QTYPE_SITD);
          assert(++visited <= TEST_ISO_STREAM_EP_COUNT);
          iso_td_t* td = (iso_td_t*)(uintptr_t)tu_align32(link.address);
          if (td->sitd.active) {
            unsigned owners = 0;
            for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
              iso_ep_t* ep = &ehci_data.qtd_pool[i].iso;
              if (ep->busy && ep->td == td) {
                assert(ep->uframe == (now & ~7u));
                owners++;
              }
            }
            assert(owners == 1);
            td->sitd.active = 0;
            td->sitd.total_bytes = 0;
            completed++;
          }
          link = td->itd.next;
        }
      }
      events = 0;
      iso_process(true);
      if (events != completed) {
        fprintf(stderr, "FS pool hub=%u tick=%u now=%u completed=%u events=%u result=%u\n",
                hub, tick, now, completed, events, event.xfer_complete.result);
      }
      assert(events == completed);
      for (unsigned i = 0; i < events; i++) {
        assert(terminal_events[i].xfer_complete.result == XFER_RESULT_SUCCESS);
      }
      transferred += completed;
      for (unsigned i = 0; i < TEST_ISO_STREAM_EP_COUNT; i++) {
        iso_ep_t* ep = &ehci_data.qtd_pool[i].iso;
        if (!ep->busy) {
          assert(iso_xfer(0, ep, buffer + i * 128, 64));
        }
      }
    }
    assert(transferred != 0);
  }
}

static void test_pool_stream(void) {
  for (uint8_t interval = 1; interval <= 6; interval++) {
    test_pool_hs_interval(interval);
  }
}

static void test_pool_fs_stream(void) {
  for (uint8_t interval = 1; interval <= 3; interval++) {
    test_pool_fs_interval(interval);
  }
}

static void test_completion_unlink(bool hs) {
  reset(TUSB_SPEED_HIGH);
  if (!hs) {
    buses[1].hub_addr = HUB_A;
    buses[1].hub_port = 1;
    buses[HUB_A].speed = TUSB_SPEED_HIGH;
  }
  uint32_t const due = hs ? 801 : 808;
  size_t const frame = (due >> 3) % FRAMELIST_SIZE;
  unsigned const status_word = hs ? 1 + (due & 7) : 3;
  uint32_t const active = TU_BIT(hs ? 31 : 7);
  unsigned const type = hs ? EHCI_QTYPE_ITD : EHCI_QTYPE_SITD;
  ehci_link_t const original = ehci_data.period_framelist[frame];
  assert(open_ep(0x81, hs ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL, 64, 1));
  assert(open_ep(0x82, hs ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL, 64, 1));
  iso_ep_t* first = iso_ep_find(1, 0x81);
  iso_ep_t* second = iso_ep_find(1, 0x82);
  assert(iso_xfer(0, first, buffer, 24));
  assert(iso_xfer(0, second, buffer + 64, 24));
  iso_td_t* first_td = first->td;
  iso_td_t* second_td = second->td;
  first_td->words[status_word] &= ~active;
  regs.frame_index = due;
  iso_process(true);
  assert(events == 1 && !first->busy);
  // Completion removes a middle TD immediately, preserving the active sibling.
  assert(second_td->words[status_word] & active);
  assert(second_td->itd.next.address == original.address);
  assert(ehci_data.period_framelist[frame].address == ((uint32_t)(uintptr_t)second_td | (type << 1)));

  uint32_t const next_due = hs ? 802 : 816;
  size_t const next_frame = (next_due >> 3) % FRAMELIST_SIZE;
  ehci_link_t const next_original = hs ? original : ehci_data.period_framelist[next_frame];
  assert(iso_xfer(0, first, buffer, 24));
  iso_td_t* replacement = first->td;
  assert(td_linked(first) && first->uframe == next_due);
  second_td->words[status_word] &= ~active;
  iso_process(true);
  assert(events == 2 && !second->busy);
  // Preserve the replacement, including when it precedes the completed HS TD.
  unsigned const next_status_word = hs ? 1 + (next_due & 7) : 3;
  assert(replacement->words[next_status_word] & active);
  assert(replacement->itd.next.address == next_original.address);
  replacement->words[next_status_word] &= ~active;
  regs.frame_index = next_due;
  iso_process(true);
  assert(events == 3 && !first->busy);
  assert(ehci_data.period_framelist[frame].address == original.address);
  assert(ehci_data.period_framelist[next_frame].address == next_original.address);
}

static void test_future_completion(void) {
  uint32_t const starts[] = {800, 0xfffffff8};
  for (unsigned mode = 0; mode < (CFG_TUH_HUB ? 3u : 2u); mode++) {
    for (unsigned i = 0; i < TU_ARRAY_SIZE(starts); i++) {
      reset(mode == 1 ? TUSB_SPEED_FULL : TUSB_SPEED_HIGH);
      if (mode == 2) {
        buses[1].hub_addr = HUB_A;
        buses[1].hub_port = 1;
        buses[HUB_A].speed = TUSB_SPEED_HIGH;
      }
      assert(open_ep(0x81, mode == 0 ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL, 64, 1));
      iso_ep_t* ep = iso_ep_find(1, 0x81);
      ep->uframe = starts[i];
      ehci_data.iso_uframe = starts[i] + ehci_data.iso_frame_offset;
      regs.frame_index = ehci_data.iso_last_frindex = ehci_data.iso_uframe & 0x3fff;
      assert(iso_xfer(0, ep, buffer, 64));
      assert(td_linked(ep));
      uint32_t const due = ep->uframe;
      regs.frame_index = (due - 1 + ehci_data.iso_frame_offset) & 0x3fff;
      iso_process(true);
      assert(events == 0 && ep->busy);

      // Once the interval starts, inspect status and allow immediate completion.
      regs.frame_index = (due + ehci_data.iso_frame_offset) & 0x3fff;
      iso_process(true);
      assert(events == 0);
      iso_td_t* td = ep->td;
      if (mode == 0) {
        td->itd.xact[due & 7].active = 0;
      } else {
        td->sitd.active = 0;
        td->sitd.total_bytes = 0;
      }
      iso_process(true);
      assert(events == 1 && !ep->busy);
      assert(event.xfer_complete.result == XFER_RESULT_SUCCESS && event.xfer_complete.len == 64);
    }
  }
}

#if CFG_TUH_HUB
// The split allocator rejects sizes outside its documented range.
static void test_split_slot_range(void) {
  uint8_t slot = 0xa5;
  assert(!hub_iso_split_slot(0, 0, TUSB_DIR_IN, &slot));
  assert(!hub_iso_split_slot(0, 565, TUSB_DIR_IN, &slot));
  assert(!hub_iso_split_slot(0, 800, TUSB_DIR_IN, &slot));
  assert(!hub_iso_split_slot(0, 1024, TUSB_DIR_OUT, &slot));
  assert(!hub_iso_split_slot(0, 1200, TUSB_DIR_OUT, &slot));
  assert(slot == 0xa5);
  assert(hub_iso_split_slot(0, 564, TUSB_DIR_IN, &slot) && slot == 1);
  assert(hub_iso_split_slot(0, 1023, TUSB_DIR_OUT, &slot) && slot == 0);
}
#endif

// A slot that passed unvisited is retired without stopping the periodic
// schedule, but not while the controller may be revisiting its entry.
static void test_missed_slot_without_stop(void) {
  reset(TUSB_SPEED_HIGH);
  init_periodic_list(0);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  set_now(1000);
  assert(iso_xfer(0, ep, buffer, 64) && ep->uframe == 1001 && td_linked(ep));
  uint32_t const slot = ep->uframe;

  // A ring later the controller is back on this microframe: retry later.
  set_now(slot + FRAMELIST_SIZE * 8);
  iso_process(true);
  assert(events == 0 && ep->busy && td_linked(ep));
  set_now(slot + FRAMELIST_SIZE * 8 + 1);
  iso_process(true);
  assert(events == 1 && !ep->busy && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(!td_linked(ep) && !ep->td->itd.xact[slot & 7].active);
  assert(!regs.command_bm.periodic_enable); // the schedule was never toggled
}

// Native FS: the embedded TT works on an siTD one frame after FRINDEX reaches
// its entry, so a missed siTD is retired only from the third frame on.
static void test_missed_fs_slot_margin(void) {
  reset(TUSB_SPEED_FULL);
  init_periodic_list(0);
  assert(open_ep(0x81, TUSB_SPEED_FULL, 192, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  set_now(1000);
  assert(iso_xfer(0, ep, buffer, 192) && td_linked(ep));
  uint32_t const frame = ep->uframe;
  set_now(frame + 8); // slot over, but the controller may still be on the TD
  iso_process(true);
  assert(events == 0 && ep->busy && td_linked(ep));
  set_now(frame + 16);
  iso_process(true);
  assert(events == 1 && !ep->busy && event.xfer_complete.result == XFER_RESULT_FAILED);
  assert(!td_linked(ep) && !ep->td->sitd.active);
}

// A close whose periodic stop times out still restarts the schedule, so
// other periodic endpoints keep running.
static void test_close_stop_failure(void) {
  reset(TUSB_SPEED_HIGH);
  regs.command_bm.periodic_enable = 1;
  regs.status_bm.periodic_status = 1; // never follows the enable bit
  assert(open_ep(0x01, TUSB_SPEED_HIGH, 64, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x01);
  set_now(1000);
  assert(iso_xfer(0, ep, buffer, 64) && ep->uframe == 1001);
  regs.frame_index = 1001; // FRINDEX stays on the TD's microframe
  assert(iso_stop(0, ep, true));
  assert(regs.command_bm.periodic_enable);
  assert(iso_ep_find(1, 0x01) == NULL && events == 0);
  regs.status_bm.periodic_status = 0;
}

// Abort cancels only a request the controller cannot be about to execute.
static void test_abort_idle_margin(void) {
  reset(TUSB_SPEED_HIGH);
  init_periodic_list(0);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  set_now(1000);
  assert(iso_xfer(0, ep, buffer, 64) && td_linked(ep) && ep->uframe == 1001);
  assert(!iso_stop(0, ep, false)); // next microframe: leave it to complete
  assert(ep->busy && td_linked(ep));
  ep->td->itd.xact[ep->uframe & 7].active = 0;
  set_now(1001);
  iso_process(true);
  assert(events == 1 && !ep->busy);

  ep->uframe = 1004; // two microframes ahead once scheduled from 1002
  set_now(1002);
  assert(iso_xfer(0, ep, buffer, 64) && td_linked(ep) && ep->uframe == 1004);
  assert(iso_stop(0, ep, false) && !ep->busy && !td_linked(ep));
  assert(events == 1 && !regs.command_bm.periodic_enable);

  // Close while idle frees without touching the schedule.
  ep->uframe = 1010;
  assert(iso_xfer(0, ep, buffer, 64) && td_linked(ep));
  uint32_t const entry = (ep->uframe >> 3) % FRAMELIST_SIZE;
  assert(iso_stop(0, ep, true) && iso_ep_find(1, 0x81) == NULL);
  assert(ehci_data.period_framelist[entry].terminate || ehci_data.period_framelist[entry].type == EHCI_QTYPE_QHD);
  assert(!regs.command_bm.periodic_enable);
}

// Schedule helpers are bounded and accept a halted controller.
static void test_schedule_helpers_bounded(void) {
  reset(TUSB_SPEED_HIGH);
  regs.command_bm.periodic_enable = 1;
  regs.status_bm.periodic_status = 1; // never follows: the wait must give up
  assert(!ehci_disable_schedule(&regs, true));
  regs.status_bm.hc_halted = 1; // a halted controller runs nothing
  assert(ehci_disable_schedule(&regs, true));
  regs.status_bm.hc_halted = 0;
  regs.status_bm.periodic_status = 0;
  regs.command_bm.periodic_enable = 0;
  assert(ehci_disable_schedule(&regs, true));
  ehci_enable_schedule(&regs, true);
  assert(regs.command_bm.periodic_enable);
}

// Cancelling a queued request keeps the endpoint's service phase.
static void test_abort_keeps_phase(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 3)); // 4-microframe interval
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  set_now(1000);
  ep->uframe = 1002; // phase 2, still ahead and idle when cancelled
  assert(iso_xfer(0, ep, buffer, 64) && td_linked(ep) && ep->uframe == 1002);
  assert(iso_stop(0, ep, false) && !ep->busy);
  assert(iso_xfer(0, ep, buffer, 64));
  assert(ep->uframe % ep->interval == 2);
  assert(iso_stop(0, ep, false));
}

// Reopening an open ISO endpoint succeeds only with unchanged parameters.
static void test_reopen_parameters(void) {
  reset(TUSB_SPEED_HIGH);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  iso_ep_t* ep = iso_ep_find(1, 0x81);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1) && iso_ep_find(1, 0x81) == ep);
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 192, 1)); // larger packet
  assert(!open_ep(0x81, TUSB_SPEED_HIGH, 64, 4));  // other interval
  assert(ep->max_xfer_bytes == 64 && ep->interval == 1);
  iso_ep_free(ep); // close without the DMA stop handshake the fixture cannot emulate
  assert(iso_ep_find(1, 0x81) == NULL);
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 192, 4));
}

// The scheduler never enables SOF: completions and frame-list rollover drive it.
static void test_sof_free(void) {
  reset(TUSB_SPEED_HIGH);
  regs.inten |= EHCI_INT_MASK_FRAMELIST_ROLLOVER; // as ehci_init() enables it
  assert(open_ep(0x81, TUSB_SPEED_HIGH, 64, 1));
  assert(open_ep(0x02, TUSB_SPEED_HIGH, 64, 6)); // 32 microframes, the longest
  iso_ep_t* in = iso_ep_find(1, 0x81);
  iso_ep_t* out = iso_ep_find(1, 0x02);

  // A slot whose phase already passed moves forward, keeping its phase.
  set_now(1000);
  in->uframe = 990;
  assert(iso_xfer(0, in, buffer, 64));
  assert(td_linked(in) && in->uframe == 1001);
  // The longest interval still lands inside the ring and is linked at once.
  out->uframe = 999;
  assert(iso_xfer(0, out, buffer + 64, 64) && td_linked(out) && out->uframe == 1031);

  // Frame-list rollover alone retires a visited TD.
  in->td->itd.xact[in->uframe & 7].active = 0;
  set_now(1024);
  regs.status = EHCI_INT_MASK_FRAMELIST_ROLLOVER;
  hcd_int_handler(0, true);
  assert(events == 1 && !in->busy && event.xfer_complete.result == XFER_RESULT_SUCCESS);
  assert(out->busy && td_linked(out));

  // A completion retires the other; SOF was never enabled.
  set_now(1031);
  out->td->itd.xact[1031 & 7].active = 0;
  iso_process(true); // as the completion interrupt does
  assert(events == 2 && !out->busy && event.xfer_complete.result == XFER_RESULT_SUCCESS);
  assert(!(regs.inten & EHCI_INT_MASK_NXP_SOF));
}

#endif

int main(void) {
  // Hardware links are 32-bit. The runner places static fixtures below 4 GiB.
  assert((uintptr_t)&ehci_data <= UINT32_MAX && (uintptr_t)buffer <= UINT32_MAX);
  test_attach_debounce();
  test_endpoint_lookup();
  test_qtd_retirement();
  test_close_frees_qtd();
  test_close_waits();
#if EHCI_ISO_ENABLED
  test_shared_pools();
  test_sparse_iso_pool();
  test_native_fs();
  test_native_fs_shared();
#if CFG_TUH_HUB
  test_split();
  test_split_audio();
  test_split_allocation();
  test_split_single_tt();
#endif
  test_hs();
  test_iso_status_errors();
  test_iso_clock_config();
  test_interval_limit_and_wrap();
  test_limits_and_late_completion();
  test_schedule_sweep();
  test_descriptor_reuse();
  test_late_schedule_phase();
  test_pool_stream();
  test_pool_fs_stream();
  test_completion_unlink(true);
#if CFG_TUH_HUB
  test_completion_unlink(false);
#endif
  test_future_completion();
  test_sof_free();
  test_missed_slot_without_stop();
  test_missed_fs_slot_margin();
  test_close_stop_failure();
  test_abort_idle_margin();
  test_schedule_helpers_bounded();
  test_abort_keeps_phase();
  test_reopen_parameters();
#if CFG_TUH_HUB
  test_split_slot_range();
#endif
#else
  reset(TUSB_SPEED_HIGH);
  tusb_desc_endpoint_t const iso_desc = {
    .bLength = sizeof(iso_desc), .bDescriptorType = TUSB_DESC_ENDPOINT,
    .bEndpointAddress = 0x81, .bmAttributes = {.xfer = TUSB_XFER_ISOCHRONOUS},
    .wMaxPacketSize = 64, .bInterval = 1
  };
  assert(!hcd_edpt_open(0, 1, &iso_desc));
#endif
#if CFG_TUH_MEM_DCACHE_ENABLE
  // Cached payloads must still exercise clean, invalidate and clean/invalidate.
  for (unsigned i = 0; i < TU_ARRAY_SIZE(test_cache_calls); i++) {
    assert(test_cache_calls[i] > 0);
  }
#endif
  puts("EHCI ISO regression tests passed");
  return 0;
}
