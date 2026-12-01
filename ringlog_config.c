/*
 * ringlog_config.c - JSON 配置加载与热重载
 *
 * 零依赖：内置一个约 300 行的 JSON 解析器，只支持配置文件需要的子集
 * （对象、数组、字符串、数字、布尔、null），但严格校验语法并给出行号。
 */

#define _POSIX_C_SOURCE 200809L

#include "ringlog_config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* ============================ 极简 JSON ============================ */

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;

typedef struct jval {
    jtype        t;
    double       num;
    int          bval;
    char        *str;    /* J_STR */
    char        *key;    /* 作为对象成员时的键名 */
    struct jval *child;  /* 第一个子节点 */
    struct jval *next;   /* 同级下一个 */
} jval;

typedef struct {
    const char *p;
    int         line;
    char        err[160];
    int         failed;
} jparser;

static void jerr(jparser *ps, const char *msg)
{
    if (!ps->failed) {
        ps->failed = 1;
        snprintf(ps->err, sizeof(ps->err), "第 %d 行: %s", ps->line, msg);
    }
}

static void jws(jparser *ps)
{
    while (*ps->p != '\0') {
        if (*ps->p == '\n') { ps->line++; ps->p++; }
        else if (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\r') { ps->p++; }
        else break;
    }
}

static void jfree(jval *v)
{
    while (v != NULL) {
        jval *next = v->next;
        jfree(v->child);
        free(v->str);
        free(v->key);
        free(v);
        v = next;
    }
}

static jval *jnew(jtype t)
{
    jval *v = (jval *)calloc(1, sizeof(*v));
    if (v != NULL) v->t = t;
    return v;
}

/* 解析字符串字面量，返回新分配的 C 字符串 */
static char *jparse_string(jparser *ps)
{
    size_t cap = 32, n = 0;
    char *out;

    if (*ps->p != '"') { jerr(ps, "期望字符串"); return NULL; }
    ps->p++;

    out = (char *)malloc(cap);
    if (out == NULL) { jerr(ps, "内存不足"); return NULL; }

    while (*ps->p != '\0' && *ps->p != '"') {
        char c = *ps->p++;

        if (c == '\\') {
            char e = *ps->p++;
            switch (e) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u': {
                /* 只保留 ASCII 范围，其余写成 '?' —— 配置文件用不到 CJK */
                unsigned code = 0;
                int k;
                for (k = 0; k < 4; k++) {
                    char h = *ps->p;
                    if (!isxdigit((unsigned char)h)) {
                        free(out);
                        jerr(ps, "\\u 转义需要 4 位十六进制");
                        return NULL;
                    }
                    code = code * 16u + (unsigned)(isdigit((unsigned char)h)
                             ? h - '0' : (tolower((unsigned char)h) - 'a' + 10));
                    ps->p++;
                }
                c = (code > 0 && code < 128) ? (char)code : '?';
                break;
            }
            default:
                free(out);
                jerr(ps, "非法转义字符");
                return NULL;
            }
        } else if ((unsigned char)c < 0x20) {
            free(out);
            jerr(ps, "字符串内出现控制字符");
            return NULL;
        }

        if (n + 2 > cap) {
            char *tmp;
            cap *= 2;
            tmp = (char *)realloc(out, cap);
            if (tmp == NULL) { free(out); jerr(ps, "内存不足"); return NULL; }
            out = tmp;
        }
        out[n++] = c;
    }

    if (*ps->p != '"') { free(out); jerr(ps, "字符串未闭合"); return NULL; }
    ps->p++;
    out[n] = '\0';
    return out;
}

static jval *jparse_value(jparser *ps);

static jval *jparse_object(jparser *ps)
{
    jval *obj = jnew(J_OBJ);
    jval **tail = &obj->child;

    if (obj == NULL) { jerr(ps, "内存不足"); return NULL; }
    ps->p++;                       /* '{' */
    jws(ps);

    if (*ps->p == '}') { ps->p++; return obj; }

    for (;;) {
        jval *member;
        char *key;

        jws(ps);
        key = jparse_string(ps);
        if (key == NULL) { jfree(obj); return NULL; }

        jws(ps);
        if (*ps->p != ':') { free(key); jfree(obj); jerr(ps, "对象成员缺少 ':'"); return NULL; }
        ps->p++;

        member = jparse_value(ps);
        if (member == NULL) { free(key); jfree(obj); return NULL; }
        member->key = key;
        *tail = member;
        tail = &member->next;

        jws(ps);
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == '}') { ps->p++; return obj; }

        jfree(obj);
        jerr(ps, "对象成员之间需要 ',' 或 '}'");
        return NULL;
    }
}

static jval *jparse_array(jparser *ps)
{
    jval *arr = jnew(J_ARR);
    jval **tail = &arr->child;

    if (arr == NULL) { jerr(ps, "内存不足"); return NULL; }
    ps->p++;                       /* '[' */
    jws(ps);

    if (*ps->p == ']') { ps->p++; return arr; }

    for (;;) {
        jval *item = jparse_value(ps);
        if (item == NULL) { jfree(arr); return NULL; }
        *tail = item;
        tail = &item->next;

        jws(ps);
        if (*ps->p == ',') { ps->p++; continue; }
        if (*ps->p == ']') { ps->p++; return arr; }

        jfree(arr);
        jerr(ps, "数组元素之间需要 ',' 或 ']'");
        return NULL;
    }
}

