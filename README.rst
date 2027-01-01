TinyUSB
=======

|Sponsor| |License| |Build Status| |CircleCI Status| |Documentation Status| |Static Analysis| |Fuzzing Status| |Membrowse| |CodeRabbit| |Greptile|

Overview
--------

.. figure:: docs/assets/logo.svg
   :alt: TinyUSB
   :align: left

.. raw:: html

   <div class="clear-both"></div>

TinyUSB is an open-source cross-platform USB Host/Device stack for embedded systems. It’s designed for memory safety
(no dynamic allocation) and thread safety (all interrupts deferred to non-ISR task functions). The stack emphasizes portability,
small footprint, and real-time performance across 50+ MCU families.

Sponsors
--------

TinyUSB's continued development is made possible by its sponsors. If TinyUSB helps your products or projects, consider funding its development on `GitHub Sponsors`_.

Platinum
^^^^^^^^

`Adafruit`_ has backed TinyUSB since day one as its founding and sole Platinum sponsor. Buying their products directly funds the project's development.

.. figure:: docs/assets/adafruit_logo.svg
   :alt: Adafruit Logo
   :align: left
   :target: https://www.adafruit.com

.. raw:: html

   <div class="clear-both"></div>

Sponsors (QWORD)
^^^^^^^^^^^^^^^^

.. QWORD-SPONSORS-START

*No QWORD sponsors yet — be the first!*

.. QWORD-SPONSORS-END

Backers (DWORD)
^^^^^^^^^^^^^^^

.. DWORD-BACKERS-START

*No backers yet — be the first!*

.. DWORD-BACKERS-END

Supporters (Word)
^^^^^^^^^^^^^^^^^

.. WORD-SUPPORTERS-START

cee\*\*\*\*

.. WORD-SUPPORTERS-END

Thanks (Byte)
^^^^^^^^^^^^^

.. BYTE-THANKS-START

`@8086net <https://github.com/8086net>`__, `@GCRev <https://github.com/GCRev>`__

.. BYTE-THANKS-END

.. _GitHub Sponsors: https://github.com/sponsors/hathach
.. _Adafruit: https://www.adafruit.com

Key Features
------------

* **Thread-safe:** USB interrupts deferred to task context
* **Memory-safe:** No dynamic allocation, all buffers static
* **Portable:** Supports 50+ MCU families
* **Comprehensive:** Includes CDC, HID, MSC, Audio, and Host support
* **RTOS-friendly:** Works with bare metal, FreeRTOS, RT-Thread, and Mynewt

.. figure:: docs/assets/stack.svg
   :width: 500px
   :align: left
   :alt: stackup

.. raw:: html

   <div class="clear-both"></div>

::

    .
    ├── docs            # Documentation
    ├── examples        # Examples with make and cmake build system
    ├── hw
    │   ├── bsp         # Supported boards source files
    │   └── mcu         # Low level mcu core & peripheral drivers
    ├── lib             # Sources from 3rd party such as FreeRTOS, FatFs ...
    ├── src             # All sources files for TinyUSB stack itself.
    ├── test            # Tests: unit test, fuzzing, hardware test
    └── tools           # Files used internally


Getting started
---------------

See the `online documentation <https://docs.tinyusb.org>`_ for information about using TinyUSB and how it is implemented.

Check out `Getting Started`_ guide for adding TinyUSB to your project or building the examples. If you are new to TinyUSB, we recommend starting with the ``cdc_msc`` example. There is a handful of `Supported Boards`_ that should work out of the box.

We use `GitHub Discussions <https://github.com/hathach/tinyusb/discussions>`_ as our forum. It is a great place to ask questions and advice from the community or to discuss your TinyUSB-based projects.

For bugs and feature requests, please `raise an issue <https://github.com/hathach/tinyusb/issues>`_ and follow the templates there.

See `Porting`_ guide for adding support for new MCUs and boards.

Device Stack
------------

Supports multiple device configurations by dynamically changing USB descriptors, low power functions such like suspend, resume, and remote wakeup. The following device classes are supported:

-  Audio Class 1.0/2.0 (UAC1/UAC2)
-  Bluetooth Host Controller Interface (BTH HCI)
-  Communication Device Class (CDC)
-  Device Firmware Update (DFU): DFU mode (WIP) and Runtime
-  Human Interface Device (HID): Generic (In & Out), Keyboard, Mouse, Gamepad etc ...
-  Printer class
-  Mass Storage Class (MSC): with multiple LUNs
-  Musical Instrument Digital Interface (MIDI)
-  Media Transfer Protocol (MTP/PTP)
-  Network with RNDIS, Ethernet Control Model (ECM), Network Control Model (NCM)
-  Test and Measurement Class (USBTMC)
-  Video class 1.5 (UVC): work in progress
-  Vendor-specific class support with generic In & Out endpoints. Can be used with MS OS 2.0 compatible descriptor to load winUSB driver without INF file.
-  `WebUSB <https://github.com/WICG/webusb>`__ with vendor-specific class

