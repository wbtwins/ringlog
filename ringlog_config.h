/*
 * ringlog_config.h - JSON 配置文件加载 + 热重载
 *
 * 与 ringlog.h 分开，是因为这一层需要文件系统与 stdio；
 * 不链接 ringlog_config.c 时核心库完全不受影响（MCU 场景）。
 *
 * 配置文件格式（ringlog.json）：
 *
 *   {
 *     "shards": 4,
 *     "slot_size": 160,
 *     "min_level": "info",
 *     "capacity": { "trace": 8, "debug": 16, "info": 128,
 *                   "warn": 64, "error": 32, "fatal": 8 },
 *     "file": { "path": "/var/log/app.log",
 *               "max_bytes": 10485760,
 *               "max_files": 5 }
 *   }
 *
 * 缺省的键沿用编译期默认值；未知的键被忽略（便于向前兼容）。
 * 任何语法错误都会带行号返回，且不修改传入的配置结构体。
 */
#ifndef RINGLOG_CONFIG_H
#define RINGLOG_CONFIG_H

#include "ringlog.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* file 段（可选）。present=0 表示配置里没有 file 对象 */
typedef struct {
    char     path[512];
    uint64_t max_bytes;
    uint32_t max_files;
    int      present;
} ringlog_file_config_t;

/* 只加载 ringlog 结构参数。成功 0；失败 -1，errbuf 里带 "第 N 行: 原因" */
int ringlog_config_load_json(ringlog_config_t *cfg, const char *path,
                             char *errbuf, size_t errlen);

/* 同时加载 file 段。filecfg 可为 NULL */
int ringlog_config_load_json_ex(ringlog_config_t *cfg,
                                ringlog_file_config_t *filecfg,
                                const char *path,
                                char *errbuf, size_t errlen);

/* 热重载：读文件 → ringlog_reinit()。保留当前 writer/user，
 * 但会清空所有环里未消费的日志（这是重建环的必然代价）。
 * 成功 0；失败 -1（配置非法或文件读不到），此时运行中的配置不变。 */
int ringlog_reload(const char *path, char *errbuf, size_t errlen);

/* 只在文件 mtime 变化时重载。
 * 返回 1=已重载，0=文件没变，-1=失败 */
int ringlog_reload_if_changed(const char *path, char *errbuf, size_t errlen);

#ifdef __cplusplus
}
#endif

#endif /* RINGLOG_CONFIG_H */
