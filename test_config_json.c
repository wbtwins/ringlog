/*
 * test_config_json.c - JSON 配置文件与热重载测试
 *
 * 覆盖：
 *   1. 正常配置加载（结构参数 + file 段）
 *   2. 部分键缺省时回退到编译期默认值
 *   3. 各类语法/语义错误被拒且不改动传入结构
 *   4. 热重载：修改文件后 ringlog_reload_if_changed 检测到并生效
 */

#define _POSIX_C_SOURCE 200809L

#include "ringlog.h"
#include "ringlog_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_written;
static int g_fail;

static int counting_writer(int level, uint64_t ts, const char *text,
                           size_t len, void *user)
{
    (void)level; (void)ts; (void)text; (void)len; (void)user;
    g_written++;
    return 0;
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (f == NULL) { printf("  cannot write %s\n", path); return; }
    fputs(text, f);
    fclose(f);
}

static void check(int cond, const char *what)
{
    printf("  %-46s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) g_fail = 1;
}

static int test_load_ok(void)
{
    ringlog_config_t cfg;
    ringlog_file_config_t fc;
    char err[256] = {0};
    const char *path = "/tmp/rl_test.json";

    printf("[json] 正常配置\n");
    write_file(path,
        "{\n"
        "  \"shards\": 4,\n"
        "  \"slot_size\": 160,\n"
        "  \"min_level\": \"info\",\n"
        "  \"capacity\": { \"trace\": 8, \"debug\": 16, \"info\": 128,\n"
        "                \"warn\": 64, \"error\": 32, \"fatal\": 8 },\n"
        "  \"file\": { \"path\": \"/tmp/rl_out.log\", \"max_bytes\": 4096, \"max_files\": 3 }\n"
        "}\n");

    if (ringlog_config_load_json_ex(&cfg, &fc, path, err, sizeof err) != 0) {
        printf("  load failed: %s\n", err);
        return 1;
    }
    check(cfg.shards == 4, "shards = 4");
    check(cfg.slot_size == 160, "slot_size = 160");
    check(cfg.min_level == RINGLOG_LVL_INFO, "min_level = info");
    check(cfg.cap[RINGLOG_LVL_INFO] == 128, "capacity.info = 128");
    check(cfg.cap[RINGLOG_LVL_TRACE] == 8, "capacity.trace = 8");
    check(fc.present == 1, "file 段存在");
    check(strcmp(fc.path, "/tmp/rl_out.log") == 0, "file.path");
    check(fc.max_bytes == 4096, "file.max_bytes");
    check(fc.max_files == 3, "file.max_files");

    /* 配置合法，能直接初始化 */
    check(ringlog_init_ex(&cfg, counting_writer, NULL) == 0, "init_ex 接受该配置");
    return 0;
}

static int test_partial(void)
{
    ringlog_config_t cfg;
    char err[256] = {0};
    const char *path = "/tmp/rl_partial.json";

    printf("[json] 部分键缺省\n");
    write_file(path, "{ \"shards\": 2 }\n");
    if (ringlog_config_load_json(&cfg, path, err, sizeof err) != 0) {
        printf("  load failed: %s\n", err);
        return 1;
    }
    check(cfg.shards == 2, "shards = 2");
    check(cfg.slot_size == RINGLOG_SLOT_SIZE, "slot_size 回退默认");
    check(cfg.cap[RINGLOG_LVL_DEBUG] == RINGLOG_CAP_DEBUG, "capacity 回退默认");
    check(cfg.min_level == RINGLOG_MIN_LEVEL, "min_level 回退默认");
    return 0;
}

static int test_bad(void)
{
    struct { const char *name; const char *body; } cases[] = {
        { "缺右括号",      "{ \"shards\": 4 " },
        { "值后面多内容",  "{ \"shards\": 4 } x" },
        { "shards 非数字", "{ \"shards\": \"four\" }" },
        { "shards = 0",    "{ \"shards\": 0 }" },
        { "非法 min_level","{ \"min_level\": \"verbose\" }" },
        { "capacity 非对象","{ \"capacity\": 5 }" },
        { "capacity 值过小","{ \"capacity\": { \"info\": 1 } }" },
        { "file.path 为空","{ \"file\": { \"path\": \"\" } }" },
        { "未闭合字符串",  "{ \"shards\": 4, \"x\": \"abc }" },
    };
    ringlog_config_t cfg, before;
    ringlog_file_config_t fc;
    char err[256];
    size_t i;

    printf("[json] 非法配置必须被拒\n");
    ringlog_config_default(&before);

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *path = "/tmp/rl_bad.json";
        int rc;

        write_file(path, cases[i].body);
        ringlog_config_default(&cfg);
        cfg.shards = 7;                 /* 标记位：失败时不能被改动 */
        rc = ringlog_config_load_json_ex(&cfg, &fc, path, err, sizeof err);

        printf("  %-18s -> rc=%d", cases[i].name, rc);
        if (rc == 0) {
            printf("  FAIL（应拒绝）\n");
            g_fail = 1;
        } else {
            printf("  %s\n", err[0] ? err : "(无错误信息)");
        }
        if (cfg.shards != 7) {
            printf("     FAIL: 失败时改动了传入结构\n");
            g_fail = 1;
        }
    }
    return 0;
}

static int test_reload(void)
{
    const char *path = "/tmp/rl_reload.json";
    char err[256] = {0};
    int rc;

    printf("[json] 热重载\n");
    write_file(path, "{ \"shards\": 1, \"min_level\": \"error\" }\n");
    if (ringlog_config_load_json(&(ringlog_config_t){0}, path, err, sizeof err) != 0) {
        /* 仅用于确认文件可解析 */
    }
    rc = ringlog_reload(path, err, sizeof err);
    check(rc == 0, "首次 reload 成功");
    check(ringlog_level() == RINGLOG_LVL_ERROR, "min_level 生效为 error");

    /* 未改动时不应重复重载 */
    rc = ringlog_reload_if_changed(path, err, sizeof err);
    check(rc == 1 || rc == 0, "首次 if_changed 返回 1 或 0");
    rc = ringlog_reload_if_changed(path, err, sizeof err);
    check(rc == 0, "文件未变时返回 0（跳过）");

    /* 改文件后应检测到 */
    {
        FILE *f;
        struct timespec ts = {0, 0};
        /* 确保 mtime 有变化：先睡 1.1 秒（st_mtime 精度为秒） */
        ts.tv_sec = 1;
        nanosleep(&ts, NULL);
        f = fopen(path, "w");
        if (f != NULL) {
            fputs("{ \"shards\": 2, \"min_level\": \"debug\" }\n", f);
            fclose(f);
        }
    }
    rc = ringlog_reload_if_changed(path, err, sizeof err);
    printf("  if_changed after edit -> %d (%s)\n", rc, err);
    check(rc == 1, "检测到文件变化并重载");
    check(ringlog_level() == RINGLOG_LVL_DEBUG, "新 min_level 生效");

    /* 非法配置不能让运行中的配置坏掉 */
    write_file(path, "{ \"shards\": 0 }\n");
    rc = ringlog_reload(path, err, sizeof err);
    check(rc != 0, "非法配置 reload 被拒");
    check(ringlog_level() == RINGLOG_LVL_DEBUG, "拒绝后运行配置保持不变");

    remove(path);
    return 0;
}

int main(void)
{
    ringlog_init(counting_writer, NULL);

    test_load_ok();
    test_partial();
    test_bad();
    test_reload();

    printf("\nRESULT: %s\n", g_fail ? "FAIL" : "ALL OK");
    return g_fail ? 1 : 0;
}
