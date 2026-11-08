/**
 * @file cos_scenario.c
 * @brief JSON 场景驱动测试引擎实现（支柱 2，docs/simulator-overhaul.md）
 *
 * 支持的动作（v1）：
 *   wait_frames {frames, ms}        虚拟时间泵帧（tick+timer+dispatcher）
 *   call        {fn}                调用注册的 C 断言函数
 *   app_launch  {pkg, settle_frames}按包名启动应用并稳定
 *   indev       {type: tap|swipe, ...}  真实 indev 事件注入
 *   key         {sym}               热键（与 SDL 事件过滤器同一张表）
 *   screenshot  {file}              抓帧到 PPM
 *   pixel       {x, y, expect_rgb, tolerance}  像素断言
 *   assert_log  {contains}          日志断言（cos_log 监听器捕获）
 *   hot_reload  {app}               立即热重载指定 app（支柱 3）
 *
 * 顶层断言（asserts）：
 *   log_contains {pattern}
 *   audit_errors {op: ==|>=|<=, value}
 */
#include "cos_scenario.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "lvgl.h"
#include "kernel/scheduler/cos_dispatcher.h"
#include "services/log/cos_log.h"
#include "hotreload/cos_hot_reload.h"   /* 支柱 3：pending 重启需随泵帧推进 */

#if defined(COS_SIMULATOR) && defined(COS_OBJ_AUDIT)
#include "cos_obj_audit.h"   /* 支柱 1：账本计数是每个场景的隐式断言 */
#endif

#ifdef _WIN32
#include <io.h>
#else
#include <dirent.h>
#endif

#define SC_MAX_CALLS     64
#define SC_LOG_CAP_MAX   (8u * 1024u * 1024u)   /**< 日志捕获上限（防爆内存） */

typedef struct
{
    const char          *name;
    cos_scenario_call_fn fn;
} sc_call_entry_t;

typedef struct
{
    int pass;
    int fail;
    int frames;
} sc_stats_t;

static cos_scenario_host_t s_host;                       /**< 宿主能力（全零 = 未注入） */
static sc_call_entry_t     s_calls[SC_MAX_CALLS];        /**< call 注册表 */
static int                 s_call_count;

/* 日志捕获：assert_log 的数据源（COS_LOG_* 走 cos_log listener；printf 不捕获） */
static char               *s_log_buf;
static size_t              s_log_len;
static size_t              s_log_cap;
static cos_log_listener_id_t s_log_listener = -1;

#define SC_LOG_CAP_INIT (256u * 1024u)

/* ------------------------------------------------------------------ */
/* call 注册表                                                         */
/* ------------------------------------------------------------------ */
void cos_scenario_set_host(const cos_scenario_host_t *host)
{
    if (host)
        s_host = *host;
    else
        memset(&s_host, 0, sizeof(s_host));
}

int cos_scenario_register_call(const char *name, cos_scenario_call_fn fn)
{
    if (!name || !fn)
        return -1;
    for (int i = 0; i < s_call_count; i++)
    {
        if (strcmp(s_calls[i].name, name) == 0)
        {
            s_calls[i].fn = fn;
            return 0;
        }
    }
    if (s_call_count >= SC_MAX_CALLS)
        return -1;
    s_calls[s_call_count].name = name;
    s_calls[s_call_count].fn   = fn;
    s_call_count++;
    return 0;
}

