/**
 * @file cos_service_relic.c
 * @brief Relic Services — 习惯记录 + 外部 LLM 规则执行(详见头文件)
 *
 * 数据流:
 *   1. 运行期: App 启动/退出、熄屏/亮屏 -> 内存聚合(三维度: 星期/小时/分钟)
 *   2. BlockOnly(深睡轮询/极简时钟): 板级写 RTC 内存环形缓冲,不写 SD
 *   3. 完整系统启动: 排空 RTC -> 合并 usage.json -> 保存;
 *      读取 /sdcard/relic/extern.json -> 评估规则 -> 应用
 *      (App 排序 / L2 自动待机阈值 / blockonly 触屏轮询周期)
 *   4. 定时/事件触发: usage.json 落盘(有脏数据才写)
 */

#define COS_LOG_TAG "Relic"
#include "cos_service_relic.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

#include "lvgl.h"
#include "cJSON.h"

#include "cos_log.h"
#include "cos_mem.h"
#include "cos_port.h"
#include "cos_core.h"
#include "cos_event.h"
#include "cos_activity.h"
#include "cos_service_time.h"
#include "cos_service_storage.h"
#include "cos_service_config.h"
#include "cos_service_power_save.h"
#include "cos_app.h"
#include "cos_app_list.h"
#include "mem_mgr.h"

#if !defined(COS_SIMULATOR) || COS_SIMULATOR == 0
/* L2 自动待机阈值设置接口: 定义于 port/esp32s3/main/main.c */
extern void cos_pm_set_l2_idle_ms(uint32_t idle_ms);
#endif

/* Macros and Definitions -------------------------------------*/
#define RELIC_MAX_APPS          32
#define RELIC_MAX_WAKE_EVENTS   32
#define RELIC_MAX_RULES         32
#define RELIC_MAX_RANGES        4
#define RELIC_MAX_RULE_APPS     4
#define RELIC_MAX_ORDER         8
#define RELIC_MAX_BOOST         8
#define RELIC_MAX_ORDER_TOTAL   32
#define RELIC_MAX_BOOST_TOTAL   32
#define RELIC_APP_ORDER_MAX     64
#define RELIC_APP_ID_LEN        48
#define RELIC_RULE_ID_LEN       32
#define RELIC_MAX_CLASS         16

/* 参数钳制范围(防止 LLM 生成极端值) */
#define RELIC_L2_MIN_MS          60000UL        /* 1 min */
#define RELIC_L2_MAX_MS          (4UL * 3600UL * 1000UL) /* 4 h */
#define RELIC_BLOCK_FAST_MIN_MS  1000UL
#define RELIC_BLOCK_FAST_MAX_MS  60000UL
#define RELIC_BLOCK_SLOW_MIN_MS  1000UL
#define RELIC_BLOCK_SLOW_MAX_MS  120000UL
#define RELIC_BLOCK_AFTER_MIN    1UL
#define RELIC_BLOCK_AFTER_MAX    1000UL

#define RELIC_FLUSH_INTERVAL_MS  30000

/* 默认上课时段(分钟偏移),可由 extern.json 的 class_periods 覆盖 */
static const uint16_t _default_class_periods[][2] = {
    { 6 * 60 + 50,  7 * 60 + 20 },
    { 7 * 60 + 50,  8 * 60 + 40 },
    { 9 * 60 + 20, 10 * 60 +  0 },
    {10 * 60 + 10, 10 * 60 + 50 },
    {11 * 60 +  0, 11 * 60 + 50 },
    {14 * 60 +  0, 14 * 60 + 50 },
    {15 * 60 +  0, 15 * 60 + 40 },
    {15 * 60 + 50, 16 * 60 + 30 },
    {16 * 60 + 40, 17 * 60 + 20 },
    {18 * 60 + 30, 19 * 60 + 55 },
    {20 * 60 + 10, 21 * 60 +  0 },
    {21 * 60 + 10, 22 * 60 +  0 },
};

/* Public typedefs --------------------------------------------*/

typedef struct
{
    char     id[RELIC_APP_ID_LEN];
    uint16_t launches;
    uint32_t seconds;
    uint16_t dow[7];
    uint16_t hour[24];
    uint16_t minute[1440];
    uint16_t wake_app;
} relic_app_stat_t;

typedef struct
{
    uint16_t launches;
    uint32_t total_seconds;
    uint16_t dow[7];
    uint16_t hour[24];
    uint16_t minute[1440];
    uint16_t wake_glance;
    uint16_t wake_app;
    uint16_t wake_dow[7];
    uint16_t wake_hour[24];
    uint16_t wake_minute[1440];
    relic_app_stat_t apps[RELIC_MAX_APPS];
    uint8_t app_count;
    cos_relic_wake_event_t wake_events[RELIC_MAX_WAKE_EVENTS];
    uint8_t wake_event_count;
} relic_usage_t;

typedef struct
{
    char id[RELIC_RULE_ID_LEN];
    bool enabled;
    int  priority;

    bool    has_dow;
    uint8_t dow_mask;

    bool    has_hour;
    uint8_t hour_n;
    struct { uint8_t from, to; } hour[RELIC_MAX_RANGES];

    bool    has_minute;
    uint8_t minute_n;
    struct { uint16_t from, to; } minute[RELIC_MAX_RANGES];

    bool    has_class;
    uint8_t class_n;
    struct { uint8_t cls; uint8_t anchor; int16_t from, to; } cls[RELIC_MAX_RANGES];

    bool    has_wake;
    uint8_t wake_mask;

    bool    has_app;
    uint8_t app_n;
    char    apps[RELIC_MAX_RULE_APPS][RELIC_APP_ID_LEN];

    bool has_freq;
    struct
    {
        uint8_t scope;  /* 0=dow 1=hour 2=minute */
        int     bucket;
        uint8_t metric; /* 0=count 1=ratio */
        uint8_t op;     /* 0=<= 1=>= 2=< 3=> 4=== */
        double  value;
        bool    has_app;
        char    app[RELIC_APP_ID_LEN];
    } freq;

    bool     has_l2;
    uint32_t l2_idle_ms;

    bool     has_blockonly;
    bool     has_fast, has_slow, has_after;
    uint32_t fast_ms, slow_ms, slow_after;

    bool    has_order;
    uint8_t order_n;
    char    order[RELIC_MAX_ORDER][RELIC_APP_ID_LEN];

    bool    has_boost;
    uint8_t boost_n;
    struct { char app[RELIC_APP_ID_LEN]; int delta; } boost[RELIC_MAX_BOOST];
} relic_rule_t;

typedef struct
{
    cos_datetime_t dt;
    uint16_t mod;
    uint8_t  dow;
    uint8_t  wake_kind;
    const char *app;
} relic_ctx_t;

typedef struct
{
    char app[RELIC_APP_ID_LEN];
    int  delta;
} relic_boost_t;

/* Variables --------------------------------------------------*/
static relic_usage_t *_usage = NULL;
static relic_rule_t  *_rules = NULL;
static uint8_t        _rule_count = 0;
static uint8_t        _rule_order[RELIC_MAX_RULES];
static bool           _rules_loaded = false;

static char (*_order_scratch)[RELIC_APP_ID_LEN] = NULL;
static relic_boost_t *_boost_scratch = NULL;
static char (*_final_order)[RELIC_APP_ID_LEN] = NULL;
static const char *_final_order_ptrs[RELIC_APP_ORDER_MAX];

