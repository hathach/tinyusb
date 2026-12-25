/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

/* Abort bulk IN transfers of a flash drive and check what tuh_edpt_abort_xfer() promises: see README.md.
 * The result is one line on the console, "ABORT_TEST PASS" or "ABORT_TEST FAIL <reason>". Nothing is written to the
 * drive.
 */

#include <stdio.h>
#include <string.h>

#include "bsp/board_api.h"
#include "tusb.h"
#include "class/msc/msc.h"
#include "host/hcd.h" // hcd_dcache_*(): the test reads a buffer the controller may still write

enum {
  TOKEN_LEN  = 8,
  TOKEN_MS   = 10000,
  ROUNDS     = 200,
  BLOCK_SIZE = 512,
  // The active phase must be able to abort a read under way: at high speed a block is one packet
  READ_SIZE  = BLOCK_SIZE * (TUH_OPT_HIGH_SPEED ? 8 : 1),
  FILL       = 0xA5,
  TIMEOUT_MS = 2000,
  // Some drives ignore requests after a reset: each costs a control timeout before usbh tries again
  MOUNT_MS   = 5 * CFG_TUH_CONTROL_TIMEOUT_MS,    // for the drive
  SETTLE_MS  = CFG_TUH_CONTROL_TIMEOUT_MS + 2000, // for another device after the last one
};

typedef struct {
  uint8_t daddr; // 0: none
  uint8_t ep_in;
  uint8_t ep_out;
} bulk_dev_t;

typedef struct {
  volatile uint8_t       cb_count;
  volatile xfer_result_t result;
  volatile uint32_t      len;
} xfer_state_t;

static bulk_dev_t drive;
static bulk_dev_t split_dev; // a full-speed device behind a high-speed hub

CFG_TUH_MEM_SECTION static struct {
  TUH_EPBUF_DEF(desc, BLOCK_SIZE);
  TUH_EPBUF_TYPE_DEF(msc_cbw_t, cbw);
  TUH_EPBUF_TYPE_DEF(msc_csw_t, csw);
  TUH_EPBUF_DEF(data, READ_SIZE);
  TUH_EPBUF_DEF(victim, READ_SIZE); // of the transfer to abort
} buf;

static xfer_state_t victim;
static uint8_t      victim_copy[READ_SIZE]; // what its buffer held right after the abort
static uint8_t      reference[READ_SIZE + BLOCK_SIZE]; // what the drive holds from LBA 0 on

//--------------------------------------------------------------------+
// Helper
//--------------------------------------------------------------------+
static void idle_ms(uint32_t ms) {
#if CFG_TUSB_OS == OPT_OS_FREERTOS
  vTaskDelay(pdMS_TO_TICKS(ms) + 1);
#else
  const uint32_t start = tusb_time_millis_api();
  do {
    tuh_task();
  } while (tusb_time_millis_api() - start < ms);
#endif
}

static void end_failed(void) {
  printf("\r\n");
  while (1) {
    idle_ms(1000);
  }
}

// Does not return
#define FAIL(...)                           \
  do {                                      \
    printf("ABORT_TEST FAIL " __VA_ARGS__); \
    end_failed();                           \
  } while (0)

static void xfer_cb(tuh_xfer_t* xfer) {
  xfer_state_t* state = (xfer_state_t*) xfer->user_data;
  state->result = xfer->result;
  state->len    = xfer->actual_len;
  state->cb_count++;
}

static bool submit(uint8_t daddr, uint8_t ep_addr, void* buffer, uint16_t len, xfer_state_t* state) {
  *state = (xfer_state_t) {.result = XFER_RESULT_INVALID};
  tuh_xfer_t xfer = {
    .daddr       = daddr,
    .ep_addr     = ep_addr,
    .buflen      = len,
    .buffer      = buffer,
    .complete_cb = xfer_cb,
    .user_data   = (uintptr_t) state,
  };
  return tuh_edpt_xfer(&xfer);
}

static bool wait_callback(const xfer_state_t* state) {
  const uint32_t start = tusb_time_millis_api();
  while (state->cb_count == 0) {
    if (tusb_time_millis_api() - start > TIMEOUT_MS) {
      return false;
    }
    idle_ms(0);
  }
  return true;
}

