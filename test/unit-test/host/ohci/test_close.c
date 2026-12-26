// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "host/hcd.h"

// Record the completions the driver reports
static void record_complete(uint8_t daddr, bool in_isr);
#define hcd_event_xfer_complete(daddr, ep_addr, len, result, in_isr) \
  ((void)(ep_addr), (void)(len), (void)(result), record_complete(daddr, in_isr))

// Reads of the HCCA through this hook let the simulated time pass, as register accesses do
#define hcd_dcache_uncached(x) _Generic((x), ohci_hcca_t*: (hc_access(), (x)), default: (x))
#include "portable/ohci/ohci.c"
#include "../hcd_fixture.h"

// Simulated controller: a frame passes every FRAME_ACCESSES accesses. At its start the controller fetches one TD of
// each enabled list, at its end it writes the TD's packet, as the last transaction of a frame does. A clear of
// HcInterruptStatus takes CLEAR_DELAY accesses to show, as on LPC4088. TDs stay queued, unless `retire` is
// set: then a TD is done after its packet. The done queue is handed over at the frame boundary if WDH is clear, and the
// interrupt for it is taken from frame `irq_from` on, while WDH is enabled.
enum { FRAME_ACCESSES = 32, CLEAR_DELAY = 3, LIST_COUNT = 3, DMA_BYTE = 0xd5, CPU_BYTE = 0x55, MPS = 8 };
#define STATUS_MARK TU_BIT(29) // reserved bit no write to HcInterruptStatus has: tells a write from an untouched value

static ohci_registers_t regs;
static uint32_t irq_status, irq_clear;
static unsigned accesses, frames, clear_delay;
static unsigned first_frame, irq_from;
static uint32_t irq_enable;
static bool frozen, retire, irq_pending, isr_running;
static unsigned completions[TU_ARRAY_SIZE(ohci_data.control)];
static ohci_gtd_t* in_flight[LIST_COUNT];
static uint8_t buffer[8][MPS];

static ohci_gtd_t* fetch_td(uint32_t ed_addr) {
  for (unsigned i = 0; ed_addr != 0; i++) {
    assert(i <= ED_MAX + TU_ARRAY_SIZE(ohci_data.control));
    ohci_ed_t const* ed = (ohci_ed_t*)(uintptr_t)ed_addr;
    uint32_t const head = ed->td_head.address & ~0x0fu;
    if (!ed->w0.skip) {
      assert(ed->w0.used); // else the controller runs an ED that was freed
      if (!ed->td_head.halted && head != ed->td_tail) {
        return (ohci_gtd_t*)(uintptr_t)head;
      }
    }
    ed_addr = ed->next;
  }
  return NULL;
}

static ohci_gtd_t* fetch_async(uint32_t enable, uint32_t filled, uint32_t head, volatile uint32_t* current) {
  if (!(regs.control & enable)) { return NULL; }
  if (*current == 0) {
    if (!(regs.command_status & filled)) { return NULL; }
    regs.command_status &= ~filled;
    *current = head;
  }
  ohci_gtd_t* td = fetch_td(*current);
  if (td != NULL) { regs.command_status |= filled; } else { *current = 0; }
  return td;
}

static void retire_td(ohci_gtd_t* td) {
  ohci_ed_t* ed = gtd_get_ed(td);
  ed->td_head.address = td->next | (ed->td_head.address & 0x0fu);
  td->condition_code = OHCI_CCODE_NO_ERROR;
  td->current_buffer_pointer = NULL;
  td->next = regs.done_head;
  regs.done_head = (uint32_t)(uintptr_t)td;
}

static void frame_boundary(void) {
  for (unsigned i = 0; i < LIST_COUNT; i++) {
    if (in_flight[i] != NULL && in_flight[i]->current_buffer_pointer != NULL) {
      memset(in_flight[i]->current_buffer_pointer, DMA_BYTE, MPS);
      if (retire) { retire_td(in_flight[i]); }
    }
  }
  frames++;
  regs.frame_number = frames & 0xffff;
  ohci_data.hcca.frame_number = (uint16_t)frames;
  irq_status |= OHCI_INT_SOF_MASK;
  if (regs.done_head != 0 && !(irq_status & OHCI_INT_WRITEBACK_DONEHEAD_MASK)) {
    ohci_data.hcca.done_head = regs.done_head;
    regs.done_head = 0;
    irq_status |= OHCI_INT_WRITEBACK_DONEHEAD_MASK;
    irq_pending = true;
  }
  in_flight[0] = fetch_async(OHCI_CONTROL_LIST_CONTROL_ENABLE_MASK, TU_BIT(1), regs.control_head_ed,
                             &regs.control_current_ed);
  in_flight[1] = fetch_async(OHCI_CONTROL_LIST_BULK_ENABLE_MASK, TU_BIT(2), regs.bulk_head_ed, &regs.bulk_current_ed);
  in_flight[2] = (regs.control & OHCI_CONTROL_LIST_PERIODIC_ENABLE_MASK) ?
                 fetch_td(ohci_data.hcca.interrupt_table[frames & 31]) : NULL;
}