static uint16_t _class_periods[RELIC_MAX_CLASS][2];
static uint8_t  _class_period_count = 0;

static uint32_t _applied_l2_idle_ms = 0;
static uint32_t _applied_block_fast = 0;
static uint32_t _applied_block_slow = 0;
static uint32_t _applied_block_after = 0;

static char     _current_app[RELIC_APP_ID_LEN];
static uint32_t _current_app_start_ms = 0;
static bool     _current_app_active = false;
static bool     _pending_wake_app = false;
static bool     _dirty = false;
static bool     _initialized = false;
static lv_timer_t *_flush_timer = NULL;

/* 流式写 JSON 的静态缓冲(避免占用 app_main/ui 任务栈与内部大堆) */
static char       _wbuf[1024];
static size_t     _wlen = 0;
static cos_file_t _wfile = COS_FILE_INVALID;

/* Helpers ----------------------------------------------------*/
static uint32_t _clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void _sat_inc(uint16_t *p)
{
    if (*p < 0xFFFFu)
        (*p)++;
}

static void _copy_str(char *dst, size_t dstsz, const char *src)
{
    if (!dst || dstsz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dstsz)
        n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool _in_half_open(int v, int from, int to)
{
    if (from == to)
        return false;
    if (from < to)
        return v >= from && v < to;
    return v >= from || v < to;
}

static bool _parse_hm(const char *s, uint16_t *out)
{
    if (!s || !out)
        return false;
    int h = 0, m = 0;
    if (sscanf(s, "%d:%d", &h, &m) != 2)
        return false;
    if (h < 0 || h > 23 || m < 0 || m > 59)
        return false;
    *out = (uint16_t)(h * 60 + m);
    return true;
}

/* JSON helpers */
static bool _json_get_int(cJSON *obj, const char *key, int *out)
{
    cJSON *it = cJSON_GetObjectItem(obj, key);
    if (!it || !cJSON_IsNumber(it))
        return false;
    *out = (int)it->valuedouble;
    return true;
}

static bool _json_get_bool(cJSON *obj, const char *key, bool *out)
{
    cJSON *it = cJSON_GetObjectItem(obj, key);
    if (!it || !cJSON_IsBool(it))
        return false;
    *out = cJSON_IsTrue(it) ? true : false;
    return true;
}

static const char *_json_get_str(cJSON *obj, const char *key)
{
    cJSON *it = cJSON_GetObjectItem(obj, key);
    if (!it || !cJSON_IsString(it))
        return NULL;
    return it->valuestring;
}

/* Class periods ----------------------------------------------*/
static void _class_periods_reset_defaults(void)
{
    uint8_t n = (uint8_t)(sizeof(_default_class_periods) / sizeof(_default_class_periods[0]));
    if (n > RELIC_MAX_CLASS)
        n = RELIC_MAX_CLASS;
    for (uint8_t i = 0; i < n; i++)
    {
        _class_periods[i][0] = _default_class_periods[i][0];
        _class_periods[i][1] = _default_class_periods[i][1];
    }
    _class_period_count = n;
}

static void _class_periods_parse(cJSON *root)
{
    if (!root)
        return;
    cJSON *arr = cJSON_GetObjectItem(root, "class_periods");
    if (!arr || !cJSON_IsArray(arr))
        return;

    uint8_t n = 0;
    int cnt = cJSON_GetArraySize(arr);
    for (int i = 0; i < cnt && n < RELIC_MAX_CLASS; i++)
    {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(it))
            continue;
        const char *s = _json_get_str(it, "start");
        const char *e = _json_get_str(it, "end");
        uint16_t sm = 0, em = 0;
        if (!_parse_hm(s, &sm) || !_parse_hm(e, &em))
            continue;
        _class_periods[n][0] = sm;
        _class_periods[n][1] = em;
        n++;
    }
    if (n > 0)
        _class_period_count = n;
}

/* Usage: allocation & lookup ---------------------------------*/
static relic_app_stat_t *_usage_find_app(const char *app_id, bool create)
{
    if (!_usage || !app_id || !app_id[0])
        return NULL;
    for (uint8_t i = 0; i < _usage->app_count; i++)
    {
        if (strcmp(_usage->apps[i].id, app_id) == 0)
            return &_usage->apps[i];
    }
    if (!create || _usage->app_count >= RELIC_MAX_APPS)
        return NULL;
    relic_app_stat_t *a = &_usage->apps[_usage->app_count];
    memset(a, 0, sizeof(*a));
    _copy_str(a->id, sizeof(a->id), app_id);
    _usage->app_count++;
    return a;
}

/* Usage: load from SD ----------------------------------------*/
static void _parse_u16_array(cJSON *arr, uint16_t *dst, int maxn)
{
    if (!arr || !cJSON_IsArray(arr))
        return;
    int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n && i < maxn; i++)
    {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsNumber(it))
            continue;
        int v = (int)it->valuedouble;
        if (v < 0) v = 0;
        if (v > 0xFFFF) v = 0xFFFF;
        dst[i] = (uint16_t)v;
    }
}

static void _parse_sparse_minutes(cJSON *obj, uint16_t *dst)
{
    if (!obj || !cJSON_IsObject(obj))
        return;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, obj)
    {
        if (!it->string || !cJSON_IsNumber(it))
            continue;
        int idx = atoi(it->string);
        if (idx < 0 || idx >= 1440)
            continue;
        int v = (int)it->valuedouble;
        if (v < 0) v = 0;
        if (v > 0xFFFF) v = 0xFFFF;
        dst[idx] = (uint16_t)v;
    }
}

static uint8_t _kind_from_str(const char *s)
{
    if (!s)
        return COS_RELIC_WAKE_MANUAL;
    if (strcmp(s, "glance") == 0)
        return COS_RELIC_WAKE_GLANCE;
    if (strcmp(s, "app") == 0)
        return COS_RELIC_WAKE_APP;
    return COS_RELIC_WAKE_MANUAL;
}

