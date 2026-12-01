/* test.c - 分级 ringlog 验证：隔离性 / 优先级 / 并发 */
#define _GNU_SOURCE
#include "ringlog.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define THREADS    4
#define PER_THREAD 5000

static volatile int g_start;
static size_t g_consumed;
static int g_errors;
static int g_last_seq[THREADS];
static int g_order[64];
static size_t g_order_n;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

static void record_order(int level, const char *text)
{
    if (g_order_n < sizeof(g_order) / sizeof(g_order[0])) {
        g_order[g_order_n++] = level;
    }
    (void)text;
}

/* 并发测试用：校验每线程序号单调 */
static int check_writer(int level, uint64_t ts, const char *text, size_t len, void *user)
{
    int tid, seq;
    (void)ts;
    (void)user;
    (void)len;
    (void)level;

    if (sscanf(text, "t%d %d", &tid, &seq) != 2 || tid < 0 || tid >= THREADS) {
        g_errors++;
        return 0;
    }
    if (seq <= g_last_seq[tid] || seq > PER_THREAD) g_errors++;
    g_last_seq[tid] = seq;
    g_consumed++;
    return 0;
}

/* 隔离/优先级测试用 */
static int order_writer(int level, uint64_t ts, const char *text, size_t len, void *user)
{
    (void)ts;
    (void)user;
    (void)len;
    record_order(level, text);
    return 0;
}

/* 每两条失败一条：用于验证 failed 计数 */
static int failing_writer(int level, uint64_t ts, const char *text, size_t len, void *user)
{
    static int n;
    (void)level;
    (void)ts;
    (void)text;
    (void)len;
    (void)user;
    return (n++ % 2 == 0) ? -1 : 0;
}

/* 假关中断钩子 */
static int      g_irq_saves;
static int      g_irq_restores;
static uint32_t fake_irq_save(void) { g_irq_saves++; return 0x5A5Au; }
static void     fake_irq_restore(uint32_t st) { if (st == 0x5A5Au) g_irq_restores++; }

static void *producer(void *arg)
{
    int tid = (int)(intptr_t)arg;
    int i;
    while (!g_start) { }
    for (i = 1; i <= PER_THREAD; i++) {
        RINGLOG_INFO("t%d %d", tid, i);
    }
    return NULL;
}

