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

#define _GNU_SOURCE
#include "lowlat_cond.h"

#ifdef LOWLAT_COND_THREAD_WHITELIST
static int (*orig_pthread_cond_init)(pthread_cond_t *, const pthread_condattr_t *);
static int (*orig_pthread_cond_destroy)(pthread_cond_t *);
static int (*orig_pthread_cond_wait)(pthread_cond_t *, pthread_mutex_t *);
static int (*orig_pthread_cond_timedwait)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
static int (*orig_pthread_cond_signal)(pthread_cond_t *);
static int (*orig_pthread_cond_broadcast)(pthread_cond_t *);
static pthread_once_t whitelist_init_once = PTHREAD_ONCE_INIT;
static pthread_once_t dlsym_init_once = PTHREAD_ONCE_INIT;
static int dlsym_initialized = 0;

static void init_dlsym_once(void)
{
    orig_pthread_cond_init      = dlsym(RTLD_NEXT, "pthread_cond_init");
    orig_pthread_cond_destroy   = dlsym(RTLD_NEXT, "pthread_cond_destroy");
    orig_pthread_cond_wait      = dlsym(RTLD_NEXT, "pthread_cond_wait");
    orig_pthread_cond_timedwait = dlsym(RTLD_NEXT, "pthread_cond_timedwait");
    orig_pthread_cond_signal    = dlsym(RTLD_NEXT, "pthread_cond_signal");
    orig_pthread_cond_broadcast = dlsym(RTLD_NEXT, "pthread_cond_broadcast");
    if (!orig_pthread_cond_init     || !orig_pthread_cond_destroy ||
        !orig_pthread_cond_wait     || !orig_pthread_cond_timedwait ||
        !orig_pthread_cond_signal   || !orig_pthread_cond_broadcast) {
        fprintf(stderr, "FATAL: Failed to dlsym one or more pthread_cond_* functions: %s\n",
                dlerror());
        _exit(EXIT_FAILURE);
    }
    dlsym_initialized = 1;
}

static void ensure_dlsym_init(void)
{
    if (!dlsym_initialized) {
        pthread_once(&dlsym_init_once, init_dlsym_once);
    }
}
#endif

/* ============================================================================
 * 生命周期
 * ============================================================================ */
__attribute__((constructor)) void lowlat_cond_lib_init(void)
{
#ifdef LOWLAT_COND_THREAD_WHITELIST
    pthread_once(&whitelist_init_once, init_whitelist);
#endif

#ifdef LOWLAT_COND_USE_TRACE
    /* 追踪模块：检查环境变量 LOWLAT_COND_TRACE=1，记录基准时间戳并启动消费线程 */
    const char *trace_env = getenv("LOWLAT_COND_TRACE");
    if (trace_env && strcmp(trace_env, "1") == 0) {
        trace_enabled = 1;
        clock_gettime(CLOCK_BOOTTIME, &trace_clock.base_time);
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
        trace_clock.base_cnt = get_cntvct();
#else
        trace_clock.base_cnt = 0;
#endif
        start_trace_consumer();
    }
#endif
}

__attribute__((destructor)) void lowlat_cond_lib_fini(void)
{
#ifdef LOWLAT_COND_USE_TRACE
    if (trace_enabled) {
        trace_thread_running = 0;
        pthread_join(trace_thread, NULL);
        free(trace_buf);
    }
#endif

#ifdef LOWLAT_COND_THREAD_WHITELIST
    for (int i = 0; i < whitelist_pattern_count; i++) {
        free(whitelist_patterns[i]);
    }
    whitelist_pattern_count = 0;
#endif
}

/* ============================================================================
 * Futex 系统调用封装
 * ============================================================================ */
int futex_wait_atomic(atomic_int *uaddr, int val,
                      const struct timespec *timeout, int pshared)
{
    int op = FUTEX_WAIT;
    if (pshared == PTHREAD_PROCESS_PRIVATE)
        op |= FUTEX_PRIVATE_FLAG;
    int ret = syscall(SYS_futex, uaddr, op, val, timeout, NULL, 0);
    if (ret < 0) return -errno;
    return ret;
}

int futex_wake_atomic(atomic_int *uaddr, int nr_wake, int pshared)
{
    int op = FUTEX_WAKE;
    if (pshared == PTHREAD_PROCESS_PRIVATE)
        op |= FUTEX_PRIVATE_FLAG;
    int ret = syscall(SYS_futex, uaddr, op, nr_wake, NULL, NULL, 0);
    if (ret < 0) return -errno;
    return ret;
}

/* ============================================================================
 * 线程取消清理函数
 * ============================================================================ */
void lowlat_cond_wait_cleanup(void *arg)
{
    cleanup_arg_t *ca = (cleanup_arg_t *)arg;
    if (ca->enrolled) {
        atomic_fetch_sub_explicit(&ca->cond->waiter_count, 1, memory_order_release);
    }
#ifdef LOWLAT_COND_SAFE_DESTROY
    if (ca->active_refs_adjusted) {
        atomic_fetch_sub_explicit(&ca->cond->active_refs, 1, memory_order_release);
    }
#endif
    if (ca->nusers_adjusted) {
        --ca->mutex->__data.__nusers;
    }
    pthread_mutex_lock(ca->mutex);
}

/* ============================================================================
 * 辅助函数：调整自旋限制
 * ============================================================================ */
void lowlat_cond_adjust_spin(lowlat_cond_t *c, int wakeup)
{
    int old = atomic_load_explicit(&c->spin_limit, memory_order_relaxed);
    int new_val;
    if (wakeup) {
        new_val = old - 1;
        if (new_val < SPIN_LIMIT_MIN) new_val = SPIN_LIMIT_MIN;
    } else {
        new_val = old + 1;
        if (new_val > SPIN_LIMIT_MAX) new_val = SPIN_LIMIT_MAX;
    }
    atomic_store_explicit(&c->spin_limit, new_val, memory_order_relaxed);
}

/* ============================================================================
 * 懒初始化
 *
 * 状态转换：UNINIT ──CAS──▶ INITING ──设置字段──▶ INITED
 *           INITING        → 自旋等待对方完成，然后视为 INITED
 *           INVALID/DESTROYING → EINVAL
 *           INITED          → 直接返回 0
 *
 * 用于 PTHREAD_COND_INITIALIZER 静态初始化的场景：首次 wait/signal/broadcast
 * 时触发，不应用任何属性（默认 CLOCK_REALTIME + PTHREAD_PROCESS_PRIVATE）。
 * ============================================================================ */
