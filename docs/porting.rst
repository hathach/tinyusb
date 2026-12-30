
*******
Porting
*******

TinyUSB is designed to be a universal USB protocol stack for microcontrollers. It
handles most of the high level USB protocol and relies on the microcontroller's USB peripheral for
data transactions on different endpoints. Porting is the process of adding low-level support for
the rest of the common stack. Once the low-level is implemented, it is very easy to add USB support
for the microcontroller to other projects, especially those already using TinyUSB such as CircuitPython.

Below are instructions on how to get the cdc_msc device example running on a new microcontroller. Doing so includes adding the common code necessary for other uses while minimizing other extra code. Whenever you see a phrase or word in ``<>`` it should be replaced.

Register defs
-------------

The first step to adding support is including the register definitions and startup code for the
microcontroller in TinyUSB. We write the TinyUSB implementation against these structs instead of higher level functions to keep the code small and to prevent function name collisions in linking of larger projects. For ARM microcontrollers this is the CMSIS definitions. They should be
placed in the ``hw/mcu/<vendor>/<chip_family>`` directory.

Once this is done, create a directory in ``hw/bsp/<your board name>`` for the specific board you are using to test the code (duplicating an existing board's directory is the best way to get started). The board should be a readily available development board so that others can also test.

Build
-----

Now that those directories are in place, we can start our iteration process to get the example building successfully. To build, run from the root of TinyUSB:

.. code-block:: bash

   make -C examples/device/cdc_msc BOARD=<board>

Unless you've read ahead, this will fail miserably. Now, lets get it to fail less by updating the files in the board directory. The code in the board's directory is responsible for setting up the microcontroller's clocks and pins so that USB works. TinyUSB itself only operates on the USB peripheral. The board directory also includes information what files are needed to build the example.

One of the first things to change is the ``-DCFG_TUSB_MCU`` C flag in the ``board.mk`` file. This is used to tell TinyUSB what platform is being built. So, add an entry to ``src/tusb_option.h`` and update the ``CFLAGS`` to match.

Update ``board.mk``'s VENDOR and CHIP_FAMILY values when creating the directory for the struct files. Duplicate one of the other sources from ``src/portable`` into ``src/portable/<vendor>/<chip_family>`` and delete all of the implementation internals. We'll cover what everything there does later. For now, get it compiling.

Implementation
--------------

At this point you should get an error due to an implementation issue and hopefully the build is setup for the new MCU. You will still need to modify the ``board.mk`` to include specific ``CFLAGS``, the linker script, linker flags, source files, include directories. All file paths are relative to the top of the TinyUSB repo.

Board Support (BSP)
^^^^^^^^^^^^^^^^^^^

The board support code is only used for self-contained examples and testing. It is not used when TinyUSB is part of a larger project. Its responsible for getting the MCU started and the USB peripheral clocked. It also optionally provides LED definitions that are used to blink an LED to show that the code is running.

It is located in ``hw/bsp/<board name>/board_<board name>.c``.

``board_init()``
~~~~~~~~~~~~~~~~

``board_init()`` is responsible for starting the MCU, setting up the USB clock and USB pins. It is also responsible for initializing LED pins.

One useful clock debugging technique is to set up a PWM output at a known value such as 500hz based on the USB clock so that you can verify it is correct with a logic probe or oscilloscope.

Setup your USB in a crystal-less mode when available. That makes the code easier to port across boards.

``board_led_write()``
~~~~~~~~~~~~~~~~~~~~~

Feel free to skip this until you want to verify your demo code is running. To implement, set the pin corresponding to the led to output a value that lights the LED when ``state`` is true.

OS Abstraction Layer (OSAL)
^^^^^^^^^^^^^^^^^^^^^^^^^^^

The OS Abstraction Layer is responsible for providing basic data structures for TinyUSB that may allow for concurrency when used with an RTOS. Without an RTOS it simply handles concurrency issues between the main code and interrupts. The code is almost entirely agnostic of MCU and lives in ``src/osal``.

In RTOS configurations, ``tud_task()``/``tuh_task()`` blocks behind a synchronization structure when the event queue is empty, so that the scheduler may give the CPU to a different task. To take advantage of the library's capability to yield the CPU when there are no actionable USB device events, ensure that the ``CFG_TUSB_OS`` symbol is defined, e.g ``OPT_OS_FREERTOS`` enables the FreeRTOS scheduler to schedule other threads than that which calls ``tud_task()``/``tuh_task()``.

``osal_spin_lock()`` / ``osal_spin_unlock()`` back the stack's critical section (see :ref:`critical-section` below). An OSAL port, including an ``OPT_OS_CUSTOM`` one, must make the task side exclude the USB interrupt, other tasks and, on a multi-core MCU, the other cores, and undo on unlock only what the lock changed. The ISR side may be empty when the tasks run on one core (keyed on the kernel's SMP setting, not on the MCU). Without an RTOS the lock restores TinyUSB's own USB IRQ state, not a mask the application set itself. The in-tree ports implement it as follows:

===============  =======================================================================  ==========================================
OSAL             Task side                                                                ISR side
===============  =======================================================================  ==========================================
None             masks the USB IRQ through ``usbd_int_set()``/``usbh_int_set()``, nested  none; single core only
FreeRTOS         ``taskENTER_CRITICAL()``                                                 ``taskENTER_CRITICAL_FROM_ISR()`` on SMP
FreeRTOS (ESP)   ``portENTER_CRITICAL(portMUX)``                                          ``portENTER_CRITICAL_ISR(portMUX)`` on SMP
Pico SDK         ``critical_section_enter_blocking()``                                    same
Zephyr           ``k_spin_lock()``                                                        same on SMP
RT-Thread (5.x)  ``rt_spin_lock_irqsave()``                                               same on SMP
ThreadX          ``tx_interrupt_control()`` plus the USB IRQ mask; SMP is rejected        none
Mynewt           ``OS_ENTER_CRITICAL()``                                                  none; single core only
RTX4             RTX mutex plus the USB IRQ mask, nested                                  none
STK              ``stk_critical_section_enter_ex()``, lock keeps one token: not nestable  same
===============  =======================================================================  ==========================================

Where the task side relies on the kernel's interrupt mask (FreeRTOS, Pico SDK, Zephyr, RT-Thread, Mynewt), the USB IRQ must be one the kernel masks: on FreeRTOS its priority must be logically at or below ``configMAX_SYSCALL_INTERRUPT_PRIORITY`` (the same rule FreeRTOS sets for any ISR that calls its API), and on Zephyr it must not be a zero-latency interrupt. ThreadX and RTX4 also mask the USB IRQ itself, so its priority does not matter for the exclusion there.

Under RTX4 the task side waits on a kernel mutex, which needs a running task to act on, and ``dcd_init()`` already takes the lock: call ``tusb_init()`` from the task ``os_sys_init()`` starts or a later one, since ``os_sys_init()`` does not return. The mutex does not stop the scheduler, so a higher-priority task can preempt the holder while the USB IRQ stays masked; that time adds to the USB interrupt latency.

RT-Thread: the single-core build of v5.0.0 has no ``struct rt_spinlock``, so use v5.0.1 or later.

``osal_mutex_lock()``, ``osal_mutex_unlock()`` and ``osal_queue_receive()`` take the caller's context in ``in_isr``, like the spin lock. The stack passes ``false`` everywhere but in the no-RTOS port with ``CFG_TUD_TASK_IN_ISR`` (:ref:`task-in-isr`), where the device task runs in the USB interrupt: it reads the queue with ``in_isr`` true, and that port's mutex masks the USB interrupt on the task side and takes nothing in the interrupt. A mutex cannot be taken in an interrupt, so a port asserts ``in_isr`` false there unless its mutex is empty (no RTOS on a single core); an ``OPT_OS_CUSTOM`` port, and STK's out-of-tree C++ companion (``CFG_TUH_OSAL_STK_USE_CPP=1``), add the parameter and do the same.

Device API
^^^^^^^^^^

After the USB device is setup, the USB device code works by processing events on the main thread (by calling ``tud_task()``). These events are queued by the USB interrupt handler. So, there are three parts to the device low-level API: device setup, endpoint setup and interrupt processing.

All of the code for the low-level device API is in ``src/portable/<vendor>/<chip family>/dcd_<chip family>.c``.

Device Setup
~~~~~~~~~~~~

``dcd_init()``
""""""""""""""

Initializes the USB peripheral for device mode and enables it.
This function should enable internal D+/D- pull-up for enumeration.

``dcd_int_enable()`` / ``dcd_int_disable()``
""""""""""""""""""""""""""""""""""""""""""""