static void _usage_load(void)
{
    if (!_usage)
        return;
    char *txt = cos_storage_read_file_immediate(COS_RELIC_USAGE_PATH);
    if (!txt)
        return;
    cJSON *root = cJSON_Parse(txt);
    cos_free(txt);
    if (!root)
    {
        COS_LOG_W("Relic: usage.json parse failed, starting fresh");
        return;
    }

    cJSON *totals = cJSON_GetObjectItem(root, "totals");
    if (cJSON_IsObject(totals))
    {
        int v = 0;
        if (_json_get_int(totals, "launches", &v) && v >= 0) _usage->launches = (uint16_t)v;
        if (_json_get_int(totals, "seconds", &v) && v >= 0) _usage->total_seconds = (uint32_t)v;
        _parse_u16_array(cJSON_GetObjectItem(totals, "dow"), _usage->dow, 7);
        _parse_u16_array(cJSON_GetObjectItem(totals, "hour"), _usage->hour, 24);
        _parse_sparse_minutes(cJSON_GetObjectItem(totals, "minute"), _usage->minute);
    }

    cJSON *wake = cJSON_GetObjectItem(root, "wake");
    if (cJSON_IsObject(wake))
    {
        int v = 0;
        if (_json_get_int(wake, "glance", &v) && v >= 0) _usage->wake_glance = (uint16_t)v;
        if (_json_get_int(wake, "app", &v) && v >= 0) _usage->wake_app = (uint16_t)v;
        _parse_u16_array(cJSON_GetObjectItem(wake, "dow"), _usage->wake_dow, 7);
        _parse_u16_array(cJSON_GetObjectItem(wake, "hour"), _usage->wake_hour, 24);
        _parse_sparse_minutes(cJSON_GetObjectItem(wake, "minute"), _usage->wake_minute);
    }

    cJSON *apps = cJSON_GetObjectItem(root, "apps");
    if (cJSON_IsObject(apps))
    {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, apps)
        {
            if (!it->string || !cJSON_IsObject(it))
                continue;
            if (_usage->app_count >= RELIC_MAX_APPS)
                break;
            relic_app_stat_t *a = &_usage->apps[_usage->app_count];
            memset(a, 0, sizeof(*a));
            _copy_str(a->id, sizeof(a->id), it->string);
            int v = 0;
            if (_json_get_int(it, "launches", &v) && v >= 0) a->launches = (uint16_t)v;
            if (_json_get_int(it, "seconds", &v) && v >= 0) a->seconds = (uint32_t)v;
            _parse_u16_array(cJSON_GetObjectItem(it, "dow"), a->dow, 7);
            _parse_u16_array(cJSON_GetObjectItem(it, "hour"), a->hour, 24);
            _parse_sparse_minutes(cJSON_GetObjectItem(it, "minute"), a->minute);
            if (_json_get_int(it, "wake_app", &v) && v >= 0) a->wake_app = (uint16_t)v;
            _usage->app_count++;
        }
    }

    cJSON *evs = cJSON_GetObjectItem(root, "wake_events");
    if (cJSON_IsArray(evs))
    {
        int cnt = cJSON_GetArraySize(evs);
        for (int i = 0; i < cnt && _usage->wake_event_count < RELIC_MAX_WAKE_EVENTS; i++)
        {
            cJSON *it = cJSON_GetArrayItem(evs, i);
            if (!cJSON_IsObject(it))
                continue;
            cos_relic_wake_event_t *ev = &_usage->wake_events[_usage->wake_event_count];
            memset(ev, 0, sizeof(*ev));
            const char *ts = _json_get_str(it, "ts");
            if (ts)
            {
                unsigned y = 0, mo = 0, d = 0, h = 0, mi = 0;
                if (sscanf(ts, "%u-%u-%uT%u:%u", &y, &mo, &d, &h, &mi) == 5)
                {
                    ev->year = (uint16_t)y;
                    ev->month = (uint8_t)mo;
                    ev->day = (uint8_t)d;
                    ev->hour = (uint8_t)h;
                    ev->min = (uint8_t)mi;
                }
            }
            int v = 0;
            if (_json_get_int(it, "dow", &v)) ev->dow = (uint8_t)(v % 7);
            ev->kind = _kind_from_str(_json_get_str(it, "kind"));
            _usage->wake_event_count++;
        }
    }

    cJSON_Delete(root);
}

/* Usage: streaming JSON writer -------------------------------*/
static void _w_flush(void)
{
    if (_wfile != COS_FILE_INVALID && _wlen > 0)
    {
        cos_storage_file_write(_wfile, _wbuf, _wlen);
        _wlen = 0;
    }
}

static void _w_str(const char *s)
{
    if (!s || _wfile == COS_FILE_INVALID)
        return;
    while (*s)
    {
        if (_wlen >= sizeof(_wbuf))
            _w_flush();
        _wbuf[_wlen++] = *s++;
    }
}

static void _w_fmt(const char *fmt, ...)
{
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n >= sizeof(tmp))
        n = (int)sizeof(tmp) - 1;
    for (int i = 0; i < n; i++)
    {
        if (_wlen >= sizeof(_wbuf))
            _w_flush();
        _wbuf[_wlen++] = tmp[i];
    }
}

static void _w_escaped(const char *s)
{
    if (!s)
        return;
    for (; *s; s++)
    {
        char c = *s;
        if (c == '"' || c == '\\')
        {
            char esc[3] = { '\\', c, '\0' };
            _w_str(esc);
        }
        else if ((unsigned char)c < 0x20)
        {
            _w_fmt("\\u%04x", (unsigned)(unsigned char)c);
        }
        else
        {
            char one[2] = { c, '\0' };
            _w_str(one);
        }
    }
}

static void _w_u16_array(const uint16_t *arr, int n)
{
    _w_str("[");
    for (int i = 0; i < n; i++)
    {
        if (i) _w_str(",");
        _w_fmt("%u", (unsigned)arr[i]);
    }
    _w_str("]");
}

static void _w_sparse_minutes(const uint16_t *arr)
{
    _w_str("{");
    bool first = true;
    for (int i = 0; i < 1440; i++)
    {
        if (!arr[i])
            continue;
        if (!first) _w_str(",");
        _w_fmt("\"%d\":%u", i, (unsigned)arr[i]);
        first = false;
    }
    _w_str("}");
}

static const char *_kind_str(uint8_t kind)
{
    if (kind == COS_RELIC_WAKE_GLANCE) return "glance";
    if (kind == COS_RELIC_WAKE_APP) return "app";
    return "manual";
}

static void _usage_save(void)
{
    if (!_usage)
        return;
    cos_storage_mkdir_recursive(COS_RELIC_USAGE_DIR);
    _wfile = cos_storage_file_open_write(COS_RELIC_USAGE_PATH);
    if (_wfile == COS_FILE_INVALID)
    {
        COS_LOG_W("Relic: cannot open %s", COS_RELIC_USAGE_PATH);
        return;
    }
    _wlen = 0;

    cos_datetime_t now = cos_time_get();
    _w_str("{\"version\":1,\"updated\":\"");
    _w_fmt("%04u-%02u-%02uT%02u:%02u:%02u",
           (unsigned)now.year, (unsigned)now.month, (unsigned)now.day,
           (unsigned)now.hour, (unsigned)now.min, (unsigned)now.sec);
    _w_str("\",\"totals\":{");
    _w_fmt("\"launches\":%u,\"seconds\":%u,",
           (unsigned)_usage->launches, (unsigned)_usage->total_seconds);
    _w_str("\"dow\":"); _w_u16_array(_usage->dow, 7);
    _w_str(",\"hour\":"); _w_u16_array(_usage->hour, 24);
    _w_str(",\"minute\":"); _w_sparse_minutes(_usage->minute);
    _w_str("},\"wake\":{");
    _w_fmt("\"glance\":%u,\"app\":%u,",
           (unsigned)_usage->wake_glance, (unsigned)_usage->wake_app);
    _w_str("\"dow\":"); _w_u16_array(_usage->wake_dow, 7);
    _w_str(",\"hour\":"); _w_u16_array(_usage->wake_hour, 24);
    _w_str(",\"minute\":"); _w_sparse_minutes(_usage->wake_minute);
    _w_str("},\"apps\":{");
    for (uint8_t i = 0; i < _usage->app_count; i++)
    {
        relic_app_stat_t *a = &_usage->apps[i];
        if (i) _w_str(",");
        _w_str("\""); _w_escaped(a->id); _w_str("\":{");
        _w_fmt("\"launches\":%u,\"seconds\":%u,",
               (unsigned)a->launches, (unsigned)a->seconds);
        _w_str("\"dow\":"); _w_u16_array(a->dow, 7);
        _w_str(",\"hour\":"); _w_u16_array(a->hour, 24);
        _w_str(",\"minute\":"); _w_sparse_minutes(a->minute);
        _w_fmt(",\"wake_app\":%u}", (unsigned)a->wake_app);
    }
    _w_str("},\"wake_events\":[");
    for (uint8_t i = 0; i < _usage->wake_event_count; i++)
    {
        cos_relic_wake_event_t *ev = &_usage->wake_events[i];
        if (i) _w_str(",");
        _w_fmt("{\"ts\":\"%04u-%02u-%02uT%02u:%02u\",\"dow\":%u,\"kind\":\"%s\"}",
               (unsigned)ev->year, (unsigned)ev->month, (unsigned)ev->day,
               (unsigned)ev->hour, (unsigned)ev->min,
               (unsigned)(ev->dow % 7), _kind_str(ev->kind));
    }
    _w_str("]}");
    _w_flush();
    cos_storage_file_close(_wfile);
    _wfile = COS_FILE_INVALID;
    _dirty = false;
}