void* hc_access(void) {
  regs.command_status &= ~TU_BIT(0); // a controller reset completes at once
  if (clear_delay > 0 && --clear_delay == 0) { irq_status &= ~irq_clear; }
  if (!(regs.interrupt_status & STATUS_MARK)) { // write 1 to clear
    irq_clear = regs.interrupt_status;
    clear_delay = CLEAR_DELAY;
  }
  irq_enable = (irq_enable | regs.interrupt_enable) & ~regs.interrupt_disable; // both write 1 to set or clear
  regs.interrupt_enable = irq_enable;
  regs.interrupt_disable = 0;
  if (!frozen && ++accesses % FRAME_ACCESSES == 0) { frame_boundary(); }
  regs.interrupt_status = irq_status | STATUS_MARK;
  if (irq_pending && frames >= irq_from && (irq_enable & OHCI_INT_WRITEBACK_DONEHEAD_MASK)) {
    irq_pending = false;
    isr_running = true;
    hcd_int_handler(0, true);
    isr_running = false;
  }
  return (void*)(uintptr_t)&regs;
}

static void record_complete(uint8_t daddr, bool in_isr) {
  assert(in_isr == isr_running);
  completions[daddr]++;
}

static void run_frames(unsigned count) {
  unsigned const end = frames + count;
  while (frames != end) { (void)hc_access(); }
}

void tusb_time_delay_ms_api(uint32_t ms) { (void)ms; }
void* tusb_app_virt_to_phys(void* addr) { return addr; }
void* tusb_app_phys_to_virt(void* addr) { return addr; }

static void reset(void) {
  memset((void*)(uintptr_t)&regs, 0, sizeof(regs));
  memset(in_flight, 0, sizeof(in_flight));
  memset(buffer, CPU_BYTE, sizeof(buffer));
  memset(completions, 0, sizeof(completions));
  frozen = retire = irq_pending = false;
  irq_enable = irq_from = 0;
  irq_status = irq_clear = accesses = clear_delay = 0;
  frames = first_frame;
  assert(hcd_init(0, NULL));
}

static void assert_buffer(unsigned idx, uint8_t value) {
  for (unsigned i = 0; i < MPS; i++) { assert(buffer[idx][i] == value); }
}

// Queue an IN transfer the device NAKs forever, close the device in the middle of its packet, reuse the buffer
static void test_buffer_released(uint8_t daddr, uint8_t ep_addr, uint8_t type) {
  reset();
  open_ep(daddr, tu_edpt_number(ep_addr) ? ep_addr : 0, type, MPS);
  assert(hcd_edpt_xfer(0, daddr, ep_addr, buffer[0], MPS));
  run_frames(2);
  assert_buffer(0, DMA_BYTE);

  hcd_device_close(0, daddr);
  memset(buffer[0], CPU_BYTE, MPS);
  run_frames(4);
  assert_buffer(0, CPU_BYTE);

  // opened again with nothing queued: the transfer of the closed device must not come back
  open_ep(daddr, tu_edpt_number(ep_addr) ? ep_addr : 0, type, MPS);
  regs.command_status |= TU_BIT(1) | TU_BIT(2);
  run_frames(4);
  assert_buffer(0, CPU_BYTE);
}

// The other device's transfers go on although the controller's current ED was one of the closed device
static void test_other_device_continues(void) {
  reset();
  for (uint8_t daddr = 1; daddr <= 2; daddr++) {
    open_ep(daddr, 0, TUSB_XFER_CONTROL, MPS);
    open_ep(daddr, 0x81, TUSB_XFER_BULK, MPS);
    open_ep(daddr, 0x82, TUSB_XFER_INTERRUPT, MPS);
    for (uint8_t i = 0; i < 3; i++) {
      assert(hcd_edpt_xfer(0, daddr, 0x80 | i, buffer[(daddr - 1) * 3 + i], MPS));
    }
  }
  run_frames(1);
  regs.control_current_ed = (uint32_t)(uintptr_t)ed_from_addr(1, 0);
  regs.bulk_current_ed = (uint32_t)(uintptr_t)ed_from_addr(1, 0x81);
  regs.command_status = 0;

  hcd_device_close(0, 1);
  memset(buffer, CPU_BYTE, sizeof(buffer));
  run_frames(4);
  for (unsigned i = 0; i < 3; i++) {
    assert_buffer(i, CPU_BYTE);
    assert_buffer(3 + i, DMA_BYTE);
  }
}

