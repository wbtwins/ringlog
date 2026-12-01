# ringlog

Per-level ring-buffer logger for C99. Lock-free consumer, sharded producers,
bounded memory, no `malloc`, no dependencies. About 450 lines.

[更新日志 CHANGELOG](CHANGELOG.md) · 当前版本 **v1.2.0**（JSON 配置 + 热重载 + 静态库）

**Features**

- Six levels, each with its own ring — a DEBUG flood cannot evict ERROR/FATAL
- Optional sharding (`-DRINGLOG_SHARDS=4`): 4 threads writing the same level go
  from 10 to 79 M calls/s on a 4-core ARMv8
- IRQ hooks (`ringlog_set_irq_hooks`) — safe on single-core MCUs
- Writer returns `int`; write failures are counted (`ringlog_failed()`)
- 64-bit timestamps — no 49.7-day wrap
- Cache-line separated head/tail, TTAS spinlock
- Drops with a counter instead of blocking the caller

**Quick start**

```c
#include "ringlog.h"

int main(void) {
    FILE *fp = fopen("app.log", "a");
    ringlog_init(ringlog_file_writer, fp);
    ringlog_set_level(RINGLOG_LVL_INFO);

    RINGLOG_INFO("server started on port %d", 8080);
    RINGLOG_ERROR("connect failed: %s", strerror(errno));

    ringlog_flush(0);          /* drain, priority order FATAL -> TRACE */
    fclose(fp);
    return 0;
}
```

**Build and test**

```sh
make check                # build + run the six test groups
make bench SHARDS=4       # throughput benchmark
make example              # Linux demo: background consumer thread
make example_embedded     # MCU skeleton: IRQ hooks + UART writer
```

Requires a C99 compiler with `__atomic` builtins (GCC 4.7+ / Clang 3.1+).

---

# 中文文档

每个日志级别一个独立环形缓冲。低级日志刷屏时，ERROR/FATAL 仍然能进自己的缓冲。
纯 C99，无 malloc，无外部依赖。

v4 的三处性能优化（针对压力测试暴露的瓶颈）：
1. **缓存行分离**：`head/spin` 与 `tail/stats` 放在不同 64B 行，消除 false sharing
2. **TTAS 自旋锁**：先本地空转读再 CAS，高竞争下少很多总线流量
3. **可选分片** `RINGLOG_SHARDS`：同一级别再分 N 片，生产者按线程 ID 选片；
   ERROR/FATAL 不分片，保持完整容量

v3 引入的：关中断钩子、writer 返回 int + 失败计数、64 位时间戳。

## 文件

| 文件 | 说明 |
|---|---|
| `ringlog.h` | 公共接口与容量配置 |
| `ringlog.c` | 实现（约 260 行） |
| `test.c` | 隔离性 / 优先级 / 批量上限 / 写失败 / 关中断 / 并发 六组测试（SHARDS=1/2/4/8 均通过） |
| `example.c` | Linux 完整示例：后台线程消费 + 六级别混写 + 统计 |
| `example_embedded.c` | MCU/RTOS 骨架：关中断钩子 + 串口 writer + 中断只入队 |

## 为什么分级

单环的问题：DEBUG 刷屏时缓冲被占满，真正重要的 ERROR 也被丢掉。

分级后：

```
TRACE ─► [16 槽]
DEBUG ─► [64 槽]
INFO  ─► [64 槽]
WARN  ─► [64 槽]
ERROR ─► [32 槽]
FATAL ─► [16 槽]
         合计 256 槽，每环独立 head/tail/锁/dropped 计数
```

消费者按 `FATAL → ERROR → WARN → INFO → DEBUG → TRACE` 顺序取，关键日志永远先出去。

## 快速上手

```c
#include "ringlog.h"

int main(void) {
    FILE *fp = fopen("app.log", "a");
    ringlog_init(ringlog_file_writer, fp);
    ringlog_set_clock(my_now_ms);          /* 可选，返回 uint64_t 毫秒 */
    ringlog_set_level(RINGLOG_LVL_INFO);   /* 运行期过滤 */

    RINGLOG_INFO("server started on port %d", 8080);
    RINGLOG_ERROR("connect failed: %s", strerror(errno));

    ringlog_flush(0);                      /* 按优先级全部取走 */
    return 0;
}
```

后台线程里：