Enables or disables the USB device interrupt(s). The stack calls these around ``dcd_init()``/``dcd_deinit()`` and, without an RTOS or under ThreadX and RTX4, as part of its critical section. A driver must not use them as its own critical section: the pair does not nest and, under an RTOS, does not stop another task from preempting. Use ``usbd_critical_enter()`` instead, with the exceptions listed under :ref:`critical-section`.

.. _critical-section:

Critical sections
"""""""""""""""""

State a driver shares between task code and its USB interrupt handler is protected with ``usbd_critical_enter(in_isr)`` / ``usbd_critical_exit(in_isr)`` (``usbh_critical_enter()``/``usbh_critical_exit()`` in a host driver). The section excludes the USB interrupt, other tasks and, on a multi-core MCU, the other cores. Rules:

* Keep it short and bounded. A hardware wait with a documented bound is allowed, such as the DWC2 FIFO flush, which completes in eight cycles of the slower of the PHY and AHB clocks once the core is idle (no transaction in progress, NAK in effect). Never call a callback, a queue or mutex function, or wait on software state inside.
* Never re-enter it: several OSAL ports do not nest. The stack already holds it around the operations of :ref:`stack-driver-lock`, so a driver takes none inside those.
* Pass the actual context in ``in_isr`` (:ref:`task-in-isr` has one exception). Only task code and the USB interrupt handler may call it. On a single-core MCU the interrupt-side call excludes nothing, which is only safe because the USB interrupt cannot preempt itself.
* For long work or task-to-task exclusion, use ``osal_mutex`` instead.
* A transfer that completes in task code (for example ``dcd_edpt_xfer()`` draining a packet already received) must still reach the stack after every event the interrupt queued before it. Raising its event after the exit breaks that order: the interrupt can queue a bus reset or a SETUP in between. Until the stack has an ordered completion path, such a driver masks its USB interrupt around the work and the event instead, as below; called from the interrupt handler, the order already holds. ``wch_ss1`` and ``wch_ss2`` still raise it inside the critical section: do not copy them. Without an RTOS the queue cannot block there, but ``tud_event_hook_cb()`` then runs inside the section and must not enter it again.
* ``usbd_int_mask_enter(in_isr)``/``usbd_int_mask_exit(in_isr)`` (``usbh_int_mask_enter()``/``usbh_int_mask_exit()`` in a host driver) mask only the USB interrupt, from task code, for work that cannot go inside a critical section: an event to raise in order, or a hardware wait without a documented bound. They nest with the stack's own masking and may be called from ``dcd_init()`` and ``dcd_deinit()`` and anywhere in between; inside those two the interrupt is not the stack's yet, or any more, so they leave it off. Ownership is per stack, not per controller: when a second host controller initialises, or a driver re-runs its own init, the stack already owns the interrupt and the outermost exit enables it. They exclude neither other tasks nor other cores, and do nothing when ``in_isr`` is true. From task code they take the critical section themselves, so never call them inside one. They call ``dcd_int_disable()``/``dcd_int_enable()`` (``hcd_int_disable()``/``hcd_int_enable()``) inside that critical section, so use them only on a port where that pair is a plain interrupt-mask write: not on ESP32, where it frees and reallocates the interrupt through ``esp_intr_free()``/``esp_intr_alloc()``, which may block.

``dcd_int_handler()``
"""""""""""""""""""""

Processes all the hardware generated events e.g Bus reset, new data packet from host etc ... It will be called by application in the MCU USB interrupt handler.

``dcd_set_address()``
"""""""""""""""""""""

Called when the device is given a new bus address.

If your peripheral automatically changes address during enumeration (like the nrf52) you may leave this empty and also no queue an event for the corresponding SETUP packet.

``dcd_remote_wakeup()``
"""""""""""""""""""""""

Called to remote wake up host when suspended (e.g hid keyboard)