If you have a special requirement, ``usbd_app_driver_get_cb()`` can be used to write your own class driver without modifying the stack. Here is how the RPi team added their reset interface `raspberrypi/pico-sdk#197 <https://github.com/raspberrypi/pico-sdk/pull/197>`_

Host Stack
----------

- Audio Class 1.0/2.0 (UAC1/UAC2)
- Communication Device Class: CDC-ACM
- Vendor serial over USB: FTDI, CP210x, CH34x, PL2303
- Human Interface Device (HID): Keyboard, Mouse, Generic
- Mass Storage Class (MSC)
- Musical Instrument Digital Interface (MIDI)
- Hub with multiple-level support

Similar to the Device Stack, if you have a special requirement, ``usbh_app_driver_get_cb()`` can be used to write your own class driver without modifying the stack.

Power Delivery Stack
--------------------

- Power Delivery 3.0 (PD3.0) with USB Type-C support (WIP)
- Super early stage, only for testing purpose
- Only support STM32 G4

OS Abstraction layer
--------------------

TinyUSB is completely thread-safe by pushing all Interrupt Service Request (ISR) events into a central queue, then processing them later in the non-ISR context task function. It also uses semaphore/mutex to access shared resources such as Communication Device Class (CDC) FIFO. Therefore the stack needs to use some of the OS's basic APIs. Following OSes are already supported out of the box.

- **No OS**
- **FreeRTOS**
- `RT-Thread <https://github.com/RT-Thread/rt-thread>`_: `repo <https://github.com/RT-Thread-packages/tinyusb>`_
- **Mynewt** Due to the newt package build system, Mynewt examples are better to be on its `own repo <https://github.com/hathach/mynewt-tinyusb-example>`_

Supported CPUs
--------------

Max Speed is the fastest link the hardware supports: FS = Full Speed (12 Mbps), **HS** = High Speed (480 Mbps),
**SS** = SuperSpeed (5 Gbps).