static jval *jparse_value(jparser *ps)
{
    jval *v;

    jws(ps);
    if (ps->failed) return NULL;

    switch (*ps->p) {
    case '{': return jparse_object(ps);
    case '[': return jparse_array(ps);

    case '"': {
        char *s = jparse_string(ps);
        if (s == NULL) return NULL;
        v = jnew(J_STR);
        if (v == NULL) { free(s); jerr(ps, "内存不足"); return NULL; }
        v->str = s;
        return v;
    }

    case 't':
        if (strncmp(ps->p, "true", 4) == 0) {
            ps->p += 4;
            v = jnew(J_BOOL);
            if (v != NULL) v->bval = 1;
            return v;
        }
        jerr(ps, "非法字面量");
        return NULL;

    case 'f':
        if (strncmp(ps->p, "false", 5) == 0) {
            ps->p += 5;
            v = jnew(J_BOOL);
            return v;
        }
        jerr(ps, "非法字面量");
        return NULL;

    case 'n':
        if (strncmp(ps->p, "null", 4) == 0) {
            ps->p += 4;
            return jnew(J_NULL);
        }
        jerr(ps, "非法字面量");
        return NULL;

    default: {
        char *end = NULL;
        double d;

        if (*ps->p != '-' && !isdigit((unsigned char)*ps->p)) {
            jerr(ps, "期望值");
            return NULL;
        }
        d = strtod(ps->p, &end);
        if (end == ps->p) { jerr(ps, "非法数字"); return NULL; }
        ps->p = end;

        v = jnew(J_NUM);
        if (v == NULL) { jerr(ps, "内存不足"); return NULL; }
        v->num = d;
        return v;
    }
    }
}

/* ---------- 取值辅助 ---------- */

static jval *jget(const jval *obj, const char *key)
{
    const jval *c;
    if (obj == NULL || obj->t != J_OBJ) return NULL;
    for (c = obj->child; c != NULL; c = c->next) {
        if (c->key != NULL && strcmp(c->key, key) == 0) return (jval *)c;
    }
    return NULL;
}

static int jto_int(const jval *v, long *out)
{
    if (v == NULL || v->t != J_NUM) return -1;
    if (v->num < -2147483648.0 || v->num > 4294967295.0) return -1;
    *out = (long)v->num;
    return 0;
}

static const char *jto_str(const jval *v)
{
    if (v == NULL || v->t != J_STR) return NULL;
    return v->str;
}

static int level_from_name(const char *s)
{
    static const char *names[RINGLOG_LVL_COUNT] = {
        "trace", "debug", "info", "warn", "error", "fatal"
    };
    int i;
    if (s == NULL) return -1;
    for (i = 0; i < RINGLOG_LVL_COUNT; i++) {
        if (strcasecmp(s, names[i]) == 0) return i;
    }
    return -1;
}

/* ============================ 文件读取 ============================ */

static char *read_whole_file(const char *path, char *errbuf, size_t errlen)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    size_t got;

    if (f == NULL) {
        snprintf(errbuf, errlen, "无法打开 %s", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); snprintf(errbuf, errlen, "seek 失败"); return NULL; }
    n = ftell(f);
    if (n < 0 || n > (64 * 1024)) {
        fclose(f);
        snprintf(errbuf, errlen, "配置文件过大或读取失败（上限 64 KB）");
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)n + 1);
    if (buf == NULL) { fclose(f); snprintf(errbuf, errlen, "内存不足"); return NULL; }
    got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

/* ============================ 配置填充 ============================ */

