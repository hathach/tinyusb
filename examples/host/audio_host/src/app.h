/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2025 TinyUSB contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 */

#ifndef TUSB_TINYUSB_EXAMPLES_APP_H
#define TUSB_TINYUSB_EXAMPLES_APP_H

#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
  uint32_t mic_rate;
  uint32_t spk_rate;
  uint32_t mic_packets;
  uint32_t spk_packets;
  uint32_t mic_generation;
  uint8_t mic_channels;
} audio_app_status_t;

// In continuous mode the caller owns the capture FIFO and controls the tone.
void audio_app_enable_continuous_mode(void);
void audio_app_set_tone_peak(uint16_t peak);
audio_app_status_t audio_app_status(void);
uint32_t audio_app_capture_available(void);
uint32_t audio_app_capture_read(int16_t *samples, uint32_t frames);

void led_blinking_task(void);
void audio_app_task(void);
void defer_queue_task(void);
#endif
