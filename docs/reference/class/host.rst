******************
Using Host Classes
******************

TinyUSB provides application-level host drivers for Audio, CDC serial, HID,
MIDI 1.0, MIDI 2.0, and Mass Storage.  A host application is asynchronous: a
mount callback reports a ready interface, I/O is queued, and completion or
receive callbacks advance the application state.

Setup checklist
===============

1. Enable ``CFG_TUH_ENABLED`` and set each ``CFG_TUH_*`` class value in
   ``tusb_config.h``.  HID and MIDI values count interfaces, so allow for more
   than one interface per physical device.
2. Set ``CFG_TUH_DEVICE_MAX`` for the number of attached non-hub devices and
   enable ``CFG_TUH_HUB`` if hubs are required.
3. Initialize a host-capable root port and provide VBUS as required by the
   board.
4. Call ``tuh_task()`` continuously, or run it in a dedicated RTOS task.
5. Start class I/O from its mount callback and requeue receive transfers where
   the class guide requires it.

Typical configuration:

.. code-block:: c

   #define CFG_TUH_ENABLED    1
   #define CFG_TUH_DEVICE_MAX 4
   #define CFG_TUH_HUB        1
   #define CFG_TUH_AUDIO      1
   #define CFG_TUH_CDC        1
   #define CFG_TUH_HID        (3 * CFG_TUH_DEVICE_MAX)
   #define CFG_TUH_MSC        1

Common configuration options
============================

.. list-table::
   :header-rows: 1
   :widths: 30 18 52

   * - Option
     - Default
     - What it controls
   * - ``CFG_TUH_ENABLED``
     - Root-port mode
     - Enables the host stack.  The board must also supply VBUS and a
       host-capable controller/PHY.
   * - ``CFG_TUH_MAX_SPEED``
     - Root-port mode
     - Highest bus speed supported by the host build.  It does not make a
       full-speed-only controller operate at high speed.
   * - ``CFG_TUH_DEVICE_MAX``
     - ``1``
     - Number of non-hub USB devices tracked simultaneously.  Hubs use
       separate ``CFG_TUH_HUB`` slots and addresses.
   * - ``CFG_TUH_HUB``
     - ``0``
     - Number of hubs supported simultaneously.  Hub ports can require higher
       device and class pool counts.
   * - ``CFG_TUH_ENUMERATION_BUFSIZE``
     - ``256`` bytes
     - Temporary descriptor buffer used during enumeration.  Increase it for
       long configuration or HID report descriptors; this consumes static RAM.
   * - ``CFG_TUH_CONTROL_TIMEOUT_MS``
     - ``5000``
     - Timeout in milliseconds for an in-flight control transfer.
   * - ``CFG_TUH_ENUM_ATTEMPT_MAX``
     - ``2``
     - Maximum enumeration attempts per attachment after core enumeration
       transfers fail or time out; ``1`` disables retries.  Each attempt resets
       the port.  Within an attempt, a request the device fails is first sent
       again up to twice, 100 ms apart, without a port reset; a timed-out
       request is not.
   * - ``CFG_TUH_ENUM_RESET_ROOT_POST_DELAY_MS``
     - ``2``
     - Delay in milliseconds after a root-port reset before reading the port
       speed/status.  Increase it for devices slow to respond after reset.
   * - ``CFG_TUH_TASK_EVENTS_PER_RUN``
     - ``16``
     - Maximum events handled by one ``tuh_task_ext()`` call.  ``0`` is
       unlimited.
   * - ``CFG_TUH_MEM_SECTION`` / ``CFG_TUH_MEM_ALIGN``
     - Common USB settings / the controller's ``TUP_HCD_MEM_ALIGN``
     - Places and aligns host-controller buffers for DMA-accessible RAM.  The
       alignment defaults to what the host controller needs
       (``TUP_HCD_MEM_ALIGN`` in ``common/tusb_mcu.h``: 4 on DMA controllers
       such as WCH USBHS, DWC2 with DMA and ChipIdea FS, else 1), at least
       4 bytes, and ``usbh`` asserts every transfer and control data buffer
       meets ``TUP_HCD_MEM_ALIGN``.
   * - ``CFG_TUSB_OS``
     - ``OPT_OS_NONE``
     - Selects TinyUSB's synchronization backend.  Set the matching OS option
       when host APIs and ``tuh_task()`` run in different RTOS tasks.

``CFG_TUH_CDC``, ``CFG_TUH_HID``, ``CFG_TUH_MIDI``, ``CFG_TUH_MIDI2`` and
``CFG_TUH_AUDIO`` size a simultaneous interface pool; ``CFG_TUH_AUDIO`` counts
Audio Control functions (see :doc:`audio`).  Such a value is not a VID/PID
allowlist and, for composite devices, may need to exceed ``CFG_TUH_DEVICE_MAX``.
``CFG_TUH_MSC`` is an enable, not a pool; see :doc:`msc`.

Core API and callbacks
======================