``dcd_connect()`` / ``dcd_disconnect()``
""""""""""""""""""""""""""""""""""""""""

Connect or disconnect the data-line pull-up resistor. Define only if MCU has an internal pull-up. (BSP may define for MCU without internal pull-up.)

Special events
~~~~~~~~~~~~~~

You must let TinyUSB know when certain events occur so that it can continue its work. There are a few methods you can call to queue events for TinyUSB to process.

``dcd_event_bus_signal()``
""""""""""""""""""""""""""

There are a number of events that your peripheral may communicate about the state of the bus. Here is an overview of what they are. Events in **BOLD** must be provided for TinyUSB to work.


* **DCD_EVENT_RESET** - Triggered when the host resets the bus causing the peripheral to reset. Do any other internal reset you need from the interrupt handler such as resetting the control endpoint.
* DCD_EVENT_SOF - Signals the start of a new USB frame.

Calls to this look like:

.. code-block:: c

   dcd_event_bus_signal(0, DCD_EVENT_BUS_RESET, true);


The first ``0`` is the USB peripheral number. Statically saying ``0`` is common for single USB device MCUs.

The ``true`` indicates the call is from an interrupt handler and will always be the case when porting in this way.

``dcd_setup_received()``
""""""""""""""""""""""""

SETUP packets are a special type of transaction that can occur at any time on the control endpoint, numbered ``0``. Since they are unique, most peripherals have special handling for them. Their data is always 8 bytes in length as well.

Calls to this look like:

.. code-block:: c

   dcd_event_setup_received(0, setup, true);


As before with ``dcd_event_bus_signal()`` the first argument is the USB peripheral number and the third is true to signal its being called from an interrupt handler. The middle argument is byte array of length 8 with the contents of the SETUP packet. It can be stack allocated because it is copied into the queue.

Endpoints
~~~~~~~~~

Endpoints are the core of the USB data transfer process. They come in a few forms such as control, isochronous, bulk, and interrupt. We won't cover the details here except with some caveats in open below. In general, data is transferred by setting up a buffer of a given length to be transferred on a given endpoint address and then waiting for an interrupt to signal that the transfer is finished. Further details below.

Endpoints within USB have an address which encodes both the number and direction of an endpoint. TinyUSB provides ``tu_edpt_number()`` and ``tu_edpt_dir()`` to unpack this data from the address. Here is a snippet that does it.

.. code-block:: c

   uint8_t epnum = tu_edpt_number(ep_addr);
   uint8_t dir   = tu_edpt_dir(ep_addr);


``dcd_edpt_open()``
"""""""""""""""""""

Opening an endpoint is done for all non-control endpoints once the host picks a configuration that the device should use. At this point, the endpoint should be enabled in the peripheral and configured to match the endpoint descriptor. Pay special attention to the direction of the endpoint you can get from the helper methods above. It will likely change what registers you are setting.

Also make sure to enable endpoint specific interrupts.

``dcd_edpt_close()``
""""""""""""""""""""

.. warning::
   This function is deprecated, ISO transfer should implement dcd_edpt_iso_alloc() and dcd_edpt_iso_activate() instead.

Close an endpoint. his function is used for implementing alternate settings.

After calling this, the device should not respond to any packets directed towards this endpoint. When called, this function must abort any transfers in progress through this endpoint, before returning.

Implementation is optional. Must be called from the USB task. Interrupts could be disabled or enabled during the call.

``dcd_edpt_iso_alloc() / dcd_edpt_iso_activate()``
""""""""""""""""""""""""""""""""""""""""""""""""""

dcd_edpt_iso_alloc() is used to allocate largest buffer (for all alternative interfaces) for ISO endpoints when device is enumerated. This allows DCD to allocate necessary resources for ISO endpoints in the future.

dcd_edpt_iso_activate() is used to activate or deactivate ISO endpoint when alternate setting is set with active max packet size.

``dcd_edpt_xfer()``
"""""""""""""""""""

``dcd_edpt_xfer()`` is responsible for configuring the peripheral to send or receive data from the host. "xfer" is short for "transfer". **This is one of the core methods you must implement for TinyUSB to work (one other is the interrupt handler).**  Data from the host is the OUT direction and data to the host is IN. It  is used for all endpoints including the control endpoint 0. Make sure to handle the zero-length packet STATUS packet on endpoint 0 correctly. It may be a special transaction to the peripheral.

Besides that, all other transactions are relatively straight-forward. The endpoint address provides the endpoint
number and direction which usually determines where to write the buffer info. The buffer and its length are usually
written to a specific location in memory and the peripheral is told the data is valid. (Maybe by writing a 1 to a
register or setting a counter register to 0 for OUT or length for IN.)

The transfer buffer alignment is what the controller needs: set ``TUP_DCD_MEM_ALIGN`` (device) or
``TUP_HCD_MEM_ALIGN`` (host) for the MCU in ``src/common/tusb_mcu.h`` when its DMA reads the buffer address with an
alignment rule. The default is 1, for a controller that copies the data with the CPU or takes any byte address.
usbd/usbh assert every transfer buffer meets it, and ``CFG_TUD_MEM_ALIGN``/``CFG_TUH_MEM_ALIGN`` default to it, at
least 4 bytes for the stack's own buffers.

One potential pitfall is that the buffer may be longer than the maximum endpoint size of one USB
packet. Some peripherals can handle transmitting multiple USB packets for a provided buffer (like the SAMD21).
Others (like the nRF52) may need each USB packet queued individually. To make this work you'll need to track
some state for yourself and queue up an intermediate USB packet from the interrupt handler.

Once the transaction is going, the interrupt handler will notify TinyUSB of transfer completion.
During transmission, the IN data buffer is guaranteed to remain unchanged in memory until the ``dcd_xfer_complete()`` function is called.

The ``dcd_edpt_xfer()`` function must never add zero-length-packets (ZLP) on its own to a transfer. If a ZLP is required,
then it must be explicitly sent by the stack calling ``dcd_edpt_xfer()``, by calling ``dcd_edpt_xfer()`` a second time with len=0.
For control transfers, this is automatically done in ``usbd_control.c``.

At the moment, only a single buffer can be transmitted at once. There is no provision for double-buffering. new ``dcd_edpt_xfer()`` will not
be called again on the same endpoint address until the driver calls ``dcd_xfer_complete()`` (except in cases of USB resets).

``dcd_xfer_complete()``
"""""""""""""""""""""""

