/*
 * example.c - Linux 完整示例
 *
 * 演示：
 *   1. 初始化 writer / clock / 运行期级别
 *   2. 六个级别分别写入，互不挤占
 *   3. 后台线程按优先级批量消费
 *   4. 查看 dropped / failed / pending 统计
 *
 * 编译：
 *   gcc -std=c99 -O2 -pthread -Wall -Wextra -o example example.c ringlog.c
 * 运行：
 *   ./example && cat example.log
 */
#define _GNU_SOURCE
#include "ringlog.h"

#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static volatile int g_run = 1;

/* 单调时钟，毫秒（64 位，不会回绕） */
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

/* 后台消费者：每 5 ms 取一批，最多 64 条，避免饿死其他线程 */
static void *log_worker(void *arg)
{
    FILE *fp = (FILE *)arg;

    while (g_run) {
        if (ringlog_flush(64) != 0) {
            fflush(fp);          /* 攒够一批再刷盘 */
        }
        usleep(5000);
    }
    ringlog_flush(0);
    fflush(fp);
    return NULL;
}

int main(void)
{
    FILE *fp = fopen("example.log", "a");
    pthread_t th;
    int i;

    if (fp == NULL) {
        perror("fopen example.log");
        return 1;
    }

    /* 1. 初始化 */
    ringlog_init(ringlog_file_writer, fp);
    ringlog_set_clock(now_ms);
    ringlog_set_level(RINGLOG_LVL_DEBUG);   /* TRACE 会被运行期过滤 */

    if (pthread_create(&th, NULL, log_worker, fp) != 0) {
        perror("pthread_create");
        fclose(fp);
        return 1;
    }

    /* 2. 模拟业务：六个级别混写 */
    for (i = 0; i < 100; i++) {
        RINGLOG_TRACE("trace tick %d", i);          /* 被 level 过滤，不占缓冲 */
        RINGLOG_DEBUG("debug tick %d", i);
        RINGLOG_INFO("info tick %d", i);
        if (i % 10 == 0) RINGLOG_WARN("warn every 10, i=%d", i);
        if (i % 25 == 0) RINGLOG_ERROR("error every 25, i=%d", i);
        if (i == 99)     RINGLOG_FATAL("fatal at the end");
        usleep(1000);
    }

    /* 3. 等消费线程把积压清完 */
    sleep(1);
    g_run = 0;
    pthread_join(th, NULL);

    /* 4. 统计 */
    printf("dropped=%u failed=%u pending=%zu\n",
           (unsigned)ringlog_dropped(),
           (unsigned)ringlog_failed(),
           ringlog_pending());

    printf("per level dropped: T=%u D=%u I=%u W=%u E=%u F=%u\n",
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_TRACE),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_DEBUG),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_INFO),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_WARN),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_ERROR),
           (unsigned)ringlog_dropped_level(RINGLOG_LVL_FATAL));

    fclose(fp);
    return 0;
}
