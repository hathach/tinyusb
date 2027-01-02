# Host driver tests

These fixtures run through CTest and the host-test pre-commit hook:

```sh
cmake -S test/unit-test/host -B build/host-test -DCMAKE_BUILD_TYPE=Debug
cmake --build build/host-test
ctest --test-dir build/host-test --output-on-failure
```

Use GCC or Clang (MinGW on Windows, with runtime DLLs on PATH).

EHCI configurations cover generic EHCI, ChipIdea with ISO disabled/enabled,
and ChipIdea ISO with payload D-cache maintenance enabled. An additional configuration
runs with `CFG_TUH_HUB=0` to check direct HS/FS without hub dependencies.

The enabled fixture uses the actual HCD with simulated DMA writeback and
FRINDEX. It checks native FS, split transfers, HS, single-request ownership,
shared QH/qTD allocation and exhaustion, early completion, TD reuse, errors,
cancellation, endpoint phase, and counter/frame-list wrap. Every-microframe
HS service is checked with exactly one TD per endpoint.

The enabled fixture exercises the best-effort MTT split allocator, including
conflicting opens, separate hub ports, nested FS hubs, release on close, and
maximum-packet reservations retained across short and zero-length transfers.

The OHCI fixture closes devices with a transfer in flight under a simulated
controller and checks that no packet reaches a buffer after the close, that the ISR
reports the completions of the other devices once and in order, and that another
task may take a TD as soon as the close frees it.
It also checks that clearing a stall resets the data toggle of halted and idle endpoints,
and that a transfer runs after one that failed.

Assertions remain enabled in release builds; each test has a 10-second limit.
Static simulated DMA addresses are below 4 GiB. These tests do not emulate
DMA/cache coherency or real USB timing; hardware validation is still needed.
The EHCI and OHCI fixtures are skipped on macOS, which cannot guarantee low static
addresses.