int lowlat_cond_try_init(lowlat_cond_t *c)
{
    unsigned int cur = atomic_load_explicit(&c->magic, memory_order_acquire);
    if (cur == LOWLAT_COND_INITED) {
        return 0;
    }

    do {
        if (cur == LOWLAT_COND_INITING) {
            cpu_spin_pause();
            cur = atomic_load_explicit(&c->magic, memory_order_acquire);
            continue;
        }
        if (cur == LOWLAT_COND_INVALID || cur == LOWLAT_COND_DESTROYING) {
            return EINVAL;
        }
        if (atomic_compare_exchange_weak_explicit(
                &c->magic, &cur, LOWLAT_COND_INITING,
                memory_order_acq_rel, memory_order_acquire)) {
            atomic_store_explicit(&c->signal_seq, 0, memory_order_relaxed);
            atomic_store_explicit(&c->spin_limit, SPIN_LIMIT_INIT, memory_order_relaxed);
            atomic_store_explicit(&c->waiter_count, 0, memory_order_relaxed);
#ifdef LOWLAT_COND_SAFE_DESTROY
            atomic_store_explicit(&c->active_refs, 0, memory_order_relaxed);
#endif
            c->clock_id = CLOCK_REALTIME;
            c->pshared = PTHREAD_PROCESS_PRIVATE;

            atomic_store_explicit(&c->magic, LOWLAT_COND_INITED, memory_order_release);
            return 0;
        }
    } while (1);
}

/* ============================================================================
 * 内部验证函数
 * ============================================================================ */
int lowlat_cond_validate(pthread_cond_t *cond)
{
#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        return EINVAL;
    }
#endif
    lowlat_cond_t *c = (lowlat_cond_t *)cond;
    unsigned int magic = atomic_load_explicit(&c->magic, memory_order_acquire);

    switch (magic) {
        case LOWLAT_COND_INITED:
            return 0;
        case LOWLAT_COND_INVALID:
        case LOWLAT_COND_DESTROYING:
            return EINVAL;
        case LOWLAT_COND_UNINIT:
        case LOWLAT_COND_INITING:
            return lowlat_cond_try_init(c);
        default:
            return EINVAL;
    }
}

/* ============================================================================
 * pthread_cond_init helpers
 *
 * pthread_cond_init 的状态转换：
 *   INITED    → 允许重新初始化（POSIX 规定），直接返回 0
 *   UNINIT    ──CAS──▶ INITING ──init_complete──▶ INITED
 *   INITING   → 自旋等待对方完成，再根据结果决定
 *   INVALID/DESTROYING → EINVAL
 *
 * init_complete 内部若属性应用失败，则转入 INVALID：
 *   INITING ──属性失败──▶ INVALID
 * ============================================================================ */
static int init_check_entry_magic(unsigned int cur)
{
    if (cur == LOWLAT_COND_INITED) {
        LOWLAT_COND_DEBUG("init (reinit already init)");
        return 0;
    }
    if (cur == LOWLAT_COND_INVALID) {
        LOWLAT_COND_DEBUG("init exit (EINVAL, object invalidated)");
        return EINVAL;
    }
    if (cur == LOWLAT_COND_DESTROYING) {
        LOWLAT_COND_DEBUG("init exit (EINVAL, object destroying)");
        return EINVAL;
    }
    return 0;
}

static int init_handle_initing(lowlat_cond_t *c, unsigned int *cur)
{
    cpu_spin_pause();
    *cur = atomic_load_explicit(&c->magic, memory_order_acquire);
    if (*cur == LOWLAT_COND_INITED) {
        LOWLAT_COND_DEBUG("init (reinit after wait for init)");
        return -1;
    }
    if (*cur == LOWLAT_COND_INVALID) {
        LOWLAT_COND_DEBUG("init exit (EINVAL after wait for init failure)");
        return EINVAL;
    }
    if (*cur == LOWLAT_COND_DESTROYING) {
        LOWLAT_COND_DEBUG("init exit (EINVAL, object destroying during init)");
        return EINVAL;
    }
    return -1;
}

static int init_apply_attr(lowlat_cond_t *c, const pthread_condattr_t *attr)
{
    if (!attr) {
        return 0;
    }

    int clock_id;
    int ret = pthread_condattr_getclock(attr, &clock_id);
    if (ret != 0) {
        return ret;
    }
    c->clock_id = clock_id;

    int pshared;
    ret = pthread_condattr_getpshared(attr, &pshared);
    if (ret != 0) {
        return ret;
    }
    /* 不支持进程共享：标记为 INVALID，后续操作返回 EINVAL */
    if (pshared != PTHREAD_PROCESS_PRIVATE) {
        atomic_store_explicit(&c->magic, LOWLAT_COND_INVALID,
                              memory_order_release);
        LOWLAT_COND_DEBUG("init exit (ENOTSUP, object invalidated)");
        return ENOTSUP;
    }
    c->pshared = pshared;
    return 0;
}

static int init_complete(lowlat_cond_t *c, const pthread_condattr_t *attr)
{
    atomic_store_explicit(&c->signal_seq, 0, memory_order_relaxed);
    atomic_store_explicit(&c->spin_limit, SPIN_LIMIT_INIT, memory_order_relaxed);
    atomic_store_explicit(&c->waiter_count, 0, memory_order_relaxed);
#ifdef LOWLAT_COND_SAFE_DESTROY
    atomic_store_explicit(&c->active_refs, 0, memory_order_relaxed);
#endif
    c->clock_id = CLOCK_REALTIME;
    c->pshared = PTHREAD_PROCESS_PRIVATE;

    int ret = init_apply_attr(c, attr);
    if (ret != 0) {
        /* INITING ──属性失败──▶ INVALID：对象不可恢复 */
        atomic_store_explicit(&c->magic, LOWLAT_COND_INVALID,
                              memory_order_release);
        return ret;
    }

    /* INITING ──初始化完成──▶ INITED：release 保证上方字段写入对其他线程可见 */
    atomic_store_explicit(&c->magic, LOWLAT_COND_INITED,
                          memory_order_release);
    LOWLAT_COND_DEBUG("init exit (SUCCESS)");
    return 0;
}

static int init_claim_and_init(lowlat_cond_t *c, const pthread_condattr_t *attr)
{
    unsigned int cur = atomic_load_explicit(&c->magic, memory_order_acquire);

    do {
        if (cur == LOWLAT_COND_INITING) {
            int ret = init_handle_initing(c, &cur);
            if (ret >= 0) {
                return ret;
            }
            continue;
        }

        if (atomic_compare_exchange_weak_explicit(
                &c->magic, &cur, LOWLAT_COND_INITING,
                memory_order_acq_rel, memory_order_acquire)) {
            return init_complete(c, attr);
        }

        if (cur == LOWLAT_COND_INITED) {
            LOWLAT_COND_DEBUG("init (CAS retry after MAGIC)");
            continue;
        }
        if (cur == LOWLAT_COND_INVALID) {
            LOWLAT_COND_DEBUG("init exit (EINVAL, concurrent invalidation)");
            return EINVAL;
        }
        if (cur == LOWLAT_COND_DESTROYING) {
            LOWLAT_COND_DEBUG("init exit (EINVAL, concurrent destroy)");
            return EINVAL;
        }
    } while (1);
}

