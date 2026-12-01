/*
 * example_rotation.c - 运行时配置 + 日志滚动示例
 *
 * 演示：
 *   1. 用 ringlog_config_t 在启动时决定分片数与各级槽数（不用改宏重编）
 *   2. 用 ringlog_file_open() 让日志按大小滚动，保留有限个历史文件
 *
 * 编译： make example_rotation
 * 运行： ./example_rotation
 */

#define _POSIX_C_SOURCE 200809L
#include "ringlog.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

int main(void)
{
    const char *path = "example_rotation.log";
    ringlog_file_t *file;
    ringlog_config_t cfg;
    int i;

    /* 1) 打开滚动文件：单文件 8 KB 上限，保留 3 个历史文件
     *    （真实项目里用 10 MB / 5 个这种量级） */
    file = ringlog_file_open(path, 8 * 1024, 3);
    if (file == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return 1;
    }

    /* 2) 运行时配置：4 分片、把 INFO 放大、DEBUG 缩小 */
    ringlog_config_default(&cfg);
    cfg.shards               = 4;
    /* 总和不能超过编译期 RINGLOG_TOTAL_SLOTS（默认 256） */
    cfg.cap[RINGLOG_LVL_TRACE] = 8;
    cfg.cap[RINGLOG_LVL_DEBUG] = 16;    /* 缩小：调试日志最吵 */
    cfg.cap[RINGLOG_LVL_INFO]  = 128;   /* 放大：业务日志要留得住 */
    cfg.cap[RINGLOG_LVL_WARN]  = 64;
    cfg.cap[RINGLOG_LVL_ERROR] = 32;
    cfg.cap[RINGLOG_LVL_FATAL] = 8;
    /* 8+16+128+64+32+8 = 256，正好等于默认静态池 */
    cfg.min_level            = RINGLOG_LVL_DEBUG;

    if (ringlog_init_ex(&cfg, ringlog_file_rotating_writer, file) != 0) {
        fprintf(stderr, "invalid config, falling back to defaults\n");
        ringlog_config_default(&cfg);
        (void)ringlog_init_ex(&cfg, ringlog_file_rotating_writer, file);
    }

    ringlog_set_clock(now_ms);
    ringlog_set_level(RINGLOG_LVL_DEBUG);

    /* 3) 写够量，触发滚动 */
    for (i = 0; i < 600; i++) {
        RINGLOG_DEBUG("debug line %03d: buffer statistics and queue depth", i);
        if (i % 3 == 0) {
            RINGLOG_INFO("info line %03d: request handled in %d ms", i, 5 + i % 20);
        }
        if (i % 47 == 0) {
            RINGLOG_WARN("warn line %03d: consumer is falling behind", i);
        }
        (void)ringlog_flush(0);   /* 单线程示例：写完立刻消费 */
    }

    printf("wrote %d lines\n", 600);
    printf("dropped=%u failed=%u pending=%zu\n",
           ringlog_dropped(), ringlog_failed(), ringlog_pending());

    ringlog_file_close(file);
    printf("\nfiles created (check with: ls -l %s*):\n", path);
    printf("  %s       current\n", path);
    printf("  %s.1..3   rotated history\n", path);
    return 0;
}
