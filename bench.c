/*
 * bench.c - ringlog 压力测试
 *
 * 五组：
 *   A 单线程 push 极限（含丢弃，测生产者路径开销）
 *   B 4 线程 push 极限
 *   C 格式化写入（ringlog_write，含 vsnprintf）
 *   D 端到端：1 生产者 + 1 消费者，跑 3 秒
 *   E 消费严重滞后：验证丢弃计数守恒
 *
 * 编译：gcc -std=c99 -O2 -pthread -Wall -Wextra -o bench bench.c ringlog.c
 */
#define _GNU_SOURCE
#include "ringlog.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define THREADS 4

static volatile int g_stop_prod;
static volatile int g_stop_cons;
static unsigned long  g_produced;
static unsigned long  g_consumed;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static int count_writer(int level, uint64_t ts, const char *text, size_t len, void *user)
{
    (void)level;
    (void)ts;
    (void)text;
    (void)len;
    (void)user;
    g_consumed++;
    return 0;
}

/* ---- A: 单线程 push ---- */
static void bench_push_single(size_t n)
{
    uint64_t t0, t1;
    double secs;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    t0 = now_ns();
    for (size_t i = 0; i < n; i++) {
        ringlog_write_raw(RINGLOG_LVL_INFO, "x", 1);
    }
    t1 = now_ns();

    secs = (double)(t1 - t0) / 1e9;
    printf("[A] push single   : %8.2f M calls/s   dropped=%u\n",
           (double)n / secs / 1e6, (unsigned)ringlog_dropped());
}

/* ---- B: 4 线程 push ---- */
static void *push_thread(void *arg)
{
    size_t n = (size_t)(uintptr_t)arg;
    for (size_t i = 0; i < n; i++) {
        ringlog_write_raw(RINGLOG_LVL_INFO, "x", 1);
    }
    return NULL;
}

static void bench_push_multi(size_t per_thread)
{
    pthread_t th[THREADS];
    uint64_t t0, t1;
    double secs;
    int i;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    t0 = now_ns();
    for (i = 0; i < THREADS; i++) {
        pthread_create(&th[i], NULL, push_thread, (void *)(uintptr_t)per_thread);
    }
    for (i = 0; i < THREADS; i++) {
        pthread_join(th[i], NULL);
    }
    t1 = now_ns();

    secs = (double)(t1 - t0) / 1e9;
    printf("[B] push 4 threads: %8.2f M calls/s   dropped=%u\n",
           (double)(per_thread * THREADS) / secs / 1e6, (unsigned)ringlog_dropped());
}

/* ---- B2: 4 线程写不同级别（分散到不同环的锁） ---- */
static void *push_thread_level(void *arg)
{
    int level = (int)((uintptr_t)arg % RINGLOG_LVL_COUNT);
    size_t n = 2000000;
    for (size_t i = 0; i < n; i++) {
        ringlog_write_raw(level, "x", 1);
    }
    return NULL;
}

