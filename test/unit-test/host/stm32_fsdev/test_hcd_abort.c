// SPDX-License-Identifier: MIT
// Abort and close of the fsdev host driver against a model of its channel registers (RM0444 USB_CHEPnR): STAT and DTOG
// are written as toggles, the controller changes them too. usbh releases the endpoint when hcd_edpt_abort_xfer()
// returns true: not before the completion of a transfer that is done, whose event is already queued.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "portable/st/stm32_fsdev/fsdev_common.c"
#include "portable/st/stm32_fsdev/hcd_stm32_fsdev.c"

#define HW_READ    0x80000000u // reserved bit, never set in a value the driver writes
#define HW_TOGGLES (CH_STAT_MASK(TUSB_DIR_IN) | CH_STAT_MASK(TUSB_DIR_OUT) | U_EP_DTOG_RX | U_EP_DTOG_TX)
#define HW_FLAGS   (U_EP_CTR_RX | U_EP_CTR_TX | U_EP_ERRRX | U_EP_ERRTX) // cleared by writing 0

static uint32_t regs[0x60 / 4]; // what the driver reads and writes
static uint32_t channel_hw[FSDEV_EP_COUNT];
uint32_t test_pma[2048 / 4];

static uint8_t buffer[64];
static unsigned events;
static bool irq_enabled;
static void (*irq_pending)(void); // an interrupt that comes just before the driver masks it

// The transaction of channel 0 on the bus, and the frames: time is counted in register accesses
#define FRAME_LENGTH 16u
static tusb_dir_t bus_dir;
static ep_stat_t bus_answer; // DISABLED: ACK
static bool bus_busy;
static uint32_t device_toggle;
static bool frames_run;
static unsigned frame_time, frame_number;
static unsigned bus_end_at; // time in the frame a transaction ends at
static unsigned accesses;
static unsigned pause_at; // register access before which another interrupt holds the CPU for half a frame

static void bus_end(void);
static void frame_start(void);

uintptr_t test_usb_base(void) {
  for (unsigned i = 0; i < FSDEV_EP_COUNT; i++) {
    if (!(regs[i] & HW_READ)) {
      uint32_t const old = channel_hw[i];
      channel_hw[i] = (regs[i] & ~(HW_TOGGLES | HW_FLAGS)) | ((old ^ regs[i]) & HW_TOGGLES) |
                      (old & regs[i] & HW_FLAGS);
      regs[i]       = HW_READ;
    }
  }
  accesses++;
  for (unsigned time = (accesses == pause_at) ? 1 + FRAME_LENGTH / 2 : 1; frames_run && time > 0; time--) {
    frame_time++;
    if (frame_time == bus_end_at || frame_time == FRAME_LENGTH) { // no transaction runs past the end of a frame
      bus_end();
    }
    if (frame_time == FRAME_LENGTH) {
      frame_start();
    }
  }
  fsdev_regs_t* const usb = (fsdev_regs_t*) regs;
  usb->FNR  = frame_number & U_FNR_FN;
  usb->ISTR = 0;
  for (unsigned i = 0; i < FSDEV_EP_COUNT; i++) {
    regs[i] = channel_hw[i] | HW_READ;
    if (channel_hw[i] & (U_EP_CTR_RX | U_EP_CTR_TX)) {
      usb->ISTR = U_ISTR_CTR | i;
    }
  }
  return (uintptr_t) regs;
}

static ep_stat_t hw_stat(tusb_dir_t dir) {
  (void) test_usb_base();
  return (ep_stat_t) ((channel_hw[0] & CH_STAT_MASK(dir)) / (CH_STAT_MASK(dir) / 3u));
}

static void hw_set_stat(tusb_dir_t dir, ep_stat_t stat) {
  channel_hw[0] = (channel_hw[0] & ~CH_STAT_MASK(dir)) | (CH_STAT_MASK(dir) / 3u * stat);
}

