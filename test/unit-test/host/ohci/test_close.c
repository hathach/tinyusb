// SPDX-License-Identifier: MIT
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "host/hcd.h"

// Another task may run here
static unsigned preempt_point(void);

// The driver reads the tail of an ED's queue while it walks the queue's TDs
#define td_tail td_tail_[1]
#include "portable/ohci/ohci.h"
#undef td_tail
#define td_tail td_tail_[preempt_point()]

// Record the completions the driver reports
static void record_complete(uint8_t daddr, xfer_result_t result, bool in_isr);
#define hcd_event_xfer_complete(daddr, ep_addr, len, result, in_isr) \
  ((void)(ep_addr), (void)(len), record_complete(daddr, result, in_isr))

// Reads of the HCCA through this hook let the simulated time pass, as register accesses do
#define hcd_dcache_uncached(x) _Generic((x), ohci_hcca_t*: (hc_access(), (x)), default: (x))
#include "portable/ohci/ohci.c"
#include "../hcd_fixture.h"

// Simulated controller: a frame passes every FRAME_ACCESSES accesses. At its start the controller fetches one TD of
// each enabled list, at its end it writes the TD's packet, as the last transaction of a frame does. A clear of
// HcInterruptStatus takes CLEAR_DELAY accesses to show, as on LPC4088. TDs stay queued, unless `retire` is
// set: then a TD is done after its packet. The done queue is handed over at the frame boundary if WDH is clear. The
// interrupt of an enabled event is taken from frame `irq_from` on.
enum { FRAME_ACCESSES = 32, CLEAR_DELAY = 3, LIST_COUNT = 3, DMA_BYTE = 0xd5, CPU_BYTE = 0x55, MPS = 8, LOG_MAX = 8 };
#define STATUS_MARK TU_BIT(29) // reserved bit no write to HcInterruptStatus has: tells a write from an untouched value

static ohci_registers_t regs;
static uint32_t irq_status, irq_clear;
static unsigned accesses, frames, clear_delay;
static unsigned first_frame, irq_from;
static uint32_t irq_enable;
static bool frozen, retire, isr_running;
static uint32_t retire_code; // ConditionCode a TD retires with: an error halts its ED
static uint8_t reported[LOG_MAX]; // device of each completion the ISR reported, in order
static unsigned report_count, task_reports;
static xfer_result_t last_result;
static bool task_waiting; // the other task runs once the first TD of the pool is free
static ohci_gtd_t* in_flight[LIST_COUNT];
static ohci_ed_t* in_flight_ed; // its HeadP may not change before the frame that starts after it is skipped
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
  ed->td_head.halted = (retire_code != OHCI_CCODE_NO_ERROR);
  td->condition_code = retire_code;
  if (retire_code == OHCI_CCODE_NO_ERROR) { td->current_buffer_pointer = NULL; }
  td->next = regs.done_head;
  regs.done_head = (uint32_t)(uintptr_t)td;
}

