# BSP support for Altera SoC FPGA (Agilex 3, Agilex 5)

This folder contains the files needed to run TinyUSB host examples on the Agilex 3 and Agilex 5 HPS
(Cortex-A55, AArch64).

Currently tested on:

- [Agilex 5 FPGA E-Series 065B Premium Development Kit](https://www.altera.com/products/devkit/po-3284/agilex-5-fpga-e-series-065b-premium-development-kit) (`BOARD=agilex5`)
- [Agilex 3 FPGA and SoC C-Series Development Kit](https://www.altera.com/products/devkit/po-3000/agilex-3-fpga-and-soc-c-series-development-kit) (`BOARD=agilex3`)

Only USB host is supported. The example is `examples/host/msc_file_explorer_freertos`.

## USB ports

| rhport | Controller | Port |
|--------|------------|------|
| 0 | DWC2 | USB 2.0 OTG (Agilex 5 only) |
| 1 | DWC3 (xHCI) | USB 3.1, High Speed root-hub port |
| 2 | DWC3 (xHCI) | USB 3.1, SuperSpeed root-hub port |

Agilex 5 has both controllers: `-DSOCFPGA_HCD=dwc2|dwc3|both` (default `both`) selects which are built.

Agilex 3 has no DWC2 controller and no USB 2.0 OTG port; only the USB 3.1 controller (DWC3, rhports 1 and 2) is
present. `agilex3` therefore builds with `SOCFPGA_HCD=dwc3`, its only choice: `dwc2` and `both` are rejected at
configure time.

## Build

The Altera SoC FPGA FreeRTOS SDK is fetched by CMake. To use a local SDK checkout instead, pass
`-DFETCHCONTENT_SOURCE_DIR_SOCFPGA_SDK=<path to sdk>`.

```
python3 tools/get_deps.py socfpga
cd examples/host/msc_file_explorer_freertos
mkdir build && cd build
cmake ../ -DFAMILY=socfpga -DBOARD=agilex5
make
```

This generic build (`SOCFPGA_HCD` defaults to `both`) is the one to use for the USB 3.1 port. For Agilex 3, use
`-DBOARD=agilex3` (`SOCFPGA_HCD` is `dwc3`).

### USB 2.0 OTG port

To test the USB 2.0 OTG port (rhport 0, Agilex 5 only), build with the DWC2 controller only:

```
cd examples/host/msc_file_explorer_freertos
mkdir build && cd build
cmake ../ -DFAMILY=socfpga -DBOARD=agilex5 -DSOCFPGA_HCD=dwc2
make
```

## FPGA bitstream for USB 3.1

The USB 3.1 port needs the FPGA fabric to be configured. At start-up, `board_load_bitstream()` reads `core.rbf`
from the root of the SD card and loads it.

- `core.rbf` must be present on the SD card (first FAT partition).
- `core.rbf` must be generated with the same Quartus version that was used to build ATF / U-Boot.

Without a valid `core.rbf`, the USB 3.1 port does not come up. The USB 2.0 OTG port does not need the bitstream.