// The transaction on the bus ends. That of a channel disabled since sets no CTR; whether STAT still takes the answer is
// not documented: assume so
static void bus_end(void) {
  if (!bus_busy) {
    return;
  }
  bus_busy = false;
  if (bus_answer == EP_STAT_DISABLED) {
    channel_hw[0] ^= CH_DTOG_MASK(bus_dir);
    device_toggle ^= CH_DTOG_MASK(bus_dir);
  }
  if ((channel_hw[0] & CH_STAT_MASK(bus_dir)) == CH_STAT_MASK(bus_dir)) {
    channel_hw[0] |= (bus_dir == TUSB_DIR_IN) ? U_EP_CTR_RX : U_EP_CTR_TX;
  }
  hw_set_stat(bus_dir, bus_answer);
}

static void bus_start(tusb_dir_t dir, ep_stat_t answer) {
  assert(hw_stat(dir) == EP_STAT_VALID);
  bus_dir    = dir;
  bus_answer = answer;
  bus_busy   = true;
}

// A NAKed channel is retried
static void frame_start(void) {
  frame_time = 0;
  frame_number++;
  if ((channel_hw[0] & CH_STAT_MASK(bus_dir)) == CH_STAT_MASK(bus_dir) / 3u * EP_STAT_NAK) {
    hw_set_stat(bus_dir, EP_STAT_VALID);
  }
  bus_busy = (channel_hw[0] & CH_STAT_MASK(bus_dir)) == CH_STAT_MASK(bus_dir);
}

void test_irq_set(int enabled) {
  if (!enabled && irq_enabled && irq_pending != NULL) {
    void (*const isr)(void) = irq_pending;
    irq_pending = NULL;
    isr();
  }
  irq_enabled = enabled;
  if (enabled && (((fsdev_regs_t*) test_usb_base())->ISTR & U_ISTR_CTR)) {
    hcd_int_handler(0, true);
  }
}

void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  assert(event->event_id == HCD_EVENT_XFER_COMPLETE);
  events++;
}

tusb_speed_t tuh_speed_get(uint8_t daddr) {
  (void) daddr;
  return TUSB_SPEED_FULL;
}

void tusb_time_delay_ms_api(uint32_t ms) {
  (void) ms;
}

void tu_hwfifo_read(const volatile void* hwfifo, uint8_t* dest, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) hwfifo;
  (void) access_mode;
  memset(dest, 0, len);
}

void tu_hwfifo_write(volatile void* hwfifo, const uint8_t* src, uint16_t len, const tu_hwfifo_access_t* access_mode) {
  (void) hwfifo;
  (void) src;
  (void) len;
  (void) access_mode;
}

// The device ACKs the packet of channel 0: end of a transfer of up to one packet
static void ack(tusb_dir_t dir) {
  bus_start(dir, EP_STAT_DISABLED);
  bus_end();
  hcd_int_handler(0, true);
}

static void ack_in(void) {
  ack(TUSB_DIR_IN);
}

static void ack_out(void) {
  ack(TUSB_DIR_OUT);
}

static void open_ep(uint8_t ep_addr, uint8_t type) {
  memset(regs, 0, sizeof(regs));
  memset(channel_hw, 0, sizeof(channel_hw));
  device_toggle = 0;
  memset(&_hcd_data, 0, sizeof(_hcd_data));
  _hcd_data.connected = true;
  events      = 0;
  irq_enabled = true;
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = {.xfer = type}, .wMaxPacketSize = 64
  };
  assert(hcd_edpt_open(0, 1, &desc));
}

static void test_abort(uint8_t ep_addr, void (*ack_packet)(void)) {
  open_ep(ep_addr, TUSB_XFER_BULK);
  assert(!hcd_edpt_abort_xfer(0, 1, ep_addr)); // nothing submitted yet

  assert(hcd_edpt_xfer(0, 1, ep_addr, buffer, 8));
  assert(hcd_edpt_abort_xfer(0, 1, ep_addr) && irq_enabled);
  assert(!hcd_edpt_abort_xfer(0, 1, ep_addr) && events == 0);

  assert(hcd_edpt_xfer(0, 1, ep_addr, buffer, 8));
  ack_packet();
  assert(events == 1 && !hcd_edpt_abort_xfer(0, 1, ep_addr));

  // completes as the abort starts
  assert(hcd_edpt_xfer(0, 1, ep_addr, buffer, 8));
  irq_pending = ack_packet;
  assert(!hcd_edpt_abort_xfer(0, 1, ep_addr) && irq_enabled && events == 2);
}