```c
void log_task(void *arg) {
    for (;;) {
        ringlog_flush(32);   /* 每轮最多 32 条，避免饿死其他任务 */
        osDelay(10);
    }
}
```

`ringlog_write()` 只做一次 `vsnprintf` + 一次定长 `memcpy`，然后返回，不做任何 I/O。

## 容量配置

```c
#define RINGLOG_CAP_TRACE 16    /* 必须是 2 的幂 */
#define RINGLOG_CAP_DEBUG 64
#define RINGLOG_CAP_INFO  64
#define RINGLOG_CAP_WARN  64
#define RINGLOG_CAP_ERROR 32
#define RINGLOG_CAP_FATAL 16

#define RINGLOG_SHARDS 1        /* 每级分片数：1=不分片，4/8 降低同级别锁竞争 */
#define RINGLOG_SLOT_SIZE 192   /* 单条正文最大字节 */
#define RINGLOG_MIN_LEVEL 0     /* 编译期裁掉更低的级别 */
```

内存 = `槽总数 × (SLOT_SIZE + 16)`（64 位时间戳让每槽多 4 字节，并对齐到 8）。

- 默认 256 槽 × 208 B = 52 KB
- 小内存 MCU：`TRACE 8 / DEBUG 16 / INFO 32 / WARN 16 / ERROR 8 / FATAL 4` + `SLOT_SIZE 128` ≈ 12 KB
- Linux 侧：每级翻 4 倍 ≈ 208 KB

**关键级别建议**：ERROR/FATAL 的容量按“最坏情况下没人消费时也要能存住”来定，不用跟 DEBUG 抢空间。

## 运行时配置

上面的宏是**编译期上限与默认值**。程序启动时想按实际核数、内存预算调整，用 `ringlog_init_ex()`：

```c
ringlog_config_t cfg;

ringlog_config_default(&cfg);   /* 先填默认值 */
cfg.shards    = 4;              /* 4 分片，适配 4 个写入线程 */
cfg.cap[RINGLOG_LVL_INFO]  = 128;
cfg.cap[RINGLOG_LVL_DEBUG] = 32;
cfg.slot_size = 160;            /* 每槽正文上限，<= RINGLOG_SLOT_SIZE */
cfg.min_level = RINGLOG_LVL_INFO;

if (ringlog_init_ex(&cfg, ringlog_file_rotating_writer, file) != 0) {
    /* 参数非法，状态未被修改，可以退回默认配置 */
    ringlog_init(ringlog_file_writer, stderr);
}
```

字段填 0 表示沿用编译期默认值。`ringlog_init_ex()` 在提交任何状态前先做完整校验，
下面这些情况一律返回 `-1`，且**不会留下半初始化的环**：

| 约束 | 原因 |
|---|---|
| `shards` 必须是 2 的幂，1..`RINGLOG_SHARDS_MAX`（默认 8） | 选片用 `id & (shards-1)` |
| 每级 `cap` 必须是 2 的幂 | 槽定位用 `pos & mask` |
| `cap / shards >= 2` | 每片至少两格，否则分片后放不下一条 |
| 各级 `cap` 之和 <= 编译期 `RINGLOG_TOTAL_SLOTS` | 槽池是静态数组，运行时只能少用不能超 |
| `slot_size` 在 1..`RINGLOG_SLOT_SIZE` 之间 | 槽结构体是定长数组 |

`ringlog_init()` 等价于「用默认配置调 `ringlog_init_ex()`」，老代码不用改。

内存占用随 `cap` 之和变化：`总槽数 × (slot_size + 16)`。运行时调小 `cap` 只会让实际使用的槽变少，
静态池本身仍按编译期上限占内存——想真正省 RAM，还是得改宏重新编译。

## 作为库使用

```bash
make                # 生成 libringlog.a（ringlog.o + ringlog_config.o）
sudo make install   # 头文件 → /usr/local/include，库 → /usr/local/lib，配置模板 → /usr/local/etc
```

别的项目只需要三样东西：**两个头文件 + 一个静态库 + 一个 JSON 配置**。