.. list-table::
   :header-rows: 1
   :widths: 36 64

   * - API or callback
     - What it does
   * - ``tusb_init()``
     - Initializes a root port with host role and selected speed.  Call it
       after board/VBUS setup and check its boolean result.  With an RTOS,
       call it after the scheduler starts, from the task that runs
       ``tuh_task()``.
   * - ``tuh_task()`` / ``tuh_task_ext()``
     - Advances enumeration and transfers and dispatches callbacks.  The
       extended form selects a wait timeout; its ``in_isr`` argument is
       currently ignored.  Never call either from an ISR.  Both return
       ``true`` when the stack is not initialized or ``tuh_task_stop()`` was
       called.
   * - ``tuh_task_stop()``
     - Makes ``tuh_task()`` return ``true`` once the events queued before the
       call are processed, waking it if blocked, so another task can stop the
       USB task before ``tuh_deinit()``, which must run in the USB task.
       Attachments deferred behind an ongoing enumeration are not processed;
       ``tuh_deinit()`` drops them.  Call it once per stop, from one other
       task, not an ISR.  On a full queue it waits for space when the OS
       adapter's queue send waits (FreeRTOS, ThreadX, Zephyr, STK); otherwise
       (no OS, RT-Thread, RTX4, Mynewt, Pico) it returns ``false`` and the
       caller retries.  It also returns ``false`` if the stack is not
       initialized.
   * - ``tuh_mount_cb()`` / ``tuh_umount_cb()``
     - Announces a configured device or detachment.  Class mount callbacks
       provide the interface-specific indices used for I/O.
   * - ``tuh_mounted()`` / ``tuh_ready()`` / ``tuh_connected()``
     - Tests whether an address is configured/ready or connected.  For a
       nonzero address ``tuh_connected()`` is true once SET_ADDRESS has
       succeeded, which can precede configuration and mounting; for address 0
       it is true while a newly attached device is being enumerated at the
       default address.  Do not start class I/O based only on
       ``tuh_connected()``.
   * - ``tuh_vid_pid_get()`` / ``tuh_speed_get()`` / ``tuh_bus_info_get()``
     - Returns cached identity, speed, and hub/root-port location for an
       enumerated address.
   * - ``tuh_descriptor_get_device_local()``
     - Copies the cached device descriptor without issuing a USB transfer.
       Other ``tuh_descriptor_get_*()`` calls queue or perform control
       transfers to fetch descriptors.
   * - ``tuh_control_xfer()``
     - Submits a control transfer described by ``tuh_xfer_t``.  A non-null
       completion callback makes it asynchronous; a null callback blocks.
       In-flight transfers use ``CFG_TUH_CONTROL_TIMEOUT_MS``; a timeout
       completes with ``XFER_RESULT_TIMEOUT``.
   * - ``tuh_edpt_xfer()``
     - Submits a bulk or interrupt transfer on an endpoint opened with
       ``tuh_edpt_open()``.  The completion callback is delivered only when
       ``CFG_TUH_API_EDPT_XFER`` is ``1`` (default ``0``).  Application class
       drivers normally use their class-specific wrappers instead.  Limited
       to 65535 bytes per transfer.
   * - ``tuh_edpt_abort_xfer()``
     - Aborts a transfer.  When it returns ``true`` for a bulk or interrupt
       endpoint, the host task calls the transfer's callback once with
       ``XFER_RESULT_ABORTED``, inside the call if made from that task.  The
       callback cannot submit to that endpoint again.  A transfer without a
       callback is reported to its class driver, unless the device is being
       removed or is gone.  ``false`` means there is nothing to abort or the
       controller driver cannot: a transfer still in progress calls back on
       its own.  ``SET_CONFIGURATION`` and ``tuh_edpt_close()`` abort
       transfers the same way, but a close does not tell the class driver.
       An unplug ends an application transfer with ``XFER_RESULT_FAILED``.
       Keep what the callback uses until it has come, which can be after
       ``tuh_umount_cb()`` when another task aborted the transfer.

Synchronous host control calls are forbidden from the host task when
``CFG_TUSB_OS_HAS_SCHEDULER`` is true: that task is needed to make the same
transfer complete.  Prefer callbacks for portable application code.

Addresses and indices
=====================

``dev_addr`` identifies an enumerated USB device.  Classes that may expose
multiple interfaces also use a class ``idx``.  Preserve both values supplied by
the mount callback and use the same pair for later API calls.  An index can be
reused after unmount, so discard associated application state in the unmount
callback.

Transfer lifetime
=================

Unless an API explicitly documents a copy, keep a transfer buffer valid and
unchanged until its completion callback.  Buffers used directly by a host
controller may also require alignment, cache maintenance, or placement in
DMA-accessible memory; follow the board's HCD requirements.

Do not block ``tuh_task()`` while waiting for a callback that only it can
dispatch.  Prefer the asynchronous APIs.  Where a class provides a synchronous
helper, use it only from a context in which the host task can still run.

Start with :doc:`../../examples/host/audio_host` for Audio,
:doc:`../../examples/host/cdc_msc_hid` for CDC, HID, and MSC,
:doc:`../../examples/host/midi_rx` for MIDI 1.0, or
:doc:`../../examples/host/midi2_host` for MIDI 2.0.