/* ============================================================================
 * pthread_cond_init
 * ============================================================================ */
int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr)
{
    LOWLAT_COND_DEBUG("init enter cond=%p attr=%p", (void*)cond, (void*)attr);

#ifdef LOWLAT_COND_THREAD_WHITELIST
    if (!is_thread_in_whitelist()) {
        ensure_dlsym_init();
        int ret = orig_pthread_cond_init(cond, attr);
        LOWLAT_COND_DEBUG("init exit (whitelist bypass) -> %d", ret);
        return ret;
    }
#endif

#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        LOWLAT_COND_DEBUG("init exit (invalid addr) -> EINVAL");
        return EINVAL;
    }
#endif

    lowlat_cond_t *c = (lowlat_cond_t *)cond;
    unsigned int cur = atomic_load_explicit(&c->magic, memory_order_acquire);

    int ret = init_check_entry_magic(cur);
    if (ret != 0) {
        return ret;
    }

    return init_claim_and_init(c, attr);
}

/* ============================================================================
 * pthread_cond_destroy
 *
 * 状态转换：
 *   INITED ──CAS──▶ DESTROYING ──无等待者──▶ UNINIT   (成功)
 *   INITED ──CAS──▶ DESTROYING ──有等待者──▶ INITED   (返回 EBUSY)
 *   非 INITED      → EINVAL
 *
 * DESTROYING 是短暂的中间态，通过 CAS 原子占位，防止并发 destroy/wait/signal。
 * 若发现有等待者，回退到 INITED 并返回 EBUSY；否则完成销毁转入 UNINIT。
 * ============================================================================ */
int pthread_cond_destroy(pthread_cond_t *cond)
{
    LOWLAT_COND_DEBUG("destroy enter cond=%p", (void*)cond);

#ifdef LOWLAT_COND_THREAD_WHITELIST
    if (!is_thread_in_whitelist()) {
        ensure_dlsym_init();
        int ret = orig_pthread_cond_destroy(cond);
        LOWLAT_COND_DEBUG("destroy exit (whitelist bypass) -> %d", ret);
        return ret;
    }
#endif

#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        LOWLAT_COND_DEBUG("destroy exit (invalid addr) -> EINVAL");
        return EINVAL;
    }
#endif

    lowlat_cond_t *c = (lowlat_cond_t *)cond;

    unsigned int cur = atomic_load_explicit(&c->magic, memory_order_acquire);
    if (cur != LOWLAT_COND_INITED) {
        LOWLAT_COND_DEBUG("destroy exit (bad magic) -> EINVAL");
        return EINVAL;
    }

    if (!atomic_compare_exchange_strong_explicit(
            &c->magic, &cur, LOWLAT_COND_DESTROYING,
            memory_order_acq_rel, memory_order_acquire)) {
        LOWLAT_COND_DEBUG("destroy exit (CAS failed, magic=0x%x) -> EINVAL", cur);
        return EINVAL;
    }

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：主动递增序列号并广播唤醒，疏散所有等待者 */
    atomic_fetch_add_explicit(&c->signal_seq, 1, memory_order_release);
    futex_wake_atomic((atomic_int*)&c->signal_seq, INT_MAX, c->pshared);

    /* 等待所有在 wait 函数内部的线程退出（active_refs 归零） */
    while (atomic_load_explicit(&c->active_refs, memory_order_acquire) > 0) {
        sched_yield();
    }
#else
    /* 默认模式：仅检查 waiter_count，不等待自旋阶段线程。
     *
     * 竞态窗口：waiter_count 仅在线程结束自旋、准备进入 futex 时才递增。
     * 处于自旋阶段的线程不被计入。因此：
     *   - 若线程 A 正在自旋，此时 destroy 检查 waiter_count == 0，
     *     销毁成功返回 0，但线程 A 仍在访问条件变量内存。
     *   - 自旋循环内不检查 magic（性能优先），线程 A 无法感知销毁，
     *     可能访问已释放内存或长时间自旋卡死。
     *
     * 这是默认模式下的已知权衡：极致低时延 vs 安全性。
     * 使用者必须通过协作式退出（join 所有线程）确保线程已完全离开 wait。
     * 若需自动安全销毁，应启用 LOWLAT_COND_SAFE_DESTROY。 */
    if (atomic_load_explicit(&c->waiter_count, memory_order_acquire) > 0) {
        atomic_store_explicit(&c->magic, LOWLAT_COND_INITED, memory_order_release);
        return EBUSY;
    }
#endif

    atomic_store_explicit(&c->magic, LOWLAT_COND_UNINIT, memory_order_release);
    LOWLAT_COND_DEBUG("destroy exit (SUCCESS)");
    return 0;
}

/* ============================================================================
 * 超时状态机
 * ============================================================================ */
void timeout_init(timeout_state_t *ts, int use_hw, clockid_t clock_id,
                  const struct timespec *abstime, uint64_t target_cnt, uint64_t freq)
{
    ts->use_hw = use_hw;
    ts->clock_id = clock_id;
    ts->abstime = abstime;
    ts->target_cnt = target_cnt;
    ts->freq = freq;
}

int timeout_check(timeout_state_t *ts)
{
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    if (ts->use_hw) {
        uint64_t cnt_now = get_cntvct();
        return (cnt_now >= ts->target_cnt) ? 1 : 0;
    } else {
#endif
        clock_gettime(ts->clock_id, &ts->now);
        const struct timespec *abstime = ts->abstime;
        if (ts->now.tv_sec > abstime->tv_sec ||
            (ts->now.tv_sec == abstime->tv_sec && ts->now.tv_nsec >= abstime->tv_nsec)) {
            return 1;
        }
        return 0;
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    }
#endif
}

void timeout_remaining(timeout_state_t *ts, struct timespec *remaining)
{
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    if (ts->use_hw) {
        uint64_t cnt_now = get_cntvct();
        if (__builtin_expect(cnt_now >= ts->target_cnt, 0)) {
            remaining->tv_sec = 0;
            remaining->tv_nsec = 0;
            return;
        }
        uint64_t remaining_cnt = ts->target_cnt - cnt_now;
        uint64_t remaining_ns = (remaining_cnt * NSEC_PER_SEC) / ts->freq;
        remaining->tv_sec = remaining_ns / NSEC_PER_SEC;
        remaining->tv_nsec = remaining_ns % NSEC_PER_SEC;
    } else {
#endif
        const struct timespec *abstime = ts->abstime;
        remaining->tv_sec = abstime->tv_sec - ts->now.tv_sec;
        remaining->tv_nsec = abstime->tv_nsec - ts->now.tv_nsec;
        if (remaining->tv_nsec < 0) {
            remaining->tv_sec--;
            remaining->tv_nsec += (long)NSEC_PER_SEC;
        }

        if (__builtin_expect(remaining->tv_sec < 0, 0)) {
            remaining->tv_sec = 0;
            remaining->tv_nsec = 0;
        }
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    }
#endif
}