/* Usage: record events ---------------------------------------*/
static void _usage_record_wake_event(const cos_relic_wake_event_t *ev)
{
    if (!_usage || !ev)
        return;
    uint8_t dow = ev->dow % 7;
    uint8_t hour = ev->hour % 24;
    uint16_t mod = (uint16_t)((hour * 60 + (ev->min % 60)) % 1440);

    if (ev->kind == COS_RELIC_WAKE_GLANCE)
        _sat_inc(&_usage->wake_glance);
    else if (ev->kind == COS_RELIC_WAKE_APP)
        _sat_inc(&_usage->wake_app);

    _sat_inc(&_usage->wake_dow[dow]);
    _sat_inc(&_usage->wake_hour[hour]);
    _sat_inc(&_usage->wake_minute[mod]);

    if (_usage->wake_event_count >= RELIC_MAX_WAKE_EVENTS)
    {
        memmove(&_usage->wake_events[0], &_usage->wake_events[1],
                (RELIC_MAX_WAKE_EVENTS - 1) * sizeof(cos_relic_wake_event_t));
        _usage->wake_event_count = RELIC_MAX_WAKE_EVENTS - 1;
    }
    cos_relic_wake_event_t out = *ev;
    out.dow = dow;
    out.hour = hour;
    _usage->wake_events[_usage->wake_event_count++] = out;
    _dirty = true;
}

static void _usage_record_launch(const char *app_id)
{
    if (!_usage || !app_id || !app_id[0])
        return;
    cos_datetime_t dt = cos_time_get();
    uint8_t dow = dt.day_of_week % 7;
    uint8_t hour = dt.hour % 24;
    uint16_t mod = (uint16_t)((hour * 60 + (dt.min % 60)) % 1440);

    _sat_inc(&_usage->launches);
    _sat_inc(&_usage->dow[dow]);
    _sat_inc(&_usage->hour[hour]);
    _sat_inc(&_usage->minute[mod]);

    relic_app_stat_t *a = _usage_find_app(app_id, true);
    if (a)
    {
        _sat_inc(&a->launches);
        _sat_inc(&a->dow[dow]);
        _sat_inc(&a->hour[hour]);
        _sat_inc(&a->minute[mod]);
        if (_pending_wake_app)
            _sat_inc(&a->wake_app);
    }
    _pending_wake_app = false;
    _dirty = true;
}

/* Rules: parsing ---------------------------------------------*/
static bool _parse_hour_ranges(cJSON *arr, relic_rule_t *r)
{
    if (!cJSON_IsArray(arr))
        return false;
    int cnt = cJSON_GetArraySize(arr);
    for (int i = 0; i < cnt && r->hour_n < RELIC_MAX_RANGES; i++)
    {
        cJSON *rg = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(rg))
            return false;
        int from = 0, to = 0;
        if (!_json_get_int(rg, "from", &from) || !_json_get_int(rg, "to", &to))
            return false;
        if (from < 0 || from > 23 || to < 0 || to > 24)
            return false;
        r->hour[r->hour_n].from = (uint8_t)from;
        r->hour[r->hour_n].to = (uint8_t)to;
        r->hour_n++;
    }
    return r->hour_n > 0;
}

static bool _parse_minute_ranges(cJSON *arr, relic_rule_t *r)
{
    if (!cJSON_IsArray(arr))
        return false;
    int cnt = cJSON_GetArraySize(arr);
    for (int i = 0; i < cnt && r->minute_n < RELIC_MAX_RANGES; i++)
    {
        cJSON *rg = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(rg))
            return false;
        uint16_t from = 0, to = 0;
        if (!_parse_hm(_json_get_str(rg, "from"), &from) ||
            !_parse_hm(_json_get_str(rg, "to"), &to))
            return false;
        r->minute[r->minute_n].from = from;
        r->minute[r->minute_n].to = to;
        r->minute_n++;
    }
    return r->minute_n > 0;
}

static bool _parse_class_rel(cJSON *arr, relic_rule_t *r)
{
    if (!cJSON_IsArray(arr))
        return false;
    int cnt = cJSON_GetArraySize(arr);
    for (int i = 0; i < cnt && r->class_n < RELIC_MAX_RANGES; i++)
    {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(it))
            return false;
        int cls = 0, from = 0, to = 0;
        if (!_json_get_int(it, "class", &cls))
            return false;
        const char *anchor = _json_get_str(it, "anchor");
        uint8_t anchor_id = 1; /* 0=start, 1=end */
        if (anchor && strcmp(anchor, "start") == 0)
            anchor_id = 0;
        else if (anchor && strcmp(anchor, "end") != 0)
            return false;
        _json_get_int(it, "from", &from);
        _json_get_int(it, "to", &to);
        if (cls < 0 || from > to || from < -1440 || to > 1440)
            return false;
        r->cls[r->class_n].cls = (uint8_t)cls;
        r->cls[r->class_n].anchor = anchor_id;
        r->cls[r->class_n].from = (int16_t)from;
        r->cls[r->class_n].to = (int16_t)to;
        r->class_n++;
    }
    return r->class_n > 0;
}

static bool _parse_wake_list(cJSON *arr, relic_rule_t *r)
{
    if (!cJSON_IsArray(arr))
        return false;
    int cnt = cJSON_GetArraySize(arr);
    for (int i = 0; i < cnt; i++)
    {
        cJSON *it = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsString(it))
            return false;
        if (strcmp(it->valuestring, "manual") == 0)
            r->wake_mask |= (1u << COS_RELIC_WAKE_MANUAL);
        else if (strcmp(it->valuestring, "glance") == 0)
            r->wake_mask |= (1u << COS_RELIC_WAKE_GLANCE);
        else if (strcmp(it->valuestring, "app") == 0)
            r->wake_mask |= (1u << COS_RELIC_WAKE_APP);
        else
            return false;
    }
    return r->wake_mask != 0;
}

static bool _parse_app_list(cJSON *node, relic_rule_t *r)
{
    if (cJSON_IsString(node))
    {
        _copy_str(r->apps[0], RELIC_APP_ID_LEN, node->valuestring);
        r->app_n = 1;
        return true;
    }
    if (!cJSON_IsArray(node))
        return false;
    int cnt = cJSON_GetArraySize(node);
    for (int i = 0; i < cnt && r->app_n < RELIC_MAX_RULE_APPS; i++)
    {
        cJSON *it = cJSON_GetArrayItem(node, i);
        if (!cJSON_IsString(it))
            return false;
        _copy_str(r->apps[r->app_n], RELIC_APP_ID_LEN, it->valuestring);
        r->app_n++;
    }
    return r->app_n > 0;
}

