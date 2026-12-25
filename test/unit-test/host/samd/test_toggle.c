// SPDX-License-Identifier: MIT
// Data toggles of the SAMD host driver against a device that keeps one per endpoint. The controller has one per pipe,
// which it toggles after each packet (SAM D5x/E5x rev K 38.13.5 PSTATUS.DTGL).
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "tusb_option.h"
#include "common/tusb_common.h"
#include "portable/microchip/samd/hcd_samd.c"

static Usb regs;
uint32_t test_fuses;
static uint8_t buffer[64];
static bool device_toggle[3][2]; // by endpoint number and direction
static unsigned events;

// Apply the register writes of the access before
Usb* test_usb(void) {
  for (unsigned i = 0; i < USB_PIPE_NUM; i++) {
    regs.HOST.HostPipe[i].PSTATUS.reg |= regs.HOST.HostPipe[i].PSTATUSSET.reg;
    regs.HOST.HostPipe[i].PSTATUS.reg &= (uint8_t) ~regs.HOST.HostPipe[i].PSTATUSCLR.reg;
    regs.HOST.HostPipe[i].PSTATUSSET.reg = regs.HOST.HostPipe[i].PSTATUSCLR.reg = 0;
  }
  return &regs;
}

void hcd_event_handler(hcd_event_t const* event, bool in_isr) {
  (void) in_isr;
  assert(event->event_id == HCD_EVENT_XFER_COMPLETE && event->xfer_complete.result == XFER_RESULT_SUCCESS);
  events++;
}

static unsigned running_pipe(void) {
  unsigned pipe = USB_PIPE_NUM;
  for (unsigned i = 0; i < USB_PIPE_NUM; i++) {
    if (!USB->HOST.HostPipe[i].PSTATUS.bit.PFREEZE) {
      assert(pipe == USB_PIPE_NUM);
      pipe = i;
    }
  }
  assert(pipe < USB_PIPE_NUM);
  return pipe;
}

// One packet that host and device agree on
static void transfer(uint8_t daddr, uint8_t ep_addr) {
  bool* const toggle = &device_toggle[tu_edpt_number(ep_addr)][tu_edpt_dir(ep_addr)];
  assert(hcd_edpt_xfer(0, daddr, ep_addr, buffer, 8));
  unsigned const pipe = running_pipe();
  assert(regs.HOST.HostPipe[pipe].PSTATUS.bit.DTGL == *toggle);
  assert(regs.HOST.HostPipe[pipe].PCFG.bit.PTYPE == USB_HOST_PTYPE_BULK);

  regs.HOST.HostPipe[pipe].PSTATUS.bit.DTGL ^= 1;
  *toggle = !*toggle;
  usb_pipe_table[pipe].HostDescBank[0].PCKSIZE.bit.BYTE_COUNT = 8;
  regs.HOST.HostPipe[pipe].PINTFLAG.reg = USB_HOST_PINTFLAG_TRCPT0;
  events = 0;
  hcd_int_handler(0, true);
  regs.HOST.HostPipe[pipe].PINTFLAG.reg = 0; // write 1 to clear
  assert(events == 1);
}

static void open_ep_size(uint8_t daddr, uint8_t ep_addr, uint8_t type, uint16_t mps) {
  tusb_desc_endpoint_t const desc = {
    .bLength = sizeof(desc), .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = ep_addr,
    .bmAttributes = {.xfer = type}, .wMaxPacketSize = mps
  };
  assert(hcd_edpt_open(0, daddr, &desc));
}

static void open_ep(uint8_t daddr, uint8_t ep_addr, uint8_t type) {
  open_ep_size(daddr, ep_addr, type, 64);
}

static unsigned pipes_used(void) {
  unsigned used = 0;
  for (unsigned i = 0; i < USB_PIPE_NUM; i++) { used += usb_pipe_status_table[i].dev_addr != UINT8_MAX; }
  return used;
}

static void test_bulk(uint8_t ep_out, uint8_t ep_in) {
  memset(&regs, 0, sizeof(regs));
  memset(device_toggle, 0, sizeof(device_toggle));
  samd_free_all_pipes();
  open_ep(1, ep_out, TUSB_XFER_BULK);
  open_ep(1, ep_in, TUSB_XFER_BULK);

  // MSC command, data and status, twice
  for (unsigned i = 0; i < 2; i++) {
    transfer(1, ep_out);
    transfer(1, ep_in);
    transfer(1, ep_in);
  }

  // Reset Recovery: Clear HALT resets both toggles of the device
  transfer(1, ep_out);
  transfer(1, ep_in);
  memset(device_toggle, 0, sizeof(device_toggle));
  assert(hcd_edpt_clear_stall(0, 1, ep_in) && hcd_edpt_clear_stall(0, 1, ep_out));
  transfer(1, ep_out);
  transfer(1, ep_in);

  assert(pipes_used() == 2);
  hcd_device_close(0, 1);
  assert(pipes_used() == 0);
}