```c
#include <ringlog.h>
#include <ringlog_config.h>

ringlog_config_t cfg;
ringlog_file_config_t fc;
char err[256];

if (ringlog_config_load_json_ex(&cfg, &fc, "/etc/ringlog.json", err, sizeof err) != 0) {
    fprintf(stderr, "配置错误: %s\n", err);   /* 带行号 */
    return 1;
}

ringlog_file_t *file = ringlog_file_open(fc.path, fc.max_bytes, fc.max_files);
ringlog_init_ex(&cfg, ringlog_file_rotating_writer, file);
```

```bash
cc main.c -lringlog
```

`demo/` 目录是一个完整的外部项目示例（`cd demo && make run` 可直接跑）。

不想用配置文件时，只链接 `ringlog.c` 也行——`ringlog_config.c` 是可选层，
不参与链接就不会把 JSON 解析器和 stdio 依赖带进来（MCU 场景）。

## JSON 配置文件

```json
{
  "shards": 4,
  "slot_size": 160,
  "min_level": "info",

  "capacity": {
    "trace": 8, "debug": 16, "info": 128,
    "warn": 64, "error": 32, "fatal": 8
  },

  "file": {
    "path": "/var/log/app.log",
    "max_bytes": 10485760,
    "max_files": 5
  }
}
```

| 键 | 类型 | 缺省 | 说明 |
|---|---|---|---|
| `shards` | 整数 | 1 | 分片数，必须 2 的幂，≤ `RINGLOG_SHARDS_MAX` |
| `slot_size` | 整数 | 192 | 槽内正文上限，≤ `RINGLOG_SLOT_SIZE` |
| `min_level` | 字符串/整数 | 0 | `trace`/`debug`/`info`/`warn`/`error`/`fatal` |
| `capacity.*` | 整数 | 编译期值 | 各级槽数，必须 2 的幂且 ≥2 |
| `file.path` | 字符串 | — | 日志文件路径 |
| `file.max_bytes` | 整数 | 0 | 单文件上限，0 = 不限制 |
| `file.max_files` | 整数 | 0 | 保留的历史文件数 |

规则：

- **缺省的键沿用编译期默认值**，配置文件只写想改的项
- **未知的键被忽略**，方便向前兼容（老版本读新配置不会报错）
- **语法错误带行号**：`第 7 行: 对象成员之间需要 ',' 或 '}'`
- **解析失败不改动传入结构**：先解析到临时结构，全部校验通过才提交

## 配置热重载

```c
/* 方式一：自己判断时机（如收到 SIGHUP） */
if (ringlog_reload("/etc/ringlog.json", err, sizeof err) != 0) {
    RINGLOG_ERROR("重载失败，继续用旧配置: %s", err);
}

/* 方式二：按 mtime 自动判断，文件没改就不做事 */
int rc = ringlog_reload_if_changed("/etc/ringlog.json", err, sizeof err);
/* rc: 1=已重载  0=没变化  -1=失败 */
```

**语义说明（重要）**：

- 重载会**重新初始化所有环**，队列里未消费的日志**被丢弃**
- 重载失败（JSON 错、参数非法）时**运行中的配置保持不变**，不会半途改坏
- 保留当前的 `writer` / `user`，不用重新注册出口

所以热重载适合在「业务低峰 + 队列接近空」时触发。如果要求零丢失，
应该用 `ringlog_flush(0)` 先排空，再重载。

## API

```c
void ringlog_init(ringlog_writer_fn writer, void *user);
void ringlog_set_clock(ringlog_clock_fn clock);      /* uint64_t 毫秒 */
void ringlog_set_level(int level);
void ringlog_set_irq_hooks(ringlog_irq_save_fn save, ringlog_irq_restore_fn restore);

void ringlog_write(int level, const char *fmt, ...);        /* 生产者 */
void ringlog_write_raw(int level, const char *text, size_t len);

size_t ringlog_flush(size_t max_records);                   /* 按优先级，0=全部 */
size_t ringlog_flush_level(int level, size_t max_records);  /* 只取一级 */

size_t   ringlog_pending(void);
size_t   ringlog_pending_level(int level);
uint32_t ringlog_dropped(void);
uint32_t ringlog_dropped_level(int level);
uint32_t ringlog_failed(void);
uint32_t ringlog_failed_level(int level);
void     ringlog_reset_dropped(void);                       /* 同时清零 failed */

/* 内置出口：返回 0 成功，-1 失败 */
int  ringlog_file_writer(int level, uint64_t ts, const char *text, size_t len, void *user);
void ringlog_set_file(void *fp);

/* 运行时配置 */
void ringlog_config_default(ringlog_config_t *cfg);
int  ringlog_init_ex(const ringlog_config_t *cfg, ringlog_writer_fn writer, void *user);

/* 带滚动的文件出口 */
ringlog_file_t *ringlog_file_open(const char *path, uint64_t max_bytes, uint32_t max_files);
void ringlog_file_close(ringlog_file_t *f);
int  ringlog_file_rotating_writer(int level, uint64_t ts, const char *text, size_t len, void *user);
```