static bool _parse_freq(cJSON *obj, relic_rule_t *r)
{
    if (!cJSON_IsObject(obj))
        return false;
    const char *scope = _json_get_str(obj, "scope");
    if (!scope)
        return false;
    if (strcmp(scope, "dow") == 0)
        r->freq.scope = 0;
    else if (strcmp(scope, "hour") == 0)
        r->freq.scope = 1;
    else if (strcmp(scope, "minute") == 0)
        r->freq.scope = 2;
    else
        return false;

    cJSON *bucket = cJSON_GetObjectItem(obj, "bucket");
    if (!bucket)
        return false;
    if (cJSON_IsNumber(bucket))
    {
        r->freq.bucket = (int)bucket->valuedouble;
    }
    else if (cJSON_IsString(bucket) && r->freq.scope == 2)
    {
        uint16_t mod = 0;
        if (!_parse_hm(bucket->valuestring, &mod))
            return false;
        r->freq.bucket = (int)mod;
    }
    else
    {
        return false;
    }

    const char *metric = _json_get_str(obj, "metric");
    r->freq.metric = 0;
    if (metric)
    {
        if (strcmp(metric, "ratio") == 0)
            r->freq.metric = 1;
        else if (strcmp(metric, "count") != 0)
            return false;
    }

    const char *op = _json_get_str(obj, "op");
    if (!op)
        return false;
    if (strcmp(op, "<=") == 0)
        r->freq.op = 0;
    else if (strcmp(op, ">=") == 0)
        r->freq.op = 1;
    else if (strcmp(op, "<") == 0)
        r->freq.op = 2;
    else if (strcmp(op, ">") == 0)
        r->freq.op = 3;
    else if (strcmp(op, "==") == 0)
        r->freq.op = 4;
    else
        return false;

    cJSON *val = cJSON_GetObjectItem(obj, "value");
    if (!val || !cJSON_IsNumber(val))
        return false;
    r->freq.value = val->valuedouble;

    const char *app = _json_get_str(obj, "app");
    if (app && app[0])
    {
        _copy_str(r->freq.app, sizeof(r->freq.app), app);
        r->freq.has_app = true;
    }
    r->has_freq = true;
    return true;
}

static bool _parse_order_actions(cJSON *ao, relic_rule_t *r)
{
    if (!cJSON_IsObject(ao))
        return false;

    cJSON *order = cJSON_GetObjectItem(ao, "order");
    if (!order)
        order = cJSON_GetObjectItem(ao, "pin_top");
    if (order)
    {
        if (!cJSON_IsArray(order))
            return false;
        int cnt = cJSON_GetArraySize(order);
        for (int i = 0; i < cnt && r->order_n < RELIC_MAX_ORDER; i++)
        {
            cJSON *it = cJSON_GetArrayItem(order, i);
            if (!cJSON_IsString(it))
                return false;
            _copy_str(r->order[r->order_n], RELIC_APP_ID_LEN, it->valuestring);
            r->order_n++;
        }
        if (r->order_n > 0)
            r->has_order = true;
    }

    cJSON *boost = cJSON_GetObjectItem(ao, "boost");
    if (cJSON_IsObject(boost))
    {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, boost)
        {
            if (!it->string || !cJSON_IsNumber(it))
                return false;
            if (r->boost_n >= RELIC_MAX_BOOST)
                break;
            _copy_str(r->boost[r->boost_n].app, RELIC_APP_ID_LEN, it->string);
            r->boost[r->boost_n].delta = (int)it->valuedouble;
            r->boost_n++;
        }
        if (r->boost_n > 0)
            r->has_boost = true;
    }
    return true;
}

static bool _parse_blockonly(cJSON *bo, relic_rule_t *r)
{
    if (!cJSON_IsObject(bo))
        return false;
    cJSON *n = cJSON_GetObjectItem(bo, "fast_ms");
    if (!n) n = cJSON_GetObjectItem(bo, "fast");
    if (n && cJSON_IsNumber(n))
    {
        r->fast_ms = (uint32_t)n->valuedouble;
        r->has_fast = true;
    }
    n = cJSON_GetObjectItem(bo, "slow_ms");
    if (!n) n = cJSON_GetObjectItem(bo, "slow");
    if (n && cJSON_IsNumber(n))
    {
        r->slow_ms = (uint32_t)n->valuedouble;
        r->has_slow = true;
    }
    n = cJSON_GetObjectItem(bo, "slow_after_wakes");
    if (!n) n = cJSON_GetObjectItem(bo, "slow_after");
    if (n && cJSON_IsNumber(n))
    {
        r->slow_after = (uint32_t)n->valuedouble;
        r->has_after = true;
    }
    if (!r->has_fast && !r->has_slow && !r->has_after)
        return false;
    r->has_blockonly = true;
    return true;
}

static bool _parse_rule(cJSON *obj, relic_rule_t *r, int idx)
{
    memset(r, 0, sizeof(*r));
    r->enabled = true;
    r->priority = 0;
    snprintf(r->id, sizeof(r->id), "rule_%d", idx);

    const char *id = _json_get_str(obj, "id");
    if (id)
        _copy_str(r->id, sizeof(r->id), id);
    bool b = true;
    if (_json_get_bool(obj, "enabled", &b))
        r->enabled = b;
    int prio = 0;
    if (_json_get_int(obj, "priority", &prio))
        r->priority = prio;

    cJSON *when = cJSON_GetObjectItem(obj, "when");
    if (cJSON_IsObject(when))
    {
        cJSON *n = cJSON_GetObjectItem(when, "dow");
        if (n)
        {
            if (!cJSON_IsArray(n))
                return false;
            int cnt = cJSON_GetArraySize(n);
            for (int i = 0; i < cnt; i++)
            {
                cJSON *it = cJSON_GetArrayItem(n, i);
                if (!cJSON_IsNumber(it))
                    return false;
                int d = (int)it->valuedouble;
                if (d < 0 || d > 7)
                    return false;
                r->dow_mask |= (uint8_t)(1u << (d % 7));
            }
            if (r->dow_mask == 0)
                return false;
            r->has_dow = true;
        }

        n = cJSON_GetObjectItem(when, "hour");
        if (n)
        {
            if (!_parse_hour_ranges(n, r))
                return false;
            r->has_hour = true;
        }

        n = cJSON_GetObjectItem(when, "minute");
        if (n)
        {
            if (!_parse_minute_ranges(n, r))
                return false;
            r->has_minute = true;
        }

        n = cJSON_GetObjectItem(when, "class_rel");
        if (n)
        {
            if (!_parse_class_rel(n, r))
                return false;
            r->has_class = true;
        }

        n = cJSON_GetObjectItem(when, "wake");
        if (n)
        {
            if (!_parse_wake_list(n, r))
                return false;
            r->has_wake = true;
        }

        n = cJSON_GetObjectItem(when, "app");
        if (n)
        {
            if (!_parse_app_list(n, r))
                return false;
            r->has_app = true;
        }

        n = cJSON_GetObjectItem(when, "freq");
        if (n)
        {
            if (!_parse_freq(n, r))
                return false;
        }
    }

    cJSON *then = cJSON_GetObjectItem(obj, "then");
    if (cJSON_IsObject(then))
    {
        cJSON *n = cJSON_GetObjectItem(then, "app_order");
        if (n)
        {
            if (!_parse_order_actions(n, r))
                return false;
        }

        n = cJSON_GetObjectItem(then, "l2_idle_ms");
        if (n)
        {
            if (!cJSON_IsNumber(n))
                return false;
            r->l2_idle_ms = (uint32_t)n->valuedouble;
            r->has_l2 = true;
        }

        n = cJSON_GetObjectItem(then, "blockonly");
        if (n)
        {
            if (!_parse_blockonly(n, r))
                return false;
        }
    }
    return true;
}

