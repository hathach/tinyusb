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

The USB core calls class driver code from its task, except a device class driver's ``sof`` handler, which runs in interrupt context, and its ``xfer_isr`` handler, which usually does but may run in the context of the call that arms the endpoint; its ``in_isr`` argument says which. The application calls class driver functions from tasks; calling them from another interrupt is not supported (`#4186 <https://github.com/hathach/tinyusb/issues/4186>`_). USB core functions may be called simultaneously by multiple tasks. Use care that proper locking is used to guard the USBD core functions from this case.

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

``osal_semaphore`` and ``osal_queue`` exclude nothing: they signal from the interrupt to a task. A mutex is task-only: its ``in_isr`` argument is ``false`` in every supported configuration (see :doc:`../porting`).

A spinlock is never used alone: on a multi-core MCU it sits inside the critical section, because a task holding a bare spinlock would deadlock against the USB interrupt on its own core. See :ref:`critical-section` in the porting guide for the rules a driver follows.

Device Drivers
--------------

Much of the processing of the USB stack is done in an interrupt context, and care must be taken in order to ensure variables are handled in the appropriate ways by the compiler and optimizer.

In particular:

*  Ensure that all memory-mapped registers (including packet memory) are marked as volatile. GCC's optimizer will even combine memory accesses (like two 16-bit to be a 32-bit) if you don't mark the pointers as volatile. On some architectures, this can use macros like _I , _O , or _IO.
*  All defined global variables are marked as ``static``.