Once a transfer completes you must call ``dcd_xfer_complete()`` from the USB interrupt handler to let TinyUSB know that a transaction has completed. Here is a sample call:

.. code-block:: c

   dcd_event_xfer_complete(0, ep_addr, xfer->actual_len, XFER_RESULT_SUCCESS, true);


The arguments are:


* the USB peripheral number
* the endpoint address
* the actual length of the transfer. (OUT transfers may be smaller than the buffer given in ``dcd_edpt_xfer()``)
* the result of the transfer. Failure isn't handled yet.
* ``true`` to note the call is from an interrupt handler.

``dcd_edpt_stall()`` / ``dcd_edpt_clear_stall()``
"""""""""""""""""""""""""""""""""""""""""""""""""

Stalling is one way an endpoint can indicate failure such as when an unsupported command is transmitted. The pair of ``dcd_edpt_stall()``, ``dcd_edpt_clear_stall()`` help manage the stall state of all endpoints.

SuperSpeed
----------

To the stack, SuperSpeed is one more speed. The DCD hides the link layer (LTSSM, LMP, warm and hot reset) and
reports ordinary events; usbd only needs the operating speed to size EP0 transactions and to pick descriptors. The
reference drivers are ``src/portable/wch/wch_ss1`` (CH569, with its own USB2 driver ``ch56x_usbhs``) and
``src/portable/wch/wch_ss2`` (CH32H417, whose USB3 driver owns ``dcd_*`` and drives ``usbhs_v2`` for the USB2
fallback).

What the port provides:

* ``CFG_TUD_SPEED_SUPER_DEFAULT 1`` in its ``tusb_mcu.h`` block. ``CFG_TUD_SPEED_SUPER`` defaults to it while
  ``CFG_TUD_MAX_SPEED`` is left at default.
* ``TUP_DCD_SS_BULK_BURST_PACKETS``, the bulk burst (1..16 packets) the endpoint engine handles. Examples encode
  ``bMaxBurst`` as ``TUD_OPT_SS_BULK_MAXBURST``.
* ``TUP_DCD_SS_SPEEDS`` and ``TUP_DCD_SS_FUNC_SPEED`` when a USB2 fallback adds speeds to the BOS SuperSpeed
  capability; without them it reports SuperSpeed only.
* The actual link speed in every ``dcd_event_bus_reset()``: ``TUSB_SPEED_SUPER`` once the link is up, the USB2 speed
  after a fallback. Where in the link bring-up to report it is the controller's choice.

A USB2 fallback on a second controller stays behind the same rhport: the USB3 driver owns ``dcd_*`` and calls the USB2
driver under a private prefix. A timer bounds SuperSpeed training and then brings USB2 up, and usbd re-initializes on
its bus reset. ``dcd_int_enable()`` runs in task context whenever usbd releases its interrupt lock: the outermost usbd
spin-lock release (bare metal, and every release under ThreadX) and, without an RTOS, every task-context queue send, and
every queue receive too when ``OSAL_MUTEX_REQUIRED``. So it must honour the fallback state and any vector the driver
masked itself, instead of unmasking every vector. Do not rely on the next task-loop receive to unmask a vector.