+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Manufacturer | Family                      | Device | Host | Max Speed | Driver                 | Note               |
+==============+=============================+========+======+===========+========================+====================+
| Allwinner    | F1C100s/F1C200s             | ✅     |      | **HS**    | sunxi                  | musb variant       |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Analog       | MAX3421E                    |        | ✅   | FS        | max3421                | via SPI            |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | MAX32 650, 666, 690,        | ✅     |      | **HS**    | musb                   | 1-dir ep           |
|              | MAX78002                    |        |      |           |                        |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Artery AT32  | F403a_407, F413             | ✅     |      |           | stm32_fsdev            | 768 USB RAM        |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | F415, F435_437, F423,       | ✅     | ✅   |           | dwc2                   |                    |
|              | F425, F45x                  |        |      |           |                        |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | F402_F405                   | ✅     | ✅   | **HS**    | dwc2                   | F405 is HS         |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Bridgetek    | FT90x                       | ✅     |      | **HS**    | ft9xx                  | 1-dir ep           |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Broadcom     | BCM2711, BCM2837            | ✅     |      | **HS**    | dwc2                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Dialog       | DA1469x                     | ✅     | ❌   | FS        | da146xx                |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Espressif    | S2, S3, H4                  | ✅     | ✅   | FS        | dwc2                   |                    |
| ESP32        +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | P4                          | ✅     | ✅   | **HS**    | dwc2                   |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | S31                         | ✅     | ✅   | **HS**    | dwc2                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Geehy APM32  | F072                        | ✅     |      | FS        | stm32_fsdev            | 1KB USB RAM        |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | F103                        | ✅     |      | FS        | stm32_fsdev            | 512 USB RAM        |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | F107                        | ✅     | ✅   | FS        | dwc2                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| GigaDevice   | GD32VF103                   | ✅     |      | FS        | dwc2                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| HPMicro      | HPM6750                     | ✅     | ✅   | **HS**    | ci_hs, ehci            |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Infineon     | XMC4500                     | ✅     | ✅   | FS        | dwc2                   |                    |
+--------------+-----+-----------------------+--------+------+-----------+------------------------+--------------------+
| MicroChip    | SAM | D11, D21, L21, L22    | ✅     |      | FS        | samd                   |                    |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | D51, E5x              | ✅     |      | FS        | samd                   |                    |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | G55                   | ✅     |      | FS        | samg                   | 1-dir ep           |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | E70,S70,V70,V71       | ✅     |      | **HS**    | samx7x                 | 1-dir ep           |
|              +-----+-----------------------+--------+------+-----------+------------------------+--------------------+
|              | PIC | 24                    | ✅     |      |           | pic                    | ci_fs variant      |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | 32 mm, mk, mx         | ✅     |      |           | pic                    | ci_fs variant      |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | dsPIC33               | ✅     |      |           | pic                    | ci_fs variant      |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | 32mz                  | ✅     |      |           | pic32mz                | musb variant       |
+--------------+-----+-----------------------+--------+------+-----------+------------------------+--------------------+
| MindMotion   | mm32                        | ✅     |      | FS        | mm32f327x_otg          | ci_fs variant      |
+--------------+-----+-----------------------+--------+------+-----------+------------------------+--------------------+
| NordicSemi   | nRF52, nRF53                | ✅     | ❌   | FS        | nrf5x                  | only ep8 is ISO    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | nRF54                       | ✅     | ❌   | **HS**    | dwc2                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Nuvoton      | NUC120                      | ✅     | ❌   | FS        | nuc120                 |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | NUC121/NUC125, NUC126       | ✅     | ❌   | FS        | nuc121                 |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | NUC505                      | ✅     |      | **HS**    | nuc505                 |                    |
+--------------+---------+-------------------+--------+------+-----------+------------------------+--------------------+
| NXP          | iMXRT   | RT 10xx, 11xx     | ✅     | ✅   | **HS**    | ci_hs, ehci            | ERR050101 [4]_     |
|              +---------+-------------------+--------+------+-----------+------------------------+--------------------+
|              | Kinetis | KL, K32L          | ✅     | 🟡   | FS        | ci_fs                  |                    |
|              +---------+-------------------+--------+------+-----------+------------------------+--------------------+
|              | LPC     | 11u, 13, 15       | ✅     | ❌   | FS        | lpc_ip3511             |                    |
|              |         +-------------------+--------+------+-----------+------------------------+--------------------+
|              |         | 17, 40            | ✅     | 🟡   | FS        | lpc17_40, ohci         |                    |
|              |         +-------------------+--------+------+-----------+------------------------+--------------------+
|              |         | 18, 43            | ✅     | ✅   | **HS**    | ci_hs, ehci            |                    |
|              |         +-------------------+--------+------+-----------+------------------------+--------------------+
|              |         | 51u               | ✅     | ❌   | FS        | lpc_ip3511             |                    |
|              |         +-------------------+--------+------+-----------+------------------------+--------------------+
|              |         | 54                | 🟡     | 🟡   | **HS**    | lpc_ip3511, lpc_ip3516 | NRND [1]_          |
|              |         +-------------------+--------+------+-----------+------------------------+--------------------+
|              |         | 55                | ✅     | ✅   | **HS**    | lpc_ip3511, lpc_ip3516 | USB.3/USB.5 [5]_   |
|              +---------+-------------------+--------+------+-----------+------------------------+--------------------+
|              | MCX     | N9                | ✅     |      | **HS**    | ci_fs, ci_hs, ehci     |                    |
|              |         +-------------------+--------+------+-----------+------------------------+--------------------+
|              |         | A15               | ✅     |      |           | ci_fs                  |                    |
|              +---------+-------------------+--------+------+-----------+------------------------+--------------------+
|              | RW61x                       | ✅     | ✅   | **HS**    | ci_hs, ehci            |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Puya         | PY32F071, PY32F072          | ✅     | ❌   | FS        | musb                   | 1-dir ep [6]_      |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Raspberry Pi | RP2040                      | ✅     | ✅   | FS        | rp2040, pio_usb        | Hub TT lockup [7]_ |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | RP2350                      | ✅     | ✅   | FS        | rp2040, pio_usb        |                    |
+--------------+-----+-----------------------+--------+------+-----------+------------------------+--------------------+
| Renesas      | RX  | 63N, 65N, 72N         | ✅     | ✅   | FS        | rusb2                  |                    |
|              +-----+-----------------------+--------+------+-----------+------------------------+--------------------+
|              | RA  | 4M1, 4M3, 6M1         | ✅     | ✅   | FS        | rusb2                  |                    |
|              |     +-----------------------+--------+------+-----------+------------------------+--------------------+
|              |     | 6M5                   | ✅     | ✅   | **HS**    | rusb2                  |                    |
+--------------+-----+-----------------------+--------+------+-----------+------------------------+--------------------+
| Silabs       | EFM32GG12                   | ✅     |      | FS        | dwc2                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| Sony         | CXD56                       | ✅     | ❌   | **HS**    | cxd56                  |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| ST STM32     | F0, F3, L0, L1, L5, WBx5    | ✅     | ❌   | FS        | stm32_fsdev            |                    |
|              +----+------------------------+--------+------+-----------+------------------------+--------------------+
|              | F1 | 102, 103               | ✅     | ❌   | FS        | stm32_fsdev            | 512 USB RAM        |
|              |    +------------------------+--------+------+-----------+------------------------+--------------------+
|              |    | 105, 107               | ✅     | ✅   | FS        | dwc2                   |                    |
|              +----+------------------------+--------+------+-----------+------------------------+--------------------+
|              | F2, F4, F7, H7, H7RS        | ✅     | ✅   | **HS**    | dwc2                   |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | C0, C5, G0, H5, U3          | ✅     | ✅   | FS        | stm32_fsdev            | 2KB USB RAM        |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | G4                          | ✅     | ❌   | FS        | stm32_fsdev            | 1KB USB RAM        |
|              +----+------------------------+--------+------+-----------+------------------------+--------------------+
|              | L4 | 4x2, 4x3               | ✅     | ❌   | FS        | stm32_fsdev            | 1KB USB RAM        |
|              |    +------------------------+--------+------+-----------+------------------------+--------------------+
|              |    | 4x5, 4x6, 4+           | ✅     | ✅   | FS        | dwc2                   |                    |
|              +----+------------------------+--------+------+-----------+------------------------+--------------------+
|              | N6                          | ✅     | ✅   | **HS**    | dwc2                   |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | U0                          | ✅     | ❌   | FS        | stm32_fsdev            | 1KB USB RAM        |
|              +----+------------------------+--------+------+-----------+------------------------+--------------------+
|              | U5 | 535, 545               | ✅     | ✅   | FS        | stm32_fsdev            | 2KB USB RAM        |
|              |    +------------------------+--------+------+-----------+------------------------+--------------------+
|              |    | 575, 585               | ✅     | ✅   | FS        | dwc2                   |                    |
|              |    +------------------------+--------+------+-----------+------------------------+--------------------+
|              |    | 59x,5Ax,5Fx,5Gx        | ✅     | ✅   | **HS**    | dwc2                   |                    |
+--------------+----+------------------------+--------+------+-----------+------------------------+--------------------+
| TI           | MSP430                      | ✅     | ❌   | FS        | msp430x5xx             |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | MSP432E401Y                 | ✅     |      | **HS**    | musb                   | HS: ext. ULPI PHY  |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | TM4C123                     | ✅     |      | FS        | musb                   |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| ValentyUSB   | eptri                       | ✅     | ❌   | FS        | eptri                  |                    |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+
| WCH          | CH32F20x                    | 🟡     |      | **HS**    | usbhs_v1               | ISO/INT [2]_ [3]_  |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH32H417                    | ✅     |      | **SS**    | usbhs_v2/wch_ss2       | USBSS errata [8]_  |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH32V20x                    | 🟡     | ✅   | FS        | stm32_fsdev/usbfs      | ISO data loss [2]_ |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH32V305, CH32V307          | 🟡     | 🟡   | **HS**    | usbfs/usbhs_v1         | ISO/INT [2]_ [3]_  |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH32V407, CH32V467          | ✅     |      | **HS**    | usbhs_v2               |                    |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH569                       | ✅     |      | **SS**    | ch56x_usbhs/wch_ss1    | USBSS errata [8]_  |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH583/2, CH32V103           | 🟡     |      | FS        | usbfs                  | ISO data loss [2]_ |
|              +-----------------------------+--------+------+-----------+------------------------+--------------------+
|              | CH32X033, CH32X035          | 🟡     |      | FS        | usbfs                  | ISO data loss [2]_ |
+--------------+-----------------------------+--------+------+-----------+------------------------+--------------------+

