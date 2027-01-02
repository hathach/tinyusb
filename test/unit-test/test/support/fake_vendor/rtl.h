/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 TinyUSB contributors
 * SPDX-License-Identifier: MIT
 */

// Host-side stand-in for Keil RTX4's RTL.h, used ONLY by test_osal_rtx4_spin.c to compile osal_rtx4.h. Declares
// exactly the surface that header references; nothing here is called by the spinlock it tests.
#ifndef RTL_H
#define RTL_H

#include <stdint.h>

typedef uint32_t U32;
typedef uint16_t U16;
typedef void*    OS_ID;
typedef uint32_t OS_TID;
typedef uint32_t OS_SEM[2];
typedef uint32_t OS_MUT[3];
typedef int      OS_RESULT;

#define OS_R_OK  0
#define OS_R_TMO 1

OS_TID    os_tsk_self(void);
void      os_dly_wait(U16 delay);
U32       os_time_get(void);
void      os_sem_init(OS_ID semaphore, U16 token_count);
OS_RESULT os_sem_send(OS_ID semaphore);
void      isr_sem_send(OS_ID semaphore);
OS_RESULT os_sem_wait(OS_ID semaphore, U16 timeout);
void      os_mut_init(OS_ID mutex);
OS_RESULT os_mut_release(OS_ID mutex);
OS_RESULT os_mut_wait(OS_ID mutex, U16 timeout);
void      os_mbx_init(OS_ID mailbox, U16 mbx_size);
OS_RESULT os_mbx_send(OS_ID mailbox, void* message_ptr, U16 timeout);
void      isr_mbx_send(OS_ID mailbox, void* message_ptr);
OS_RESULT os_mbx_wait(OS_ID mailbox, void** message, U16 timeout);
OS_RESULT os_mbx_check(OS_ID mailbox);
int       _init_box(void* box_mem, U32 box_size, U32 blk_size);
void*     _alloc_box(void* box_mem);
int       _free_box(void* box_mem, void* box);

#endif
