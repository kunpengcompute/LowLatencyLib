/******************************************************************************
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * LowLatencyLib is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 * http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 ******************************************************************************/

#ifndef LOWLAT_COND_H
#define LOWLAT_COND_H

/* ============================================================================
 * 配置宏（必须在条件 include 之前定义）
 * ============================================================================ */
//#define LOWLAT_COND_SPIN_ADJUST
#define HW_CLOCK_GETTIME
#define LOWLAT_COND_THREAD_WHITELIST
//#define LOWLAT_COND_STRICT_CHECKS
//#define LOWLAT_COND_DEBUG_ENABLE
//#define LOWLAT_COND_USE_TRACE
#define LOWLAT_COND_CANCEL_THREAD
#define LOWLAT_COND_SPIN_SCHED_YIELD
//#define LOWLAT_COND_SAFE_DESTROY

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <unistd.h>
#include <limits.h>
#include <string.h>
#include <stdalign.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <linux/types.h>
#include <dlfcn.h>

#ifdef LOWLAT_COND_THREAD_WHITELIST
#include <fnmatch.h>
#include "uthash.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 常量定义
 * ============================================================================ */
#define NSEC_PER_SEC                1000000000ULL
#define TRACE_CONSUMER_MAX_SPIN     1000000
#define TRACE_CONSUMER_SLEEP_US     10000
#define TRACE_WRITE_BUF_SIZE        65536
#define TRACE_LINE_BUF_SIZE         256

#ifdef LOWLAT_COND_CANCEL_THREAD
#define LOWLAT_COND_CANCEL_CHECK_INTERVAL 0xFF
#endif

#ifdef LOWLAT_COND_SPIN_SCHED_YIELD
#define LOWLAT_COND_SPIN_SCHED_YIELD_INTERVAL 0xFF
#endif

#define LOWLAT_COND_BYPASS_HANDLED 0x7FFF0000

/* ============================================================================
 * 内部工具函数
 * ============================================================================ */
static inline long gettid_cached(void)
{
    static __thread long cached_tid = 0;
    if (__builtin_expect(cached_tid == 0, 0)) {
        cached_tid = syscall(SYS_gettid);
    }
    return cached_tid;
}

/* ============================================================================
 * 调试日志宏
 * ============================================================================ */
#ifdef LOWLAT_COND_DEBUG_ENABLE

static inline void debug_now(struct timespec *ts)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
}

