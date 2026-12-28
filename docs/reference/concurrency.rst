***********
Concurrency
***********

The TinyUSB library is designed to operate on single-core MCUs with multi-threaded applications in mind. Interaction with interrupts is especially important to pay attention to.
It is compatible with optionally using an RTOS.

General
-------

When writing code, keep in mind that the OS (if using an RTOS) may swap out your code at any time. Also, your code can be preempted by an interrupt at any time.

Application Code
----------------

Most application callbacks run from the USB core task, ``tud_task()`` or ``tuh_task()``. Callbacks named ``*_isr`` usually run in interrupt context, and some others run synchronously in the calling API's context; see :doc:`class/device`. Note that the application core will call class drivers from within its own task.

Class Drivers
-------------

The USB core calls class driver code from its task, except a device class driver's ``sof`` handler, which runs in interrupt context, and its ``xfer_isr`` handler, which usually does but may run in the context of the call that arms the endpoint; its ``in_isr`` argument says which (:ref:`task-in-isr` has one exception). The application calls class driver functions from tasks; calling them from another interrupt is not supported (`#4186 <https://github.com/hathach/tinyusb/issues/4186>`_). USB core functions may be called simultaneously by multiple tasks. Use care that proper locking is used to guard the USBD core functions from this case.

Class drivers are allowed to call ``usbd_*`` functions, but not ``dcd_*`` functions.

USB Core
--------

All functions that may be called from an (USB core) interrupt context have a ``bool in_isr`` parameter to remind the implementer that special care must be taken.

Apart from the device ``sof`` and ``xfer_isr`` handlers, interrupt handlers must not directly call class driver code; they must pass a message to the USB core's task.

 ``usbd_*`` functions may be called from tasks, simultaneously by several of them, and from the USB interrupt through the handlers above, but not from another interrupt.

Locking
-------

TinyUSB uses three kinds of exclusion. Each one does no exclusion work where none is needed.

========================================  ===========================================  ====================================
Primitive                                 Excludes                                     No exclusion work
========================================  ===========================================  ====================================
``usbd_critical_enter()``, ``usbh_..()``  the USB interrupt, other tasks, other cores  ISR side when tasks run on one core
``usbd_int_mask_enter()``, ``usbh_..()``  the USB interrupt only, nested               called in the USB interrupt
``osal_mutex``                            other tasks, long holds allowed              without an RTOS on a single-core MCU
========================================  ===========================================  ====================================

``osal_semaphore`` and ``osal_queue`` exclude nothing: they signal from the interrupt to a task. A mutex is task-only: the stack passes ``false`` for its ``in_isr`` argument (see :doc:`../porting`). With :ref:`task-in-isr` the no-RTOS mutex masks the USB interrupt instead.

A spinlock is never used alone: on a multi-core MCU it sits inside the critical section, because a task holding a bare spinlock would deadlock against the USB interrupt on its own core. See :ref:`critical-section` in the porting guide for the rules a driver follows.

.. _task-in-isr:

Device Task in the USB Interrupt
--------------------------------

``CFG_TUD_TASK_IN_ISR=1`` runs the device task in the USB interrupt: ``tud_int_handler()``, or ``tusb_int_handler(rhport, true)``, calls the controller's handler and then processes the events it queued, as ``tud_task_ext(0, true)`` does. Control requests and class callbacks are served without waiting for the main loop. It is opt-in and narrow:

*  No RTOS, a single-core MCU, the device stack only, and a controller the option admits in ``tusb_option.h``: the STM32F4 DWC2 in slave mode today. Anything else is a compile error. A driver is admitted once none of its task-side functions waits for something only its interrupt does, and it passed the usbtest battery with the option on.
*  Every callback of the stack, class driver or application, may now run in the interrupt: it must not block, delay or wait for another transfer, and what it shares with the main loop, application state or a non-reentrant library such as lwIP, is the application's to protect. ``tud_task()`` called in one returns at once, so a callback that loops on it until a transfer completes, as the ``net_lwip_webserver`` example does to send, never ends. ``tud_deinit()`` is refused.
*  The main loop may still call ``tud_task()`` and the class functions (``tud_cdc_write()`` and the like). Where a build with an RTOS takes a mutex, the main loop masks the USB interrupt for the same span, nested; the interrupt side takes nothing. While a main-loop ``tud_task()`` is processing events, the interrupt leaves the queue to it.
*  One interrupt processes at most ``CFG_TUD_TASK_EVENTS_PER_RUN`` events, which must not be 0; the rest waits for the next USB interrupt or the next main-loop ``tud_task()``. Only the main loop's ``tud_task()`` reports a ``tud_task_stop()``.
*  The interrupt must enter through ``tud_int_handler()`` or ``tusb_int_handler()``, never ``dcd_int_handler()`` directly.
*  With this option, ``in_isr=true`` may also identify a main-context callback (``tud_event_hook_cb()``, a class ``xfer_isr``) running with the USB interrupt masked: DWC2 reports the SETUP and transfers it drains from the RX FIFO that way, while a main-loop call waits for the Global OUT NAK to disable an OUT endpoint.

.. _stack-driver-lock:

Driver Calls the Stack Serializes
---------------------------------

A controller driver's task-side functions race its interrupt handler. A driver serializes each one itself with the critical section, or leaves it to the stack: ``usbd`` holds its critical section across every operation ``TUP_DCD_STACK_LOCK`` lists for the controller (``device/dcd.h``). A listed operation takes no lock of the stack, which does not nest, raises no event and calls nothing of the stack.

*  DWC2 and FSDEV list the operations whose lock moved from the driver to ``usbd`` (``DCD_STACK_LOCK_DWC2``, ``DCD_STACK_LOCK_FSDEV``). The driver takes none there and refuses to build with any other mask. DWC2 still flushes its FIFOs under that hold in ``dcd_edpt_close_all()``.
*  A driver that took no lock is admitted per operation: only one that never waits or needs the driver's interrupt to run, and only for the MCU family and the OSAL it ran on hardware with. A build may clear such an admission, for example ``-DTUP_DCD_STACK_LOCK=0`` to compare; adding an operation needs the same review.
*  Everything else stays the driver's: initialization, connect and disconnect, remote wakeup, aborting a transfer, and every operation not listed for its controller.

Device Drivers
--------------

Much of the processing of the USB stack is done in an interrupt context, and care must be taken in order to ensure variables are handled in the appropriate ways by the compiler and optimizer.

In particular:

*  Ensure that all memory-mapped registers (including packet memory) are marked as volatile. GCC's optimizer will even combine memory accesses (like two 16-bit to be a 32-bit) if you don't mark the pointers as volatile. On some architectures, this can use macros like _I , _O , or _IO.
*  All defined global variables are marked as ``static``.
