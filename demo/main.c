/*
 * demo/main.c - 外部项目引用 ringlog 的最小示例
 *
 * 只依赖三样东西：
 *   1. ringlog.h / ringlog_config.h（头文件）
 *   2. libringlog.a（静态库）
 *   3. ringlog.json（配置文件）
 *
 * 编译：make            （会先构建 ../libringlog.a）
 * 运行：./demo [配置路径]  默认 ./ringlog.json
 */

#define _POSIX_C_SOURCE 200809L

#include "ringlog.h"
#include "ringlog_config.h"

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static ringlog_file_t *g_file;
static const char *g_conf = "ringlog.json";

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

/* 收到 SIGHUP 时热重载配置 */
static void on_hup(int sig)
{
    char err[256];
    int rc;

    (void)sig;
    rc = ringlog_reload(g_conf, err, sizeof err);
    if (rc == 0) {
        RINGLOG_INFO("配置已热重载：%s", g_conf);
    } else {
        RINGLOG_ERROR("配置重载失败：%s", err);
    }
}

int main(int argc, char **argv)
{
    ringlog_config_t cfg;
    ringlog_file_config_t fc;
    char err[256] = {0};
    int i;

    if (argc > 1) g_conf = argv[1];

    /* 1) 读配置 */
    if (ringlog_config_load_json_ex(&cfg, &fc, g_conf, err, sizeof err) != 0) {
        fprintf(stderr, "读取 %s 失败：%s\n", g_conf, err);
        return 1;
    }

    /* 2) 按 file 段打开滚动文件 */
    if (fc.present && fc.path[0] != '\0') {
        g_file = ringlog_file_open(fc.path, fc.max_bytes, fc.max_files);
        if (g_file == NULL) {
            fprintf(stderr, "打不开 %s，退回 stderr\n", fc.path);
        }
    }

    /* 3) 初始化 */
    if (g_file != NULL) {
        if (ringlog_init_ex(&cfg, ringlog_file_rotating_writer, g_file) != 0) {
            fprintf(stderr, "配置非法\n");
            ringlog_file_close(g_file);
            return 1;
        }
    } else {
        if (ringlog_init_ex(&cfg, ringlog_file_writer, stderr) != 0) {
            fprintf(stderr, "配置非法\n");
            return 1;
        }
    }
    ringlog_set_clock(now_ms);

    signal(SIGHUP, on_hup);

    /* 4) 干活：这里用日志代替真实业务 */
    for (i = 0; i < 50; i++) {
        RINGLOG_DEBUG("循环第 %d 次，队列积压 %zu 条", i, ringlog_pending());
        if (i % 10 == 0) {
            RINGLOG_INFO("已处理 %d 条任务", i);
        }
        if (i == 37) {
            RINGLOG_WARN("队列接近上限，积压 %zu 条", ringlog_pending());
        }
        (void)ringlog_flush(0);
    }

    printf("完成：shards=%u slot=%u min_level=%d dropped=%u failed=%u\n",
           cfg.shards, cfg.slot_size, cfg.min_level,
           ringlog_dropped(), ringlog_failed());

    if (g_file != NULL) {
        ringlog_file_close(g_file);
        printf("日志写入 %s（超过 %llu 字节滚动，保留 %u 份）\n",
               fc.path, (unsigned long long)fc.max_bytes, fc.max_files);
    }
    return 0;
}
