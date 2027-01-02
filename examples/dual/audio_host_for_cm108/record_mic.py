#!/usr/bin/env python3
"""Record a finite CM108 microphone sample from the PiZero USB console."""

import argparse
from pathlib import Path
import time
import wave

import serial


def read_header(port, seconds):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        line = port.readline()
        if line.startswith(b"ERR "):
            raise RuntimeError(line.decode("ascii", errors="replace").strip())
        if line.startswith(b"PCM "):
            _, rate, channels, frames = line.split()
            rate, channels, frames = int(rate), int(channels), int(frames)
            if rate not in (44100, 48000) or channels not in (1, 2) or frames != rate * seconds:
                raise RuntimeError(f"Unexpected PCM header: {line!r}")
            return rate, channels, frames
    raise RuntimeError("No recording response. Check the port and run 'status' in the console.")


def record(device, seconds, output):
    with serial.Serial(device, 115200, timeout=2, exclusive=True) as port:
        port.write(f"record {seconds}\n".encode("ascii"))
        rate, channels, frames = read_header(port, seconds)
        remaining = frames * channels * 2
        pcm = bytearray()
        while remaining:
            chunk = port.read(min(remaining, 8192))
            if not chunk:
                raise RuntimeError("Recording stopped before all microphone samples arrived.")
            pcm.extend(chunk)
            remaining -= len(chunk)

        if port.read(7) != b"\r\nEND\r\n":
            raise RuntimeError("Recording ended without a valid completion marker.")

    with output.open("xb") as file:
        with wave.open(file, "wb") as wav:
            wav.setnchannels(channels)
            wav.setsampwidth(2)
            wav.setframerate(rate)
            wav.writeframes(pcm)
    print(f"Saved {frames / rate:g} s at {rate} Hz with {channels} channel(s) to {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="Path to a new WAV file")
    parser.add_argument("--port", default="/dev/ttyACM0", help="PiZero USB CDC serial port")
    parser.add_argument("--seconds", default=5, type=int, metavar="N", help="Duration in seconds (1–60)")
    args = parser.parse_args()
    if not 1 <= args.seconds <= 60:
        parser.error("--seconds must be between 1 and 60")
    if args.output.exists():
        parser.error(f"output already exists: {args.output}")
    try:
        record(args.port, args.seconds, args.output)
    except (OSError, RuntimeError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
