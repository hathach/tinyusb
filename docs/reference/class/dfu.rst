***
DFU
***

Role: device only.  Device Firmware Upgrade (DFU) has two distinct states:
runtime mode, where normal firmware advertises that it can reboot into an
updater, and DFU mode, where firmware images are transferred.

Runtime mode
============

Enable ``CFG_TUD_DFU_RUNTIME`` and add ``TUD_DFU_RT_DESCRIPTOR``.  After a
DFU_DETACH, TinyUSB calls ``tud_dfu_runtime_reboot_to_dfu_cb()``, where the
application switches to its DFU image:

* with ``bitWillDetach`` set, after the request's status stage.  The callback
  may reboot at once without failing the request;
* otherwise on the USB reset that the host issues next, if it comes before the
  detach timeout.  Without a reset in time the device keeps running its
  application and the callback is not called.

The timeout is the descriptor's ``wDetachTimeOut``, or the request's
``wTimeout`` when that is shorter.  TinyUSB treats ``wTimeout`` 0 as a request
to use ``wDetachTimeOut``.  The timeout is measured with
``tusb_time_millis_api()``: an application without an RTOS
(``OPT_OS_NONE``) must implement that function.

From DFU_DETACH until the reset or the timeout the interface is in appDETACH
(DFU 1.1 Appendix A.2.2).  DFU_GETSTATUS and DFU_GETSTATE report it.  Any other
DFU request, including a second DFU_DETACH, stalls and returns to appIDLE, which
cancels a detach that waits for a reset.

The class driver is not told why the stack resets it.  With ``bitWillDetach``
clear, an unplug (on ports that report one) or a SET_CONFIGURATION that changes
the configuration also calls the callback while the detach is pending.

The descriptor's detach attributes must describe the actual behavior.  Set
``bitWillDetach`` only when the firmware detaches and re-attaches by itself.

See :doc:`../../examples/device/dfu_runtime`; its callback only changes the LED
blink rate and does not detach, so it clears ``bitWillDetach``.

.. list-table::
   :header-rows: 1
   :widths: 38 62

   * - Descriptor attribute
     - Meaning
   * - ``DFU_ATTR_CAN_DOWNLOAD``
     - Host may send firmware to the device.
   * - ``DFU_ATTR_CAN_UPLOAD``
     - Host may read firmware from the device; omit it when disclosure is not
       intended.
   * - ``DFU_ATTR_MANIFESTATION_TOLERANT``
     - Device can remain in DFU mode after manifestation without reset.
   * - ``DFU_ATTR_WILL_DETACH``
     - Device performs its own detach/reset after DFU_DETACH.  Clear it when
       the host must issue the USB reset.

DFU mode
========

Enable ``CFG_TUD_DFU`` and set ``CFG_TUD_DFU_XFER_BUFSIZE`` to exactly the
``wTransferSize`` passed to ``TUD_DFU_DESCRIPTOR``.  Alternate settings can
represent partitions or targets; their string descriptors should clearly name
the target presented by each ``alt`` value.

.. list-table::
   :header-rows: 1
   :widths: 38 62

   * - Callback/API
     - Application responsibility
   * - ``tud_dfu_download_cb()``
     - Program one downloaded block, then call
       ``tud_dfu_finish_flashing()`` when the operation completes.
   * - ``tud_dfu_upload_cb()``
     - Fill the buffer with at most the requested number of bytes and return
       the count.
   * - ``tud_dfu_manifest_cb()``
     - Validate/finalize the image, then call ``tud_dfu_finish_flashing()``.
   * - ``tud_dfu_get_timeout_cb()``
     - Return an honest poll timeout for the current target and state.
   * - ``tud_dfu_abort_cb()``
     - Cancel pending storage work and return the target to a safe state.
   * - ``tud_dfu_detach_cb()``
     - Handles DFU_DETACH while in DFU mode; normally records state and resets
       or returns to runtime firmware according to the descriptor attributes.
   * - ``tud_dfu_finish_flashing()``
     - Completes a previously started download or manifestation.  An error
       status moves the state machine into the DFU error state.

Storage can be asynchronous: retain the operation state, return from the
callback, and call ``tud_dfu_finish_flashing(status)`` later.  Pass
``DFU_STATUS_OK`` only after the data is durably written or manifestation is
complete.

The :doc:`../../examples/device/dfu` example exposes two alternate settings
and can be exercised with ``dfu-util``.

Production safety
=================

Treat all DFU fields and image bytes as untrusted.  Bounds-check ``alt``, block
number, offset, and length before accessing storage.  A production updater
should authenticate the complete image, reject rollback when required, avoid
overwriting its recovery path, and remain bootable after loss of power at any
point.  TinyUSB implements the USB transport and DFU state machine; it does not
provide those product-specific security guarantees.

Specification used: *USB Device Class Specification for Device Firmware
Upgrade*, Version 1.1.