/* ============================================================================
 * pthread_cond_wait helpers
 * ============================================================================ */

#ifndef PTHREAD_MUTEX_KIND_MASK_NP
#define PTHREAD_MUTEX_KIND_MASK_NP 3
#endif

/*
 * 检查调用者是否持有互斥量（仅 ERRORCHECK / RECURSIVE 类型）。
 *
 * POSIX 规定 pthread_cond_wait/timedwait 的调用者必须已锁定互斥量。
 * 若未持有就进入 wait 路径，后续 ++__nusers、cleanup_push、mutex_unlock
 * 等操作会使状态陷入不一致且难以回滚。此函数在进入复杂路径之前
 * 提前拦截，返回 EPERM。
 *
 * 仅检查 ERRORCHECK 和 RECURSIVE 类型：这两种类型的 mutex 维护
 * __owner 字段，可以判断当前持有者；NORMAL 类型不维护 __owner
 *（始终为 0），无法检查，对 NORMAL mutex 的未持有 unlock 属于
 * POSIX 定义的未定义行为。这与 glibc 原生 pthread_cond_wait 的
 * 行为一致。
 */
static int check_mutex_owner(pthread_mutex_t *mutex)
{
    int kind = mutex->__data.__kind & PTHREAD_MUTEX_KIND_MASK_NP;
    if (kind == PTHREAD_MUTEX_ERRORCHECK || kind == PTHREAD_MUTEX_RECURSIVE) {
        if (mutex->__data.__owner != (int)gettid_cached()) {
            LOWLAT_COND_DEBUG("mutex not owned by caller (owner=%d, tid=%ld) -> EPERM",
                              mutex->__data.__owner, gettid_cached());
            return EPERM;
        }
    }
    return 0;
}

static int wait_precheck(pthread_cond_t *cond, pthread_mutex_t *mutex, lowlat_cond_t **out_c)
{
#ifdef LOWLAT_COND_THREAD_WHITELIST
    if (!is_thread_in_whitelist()) {
        ensure_dlsym_init();
        int res = orig_pthread_cond_wait(cond, mutex);
        LOWLAT_COND_DEBUG("wait exit (whitelist bypass) -> %d", res);
        return res ? res : LOWLAT_COND_BYPASS_HANDLED;
    }
#endif
#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || mutex == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        LOWLAT_COND_DEBUG("wait exit (invalid addr) -> EINVAL");
        return EINVAL;
    }
#endif
    int owner_ret = check_mutex_owner(mutex);
    if (owner_ret != 0) {
        return owner_ret;
    }
    *out_c = (lowlat_cond_t *)cond;
    int ret = lowlat_cond_validate(cond);
    if (ret != 0) {
        LOWLAT_COND_DEBUG("wait exit (validate failed) -> %d", ret);
    }
    return ret;
}

static int wait_spin_phase(lowlat_cond_t *c, uint64_t old_seq, int limit)
{
    uint64_t spin_count = 1ULL << limit;
    for (uint64_t i = 0; i < spin_count; i++) {
        if (atomic_load_explicit(&c->signal_seq, memory_order_acquire) != old_seq) {
            LOWLAT_COND_DEBUG_EVENT('S', "spin hit: seq changed, exiting wait");
#ifdef LOWLAT_COND_SPIN_ADJUST
            lowlat_cond_adjust_spin(c, 1);
#endif
            return 0;
        }
#ifdef LOWLAT_COND_CANCEL_THREAD
        if ((i & LOWLAT_COND_CANCEL_CHECK_INTERVAL) == 0) {
            pthread_testcancel();
        }
#endif
        cpu_spin_pause();
#ifdef LOWLAT_COND_SPIN_SCHED_YIELD
        if ((i & LOWLAT_COND_SPIN_SCHED_YIELD_INTERVAL) == 0) {
            sched_yield();
        }
#endif
    }
    return -1;
}

static int wait_futex_error(int err, lowlat_cond_t *c, uint64_t old_seq, int *old_futex)
{
    switch (err) {
        case EINTR:
            /* futex 被信号中断（非取消），POSIX 允许返回但不是必须的。
             * 必须调用 pthread_testcancel：若中断由 pthread_cancel 触发，
             * 则取消请求在此处生效，清理函数被调用；否则仅更新 futex 期望值
             * 并继续等待。边界条件：若信号与 signal 同时到达，更新后的
             * old_futex 会使下次 futex_wait 立即返回 EAGAIN。 */
            LOWLAT_COND_DEBUG_EVENT('I', "futex interrupted by signal");
            *old_futex = (uint32_t)atomic_load_explicit(&c->signal_seq, memory_order_relaxed);
            pthread_testcancel();
            return 0;
        case EAGAIN: {
            /* futex 值已变（signal_seq 低 32 位 != old_futex），内核未入队。
             * 需检查 64 位序列号：若整体已变则确实被唤醒；否则仅低 32 位
             * 回绕或虚假不匹配，需更新期望值继续等待。
             * 边界条件：低 32 位回绕时可能触发 EAGAIN，但 64 位序列号
             * 不变，此时属于虚假 EAGAIN，不能误判为唤醒。 */
            uint64_t cur_seq = atomic_load_explicit(&c->signal_seq, memory_order_acquire);
            if (cur_seq != old_seq) {
                LOWLAT_COND_DEBUG_EVENT('A', "futex EAGAIN with seq change, waking");
#ifdef LOWLAT_COND_SPIN_ADJUST
                lowlat_cond_adjust_spin(c, 0);
#endif
                return 1;
            }
            LOWLAT_COND_DEBUG_EVENT('a', "futex EAGAIN but seq unchanged");
            *old_futex = (uint32_t)cur_seq;
            return 0;
        }
        default:
            return -err;
    }
}

static int wait_futex_phase(lowlat_cond_t *c, uint64_t old_seq, int *old_futex)
{
    while (1) {
        pthread_testcancel();
        int ret = futex_wait_atomic((atomic_int*)&c->signal_seq, *old_futex, NULL, c->pshared);

        if (ret == 0) {
            if (atomic_load_explicit(&c->signal_seq, memory_order_acquire) != old_seq) {
                LOWLAT_COND_DEBUG_EVENT('W', "futex woke, seq changed");
#ifdef LOWLAT_COND_SPIN_ADJUST
                lowlat_cond_adjust_spin(c, 0);
#endif
                return 0;
            }
            LOWLAT_COND_DEBUG_EVENT('s', "spurious wakeup");
            *old_futex = (uint32_t)atomic_load_explicit(&c->signal_seq, memory_order_relaxed);
        } else {
            int r = wait_futex_error(-ret, c, old_seq, old_futex);
            if (r > 0) {
                return 0;
            }
            if (r < 0) {
                return -r;
            }
        }
    }
}