cos_scenario_call_fn cos_scenario_find_call(const char *name)
{
    if (!name)
        return NULL;
    for (int i = 0; i < s_call_count; i++)
        if (strcmp(s_calls[i].name, name) == 0)
            return s_calls[i].fn;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 日志捕获                                                            */
/* ------------------------------------------------------------------ */
static void _sc_log_cb(cos_log_level_t level, const char *buf, size_t len, void *user)
{
    (void)level;
    (void)user;
    if (!buf || len == 0 || !s_log_buf)
        return;
    /* 满则扩容（上限 SC_LOG_CAP_MAX） */
    if (s_log_len + len + 1 > s_log_cap)
    {
        size_t ncap = s_log_cap * 2;
        while (ncap < s_log_len + len + 1)
            ncap *= 2;
        if (ncap > SC_LOG_CAP_MAX)
            ncap = SC_LOG_CAP_MAX;
        if (s_log_len + len + 1 > ncap)
            return;   /* 超出采集上限，丢弃后续日志 */
        char *nb = (char *)realloc(s_log_buf, ncap);
        if (!nb)
            return;
        s_log_buf = nb;
        s_log_cap = ncap;
    }
    memcpy(s_log_buf + s_log_len, buf, len);
    s_log_len += len;
    s_log_buf[s_log_len] = '\0';
}

static void _sc_log_capture_begin(void)
{
    free(s_log_buf);
    s_log_buf = (char *)calloc(1, SC_LOG_CAP_INIT);
    s_log_cap = s_log_buf ? SC_LOG_CAP_INIT : 0;
    s_log_len = 0;
    if (s_log_buf && s_log_listener < 0)
        s_log_listener = cos_log_register_listener("scenario", _sc_log_cb, NULL, 0);
}

static void _sc_log_capture_end(void)
{
    if (s_log_listener >= 0)
    {
        cos_log_unregister_listener(s_log_listener);
        s_log_listener = -1;
    }
    free(s_log_buf);
    s_log_buf = NULL;
    s_log_len = 0;
}

/* ------------------------------------------------------------------ */
/* 工具                                                                */
/* ------------------------------------------------------------------ */
static const char *_sc_str(cJSON *obj, const char *key, const char *def)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it) && it->valuestring)
        return it->valuestring;
    return def;
}

static int _sc_int(cJSON *obj, const char *key, int def)
{
    cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsNumber(it))
        return (int)it->valuedouble;
    return def;
}