writer 签名：`int (*)(int level, uint64_t ts, const char *text, size_t len, void *user)`，
返回非 0 表示写失败，该条计入 `ringlog_failed()`，**tail 仍然推进**，不会卡住队列。

宏：`RINGLOG_TRACE / DEBUG / INFO / WARN / ERROR / FATAL`。

## 日志滚动

`ringlog_file_writer` 只往一个文件里写，长期运行会把磁盘吃满。要按大小滚动，用 `ringlog_file_*`：

```c
/* 单文件超过 10 MB 就滚动，最多保留 5 个历史文件 */
ringlog_file_t *log = ringlog_file_open("/var/log/app.log", 10 * 1024 * 1024, 5);
if (log == NULL) {
    /* 打不开就退回 stderr，别让日志系统本身成为故障点 */
    ringlog_init(ringlog_file_writer, stderr);
} else {
    ringlog_config_t cfg;
    ringlog_config_default(&cfg);
    cfg.shards = 4;
    ringlog_init_ex(&cfg, ringlog_file_rotating_writer, log);
}

/* 退出前 */
ringlog_file_close(log);
```

滚动行为：

```
写满 → app.log 改名 app.log.1
       app.log.1 → app.log.2
       ...
       app.log.5 被删除
       新建空的 app.log
```

- `max_bytes = 0`：不限制大小（只按进程生命周期写一个文件）
- `max_files = 0`：不保留历史，直接删掉旧文件重开
- 每次写入后 `fflush()`，断电最多丢内核缓冲里还没落盘的那点
- 滚动只在消费者线程发生（`ringlog_flush` 的调用者），所以不需要额外加锁

**为什么不在 writer 里做时间滚动**：按天滚动需要一个定时器或每次写入都查时钟，
而大小滚动只需要一个字节计数，成本可以忽略。需要按天归档的话，用 cron 把当天文件
`mv` 走再 `kill -HUP` 重启进程，或者在应用层自己判断日期。

## 嵌入式接入（单核必须做）

默认每个环一把自旋锁，只适合多核/线程环境。**单核 MCU 上主循环持锁时被中断、中断里又打日志会死锁**，
必须注册关中断钩子：

```c
/* Cortex-M / FreeRTOS 示例 */
static uint32_t irq_save(void) {
    uint32_t primask = __get_PRIMASK();
    __disable_irq();
    return primask;
}

static void irq_restore(uint32_t primask) {
    __set_PRIMASK(primask);
}

int main(void) {
    ringlog_init(ringlog_file_writer, NULL);
    ringlog_set_irq_hooks(irq_save, irq_restore);   /* 关键 */
    ...
}
```

注册后生产者路径走 `irq_save/irq_restore`，不再用自旋锁。然后起一个低优先级任务消费：

```c
void log_task(void *arg) {
    for (;;) {
        ringlog_flush(32);   /* 限量，避免饿死其他任务 */
        osDelay(10);
    }
}
```

中断里只建议用 `ringlog_write_raw()`：`vsnprintf` 在部分嵌入式 libc 里不可重入，浮点格式化还会拉进大量代码。

如果关中断时间不能接受（比如写日志频率很高），可以只在生产者侧用一个“尝试加锁失败就丢弃”的原子标志，
但那样会丢日志，需要权衡。

## 行为

- 某一级缓冲满了，只丢**这一级**的新记录，其他级别不受影响
- `ringlog_dropped_level(lvl)` 可以定位是哪一级在丢
- 消费者只允许一个线程；生产者可以任意多线程/中断
- 记录定长，无碎片，无 malloc

## 示例