/* ============================================================================
 * pthread_cond_wait
 * ============================================================================ */
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    LOWLAT_COND_DEBUG("wait enter cond=%p mutex=%p", (void*)cond, (void*)mutex);

    lowlat_cond_t * volatile c;
    volatile int res = 0;
    lowlat_cond_t *c_tmp = NULL;
    int early = wait_precheck(cond, mutex, &c_tmp);
    c = c_tmp;
    if (early != 0) {
        return (early == LOWLAT_COND_BYPASS_HANDLED) ? 0 : early;
    }

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：若条件变量正在销毁，拒绝进入等待 */
    if (atomic_load_explicit(&c->magic, memory_order_acquire) == LOWLAT_COND_DESTROYING) {
        LOWLAT_COND_DEBUG("wait exit (destroying) -> EINVAL");
        return EINVAL;
    }
#endif

    /* 保存当前序列号快照，后续自旋和 futex 均以此为基准判断是否被唤醒 */
    uint64_t old_seq = atomic_load_explicit(&c->signal_seq, memory_order_relaxed);
    int old_futex = (int)(uint32_t)old_seq;

    /* 初始化清理参数：enrolled/nusers_adjusted/active_refs_adjusted
     * 均为 0，在后续操作中逐步置位，清理函数据此判断需回滚哪些计数 */
    cleanup_arg_t ca = { .cond = c, .mutex = mutex, .enrolled = 0, .nusers_adjusted = 0
#ifdef LOWLAT_COND_SAFE_DESTROY
        , .active_refs_adjusted = 0
#endif
    };
    /*
     * __nusers 补偿机制：
     *
     * glibc 的 pthread_mutex_unlock 会递减 __nusers，pthread_mutex_lock 会递增。
     * 但 POSIX 规定 pthread_cond_wait 原子释放互斥量并进入等待，语义上
     * 调用者仍"持有"互斥量——wait 返回时互斥量必须被重新锁定。
     *
     * 若不补偿，unlock 后 __nusers 降为 0，其他线程调用 mutex_destroy 会成功，
     * 但 wait 返回时仍需操作该互斥量，导致 use-after-free。
     * （glibc tst-mutex8 测试即验证此场景。）
     *
     * 补偿策略：
     *   - unlock 前 ++__nusers（抵消 unlock 的递减，保持 __nusers 不变）
     *   - lock 后 --__nusers（抵消 lock 的递增，保持 __nusers 不变）
     *   - 线程取消时，清理函数在 pthread_mutex_lock 之后执行 --__nusers
     *
     * 边界条件：若 mutex 本身 __nusers == 0（异常状态），补偿后变为 1，
     * 这不会引入新问题，因为 mutex_destroy 检查的是 __nusers != 0。
     */
    ++mutex->__data.__nusers;
    ca.nusers_adjusted = 1;

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：递增 active_refs，标记当前线程在 wait 函数内部 */
    atomic_fetch_add_explicit(&c->active_refs, 1, memory_order_relaxed);
    ca.active_refs_adjusted = 1;
#endif

    /* 注册清理函数，确保线程取消时互斥量被重新锁定、计数被正确回滚 */
    pthread_cleanup_push(lowlat_cond_wait_cleanup, &ca);
    /* 解锁互斥量（POSIX 要求 wait 原子释放互斥量并进入等待） */
    pthread_mutex_unlock(mutex);

    int limit = atomic_load_explicit(&c->spin_limit, memory_order_relaxed);
    int spin_res = wait_spin_phase(c, old_seq, limit);
    if (spin_res == 0) {
        /* 自旋命中：signal_seq 已变，微秒级唤醒完成 */
        LOWLAT_COND_DEBUG_EVENT('S', "spin hit in wait");
#ifdef LOWLAT_COND_SAFE_DESTROY
        if (atomic_load_explicit(&c->magic, memory_order_acquire) == LOWLAT_COND_DESTROYING)
            res = EINVAL;
#endif
    } else {
        /*
        * 必须严格保证下面的执行顺序：
        *   1. 原子递增 waiter_count
        *   2. 设置 enrolled = 1
        *
        * 这两条语句之间 **绝对不能** 插入任何可能成为取消点的函数调用
        * （如 pthread_testcancel、futex、write 等），也不能插入可能引发
        * 线程取消的宏或内联函数。
        *
        * 原因：
        *   - 若在递增后、置位前发生线程取消，清理函数 lowlat_cond_wait_cleanup
        *     会检查 enrolled 标志，此时 enrolled == 0，导致它 **不会** 递减
        *     waiter_count，从而造成 waiter_count 永久泄漏，后续 destroy
        *     会永远返回 EBUSY。
        *
        * 如果将来需要在此区间增加取消点，必须同步重构 enrolled 与
        * waiter_count 的同步逻辑，确保清理函数能安全处理中间状态。
        */
        atomic_fetch_add_explicit(&c->waiter_count, 1, memory_order_acq_rel);
        ca.enrolled = 1;
        /* 边界条件：递增 waiter_count 后必须再次检查 magic。
         * 若在自旋期间 destroy 已将 magic 改为 DESTROYING 并完成销毁，
         * 此时条件变量内存可能已失效，继续 futex_wait 会导致
         * use-after-free。此检查在默认模式下不生效（无 SAFE_DESTROY），
         * 因为默认模式不设置 DESTROYING 中间态。 */
        if (atomic_load_explicit(&c->magic, memory_order_acquire) != LOWLAT_COND_INITED) {
            res = EINVAL;
        } else if (old_seq != atomic_load_explicit(&c->signal_seq, memory_order_acquire)) {
            LOWLAT_COND_DEBUG_EVENT('S', "seq changed before futex, exiting wait");
#ifdef LOWLAT_COND_SPIN_ADJUST
            lowlat_cond_adjust_spin(c, 1);
#endif
        } else {
            res = wait_futex_phase(c, old_seq, &old_futex);
#ifdef LOWLAT_COND_SAFE_DESTROY
            if (atomic_load_explicit(&c->magic, memory_order_acquire) == LOWLAT_COND_DESTROYING)
                res = EINVAL;
#endif
        }
    }

    pthread_cleanup_pop(0);
    /* 递减 waiter_count：仅当已 enrolled（进入 futex 阶段）时才递减 */
    if (ca.enrolled) {
        atomic_fetch_sub_explicit(&c->waiter_count, 1, memory_order_release);
    }

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：递减 active_refs，通知 destroy 线程当前线程已退出 wait */
    if (ca.active_refs_adjusted) {
        atomic_fetch_sub_explicit(&c->active_refs, 1, memory_order_release);
        ca.active_refs_adjusted = 0;
    }