static void bench_push_split(size_t per_thread)
{
    pthread_t th[THREADS];
    uint64_t t0, t1;
    double secs;
    int i;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    t0 = now_ns();
    for (i = 0; i < THREADS; i++) {
        pthread_create(&th[i], NULL, push_thread_level, (void *)(uintptr_t)i);
    }
    for (i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
    t1 = now_ns();

    secs = (double)(t1 - t0) / 1e9;
    printf("[B2] push 4 lvls   : %8.2f M calls/s   dropped=%u\n",
           (double)(per_thread * THREADS) / secs / 1e6, (unsigned)ringlog_dropped());
}

/* ---- C: 格式化写入 ---- */
static void bench_format(size_t n)
{
    uint64_t t0, t1;
    double secs;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    t0 = now_ns();
    for (size_t i = 0; i < n; i++) {
        RINGLOG_INFO("request id=%zu path=/api/v1/items status=200 ms=%d", i, (int)(i % 100));
    }
    t1 = now_ns();

    secs = (double)(t1 - t0) / 1e9;
    printf("[C] format write  : %8.2f M calls/s   dropped=%u\n",
           (double)n / secs / 1e6, (unsigned)ringlog_dropped());
}

/* ---- D: 端到端 ---- */
static void *e2e_producer(void *arg)
{
    unsigned long n = 0;
    (void)arg;
    while (!g_stop_prod) {
        for (int i = 0; i < 1000; i++) {
            ringlog_write_raw(RINGLOG_LVL_INFO, "payload-0123456789", 18);
        }
        n += 1000;
    }
    __atomic_fetch_add(&g_produced, n, __ATOMIC_RELAXED);
    return NULL;
}

static void *e2e_consumer(void *arg)
{
    (void)arg;
    while (!g_stop_cons) {
        ringlog_flush(256);
        sched_yield();
    }
    ringlog_flush(0);
    return NULL;
}

static void bench_end2end(int producers, double seconds)
{
    pthread_t pth[THREADS], cth;
    struct timespec ts;
    uint64_t t0, t1;
    double secs;
    int i;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();
    g_stop_prod = 0;
    g_stop_cons = 0;
    g_produced = 0;
    g_consumed = 0;

    pthread_create(&cth, NULL, e2e_consumer, NULL);
    for (i = 0; i < producers; i++) {
        pthread_create(&pth[i], NULL, e2e_producer, NULL);
    }

    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
    t0 = now_ns();
    nanosleep(&ts, NULL);
    t1 = now_ns();

    g_stop_prod = 1;                              /* 先停生产者 */
    for (i = 0; i < producers; i++) pthread_join(pth[i], NULL);
    g_stop_cons = 1;                              /* 生产者全停后，再让消费者收尾 */
    pthread_join(cth, NULL);

    secs = (double)(t1 - t0) / 1e9;
    printf("[D] end2end %dP1C : produced %6.2f M/s, consumed %6.2f M/s, dropped=%u pending=%zu\n",
           producers, (double)g_produced / secs / 1e6,
           (double)g_consumed / secs / 1e6, (unsigned)ringlog_dropped(), ringlog_pending());

    if (g_consumed + ringlog_dropped() + ringlog_pending() != g_produced) {
        printf("    FAIL: conservation %lu + %u + %zu != %lu\n",
               g_consumed, (unsigned)ringlog_dropped(), ringlog_pending(), g_produced);
    }
}

/* ---- E: 消费严重滞后 ---- */
static void *slow_consumer(void *arg)
{
    (void)arg;
    while (!g_stop_cons) {
        struct timespec ts = { 0, 10000000L };   /* 10 ms */
        nanosleep(&ts, NULL);
        ringlog_flush(1);                        /* 每次只取 1 条 */
    }
    return NULL;
}

static void bench_slow_consumer(size_t total)
{
    pthread_t cth;
    uint64_t t0, t1;
    double secs;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();
    g_stop_cons = 0;
    g_consumed = 0;

    pthread_create(&cth, NULL, slow_consumer, NULL);

    t0 = now_ns();
    for (size_t i = 0; i < total; i++) {
        ringlog_write_raw(RINGLOG_LVL_INFO, "x", 1);
    }
    t1 = now_ns();
    g_stop_cons = 1;
    pthread_join(cth, NULL);
    ringlog_flush(0);

    secs = (double)(t1 - t0) / 1e9;
    printf("[E] slow consumer : produced %lu in %.2fs (%.2f M/s), consumed %lu, dropped=%u\n",
           (unsigned long)total, secs, (double)total / secs / 1e6,
           g_consumed, (unsigned)ringlog_dropped());

    if (g_consumed + ringlog_dropped() != total) {
        printf("    FAIL: conservation %lu + %u != %zu\n",
               g_consumed, (unsigned)ringlog_dropped(), total);
    }
    if (ringlog_pending() != 0) {
        printf("    FAIL: pending=%zu after final flush\n", ringlog_pending());
    }
}

/* ---- F: 混合级别负载（10 秒） ---- */
static void *mixed_producer(void *arg)
{
    uint32_t seed = (uint32_t)(uintptr_t)arg * 2654435761u + 1u;
    unsigned long n = 0;

    while (!g_stop_prod) {
        for (int i = 0; i < 1000; i++) {
            uint32_t r;
            int lvl;

            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            r = seed % 100u;

            if (r < 50)      lvl = RINGLOG_LVL_DEBUG;
            else if (r < 80) lvl = RINGLOG_LVL_INFO;
            else if (r < 90) lvl = RINGLOG_LVL_WARN;
            else if (r < 98) lvl = RINGLOG_LVL_ERROR;
            else             lvl = RINGLOG_LVL_FATAL;

            ringlog_write_raw(lvl, "mixed-payload-0123456789", 23);
        }
        n += 1000;
    }
    __atomic_fetch_add(&g_produced, n, __ATOMIC_RELAXED);
    return NULL;
}

static void bench_mixed(int producers, double seconds)
{
    pthread_t pth[THREADS], cth;
    struct timespec ts;
    uint64_t t0, t1;
    double secs;
    int i;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();
    g_stop_prod = 0;
    g_stop_cons = 0;
    g_produced = 0;
    g_consumed = 0;

    pthread_create(&cth, NULL, e2e_consumer, NULL);
    for (i = 0; i < producers; i++) {
        pthread_create(&pth[i], NULL, mixed_producer, (void *)(uintptr_t)i);
    }

    ts.tv_sec = (time_t)seconds;
    ts.tv_nsec = (long)((seconds - (double)ts.tv_sec) * 1e9);
    t0 = now_ns();
    nanosleep(&ts, NULL);
    t1 = now_ns();

    g_stop_prod = 1;
    for (i = 0; i < producers; i++) pthread_join(pth[i], NULL);
    g_stop_cons = 1;
    pthread_join(cth, NULL);

    secs = (double)(t1 - t0) / 1e9;
    printf("[F] mixed %dP1C %.0fs: produced %6.2f M/s, consumed %6.2f M/s, "
           "dropped=%u pending=%zu\n",
           producers, seconds, (double)g_produced / secs / 1e6,
           (double)g_consumed / secs / 1e6, (unsigned)ringlog_dropped(),
           ringlog_pending());

    printf("    per level dropped: D=%u I=%u W=%u E=%u F=%u\n",
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_DEBUG),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_INFO),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_WARN),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_ERROR),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_FATAL));

    if (g_consumed + ringlog_dropped() + ringlog_pending() != g_produced) {
        printf("    FAIL: conservation\n");
    }
    if (ringlog_dropped_level(RINGLOG_LVL_FATAL) != 0) {
        /* 极端负载下 FATAL 环（默认 16 槽）会被打满：这是容量问题，不是并发错误 */
        printf("    WARN: FATAL dropped %u (cap=%d slots, 生产速率远超消费能力)\n",
               (unsigned)ringlog_dropped_level(RINGLOG_LVL_FATAL), RINGLOG_CAP_FATAL);
    }
}