static void _rules_sort_indices(void)
{
    for (uint8_t i = 0; i < _rule_count; i++)
        _rule_order[i] = i;
    for (uint8_t i = 1; i < _rule_count; i++)
    {
        uint8_t key = _rule_order[i];
        int j = (int)i - 1;
        while (j >= 0 && _rules[_rule_order[j]].priority < _rules[key].priority)
        {
            _rule_order[j + 1] = _rule_order[j];
            j--;
        }
        _rule_order[j + 1] = key;
    }
}

static void _rules_load(void)
{
    _rule_count = 0;
    _rules_loaded = false;
    _class_periods_reset_defaults();
    if (!_rules)
        return;

    char *txt = cos_storage_read_file_immediate(COS_RELIC_RULES_PATH);
    if (!txt)
    {
        COS_LOG_I("Relic: no rules file (%s), using defaults", COS_RELIC_RULES_PATH);
        return;
    }
    cJSON *root = cJSON_Parse(txt);
    cos_free(txt);
    if (!root)
    {
        COS_LOG_W("Relic: extern.json parse failed, using defaults");
        return;
    }

    _class_periods_parse(root);

    cJSON *rules = cJSON_GetObjectItem(root, "rules");
    if (cJSON_IsArray(rules))
    {
        int cnt = cJSON_GetArraySize(rules);
        for (int i = 0; i < cnt && _rule_count < RELIC_MAX_RULES; i++)
        {
            cJSON *it = cJSON_GetArrayItem(rules, i);
            if (!cJSON_IsObject(it))
                continue;
            if (_parse_rule(it, &_rules[_rule_count], _rule_count))
            {
                _rule_count++;
            }
            else
            {
                COS_LOG_W("Relic: invalid rule #%d skipped", i);
            }
        }
        _rules_sort_indices();
        _rules_loaded = true;
        COS_LOG_I("Relic: loaded %u rule(s) from %s",
                  (unsigned)_rule_count, COS_RELIC_RULES_PATH);
    }

    cJSON_Delete(root);
}

/* Rules: matching --------------------------------------------*/
static bool _match_freq(const relic_rule_t *r, const relic_ctx_t *ctx)
{
    (void)ctx;
    if (!_usage)
        return false;

    const uint16_t *arr = NULL;
    int count = 0;
    if (r->freq.has_app)
    {
        relic_app_stat_t *a = _usage_find_app(r->freq.app, false);
        if (!a)
            return false;
        switch (r->freq.scope)
        {
        case 0: arr = a->dow; count = 7; break;
        case 1: arr = a->hour; count = 24; break;
        case 2: arr = a->minute; count = 1440; break;
        default: return false;
        }
    }
    else
    {
        switch (r->freq.scope)
        {
        case 0: arr = _usage->dow; count = 7; break;
        case 1: arr = _usage->hour; count = 24; break;
        case 2: arr = _usage->minute; count = 1440; break;
        default: return false;
        }
    }

    if (r->freq.bucket < 0 || r->freq.bucket >= count)
        return false;

    double val = 0.0;
    if (r->freq.metric == 0)
    {
        val = (double)arr[r->freq.bucket];
    }
    else
    {
        double sum = 0.0;
        for (int i = 0; i < count; i++)
            sum += (double)arr[i];
        val = (sum > 0.0) ? ((double)arr[r->freq.bucket] / sum) : 0.0;
    }

    switch (r->freq.op)
    {
    case 0: return val <= r->freq.value;
    case 1: return val >= r->freq.value;
    case 2: return val <  r->freq.value;
    case 3: return val >  r->freq.value;
    case 4: return fabs(val - r->freq.value) < 1e-9;
    default: return false;
    }
}

static bool _match_class(const relic_rule_t *r, const relic_ctx_t *ctx)
{
    for (uint8_t i = 0; i < r->class_n; i++)
    {
        uint8_t slot = r->cls[i].cls;
        if (slot >= _class_period_count)
            continue;
        int anchor = (r->cls[i].anchor == 0) ? _class_periods[slot][0]
                                             : _class_periods[slot][1];
        int diff = (int)ctx->mod - anchor;
        if (diff > 720) diff -= 1440;
        if (diff < -720) diff += 1440;
        if (diff >= r->cls[i].from && diff <= r->cls[i].to)
            return true;
    }
    return false;
}

static bool _rule_matches(const relic_rule_t *r, const relic_ctx_t *ctx)
{
    if (r->has_dow && !((r->dow_mask >> ctx->dow) & 1u))
        return false;

    if (r->has_hour)
    {
        bool ok = false;
        for (uint8_t i = 0; i < r->hour_n; i++)
        {
            if (_in_half_open((int)ctx->dt.hour, r->hour[i].from, r->hour[i].to))
            {
                ok = true;
                break;
            }
        }
        if (!ok)
            return false;
    }

    if (r->has_minute)
    {
        bool ok = false;
        for (uint8_t i = 0; i < r->minute_n; i++)
        {
            if (_in_half_open((int)ctx->mod, r->minute[i].from, r->minute[i].to))
            {
                ok = true;
                break;
            }
        }
        if (!ok)
            return false;
    }

    if (r->has_class && !_match_class(r, ctx))
        return false;

    if (r->has_wake && !((r->wake_mask >> ctx->wake_kind) & 1u))
        return false;

    if (r->has_app)
    {
        bool ok = false;
        if (ctx->app)
        {
            for (uint8_t i = 0; i < r->app_n; i++)
            {
                if (strcmp(ctx->app, r->apps[i]) == 0)
                {
                    ok = true;
                    break;
                }
            }
        }
        if (!ok)
            return false;
    }

    if (r->has_freq && !_match_freq(r, ctx))
        return false;

    return true;
}

/* Rules: apply -----------------------------------------------*/
static bool _json_array_contains(cJSON *arr, const char *id)
{
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr)
    {
        if (cJSON_IsString(it) && strcmp(it->valuestring, id) == 0)
            return true;
    }
    return false;
}

static bool _order_list_contains(int n, const char *id)
{
    for (int i = 0; i < n; i++)
    {
        if (strcmp(_final_order[i], id) == 0)
            return true;
    }
    return false;
}

