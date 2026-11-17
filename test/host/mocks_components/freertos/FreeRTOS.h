// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Melowsyne Unipessoal Lda
/*
 * Host mock: FreeRTOS kernel for the component tests — single-threaded and
 * deterministic. Nothing ever blocks: a call that would block on the target
 * either fails (queue full, semaphore not available) or, inside a task body
 * started with mock_task_run(), returns control to the test.
 *
 * One tick is one millisecond. All state and fault injection lives in
 * g_mock_rtos (mocks_components.c); mock_rtos_reset() clears it.
 */
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t     TickType_t;
typedef int          BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint8_t      StackType_t;

#define portMAX_DELAY           ((TickType_t)0xffffffffUL)
#define pdMS_TO_TICKS(ms)       ((TickType_t)(ms))
#define pdTRUE                  1
#define pdFALSE                 0
#define pdPASS                  1
#define pdFAIL                  0
#define configASSERT(x)         assert(x)
#define configMAX_TASK_NAME_LEN 16
#define tskNO_AFFINITY          0x7FFFFFFF

/* ---- critical sections: depth counters, so a test can prove that locks
 *      are balanced and that callbacks run outside of them --------------- */
typedef struct { int depth; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { 0 }

#define MOCK_MAX_TASKS 32

struct mock_task {
    void       (*fn)(void *);
    void        *arg;
    char         name[configMAX_TASK_NAME_LEN];
    uint32_t     stack;
    UBaseType_t  prio;
    BaseType_t   core;
    bool         deleted;        /* body called vTaskDelete(NULL)            */
    unsigned     notifies;       /* xTaskNotify / xTaskNotifyGive calls      */
};

typedef struct {
    /* critical sections */
    int  critical_depth;         /* current nesting over all portMUX locks   */
    int  critical_entered;       /* total enters                             */
    int  critical_unbalanced;    /* exits without a matching enter           */
    /* semaphores */
    int  sem_create_fail;        /* > 0: that many creations return NULL     */
    int  sem_would_block;        /* takes that found the semaphore empty     */
    int  mutex_deadlocks;        /* portMAX_DELAY take of a held mutex       */
    /* queues */
    int  queue_create_fail;      /* > 0: that many creations return NULL     */
    int  queue_deleted;
    /* tasks */
    struct mock_task tasks[MOCK_MAX_TASKS];
    int  task_count;
    int  task_create_fail;       /* > 0: that many creations fail            */
    struct mock_task *current;   /* body running inside mock_task_run()      */
    UBaseType_t stack_watermark; /* value of uxTaskGetStackHighWaterMark()   */
    int  delay_calls;            /* vTaskDelay + xTaskDelayUntil calls       */
    int  delay_budget;           /* delays a task body may take before the
                                    mock hands control back to the test     */
    bool (*delay_hook)(TickType_t ticks);   /* optional: called INSTEAD of the
                                    budget logic; false = hand control back  */
    /* ESP-IDF task watchdog */
    int  twdt_add, twdt_reset, twdt_delete;
} mock_rtos_t;

extern mock_rtos_t g_mock_rtos;

void mock_rtos_reset(void);
/* Leaves the task body that is running under mock_task_run() (longjmp); a
 * no-op outside of one. Used wherever the target would block forever. */
void mock_task_leave(void);

static inline void mock_critical_enter(portMUX_TYPE *m)
{
    m->depth++; g_mock_rtos.critical_depth++; g_mock_rtos.critical_entered++;
}
static inline void mock_critical_exit(portMUX_TYPE *m)
{
    if (m->depth <= 0) { g_mock_rtos.critical_unbalanced++; return; }
    m->depth--; g_mock_rtos.critical_depth--;
}
#define portENTER_CRITICAL(m) mock_critical_enter(m)
#define portEXIT_CRITICAL(m)  mock_critical_exit(m)