static int fill_config(jval *root, ringlog_config_t *out_cfg,
                       ringlog_file_config_t *out_filecfg, jparser *ps)
{
    ringlog_config_t cfg;                  /* 解析到临时结构，成功才提交 */
    ringlog_file_config_t filecfg;
    jval *v;
    long n;
    const char *s;
    int i;

    if (root == NULL || root->t != J_OBJ) {
        jerr(ps, "顶层必须是 JSON 对象");
        return -1;
    }

    memset(&filecfg, 0, sizeof(filecfg));
    ringlog_config_default(&cfg);

    if ((v = jget(root, "shards")) != NULL) {
        if (jto_int(v, &n) != 0 || n < 1) { jerr(ps, "shards 必须是正整数"); return -1; }
        cfg.shards = (uint32_t)n;
    }
    if ((v = jget(root, "slot_size")) != NULL) {
        if (jto_int(v, &n) != 0 || n < 1) { jerr(ps, "slot_size 必须是正整数"); return -1; }
        cfg.slot_size = (uint32_t)n;
    }
    if ((v = jget(root, "min_level")) != NULL) {
        if (v->t == J_NUM) {
            if (jto_int(v, &n) != 0 || n < 0 || n >= RINGLOG_LVL_COUNT) {
                jerr(ps, "min_level 数字越界"); return -1;
            }
            cfg.min_level = (int)n;
        } else if (v->t == J_STR) {
            int lv = level_from_name(v->str);
            if (lv < 0) { jerr(ps, "min_level 必须是 trace/debug/info/warn/error/fatal"); return -1; }
            cfg.min_level = lv;
        } else {
            jerr(ps, "min_level 必须是字符串或数字");
            return -1;
        }
    }

    if ((v = jget(root, "capacity")) != NULL) {
        static const char *keys[RINGLOG_LVL_COUNT] = {
            "trace", "debug", "info", "warn", "error", "fatal"
        };
        if (v->t != J_OBJ) { jerr(ps, "capacity 必须是对象"); return -1; }
        for (i = 0; i < RINGLOG_LVL_COUNT; i++) {
            jval *c = jget(v, keys[i]);
            if (c == NULL) continue;
            if (jto_int(c, &n) != 0 || n < 2) {
                jerr(ps, "capacity 各值必须是 >=2 的整数");
                return -1;
            }
            cfg.cap[i] = (uint32_t)n;
        }
    }

    {
        v = jget(root, "file");
        if (v != NULL) {
            jval *fv;
            if (v->t != J_OBJ) { jerr(ps, "file 必须是对象"); return -1; }

            if ((fv = jget(v, "path")) != NULL) {
                s = jto_str(fv);
                if (s == NULL || s[0] == '\0') { jerr(ps, "file.path 必须是非空字符串"); return -1; }
                if (strlen(s) >= sizeof(filecfg.path)) { jerr(ps, "file.path 过长"); return -1; }
                strcpy(filecfg.path, s);
                filecfg.present = 1;
            }
            if ((fv = jget(v, "max_bytes")) != NULL) {
                if (jto_int(fv, &n) != 0 || n < 0) { jerr(ps, "file.max_bytes 必须是非负整数"); return -1; }
                filecfg.max_bytes = (uint64_t)n;
                filecfg.present = 1;
            }
            if ((fv = jget(v, "max_files")) != NULL) {
                if (jto_int(fv, &n) != 0 || n < 0 || n > 1000) {
                    jerr(ps, "file.max_files 必须在 0..1000");
                    return -1;
                }
                filecfg.max_files = (uint32_t)n;
                filecfg.present = 1;
            }
        }
    }

    /* 全部校验通过，才写回调用方结构 */
    *out_cfg = cfg;
    if (out_filecfg != NULL) *out_filecfg = filecfg;
    return 0;
}

int ringlog_config_load_json_ex(ringlog_config_t *cfg,
                                ringlog_file_config_t *filecfg,
                                const char *path,
                                char *errbuf, size_t errlen)
{
    char *text;
    jparser ps;
    jval *root;
    int rc;

    if (cfg == NULL || path == NULL) {
        snprintf(errbuf, errlen, "参数为空");
        return -1;
    }

    text = read_whole_file(path, errbuf, errlen);
    if (text == NULL) return -1;

    memset(&ps, 0, sizeof(ps));
    ps.p = text;
    ps.line = 1;

    root = jparse_value(&ps);
    if (root == NULL || ps.failed) {
        snprintf(errbuf, errlen, "%s", ps.err[0] ? ps.err : "JSON 解析失败");
        jfree(root);
        free(text);
        return -1;
    }

    jws(&ps);
    if (*ps.p != '\0') {
        snprintf(errbuf, errlen, "第 %d 行: 顶层对象之后还有多余内容", ps.line);
        jfree(root);
        free(text);
        return -1;
    }

    rc = fill_config(root, cfg, filecfg, &ps);
    if (rc != 0) snprintf(errbuf, errlen, "%s", ps.err);

    jfree(root);
    free(text);
    return rc;
}

int ringlog_config_load_json(ringlog_config_t *cfg, const char *path,
                             char *errbuf, size_t errlen)
{
    return ringlog_config_load_json_ex(cfg, NULL, path, errbuf, errlen);
}

/* ============================ 热重载 ============================ */

int ringlog_reload(const char *path, char *errbuf, size_t errlen)
{
    ringlog_config_t cfg;

    if (ringlog_config_load_json(&cfg, path, errbuf, errlen) != 0) {
        return -1;
    }
    if (ringlog_reinit(&cfg) != 0) {
        snprintf(errbuf, errlen, "配置校验未通过（槽数/分片数不合法）");
        return -1;
    }
    return 0;
}

int ringlog_reload_if_changed(const char *path, char *errbuf, size_t errlen)
{
    static time_t last_mtime;
    static long   last_size;
    struct stat   st;

    if (path == NULL) {
        snprintf(errbuf, errlen, "path 为空");
        return -1;
    }
    if (stat(path, &st) != 0) {
        snprintf(errbuf, errlen, "stat %s 失败", path);
        return -1;
    }
    if (st.st_mtime == last_mtime && (long)st.st_size == last_size) {
        return 0;
    }
    if (ringlog_reload(path, errbuf, errlen) != 0) {
        return -1;
    }
    last_mtime = st.st_mtime;
    last_size = (long)st.st_size;
    return 1;
}