// The device's transfer completes during the close. Its TD has left the done queue on return, reported once: else the
// ISR may find its ED reused, or a new control transfer overwrites it. The interrupt is held off for `irq_delay`
// frames, with `other_first` the one for another device's transfer that completed before.
static void test_retired_td(uint8_t daddr, uint8_t ep_addr, uint8_t type, bool other_first, unsigned irq_delay) {
  reset();
  retire = true;
  if (other_first) {
    open_ep(2, 0x81, TUSB_XFER_BULK, MPS);
    assert(hcd_edpt_xfer(0, 2, 0x81, buffer[1], MPS));
    run_frames(1);
  }
  open_ep(daddr, tu_edpt_number(ep_addr) ? ep_addr : 0, type, MPS);
  assert(hcd_edpt_xfer(0, daddr, ep_addr, buffer[0], MPS));
  ohci_ed_t const* ed = ed_from_addr(daddr, ep_addr);
  irq_from = frames + irq_delay;
  run_frames(1);
  assert(irq_pending == other_first && in_flight[type == TUSB_XFER_CONTROL ? 0 : 2] != NULL);

  hcd_device_close(0, daddr);
  assert_buffer(0, DMA_BYTE);
  assert(regs.done_head == 0 && ohci_data.hcca.done_head == 0);
  assert(completions[daddr] == 1 && completions[2] == other_first);

  // the ED now belongs to a new device with nothing queued: the interrupt, taken at last, reports nothing for it
  uint8_t const new_daddr = (type == TUSB_XFER_CONTROL) ? daddr : 3;
  open_ep(new_daddr, tu_edpt_number(ep_addr) ? ep_addr : 0, type, MPS);
  assert(ed_from_addr(new_daddr, ep_addr) == ed);
  memset(completions, 0, sizeof(completions));
  irq_from = 0;
  run_frames(4);
  for (size_t i = 0; i < TU_ARRAY_SIZE(completions); i++) { assert(completions[i] == 0); }

  // and its own transfer is reported by the ISR
  assert(hcd_edpt_xfer(0, new_daddr, ep_addr, buffer[0], MPS));
  run_frames(4);
  assert(completions[new_daddr] == 1);
}

// EDs and TDs are free again on return
static void test_no_leak(void) {
  reset();
  for (unsigned n = 0; n < 3; n++) {
    for (uint8_t ep = 1; ep <= ED_MAX / 2; ep++) {
      open_ep(1, 0x80 | ep, TUSB_XFER_BULK, MPS);
      assert(hcd_edpt_xfer(0, 1, 0x80 | ep, buffer[0], MPS));
    }
    hcd_device_close(0, 1);
    for (size_t i = 0; i < ED_MAX; i++) { assert(!ohci_data.ed_pool[i].w0.used); }
    for (size_t i = 0; i < GTD_MAX; i++) { assert(!ohci_data.gtd_pool[i].used); }
  }
}

// Closing returns also when the controller starts no frames
static void test_no_frames(void) {
  reset();
  open_ep(1, 0x81, TUSB_XFER_BULK, MPS);
  frozen = true;
  hcd_device_close(0, 1);
  hcd_device_close(0, 0);
  assert(ed_from_addr(1, 0x81) == NULL || !ed_from_addr(1, 0x81)->w0.used);
}

int main(void) {
  for (first_frame = 0xfffa; first_frame <= 0x10000; first_frame++) { // the frame number wraps in one of the waits
    test_buffer_released(1, 0x81, TUSB_XFER_BULK);
    test_buffer_released(1, 0x81, TUSB_XFER_INTERRUPT);
    test_buffer_released(1, 0x80, TUSB_XFER_CONTROL);
    test_buffer_released(0, 0x80, TUSB_XFER_CONTROL);
  }
  static const struct { bool other_first; unsigned irq_delay; } held_off[] = {
    { false, 1000 }, { true, 2 }, { true, 1000 }
  };
  for (size_t i = 0; i < TU_ARRAY_SIZE(held_off); i++) {
    test_retired_td(1, 0x82, TUSB_XFER_INTERRUPT, held_off[i].other_first, held_off[i].irq_delay);
    test_retired_td(1, 0x80, TUSB_XFER_CONTROL, held_off[i].other_first, held_off[i].irq_delay);
    test_retired_td(0, 0x80, TUSB_XFER_CONTROL, held_off[i].other_first, held_off[i].irq_delay);
  }
  test_other_device_continues();
  test_no_leak();
  test_no_frames();
  puts("OHCI device close checks passed");
  return 0;
}
