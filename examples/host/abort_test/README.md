# Host: Abort Test

A test of `tuh_edpt_abort_xfer()`, run on the HIL rig for every host controller driver. It aborts bulk IN transfers of a USB flash drive and checks that the driver does what the API promises. It only reads from the drive.

## What it does

The test needs a flash drive, directly or behind a hub, plugged in within 25 seconds of its start. It runs 200 rounds of each phase:

- **idle**: abort a transfer while the drive has nothing to send.
- **active**: abort a transfer at a changing point of a read: 4 KB on a high-speed host, one block on a full-speed one.
- **split**: as idle, on a full-speed device behind a high-speed hub. This runs only if there is one, such as a USB serial adapter that sends nothing on its own; otherwise the console says `split: not run`. It is the only phase that aborts split transactions: a drive on such a hub runs at high speed.

If the abort returns `true`:

- the transfer calls back once, with `XFER_RESULT_ABORTED`;
- its buffer is not written any more, also not during the next transfers;
- the next transfer gets what the drive has not sent yet, and the next block reads correctly.

If it returns `false`:

- the endpoint refuses a new transfer;
- the transfer calls back once, with its own result and the right data.

The debug console shows how many aborts returned `true`, then the verdict:

```
ABORT_TEST starts in 10 s
run -
drive addr 1
bulk device addr 2, split
idle: 200 of 200 aborted
active: 137 of 200 aborted, then 26 whole reads, 111 partial, up to 0 bytes dropped
split: 200 of 200 aborted
ABORT_TEST PASS
```

The test starts by itself after 10 seconds, or at once when it gets a line of 8 characters, which it prints after `run`. `hil_test.py` types a random one to tell this boot's output from an earlier one's. On a board whose console read blocks (MSP432E4, RX), it starts only with that line.

In the active phase, "whole" counts the aborts after which the drive still sent the whole read, "partial" those after which it sent the rest of it. "Dropped" is the most data the drive sent that is in neither transfer's buffer.

This phase proves the order and content of what arrives, not that nothing was dropped: the host cannot tell a packet lost after the abort, for example by a wrong data toggle, from one that arrived before it. So "bytes dropped" is a number to look at, not a failure. The idle phase has no such gap: nothing had arrived before the abort, so a packet missing from the next read fails the test.

A failure ends the test with `ABORT_TEST FAIL <reason>`. The reason starts with the phase (I, A or S) and the round.

Some drivers cannot abort yet and return `false` every time. The firmware accepts that. `test/hil/hil_test.py` knows which boards have such a driver and fails any other one.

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
