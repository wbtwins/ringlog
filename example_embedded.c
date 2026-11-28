/*
 * example_embedded.c - MCU / RTOS 骨架示例
 *
 * 演示：
 *   1. 注册关中断钩子（单核必须，否则会死锁）
 *   2. 自定义 writer：写到串口（这里用 stdout 桩）
 *   3. 中断上下文只调 ringlog_write_raw()
 *   4. 主循环 / 低优先级任务批量 flush
 *
 * 编译（PC 上验证语法）：
 *   gcc -std=c99 -O2 -Wall -Wextra -o example_embedded example_embedded.c ringlog.c
 */
#include "ringlog.h"

#include <stdio.h>

/* ---- 平台桩：真实项目换成 Cortex-M 的实现 ----
 *
 * static uint32_t irq_save(void) {
 *     uint32_t primask = __get_PRIMASK();
 *     __disable_irq();
 *     return primask;
 * }
 * static void irq_restore(uint32_t primask) { __set_PRIMASK(primask); }
 */
static uint32_t plat_irq_save(void)
{
    return 0u;              /* 桩：记录中断状态 */
}

static void plat_irq_restore(uint32_t state)
{
    (void)state;            /* 桩：恢复中断状态 */
}

/* ---- 自定义 writer：写串口 ----
 * 真实项目：HAL_UART_Transmit(&huart1, (uint8_t *)text, len, 100);
 * 返回 0 成功，非 0 会被计入 ringlog_failed()
 */
static int uart_writer(int level, uint64_t ts, const char *text, size_t len, void *user)
{
    static const char *name[] = { "TRACE", "DEBUG", "INFO ", "WARN ", "ERROR", "FATAL" };
    int n;

    (void)ts;
    (void)user;

    n = printf("%s %.*s\n", name[level & 7], (int)len, text);
    return n < 0 ? -1 : 0;
}

/* ---- 中断上下文：只入队，不做 I/O ---- */
void uart_rx_isr(void)
{
    /* 真实项目里这里由硬件中断触发；禁止用 vsnprintf 拼浮点 */
    ringlog_write_raw(RINGLOG_LVL_ERROR, "ISR: uart rx overrun", 21);
}

int main(void)
{
    int i;

    ringlog_init(uart_writer, NULL);
    ringlog_set_irq_hooks(plat_irq_save, plat_irq_restore);   /* 关键：单核必须 */
    ringlog_set_level(RINGLOG_LVL_INFO);

    /* 模拟几次中断 */
    for (i = 0; i < 3; i++) {
        uart_rx_isr();
    }

    /* 主循环 / 低优先级任务 */
    for (i = 0; i < 3; i++) {
        RINGLOG_INFO("main loop tick %d", i);
        RINGLOG_WARN("battery low: %d%%", 12 - i);

        /* 每轮最多 16 条，避免长时间占用 CPU */
        ringlog_flush(16);

        /* 真实项目：osDelay(10); */
    }

    ringlog_flush(0);

    printf("pending=%zu dropped=%u failed=%u\n",
           ringlog_pending(), (unsigned)ringlog_dropped(), (unsigned)ringlog_failed());
    return 0;
}