/* ---- 1. 分级隔离：DEBUG 灌满不影响 ERROR ---- */
static int test_isolation(void)
{
    int i, fail = 0;
    size_t dbg_pending, err_pending;

    ringlog_init(order_writer, NULL);
    ringlog_set_clock(NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    for (i = 0; i < 500; i++) RINGLOG_DEBUG("noise %d", i);   /* DEBUG 环 32 槽 */
    for (i = 0; i < 5; i++)   RINGLOG_ERROR("boom %d", i);    /* ERROR 环 16 槽 */

    dbg_pending = ringlog_pending_level(RINGLOG_LVL_DEBUG);
    err_pending = ringlog_pending_level(RINGLOG_LVL_ERROR);

    printf("[isolation] debug pending=%zu dropped=%u | error pending=%zu dropped=%u\n",
           dbg_pending, (unsigned)ringlog_dropped_level(RINGLOG_LVL_DEBUG),
           err_pending, (unsigned)ringlog_dropped_level(RINGLOG_LVL_ERROR));

    /* 单线程只会落在一个分片：只断言"该级满并开始丢弃"，不假设具体条数 */
    if (dbg_pending == 0) { printf("  FAIL: debug ring empty\n"); fail = 1; }
    if (ringlog_dropped_level(RINGLOG_LVL_DEBUG) == 0) { printf("  FAIL: debug never dropped\n"); fail = 1; }
    if (dbg_pending + ringlog_dropped_level(RINGLOG_LVL_DEBUG) != 500u) {
        printf("  FAIL: debug conservation\n"); fail = 1;
    }
    if (err_pending != 5) { printf("  FAIL: error lost when debug full\n"); fail = 1; }
    if (ringlog_dropped_level(RINGLOG_LVL_ERROR) != 0) { printf("  FAIL: error dropped\n"); fail = 1; }

    ringlog_flush(0);
    if (ringlog_pending() != 0) { printf("  FAIL: not drained\n"); fail = 1; }
    if (!fail) printf("[isolation] OK\n");
    return fail;
}

/* ---- 2. 优先级：FATAL 先于 ERROR，ERROR 先于 INFO ---- */
static int test_priority(void)
{
    size_t i, fail = 0;

    ringlog_init(order_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();
    g_order_n = 0;

    RINGLOG_INFO("info-1");
    RINGLOG_FATAL("fatal-1");
    RINGLOG_ERROR("error-1");
    RINGLOG_WARN("warn-1");
    RINGLOG_DEBUG("debug-1");
    RINGLOG_TRACE("trace-1");
    RINGLOG_FATAL("fatal-2");
    RINGLOG_ERROR("error-2");

    ringlog_flush(0);

    printf("[priority] order:");
    for (i = 0; i < g_order_n; i++) printf(" %d", g_order[i]);
    printf("\n");

    /* 期望：5,5,4,4,3,2,1,0 */
    {
        static const int expect[] = { 5, 5, 4, 4, 3, 2, 1, 0 };
        if (g_order_n != sizeof(expect) / sizeof(expect[0])) { printf("  FAIL: count\n"); fail = 1; }
        else for (i = 0; i < g_order_n; i++) {
            if (g_order[i] != expect[i]) { printf("  FAIL: position %zu got %d want %d\n", i, g_order[i], expect[i]); fail = 1; break; }
        }
    }
    if (!fail) printf("[priority] OK\n");
    return fail;
}

/* ---- 4. 批量上限：flush(3) 应按优先级先取 FATAL/ERROR ---- */
static int test_limit(void)
{
    int i, fail = 0;
    size_t n;

    ringlog_init(order_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();
    g_order_n = 0;

    RINGLOG_INFO("i1");
    RINGLOG_INFO("i2");
    RINGLOG_FATAL("f1");
    RINGLOG_FATAL("f2");
    RINGLOG_ERROR("e1");
    RINGLOG_ERROR("e2");

    n = ringlog_flush(3);

    printf("[limit] flushed=%zu order:", n);
    for (i = 0; i < (int)g_order_n; i++) printf(" %d", g_order[i]);
    printf(" | left fatal=%zu error=%zu info=%zu\n",
           ringlog_pending_level(RINGLOG_LVL_FATAL),
           ringlog_pending_level(RINGLOG_LVL_ERROR),
           ringlog_pending_level(RINGLOG_LVL_INFO));

    if (n != 3) { printf("  FAIL: count\n"); fail = 1; }
    if (g_order_n != 3 || g_order[0] != 5 || g_order[1] != 5 || g_order[2] != 4) {
        printf("  FAIL: order\n"); fail = 1;
    }
    if (ringlog_pending_level(RINGLOG_LVL_FATAL) != 0) { printf("  FAIL: fatal left\n"); fail = 1; }
    if (ringlog_pending_level(RINGLOG_LVL_ERROR) != 1) { printf("  FAIL: error left\n"); fail = 1; }
    if (ringlog_pending_level(RINGLOG_LVL_INFO) != 2) { printf("  FAIL: info left\n"); fail = 1; }
    if (!fail) printf("[limit] OK\n");

    ringlog_flush(0);
    return fail;
}

/* ---- 5. writer 失败计数 ---- */
static int test_failed(void)
{
    int fail = 0;

    ringlog_init(failing_writer, NULL);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    RINGLOG_ERROR("a");
    RINGLOG_ERROR("b");
    RINGLOG_ERROR("c");
    RINGLOG_ERROR("d");
    ringlog_flush(0);

    printf("[failed] failed=%u (expect 2), pending=%zu\n",
           (unsigned)ringlog_failed(), ringlog_pending());

    if (ringlog_failed() != 2) { printf("  FAIL: failed count\n"); fail = 1; }
    if (ringlog_pending() != 0) { printf("  FAIL: queue not drained after write failure\n"); fail = 1; }
    if (!fail) printf("[failed] OK\n");
    return fail;
}

/* ---- 6. 关中断钩子成对调用 ---- */
static int test_irq_hooks(void)
{
    int fail = 0;

    g_irq_saves = 0;
    g_irq_restores = 0;

    ringlog_init(order_writer, NULL);
    ringlog_set_irq_hooks(fake_irq_save, fake_irq_restore);
    ringlog_set_level(RINGLOG_LVL_TRACE);
    ringlog_reset_dropped();

    RINGLOG_INFO("irq-1");
    RINGLOG_ERROR("irq-2");
    ringlog_flush(0);

    printf("[irq] saves=%d restores=%d\n", g_irq_saves, g_irq_restores);

    if (g_irq_saves < 2) { printf("  FAIL: hooks not used\n"); fail = 1; }
    if (g_irq_saves != g_irq_restores) { printf("  FAIL: save/restore unbalanced\n"); fail = 1; }
    ringlog_set_irq_hooks(NULL, NULL);
    if (!fail) printf("[irq] OK\n");
    return fail;
}

/* ---- 3. 并发：4 生产者 + 1 消费者 ---- */
static int test_concurrent(void)
{
    pthread_t th[THREADS];
    int i, joined[THREADS];
    size_t total, consumed;
    int fail = 0;

    for (i = 0; i < THREADS; i++) g_last_seq[i] = 0;
    g_consumed = 0;
    g_errors = 0;
    g_start = 0;

    ringlog_init(check_writer, NULL);
    ringlog_set_clock(now_ms);
    ringlog_set_level(RINGLOG_LVL_TRACE);

    for (i = 0; i < THREADS; i++) {
        if (pthread_create(&th[i], NULL, producer, (void *)(intptr_t)i) != 0) {
            perror("pthread_create");
            return 1;
        }
    }

    g_start = 1;
    memset(joined, 0, sizeof(joined));
    while (1) {
        int alive = 0;
        for (i = 0; i < THREADS; i++) {
            if (joined[i]) continue;
            if (pthread_tryjoin_np(th[i], NULL) == 0) joined[i] = 1;
            else alive++;
        }
        ringlog_flush(0);
        if (!alive) break;
    }
    ringlog_flush(0);

    total = (size_t)THREADS * PER_THREAD;
    consumed = g_consumed;

    printf("[concurrent] calls=%zu consumed=%zu dropped=%u pending=%zu errors=%d\n",
           total, consumed, (unsigned)ringlog_dropped(), ringlog_pending(), g_errors);

    if (consumed + ringlog_dropped() != total) { printf("  FAIL: conservation\n"); fail = 1; }
    if (ringlog_pending() != 0) { printf("  FAIL: not drained\n"); fail = 1; }
    if (g_errors != 0) { printf("  FAIL: %d record errors\n", g_errors); fail = 1; }
    if (!fail) printf("[concurrent] OK\n");
    return fail;
}


/* ---------- 运行时配置 ---------- */
static int test_config(void)
{
    ringlog_config_t cfg;
    int fail = 0, i;

    ringlog_config_default(&cfg);
    printf("[config] default shards=%u slot=%u caps=", cfg.shards, cfg.slot_size);
    for (i = 0; i < RINGLOG_LVL_COUNT; i++) printf("%u ", cfg.cap[i]);
    printf("\n");
    if (cfg.shards != RINGLOG_SHARDS) { printf("  FAIL: default shards\n"); fail = 1; }

    /* 合法：4 分片、每级 32 槽、槽长 128 */
    cfg.shards = 4;
    for (i = 0; i < RINGLOG_LVL_COUNT; i++) cfg.cap[i] = 32;
    cfg.slot_size = 128;
    cfg.min_level = RINGLOG_LVL_TRACE;
    if (ringlog_init_ex(&cfg, order_writer, NULL) != 0) {
        printf("  FAIL: init_ex rejected valid config\n");
        fail = 1;
    } else {
        char big[200];
        size_t n;
        memset(big, 'x', sizeof big - 1);
        big[sizeof big - 1] = '\0';
        ringlog_set_level(RINGLOG_LVL_TRACE);
        ringlog_reset_dropped();
        g_order_n = 0;
        RINGLOG_INFO("%s", big);          /* 应被截到 128 */
        n = ringlog_flush(0);
        printf("[config] truncated write flushed=%zu\n", n);
        if (n != 1) { printf("  FAIL: truncated write lost\n"); fail = 1; }
    }

    /* 非法参数必须被拒 */
    {
        struct { const char *name; ringlog_config_t c; } bad[] = {
            { "shards=3 (not pow2)", { {32,32,32,32,32,32}, 3, 128, 0 } },
            { "shards=16 (>max)",    { {32,32,32,32,32,32}, 16, 128, 0 } },
            { "cap=33 (not pow2)",   { {33,32,32,32,32,32}, 1, 128, 0 } },
            { "slot too big",        { {32,32,32,32,32,32}, 1, RINGLOG_SLOT_SIZE + 1, 0 } },
            { "pool overflow",       { {64,64,64,64,64,64}, 1, 128, 0 } },
        };
        size_t k;
        for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
            int rc = ringlog_init_ex(&bad[k].c, order_writer, NULL);
            printf("[config] reject %-22s -> rc=%d\n", bad[k].name, rc);
            if (rc == 0) { printf("  FAIL: accepted invalid config\n"); fail = 1; }
        }
    }

    /* 回到默认，避免影响后续测试 */
    ringlog_config_default(&cfg);
    ringlog_init_ex(&cfg, order_writer, NULL);
    return fail;
}

/* ---------- 文件滚动 ---------- */
static long file_size(const char *p)
{
    FILE *f = fopen(p, "rb");
    long n;
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fclose(f);
    return n;
}

static int test_rotation(void)
{
    ringlog_file_t *f;
    ringlog_config_t cfg;
    char line[80];
    long base, r1, r2;
    int i, fail = 0;

    remove("/tmp/rl_rot.log");
    remove("/tmp/rl_rot.log.1");
    remove("/tmp/rl_rot.log.2");
    remove("/tmp/rl_rot.log.3");

    f = ringlog_file_open("/tmp/rl_rot.log", 4096, 2);
    if (f == NULL) { printf("  FAIL: file open\n"); return 1; }

    ringlog_config_default(&cfg);
    cfg.min_level = RINGLOG_LVL_TRACE;
    if (ringlog_init_ex(&cfg, ringlog_file_rotating_writer, f) != 0) {
        printf("  FAIL: init with rotating writer\n");
        ringlog_file_close(f);
        return 1;
    }
    ringlog_set_level(RINGLOG_LVL_TRACE);

    for (i = 0; i < 400; i++) {
        snprintf(line, sizeof line, "rotation-test-line-%03d-abcdefghijklmnopqrstuvwxyz", i);
        RINGLOG_INFO("%s", line);
        (void)ringlog_flush(0);
    }
    ringlog_file_close(f);

    base = file_size("/tmp/rl_rot.log");
    r1 = file_size("/tmp/rl_rot.log.1");
    r2 = file_size("/tmp/rl_rot.log.2");
    printf("[rotation] base=%ld .1=%ld .2=%ld (limit 4096, keep 2)\n", base, r1, r2);

    if (base < 0) { printf("  FAIL: base log missing\n"); fail = 1; }
    if (r1 < 0)   { printf("  FAIL: no rotated file .1\n"); fail = 1; }
    if (r2 < 0)   { printf("  FAIL: no rotated file .2\n"); fail = 1; }
    if (base > 4096 + 200) { printf("  FAIL: base log exceeds limit\n"); fail = 1; }
    if (file_size("/tmp/rl_rot.log.3") >= 0) {
        printf("  FAIL: kept more files than max_files\n"); fail = 1;
    }

    remove("/tmp/rl_rot.log");
    remove("/tmp/rl_rot.log.1");
    remove("/tmp/rl_rot.log.2");
    return fail;
}

int main(void)
{
    int fail = 0;
    fail |= test_isolation();
    fail |= test_priority();
    fail |= test_limit();
    fail |= test_failed();
    fail |= test_irq_hooks();
    fail |= test_concurrent();
    fail |= test_config();
    fail |= test_rotation();
    printf(fail ? "RESULT: FAIL\n" : "RESULT: ALL OK\n");
    return fail ? 1 : 0;
}
