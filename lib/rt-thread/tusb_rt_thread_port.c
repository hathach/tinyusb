/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2019 Ha Thach (tinyusb.org)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 * This file is part of the TinyUSB stack.
 */
#ifdef __RTTHREAD__
#include <rtthread.h>

#define  DBG_TAG  "TinyUSB"
#define  DBG_LVL  DBG_INFO
#include <rtdbg.h>
#include <tusb.h>

#define TUSB_THREAD_COUNT ((CFG_TUD_ENABLED ? 1 : 0) + (CFG_TUH_ENABLED ? 1 : 0))

#ifndef RT_USING_HEAP
/* if there is not enable heap, we should use static thread and stack. */
static rt_uint8_t tusb_stack[TUSB_THREAD_COUNT][PKG_TINYUSB_STACK_SIZE];
static struct rt_thread tusb_thread[TUSB_THREAD_COUNT];
#endif /* RT_USING_HEAP */

extern int tusb_board_init(void);

/* One thread per role: each task waits for an event of its own role only, so in a shared thread an idle role would
 * block the other. A task returns true at once while its role is not initialized: sleep then instead of spinning. */
#if CFG_TUD_ENABLED
static void tud_thread_entry(void *parameter)
{
    (void) parameter;
    while (1)
    {
        if (tud_task())
        {
            rt_thread_mdelay(1);
        }
    }
}
#endif

#if CFG_TUH_ENABLED
static void tuh_thread_entry(void *parameter)
{
    (void) parameter;
    while (1)
    {
        if (tuh_task())
        {
            rt_thread_mdelay(1);
        }
    }
}
#endif

static bool start_thread(unsigned index, const char *name, void (*entry)(void *parameter))
{
    rt_thread_t tid;

#ifdef RT_USING_HEAP
    (void) index;
    tid = rt_thread_create(name, entry, RT_NULL,
                           PKG_TINYUSB_STACK_SIZE,
                           PKG_TINYUSB_THREAD_PRIORITY, 10);
    if (tid == RT_NULL)
#else
    rt_err_t result;

    tid = &tusb_thread[index];
    result = rt_thread_init(tid, name, entry, RT_NULL,
                            tusb_stack[index], sizeof(tusb_stack[index]), 4, 10);
    if (result != RT_EOK)
#endif /* RT_USING_HEAP */
    {
        LOG_E("Fail to create TinyUSB thread %s", name);
        return false;
    }

    rt_thread_startup(tid);
    return true;
}

static int init_tinyusb(void)
{
    tusb_board_init();
    bool ok = tusb_init();
    if (!ok)
    {
        LOG_E("Fail to init TinyUSB stack");
    }

    /* with both roles enabled, device can be running although host failed: it still needs its thread */
#if CFG_TUD_ENABLED
    if (tud_inited())
    {
        ok = start_thread(0, "tusb", tud_thread_entry) && ok;
    }
#endif
#if CFG_TUH_ENABLED
    if (tuh_inited())
    {
        ok = start_thread(CFG_TUD_ENABLED ? 1 : 0, CFG_TUD_ENABLED ? "tusbh" : "tusb", tuh_thread_entry) && ok;
    }
#endif

    return ok ? 0 : -1;
}
INIT_APP_EXPORT(init_tinyusb);
#endif /*__RTTHREAD__*/