//--------------------------------------------------------------------+
// Bulk-only transport
//--------------------------------------------------------------------+
// Return the bytes transferred, or -1
static int drive_xfer(uint8_t ep_addr, void* buffer, uint16_t len) {
  static xfer_state_t state; // static: a transfer that timed out may still call back
  TU_VERIFY(submit(drive.daddr, ep_addr, buffer, len, &state) && wait_callback(&state), -1);
  return state.result == XFER_RESULT_SUCCESS ? (int) state.len : -1;
}

static bool send_command(const void* cmd, uint8_t cmd_len, uint32_t data_len) {
  static uint32_t tag;
  buf.cbw = (msc_cbw_t) {
    .signature = tu_htole32(MSC_CBW_SIGNATURE), .tag = ++tag, .total_bytes = tu_htole32(data_len),
    .dir = TUSB_DIR_IN_MASK, .cmd_len = cmd_len};
  memcpy(buf.cbw.command, cmd, cmd_len);
  return drive_xfer(drive.ep_out, &buf.cbw, sizeof(msc_cbw_t)) == sizeof(msc_cbw_t);
}

static bool send_read10(uint32_t lba, uint16_t len) {
  const scsi_read10_t cmd = {
    .cmd_code = SCSI_CMD_READ_10, .lba = tu_htonl(lba), .block_count = tu_htons(len / BLOCK_SIZE)};
  return send_command(&cmd, sizeof(cmd), len);
}

// Return the command's status, or -1
static int parse_status(const void* bytes) {
  msc_csw_t csw;
  memcpy(&csw, bytes, sizeof(csw));
  return (csw.signature == tu_htole32(MSC_CSW_SIGNATURE) && csw.tag == buf.cbw.tag) ? csw.status : -1;
}

static int read_status(void) {
  return drive_xfer(drive.ep_in, &buf.csw, sizeof(msc_csw_t)) == sizeof(msc_csw_t) ? parse_status(&buf.csw) : -1;
}

// Read a block into buf.data
static bool read_block(uint32_t lba) {
  return send_read10(lba, BLOCK_SIZE) && drive_xfer(drive.ep_in, buf.data, BLOCK_SIZE) == BLOCK_SIZE &&
         read_status() == 0;
}

static bool drive_ready(void) {
  const scsi_test_unit_ready_t test_unit_ready = {.cmd_code = SCSI_CMD_TEST_UNIT_READY};
  const scsi_request_sense_t   request_sense   = {.cmd_code = SCSI_CMD_REQUEST_SENSE, .alloc_length = 18};
  for (uint8_t i = 0; i < 20; i++) {
    TU_VERIFY(send_command(&test_unit_ready, sizeof(test_unit_ready), 0));
    const int status = read_status();
    if (status <= 0) {
      return status == 0;
    }
    TU_VERIFY(send_command(&request_sense, sizeof(request_sense), 18));
    TU_VERIFY(drive_xfer(drive.ep_in, buf.data, 18) >= 0 && read_status() >= 0);
    idle_ms(100);
  }
  return false;
}

//--------------------------------------------------------------------+
// Transfer to abort
//--------------------------------------------------------------------+
static void fill_victim(void) {
  memset(buf.victim, FILL, READ_SIZE);
  hcd_dcache_clean(buf.victim, READ_SIZE);
}

static void start_victim(char phase, unsigned round, const bulk_dev_t* dev, uint16_t len) {
  if (!submit(dev->daddr, dev->ep_in, buf.victim, len, &victim)) {
    FAIL("%c %u: transfer refused", phase, round);
  }
}

// The aborted transfer has called back once and the controller no longer writes its buffer
static void check_aborted(char phase, unsigned round) {
  hcd_dcache_clean_invalidate(buf.victim, READ_SIZE); // written by the DMA or, in slave mode, the CPU
  if (0 != memcmp(victim_copy, buf.victim, READ_SIZE)) {
    FAIL("%c %u: buffer written after the abort", phase, round);
  }
  if (victim.cb_count != 1 || victim.result != XFER_RESULT_ABORTED) {
    FAIL("%c %u: aborted, %u callbacks, result %u", phase, round, victim.cb_count, victim.result);
  }
}

// Return what the abort returned. If true, the caller repeats check_aborted() after the next transfers: one of them may
// be what makes the controller write the old buffer.
static bool abort_victim(char phase, unsigned round, const bulk_dev_t* dev) {
  TU_VERIFY(tuh_edpt_abort_xfer(dev->daddr, dev->ep_in));
  hcd_dcache_clean_invalidate(buf.victim, READ_SIZE);
  memcpy(victim_copy, buf.victim, READ_SIZE);
  (void) wait_callback(&victim);
  idle_ms(2);
  check_aborted(phase, round);
  return true;
}

