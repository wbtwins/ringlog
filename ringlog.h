/*
 * ringlog.h - 分级异步日志：每个级别一个独立环形缓冲（可选分片）
 *
 * 设计
 *   - 6 个级别各有一个定长槽环形缓冲，互不挤占
 *   - 可选 RINGLOG_SHARDS：同一级别再分成 N 片，生产者按线程散列选片，
 *     消除多线程写同一级别的锁竞争
 *   - 生产者（任意线程 / 中断）只做一次定长拷贝，无 I/O、无 malloc
 *   - 消费者按优先级取：FATAL → ERROR → WARN → INFO → DEBUG → TRACE
 *   - 任一缓冲满时丢弃并计数，永不阻塞调用方
 *
 * 纯 C99 + GCC/Clang __atomic 内建。单核 MCU 必须注册关中断钩子。
 */
#ifndef RINGLOG_H
#define RINGLOG_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 每级缓冲容量（必须是 2 的幂，且 >= 2*RINGLOG_SHARDS） ---- */
#ifndef RINGLOG_CAP_TRACE
#define RINGLOG_CAP_TRACE 16
#endif
#ifndef RINGLOG_CAP_DEBUG
#define RINGLOG_CAP_DEBUG 64
#endif
#ifndef RINGLOG_CAP_INFO
#define RINGLOG_CAP_INFO 64
#endif
#ifndef RINGLOG_CAP_WARN
#define RINGLOG_CAP_WARN 64
#endif
#ifndef RINGLOG_CAP_ERROR
#define RINGLOG_CAP_ERROR 32
#endif
#ifndef RINGLOG_CAP_FATAL
#define RINGLOG_CAP_FATAL 16
#endif

/* 每级分片数：1 = 不分片（默认）；4/8 可显著降低多线程同级别写的锁竞争 */
#ifndef RINGLOG_SHARDS
#define RINGLOG_SHARDS 1
#endif

/* 编译期允许的最大分片数：运行时配置不能超过它（决定 g_rings 数组大小） */
#ifndef RINGLOG_SHARDS_MAX
#define RINGLOG_SHARDS_MAX 8
#endif

#ifndef RINGLOG_SLOT_SIZE
#define RINGLOG_SLOT_SIZE 192
#endif

#ifndef RINGLOG_MIN_LEVEL
#define RINGLOG_MIN_LEVEL 0
#endif

/* ---- 级别 ---- */
enum {
    RINGLOG_LVL_TRACE = 0,
    RINGLOG_LVL_DEBUG,
    RINGLOG_LVL_INFO,
    RINGLOG_LVL_WARN,
    RINGLOG_LVL_ERROR,
    RINGLOG_LVL_FATAL,
    RINGLOG_LVL_COUNT
};

/* 消费者写出口：返回 0 表示已写出，非 0 计入失败计数 */
typedef int (*ringlog_writer_fn)(int level, uint64_t timestamp_ms,
                                 const char *text, size_t len, void *user);

/* 毫秒时钟，可为 NULL。64 位，不会 49 天回绕 */
typedef uint64_t (*ringlog_clock_fn)(void);

/* 关中断钩子：嵌入式注册；未注册时退化为自旋锁（仅适合多核/线程环境） */
typedef uint32_t (*ringlog_irq_save_fn)(void);
typedef void (*ringlog_irq_restore_fn)(uint32_t state);

void ringlog_init(ringlog_writer_fn writer, void *user);

/* ---- 运行时配置 ----
 * 编译期宏给出的是上限与默认值；下面的结构体让程序在启动时按实际核数、
 * 内存预算调整槽数与分片数，不必重新编译。
 * 字段填 0 表示沿用编译期默认值。
 */
typedef struct {
    uint32_t cap[RINGLOG_LVL_COUNT]; /* 每级槽数，必须 2 的幂 */
    uint32_t shards;                 /* 分片数，2 的幂，1..RINGLOG_SHARDS_MAX */
    uint32_t slot_size;              /* 槽内文本容量，<= RINGLOG_SLOT_SIZE */
    int      min_level;              /* 低于该级别直接丢弃 */
} ringlog_config_t;

/* 用编译期默认值填充 cfg */
void ringlog_config_default(ringlog_config_t *cfg);