Table Legend
^^^^^^^^^^^^

========= =========================
✅         Supported
🟡         Partial support
❌         Not supported by hardware
\[empty\] Unknown
========= =========================

.. [1] NRND (Not Recommended for New Design), see `NXP LPC54600 issues <docs/reference/device_issues.rst#nxp-lpc54600>`_
.. [2] ISO data loss, see `WCH isochronous transfer status overwritten <docs/reference/device_issues.rst#wch-iso-status-overwrite>`_
.. [3] Interrupt endpoint starvation on USBHS, see `WCH USBHS interrupt endpoint starvation <docs/reference/device_issues.rst#wch-usbhs-interrupt-starvation>`_
.. [4] Endpoint conflict on affected RT10xx parts and silicon revisions, see `NXP i.MX RT ERR050101 <docs/reference/device_issues.rst#nxp-i-mx-rt1015-rt1020-rt1024-rt1050-rt1060-rt1064>`_
.. [5] Speed detection and ISO IN limitations on LPC55S2x/LPC552x, see `NXP LPC55S2x/LPC552x issues <docs/reference/device_issues.rst#nxp-lpc55s2x-lpc552x>`_
.. [6] Shared endpoint FIFOs and packet-size limits, see `Puya PY32F071/072 limitations <docs/reference/device_issues.rst#puya-py32f071-072>`_
.. [7] Device controller lockup behind a high-speed hub, see `Raspberry Pi RP2040 lockup <docs/reference/device_issues.rst#raspberry-pi-rp2040>`_
.. [8] SuperSpeed STALL and EP0 OUT errata, see `WCH CH569/CH32H417 USBSS <docs/reference/device_issues.rst#wch-ch569-ch32h417-usbss>`_

