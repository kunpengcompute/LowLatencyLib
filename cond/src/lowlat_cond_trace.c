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

#ifdef LOWLAT_COND_USE_TRACE

static atomic_uint_fast64_t trace_write_errors = 0;

static void trace_write(int fd, const void *buf, size_t count)
{
    if (write(fd, buf, count) == -1)
        atomic_fetch_add_explicit(&trace_write_errors, 1, memory_order_relaxed);
}

trace_buffer_t *trace_buf = NULL;
int trace_enabled = 0;
pthread_t trace_thread;
int trace_thread_running = 0;

struct trace_clock_s trace_clock = {0};

#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
static uint64_t trace_freq = 0;
#endif

static int trace_process_one_entry(trace_entry_t *e, uint64_t base_ns,
                                    char *line_buf, char *write_buf,
                                    size_t *write_len, int fd, int max_spin)
{
    /* 自旋等待生产者就绪，acquire 语义确保读到 ready==1 后
     * 能看到 e->cnt/e->tid/e->func_name/e->entry 的写入 */
    int spin = 0;
    while (atomic_load_explicit(&e->ready, memory_order_acquire) == 0) {
        if (++spin >= max_spin) {
            /* 超时放弃，重置 ready 以便该槽位后续可被复用 */
            atomic_store_explicit(&e->ready, 0, memory_order_relaxed);
            return 0;
        }
        cpu_spin_pause();
    }

    /* 时间戳转换：硬件计数器 → 绝对纳秒 */
    uint64_t abs_ns;
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    if (trace_clock.base_cnt != 0) {
        uint64_t delta_cnt = e->cnt - trace_clock.base_cnt;
        uint64_t delta_ns = (delta_cnt * NSEC_PER_SEC) / trace_freq;
        abs_ns = base_ns + delta_ns;
    } else
#endif
    {
        /* 非 ARM64 或 base_cnt 未初始化，cnt 直接存储纳秒值 */
        abs_ns = e->cnt;
    }

    /* 格式化：[sec.nsec] tid=xxx func_name enter|exit */
    int len = snprintf(line_buf, TRACE_LINE_BUF_SIZE,
                       "[%llu.%09llu] tid=%ld %s %s\n",
                       (unsigned long long)(abs_ns / NSEC_PER_SEC),
                       (unsigned long long)(abs_ns % NSEC_PER_SEC),
                       e->tid, e->func_name,
                       e->entry ? "enter" : "exit");
    if (len > (int)TRACE_LINE_BUF_SIZE) len = TRACE_LINE_BUF_SIZE;

    /* 写缓冲区满时先 flush，减少 write() 调用次数 */
    if (*write_len + len > TRACE_WRITE_BUF_SIZE) {
        trace_write(fd, write_buf, *write_len);
        *write_len = 0;
    }
    memcpy(write_buf + *write_len, line_buf, len);
    *write_len += len;

    /* 重置 ready，释放该槽位供生产者复用 */
    atomic_store_explicit(&e->ready, 0, memory_order_relaxed);
    return 1;
}

static unsigned int trace_drain_entries(trace_buffer_t *buf, unsigned int tail,
                                         unsigned int head, uint64_t base_ns,
                                         char *line_buf, char *write_buf,
                                         size_t *write_len, int fd, int max_spin)
{
    while (tail != head) {
        unsigned int idx = tail & (TRACE_BUF_SIZE - 1);
        trace_entry_t *e = &buf->entries[idx];
        trace_process_one_entry(e, base_ns, line_buf, write_buf, write_len, fd, max_spin);
        tail++;
    }
    return tail;
}

static void trace_consumer_fini(int fd, char *write_buf, size_t write_len)
{
    if (write_len > 0)
        trace_write(fd, write_buf, write_len);
    if (fd != STDERR_FILENO)
        close(fd);
}

static void *trace_consumer(void *arg)
{
    trace_buffer_t *buf = (trace_buffer_t *)arg;
    char line_buf[TRACE_LINE_BUF_SIZE];
    char write_buf[TRACE_WRITE_BUF_SIZE];
    size_t write_len = 0;
    int fd = open(TRACE_LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, TRACE_LOG_MODE);
    if (fd < 0) fd = STDERR_FILENO;

#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    if (trace_freq == 0) trace_freq = get_cntfrq();
#endif
    /* 计算 base_time 对应的纳秒值，用于硬件计数器换算 */
    uint64_t base_ns = (uint64_t)trace_clock.base_time.tv_sec * NSEC_PER_SEC +
                       trace_clock.base_time.tv_nsec;

    unsigned int tail = 0;
    const int max_spin = TRACE_CONSUMER_MAX_SPIN;

    while (trace_thread_running) {
        unsigned int head = atomic_load_explicit(&buf->head, memory_order_acquire);
        tail = trace_drain_entries(buf, tail, head, base_ns,
                                    line_buf, write_buf, &write_len, fd, max_spin);

        /* 每轮排空后 flush 写缓冲区 */
        if (write_len > 0) {
            trace_write(fd, write_buf, write_len);
            write_len = 0;
        }

        /* 无新条目时休眠，避免 CPU 空转 */
        if (tail == head)
            usleep(TRACE_CONSUMER_SLEEP_US);
    }

    /* 停止信号后最终排空，确保不丢条目 */
    unsigned int head = atomic_load_explicit(&buf->head, memory_order_acquire);
    trace_drain_entries(buf, tail, head, base_ns,
                         line_buf, write_buf, &write_len, fd, max_spin);

    trace_consumer_fini(fd, write_buf, write_len);
    return NULL;
}

void start_trace_consumer(void)
{
    trace_buf = aligned_alloc(TRACE_BUF_ALIGN, sizeof(trace_buffer_t));
    if (!trace_buf) {
        trace_enabled = 0;
        return;
    }

    atomic_init(&trace_buf->head, 0);

    for (int i = 0; i < TRACE_BUF_SIZE; i++) {
        atomic_init(&trace_buf->entries[i].ready, 0);
    }

    trace_thread_running = 1;
    pthread_create(&trace_thread, NULL, trace_consumer, trace_buf);
}

void trace_record(const char *func_name, int entry)
{
    if (!trace_enabled) return;

    uint64_t cnt;
#if defined(__aarch64__) && defined(HW_CLOCK_GETTIME)
    cnt = get_cntvct();
#else
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    cnt = (uint64_t)ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
#endif

    long tid = gettid_cached();

    /* 原子递增 head 抢占槽位，relaxed 序即可：槽位内通过 ready 做同步 */
    unsigned int head = atomic_fetch_add_explicit(&trace_buf->head, 1,
                                                  memory_order_relaxed);
    unsigned int idx = head & (TRACE_BUF_SIZE - 1);
    trace_entry_t *e = &trace_buf->entries[idx];

    e->cnt = cnt;
    e->tid = tid;
    e->func_name = func_name;
    e->entry = entry;

    /* release 语义确保上方字段写入对消费者可见 */
    atomic_store_explicit(&e->ready, 1, memory_order_release);
}

#endif /* LOWLAT_COND_USE_TRACE */