static void _apply_app_order(int order_n, int boost_n)
{
    if (!_final_order || (order_n <= 0 && boost_n <= 0))
        return;

    cJSON *cur = cos_config_get_json(COS_CONFIG_KEY_APP_ORDER_ARRAY);
    if (!cur || !cJSON_IsArray(cur))
    {
        if (cur) cJSON_Delete(cur);
        return;
    }
    int n = cJSON_GetArraySize(cur);
    if (n <= 0 || n > RELIC_APP_ORDER_MAX)
    {
        cJSON_Delete(cur);
        return;
    }

    int final_n = 0;
    /* 1. 规则前缀(按规则优先级顺序) */
    for (int i = 0; i < order_n; i++)
    {
        const char *id = _order_scratch[i];
        if (!id[0])
            continue;
        if (!_json_array_contains(cur, id))
            continue;
        if (_order_list_contains(final_n, id))
            continue;
        _copy_str(_final_order[final_n], RELIC_APP_ID_LEN, id);
        final_n++;
    }

    /* 2. 其余按 boost 分数降序(稳定:同分保持原顺序) */
    bool used[RELIC_APP_ORDER_MAX];
    memset(used, 0, sizeof(used));
    for (int i = 0; i < n; i++)
    {
        cJSON *it = cJSON_GetArrayItem(cur, i);
        if (cJSON_IsString(it) && _order_list_contains(final_n, it->valuestring))
            used[i] = true;
    }
    for (;;)
    {
        int best = -1;
        int best_score = 0;
        for (int i = 0; i < n; i++)
        {
            if (used[i])
                continue;
            cJSON *it = cJSON_GetArrayItem(cur, i);
            if (!cJSON_IsString(it))
            {
                used[i] = true;
                continue;
            }
            int score = 0;
            for (int b = 0; b < boost_n; b++)
            {
                if (strcmp(_boost_scratch[b].app, it->valuestring) == 0)
                {
                    score = _boost_scratch[b].delta;
                    break;
                }
            }
            if (best < 0 || score > best_score)
            {
                best = i;
                best_score = score;
            }
        }
        if (best < 0)
            break;
        used[best] = true;
        cJSON *it = cJSON_GetArrayItem(cur, best);
        if (cJSON_IsString(it) && !_order_list_contains(final_n, it->valuestring))
        {
            _copy_str(_final_order[final_n], RELIC_APP_ID_LEN, it->valuestring);
            final_n++;
        }
    }

    /* 3. 与当前顺序比较,无变化不写配置 */
    bool changed = (final_n != n);
    if (!changed)
    {
        for (int i = 0; i < n; i++)
        {
            cJSON *it = cJSON_GetArrayItem(cur, i);
            if (!cJSON_IsString(it) || strcmp(it->valuestring, _final_order[i]) != 0)
            {
                changed = true;
                break;
            }
        }
    }
    cJSON_Delete(cur);

    if (!changed)
    {
        COS_LOG_D("Relic: app_order unchanged");
        return;
    }

    for (int i = 0; i < final_n; i++)
        _final_order_ptrs[i] = _final_order[i];
    cos_result_t r = cos_app_order_rebuild(_final_order_ptrs, (size_t)final_n);
    COS_LOG_I("Relic: app_order rebuilt (%d apps) -> %s",
              final_n, r == COS_OK ? "OK" : "FAILED");
}

static void _apply_rules(void)
{
    if (!_usage || !_order_scratch || !_boost_scratch)
        return;

    relic_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.dt = cos_time_get();
    ctx.dow = (uint8_t)(ctx.dt.day_of_week % 7);
    ctx.mod = (uint16_t)(((ctx.dt.hour % 24) * 60) + (ctx.dt.min % 60));
    ctx.wake_kind = cos_board_relic_get_wake_kind();
    ctx.app = cos_app_list_get_last_launch_app_id();

    uint32_t l2 = 0;
    bool have_l2 = false;
    uint32_t fast = 0, slow = 0, after = 0;
    bool have_fast = false, have_slow = false, have_after = false;
    int order_n = 0;
    int boost_n = 0;

    for (uint8_t oi = 0; oi < _rule_count; oi++)
    {
        const relic_rule_t *r = &_rules[_rule_order[oi]];
        if (!r->enabled)
            continue;
        if (!_rule_matches(r, &ctx))
            continue;

        COS_LOG_D("Relic: rule '%s' matched", r->id);

        if (r->has_l2 && !have_l2)
        {
            l2 = _clamp_u32(r->l2_idle_ms, RELIC_L2_MIN_MS, RELIC_L2_MAX_MS);
            have_l2 = true;
        }
        if (r->has_blockonly)
        {
            if (r->has_fast && !have_fast)
            {
                fast = _clamp_u32(r->fast_ms, RELIC_BLOCK_FAST_MIN_MS, RELIC_BLOCK_FAST_MAX_MS);
                have_fast = true;
            }
            if (r->has_slow && !have_slow)
            {
                slow = _clamp_u32(r->slow_ms, RELIC_BLOCK_SLOW_MIN_MS, RELIC_BLOCK_SLOW_MAX_MS);
                have_slow = true;
            }
            if (r->has_after && !have_after)
            {
                after = _clamp_u32(r->slow_after, RELIC_BLOCK_AFTER_MIN, RELIC_BLOCK_AFTER_MAX);
                have_after = true;
            }
        }
        if (r->has_order)
        {
            for (uint8_t k = 0; k < r->order_n && order_n < RELIC_MAX_ORDER_TOTAL; k++)
            {
                bool dup = false;
                for (int j = 0; j < order_n; j++)
                {
                    if (strcmp(_order_scratch[j], r->order[k]) == 0)
                    {
                        dup = true;
                        break;
                    }
                }
                if (!dup)
                {
                    _copy_str(_order_scratch[order_n], RELIC_APP_ID_LEN, r->order[k]);
                    order_n++;
                }
            }
        }
        if (r->has_boost)
        {
            for (uint8_t k = 0; k < r->boost_n; k++)
            {
                int idx = -1;
                for (int j = 0; j < boost_n; j++)
                {
                    if (strcmp(_boost_scratch[j].app, r->boost[k].app) == 0)
                    {
                        idx = j;
                        break;
                    }
                }
                if (idx < 0)
                {
                    if (boost_n >= RELIC_MAX_BOOST_TOTAL)
                        continue;
                    idx = boost_n++;
                    _copy_str(_boost_scratch[idx].app, RELIC_APP_ID_LEN, r->boost[k].app);
                    _boost_scratch[idx].delta = 0;
                }
                _boost_scratch[idx].delta += r->boost[k].delta;
            }
        }
    }

    /* blockonly 参数总是同步(0 = 板级默认值) */
    cos_board_relic_set_blockonly_params(fast, slow, after);
    _applied_block_fast = fast;
    _applied_block_slow = slow;
    _applied_block_after = after;

    /* L2 自动待机阈值: 省电模式激活时不覆盖(省电策略优先) */
    if (have_l2)
    {
        _applied_l2_idle_ms = l2;
#if !defined(COS_SIMULATOR) || COS_SIMULATOR == 0
        if (!cos_power_save_is_active())
        {
            cos_pm_set_l2_idle_ms(l2);
            COS_LOG_I("Relic: L2 auto-standby idle -> %u ms", (unsigned)l2);
        }
        else
        {
            COS_LOG_I("Relic: power_save active, skip L2 idle apply (%u ms)", (unsigned)l2);
        }
#else
        COS_LOG_I("Relic: L2 auto-standby rule -> %u ms (simulator, not applied)",
                  (unsigned)l2);
#endif
    }

    if (order_n > 0 || boost_n > 0)
        _apply_app_order(order_n, boost_n);

    if (have_fast || have_slow || have_after)
    {
        COS_LOG_I("Relic: blockonly params -> fast=%u ms slow=%u ms slow_after=%u",
                  (unsigned)fast, (unsigned)slow, (unsigned)after);
    }
}