static void frame_boundary(void) {
  for (unsigned i = 0; i < LIST_COUNT; i++) {
    if (in_flight[i] != NULL && in_flight[i]->current_buffer_pointer != NULL) {
      // no data from a failed transaction (OHCI 1.0a 4.3.1.3.6.1, 4.3.1.3.7.2)
      if (retire_code == OHCI_CCODE_NO_ERROR) { memset(in_flight[i]->current_buffer_pointer, DMA_BYTE, MPS); }
      if (retire) { retire_td(in_flight[i]); }
    }
  }
  if (in_flight_ed != NULL) {
    assert(in_flight_ed->w0.skip && in_flight_ed->td_head.toggle);
    in_flight_ed = NULL;
  }
  frames++;
  regs.frame_number = frames & 0xffff;
  ohci_data.hcca.frame_number = (uint16_t)frames;
  irq_status |= OHCI_INT_SOF_MASK;
  if (regs.done_head != 0 && !(irq_status & OHCI_INT_WRITEBACK_DONEHEAD_MASK)) {
    ohci_data.hcca.done_head = regs.done_head;
    regs.done_head = 0;
    irq_status |= OHCI_INT_WRITEBACK_DONEHEAD_MASK;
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
  uint32_t const irq = irq_status & irq_enable & ~(clear_delay > 0 ? irq_clear : 0u); // only the read value lags
  if (irq != 0 && (irq_enable & OHCI_INT_MASTER_ENABLE_MASK) && frames >= irq_from && !isr_running) {
    isr_running = true;
    hcd_int_handler(0, true);
    isr_running = false;
  }
  return (void*)(uintptr_t)&regs;
}

static void record_complete(uint8_t daddr, xfer_result_t result, bool in_isr) {
  assert(in_isr == isr_running);
  last_result = result;
  if (in_isr) {
    assert(report_count < LOG_MAX);
    reported[report_count++] = daddr;
  } else {
    task_reports++;
    (void)preempt_point();
  }
}

// The devices whose completions were reported since the last call, in order. The usbh task itself may not report any:
// it would wait forever on a full event queue, which only that task empties.
static void assert_reported(uint8_t const* daddrs, unsigned count) {
  assert(report_count == count);
  for (unsigned i = 0; i < count; i++) { assert(reported[i] == daddrs[i]); }
  assert(task_reports == 0);
  report_count = 0;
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
  in_flight_ed = NULL;
  memset(buffer, CPU_BYTE, sizeof(buffer));
  report_count = task_reports = 0;
  frozen = retire = task_waiting = false;
  irq_enable = irq_from = retire_code = 0;
  irq_status = irq_clear = accesses = clear_delay = 0;
  frames = first_frame;
  assert(hcd_init(0, NULL));
}

// Another task of higher priority opens an endpoint of device 4 and starts a transfer as soon as a TD is free
static unsigned preempt_point(void) {
  if (task_waiting && !isr_running && !ohci_data.gtd_pool[0].used) {
    task_waiting = false;
    open_ep(4, 0x81, TUSB_XFER_INTERRUPT, MPS);
    assert(ohci_data.gtd_pool[0].used);
    assert(hcd_edpt_xfer(0, 4, 0x81, buffer[4], MPS));
  }
  return 0;
}

// An open endpoint holds the TD at its tail, and one for a transfer
static void assert_tds_used(unsigned count) {
  for (size_t i = 0; i < ED_MAX; i++) {
    ohci_ed_t const* ed = &ohci_data.ed_pool[i];
    assert(!ed->w0.used || ((ohci_gtd_t*)(uintptr_t)ed->td_tail)->used);
  }
  for (size_t i = 0; i < GTD_MAX; i++) { count -= ohci_data.gtd_pool[i].used; }
  assert(count == 0);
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

// The device's transfer completes during the close. Its TD has left the done queue on return, unreported: else the ISR
// may find its ED reused, or a new control transfer overwrites it. The interrupt is held off for `irq_delay` frames,
// with `other_first` the one for another device's transfer that completed before.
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
  assert((ohci_data.hcca.done_head != 0) == other_first && in_flight[type == TUSB_XFER_CONTROL ? 0 : 2] != NULL);

  hcd_device_close(0, daddr);
  assert_buffer(0, DMA_BYTE);
  assert(regs.done_head == 0 && ohci_data.hcca.done_head == 0);

  // the ED now belongs to a new device with nothing queued: the interrupt, taken at last, reports nothing for it
  uint8_t const new_daddr = (type == TUSB_XFER_CONTROL) ? daddr : 3;
  open_ep(new_daddr, tu_edpt_number(ep_addr) ? ep_addr : 0, type, MPS);
  assert(ed_from_addr(new_daddr, ep_addr) == ed);
  irq_from = 0;
  run_frames(4);
  assert_reported((uint8_t[]) { 2 }, other_first);
  assert(!(irq_enable & OHCI_INT_SOF_MASK)); // else there is an interrupt in every frame

  // and its own transfer is reported
  assert(hcd_edpt_xfer(0, new_daddr, ep_addr, buffer[0], MPS));
  run_frames(4);
  assert_reported(&new_daddr, 1);
}

// Transfers of devices 1 to 3 complete before and during the close of device 1, with the interrupt held off. Those of
// the devices still open are reported once, in the order they completed, also after another close.
static void test_others_reported(bool close_second) {
  reset();
  retire = true;
  irq_from = UINT_MAX;
  open_ep(3, 0x81, TUSB_XFER_INTERRUPT, MPS);
  open_ep(2, 0x81, TUSB_XFER_BULK, MPS);
  open_ep(1, 0x81, TUSB_XFER_BULK, MPS);
  open_ep(1, 0, TUSB_XFER_CONTROL, MPS);
  open_ep(2, 0, TUSB_XFER_CONTROL, MPS);
  assert(hcd_edpt_xfer(0, 3, 0x81, buffer[0], MPS));
  run_frames(2);
  assert(ohci_data.hcca.done_head != 0);
  assert(hcd_edpt_xfer(0, 2, 0x81, buffer[1], MPS));
  run_frames(2);
  assert(regs.done_head != 0);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer[2], MPS));
  assert(hcd_edpt_xfer(0, 1, 0x80, buffer[3], MPS));
  run_frames(1);

  hcd_device_close(0, 1);
  assert(regs.done_head == 0 && ohci_data.hcca.done_head == 0);
  assert_reported(NULL, 0);
  assert(hcd_edpt_xfer(0, 2, 0x80, buffer[5], MPS));
  run_frames(2); // device 2 is done again, behind what the first close kept
  if (close_second) { hcd_device_close(0, 2); }
  irq_from = 0;
  run_frames(2);
  if (close_second) {
    assert_reported((uint8_t[]) { 3 }, 1);
  } else {
    assert_reported((uint8_t[]) { 3, 2, 2 }, 3);
  }
  assert_tds_used(close_second ? 1 : 2);
  run_frames(4);
  assert_reported(NULL, 0);
}

