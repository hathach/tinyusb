# CM108B audio host and USB serial console

This RP2350-PiZero example uses the same audio engine as the
[`audio_host` example](../../host/audio_host/README.md). It streams CM108B
capture and playback concurrently. PIO USB (J2) hosts the CM108B. The
native USB port (J4) exposes a CDC console to the computer.

PTT and the 1 kHz test tone both start off. PTT controls GPIO3 on a
CM108B with USB ID `0d8c:0012`. The example keeps the playback endpoint
active and sends silence when the tone is off.

## Build

Use the Waveshare RP2350-PiZero and a Pico-PIO-USB checkout with
full-speed isochronous IN and OUT support.

```sh
cmake -S examples/dual/audio_host_for_cm108 -B build/cm108 -G Ninja \
  -DBOARD=waveshare_rp2350_pizero \
  -DPICO_PIO_USB_AUDIO=ON \
  -DPICO_PIO_USB_PATH=/path/to/Pico-PIO-USB
cmake --build build/cm108
```

Copy `build/cm108/audio_host_for_cm108.uf2` to the RP2350 BOOTSEL drive.

## Console

Use the native USB serial port, typically `/dev/ttyACM0` on Linux or
`/dev/cu.usbmodem*` on macOS. Open it at 115200 baud. Enter a command
followed by Return.

| Command | Action |
| --- | --- |
| `help` | List commands |
| `status` | Show HID and PTT state, audio rates, packet counts, and the mic peak |
| `ptt on`, `ptt off`, `ptt toggle` | Control CM108B GPIO3 |
| `tone on`, `tone off` | Enable or silence the 1 kHz sine tone |
| `level up`, `level down` | Raise or lower the tone level by 6 dB |
| `record <seconds>` | Stream 1–60 seconds of signed 16-bit PCM over CDC |

Setting the native USB port to 1200 baud requests BOOTSEL. The firmware
releases PTT before resetting. GPIO4/GPIO5 are also available as a
3.3 V UART at 115200 baud.

## Record a WAV file

Close the console and run the recorder with Python and pyserial installed:

```sh
python3 examples/dual/audio_host_for_cm108/record_mic.py \
  --port /dev/ttyACM0 --seconds 5 mic.wav
```

The recorder saves the WAV only after it receives all samples and the
completion marker.
