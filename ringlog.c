/*
 * ringlog.c - 分级 ringlog 实现（可选分片）
 *
 * 并发模型：
 *   - 每级（可选再分片）一个环形缓冲，各自一把 TTAS 自旋锁 / 关中断
 *   - head/spin 与 tail/stats 分属不同缓存行，避免 false sharing
 *   - 生产者按线程散列选片，同一级别多线程写也不会挤在一把锁上
 *   - 消费者单线程推进各级各片的 tail
 */
#include "ringlog.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define RINGLOG_ALIGN(n) __attribute__((aligned(n)))
#else
#define RINGLOG_ALIGN(n)
#endif

/* ---- 平台临界区 ----
 * 默认每个环一把 TTAS 自旋锁，只适合多核/线程环境。
 * 单核 MCU 必须调用 ringlog_set_irq_hooks() 注册关/开中断，
 * 否则主循环持锁时被中断、中断里又打日志会死锁。
 */
#ifndef RINGLOG_ENTER_CRITICAL
#define RINGLOG_ENTER_CRITICAL(r) uint32_t __ringlog_state = ringlog__enter(r)
#endif
#ifndef RINGLOG_EXIT_CRITICAL
#define RINGLOG_EXIT_CRITICAL(r)  ringlog__exit((r), __ringlog_state)
#endif

#if (RINGLOG_SHARDS & (RINGLOG_SHARDS - 1)) != 0 || RINGLOG_SHARDS < 1
#error "RINGLOG_SHARDS must be a power of two"
#endif

#if (RINGLOG_CAP_TRACE & (RINGLOG_CAP_TRACE - 1)) != 0
#error "RINGLOG_CAP_TRACE must be a power of two"
#endif
#if (RINGLOG_CAP_DEBUG & (RINGLOG_CAP_DEBUG - 1)) != 0
#error "RINGLOG_CAP_DEBUG must be a power of two"
#endif
#if (RINGLOG_CAP_INFO & (RINGLOG_CAP_INFO - 1)) != 0
#error "RINGLOG_CAP_INFO must be a power of two"
#endif
#if (RINGLOG_CAP_WARN & (RINGLOG_CAP_WARN - 1)) != 0
#error "RINGLOG_CAP_WARN must be a power of two"
#endif
#if (RINGLOG_CAP_ERROR & (RINGLOG_CAP_ERROR - 1)) != 0
#error "RINGLOG_CAP_ERROR must be a power of two"
#endif
#if (RINGLOG_CAP_FATAL & (RINGLOG_CAP_FATAL - 1)) != 0
#error "RINGLOG_CAP_FATAL must be a power of two"
#endif

#if (RINGLOG_CAP_TRACE / RINGLOG_SHARDS) < 2
#error "RINGLOG_CAP_TRACE / RINGLOG_SHARDS must be >= 2"
#endif
#if (RINGLOG_CAP_INFO / RINGLOG_SHARDS) < 2
#error "RINGLOG_CAP_INFO / RINGLOG_SHARDS must be >= 2"
#endif

#define RINGLOG_TOTAL_SLOTS \
    (RINGLOG_CAP_TRACE + RINGLOG_CAP_DEBUG + RINGLOG_CAP_INFO + \
     RINGLOG_CAP_WARN + RINGLOG_CAP_ERROR + RINGLOG_CAP_FATAL)

#define RINGLOG_RING_COUNT (RINGLOG_LVL_COUNT * RINGLOG_SHARDS_MAX)

typedef struct {
    uint64_t ts;
    uint16_t len;
    uint8_t  level;
    uint8_t  reserved;
    char     text[RINGLOG_SLOT_SIZE];
} ringlog_slot;

/* 缓存行分离：生产者只写 head/spin，消费者只写 tail/dropped/failed */
typedef struct {
    RINGLOG_ALIGN(64) volatile uint32_t head;   /* 生产者写 */
    volatile int      spin;                     /* 生产者写 */
    uint32_t          base;                     /* 常量 */
    uint32_t          mask;                     /* 常量 */

    RINGLOG_ALIGN(64) volatile uint32_t tail;   /* 消费者写 */
    volatile uint32_t dropped;                  /* 消费者写 */
    volatile uint32_t failed;                   /* 消费者写 */
} ringlog_ring;