#endif

    /* 回滚互斥量 nusers 计数：pthread_mutex_lock 已递增 __nusers，
     * 需抵消 unlock 前的补偿递增，使 __nusers 恢复为 wait 调用前的值 */
    if (ca.nusers_adjusted) {
        --mutex->__data.__nusers;
        ca.nusers_adjusted = 0;
    }
    /* POSIX 要求：wait 返回时互斥量必须被重新锁定 */
    int mret = pthread_mutex_lock(mutex);
    trace_record("pthread_cond_wait", 0);
    LOWLAT_COND_DEBUG("wait exit -> %d (enrolled=%d)", res ? res : mret, ca.enrolled);
    return res ? res : mret;
}

/* ============================================================================
 * pthread_cond_timedwait helpers
 * ============================================================================ */

static int timedwait_precheck(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                      const struct timespec *abstime, lowlat_cond_t **out_c)
{
#ifdef LOWLAT_COND_THREAD_WHITELIST
    if (!is_thread_in_whitelist()) {
        ensure_dlsym_init();
        int res = orig_pthread_cond_timedwait(cond, mutex, abstime);
        LOWLAT_COND_DEBUG("timedwait exit (whitelist bypass) -> %d", res);
        return res ? res : LOWLAT_COND_BYPASS_HANDLED;
    }
#endif
    if (abstime == NULL) {
        LOWLAT_COND_DEBUG("timedwait exit (abstime NULL) -> EINVAL");
        return EINVAL;
    }
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= (long)NSEC_PER_SEC) {
        LOWLAT_COND_DEBUG("timedwait exit (invalid nsec=%ld) -> EINVAL", (long)abstime->tv_nsec);
        return EINVAL;
    }
#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || mutex == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        LOWLAT_COND_DEBUG("timedwait exit (invalid addr) -> EINVAL");
        return EINVAL;
    }
#endif
    int owner_ret = check_mutex_owner(mutex);
    if (owner_ret != 0) {
        return owner_ret;
    }
    *out_c = (lowlat_cond_t *)cond;
    int ret = lowlat_cond_validate(cond);
    if (ret != 0) {
        LOWLAT_COND_DEBUG("timedwait exit (validate failed) -> %d", ret);
    }
    return ret;
}

static int timedwait_hw_init(lowlat_cond_t *c, const struct timespec *abstime,
                                     int *use_hw, uint64_t *target_cnt, uint64_t *freq)
{
    *use_hw = 0;
    *target_cnt = 0;
    *freq = 0;
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    if (c->clock_id == CLOCK_MONOTONIC || c->clock_id == CLOCK_REALTIME) {
        struct timespec mono_now;
        clock_gettime(c->clock_id, &mono_now);
        /* 边界条件：入口处已超时，直接返回 ETIMEDOUT，不进入自旋/futex。
         * POSIX 规定 abstime 是绝对时间，若已过则应立即返回超时。 */
        if (abstime->tv_sec < mono_now.tv_sec ||
            (abstime->tv_sec == mono_now.tv_sec && abstime->tv_nsec < mono_now.tv_nsec)) {
            LOWLAT_COND_DEBUG_EVENT('T', "already timed out at entry");
            return ETIMEDOUT;
        }
        uint64_t cnt_now = get_cntvct();
        *freq = get_cntfrq();
        uint64_t delta_sec  = abstime->tv_sec - mono_now.tv_sec;
        uint64_t delta_nsec = abstime->tv_nsec - mono_now.tv_nsec;
        if (abstime->tv_nsec < mono_now.tv_nsec) {
            delta_sec--;
            delta_nsec += NSEC_PER_SEC;
        }
        uint64_t delta_cnt = delta_sec * (*freq) + (delta_nsec * (*freq)) / NSEC_PER_SEC;
        *target_cnt = cnt_now + delta_cnt;
        *use_hw = 1;
    }
#else
    (void)c;
    (void)abstime;
#endif
    return 0;
}

static int timedwait_spin_phase(lowlat_cond_t *c, uint64_t old_seq, timeout_state_t *ts)
{
    uint64_t spin_count = 1ULL << atomic_load_explicit(&c->spin_limit, memory_order_relaxed);
    for (uint64_t i = 0; i < spin_count; i++) {
        if (timeout_check(ts)) {
            LOWLAT_COND_DEBUG_EVENT('T', "timed out during spin");
            return ETIMEDOUT;
        }
        if (atomic_load_explicit(&c->signal_seq, memory_order_acquire) != old_seq) {
            LOWLAT_COND_DEBUG_EVENT('S', "spin hit: seq changed");
#ifdef LOWLAT_COND_SPIN_ADJUST
            lowlat_cond_adjust_spin(c, 1);
#endif
            return 0;
        }
#ifdef LOWLAT_COND_CANCEL_THREAD
        if ((i & LOWLAT_COND_CANCEL_CHECK_INTERVAL) == 0) {
            pthread_testcancel();
        }
#endif
        cpu_spin_pause();
#ifdef LOWLAT_COND_SPIN_SCHED_YIELD
        if ((i & LOWLAT_COND_SPIN_SCHED_YIELD_INTERVAL) == 0) {
            sched_yield();
        }
#endif
    }
    return -1;
}

static int timedwait_deadline_check(lowlat_cond_t *c, uint64_t old_seq,
                                                timeout_state_t *ts, struct timespec *remaining)
{
    if (timeout_check(ts)) {
        LOWLAT_COND_DEBUG_EVENT('T', "timed out before futex wait");
        return ETIMEDOUT;
    }
    timeout_remaining(ts, remaining);
    /* 边界条件：remaining == 0 时，理论上已超时，但 signal 可能恰好在
     * 超时边界到达。先检查 signal_seq 是否已变：若已变则优先返回
     * "被唤醒"（POSIX 允许在超时与唤醒同时发生时返回 0）；否则确认超时。
     * 这避免了在超时瞬间丢失信号的问题。 */
    if (remaining->tv_sec == 0 && remaining->tv_nsec == 0) {
        if (atomic_load_explicit(&c->signal_seq, memory_order_acquire) != old_seq) {
            LOWLAT_COND_DEBUG_EVENT('W', "signal caught at timeout boundary");
            return 0;
        }
        LOWLAT_COND_DEBUG_EVENT('T', "remaining time zero, timed out");
        return ETIMEDOUT;
    }
    return -1;
}