#define LOWLAT_COND_DEBUG(fmt, ...) \
    do { \
        struct timespec _ts; \
        debug_now(&_ts); \
        fprintf(stderr, "[CND %ld.%09ld][tid=%lu] " fmt "\n", \
                (long)_ts.tv_sec, (long)_ts.tv_nsec, gettid_cached(), \
                ##__VA_ARGS__); \
    } while (0)

#define LOWLAT_COND_DEBUG_EVENT(event_code, fmt, ...) \
    do { \
        struct timespec _ts; \
        debug_now(&_ts); \
        fprintf(stderr, "[CND %ld.%09ld][tid=%lu] EVENT:%c " fmt "\n", \
                (long)_ts.tv_sec, (long)_ts.tv_nsec, gettid_cached(), \
                event_code, ##__VA_ARGS__); \
    } while (0)

#else
#define LOWLAT_COND_DEBUG(fmt, ...)          ((void)0)
#define LOWLAT_COND_DEBUG_EVENT(code, fmt, ...)  ((void)0)
#endif /* LOWLAT_COND_DEBUG_ENABLE */

/* ============================================================================
 * 平台相关自旋指令
 * ============================================================================ */
#if defined(__aarch64__)
static inline void cpu_spin_pause(void)
{ __asm__ volatile("yield" ::: "memory"); }
#elif defined(__x86_64__) || defined(__i386__)
static inline void cpu_spin_pause(void)
{ __asm__ volatile("pause" ::: "memory"); }
#else
static inline void cpu_spin_pause(void)
{ __asm__ volatile("" ::: "memory"); }
#endif

/* ============================================================================
 * 自适应自旋参数配置
 * ============================================================================ */
#define SPIN_LIMIT_MIN      10
#define SPIN_LIMIT_MAX      60
#define SPIN_LIMIT_INIT     40

/* ============================================================================
 * 内部条件变量结构
 * ============================================================================ */
typedef struct {
    atomic_uint       magic;
    atomic_uint_least64_t signal_seq;
#ifdef LOWLAT_COND_SAFE_DESTROY
    atomic_int        active_refs;
#endif
    atomic_int        waiter_count;
    atomic_uchar      spin_limit;
    unsigned char     _pad2[3];
    int               clock_id;
    int               pshared;
} lowlat_cond_t;

/*
 * 条件变量生命周期状态机（magic 字段）
 *
 *   UNINIT ──init()──▶ INITING ──完成──▶ INITED ──destroy()──▶ DESTROYING ──完成──▶ UNINIT
 *     ▲                   │                   │                        │
 *     │            属性失败/不支持          有等待者                      │
 *     │                   │            (回退,返回EBUSY)                │
 *     │                   ▼                   │                        │
 *     └────────────── INVALID ◄───────────────┘                        │
 *                       │                                                │
 *                   不可恢复                                            │
 *
 * UNINIT      (0x00000000) 零值，对应 calloc/静态初始化后的初始状态
 * INITING     (0xCAFED00D) 初始化进行中，CAS 占位防并发初始化
 * INITED      (0xCAFEBABE) 初始化完成，条件变量可用
 * INVALID     (0xDEADBEEF) 不可恢复的失效态（如属性不支持），后续操作均返回 EINVAL
 * DESTROYING  (0xFEEDFACE) 销毁进行中，CAS 占位防并发操作
 */
#define LOWLAT_COND_INITED      0xCAFEBABE
#define LOWLAT_COND_UNINIT      0x00000000
#define LOWLAT_COND_INVALID     0xDEADBEEF
#define LOWLAT_COND_INITING     0xCAFED00D
#define LOWLAT_COND_DESTROYING  0xFEEDFACE

#define LOWLAT_COND_MIN_VALID_ADDR  4096

static_assert(sizeof(lowlat_cond_t) <= sizeof(pthread_cond_t),
              "lowlat_cond_t exceeds pthread_cond_t size");
static_assert(alignof(lowlat_cond_t) <= alignof(pthread_cond_t),
              "lowlat_cond_t alignment mismatch");

/* ============================================================================
 * ARM64 硬件计数器辅助函数
 * ============================================================================ */
#if defined(__aarch64__)
static inline uint64_t get_cntvct(void)
{
    uint64_t val;
    asm volatile("mrs %0, cntvct_el0" : "=r" (val));
    return val;
}

static inline uint64_t get_cntfrq(void)
{
    uint64_t freq;
    asm volatile("mrs %0, cntfrq_el0" : "=r" (freq));
    return freq;
}
#endif /* __aarch64__ */

/* ============================================================================
 * Trace 类型定义
 * ============================================================================ */
#ifdef LOWLAT_COND_USE_TRACE
#include <fcntl.h>
#include <sys/stat.h>

#define TRACE_BUF_SIZE  4096
#define TRACE_BUF_ALIGN 64
#define TRACE_LOG_PATH  "/tmp/cond_trace.log"
#define TRACE_LOG_MODE  0644

typedef struct trace_entry {
    uint64_t cnt;
    long tid;
    const char *func_name;
    int entry;
    atomic_int ready;
} trace_entry_t;

typedef struct trace_buffer {
    trace_entry_t entries[TRACE_BUF_SIZE];
    atomic_uint head;
} trace_buffer_t;

extern trace_buffer_t *trace_buf;
extern int trace_enabled;
extern int trace_thread_running;
extern pthread_t trace_thread;

struct trace_clock_s {
    uint64_t base_cnt;
    struct timespec base_time;
};
extern struct trace_clock_s trace_clock;

void start_trace_consumer(void);
void trace_record(const char *func_name, int entry);
#else
#define trace_record(func_name, entry) ((void)0)
#endif /* LOWLAT_COND_USE_TRACE */

/* ============================================================================
 * 白名单类型定义与接口
 * ============================================================================ */
#ifdef LOWLAT_COND_THREAD_WHITELIST
#define MAX_THREAD_NAME 16
#define MAX_WHITELIST_PATTERNS 32

struct whitelist_entry {
    char name[MAX_THREAD_NAME];
    UT_hash_handle hh;
};

extern char *whitelist_patterns[MAX_WHITELIST_PATTERNS];
extern int whitelist_pattern_count;

void init_whitelist(void);
int is_thread_in_whitelist(void);
#endif /* LOWLAT_COND_THREAD_WHITELIST */

/* ============================================================================
 * 超时状态机
 * ============================================================================ */
typedef struct timeout_state {
    int use_hw;
    clockid_t clock_id;
    const struct timespec *abstime;
    uint64_t target_cnt;
    uint64_t freq;
    struct timespec now;
} timeout_state_t;

void timeout_init(timeout_state_t *ts, int use_hw, clockid_t clock_id,
                  const struct timespec *abstime, uint64_t target_cnt, uint64_t freq);
int timeout_check(timeout_state_t *ts);
void timeout_remaining(timeout_state_t *ts, struct timespec *remaining);

/* ============================================================================
 * 清理函数参数结构
 * ============================================================================ */
typedef struct cleanup_arg {
    lowlat_cond_t *cond;
    pthread_mutex_t *mutex;
    int enrolled;
    int nusers_adjusted;
#ifdef LOWLAT_COND_SAFE_DESTROY
    int active_refs_adjusted;
#endif
} cleanup_arg_t;

/* ============================================================================
 * 内部函数声明
 * ============================================================================ */
int futex_wait_atomic(atomic_int *uaddr, int val,
                      const struct timespec *timeout, int pshared);
int futex_wake_atomic(atomic_int *uaddr, int nr_wake, int pshared);
void lowlat_cond_wait_cleanup(void *arg);
void lowlat_cond_adjust_spin(lowlat_cond_t *c, int wakeup);
int lowlat_cond_try_init(lowlat_cond_t *c);
int lowlat_cond_validate(pthread_cond_t *cond);

/* ============================================================================
 * 生命周期函数声明
 * ============================================================================ */
void lowlat_cond_lib_init(void);
void lowlat_cond_lib_fini(void);

#ifdef __cplusplus
}
#endif

#endif /* LOWLAT_COND_H */