// Another task takes a TD the close just freed, with the transfer still queued or, with `is_retired`, on the done queue
// ahead of another device's one
static void test_td_reused_at_once(bool is_retired) {
  reset();
  retire = is_retired;
  open_ep(1, 0x81, TUSB_XFER_BULK, MPS);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer[0], MPS));
  open_ep(2, 0x81, TUSB_XFER_INTERRUPT, MPS);
  assert(hcd_edpt_xfer(0, 2, 0x81, buffer[1], MPS));
  run_frames(1);
  irq_from = is_retired ? UINT_MAX : 0;
  task_waiting = true;
  hcd_device_close(0, 1);
  assert(!task_waiting);
  assert_tds_used(4); // two of device 2 and of device 4 each, none of device 1

  retire = true;
  irq_from = 0;
  run_frames(6);
  assert_tds_used(2);
  assert_reported((uint8_t[]) { 2, 4 }, 2);
}

// LPC546xx errata USB.5: the NextTD of a failed TD is not updated. Here it leads to a TD the close kept.
static void test_broken_done_queue(void) {
  reset();
  retire = true;
  irq_from = UINT_MAX;
  open_ep(2, 0x81, TUSB_XFER_BULK, MPS);
  open_ep(3, 0x81, TUSB_XFER_INTERRUPT, MPS);
  assert(hcd_edpt_xfer(0, 2, 0x81, buffer[0], MPS));
  run_frames(2);
  hcd_device_close(0, 1);
  assert(ohci_data.done_list != 0);
  assert(hcd_edpt_xfer(0, 3, 0x81, buffer[1], MPS));
  run_frames(2);
  ((ohci_gtd_t*)(uintptr_t)ohci_data.hcca.done_head)->next = ohci_data.done_list;
  irq_from = 0;
  run_frames(2);
  assert_reported((uint8_t[]) { 2, 3 }, 2);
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

// CLEAR_FEATURE(ENDPOINT_HALT) reset the device's toggle: the host's follows on an ED that is halted or idle
static void test_clear_stall(uint8_t type, bool halted, bool frames_start) {
  reset();
  open_ep(1, 0x81, type, MPS);
  ohci_ed_t* ed = ed_from_addr(1, 0x81);
  ed->td_head.toggle = 1; // DATA0 was the last packet of the previous transfer
  ed->td_head.halted = halted;
  ohci_ed_word2_t const head = ed->td_head;
  in_flight_ed = halted ? NULL : ed; // the controller may be reading the ED until the next frame
  frozen = !frames_start;

  assert(hcd_edpt_clear_stall(0, 1, 0x81));
  assert(!ed->td_head.toggle && !ed->td_head.halted && !ed->w0.skip);
  assert((ed->td_head.address & ~0x0fu) == (head.address & ~0x0fu));

  if (frames_start) {
    assert(hcd_edpt_xfer(0, 1, 0x81, buffer[0], MPS)); // runs again
    run_frames(2);
    assert_buffer(0, DMA_BYTE);
  }
}

// Any error halts the ED, but the next transfer runs, with the toggle kept. After a STALL only endpoint 0 does.
static void test_xfer_after_error(uint8_t ep_addr, uint8_t type, uint32_t code) {
  reset();
  bool const is_control = (type == TUSB_XFER_CONTROL);
  open_ep(1, is_control ? 0 : ep_addr, type, MPS);
  ohci_ed_t* ed = ed_from_addr(1, ep_addr);
  ed->td_head.toggle = 1;
  retire = true;
  retire_code = code;
  assert(hcd_edpt_xfer(0, 1, ep_addr, buffer[0], MPS));
  run_frames(4);
  assert_buffer(0, CPU_BYTE);
  assert_reported((uint8_t[]) { 1 }, 1);
  assert(last_result == (code == OHCI_CCODE_STALL ? XFER_RESULT_STALLED : XFER_RESULT_FAILED));
  // endpoint 0 stays halted until its next TD, which also sets its toggle
  assert(ed->td_head.halted == (is_control || code == OHCI_CCODE_STALL));
  assert(is_control || ed->td_head.toggle);

  retire_code = OHCI_CCODE_NO_ERROR;
  assert(hcd_edpt_xfer(0, 1, ep_addr, buffer[1], MPS));
  run_frames(4);
  assert_buffer(1, (!is_control && code == OHCI_CCODE_STALL) ? CPU_BYTE : DMA_BYTE);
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
  test_others_reported(false);
  test_others_reported(true);
  test_td_reused_at_once(false);
  test_td_reused_at_once(true);
  test_broken_done_queue();
  test_other_device_continues();
  test_no_leak();
  test_no_frames();
  for (unsigned i = 0; i < 3; i++) { // halted, idle, idle without frames
    test_clear_stall(TUSB_XFER_BULK, i == 0, i != 2);
    test_clear_stall(TUSB_XFER_INTERRUPT, i == 0, i != 2);
  }
  test_xfer_after_error(0x81, TUSB_XFER_BULK, OHCI_CCODE_DEVICE_NOT_RESPONDING);
  test_xfer_after_error(0x81, TUSB_XFER_INTERRUPT, OHCI_CCODE_DATA_TOGGLE_MISMATCH);
  test_xfer_after_error(0x81, TUSB_XFER_BULK, OHCI_CCODE_STALL);
  test_xfer_after_error(0x80, TUSB_XFER_CONTROL, OHCI_CCODE_DEVICE_NOT_RESPONDING);
  test_xfer_after_error(0x80, TUSB_XFER_CONTROL, OHCI_CCODE_STALL);
  puts("OHCI device close, clear stall and transfer after error checks passed");
  return 0;
}
