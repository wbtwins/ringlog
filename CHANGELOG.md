# Changelog

本文件记录 ringlog 的所有重要变更。
格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，
版本号遵循 [语义化版本](https://semver.org/lang/zh-CN/)。

## [1.1.0] - 2026-12-01

运行时配置与日志滚动。老代码无需修改即可升级。

### 新增

- **`ringlog_init_ex()` 运行时配置** —— 启动时按实际核数与内存预算决定
  各级槽数、分片数、槽内文本长度和最低级别，不必改宏重新编译。
  字段填 0 表示沿用编译期默认值。
- **`ringlog_config_default()`** —— 用编译期宏填充配置结构体，作为改造起点。
- **`RINGLOG_SHARDS_MAX` 宏** —— 编译期分片上限（默认 8）。环数组按上限
  静态分配，运行时按实际分片数切分槽池，因此分片数可以在启动时决定。
- **`ringlog_file_open()` / `ringlog_file_close()`** —— 带滚动的文件出口。
  单文件超过 `max_bytes` 时滚动为 `path.1`、`path.2`…，超过 `max_files`
  的最旧文件被删除；每次写入后 `fflush()`，减少崩溃时的日志丢失。
- **`ringlog_file_rotating_writer()`** —— 配合上面两个函数使用的 writer。
- **`example_rotation.c`** —— 4 分片 + 8 KB 滚动的完整示例。
- README 新增「运行时配置」「日志滚动」两节，含参数约束表与滚动行为说明。

### 变更

- `ringlog_init()` 退化为「用默认配置调用 `ringlog_init_ex()`」，
  **API 与行为保持不变**，已有调用点不需要改动。
- 内部环数组由 `RINGLOG_LVL_COUNT × RINGLOG_SHARDS` 改为
  `RINGLOG_LVL_COUNT × RINGLOG_SHARDS_MAX`，为运行时改变分片数留出空间。
  单分片配置下内存占用不变。
- 分片选择、槽定位、文本截断全部改为读运行时变量，去掉编译期分支。

### 修复

- 配置非法时不再出现半初始化状态：所有校验在提交任何状态之前完成，
  失败返回 -1 且环、分片数、槽长保持原值。

### 测试

- 新增 `test_config()`：默认值检查、截断写入、5 种非法参数
  （`shards` 非 2 的幂、`shards` 超上限、`cap` 非 2 的幂、`slot_size`
  超限、槽池溢出）必须全部被拒。
- 新增 `test_rotation()`：4096 B / 保留 2 份的条件下写 400 行，
  校验滚动文件存在、单文件不超限、不保留多余历史文件。
- 原有隔离性、优先级、限流、失败计数、中断钩子、并发测试全部通过。

### 升级提示

- 只需替换 `ringlog.c` / `ringlog.h`，重新编译即可。
- 想在启动时调参，把 `ringlog_init(w, u)` 换成 `ringlog_init_ex(&cfg, w, u)`；
  其余代码不动。
- 各级 `cap` 必须是 2 的幂，且各级之和不能超过编译期总槽数
  （默认 256）。运行时只能少用槽，不能多用——想真正省 RAM 仍需改宏重编。

## [1.0.0] - 2026-11-28

首个版本。

### 新增

- 6 个日志级别（TRACE / DEBUG / INFO / WARN / ERROR / FATAL）各自独立成环，
  互不挤占；任一级别写满只丢自己，不影响其他级别。
- 定长槽（默认 192 B 正文）预分配在静态池，生产者只做一次 `memcpy`，
  无 `malloc`、无 I/O、无阻塞。
- 消费者按 `FATAL → ERROR → WARN → INFO → DEBUG → TRACE` 优先级收割。
- 可选分片（`RINGLOG_SHARDS`），线程按递增 ID 选片，降低多线程同级别锁竞争。
- 缓存行分离：`head/spin` 与 `tail/dropped/failed` 分属不同 64 B 缓存行，
  避免伪共享。
- TTAS 自旋锁 + 可注册的关中断钩子（单核 MCU 必选）。
- 满即丢策略与分级统计：`dropped` / `failed` / `pending` 均可按级别查询。
- 内置 stderr / 文件 writer，`RINGLOG_MIN_LEVEL` 编译期裁剪。

[1.1.0]: https://github.com/wbtwins/ringlog/compare/v1.0.0...v1.1.0
[1.0.0]: https://github.com/wbtwins/ringlog/releases/tag/v1.0.0