```sh
# Linux：后台线程每 5 ms 取一批，写 example.log
gcc -std=c99 -O2 -pthread -Wall -Wextra -o example example.c ringlog.c && ./example
# 输出：dropped=0 failed=0 pending=0
# 文件里能看到 ERROR 先于 WARN 先于 INFO 先于 DEBUG

# 嵌入式骨架（PC 上验证语法）
gcc -std=c99 -O2 -Wall -Wextra -o example_embedded example_embedded.c ringlog.c && ./example_embedded
```

`example.c` 的消费线程：

```c
static void *log_worker(void *arg) {
    FILE *fp = (FILE *)arg;
    while (g_run) {
        if (ringlog_flush(64) != 0) fflush(fp);
        usleep(5000);
    }
    ringlog_flush(0);
    fflush(fp);
    return NULL;
}
```

`example_embedded.c` 的关键两行：

```c
ringlog_set_irq_hooks(plat_irq_save, plat_irq_restore);   /* 单核必须 */
ringlog_write_raw(RINGLOG_LVL_ERROR, "ISR: uart rx overrun", 21);  /* 中断里只入队 */
```

## 压力测试

```sh
gcc -std=c99 -O2 -pthread -Wall -Wextra -o bench bench.c ringlog.c && ./bench
```

本机（4 核 ARMv8，-O2）结果：

v4 实测（同一台 4 核 ARMv8，`-O2`，每项取三次运行的中位值）：

| 场景 | SHARDS=1 | SHARDS=4 | SHARDS=8 |
|---|---|---|---|
| A 单线程 push | 43.4 M/s | 43.6 | 38.5 |
| B 4 线程同级别 | 10.1 M/s | **79.1** | **76.8** |
| B2 4 线程不同级别 | 55.0 M/s | 77.1 | 77.9 |
| C 格式化写入 | 5.8 M/s | 5.9 | 6.3 |
| D 1P1C 产/消 | 11.3 / 7.5 | 11.5 / 6.9 | 14.2 / 6.7 |
| D 4P1C 产/消 | 6.9 / 1.8 | **47.5 / 3.1** | **52.8 / 2.4** |
| F 混合负载 10s 产/消 | 8.5 / 1.0 | 30.4 / 3.2 | 32.6 / 1.9 |
| G 分片分布（4 线程） | 63（1 片） | 60（4 片各 15） | 28（4 片各 7） |

结论：

1. **分片是决定性优化**：4 线程写同一级别从 10 → 79 M/s（7.9 倍），端到端 4P1C 从 6.9 → 52.8 M/s。
2. **消费端永远是瓶颈**：所有配置下 consumed 都在 2–7.5 M/s，因为单消费者 + `vsnprintf`。
3. **分片均匀性可验证**：4 线程写 100 条 INFO，SHARDS=4 时 pending=60（4 片各满 15），说明每线程落到了不同片。
4. **FATAL 在极端负载下仍会丢**：混合负载里 FATAL 占 2%、生产 30 M/s（约 60 万条/秒），16 槽的环 2 秒就满。
   真实系统的 FATAL 远低于此；要硬保证就把 `RINGLOG_CAP_FATAL` 调大。
5. 丢弃严格守恒：`consumed + dropped + pending == produced`，所有配置、所有场景都成立。

建议：多线程且都用 INFO/DEBUG 宏的项目开 `-DRINGLOG_SHARDS=4`；单线程或 MCU 保持 1。

内存检查：

```sh
gcc -std=c99 -O1 -g -pthread -fsanitize=address,undefined -o test_asan test.c ringlog.c
./test_asan
```

ASan + UBSan 全绿，无越界、无泄漏、无未定义行为。

## 测试

```sh
gcc -std=c99 -O2 -pthread -Wall -Wextra -o test test.c ringlog.c && ./test
```

四组断言：

1. **isolation**：DEBUG 灌 500 条（环 64 槽）→ DEBUG 丢 437，ERROR 5 条零丢失
2. **priority**：混合写入后 flush，输出顺序必须是 `FATAL FATAL ERROR ERROR WARN INFO DEBUG TRACE`
3. **limit**：`flush(3)` 只取 3 条，且是 FATAL×2 + ERROR×1，剩余各环计数正确
4. **failed**：writer 隔条返回 -1 → `ringlog_failed() == 2`，队列仍被清空
5. **irq**：注册假钩子 → save/restore 次数相等且被调用
6. **concurrent**：4 线程 × 5000 条，`consumed + dropped == total`，序号单调，无损坏