Development Tools
-----------------

The following tools are provided freely to support the development of the TinyUSB project:

- `IAR Build Tools (CX) <https://iar.com>`_ Professional IDE and compiler for embedded development.
- `JetBrains CLion <https://www.jetbrains.com/clion/>`_ Cross-platform IDE for C and C++ development.
- `PVS-Studio <https://pvs-studio.com/en/pvs-studio/?utm_source=website&utm_medium=github&utm_campaign=open_source>`_ static analyzer for C, C++, C#, and Java code.


.. |Build Status| image:: https://github.com/hathach/tinyusb/actions/workflows/build.yml/badge.svg
   :target: https://github.com/hathach/tinyusb/actions/workflows/build.yml
.. |CircleCI Status| image:: https://dl.circleci.com/status-badge/img/circleci/4AYHvUhFxdnY4rA7LEsdqW/QmrpoL2AjGqetvFQNqtWyq/tree/master.svg?style=svg
   :target: https://dl.circleci.com/status-badge/redirect/circleci/4AYHvUhFxdnY4rA7LEsdqW/QmrpoL2AjGqetvFQNqtWyq/tree/master
.. |Documentation Status| image:: https://readthedocs.org/projects/tinyusb/badge/?version=latest
   :target: https://docs.tinyusb.org/en/latest/?badge=latest
.. |Static Analysis| image:: https://github.com/hathach/tinyusb/actions/workflows/static_analysis.yml/badge.svg
   :target: https://github.com/hathach/tinyusb/actions/workflows/static_analysis.yml
.. |Fuzzing Status| image:: https://oss-fuzz-build-logs.storage.googleapis.com/badges/tinyusb.svg
   :target: https://oss-fuzz-build-logs.storage.googleapis.com/index.html#tinyusb
.. |Membrowse| image:: https://membrowse.com/badge.svg
   :target: https://membrowse.com/public/hathach/tinyusb
.. |CodeRabbit| image:: https://img.shields.io/coderabbit/prs/github/hathach/tinyusb?utm_source=oss&utm_medium=github&utm_campaign=hathach%2Ftinyusb&labelColor=171717&color=FF570A&link=https%3A%2F%2Fcoderabbit.ai&label=CodeRabbit+Reviews
   :alt: CodeRabbit Pull Request Reviews
   :target: https://coderabbit.ai
.. |Greptile| image:: https://www.greptile.com/badge.svg
   :alt: Greptile: The War on Bugs
   :target: https://www.greptile.com/?utm_source=oss_badge&utm_medium=readme&utm_campaign=greptile_for_open_source
.. |License| image:: https://img.shields.io/badge/license-MIT-brightgreen.svg
   :target: https://opensource.org/licenses/MIT
.. |Sponsor| image:: https://img.shields.io/badge/sponsor-%E2%9D%A4-ec6cb9.svg
   :target: https://github.com/sponsors/hathach


.. _Changelog: docs/changelog/index.rst
.. _Getting Started: docs/getting_started.rst
.. _Supported Boards: docs/reference/boards.rst
.. _Dependencies: docs/reference/dependencies.rst
.. _Concurrency: docs/reference/concurrency.rst
.. _Code of Conduct: CODE_OF_CONDUCT.rst
.. _Porting: docs/porting.rst
