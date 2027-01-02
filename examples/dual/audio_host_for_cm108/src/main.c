/*
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tusb.h"
#include "bsp/board_api.h"
#include "app.h"
#include "hardware/clocks.h"
#include "pico/bootrom.h"
#include "pico/stdio_usb.h"
#include "pico/usb_reset_config.h"
#include "pio_usb.h"

#if !defined(PIO_USB_TX_MAX_PACKET_SIZE) || PIO_USB_TX_MAX_PACKET_SIZE < 192
#error "Pico-PIO-USB with full-speed isochronous IN and OUT support is required"
#endif

enum {
  CM108B_VID = 0x0d8c,
  CM108B_PID = 0x0012,
  CM108_GPIO3_MASK = 1u << 2,
  TONE_MAX_PEAK = 4096,
};

static uint8_t ptt_dev_addr;
static uint8_t ptt_hid_idx;
static bool ptt_requested;
static bool ptt_pending;
static bool ptt_in_flight;
static bool ptt_may_be_asserted;
static bool bootsel_requested;
static uint8_t ptt_report[4];

static bool tone_enabled;
static uint16_t tone_peak = 1024;
static bool recording;
static uint32_t record_remaining;
static uint32_t record_generation;
static uint32_t mic_peak;

void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t idx, const uint8_t *desc, uint16_t len) {
  (void)desc;
  (void)len;
  uint16_t vid, pid;
  if (tuh_vid_pid_get(dev_addr, &vid, &pid) && vid == CM108B_VID && pid == CM108B_PID &&
    tuh_hid_interface_protocol(dev_addr, idx) == HID_ITF_PROTOCOL_NONE) {
    ptt_dev_addr = dev_addr;
    ptt_hid_idx = idx;
    puts("CM108B HID mounted");
  }
}

void tuh_mount_cb(uint8_t dev_addr) {
  if (dev_addr == ptt_dev_addr) {
    ptt_pending = true;
  }
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t idx) {
  if (dev_addr == ptt_dev_addr && idx == ptt_hid_idx) {
    ptt_dev_addr = 0;
    ptt_requested = false;
    ptt_pending = false;
    ptt_in_flight = false;
    ptt_may_be_asserted = false;
  }
}

void tuh_hid_set_report_complete_cb(uint8_t dev_addr, uint8_t idx, uint8_t report_id,
                  uint8_t report_type, uint16_t len) {
  if (dev_addr != ptt_dev_addr || idx != ptt_hid_idx || report_id != 0 ||
    report_type != HID_REPORT_TYPE_OUTPUT || !ptt_in_flight) {
    return;
  }
  ptt_in_flight = false;
  if (len == sizeof(ptt_report)) {
    ptt_may_be_asserted = ptt_report[1] != 0;
    puts(ptt_report[1] ? "PTT asserted (CM108B GPIO3 high)" : "PTT released");
  } else {
    puts("CM108B HID rejected the PTT report");
  }
}

static void ptt_task(void) {
  if (!ptt_pending || ptt_in_flight || !ptt_dev_addr) {
    return;
  }

  // HID_OR1 sets the output level. HID_OR2 enables GPIO3 as an output.
  // GPIO3 high turns on Q1, which pulls the radio's RIG_PTT line low.
  ptt_report[1] = ptt_requested ? CM108_GPIO3_MASK : 0;
  ptt_report[2] = CM108_GPIO3_MASK;
  ptt_pending = false;
  ptt_in_flight = tuh_hid_set_report(ptt_dev_addr, ptt_hid_idx, 0, HID_REPORT_TYPE_OUTPUT,
                   ptt_report, sizeof(ptt_report));
  if (!ptt_in_flight) {
    puts("Could not submit CM108B PTT report");
  } else if (ptt_requested) {
    ptt_may_be_asserted = true;
  }
}

void tud_cdc_line_coding_cb(uint8_t interface, const cdc_line_coding_t *coding) {
  (void)interface;
  if (coding->bit_rate == PICO_USB_RESET_MAGIC_BAUD_RATE) {
    bootsel_requested = true;
    ptt_requested = false;
    ptt_pending = ptt_dev_addr != 0;
  }
}

static void bootsel_task(void) {
  if (!bootsel_requested || ptt_in_flight || (ptt_dev_addr && ptt_pending)) {
    return;
  }
  if (ptt_may_be_asserted) {
    puts("BOOTSEL cancelled: the PTT release report failed");
    bootsel_requested = false;
    return;
  }
  rom_reset_usb_boot(0, 0);
}

static void print_status(void) {
  const audio_app_status_t audio = audio_app_status();
  char status[240];
  const int length = snprintf(status, sizeof(status),
                              "HID=%s PTT=%s\r\n"
                              "Speaker=%luHz tone=%s peak=%u packets=%lu\r\n"
                              "Mic=%luHz ch=%u peak=%lu packets=%lu\r\n",
                              ptt_dev_addr ? "connected" : "disconnected",
                              ptt_in_flight || ptt_pending ? "pending" : ptt_may_be_asserted ? "on" : "off",
                              (unsigned long)audio.spk_rate, tone_enabled ? "on" : "off", tone_peak,
                              (unsigned long)audio.spk_packets, (unsigned long)audio.mic_rate,
                              audio.mic_channels, (unsigned long)mic_peak, (unsigned long)audio.mic_packets);
  if (!tud_cdc_connected()) {
    fputs(status, stdout);
  } else if (length > 0 && length < (int)sizeof(status) && tud_cdc_write_available() >= (uint32_t)length) {
    tud_cdc_write(status, (uint32_t)length);
    tud_cdc_write_flush();
  }
  mic_peak = 0;
}

static void begin_recording(const char *duration) {
  char *end;
  const unsigned long seconds = strtoul(duration, &end, 10);
  if (duration[0] < '0' || duration[0] > '9' || seconds == 0 || seconds > 60 || *end) {
    puts("ERR usage: record <seconds 1-60>");
    return;
  }
  const audio_app_status_t audio = audio_app_status();
  if (!tud_cdc_connected() || !audio.mic_rate) {
    puts("ERR recording requires USB serial and an active mic");
    return;
  }

  char header[64];
  record_remaining = audio.mic_rate * seconds;
  const int length = snprintf(header, sizeof(header), "PCM %lu %u %lu\r\n",
                              (unsigned long)audio.mic_rate, audio.mic_channels, (unsigned long)record_remaining);
  if (tud_cdc_write_available() < (uint32_t)length) {
    puts("ERR USB serial is busy");
    return;
  }
  // Reserve CDC for raw PCM; firmware messages still go to the header UART.
  stdio_set_driver_enabled(&stdio_usb, false);
  tud_cdc_write(header, (uint32_t)length);
  tud_cdc_write_flush();
  record_generation = audio.mic_generation;
  recording = true;
}

static void end_recording(void) {
  stdio_set_driver_enabled(&stdio_usb, true);
  recording = false;
}

static void capture_task(void) {
  const audio_app_status_t audio = audio_app_status();
  if (recording && (!tud_cdc_connected() || !audio.mic_rate || audio.mic_generation != record_generation)) {
    end_recording();
    puts("ERR microphone recording interrupted");
  }
  if (!audio.mic_rate) {
    return;
  }
  if (recording && record_remaining == 0) {
    static const char trailer[] = "\r\nEND\r\n";
    if (tud_cdc_write_available() < sizeof(trailer) - 1) {
      return;
    }
    tud_cdc_write(trailer, sizeof(trailer) - 1);
    tud_cdc_write_flush();
    end_recording();
  }

  int16_t samples[128];
  const uint32_t frame_bytes = audio.mic_channels * sizeof(samples[0]);
  const uint32_t available = audio_app_capture_available();
  uint32_t limit = TU_MIN(available, sizeof(samples) / frame_bytes);
  if (recording && available >= CFG_TUH_AUDIO_STREAM_BUFSIZE / frame_bytes) {
    end_recording();
    puts("ERR microphone FIFO overrun");
  }
  if (recording) {
    limit = TU_MIN(limit, TU_MIN(record_remaining, tud_cdc_write_available() / frame_bytes));
  }
  if (limit == 0) {
    return;
  }
  const uint32_t frames = audio_app_capture_read(samples, limit);
  for (uint32_t i = 0; i < frames * audio.mic_channels; ++i) {
    mic_peak = TU_MAX(mic_peak, (uint32_t)abs(samples[i]));
  }
  if (recording && frames) {
    tud_cdc_write(samples, frames * frame_bytes);
    tud_cdc_write_flush();
    record_remaining -= frames;
  }
}

static void run_command(const char *command) {
  if ((strcmp(command, "ptt on") == 0 || strcmp(command, "ptt off") == 0 ||
    strcmp(command, "ptt toggle") == 0 || strcmp(command, "0") == 0 ||
    strcmp(command, "1") == 0) && !bootsel_requested) {
    if (!ptt_dev_addr) {
      puts("ERR CM108B HID is disconnected");
      return;
    }
    if (strcmp(command, "ptt toggle") == 0) {
      ptt_requested = !ptt_requested;
    } else {
      ptt_requested = strcmp(command, "ptt on") == 0 || command[0] == '1';
    }
    ptt_pending = true;
  } else if (strcmp(command, "status") == 0 || strcmp(command, "?") == 0) {
    print_status();
  } else if (strcmp(command, "tone on") == 0 || strcmp(command, "tone off") == 0) {
    tone_enabled = strcmp(command, "tone on") == 0;
    audio_app_set_tone_peak(tone_enabled ? tone_peak : 0);
  } else if (strcmp(command, "+") == 0 || strcmp(command, "level up") == 0) {
    tone_peak = TU_MIN(tone_peak * 2, TONE_MAX_PEAK);
    audio_app_set_tone_peak(tone_enabled ? tone_peak : 0);
  } else if (strcmp(command, "-") == 0 || strcmp(command, "level down") == 0) {
    tone_peak = TU_MAX(tone_peak / 2, 64);
    audio_app_set_tone_peak(tone_enabled ? tone_peak : 0);
  } else if (strncmp(command, "record ", 7) == 0) {
    begin_recording(command + 7);
  } else {
    puts("Commands: help, status, ptt on|off|toggle, tone on|off, level up|down, record <seconds>");
  }
}

static void console_task(void) {
  static char command[64];
  static size_t length;
  static bool too_long;
  if (recording) {
    return;
  }
  const int input = getchar_timeout_us(0);
  if (input == '\r' || input == '\n') {
    if (too_long) {
      puts("ERR command too long");
    } else if (length) {
      command[length] = 0;
      run_command(command);
    }
    length = 0;
    too_long = false;
  } else if (input == 8 || input == 127) {
    if (length) {
      --length;
    }
  } else if (input >= 32 && input <= 126) {
    if (!length && strchr("?01+-", input)) {
      const char shortcut[] = {(char)input, 0};
      run_command(shortcut);
    } else if (length < sizeof(command) - 1) {
      command[length++] = (char)input;
    } else {
      too_long = true;
    }
  }
}


int main(void) {
  set_sys_clock_khz(120000, true);
  board_init();

  const tusb_rhport_init_t device = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL};
  const tusb_rhport_init_t host = {.role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_FULL};
  TU_ASSERT(tusb_init(0, &device), 1);
  TU_ASSERT(stdio_usb_init(), 1);
  audio_app_enable_continuous_mode();
  TU_ASSERT(tusb_init(BOARD_TUH_RHPORT, &host), 1);
  board_init_after_tusb();

  while (true) {
    tuh_task_ext(0, false);
    tud_task_ext(0, false);
    console_task();
    ptt_task();
    bootsel_task();
    defer_queue_task();
    capture_task();
    audio_app_task();
  }
}