static void nothing_left(tusb_dir_t dir) {
  assert(!bus_busy && hw_stat(dir) == EP_STAT_DISABLED && events == 0 && irq_enabled);
  assert(!(channel_hw[0] & (U_EP_CTR_RX | U_EP_CTR_TX)) && !_hcd_data.channel[0].in.allocated &&
         !_hcd_data.channel[0].out.allocated);
}

// Abort or close while a transaction is on the bus that ends later in the frame, or while the channel waits for the
// next frame after a NAK. Another interrupt pauses the driver before each of its register accesses in turn, or never
static void test_race(uint8_t ep_addr, ep_stat_t answer, bool nak_pending, bool close, unsigned start, unsigned end) {
  tusb_dir_t const dir = tu_edpt_dir(ep_addr);
  for (unsigned pause = 0; pause <= 3 * FRAME_LENGTH; pause++) {
    open_ep(ep_addr, TUSB_XFER_BULK);
    assert(hcd_edpt_xfer(0, 1, ep_addr, buffer, sizeof(buffer)));
    bus_start(dir, answer);
    if (nak_pending) {
      bus_busy = false;
      hw_set_stat(dir, EP_STAT_NAK);
    }
    bus_end_at = end;
    frame_time = start;
    frames_run = true;
    accesses   = 0;
    pause_at   = pause;
    if (close) {
      hcd_device_close(0, 1);
    } else {
      assert(hcd_edpt_abort_xfer(0, 1, ep_addr));
    }
    frames_run = false;
    pause_at   = 0;
    nothing_left(dir);

    // the next transfer goes on from the toggle of the device
    if (!close) {
      assert(hcd_edpt_xfer(0, 1, ep_addr, buffer, sizeof(buffer)) && hw_stat(dir) == EP_STAT_VALID);
      assert((channel_hw[0] & CH_DTOG_MASK(dir)) == device_toggle);
    }
  }
}

static void test_races(uint8_t ep_addr, bool close) {
  // the scheduler leaves the bus idle at the end of a frame: without a pause the driver sees a late NAK in time
  unsigned const nak_end = FRAME_LENGTH - 4;
  for (unsigned start = 0; start < FRAME_LENGTH; start++) {
    for (unsigned end = start + 1; end <= FRAME_LENGTH; end++) {
      test_race(ep_addr, EP_STAT_DISABLED, false, close, start, end); // ACK
      test_race(ep_addr, EP_STAT_DISABLED, true, close, start, end);
      if (end <= nak_end) {
        test_race(ep_addr, EP_STAT_NAK, false, close, start, end);
        test_race(ep_addr, EP_STAT_NAK, true, close, start, end);
      }
    }
  }
}

// No frame to wait for: the bus is stopped, or the device is gone
static void test_no_frames(void) {
  open_ep(0x81, TUSB_XFER_BULK);
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8) && hcd_edpt_abort_xfer(0, 1, 0x81));
  assert(hcd_edpt_xfer(0, 1, 0x81, buffer, 8));
  _hcd_data.connected = false;
  accesses            = 0;
  hcd_device_close(0, 1);
  assert(accesses < 16);
  nothing_left(TUSB_DIR_IN);
}

// EP0 is one endpoint with both directions: an abort is for one of them, a close for either
static void test_control(void) {
  open_ep(0, TUSB_XFER_CONTROL);
  assert(hcd_edpt_xfer(0, 1, 0x80, buffer, 8));
  assert(!hcd_edpt_abort_xfer(0, 1, 0x00) && _hcd_data.channel[0].in.allocated);
  assert(hcd_edpt_abort_xfer(0, 1, 0x80) && !_hcd_data.channel[0].in.allocated);

  assert(hcd_edpt_xfer(0, 1, 0x80, buffer, 8));
  hcd_device_close(0, 1);
  assert(irq_enabled && !_hcd_data.channel[0].in.allocated && events == 0);
}

int main(void) {
  test_abort(0x81, ack_in);
  test_abort(0x01, ack_out);
  test_races(0x01, false);
  test_races(0x81, false);
  test_races(0x01, true);
  test_races(0x81, true);
  test_no_frames();
  test_control();
  puts("stm32_fsdev host abort: ok");
  return 0;
}