static ringlog_slot       g_pool[RINGLOG_TOTAL_SLOTS];
static ringlog_ring       g_rings[RINGLOG_RING_COUNT];
static ringlog_writer_fn  g_writer;
static void              *g_user;
static ringlog_clock_fn   g_clock;
static volatile int       g_level = RINGLOG_LVL_INFO;
static FILE              *g_file;
static ringlog_irq_save_fn    g_irq_save;
static ringlog_irq_restore_fn g_irq_restore;

/* 每级总容量表（未分片）—— 编译期默认值 */
static const uint32_t g_caps[RINGLOG_LVL_COUNT] = {
    RINGLOG_CAP_TRACE, RINGLOG_CAP_DEBUG, RINGLOG_CAP_INFO,
    RINGLOG_CAP_WARN, RINGLOG_CAP_ERROR, RINGLOG_CAP_FATAL
};

/* 运行时配置（ringlog_init_ex 可改） */
static uint32_t g_cap_rt[RINGLOG_LVL_COUNT];
static uint32_t g_shards_rt = RINGLOG_SHARDS;
static uint32_t g_slot_size_rt = RINGLOG_SLOT_SIZE;

/* TTAS：先本地空转读，只在锁看似空闲时才发 CAS */
static void ringlog__spin_lock(volatile int *spin)
{
    for (;;) {
        if (__atomic_load_n(spin, __ATOMIC_RELAXED) == 0 &&
            __atomic_exchange_n(spin, 1, __ATOMIC_ACQUIRE) == 0) {
            return;
        }
        while (__atomic_load_n(spin, __ATOMIC_RELAXED) != 0) {
            /* 本地空转，不产生总线流量 */
        }
    }
}

static void ringlog__spin_unlock(volatile int *spin)
{
    __atomic_clear(spin, __ATOMIC_RELEASE);
}

static uint32_t ringlog__enter(ringlog_ring *r)
{
    if (g_irq_save != NULL) return g_irq_save();
    ringlog__spin_lock(&r->spin);
    return 0u;
}

static void ringlog__exit(ringlog_ring *r, uint32_t state)
{
    if (g_irq_restore != NULL) {
        g_irq_restore(state);
        return;
    }
    ringlog__spin_unlock(&r->spin);
}

static ringlog_slot *ringlog__slot(ringlog_ring *r, uint32_t pos)
{
    return &g_pool[r->base + (pos & r->mask)];
}

static ringlog_ring *ringlog__ring(int level, unsigned shard)
{
    if (level < 0) level = 0;
    if (level >= RINGLOG_LVL_COUNT) level = RINGLOG_LVL_COUNT - 1;
    if (shard >= g_shards_rt) shard = 0;
    return &g_rings[(unsigned)level * RINGLOG_SHARDS_MAX + shard];
}

/* 关键级别（ERROR/FATAL）量小、竞争少，保持单环全容量 */
static unsigned ringlog__shard_count(int level)
{
    return (level >= RINGLOG_LVL_ERROR) ? 1u : (unsigned)g_shards_rt;
}

/* 生产者选片：每个线程首次写入时领一个递增 ID，之后固定。
 * 用 TLS 地址做散列不可靠（相邻线程地址可能落在同一片）。 */
static __thread uint32_t g_shard_id = 0xFFFFFFFFu;
static volatile uint32_t g_shard_counter;

static unsigned ringlog__shard(void)
{
    if (g_shards_rt == 1u) return 0;
    if (g_shard_id == 0xFFFFFFFFu) {
        g_shard_id = __atomic_fetch_add(&g_shard_counter, 1u, __ATOMIC_RELAXED);
    }
    return (unsigned)(g_shard_id & (g_shards_rt - 1u));
}

/* ---- 配置 ---- */
void ringlog_config_default(ringlog_config_t *cfg)
{
    int level;
    if (cfg == NULL) return;
    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        cfg->cap[level] = g_caps[level];
    }
    cfg->shards = RINGLOG_SHARDS;
    cfg->slot_size = RINGLOG_SLOT_SIZE;
    cfg->min_level = RINGLOG_MIN_LEVEL;
}