/* Event callbacks --------------------------------------------*/
static void _finalize_current_app(void)
{
    if (!_current_app_active)
        return;
    _current_app_active = false;
    uint32_t now = cos_tick_get();
    uint32_t elapsed_ms = now - _current_app_start_ms;
    uint32_t secs = elapsed_ms / 1000u;
    if (secs > 0 && _usage)
    {
        relic_app_stat_t *a = _usage_find_app(_current_app, false);
        if (a)
        {
            a->seconds += secs;
            _usage->total_seconds += secs;
            _dirty = true;
        }
    }
    _current_app[0] = '\0';
}

static void _activity_switched_cb(cos_event_t *e)
{
    (void)e;
    if (!_initialized)
        return;
    cos_activity_t *cur = cos_activity_get_current();
    cos_activity_type_t t = cos_activity_get_type(cur);
    if (t != COS_ACTIVITY_TYPE_APP && t != COS_ACTIVITY_TYPE_INPUT_PAGE)
    {
        _finalize_current_app();
        cos_service_relic_flush();
    }
}

static void _system_sleep_cb(cos_event_t *e)
{
    (void)e;
    if (!_initialized)
        return;
    _finalize_current_app();
    cos_service_relic_flush();
}

static void _display_on_cb(cos_event_t *e)
{
    (void)e;
    if (!_initialized || _current_app_active)
        return;
    cos_activity_t *cur = cos_activity_get_current();
    cos_activity_type_t t = cos_activity_get_type(cur);
    if (t == COS_ACTIVITY_TYPE_APP || t == COS_ACTIVITY_TYPE_INPUT_PAGE)
    {
        const char *id = cos_app_list_get_last_launch_app_id();
        if (id && id[0])
        {
            _copy_str(_current_app, sizeof(_current_app), id);
            _current_app_start_ms = cos_tick_get();
            _current_app_active = true;
        }
    }
}

static void _flush_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (_dirty)
        cos_service_relic_flush();
}

/* Public API -------------------------------------------------*/
void cos_service_relic_init(void)
{
    if (_initialized)
        return;

    _usage = (relic_usage_t *)mem_mgr_calloc(1, sizeof(relic_usage_t));
    _rules = (relic_rule_t *)mem_mgr_calloc(RELIC_MAX_RULES, sizeof(relic_rule_t));
    _order_scratch = (char (*)[RELIC_APP_ID_LEN])mem_mgr_calloc(RELIC_MAX_ORDER_TOTAL, RELIC_APP_ID_LEN);
    _boost_scratch = (relic_boost_t *)mem_mgr_calloc(RELIC_MAX_BOOST_TOTAL, sizeof(relic_boost_t));
    _final_order = (char (*)[RELIC_APP_ID_LEN])mem_mgr_calloc(RELIC_APP_ORDER_MAX, RELIC_APP_ID_LEN);
    if (!_usage || !_rules || !_order_scratch || !_boost_scratch || !_final_order)
    {
        COS_LOG_E("Relic: allocation failed");
        return;
    }

    _class_periods_reset_defaults();

    /* 1. 加载 SD 上的使用记录 */
    _usage_load();

    /* 2. 排空 blockonly 阶段写入 RTC 的唤醒事件 */
    uint32_t drained = 0;
    bool saw_app = false;
    cos_relic_wake_event_t evs[16];
    for (;;)
    {
        uint32_t n = cos_board_relic_drain_rtc_events(evs, 16);
        if (n == 0)
            break;
        for (uint32_t i = 0; i < n; i++)
        {
            _usage_record_wake_event(&evs[i]);
            if (evs[i].kind == COS_RELIC_WAKE_APP)
                saw_app = true;
            drained++;
        }
        if (n < 16)
            break;
    }
    uint8_t wk = cos_board_relic_get_wake_kind();
    if (wk == COS_RELIC_WAKE_APP || saw_app)
        _pending_wake_app = true;

    /* 3. 有变化才落盘 */
    if (_dirty)
        _usage_save();

    /* 4. 订阅事件 */
    cos_event_subscribe(COS_EVENT_ACTIVITY_SCREEN_SWITCHED, _activity_switched_cb, NULL);
    cos_event_subscribe(COS_EVENT_SYSTEM_SLEEP, _system_sleep_cb, NULL);
    cos_event_subscribe(COS_EVENT_SYSTEM_DISPLAY_ON, _display_on_cb, NULL);

    /* 5. 读取 extern.json 并应用规则(仅启动时加载) */
    _rules_load();
    _apply_rules();

    /* 6. 周期落盘 */
    _flush_timer = lv_timer_create(_flush_timer_cb, RELIC_FLUSH_INTERVAL_MS, NULL);

    _initialized = true;
    COS_LOG_I("Relic: init done (drained=%u, rules=%u, wake_kind=%u)",
              (unsigned)drained, (unsigned)_rule_count, (unsigned)wk);
}

void cos_service_relic_on_app_launch(const char *app_id)
{
    if (!_initialized || !_usage || !app_id || !app_id[0])
        return;

    _finalize_current_app();
    _usage_record_launch(app_id);

    _copy_str(_current_app, sizeof(_current_app), app_id);
    _current_app_start_ms = cos_tick_get();
    _current_app_active = true;
}

void cos_service_relic_flush(void)
{
    if (_usage && _dirty)
        _usage_save();
}

bool cos_service_relic_reload(void)
{
    if (!_initialized || !_rules)
        return false;
    _rules_load();
    _apply_rules();
    return _rules_loaded;
}

void cos_service_relic_get_status(cos_relic_status_t *out)
{
    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    out->rules_loaded = _rules_loaded;
    out->rule_count = _rule_count;
    uint32_t enabled = 0;
    for (uint8_t i = 0; i < _rule_count; i++)
    {
        if (_rules[i].enabled)
            enabled++;
    }
    out->enabled_rule_count = enabled;
    out->l2_idle_ms = _applied_l2_idle_ms;
    out->blockonly_fast_ms = _applied_block_fast;
    out->blockonly_slow_ms = _applied_block_slow;
    out->blockonly_slow_after = _applied_block_after;
    if (_usage)
    {
        out->app_count = _usage->app_count;
        out->total_launches = _usage->launches;
        out->total_seconds = _usage->total_seconds;
        out->wake_glance = _usage->wake_glance;
        out->wake_app = _usage->wake_app;
    }
}

void cos_service_relic_reset_usage(void)
{
    if (!_usage)
        return;
    memset(_usage, 0, sizeof(*_usage));
    _dirty = true;
    _usage_save();
    COS_LOG_I("Relic: usage reset");
}

/* Board hooks: weak defaults ---------------------------------*/
COS_WEAK uint32_t cos_board_relic_drain_rtc_events(cos_relic_wake_event_t *out,
                                                   uint32_t max_events)
{
    (void)out;
    (void)max_events;
    return 0;
}

COS_WEAK void cos_board_relic_set_blockonly_params(uint32_t fast_ms, uint32_t slow_ms,
                                                   uint32_t slow_after_wakes)
{
    (void)fast_ms;
    (void)slow_ms;
    (void)slow_after_wakes;
}

COS_WEAK uint8_t cos_board_relic_get_wake_kind(void)
{
    return COS_RELIC_WAKE_MANUAL;
}