static int timedwait_process_futex(lowlat_cond_t *c, uint64_t old_seq,
                                    uint32_t *old_futex, int futex_ret)
{
    if (futex_ret == 0) {
        if (atomic_load_explicit(&c->signal_seq, memory_order_acquire) != old_seq) {
            LOWLAT_COND_DEBUG_EVENT('W', "futex woke, seq changed");
            return 0;
        }
        LOWLAT_COND_DEBUG_EVENT('s', "spurious wakeup in timedwait");
        *old_futex = (uint32_t)atomic_load_explicit(&c->signal_seq, memory_order_relaxed);
        return 1;
    }

    int err = -futex_ret;
    switch (err) {
        case ETIMEDOUT:
            LOWLAT_COND_DEBUG_EVENT('t', "futex timed out");
            return ETIMEDOUT;
        case EINTR:
            LOWLAT_COND_DEBUG_EVENT('I', "futex interrupted");
            *old_futex = (uint32_t)atomic_load_explicit(&c->signal_seq, memory_order_relaxed);
            pthread_testcancel();
            return 1;
        case EAGAIN: {
            uint64_t cur_seq = atomic_load_explicit(&c->signal_seq, memory_order_acquire);
            if (cur_seq != old_seq) {
                LOWLAT_COND_DEBUG_EVENT('A', "futex EAGAIN with seq change");
                return 0;
            }
            LOWLAT_COND_DEBUG_EVENT('a', "futex EAGAIN but seq unchanged");
            *old_futex = (uint32_t)cur_seq;
            return 1;
        }
        default:
            LOWLAT_COND_DEBUG_EVENT('E', "futex error %d", err);
            return -err;
    }
}

static int timedwait_futex_iter(lowlat_cond_t *c, uint64_t old_seq,
                                 uint32_t *old_futex, timeout_state_t *ts)
{
    struct timespec remaining;
    int dl = timedwait_deadline_check(c, old_seq, ts, &remaining);
    if (dl >= 0) {
        return dl;
    }

    pthread_testcancel();

    int futex_ret = futex_wait_atomic((atomic_int*)&c->signal_seq,
                                      (int)*old_futex, &remaining, c->pshared);

    return timedwait_process_futex(c, old_seq, old_futex, futex_ret);
}

static int timedwait_futex_phase(lowlat_cond_t *c, uint64_t old_seq,
                                  uint32_t *old_futex, timeout_state_t *ts)
{
    int ret = 1;
    while (ret > 0)
        ret = timedwait_futex_iter(c, old_seq, old_futex, ts);

    if (ret == 0) {
#ifdef LOWLAT_COND_SPIN_ADJUST
        lowlat_cond_adjust_spin(c, 0);
#endif
        return 0;
    }
    if (ret == ETIMEDOUT) {
        return ETIMEDOUT;
    }
    return -ret;
}

static int timedwait_core(lowlat_cond_t *c, const struct timespec *abstime,
                          uint64_t old_seq, cleanup_arg_t *ca)
{
    int use_hw = 0;
    uint64_t target_cnt = 0, freq = 0;
    int hw_ret = timedwait_hw_init(c, abstime, &use_hw, &target_cnt, &freq);
    if (hw_ret != 0) {
        return hw_ret;
    }

    timeout_state_t ts;
    timeout_init(&ts, use_hw, c->clock_id, abstime, target_cnt, freq);

    int spin_res = timedwait_spin_phase(c, old_seq, &ts);
    if (spin_res >= 0) {
        return spin_res;
    }

    LOWLAT_COND_DEBUG_EVENT('F', "spin expired, entering futex timed wait");
    /*
    * 必须严格保证下面的执行顺序：
    *   1. 原子递增 waiter_count
    *   2. 设置 enrolled = 1
    *
    * 这两条语句之间 **绝对不能** 插入任何可能成为取消点的函数调用
    * （如 pthread_testcancel、futex、write 等），也不能插入可能引发
    * 线程取消的宏或内联函数。
    *
    * 原因：
    *   - 若在递增后、置位前发生线程取消，清理函数 lowlat_cond_wait_cleanup
    *     会检查 enrolled 标志，此时 enrolled == 0，导致它 **不会** 递减
    *     waiter_count，从而造成 waiter_count 永久泄漏，后续 destroy
    *     会永远返回 EBUSY。
    *
    * 如果将来需要在此区间增加取消点，必须同步重构 enrolled 与
    * waiter_count 的同步逻辑，确保清理函数能安全处理中间状态。
    */
    atomic_fetch_add_explicit(&c->waiter_count, 1, memory_order_acq_rel);
    ca->enrolled = 1;
    /* 边界条件：同 pthread_cond_wait，递增 waiter_count 后检查 magic，
     * 防止在自旋期间条件变量已被销毁的情况下继续 futex_wait。 */
    if (atomic_load_explicit(&c->magic, memory_order_acquire) != LOWLAT_COND_INITED) {
        return EINVAL;
    }
    if (old_seq != atomic_load_explicit(&c->signal_seq, memory_order_acquire)) {
        LOWLAT_COND_DEBUG_EVENT('S', "seq changed before futex, exiting");
#ifdef LOWLAT_COND_SPIN_ADJUST
        lowlat_cond_adjust_spin(c, 1);
#endif
        return 0;
    }

    uint32_t old_futex = (uint32_t)old_seq;
    int fret = timedwait_futex_phase(c, old_seq, &old_futex, &ts);
    return fret;
}

/* ============================================================================
 * pthread_cond_timedwait
 * ============================================================================ */