int ringlog_init_ex(const ringlog_config_t *cfg, ringlog_writer_fn writer, void *user)
{
    uint32_t caps[RINGLOG_LVL_COUNT];
    uint32_t shards, slot_size, total = 0;
    int level, min_level;
    uint32_t base = 0;
    unsigned sh;

    if (cfg == NULL) return -1;

    shards = cfg->shards ? cfg->shards : (uint32_t)RINGLOG_SHARDS;
    slot_size = cfg->slot_size ? cfg->slot_size : (uint32_t)RINGLOG_SLOT_SIZE;
    min_level = cfg->min_level;

    if (shards < 1u || shards > (uint32_t)RINGLOG_SHARDS_MAX) return -1;
    if ((shards & (shards - 1u)) != 0u) return -1;
    if (slot_size == 0u || slot_size > (uint32_t)RINGLOG_SLOT_SIZE) return -1;
    if (min_level < 0 || min_level >= RINGLOG_LVL_COUNT) return -1;

    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        uint32_t c = cfg->cap[level] ? cfg->cap[level] : g_caps[level];
        uint32_t nsh = (level >= RINGLOG_LVL_ERROR) ? 1u : shards;

        if (c < 2u || (c & (c - 1u)) != 0u) return -1;   /* 必须是 2 的幂 */
        if (c / nsh < 2u) return -1;                      /* 每片至少 2 格 */
        caps[level] = c;
        total += c;
    }
    if (total > (uint32_t)RINGLOG_TOTAL_SLOTS) return -1; /* 超出静态池 */

    /* 参数全部合法后才提交，避免半初始化状态 */
    g_shards_rt = shards;
    g_slot_size_rt = slot_size;
    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        g_cap_rt[level] = caps[level];
    }

    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        unsigned nsh = (level >= RINGLOG_LVL_ERROR) ? 1u : shards;
        uint32_t cap = caps[level] / nsh;

        for (sh = 0; sh < (unsigned)RINGLOG_SHARDS_MAX; sh++) {
            ringlog_ring *r = &g_rings[(unsigned)level * RINGLOG_SHARDS_MAX + sh];
            r->base = base;
            r->mask = cap - 1u;
            r->head = 0;
            r->tail = 0;
            r->dropped = 0;
            r->failed = 0;
            r->spin = 0;
            if (sh < nsh) base += cap;
        }
    }

    g_writer = writer;
    g_user = user;
    __atomic_store_n(&g_level, min_level, __ATOMIC_RELAXED);
    return 0;
}

void ringlog_init(ringlog_writer_fn writer, void *user)
{
    ringlog_config_t cfg;
    ringlog_config_default(&cfg);
    (void)ringlog_init_ex(&cfg, writer, user);
}

int ringlog_reinit(const ringlog_config_t *cfg)
{
    /* 保留当前出口，只换结构参数 */
    return ringlog_init_ex(cfg, g_writer, g_user);
}

void ringlog_set_clock(ringlog_clock_fn clock)
{
    g_clock = clock;
}

void ringlog_set_level(int level)
{
    if (level < 0) level = 0;
    if (level >= RINGLOG_LVL_COUNT) level = RINGLOG_LVL_COUNT - 1;
    __atomic_store_n(&g_level, level, __ATOMIC_RELAXED);
}

int ringlog_level(void)
{
    return __atomic_load_n(&g_level, __ATOMIC_RELAXED);
}

void ringlog_set_file(void *fp)
{
    g_file = (FILE *)fp;
}

/* ---- 带滚动的文件出口 ---- */
static const char *ringlog__level_name(int level);

struct ringlog_file_s {
    FILE    *fp;
    char     path[512];
    uint64_t max_bytes;   /* 0 = 不限制 */
    uint32_t max_files;   /* 保留的历史文件数，0 = 只保留当前文件 */
    uint64_t written;     /* 当前文件已写字节 */
    int      broken;
};

static int ringlog__file_rotate(ringlog_file_t *f)
{
    char oldp[600];
    char newp[600];
    uint32_t i;

    if (f->fp != NULL) {
        fclose(f->fp);
        f->fp = NULL;
    }

    if (f->max_files > 0u) {
        /* 删最旧的，其余依次后移 */
        snprintf(oldp, sizeof(oldp), "%s.%u", f->path, f->max_files);
        (void)remove(oldp);
        for (i = f->max_files; i > 1u; i--) {
            snprintf(oldp, sizeof(oldp), "%s.%u", f->path, i - 1u);
            snprintf(newp, sizeof(newp), "%s.%u", f->path, i);
            (void)rename(oldp, newp);
        }
        snprintf(newp, sizeof(newp), "%s.1", f->path);
        (void)rename(f->path, newp);
    } else {
        (void)remove(f->path);
    }

    f->fp = fopen(f->path, "a");
    if (f->fp == NULL) {
        f->broken = 1;
        return -1;
    }
    f->written = 0u;
    return 0;
}