static char *_sc_read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    long sz = 0;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) <= 0)
    {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static const char *_sc_path_basename(const char *path)
{
    const char *a = strrchr(path, '/');
    const char *b = strrchr(path, '\\');
    const char *p = (a && b) ? ((a > b) ? a : b) : (a ? a : b);
    return p ? p + 1 : path;
}

/** 场景名：JSON 的 name 字段优先，否则取文件名（去扩展名）。 */
static void _sc_name_from_path(const char *path, char *out, size_t cap)
{
    const char *base = _sc_path_basename(path);
    size_t n = strlen(base);
    if (n >= 5 && strcmp(base + n - 5, ".json") == 0)
        n -= 5;
    if (n >= cap)
        n = cap - 1;
    memcpy(out, base, n);
    out[n] = '\0';
}

/* ------------------------------------------------------------------ */
/* 动作执行                                                            */
/* ------------------------------------------------------------------ */
static int _sc_pump(int frames, int ms)
{
    if (ms <= 0)
        ms = 20;
    for (int i = 0; i < frames; i++)
    {
        lv_tick_inc((uint32_t)ms);
        lv_timer_handler();
        cos_dispatch_tick();
        cos_hot_reload_poll();   /* 推进转场结束后的 pending 重启 */
    }
    return frames;
}

static void _sc_fail(const char *msg)
{
    printf("[FAIL] %s\n", msg);
    fflush(stdout);
}

static void _sc_pass(const char *msg)
{
    printf("[OK]   %s\n", msg);
    fflush(stdout);
}

static void _sc_step_call(cJSON *step, sc_stats_t *st, const char *scene)
{
    const char *fn_name = _sc_str(step, "fn", NULL);
    if (!fn_name)
    {
        st->fail++;
        _sc_fail("call step missing 'fn'");
        return;
    }
    cos_scenario_call_fn fn = cos_scenario_find_call(fn_name);
    if (!fn)
    {
        st->fail++;
        printf("[FAIL] %s: call fn '%s' not registered\n", scene, fn_name);
        fflush(stdout);
        return;
    }
    int rc = fn();
    if (rc == 0)
        st->pass++;
    else
    {
        st->fail++;
        printf("[FAIL] %s: call fn '%s' rc=%d\n", scene, fn_name, rc);
        fflush(stdout);
    }
}

static void _sc_step_indev(cJSON *step, sc_stats_t *st)
{
    const char *type = _sc_str(step, "type", "tap");
    if (strcmp(type, "tap") == 0)
    {
        if (!s_host.tap)
        {
            st->fail++;
            _sc_fail("indev tap: host capability missing");
            return;
        }
        int x = _sc_int(step, "x", 120);
        int y = _sc_int(step, "y", 120);
        if (s_host.tap(x, y) == 0)
            st->pass++;
        else
        {
            st->fail++;
            _sc_fail("indev tap failed");
        }
        return;
    }
    if (strcmp(type, "swipe") == 0 || strcmp(type, "drag") == 0)
    {
        if (!s_host.swipe)
        {
            st->fail++;
            _sc_fail("indev swipe: host capability missing");
            return;
        }
        int x0 = _sc_int(step, "x0", 120);
        int y0 = _sc_int(step, "y0", 120);
        int x1 = _sc_int(step, "x1", 120);
        int y1 = _sc_int(step, "y1", 120);
        int px = _sc_int(step, "px", 4);
        if (s_host.swipe(x0, y0, x1, y1, px) == 0)
            st->pass++;
        else
        {
            st->fail++;
            _sc_fail("indev swipe failed");
        }
        return;
    }
    st->fail++;
    printf("[FAIL] indev: unsupported type '%s'\n", type);
    fflush(stdout);
}

static void _sc_step_app_launch(cJSON *step, sc_stats_t *st)
{
    const char *pkg = _sc_str(step, "pkg", NULL);
    if (!pkg || !s_host.app_launch)
    {
        st->fail++;
        _sc_fail("app_launch: missing pkg or host capability");
        return;
    }
    if (s_host.app_launch(pkg) != 0)
    {
        st->fail++;
        printf("[FAIL] app_launch '%s' failed\n", pkg);
        fflush(stdout);
        return;
    }
    st->pass++;
    st->frames += _sc_pump(_sc_int(step, "settle_frames", 0), 20);
}

static void _sc_step_key(cJSON *step, sc_stats_t *st)
{
    const char *sym = _sc_str(step, "sym", NULL);
    if (!sym || !s_host.key)
    {
        st->fail++;
        _sc_fail("key: missing sym or host capability");
        return;
    }
    if (s_host.key(sym) == 0)
        st->pass++;
    else
    {
        st->fail++;
        printf("[FAIL] key '%s' not handled\n", sym);
        fflush(stdout);
    }
}

static void _sc_step_pixel(cJSON *step, sc_stats_t *st)
{
    if (!s_host.pixel)
    {
        st->fail++;
        _sc_fail("pixel: host capability missing");
        return;
    }
    int x = _sc_int(step, "x", 0);
    int y = _sc_int(step, "y", 0);
    int tol = _sc_int(step, "tolerance", 8);
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(step, "expect_rgb");
    if (!exp || !cJSON_IsArray(exp) || cJSON_GetArraySize(exp) < 3)
    {
        st->fail++;
        _sc_fail("pixel: expect_rgb must be [r,g,b]");
        return;
    }
    uint32_t got = 0;
    if (s_host.pixel(x, y, &got) != 0)
    {
        st->fail++;
        _sc_fail("pixel: read failed");
        return;
    }
    int er = (int)cJSON_GetArrayItem(exp, 0)->valuedouble;
    int eg = (int)cJSON_GetArrayItem(exp, 1)->valuedouble;
    int eb = (int)cJSON_GetArrayItem(exp, 2)->valuedouble;
    int gr = (int)((got >> 16) & 0xFF), gg = (int)((got >> 8) & 0xFF), gb = (int)(got & 0xFF);
    if (abs(gr - er) <= tol && abs(gg - eg) <= tol && abs(gb - eb) <= tol)
    {
        st->pass++;
        printf("[OK]   pixel (%d,%d) rgb=(%d,%d,%d) ~= expect (%d,%d,%d) tol=%d\n",
               x, y, gr, gg, gb, er, eg, eb, tol);
    }
    else
    {
        st->fail++;
        printf("[FAIL] pixel (%d,%d) rgb=(%d,%d,%d) != expect (%d,%d,%d) tol=%d\n",
               x, y, gr, gg, gb, er, eg, eb, tol);
    }
    fflush(stdout);
}

static void _sc_step_assert_log(cJSON *step, sc_stats_t *st)
{
    const char *pat = _sc_str(step, "contains", NULL);
    if (!pat)
    {
        st->fail++;
        _sc_fail("assert_log: missing 'contains'");
        return;
    }
    if (s_log_buf && strstr(s_log_buf, pat))
        st->pass++;
    else
    {
        st->fail++;
        printf("[FAIL] assert_log: '%s' not found in captured log\n", pat);
        fflush(stdout);
    }
}

static void _sc_run_step(cJSON *step, sc_stats_t *st, const char *scene)
{
    const char *action = _sc_str(step, "action", NULL);
    if (!action)
    {
        st->fail++;
        _sc_fail("step missing 'action'");
        return;
    }

    if (strcmp(action, "wait_frames") == 0)
    {
        st->frames += _sc_pump(_sc_int(step, "frames", 0), _sc_int(step, "ms", 20));
        st->pass++;
    }
    else if (strcmp(action, "call") == 0)
        _sc_step_call(step, st, scene);
    else if (strcmp(action, "indev") == 0)
        _sc_step_indev(step, st);
    else if (strcmp(action, "app_launch") == 0)
        _sc_step_app_launch(step, st);
    else if (strcmp(action, "key") == 0)
        _sc_step_key(step, st);
    else if (strcmp(action, "screenshot") == 0)
    {
        const char *file = _sc_str(step, "file", NULL);
        if (file && s_host.screenshot)
        {
            s_host.screenshot(file);
            st->pass++;
        }
        else
        {
            st->fail++;
            _sc_fail("screenshot: missing file or host capability");
        }
    }
    else if (strcmp(action, "pixel") == 0)
        _sc_step_pixel(step, st);
    else if (strcmp(action, "assert_log") == 0)
        _sc_step_assert_log(step, st);
    else if (strcmp(action, "hot_reload") == 0)
    {
        const char *app = _sc_str(step, "app", NULL);
        if (!app || !s_host.hot_reload)
        {
            st->fail++;
            _sc_fail("hot_reload: missing 'app' or host capability");
        }
        else if (s_host.hot_reload(app) == 0)
        {
            st->pass++;
            printf("[OK]   hot_reload %s\n", app);
            fflush(stdout);
        }
        else
        {
            st->fail++;
            printf("[FAIL] hot_reload %s\n", app);
            fflush(stdout);
        }
    }
    else
    {
        st->fail++;
        printf("[FAIL] %s: unknown action '%s'\n", scene, action);
        fflush(stdout);
    }
}

/* ------------------------------------------------------------------ */
/* 顶层断言                                                            */
/* ------------------------------------------------------------------ */
static int _sc_audit_errors(void)
{
#if defined(COS_SIMULATOR) && defined(COS_OBJ_AUDIT)
    return cos_obj_audit_errors();
#else
    return 0;
#endif
}

static void _sc_run_assert(cJSON *a, sc_stats_t *st, const char *scene, int audit_errors)
{
    const char *type = _sc_str(a, "type", NULL);
    if (!type)
    {
        st->fail++;
        _sc_fail("assert missing 'type'");
        return;
    }

    if (strcmp(type, "log_contains") == 0)
    {
        const char *pat = _sc_str(a, "pattern", NULL);
        if (pat && s_log_buf && strstr(s_log_buf, pat))
            st->pass++;
        else
        {
            st->fail++;
            printf("[FAIL] %s: log_contains '%s' missed\n", scene, pat ? pat : "(null)");
            fflush(stdout);
        }
        return;
    }

    if (strcmp(type, "audit_errors") == 0)
    {
        const char *op = _sc_str(a, "op", "==");
        int value = _sc_int(a, "value", 0);
        int ok = 0;
        if (strcmp(op, "==") == 0) ok = (audit_errors == value);
        else if (strcmp(op, ">=") == 0) ok = (audit_errors >= value);
        else if (strcmp(op, "<=") == 0) ok = (audit_errors <= value);
        else
        {
            st->fail++;
            printf("[FAIL] %s: unknown audit op '%s'\n", scene, op);
            fflush(stdout);
            return;
        }
        if (ok)
            st->pass++;
        else
        {
            st->fail++;
            printf("[FAIL] %s: audit_errors=%d, expected %s %d\n",
                   scene, audit_errors, op, value);
            fflush(stdout);
        }
        return;
    }

    st->fail++;
    printf("[FAIL] %s: unknown assert type '%s'\n", scene, type);
    fflush(stdout);
}

/* ------------------------------------------------------------------ */
/* 单场景执行                                                          */
/* ------------------------------------------------------------------ */
int cos_scenario_run_file(const char *path)
{
    if (!path)
        return 1;

    char scene_buf[96];
    _sc_name_from_path(path, scene_buf, sizeof(scene_buf));

    char *text = _sc_read_file(path);
    if (!text)
    {
        printf("[FAIL] scenario: cannot read '%s'\n", path);
        fflush(stdout);
        return 1;
    }

    cJSON *root = cJSON_Parse(text);
    free(text);
    if (!root)
    {
        printf("[FAIL] scenario '%s': JSON parse error\n", path);
        fflush(stdout);
        return 1;
    }

    const char *name = _sc_str(root, "name", scene_buf);
    const char *desc = _sc_str(root, "desc", "");

    sc_stats_t st = {0, 0, 0};
    _sc_log_capture_begin();

    printf("=== scenario: %s ===\n", name);
    if (desc && desc[0])
        printf("[scenario] %s\n", desc);
    fflush(stdout);

    /* setup：boot_frames 在步骤前先泵帧 */
    cJSON *setup = cJSON_GetObjectItemCaseSensitive(root, "setup");
    if (setup)
        st.frames += _sc_pump(_sc_int(setup, "boot_frames", 0), 20);

    cJSON *steps = cJSON_GetObjectItemCaseSensitive(root, "steps");
    if (steps && cJSON_IsArray(steps))
    {
        cJSON *step = NULL;
        cJSON_ArrayForEach(step, steps)
            _sc_run_step(step, &st, name);
    }

    int audit_errors = _sc_audit_errors();
    cJSON *asserts = cJSON_GetObjectItemCaseSensitive(root, "asserts");
    if (asserts && cJSON_IsArray(asserts))
    {
        cJSON *a = NULL;
        cJSON_ArrayForEach(a, asserts)
            _sc_run_assert(a, &st, name, audit_errors);
    }

    _sc_log_capture_end();
    cJSON_Delete(root);

    int rc = (st.fail == 0) ? 0 : 1;
    /* 统一摘要行：测试脚本/CI 唯一的契约 */
    printf("SCENARIO %s pass=%d fail=%d audit_errors=%d frames=%d rc=%d\n",
           name, st.pass, st.fail, audit_errors, st.frames, rc);
    fflush(stdout);
    return rc;
}

/* ------------------------------------------------------------------ */
/* 目录模式                                                            */
/* ------------------------------------------------------------------ */
static int _sc_has_json_suffix(const char *name)
{
    size_t n = strlen(name);
    return (n >= 5 && strcmp(name + n - 5, ".json") == 0);
}

static int _sc_collect_dir(const char *dir, char paths[][512], int max)
{
    int count = 0;
#ifdef _WIN32
    char pattern[512];
    snprintf(pattern, sizeof(pattern), "%s\\*.json", dir);
    struct _finddata_t fd;
    intptr_t h = _findfirst(pattern, &fd);
    if (h == -1)
        return 0;
    do
    {
        if (fd.attrib & _A_SUBDIR)
            continue;
        if (!_sc_has_json_suffix(fd.name))
            continue;
        if (count < max)
            snprintf(paths[count], 512, "%s/%s", dir, fd.name);
        count++;
    } while (_findnext(h, &fd) == 0);
    _findclose(h);
#else
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    struct dirent *e = NULL;
    while ((e = readdir(d)) != NULL)
    {
        if (!_sc_has_json_suffix(e->d_name))
            continue;
        if (count < max)
            snprintf(paths[count], 512, "%s/%s", dir, e->d_name);
        count++;
    }
    closedir(d);
#endif
    return count;
}

static int _sc_cmp_paths(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int cos_scenario_run_dir(const char *dir)
{
    if (!dir)
        return 1;
    char (*paths)[512] = (char (*)[512])calloc(64, 512);
    if (!paths)
        return 1;
    int count = _sc_collect_dir(dir, paths, 64);
    if (count > 64)
        count = 64;
    if (count == 0)
    {
        printf("[FAIL] scenario dir '%s': no .json found\n", dir);
        fflush(stdout);
        free(paths);
        return 1;
    }
    qsort(paths, (size_t)count, 512, _sc_cmp_paths);

    int failed = 0;
    for (int i = 0; i < count; i++)
    {
        int rc;
        if (s_host.run_child)
        {
            /* 每场景独立进程：状态互不污染（in-process 串行会被前一个场景
             * 的 app/页面状态干扰，已实测会假失败甚至崩溃） */
            rc = s_host.run_child(paths[i]);
        }
        else
        {
            rc = cos_scenario_run_file(paths[i]);
        }
        if (rc != 0)
            failed++;
    }

    printf("SCENARIO-DIR %s files=%d failed=%d\n", dir, count, failed);
    fflush(stdout);
    free(paths);
    return (failed == 0) ? 0 : 1;
}