int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                           const struct timespec *abstime)
{
    LOWLAT_COND_DEBUG("timedwait enter cond=%p mutex=%p abstime=%p",
                  (void*)cond, (void*)mutex, (void*)abstime);
    lowlat_cond_t * volatile c;
    int res;
    lowlat_cond_t *c_tmp = NULL;
    int early = timedwait_precheck(cond, mutex, abstime, &c_tmp);
    c = c_tmp;
    if (early != 0) {
        return (early == LOWLAT_COND_BYPASS_HANDLED) ? 0 : early;
    }

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：若条件变量正在销毁，拒绝进入等待 */
    if (atomic_load_explicit(&c->magic, memory_order_acquire) == LOWLAT_COND_DESTROYING) {
        LOWLAT_COND_DEBUG("timedwait exit (destroying) -> EINVAL");
        return EINVAL;
    }
#endif

    /* 保存当前序列号快照 */
    uint64_t old_seq = atomic_load_explicit(&c->signal_seq, memory_order_relaxed);

    /* 初始化清理参数 */
    cleanup_arg_t ca = { .cond = c, .mutex = mutex, .enrolled = 0, .nusers_adjusted = 0
#ifdef LOWLAT_COND_SAFE_DESTROY
        , .active_refs_adjusted = 0
#endif
    };
    /* __nusers 补偿：同 pthread_cond_wait，详见 wait 中的注释 */
    ++mutex->__data.__nusers;
    ca.nusers_adjusted = 1;

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：递增 active_refs，标记当前线程在 wait 函数内部 */
    atomic_fetch_add_explicit(&c->active_refs, 1, memory_order_relaxed);
    ca.active_refs_adjusted = 1;
#endif

    pthread_cleanup_push(lowlat_cond_wait_cleanup, &ca);
    pthread_mutex_unlock(mutex);

    /* 核心等待逻辑：自旋 → futex（带超时） */
    res = timedwait_core(c, abstime, old_seq, &ca);

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：唤醒后检查是否正在销毁 */
    if (res == 0) {
        if (atomic_load_explicit(&c->magic, memory_order_acquire) == LOWLAT_COND_DESTROYING)
            res = EINVAL;
    }
#endif

    pthread_cleanup_pop(0);
    /* 递减 waiter_count */
    if (ca.enrolled) {
        atomic_fetch_sub_explicit(&c->waiter_count, 1, memory_order_release);
    }

#ifdef LOWLAT_COND_SAFE_DESTROY
    /* SAFE_DESTROY：递减 active_refs，通知 destroy 线程 */
    if (ca.active_refs_adjusted) {
        atomic_fetch_sub_explicit(&c->active_refs, 1, memory_order_release);
        ca.active_refs_adjusted = 0;
    }
#endif

    /* 回滚互斥量 nusers 计数：同 pthread_cond_wait，lock 已递增 __nusers，
     * 需抵消 unlock 前的补偿递增 */
    if (ca.nusers_adjusted) {
        --mutex->__data.__nusers;
        ca.nusers_adjusted = 0;
    }
    /* POSIX 要求：timedwait 返回时互斥量必须被重新锁定 */
    int mret = pthread_mutex_lock(mutex);
    trace_record("pthread_cond_timedwait", 0);
    LOWLAT_COND_DEBUG("timedwait exit -> %d (enrolled=%d)", res ? res : mret, ca.enrolled);
    return res ? res : mret;
}

/* ============================================================================
 * pthread_cond_signal
 * ============================================================================ */
int pthread_cond_signal(pthread_cond_t *cond)
{
    LOWLAT_COND_DEBUG("signal enter cond=%p", (void*)cond);
#ifdef LOWLAT_COND_THREAD_WHITELIST
    if (!is_thread_in_whitelist()) {
        ensure_dlsym_init();
        int ret = orig_pthread_cond_signal(cond);
        LOWLAT_COND_DEBUG("signal exit (whitelist bypass) -> %d", ret);
        return ret;
    }
#endif

#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        LOWLAT_COND_DEBUG("signal exit (invalid addr) -> EINVAL");
        return EINVAL;
    }
#endif

    lowlat_cond_t *c = (lowlat_cond_t *)cond;
    int ret = lowlat_cond_validate(cond);
    if (ret != 0) {
        LOWLAT_COND_DEBUG("signal exit (validate) -> %d", ret);
        return ret;
    }

    /* 原子递增序列号：自旋阶段线程通过 acquire 读取感知变化 */
    uint64_t old_val = atomic_fetch_add_explicit(&c->signal_seq, 1,
                                                 memory_order_release);

    int wc = atomic_load_explicit(&c->waiter_count, memory_order_acquire);
    if (wc > 0) {
        /* 仅当有 futex 等待者时才发起系统调用唤醒 */
        futex_wake_atomic((atomic_int*)&c->signal_seq, 1, c->pshared);
        LOWLAT_COND_DEBUG_EVENT('w', "wake one, waiters=%d", wc);
    } else {
        LOWLAT_COND_DEBUG_EVENT('0', "no waiters to wake");
    }

    /* 低 32 位回绕保护：futex 字溢出归零时，所有等待者的 futex_wait
     * 会因值不匹配返回 EAGAIN，需广播唤醒确保不遗漏。
     *
     * 边界条件分析：
     *   - 回绕本身不会导致死锁：futex_wake 按地址匹配而非值匹配，
     *     即使低 32 位归零，之前的 futex_wake 仍能唤醒等待者。
     *   - 但回绕瞬间存在窗口：signal 递增后低 32 位为 0，而等待者
     *     持有的 old_futex 也是 0（来自上一轮），futex_wait 会因
     *     值匹配成功而入队，但此时信号已发出，造成"刚入队就错过"。
     *   - 广播唤醒确保这些等待者被及时唤醒，而非等到下一次 signal。
     *   - 使用 __builtin_expect 标记为冷路径，回绕约每 2^32 次 signal
     *     才发生一次。 */
    if (__builtin_expect((uint32_t)(old_val + 1) == 0, 0)) {
        if (atomic_load_explicit(&c->waiter_count, memory_order_acquire) > 0) {
            futex_wake_atomic((atomic_int*)&c->signal_seq, INT_MAX, c->pshared);
            LOWLAT_COND_DEBUG_EVENT('R', "ROLLOVER BROADCAST detected, waking all waiters");
        }
    }

    trace_record("pthread_cond_signal", 1);
    LOWLAT_COND_DEBUG("signal exit -> 0");
    return 0;
}

/* ============================================================================
 * pthread_cond_broadcast
 * ============================================================================ */
int pthread_cond_broadcast(pthread_cond_t *cond)
{
    LOWLAT_COND_DEBUG("broadcast enter cond=%p", (void*)cond);
#ifdef LOWLAT_COND_THREAD_WHITELIST
    if (!is_thread_in_whitelist()) {
        ensure_dlsym_init();
        int ret = orig_pthread_cond_broadcast(cond);
        LOWLAT_COND_DEBUG("broadcast exit (whitelist bypass) -> %d", ret);
        return ret;
    }
#endif

#ifdef LOWLAT_COND_STRICT_CHECKS
    if (cond == NULL || (uintptr_t)cond < LOWLAT_COND_MIN_VALID_ADDR) {
        LOWLAT_COND_DEBUG("broadcast exit (invalid addr) -> EINVAL");
        return EINVAL;
    }
#endif

    lowlat_cond_t *c = (lowlat_cond_t *)cond;
    int ret = lowlat_cond_validate(cond);
    if (ret != 0) {
        LOWLAT_COND_DEBUG("broadcast exit (validate) -> %d", ret);
        return ret;
    }

    /* 原子递增序列号：一次递增足以使所有等待者感知变化 */
    atomic_fetch_add_explicit(&c->signal_seq, 1, memory_order_release);

    int wc = atomic_load_explicit(&c->waiter_count, memory_order_acquire);
    if (wc > 0) {
        /* INT_MAX 唤醒所有 futex 等待者 */
        futex_wake_atomic((atomic_int*)&c->signal_seq, INT_MAX, c->pshared);
        LOWLAT_COND_DEBUG_EVENT('B', "broadcast wake all, waiters=%d", wc);
    } else {
        LOWLAT_COND_DEBUG_EVENT('0', "no waiters to broadcast");
    }

    trace_record("pthread_cond_broadcast", 1);
    LOWLAT_COND_DEBUG("broadcast exit -> 0");
    return 0;
}