ringlog_file_t *ringlog_file_open(const char *path, uint64_t max_bytes,
                                  uint32_t max_files)
{
    ringlog_file_t *f;
    size_t n;

    if (path == NULL) return NULL;
    n = strlen(path);
    if (n == 0u || n >= sizeof(((ringlog_file_t *)0)->path)) return NULL;

    f = (ringlog_file_t *)calloc(1, sizeof(*f));
    if (f == NULL) return NULL;

    memcpy(f->path, path, n + 1u);
    f->max_bytes = max_bytes;
    f->max_files = max_files;
    f->fp = fopen(f->path, "a");
    if (f->fp == NULL) {
        free(f);
        return NULL;
    }
    f->written = (uint64_t)ftell(f->fp);
    return f;
}

void ringlog_file_close(ringlog_file_t *f)
{
    if (f == NULL) return;
    if (f->fp != NULL) fclose(f->fp);
    free(f);
}

int ringlog_file_rotating_writer(int level, uint64_t timestamp_ms,
                                 const char *text, size_t len, void *user)
{
    ringlog_file_t *f = (ringlog_file_t *)user;
    size_t estimate;
    int rc;

    if (f == NULL || f->fp == NULL || f->broken) return -1;

    estimate = len + 48u;   /* 时间戳 + 级别名 + 换行 */
    if (f->max_bytes != 0u && f->written + (uint64_t)estimate > f->max_bytes) {
        if (ringlog__file_rotate(f) != 0) return -1;
    }

    if (timestamp_ms != 0u) {
        rc = fprintf(f->fp, "%" PRIu64 ".%03" PRIu64 " %s %.*s\n",
                     timestamp_ms / 1000u, timestamp_ms % 1000u,
                     ringlog__level_name(level), (int)len, text);
    } else {
        rc = fprintf(f->fp, "%s %.*s\n",
                     ringlog__level_name(level), (int)len, text);
    }
    if (rc < 0) return -1;

    f->written += (uint64_t)rc;
    (void)fflush(f->fp);    /* 崩溃/断电时不丢最后几条 */
    return 0;
}

void ringlog_set_irq_hooks(ringlog_irq_save_fn save, ringlog_irq_restore_fn restore)
{
    g_irq_save = save;
    g_irq_restore = restore;
}

/* ---- 生产者 ---- */
void ringlog_write_raw(int level, const char *text, size_t len)
{
    ringlog_ring *r;
    ringlog_slot *slot;
    uint32_t head, next;

    if (text == NULL) return;
    if (len > g_slot_size_rt) len = g_slot_size_rt;

    {
        unsigned shard = ringlog__shard();
        if (shard >= ringlog__shard_count(level)) shard = 0;
        r = ringlog__ring(level, shard);
    }

    RINGLOG_ENTER_CRITICAL(r);

    head = r->head;
    next = (head + 1u) & r->mask;
    if (next == __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&r->dropped, 1u, __ATOMIC_RELAXED);
        RINGLOG_EXIT_CRITICAL(r);
        return;
    }

    slot = ringlog__slot(r, head);
    slot->ts = (g_clock != NULL) ? g_clock() : 0u;
    slot->len = (uint16_t)len;
    slot->level = (uint8_t)level;
    if (len != 0) memcpy(slot->text, text, len);
    slot->text[len] = '\0';

    __atomic_store_n(&r->head, next, __ATOMIC_RELEASE);

    RINGLOG_EXIT_CRITICAL(r);
}

void ringlog_write(int level, const char *fmt, ...)
{
    char buf[RINGLOG_SLOT_SIZE + 1];
    va_list ap;
    int n;

    if (level < __atomic_load_n(&g_level, __ATOMIC_RELAXED)) return;
    if (fmt == NULL) return;

    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n < 0) return;
    if ((size_t)n > RINGLOG_SLOT_SIZE) n = RINGLOG_SLOT_SIZE;

    ringlog_write_raw(level, buf, (size_t)n);
}

/* ---- 消费者 ---- */
static size_t ringlog__flush_shard(ringlog_ring *r, size_t max_records)
{
    uint32_t tail = r->tail;
    uint32_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    size_t done = 0;

    while (tail != head && (max_records == 0 || done < max_records)) {
        ringlog_slot *slot = ringlog__slot(r, tail);
        if (g_writer != NULL) {
            if (g_writer(slot->level, slot->ts, slot->text, slot->len, g_user) != 0) {
                __atomic_fetch_add(&r->failed, 1u, __ATOMIC_RELAXED);
            }
        }
        tail = (tail + 1u) & r->mask;
        __atomic_store_n(&r->tail, tail, __ATOMIC_RELEASE);
        done++;
        head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    }
    return done;
}