// Abort a transfer the device has nothing for
static bool abort_idle(char phase, unsigned round, const bulk_dev_t* dev, uint16_t len) {
  fill_victim();
  start_victim(phase, round, dev, len);
  idle_ms(1 + round % 10);
  if (victim.cb_count != 0) {
    FAIL("%c %u: idle transfer ended, result %u len %u", phase, round, victim.result, (unsigned) victim.len);
  }
  TU_VERIFY(abort_victim(phase, round, dev));
  for (uint16_t i = 0; i < READ_SIZE; i++) {
    if (buf.victim[i] != FILL) {
      FAIL("%c %u: idle transfer got data", phase, round);
    }
  }
  return true;
}

// The abort returned false: the transfer goes on and calls back once, with what was read and nothing else
static void finish_victim(char phase, unsigned round, uint32_t lba, uint16_t len) {
  if (!wait_callback(&victim) || victim.result != XFER_RESULT_SUCCESS || victim.len != len) {
    FAIL("%c %u: not aborted, %u callbacks, result %u len %u", phase, round, victim.cb_count, victim.result,
         (unsigned) victim.len);
  }
  if (0 != memcmp(buf.victim, reference + lba * BLOCK_SIZE, len)) {
    FAIL("%c %u: not aborted, wrong data", phase, round);
  }
  if (read_status() != 0 || victim.cb_count != 1) {
    FAIL("%c %u: not aborted, bad status or %u callbacks", phase, round, victim.cb_count);
  }
}

static void check_block(char phase, unsigned round, uint32_t lba) {
  if (!read_block(lba)) {
    FAIL("%c %u: next read failed", phase, round);
  }
  if (0 != memcmp(buf.data, reference + lba * BLOCK_SIZE, BLOCK_SIZE)) {
    FAIL("%c %u: next read got wrong data", phase, round);
  }
}

//--------------------------------------------------------------------+
// Test phases
//--------------------------------------------------------------------+
// The drive has no command and NAKs
static void test_idle(void) {
  unsigned aborted = 0;
  for (unsigned round = 0; round < ROUNDS; round++) {
    const uint32_t lba = round & 1;
    if (abort_idle('I', round, &drive, BLOCK_SIZE)) {
      aborted++;
      check_block('I', round, lba);
      check_aborted('I', round);
    } else {
      static xfer_state_t refused;
      if (submit(drive.daddr, drive.ep_in, buf.data, BLOCK_SIZE, &refused)) {
        FAIL("I %u: not aborted, but the endpoint takes a transfer", round);
      }
      if (!send_read10(lba, BLOCK_SIZE)) {
        FAIL("I %u: command failed", round);
      }
      finish_victim('I', round, lba, BLOCK_SIZE);
    }
  }
  printf("idle: %u of %u aborted\r\n", aborted, ROUNDS);
}

// Run until the victim calls back, for at most `limit` passes
static uint32_t run_passes(uint32_t limit) {
  const uint32_t start  = tusb_time_millis_api();
  uint32_t       passes = 0;
  while (passes < limit && victim.cb_count == 0 && tusb_time_millis_api() - start < TIMEOUT_MS) {
#if CFG_TUSB_OS != OPT_OS_FREERTOS
    tuh_task();
#endif
    passes++;
  }
  return passes;
}