/* 带配置初始化：成功 0，参数非法 -1（此时不改变任何状态） */
int ringlog_init_ex(const ringlog_config_t *cfg, ringlog_writer_fn writer, void *user);

/* 用新配置重新初始化，保留当前 writer/user。
 * 注意：会重置所有环的 head/tail，未消费的日志被丢弃。
 * 热重载配置时使用（ringlog_config.h 的 ringlog_reload_* 内部调用它）。 */
int ringlog_reinit(const ringlog_config_t *cfg);
void ringlog_set_clock(ringlog_clock_fn clock);
void ringlog_set_level(int level);
int  ringlog_level(void);
void ringlog_set_irq_hooks(ringlog_irq_save_fn save, ringlog_irq_restore_fn restore);

/* 生产者接口：任意线程 / 中断上下文可调用 */
void ringlog_write(int level, const char *fmt, ...);
void ringlog_write_raw(int level, const char *text, size_t len);

/* 消费者接口：只允许一个线程调用；默认按 FATAL→TRACE 优先级取 */
size_t ringlog_flush(size_t max_records);
size_t ringlog_flush_level(int level, size_t max_records);

size_t   ringlog_pending(void);
size_t   ringlog_pending_level(int level);
uint32_t ringlog_dropped(void);
uint32_t ringlog_dropped_level(int level);
uint32_t ringlog_failed(void);
uint32_t ringlog_failed_level(int level);
void     ringlog_reset_dropped(void);

/* 内置出口：返回 0 成功，-1 失败 */
int  ringlog_file_writer(int level, uint64_t timestamp_ms,
                         const char *text, size_t len, void *user);
void ringlog_set_file(void *fp);

/* ---- 带滚动（rotation）的文件出口 ----
 * 单文件超过 max_bytes 时滚动：path -> path.1 -> path.2 ...，
 * 超过 max_files 的最旧文件被删除。max_bytes==0 表示不限制。
 * 只允许消费者线程调用（与 ringlog_flush 同一线程）。
 */
typedef struct ringlog_file_s ringlog_file_t;

ringlog_file_t *ringlog_file_open(const char *path, uint64_t max_bytes,
                                  uint32_t max_files);
void ringlog_file_close(ringlog_file_t *f);

/* 作为 writer 使用：user 传 ringlog_file_t* */
int ringlog_file_rotating_writer(int level, uint64_t timestamp_ms,
                                 const char *text, size_t len, void *user);

/* ---- 便捷宏 ---- */
#if RINGLOG_MIN_LEVEL <= RINGLOG_LVL_TRACE
#define RINGLOG_TRACE(...) ringlog_write(RINGLOG_LVL_TRACE, __VA_ARGS__)
#else
#define RINGLOG_TRACE(...) ((void)0)
#endif

#if RINGLOG_MIN_LEVEL <= RINGLOG_LVL_DEBUG
#define RINGLOG_DEBUG(...) ringlog_write(RINGLOG_LVL_DEBUG, __VA_ARGS__)
#else
#define RINGLOG_DEBUG(...) ((void)0)
#endif

#if RINGLOG_MIN_LEVEL <= RINGLOG_LVL_INFO
#define RINGLOG_INFO(...)  ringlog_write(RINGLOG_LVL_INFO, __VA_ARGS__)
#else
#define RINGLOG_INFO(...) ((void)0)
#endif

#if RINGLOG_MIN_LEVEL <= RINGLOG_LVL_WARN
#define RINGLOG_WARN(...)  ringlog_write(RINGLOG_LVL_WARN, __VA_ARGS__)
#else
#define RINGLOG_WARN(...) ((void)0)
#endif

#if RINGLOG_MIN_LEVEL <= RINGLOG_LVL_ERROR
#define RINGLOG_ERROR(...) ringlog_write(RINGLOG_LVL_ERROR, __VA_ARGS__)
#else
#define RINGLOG_ERROR(...) ((void)0)
#endif

#if RINGLOG_MIN_LEVEL <= RINGLOG_LVL_FATAL
#define RINGLOG_FATAL(...) ringlog_write(RINGLOG_LVL_FATAL, __VA_ARGS__)
#else
#define RINGLOG_FATAL(...) ((void)0)
#endif

#ifdef __cplusplus
}
#endif

#endif /* RINGLOG_H */
