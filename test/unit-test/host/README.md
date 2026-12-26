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

The ci_fs fixtures check which pipe the driver serves next, and that no transfer
starts while another pipe has a token on the bus. They also close devices with a
token on the bus and check that the controller owns no buffer afterwards, and NAK
or lose the packets of a transfer in every order. The time kept free before the SOF is
compared with the longest transaction of the USB specification. Reads of any
length must leave the bytes behind the buffer alone.

Assertions remain enabled in release builds; each test has a 10-second limit.
Static simulated DMA addresses are below 4 GiB. These tests do not emulate
DMA/cache coherency or real USB timing; hardware validation is still needed.
The EHCI and ci_fs fixtures are skipped on macOS, which cannot guarantee low static
addresses.