// Control transfers have one pipe for every device and both directions
static void test_control(void) {
  static uint8_t const setup[8] = {0x80, 6, 0, 1, 0, 0, 8, 0};
  memset(&regs, 0, sizeof(regs));
  samd_free_all_pipes();
  for (uint8_t daddr = 0; daddr < 3; daddr++) {
    open_ep(daddr, 0, TUSB_XFER_CONTROL);
    assert(hcd_setup_send(0, daddr, setup));
    USB->HOST.HostPipe[running_pipe()].PSTATUSSET.reg = USB_HOST_PSTATUSSET_PFREEZE;
    assert(hcd_edpt_xfer(0, daddr, 0x80, buffer, 8));
    USB->HOST.HostPipe[running_pipe()].PSTATUSSET.reg = USB_HOST_PSTATUSSET_PFREEZE;
    assert(hcd_edpt_xfer(0, daddr, 0, NULL, 0));
    USB->HOST.HostPipe[running_pipe()].PSTATUSSET.reg = USB_HOST_PSTATUSSET_PFREEZE;
    assert(pipes_used() == 1);
  }
}

// The stage that runs has the packet size of its device, on an enabled pipe
static unsigned control_stage(uint16_t mps, uint8_t size_code) {
  unsigned const pipe = running_pipe();
  assert(regs.HOST.HostPipe[pipe].PCFG.bit.PTYPE == USB_HOST_PTYPE_CTRL);
  assert(usb_pipe_table[pipe].HostDescBank[0].PCKSIZE.bit.SIZE == size_code);
  assert(usb_pipe_status_table[pipe].max_packet_size == mps);
  return pipe;
}

static void control_setup(uint8_t daddr, uint16_t mps, uint8_t size_code) {
  static uint8_t const setup[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
  assert(hcd_setup_send(0, daddr, setup));
  control_stage(mps, size_code);
}

static void control_data(uint8_t daddr, uint16_t mps, uint8_t size_code) {
  assert(hcd_edpt_xfer(0, daddr, 0x80, buffer, 18));
  unsigned const pipe = control_stage(mps, size_code);
  assert(usb_pipe_table[pipe].HostDescBank[0].PCKSIZE.bit.MULTI_PACKET_SIZE == mps);
}

static void stage_done(void) {
  USB->HOST.HostPipe[running_pipe()].PSTATUSSET.reg = USB_HOST_PSTATUSSET_PFREEZE;
}

static void control_in(uint8_t daddr, uint16_t mps, uint8_t size_code) {
  control_setup(daddr, mps, size_code);
  stage_done();
  control_data(daddr, mps, size_code);
  stage_done();
}

static void test_control_two_devices(void) {
  memset(&regs, 0, sizeof(regs));
  samd_free_all_pipes();
  open_ep_size(1, 0, TUSB_XFER_CONTROL, 64);
  control_in(1, 64, 3);
  open_ep_size(2, 0, TUSB_XFER_CONTROL, 8);
  control_in(2, 8, 0);
  control_in(1, 64, 3);
  control_in(2, 8, 0);
  hcd_device_close(0, 2); // had the pipe last
  control_in(1, 64, 3);
}

// Enumeration opens EP0 of a new device while a control transfer of another one is under way
static void test_control_open_between(void) {
  memset(&regs, 0, sizeof(regs));
  samd_free_all_pipes();
  open_ep_size(1, 0, TUSB_XFER_CONTROL, 64);
  control_setup(1, 64, 3);
  stage_done();
  open_ep_size(2, 0, TUSB_XFER_CONTROL, 8);
  control_data(1, 64, 3);
  stage_done();
  control_in(2, 8, 0);
}

static void test_control_open_during(void) {
  memset(&regs, 0, sizeof(regs));
  samd_free_all_pipes();
  open_ep_size(1, 0, TUSB_XFER_CONTROL, 64);
  control_setup(1, 64, 3);
  Usb const before = regs;
  open_ep_size(2, 0, TUSB_XFER_CONTROL, 8);
  control_stage(64, 3);
  assert(memcmp(&before, &regs, sizeof(regs)) == 0);
  stage_done();
  control_data(1, 64, 3);
  stage_done();
  control_in(2, 8, 0);
}

int main(void) {
  test_control_two_devices();
  test_control_open_between();
  test_control_open_during();
  test_bulk(0x01, 0x82);
  test_bulk(0x01, 0x81);
  test_control();
  puts("SAMD data toggles and EP0 sizes: ok");
  return 0;
}
