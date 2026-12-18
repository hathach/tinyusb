/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for RT-Thread's rtthread.h, used ONLY by test_osal_rtthread_spin.c to compile osal_rtthread.h.
// Declares exactly the surface that header references; the test defines the spinlock calls.
#ifndef RTTHREAD_H
#define RTTHREAD_H

#include <stdint.h>

#define RT_VERSION_MAJOR    5
#define RT_TICK_PER_SECOND  1000
#define RT_EOK              0
#define RT_IPC_FLAG_PRIO    1
#define RT_IPC_CMD_RESET    1

typedef int32_t  rt_int32_t;
typedef uint32_t rt_tick_t;
typedef long     rt_err_t;
typedef long     rt_ssize_t;
typedef long     rt_base_t;

struct rt_spinlock     { int locked; };
struct rt_messagequeue { uint16_t msg_size; uint16_t entry; };

typedef struct rt_thread*       rt_thread_t;
typedef struct rt_semaphore*    rt_sem_t;
typedef struct rt_mutex*        rt_mutex_t;
typedef struct rt_messagequeue* rt_mq_t;

void        rt_spin_lock_init(struct rt_spinlock* lock);
rt_base_t   rt_spin_lock_irqsave(struct rt_spinlock* lock);
void        rt_spin_unlock_irqrestore(struct rt_spinlock* lock, rt_base_t level);
rt_thread_t rt_thread_self(void);
rt_err_t    rt_thread_mdelay(rt_int32_t ms);
rt_tick_t   rt_tick_get(void);
rt_tick_t   rt_tick_from_millisecond(rt_int32_t ms);
rt_err_t    rt_sem_init(rt_sem_t sem, const char* name, uint32_t value, uint8_t flag);
rt_err_t    rt_sem_detach(rt_sem_t sem);
rt_err_t    rt_sem_release(rt_sem_t sem);
rt_err_t    rt_sem_take(rt_sem_t sem, rt_int32_t time);
rt_err_t    rt_sem_control(rt_sem_t sem, int cmd, void* arg);
rt_err_t    rt_mutex_init(rt_mutex_t mutex, const char* name, uint8_t flag);
rt_err_t    rt_mutex_detach(rt_mutex_t mutex);
rt_err_t    rt_mutex_take(rt_mutex_t mutex, rt_int32_t time);
rt_err_t    rt_mutex_release(rt_mutex_t mutex);
rt_err_t    rt_mq_init(rt_mq_t mq, const char* name, void* msgpool, uint32_t msg_size, uint32_t pool_size, uint8_t flag);
rt_err_t    rt_mq_detach(rt_mq_t mq);
rt_ssize_t  rt_mq_recv(rt_mq_t mq, void* buffer, uint32_t size, rt_int32_t timeout);
rt_err_t    rt_mq_send(rt_mq_t mq, const void* buffer, uint32_t size);

#endif