size_t ringlog_flush_level(int level, size_t max_records)
{
    size_t done = 0;
    unsigned shard;

    for (shard = 0; shard < ringlog__shard_count(level); shard++) {
        if (max_records != 0 && done >= max_records) break;
        done += ringlog__flush_shard(ringlog__ring(level, shard),
                                     max_records == 0 ? 0 : max_records - done);
    }
    return done;
}

size_t ringlog_flush(size_t max_records)
{
    size_t done = 0;
    int level;

    for (level = RINGLOG_LVL_FATAL; level >= RINGLOG_LVL_TRACE; level--) {
        if (max_records != 0 && done >= max_records) break;
        done += ringlog_flush_level(level, max_records == 0 ? 0 : max_records - done);
    }
    return done;
}

size_t ringlog_pending_level(int level)
{
    size_t total = 0;
    unsigned shard;

    for (shard = 0; shard < ringlog__shard_count(level); shard++) {
        ringlog_ring *r = ringlog__ring(level, shard);
        uint32_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
        uint32_t tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
        total += (size_t)((head - tail) & r->mask);
    }
    return total;
}

size_t ringlog_pending(void)
{
    size_t total = 0;
    int level;
    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        total += ringlog_pending_level(level);
    }
    return total;
}

uint32_t ringlog_dropped_level(int level)
{
    uint32_t total = 0;
    unsigned shard;
    for (shard = 0; shard < ringlog__shard_count(level); shard++) {
        total += __atomic_load_n(&ringlog__ring(level, shard)->dropped, __ATOMIC_RELAXED);
    }
    return total;
}

uint32_t ringlog_dropped(void)
{
    uint32_t total = 0;
    int level;
    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        total += ringlog_dropped_level(level);
    }
    return total;
}

uint32_t ringlog_failed_level(int level)
{
    uint32_t total = 0;
    unsigned shard;
    for (shard = 0; shard < ringlog__shard_count(level); shard++) {
        total += __atomic_load_n(&ringlog__ring(level, shard)->failed, __ATOMIC_RELAXED);
    }
    return total;
}

uint32_t ringlog_failed(void)
{
    uint32_t total = 0;
    int level;
    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        total += ringlog_failed_level(level);
    }
    return total;
}

/* 同时清零 dropped 与 failed */
void ringlog_reset_dropped(void)
{
    int level;
    unsigned shard;

    for (level = 0; level < RINGLOG_LVL_COUNT; level++) {
        for (shard = 0; shard < ringlog__shard_count(level); shard++) {
            ringlog_ring *r = ringlog__ring(level, shard);
            RINGLOG_ENTER_CRITICAL(r);
            __atomic_store_n(&r->dropped, 0u, __ATOMIC_RELAXED);
            __atomic_store_n(&r->failed, 0u, __ATOMIC_RELAXED);
            RINGLOG_EXIT_CRITICAL(r);
        }
    }
}

/* ---- 内置 file writer ---- */
static const char *ringlog__level_name(int level)
{
    switch (level) {
        case RINGLOG_LVL_TRACE: return "TRACE";
        case RINGLOG_LVL_DEBUG: return "DEBUG";
        case RINGLOG_LVL_INFO:  return "INFO ";
        case RINGLOG_LVL_WARN:  return "WARN ";
        case RINGLOG_LVL_ERROR: return "ERROR";
        case RINGLOG_LVL_FATAL: return "FATAL";
        default:                return "?????";
    }
}

int ringlog_file_writer(int level, uint64_t timestamp_ms,
                        const char *text, size_t len, void *user)
{
    FILE *fp = (FILE *)(user != NULL ? user : (g_file != NULL ? (void *)g_file : (void *)stderr));
    int rc;

    if (timestamp_ms != 0u) {
        rc = fprintf(fp, "%" PRIu64 ".%03" PRIu64 " %s %.*s\n",
                     timestamp_ms / 1000u, timestamp_ms % 1000u,
                     ringlog__level_name(level), (int)len, text);
    } else {
        rc = fprintf(fp, "%s %.*s\n", ringlog__level_name(level), (int)len, text);
    }
    return rc < 0 ? -1 : 0;
}