// The drive answers a READ10. The aborts are spread over the time a read takes.
static void test_active(void) {
  uint32_t read_passes = 0;
  for (unsigned i = 0; i < 4; i++) {
    fill_victim();
    if (!send_read10(0, READ_SIZE)) {
      FAIL("A: command failed");
    }
    start_victim('A', 0, &drive, READ_SIZE);
    read_passes = tu_max32(read_passes, run_passes(UINT32_MAX));
    finish_victim('A', 0, 0, READ_SIZE);
  }

  unsigned aborted = 0, whole = 0, partial = 0;
  uint32_t dropped = 0; // most bytes the drive sent that are in neither transfer's buffer
  for (unsigned round = 0; round < ROUNDS; round++) {
    const uint32_t lba      = round & 1;
    const uint8_t* expected = reference + lba * BLOCK_SIZE;
    fill_victim();
    if (!send_read10(lba, READ_SIZE)) {
      FAIL("A %u: command failed", round);
    }
    start_victim('A', round, &drive, READ_SIZE);
    (void) run_passes((uint32_t) ((uint64_t) read_passes * round / ROUNDS));
    if (!abort_victim('A', round, &drive)) {
      finish_victim('A', round, lba, READ_SIZE);
      continue;
    }

    // What the drive has not sent yet still comes, then the status. The packets before it went to the aborted transfer
    aborted++;
    const int len = drive_xfer(drive.ep_in, buf.data, READ_SIZE);
    if (len == READ_SIZE) {
      whole++;
      if (0 != memcmp(buf.data, expected, READ_SIZE) || read_status() != 0) {
        FAIL("A %u: wrong data or status after the abort", round);
      }
    } else {
      const int rest = len - (int) sizeof(msc_csw_t);
      if (rest < 0 || parse_status(buf.data + rest) != 0 ||
          0 != memcmp(buf.data, expected + READ_SIZE - rest, (size_t) rest)) {
        FAIL("A %u: wrong data or status after the abort, len %d", round, len);
      }
      partial += (rest != 0);
      int kept = 0;
      while (kept < READ_SIZE - rest && victim_copy[kept] == expected[kept]) {
        kept++;
      }
      dropped = tu_max32(dropped, (uint32_t) (READ_SIZE - rest - kept));
    }
    check_aborted('A', round);
  }
  printf("active: %u of %u aborted, then %u whole reads, %u partial, up to %u bytes dropped\r\n", aborted, ROUNDS,
         whole, partial, (unsigned) dropped);
}

// As test_idle(), with split transactions. The other endpoints behind the same transaction translator must go on.
static void test_split(void) {
  unsigned aborted = 0;
  for (unsigned round = 0; round < ROUNDS; round++) {
    const bool is_aborted = abort_idle('S', round, &split_dev, 64);
    if (XFER_RESULT_SUCCESS != tuh_descriptor_get_device_sync(split_dev.daddr, buf.desc, sizeof(tusb_desc_device_t))) {
      FAIL("S %u: control request after the abort failed", round);
    }
    check_block('S', round, round & 1);
    if (is_aborted) {
      aborted++;
      check_aborted('S', round);
    }
  }
  printf("split: %u of %u aborted\r\n", aborted, ROUNDS);
}

//--------------------------------------------------------------------+
// Find the devices
//--------------------------------------------------------------------+
static bool is_split(uint8_t daddr) {
  tuh_bus_info_t dev, hub;
  return tuh_bus_info_get(daddr, &dev) && dev.hub_addr != 0 && dev.speed != TUSB_SPEED_HIGH &&
         tuh_bus_info_get(dev.hub_addr, &hub) && hub.speed == TUSB_SPEED_HIGH;
}

// Open the bulk endpoints of the first interface that has both
static void open_device(uint8_t daddr) {
  if (XFER_RESULT_SUCCESS != tuh_descriptor_get_configuration_sync(daddr, 0, buf.desc, BLOCK_SIZE)) {
    return;
  }
  const tusb_desc_configuration_t* desc_cfg = (const tusb_desc_configuration_t*) buf.desc;
  const uint8_t* desc_end = buf.desc + tu_min16(tu_le16toh(desc_cfg->wTotalLength), BLOCK_SIZE);
  bulk_dev_t     dev      = {0};
  bool           is_msc   = false;

  for (const uint8_t* p = buf.desc; tu_desc_in_bounds(p, desc_end); p = tu_desc_next(p)) {
    if (tu_desc_type(p) == TUSB_DESC_INTERFACE) {
      is_msc = ((const tusb_desc_interface_t*) p)->bInterfaceClass == TUSB_CLASS_MSC;
      dev    = (bulk_dev_t) {.daddr = daddr};
    } else if (tu_desc_type(p) == TUSB_DESC_ENDPOINT) {
      const tusb_desc_endpoint_t* ep = (const tusb_desc_endpoint_t*) p;
      if (ep->bmAttributes.xfer == TUSB_XFER_BULK && tuh_edpt_open(daddr, ep)) {
        *(tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN ? &dev.ep_in : &dev.ep_out) = ep->bEndpointAddress;
      }
      if (dev.ep_in != 0 && dev.ep_out != 0) {
        break;
      }
    }
  }
  if (dev.ep_in == 0 || dev.ep_out == 0) {
    return;
  }
  printf("%s addr %u%s\r\n", is_msc ? "drive" : "bulk device", daddr, is_split(daddr) ? ", split" : "");
  if (is_msc) {
    drive = dev;
  } else if (is_split(daddr)) {
    split_dev = dev;
  }
}