/* ---- G: 分片均匀性 ---- */
static void *dist_thread(void *arg)
{
    int i;
    (void)arg;
    for (i = 0; i < 100; i++) {
        ringlog_write_raw(RINGLOG_LVL_INFO, "d", 1);
    }
    return NULL;
}

static void bench_shard_dist(void)
{
    pthread_t th[4];
    size_t pending;
    int i;

    ringlog_init(count_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    for (i = 0; i < 4; i++) pthread_create(&th[i], NULL, dist_thread, NULL);
    for (i = 0; i < 4; i++) pthread_join(th[i], NULL);

    pending = ringlog_pending_level(RINGLOG_LVL_INFO);
    {
        /* 只有 4 个线程，最多占满 4 个片 */
        const int active = (RINGLOG_SHARDS < 4) ? RINGLOG_SHARDS : 4;
        const int per = RINGLOG_CAP_INFO / RINGLOG_SHARDS - 1;
        printf("[G] shard dist    : 4 threads x100 INFO -> pending=%zu "
               "(uniform=%d, single-shard=%d)\n", pending, active * per, per);
    }
    ringlog_flush(0);
}

int main(void)
{
    printf("=== ringlog stress test (SHARDS=%d) ===\n", RINGLOG_SHARDS);
    bench_push_single(5000000);
    bench_push_multi(2000000);
    bench_push_split(2000000);
    bench_format(1000000);
    bench_end2end(1, 3.0);
    bench_end2end(4, 3.0);
    bench_slow_consumer(2000000);
    bench_mixed(4, 10.0);
    bench_shard_dist();
    printf("=== done ===\n");
    return 0;
}