What the stack already does:

* EP0 max packet size is fixed at 512 (USB 3.2 §9.6.1), ``TUSB_EPSIZE_CTRL_SS``; ``CFG_TUD_ENDPOINT0_SIZE`` stays the
  USB2 link's. ``CFG_TUD_ENDPOINT0_BUFSIZE`` defaults to 512, and a SuperSpeed build rejects one that is not a multiple
  of it.
* ``tu_edpt_validate()`` rejects a SuperSpeed max packet size of zero or above 1024, and a bulk size other than 1024.
* The class drivers that support SuperSpeed skip the endpoint companion that follows every endpoint descriptor
  (``tu_desc_edpt_next()``, ``tu_desc_interface_next()``, ``tu_desc_edpt_pair_parse()``) and include its bytes in the
  length ``open()`` returns; a class driver gaining SuperSpeed support must do both.
* ``usbd.c`` validates and acknowledges SET_SEL, SET_ISOCH_DELAY, U1/U2 enable and FUNCTION_SUSPEND; a controller that
  needs U1/U2 enable or the isochronous delay (``wValue`` of SET_ISOCH_DELAY) on the link applies them in
  ``dcd_edpt0_status_complete()``, which gets only the setup packet, as ``wch_ss2`` does. It must skip a completion
  when a bus or link reset ran after ``dcd_edpt0_setup_begin()`` accepted the request (``wch_ss2`` records a reset tag
  there): a status completion queued before the reset must not restore the U1/U2 enable the reset cleared. The SET_SEL
  values are not passed to the DCD.

Examples switch descriptors on ``tud_speed_get()``; ``examples/device/cdc_msc`` is the pattern: ``desc_device_ss``
(bcdUSB 0x0320, ``bMaxPacketSize0`` 9, an exponent), a USB2 device descriptor reporting bcdUSB 0x0210 in SuperSpeed
builds (USB 3.2 §9.6.1), a configuration built from the ``TUD_*_SS_DESCRIPTOR`` templates, and a BOS with the USB 2.0
extension and SuperSpeed capabilities (``TUD_BOS_SS_CAPS_DESCRIPTOR``).

To verify: build the examples for both the SuperSpeed and high-speed configuration; check that ``wTotalLength`` matches
the SuperSpeed configuration array (a wrong length builds and then enumerates wrong); confirm a 0-byte code-size delta on
a non-SuperSpeed board; run usbtest at 5 Gbps, and data integrity before throughput; repeat replug and suspend/resume
cycles, and the USB2 fallback on a USB2-only port. ``uhubctl -l <hub> -p <port>`` shows the link state of a hub port:
``Rx.Detect`` is receiver detection or reset, ``Polling`` is link training, ``U0`` is trained. uhubctl skips a hub
without per-port power switching unless given ``-f``; without ``-a`` it only queries status.

Validate with usbtest
---------------------

Once ``cdc_msc`` enumerates, build ``examples/device/usbtest`` and run the Linux kernel ``usbtest`` battery against it from a Linux host. It stresses the device controller driver harder than a class example, and its tiers add vendor control, interrupt and isochronous coverage as the port supports them. See the `example README <https://github.com/hathach/tinyusb/tree/master/examples/device/usbtest>`_ for the tiers, the cases and how to run it.

Woohoo!
-------

At this point you should have everything working! 🙂 Of course, you may not write perfect code. Here are some tips and tricks for debugging.

Use `WireShark <https://www.wireshark.org/>`_ or `a Beagle <https://www.totalphase.com/protocols/usb/>`_ to sniff the USB traffic. When things aren't working its likely very early in the USB enumeration process. Figuring out where can help clue in where the issue is. For example:


* If the host sends a SETUP packet and its not ACKed then your USB peripheral probably isn't started correctly.
* If the peripheral is started correctly but it still didn't work, then verify your usb clock is correct. (You did output a PWM based on it right? 🙂)
* If the SETUP packet is ACKed but nothing is sent back then you interrupt handler isn't queueing the setup packet correctly. (Also, if you are using your own code instead of an example ``tud_task()`` may not be called.) If that's OK, the ``dcd_xfer_complete()`` may not be setting up the next transaction correctly.
