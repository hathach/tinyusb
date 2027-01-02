# Dual: USB CCID Host → CDC Device

A dual-role bridge: the board acts as a USB host on one root-hub port and a USB device on another at the same time, forwarding data from a connected CCID device to the host PC over CDC.

## What it does

- Host side: enumerates a connected USB CCID device (SmartCard, YubiKey, ...), and sends hardcoded CCID commands.
- Device side: presents a single CDC (virtual serial) interface to the PC.
- Data flow: CCID commands and responses, with drivers logs, are written to the CDC serial port.

## USB Descriptors

(DEVICE-side interfaces only)

| Interface | Class driver |
|-----------|--------------|
| 0–1 | CDC (virtual serial) |

## Configuration

Notable `tusb_config.h` settings:

```c
#define CFG_TUD_CDC              1

#define CFG_TUH_HUB              1
#define CFG_TUH_DEVICE_MAX       (CFG_TUH_HUB ? 4 : 1)

#define CFG_TUH_CCID             1
#define CFG_TUH_CCID_MAX_CARDS_PER_READER 1

// Buffer size for a single command (and a
// single response) to (and from) CCID
// card/slot.
//
// Must be larger than the device's
// dwMaxCCIDMessageLength, otherwise some
// responses will be discarded. Yubikey 5A
// has this value set to 3072.
#define TUH_CCID_COMMAND_BUFFER_SIZE 512
```

## Requirements

The board needs two usable USB ports: one acting as host (for the CCID device) and one acting as device (to the PC).

## Building

CMake:

```bash
mkdir build && cd build
cmake -DBOARD=raspberry_pi_pico ..
cmake --build .
```

Make:

```bash
make BOARD=raspberry_pi_pico all
```

## How to use

1. Plug a USB CCID device into the board's host port. The CCID device should contain at least one ICC, of which at least one of the key slots is populated.
2. Connect the board's device port to the PC and open the CDC serial port it enumerates (e.g. `/dev/ttyACMx` on Linux, a COM port on Windows).