static void wait_devices(void) {
  const uint32_t begin_ms   = tusb_time_millis_api();
  uint32_t       mounted_ms = begin_ms;
  uint32_t       opened     = 0;
  while (drive.daddr == 0 ? tusb_time_millis_api() - begin_ms < MOUNT_MS
                          : tusb_time_millis_api() - mounted_ms < SETTLE_MS) {
    for (uint8_t daddr = 1; daddr <= CFG_TUH_DEVICE_MAX; daddr++) {
      if (tuh_mounted(daddr) && !(opened & TU_BIT(daddr))) {
        opened |= TU_BIT(daddr);
        open_device(daddr);
        mounted_ms = tusb_time_millis_api();
      }
    }
    idle_ms(10);
  }
}

static void run_test(void) {
  wait_devices();
  if (drive.daddr == 0) {
    FAIL("no flash drive");
  }
  if (!drive_ready()) {
    FAIL("drive not ready");
  }
  for (uint32_t lba = 0; lba < sizeof(reference) / BLOCK_SIZE; lba++) {
    if (!read_block(lba)) {
      FAIL("first read of block %u", (unsigned) lba);
    }
    memcpy(reference + lba * BLOCK_SIZE, buf.data, BLOCK_SIZE);
  }
  if (0 == memcmp(reference, reference + BLOCK_SIZE, BLOCK_SIZE)) {
    printf("blocks 0 and 1 are the same: data of an earlier read goes unnoticed\r\n");
  }

  test_idle();
  test_active();
  if (split_dev.daddr != 0) {
    test_split();
  } else {
    printf("split: not run, no full-speed device behind a high-speed hub\r\n");
  }
  printf("ABORT_TEST PASS\r\n");
}

//--------------------------------------------------------------------+
// Main
//--------------------------------------------------------------------+
// The HIL test types a token and takes only what follows its echo as this boot's output. USB is not started yet, so
// that a UART without an RX buffer loses nothing. Used by hand, the test starts by itself.
static void wait_token(void) {
  char           token[TOKEN_LEN + 1] = {0};
  uint32_t       len                  = 0;
  bool           received             = false;
  const uint32_t start_ms             = tusb_time_millis_api();
  while (!received && tusb_time_millis_api() - start_ms < TOKEN_MS) {
    const int ch = board_getchar();
    if (ch < 0) {
#if CFG_TUSB_OS == OPT_OS_FREERTOS
      vTaskDelay(1);
#endif
    } else if (ch == '\r' || ch == '\n') {
      received = (len == TOKEN_LEN); // else a part of one
      len      = 0;
    } else {
      if (len < TOKEN_LEN) {
        token[len] = (char) ch;
      }
      len++;
    }
  }
  printf("run %s\r\n", received ? token : "-");
}

static void init_tinyusb(void) {
  const tusb_rhport_init_t host_init = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_AUTO};
  board_delay(100); // wait for uart to be ready
  printf("ABORT_TEST starts in %u s\r\n", TOKEN_MS / 1000);
  wait_token();
  tusb_init(BOARD_TUH_RHPORT, &host_init);
  board_init_after_tusb();
}

#if CFG_TUSB_OS == OPT_OS_FREERTOS
static void usb_host_task(void* param) {
  (void) param;
  init_tinyusb();
  while (1) {
    tuh_task();
  }
}

static void test_task(void* param) {
  (void) param;
  while (!tuh_inited()) {
    vTaskDelay(1);
  }
  run_test();
  vTaskDelete(NULL);
}
#endif

int main(void) {
  board_init();
#if CFG_TUSB_OS == OPT_OS_FREERTOS
  xTaskCreate(usb_host_task, "usbh", 4096, NULL, configMAX_PRIORITIES - 1, NULL);
  xTaskCreate(test_task, "test", 4096, NULL, configMAX_PRIORITIES - 2, NULL);
#else
  init_tinyusb();
  run_test();
  while (1) {
    tuh_task();
  }
#endif
  return 0;
}

#ifdef ESP_PLATFORM
void app_main(void) {
  main();
}
#endif
