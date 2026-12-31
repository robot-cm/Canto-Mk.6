/**
 * @file cos_net_wifi.c
 * @brief Wi-Fi service implementation (Core system service)
 *
 * Platform-independent service logic. The radio backend is emulated on the
 * simulator (scan returns a fixed AP list, connect always succeeds and yields
 * a fake IP). On real hardware, replace the marked SIM sections with the
 * ESP-IDF Wi-Fi stack (esp_wifi_*) — the public API must stay identical.
 */

#include "cos_net_wifi.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "cos_log.h"
#include "cos_mem.h"
#include "cos_service_config.h"
#include "cos_service_time.h"
#include "cos_port.h" /* cos_fs_* file API (SD card) */
#include "cos_port_critical.h"
#if !COS_SIMULATOR
#include "cos_net_wifi_esp32.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#endif

/* Macros and Definitions -------------------------------------*/
#define COS_WIFI_LOG_TAG "NetWifi"

/* Variables --------------------------------------------------*/
typedef struct
{
    bool            initialized;
    bool            enabled;
    cos_wifi_state_t state;
    char            ssid[COS_NET_WIFI_SSID_MAX + 1];
    char            password[COS_NET_WIFI_PASS_MAX + 1];
    bool            auto_connect;
    char            ip[COS_NET_WIFI_IP_MAX];
    int8_t          rssi;
} cos_wifi_t;

static cos_wifi_t g_wifi = {0};

/* 异步 scan 结果缓存:worker 后台执行 esp_wifi_scan 后写入,
 * UI 线程通过 cos_net_wifi_scan_take() 无阻塞读取。 */
static cos_wifi_ap_t  s_scan_cache[COS_NET_WIFI_SCAN_MAX];
static uint32_t       s_scan_count = 0;
static volatile bool  s_scan_busy  = false;

/* Shared state (g_wifi / scan cache / history file) is touched by both the
 * LVGL/UI task and the Wi-Fi worker task, so short critical sections guard
 * every read-modify-write of that state. SD I/O and blocking radio calls are
 * always performed outside the critical section. */
static void _wifi_copy_str(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, dst_size - 1);
    dst[dst_size - 1] = '\0';
}

static cos_wifi_state_t _wifi_get_state(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    cos_wifi_state_t s = g_wifi.state;
    cos_critical_leave(c);
    return s;
}

static void _wifi_set_state(cos_wifi_state_t st)
{
    cos_critical_ctx_t c = cos_critical_enter();
    g_wifi.state = st;
    cos_critical_leave(c);
}

/* Serialize history-file read-modify-write between UI and worker tasks. */
static volatile bool s_hist_busy = false;

static bool _wifi_hist_acquire(void)
{
    for (int i = 0; i < 2000; i++)
    {
        cos_critical_ctx_t c = cos_critical_enter();
        if (!s_hist_busy)
        {
            s_hist_busy = true;
            cos_critical_leave(c);
            return true;
        }
        cos_critical_leave(c);
        cos_delay(1);
    }
    return false;
}

static void _wifi_hist_release(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    s_hist_busy = false;
    cos_critical_leave(c);
}

/* Static simulated AP table (simulator only) */
#if COS_SIMULATOR
static const cos_wifi_ap_t s_sim_aps[] = {
    { "CantoMk6_AP",   -38, 1,  COS_WIFI_AUTH_OPEN },
    { "XIAO-Lab",      -45, 1,  COS_WIFI_AUTH_WPA3 },
    { "HomeMesh_2.4G", -62, 6,  COS_WIFI_AUTH_WPA  },
    { "StarbucksWiFi", -55, 3,  COS_WIFI_AUTH_OPEN },
    { "CMCC-Test",     -70, 11, COS_WIFI_AUTH_WPA  },
    { "Office-Guest",  -66, 9,  COS_WIFI_AUTH_OPEN },
};
#endif /* COS_SIMULATOR */

/* Function Implementations -----------------------------------*/
static void _load_config(void)
{
    g_wifi.enabled = (bool)cos_config_get_bool(COS_NET_WIFI_KEY_ENABLED, false);
    g_wifi.auto_connect = (bool)cos_config_get_bool(COS_NET_WIFI_KEY_AUTO, false);

    char *ssid = cos_config_get_string(COS_NET_WIFI_KEY_SSID, "");
    if (ssid)
    {
        strncpy(g_wifi.ssid, ssid, COS_NET_WIFI_SSID_MAX);
        g_wifi.ssid[COS_NET_WIFI_SSID_MAX] = '\0';
        cos_free(ssid);
    }
    /* password is intentionally NOT loaded into RAM at init for privacy;
     * it is fetched only when connecting. */
}

void cos_net_wifi_init(void)
{
    if (g_wifi.initialized)
        return;
    memset(&g_wifi, 0, sizeof(g_wifi));
    g_wifi.state = COS_WIFI_DISABLED;
    _load_config();
    if (g_wifi.enabled)
        g_wifi.state = COS_WIFI_IDLE;
    g_wifi.initialized = true;

    COS_LOG_I("[%s] init: enabled=%d auto_connect=%d ssid=\"%s\"",
              COS_WIFI_LOG_TAG, g_wifi.enabled, g_wifi.auto_connect,
              g_wifi.ssid[0] ? g_wifi.ssid : "");
}

const char *cos_net_wifi_state_str(cos_wifi_state_t s)
{
    switch (s)
    {
    case COS_WIFI_DISABLED:    return "disabled";
    case COS_WIFI_IDLE:        return "idle";
    case COS_WIFI_SCANNING:    return "scanning";
    case COS_WIFI_CONNECTING:  return "connecting";
    case COS_WIFI_CONNECTED:   return "connected";
    case COS_WIFI_DISCONNECTED:return "disconnected";
    case COS_WIFI_ERROR:       return "error";
    default:                   return "unknown";
    }
}

cos_wifi_state_t cos_net_wifi_state(void) { return _wifi_get_state(); }

bool cos_net_wifi_is_enabled(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    bool v = g_wifi.enabled;
    cos_critical_leave(c);
    return v;
}

cos_result_t cos_net_wifi_set_enabled(bool enabled)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    COS_LOG_D("wifi set_enabled: enabled=%d", enabled);

#if !COS_SIMULATOR
    /* A service flag alone does not save power: esp_wifi_start() keeps the
     * radio and an APB-frequency PM lock active. Start/stop the real driver
     * here while keeping its netif allocation for a safe later restart. */
    esp_err_t radio_ret = enabled ? cos_net_wifi_esp32_init()
                                  : cos_net_wifi_esp32_stop();
    if (radio_ret != ESP_OK)
    {
        COS_LOG_E("wifi radio %s failed: %d", enabled ? "start" : "stop",
                  (int)radio_ret);
        return COS_ERR_NET_SCAN;
    }
#endif

    cos_critical_ctx_t c = cos_critical_enter();
    g_wifi.enabled = enabled;
    g_wifi.state = enabled ? COS_WIFI_IDLE : COS_WIFI_DISABLED;
    if (!enabled)
    {
        g_wifi.ip[0] = '\0';
        g_wifi.rssi = 0;
    }
    cos_critical_leave(c);
    return cos_config_set_bool(COS_NET_WIFI_KEY_ENABLED, enabled);
}

cos_result_t cos_net_wifi_set_credentials(const char *ssid, const char *password)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    cos_critical_ctx_t c = cos_critical_enter();
    if (ssid)
    {
        _wifi_copy_str(g_wifi.ssid, sizeof(g_wifi.ssid), ssid);
    }
    if (password)
    {
        _wifi_copy_str(g_wifi.password, sizeof(g_wifi.password), password);
    }
    cos_critical_leave(c);
    return COS_OK;
}

cos_result_t cos_net_wifi_save(void)
{
    bool enabled;
    bool auto_connect;
    char ssid[COS_NET_WIFI_SSID_MAX + 1];
    char password[COS_NET_WIFI_PASS_MAX + 1];

    cos_critical_ctx_t c = cos_critical_enter();
    enabled = g_wifi.enabled;
    auto_connect = g_wifi.auto_connect;
    _wifi_copy_str(ssid, sizeof(ssid), g_wifi.ssid);
    _wifi_copy_str(password, sizeof(password), g_wifi.password);
    cos_critical_leave(c);

    cos_result_t r = cos_config_set_bool(COS_NET_WIFI_KEY_ENABLED, enabled);
    if (r == COS_OK) r = cos_config_set_bool(COS_NET_WIFI_KEY_AUTO, auto_connect);
    if (r == COS_OK) r = cos_config_set_string(COS_NET_WIFI_KEY_SSID, ssid);
    /* password persisted via silent setter so it never appears in plaintext logs */
    if (r == COS_OK) r = cos_config_set_string_silent(COS_NET_WIFI_KEY_PASSWORD, password);
    return r;
}

cos_result_t cos_net_wifi_scan(cos_wifi_ap_t *out_aps,
                               uint32_t max_aps, uint32_t *out_count)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    cos_critical_ctx_t c = cos_critical_enter();
    bool enabled = g_wifi.enabled;
    cos_critical_leave(c);
    if (!enabled)
        return COS_ERR_NET_NOT_CONNECTED; /* radio off */
    if (!out_aps || !out_count || max_aps == 0)
        return COS_ERR_VAR_NULL;

    _wifi_set_state(COS_WIFI_SCANNING);

#if COS_SIMULATOR
    /* ---- SIM backend: return the fixed AP table (simulator only) ---- */
    uint32_t n = 0;
    uint32_t total = sizeof(s_sim_aps) / sizeof(s_sim_aps[0]);
    for (uint32_t i = 0; i < total && n < max_aps; i++)
    {
        out_aps[n] = s_sim_aps[i];
        n++;
    }
    *out_count = n;
#else
    /* ---- Real backend: ESP-IDF esp_wifi_* active scan ---- */
    if (cos_net_wifi_esp32_init() != ESP_OK)
    {
        _wifi_set_state(COS_WIFI_ERROR);
        return COS_ERR_NET_SCAN;
    }
    uint32_t n = 0;
    esp_err_t r = cos_net_wifi_esp32_scan(out_aps, max_aps, &n);
    *out_count = n;
    if (r != ESP_OK)
    {
        _wifi_set_state(COS_WIFI_ERROR);
        return COS_ERR_NET_SCAN;
    }
#endif /* COS_SIMULATOR */

    _wifi_set_state(enabled ? COS_WIFI_IDLE : COS_WIFI_DISABLED);
    return COS_OK;
}

cos_result_t cos_net_wifi_connect(const char *ssid, const char *password)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();

    /* Snapshot credentials/state atomically so a concurrent UI update can
     * never be observed half-written by the worker task. */
    char use_ssid[COS_NET_WIFI_SSID_MAX + 1];
    char use_pwd[COS_NET_WIFI_PASS_MAX + 1];
    cos_critical_ctx_t c = cos_critical_enter();
    bool enabled = g_wifi.enabled;
    if (ssid)
        _wifi_copy_str(use_ssid, sizeof(use_ssid), ssid);
    else
        _wifi_copy_str(use_ssid, sizeof(use_ssid), g_wifi.ssid);
    if (password)
        _wifi_copy_str(use_pwd, sizeof(use_pwd), password);
    else
        _wifi_copy_str(use_pwd, sizeof(use_pwd), g_wifi.password);
    cos_critical_leave(c);

    if (!enabled)
        return COS_ERR_NET_NOT_CONNECTED;
    if (use_ssid[0] == '\0')
        return COS_ERR_NET_NO_SSID;

    c = cos_critical_enter();
    if (password)
    {
        _wifi_copy_str(g_wifi.password, sizeof(g_wifi.password), use_pwd);
    }
    g_wifi.state = COS_WIFI_CONNECTING;
    cos_critical_leave(c);

    int8_t conn_rssi = 0;

#if COS_SIMULATOR
    /* ---- SIM backend: always succeed, assign a deterministic fake IP ---- */
    conn_rssi = -48;
    c = cos_critical_enter();
    _wifi_copy_str(g_wifi.ssid, sizeof(g_wifi.ssid), use_ssid);
    _wifi_copy_str(g_wifi.ip, sizeof(g_wifi.ip), "192.168.1.42");
    g_wifi.rssi = conn_rssi;
    cos_critical_leave(c);
    /* --------------------------------------------------------------------- */
#else
    /* ---- Real backend: ESP-IDF connect + wait for GOT_IP (blocking) ---- */
    if (cos_net_wifi_esp32_init() != ESP_OK)
    {
        _wifi_set_state(COS_WIFI_ERROR);
        return COS_ERR_NET_SCAN;
    }
    char ip_buf[COS_NET_WIFI_IP_MAX] = "";
    int8_t rssi = 0;
    if (cos_net_wifi_esp32_connect(use_ssid, use_pwd,
                                   ip_buf, sizeof(ip_buf), &rssi) != ESP_OK)
    {
        _wifi_set_state(COS_WIFI_ERROR);
        return COS_ERR_NET_SCAN;
    }
    conn_rssi = rssi;
    c = cos_critical_enter();
    _wifi_copy_str(g_wifi.ssid, sizeof(g_wifi.ssid), use_ssid);
    _wifi_copy_str(g_wifi.ip, sizeof(g_wifi.ip), ip_buf);
    g_wifi.rssi = rssi;
    cos_critical_leave(c);
    /* --------------------------------------------------------------------- */
#endif /* COS_SIMULATOR */

    _wifi_set_state(COS_WIFI_CONNECTED);
    /* 任何成功的连接都写入 SD 记忆(无 SD 则内部忽略) */
    cos_net_wifi_save_history(use_ssid, conn_rssi, use_pwd);
    /* 联网后立即尝试 SNTP 校时(时间服务内部防抖/成功后自动停止) */
    cos_time_ntp_sync_start();
    return COS_OK;
}

cos_result_t cos_net_wifi_disconnect(void)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
#if !COS_SIMULATOR
    cos_net_wifi_esp32_init();          /* idempotent */
    cos_net_wifi_esp32_disconnect();
#endif /* !COS_SIMULATOR */
    cos_critical_ctx_t c = cos_critical_enter();
    g_wifi.ip[0] = '\0';
    g_wifi.rssi = 0;
    g_wifi.state = g_wifi.enabled ? COS_WIFI_DISCONNECTED : COS_WIFI_DISABLED;
    cos_critical_leave(c);
    return COS_OK;
}

cos_result_t cos_net_wifi_get_ip(char *buf, size_t buflen)
{
    if (!buf || buflen == 0)
        return COS_ERR_VAR_NULL;
    char ip[COS_NET_WIFI_IP_MAX];
    cos_critical_ctx_t c = cos_critical_enter();
    bool connected = (g_wifi.state == COS_WIFI_CONNECTED);
    if (connected)
        _wifi_copy_str(ip, sizeof(ip), g_wifi.ip);
    cos_critical_leave(c);
    if (!connected)
        return COS_ERR_NET_NOT_CONNECTED;
    _wifi_copy_str(buf, buflen, ip);
    return COS_OK;
}

int8_t cos_net_wifi_rssi(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    int8_t rssi = (g_wifi.state == COS_WIFI_CONNECTED) ? g_wifi.rssi : 0;
    cos_critical_leave(c);
    return rssi;
}

const char *cos_net_wifi_connected_ssid(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    bool connected = (g_wifi.state == COS_WIFI_CONNECTED);
    cos_critical_leave(c);
    return connected ? g_wifi.ssid : "";
}

/* ═══════════════ 用户需求 2026-08: AP 连接记忆(SD /history/wifi) ═══════════════ */
#define _WIFI_HISTORY_DIR  "/history/wifi"
#define _WIFI_HISTORY_FILE "/history/wifi/history.txt"
#define _WIFI_HISTORY_MAX  32               /* 最多记忆的 AP 数(超出滚动覆盖最早) */
#define _WIFI_LINE_MAX     (COS_NET_WIFI_SSID_MAX + COS_NET_WIFI_PASS_MAX * 2 + 32)

typedef struct
{
    char   ssid[COS_NET_WIFI_SSID_MAX + 1];
    int8_t rssi;   /* 最近一次连接时的信号强度(dBm) */
    char   password[COS_NET_WIFI_PASS_MAX + 1];
} _wifi_mem_t;

/* Obfuscate a Wi-Fi password for at-rest storage in the history file so it is
 * no longer kept as plaintext. Format: "~" + hex(byte ^ key[i]). */
static void _wifi_pwd_encode(const char *pwd, char *out, size_t out_size)
{
    static const char hex[] = "0123456789abcdef";
    size_t len = pwd ? strlen(pwd) : 0;
    if (len > COS_NET_WIFI_PASS_MAX)
        len = COS_NET_WIFI_PASS_MAX;
    if (out_size < 2)
        return;
    out[0] = '~';
    size_t o = 1;
    for (size_t i = 0; i < len && o + 2 < out_size; i++)
    {
        uint8_t v = (uint8_t)pwd[i] ^ (uint8_t)(0x5Au + (i * 0x3Du));
        out[o++] = hex[v >> 4];
        out[o++] = hex[v & 0x0F];
    }
    out[o] = '\0';
}

static int _wifi_hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode "~<hex>" into plaintext; legacy plaintext entries are copied as-is. */
static void _wifi_pwd_decode(const char *stored, char *out, size_t out_size)
{
    if (!stored || !out || out_size == 0)
        return;
    if (stored[0] != '~')
    {
        _wifi_copy_str(out, out_size, stored);
        return;
    }
    /* Only treat as encoded when the payload is well-formed even-length hex;
       otherwise it is a legacy plaintext password that happens to start '~'. */
    size_t hex_len = strlen(stored + 1);
    bool valid_hex = (hex_len > 0 && (hex_len % 2) == 0);
    for (size_t i = 0; valid_hex && i < hex_len; i++)
    {
        if (_wifi_hex_val(stored[1 + i]) < 0)
            valid_hex = false;
    }
    if (!valid_hex)
    {
        _wifi_copy_str(out, out_size, stored);
        return;
    }
    size_t o = 0;
    const char *p = stored + 1;
    while (p[0] && p[1] && o + 1 < out_size)
    {
        int hi = _wifi_hex_val(p[0]);
        int lo = _wifi_hex_val(p[1]);
        if (hi < 0 || lo < 0)
            break;
        uint8_t v = (uint8_t)((hi << 4) | lo) ^ (uint8_t)(0x5Au + (o * 0x3Du));
        out[o++] = (char)v;
        p += 2;
    }
    out[o] = '\0';
}

/* 读取记忆文件,每行 "ssid|rssi|password",返回条目数 */
static int _wifi_history_load(_wifi_mem_t *out, int max)
{
    cos_file_t f = cos_fs_open_read(_WIFI_HISTORY_FILE);
    if (!f)
        return 0;
    int n = 0;
    char line[_WIFI_LINE_MAX];
    int in = 0;
    line[0] = '\0';
    for (;;)
    {
        char c;
        if (cos_fs_read(f, &c, 1) != 1)
            break;
        if (c == '\n')
        {
            line[in] = '\0';
            if (line[0] && n < max)
            {
                char *p1 = line;
                char *p2 = strchr(p1, '|');
                if (p2)
                {
                    *p2 = '\0';
                    char *p3 = strchr(p2 + 1, '|');
                    if (p3)
                    {
                        *p3 = '\0';
                        _wifi_copy_str(out[n].ssid, sizeof(out[n].ssid), p1);
                        out[n].rssi = (int8_t)atoi(p2 + 1);
                        _wifi_pwd_decode(p3 + 1, out[n].password, sizeof(out[n].password));
                        n++;
                    }
                }
            }
            in = 0;
            line[0] = '\0';
        }
        else if (in < (int)sizeof(line) - 1)
        {
            line[in++] = c;
        }
    }
    cos_fs_close(f);
    return n;
}

static void _wifi_history_store(const _wifi_mem_t *items, int n)
{
    cos_fs_mkdir(_WIFI_HISTORY_DIR); /* 无 SD 卡时失败,忽略保存 */
    cos_file_t f = cos_fs_open_write(_WIFI_HISTORY_FILE);
    if (!f)
    {
        COS_LOG_W("[%s] wifi history ignored (no SD / write fail)", COS_WIFI_LOG_TAG);
        return;
    }
    for (int i = 0; i < n; i++)
    {
        char line[_WIFI_LINE_MAX];
        char pwd_enc[COS_NET_WIFI_PASS_MAX * 2 + 2];
        _wifi_pwd_encode(items[i].password, pwd_enc, sizeof(pwd_enc));
        int len = snprintf(line, sizeof(line), "%s|%d|%s\n",
                           items[i].ssid, (int)items[i].rssi, pwd_enc);
        if (len > 0)
        {
            if ((size_t)len >= sizeof(line))
                len = (int)sizeof(line) - 1;
            cos_fs_write(f, line, (size_t)len);
        }
    }
    cos_fs_close(f);
    COS_LOG_I("[%s] wifi history saved: %d AP(s) -> %s", COS_WIFI_LOG_TAG, n, _WIFI_HISTORY_FILE);
}

cos_result_t cos_net_wifi_save_history(const char *ssid, int8_t rssi, const char *password)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    if (!ssid || ssid[0] == '\0')
        return COS_ERR_VAR_NULL;

    if (!_wifi_hist_acquire())
    {
        COS_LOG_W("[%s] wifi history busy, skip save", COS_WIFI_LOG_TAG);
        return COS_ERR_BUSY;
    }

    cos_result_t ret = COS_OK;
    _wifi_mem_t items[_WIFI_HISTORY_MAX];
    int n = _wifi_history_load(items, _WIFI_HISTORY_MAX);
    bool matched = false;

    for (int i = 0; i < n; i++)
    {
        if (strcmp(items[i].ssid, ssid) == 0)
        {
            items[i].rssi = rssi;
            if (password && password[0])
            {
                _wifi_copy_str(items[i].password, sizeof(items[i].password), password);
            }
            _wifi_history_store(items, n);
            matched = true;
            break;
        }
    }
    if (!matched)
    {
        if (n < _WIFI_HISTORY_MAX)
        {
            _wifi_copy_str(items[n].ssid, sizeof(items[n].ssid), ssid);
            items[n].rssi = rssi;
            items[n].password[0] = '\0';
            if (password)
            {
                _wifi_copy_str(items[n].password, sizeof(items[n].password), password);
            }
            _wifi_history_store(items, n + 1);
        }
        else
        {
            /* 记忆已满:滚动覆盖最早一条 */
            for (int i = 1; i < _WIFI_HISTORY_MAX; i++)
                items[i - 1] = items[i];
            _wifi_copy_str(items[_WIFI_HISTORY_MAX - 1].ssid,
                           sizeof(items[_WIFI_HISTORY_MAX - 1].ssid), ssid);
            items[_WIFI_HISTORY_MAX - 1].rssi = rssi;
            items[_WIFI_HISTORY_MAX - 1].password[0] = '\0';
            if (password)
            {
                _wifi_copy_str(items[_WIFI_HISTORY_MAX - 1].password,
                               sizeof(items[_WIFI_HISTORY_MAX - 1].password), password);
            }
            _wifi_history_store(items, _WIFI_HISTORY_MAX);
        }
    }
    _wifi_hist_release();

    COS_LOG_I("[%s] wifi history updated: %s (rssi=%d)", COS_WIFI_LOG_TAG, ssid, (int)rssi);
    return ret;
}

/* 同步执行"扫描+连接记忆 AP"。可能阻塞数秒(esp_wifi_scan/connect 阻塞),
 * 必须运行在后台 worker task,禁止在 LVGL/UI 线程调用(见 cos_port.h)。
 * 注意:aps/items 必须 static(worker 栈仅 8KB,栈上 4KB 数组会溢出→WDT 复位);
 *       worker 单命令串行执行,无并发访问问题。 */
static cos_result_t _wifi_connect_from_history_sync(void)
{
    static cos_wifi_ap_t aps[COS_NET_WIFI_SCAN_MAX];
    static _wifi_mem_t   items[_WIFI_HISTORY_MAX];
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    if (!g_wifi.enabled)
        return COS_ERR_NET_NOT_CONNECTED;

    /* 1. 扫描当前可见 AP */
    uint32_t n_aps = 0;
    if (cos_net_wifi_scan(aps, COS_NET_WIFI_SCAN_MAX, &n_aps) != COS_OK || n_aps == 0)
        return COS_ERR_NET_SCAN;

    /* 2. 加载记忆 */
    if (!_wifi_hist_acquire())
        return COS_ERR_BUSY;
    int n_mem = _wifi_history_load(items, _WIFI_HISTORY_MAX);
    _wifi_hist_release();
    if (n_mem == 0)
        return COS_ERR_NET_NO_SSID; /* 无记忆 */

    /* 3. 在可见 AP 中挑选"记忆中信号最强"的候选 */
    const char *best_ssid = NULL;
    const char *best_pwd = NULL;
    int8_t best_rssi = INT8_MIN;
    for (uint32_t i = 0; i < n_aps; i++)
    {
        for (int j = 0; j < n_mem; j++)
        {
            if (strcmp(aps[i].ssid, items[j].ssid) == 0 && items[j].rssi > best_rssi)
            {
                best_rssi = items[j].rssi;
                best_ssid = items[j].ssid;
                best_pwd = items[j].password;
            }
        }
    }
    if (!best_ssid)
        return COS_ERR_NET_NO_SSID; /* 记忆中的 AP 都不可见 */

    /* 4. 连接;成功后用本次扫描 rssi 刷新记忆 */
    cos_result_t r = cos_net_wifi_connect(best_ssid, best_pwd);
    if (r == COS_OK)
    {
        for (uint32_t i = 0; i < n_aps; i++)
        {
            if (strcmp(aps[i].ssid, best_ssid) == 0)
            {
                cos_net_wifi_save_history(best_ssid, aps[i].rssi, best_pwd);
                break;
            }
        }
        COS_LOG_I("[%s] auto-connected from history: %s", COS_WIFI_LOG_TAG, best_ssid);
    }
    return r;
}

#if !COS_SIMULATOR
/* ═══════════════════════════════════════════════════════════════
 *  WiFi 后台 worker
 *  阻塞的 esp_wifi_scan/connect(最长 15s)绝不能跑在 LVGL/UI 线程,
 *  否则屏幕冻结、心跳停止(与 BT 的 cos_bt_init task 同理)。
 *  服务层 API 只向队列投递命令,立即返回;worker 在后台低优先级执行。
 * ═══════════════════════════════════════════════════════════════ */
typedef enum
{
    COS_WIFI_CMD_CONNECT_HISTORY = 1,
    COS_WIFI_CMD_DISCONNECT,
    COS_WIFI_CMD_SCAN,
    COS_WIFI_CMD_CONNECT,
} cos_wifi_cmd_t;

static QueueHandle_t s_wifi_q = NULL;

/* 后台执行阻塞扫描,结果缓存到 s_scan_cache(UI 线程可无阻塞取回)。
 * aps 用 static:worker 栈仅 8KB,勿放 640B 数组进栈(worker 串行,无并发问题)。 */
static void _wifi_scan_to_cache(void)
{
    static cos_wifi_ap_t aps[COS_NET_WIFI_SCAN_MAX];
    uint32_t n = 0;
    cos_result_t r = cos_net_wifi_scan(aps, COS_NET_WIFI_SCAN_MAX, &n);
    cos_critical_ctx_t c = cos_critical_enter();
    if (r == COS_OK && n > 0)
    {
        uint32_t keep = n > COS_NET_WIFI_SCAN_MAX ? COS_NET_WIFI_SCAN_MAX : n;
        memcpy(s_scan_cache, aps, keep * sizeof(cos_wifi_ap_t));
        s_scan_count = keep;
    }
    else
    {
        s_scan_count = 0;
    }
    s_scan_busy = false;
    cos_critical_leave(c);
}

static void _wifi_worker(void *arg)
{
    (void)arg;
    cos_wifi_cmd_t cmd;
    for (;;)
    {
        if (xQueueReceive(s_wifi_q, &cmd, portMAX_DELAY) != pdTRUE)
            continue;
        switch (cmd)
        {
        case COS_WIFI_CMD_CONNECT_HISTORY:
            COS_LOG_I("[%s] worker: connect_from_history start", COS_WIFI_LOG_TAG);
            _wifi_connect_from_history_sync();
            COS_LOG_I("[%s] worker: connect_from_history done (state=%d)",
                      COS_WIFI_LOG_TAG, (int)_wifi_get_state());
            break;
        case COS_WIFI_CMD_DISCONNECT:
            COS_LOG_I("[%s] worker: disconnect", COS_WIFI_LOG_TAG);
            cos_net_wifi_disconnect();
            break;
        case COS_WIFI_CMD_SCAN:
            COS_LOG_I("[%s] worker: scan start", COS_WIFI_LOG_TAG);
            _wifi_scan_to_cache();
            COS_LOG_I("[%s] worker: scan done (%u AP, state=%d)",
                      COS_WIFI_LOG_TAG, (unsigned)s_scan_count, (int)_wifi_get_state());
            break;
        case COS_WIFI_CMD_CONNECT:
        {
            char log_ssid[COS_NET_WIFI_SSID_MAX + 1];
            cos_critical_ctx_t c = cos_critical_enter();
            _wifi_copy_str(log_ssid, sizeof(log_ssid), g_wifi.ssid);
            cos_critical_leave(c);
            COS_LOG_I("[%s] worker: connect (ssid=%s)", COS_WIFI_LOG_TAG,
                      log_ssid[0] ? log_ssid : "");
            cos_net_wifi_connect(NULL, NULL);   /* 用 g_wifi 中已缓存的凭据 */
            COS_LOG_I("[%s] worker: connect done (state=%d)",
                      COS_WIFI_LOG_TAG, (int)_wifi_get_state());
            break;
        }
        default:
            break;
        }
    }
}

static void _wifi_ensure_worker(void)
{
    if (s_wifi_q)
        return;
    s_wifi_q = xQueueCreate(4, sizeof(cos_wifi_cmd_t));
    if (!s_wifi_q)
        return;
    /* 低优先级(1);栈 8KB 走内部 RAM(含 esp_wifi 调用链)。
     * 之前 4KB 栈装不下 4KB 数组 → 溢出 → TG1WDT 复位。 */
    if (xTaskCreatePinnedToCore(_wifi_worker, "wifi_wk", 8192, NULL, 1, NULL, 1) != pdPASS)
    {
        vQueueDelete(s_wifi_q);
        s_wifi_q = NULL;
    }
}
#endif /* !COS_SIMULATOR */

cos_result_t cos_net_wifi_connect_from_history(void)
{
#if COS_SIMULATOR
    /* 模拟器:无真实射频,直接同步执行(UI 线程无阻塞问题) */
    return _wifi_connect_from_history_sync();
#else
    /* 真实硬件:投递到后台 worker,立即返回,不阻塞 UI 线程 */
    _wifi_ensure_worker();
    if (!s_wifi_q)
        return COS_ERR_BUSY;
    cos_wifi_cmd_t cmd = COS_WIFI_CMD_CONNECT_HISTORY;
    if (xQueueSend(s_wifi_q, &cmd, 0) != pdTRUE)
        return COS_ERR_BUSY;
    COS_LOG_I("[%s] connect_from_history queued (async)", COS_WIFI_LOG_TAG);
    return COS_OK;
#endif
}

/* ═══════════════ 异步 scan / connect(UI 线程安全) ═══════════════ */
cos_result_t cos_net_wifi_scan_async(void)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    if (!g_wifi.enabled)
        return COS_ERR_NET_NOT_CONNECTED; /* radio off */
#if COS_SIMULATOR
    /* 模拟器:无阻塞,直接执行并缓存结果 */
    cos_wifi_ap_t aps[COS_NET_WIFI_SCAN_MAX];
    uint32_t n = 0;
    cos_result_t r = cos_net_wifi_scan(aps, COS_NET_WIFI_SCAN_MAX, &n);
    cos_critical_ctx_t c = cos_critical_enter();
    s_scan_count = (r == COS_OK) ? n : 0;
    if (r == COS_OK && n > 0)
        memcpy(s_scan_cache, aps, n * sizeof(cos_wifi_ap_t));
    s_scan_busy = false;
    cos_critical_leave(c);
    return r;
#else
    _wifi_ensure_worker();
    if (!s_wifi_q)
        return COS_ERR_BUSY;
    cos_critical_ctx_t c = cos_critical_enter();
    if (s_scan_busy)
    {
        cos_critical_leave(c);
        return COS_ERR_BUSY; /* 上一次扫描仍在后台进行 */
    }
    s_scan_busy = true;
    s_scan_count = 0;
    cos_critical_leave(c);
    cos_wifi_cmd_t cmd = COS_WIFI_CMD_SCAN;
    if (xQueueSend(s_wifi_q, &cmd, 0) != pdTRUE)
    {
        c = cos_critical_enter();
        s_scan_busy = false;
        cos_critical_leave(c);
        return COS_ERR_BUSY;
    }
    COS_LOG_I("[%s] scan queued (async)", COS_WIFI_LOG_TAG);
    return COS_OK;
#endif /* COS_SIMULATOR */
}

bool cos_net_wifi_scan_busy(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    bool busy = s_scan_busy;
    cos_critical_leave(c);
    return busy;
}

cos_result_t cos_net_wifi_scan_take(cos_wifi_ap_t *out_aps,
                                    uint32_t max_aps, uint32_t *out_count)
{
    if (!out_aps || !out_count || max_aps == 0)
        return COS_ERR_VAR_NULL;
    cos_critical_ctx_t c = cos_critical_enter();
    if (s_scan_busy)
    {
        cos_critical_leave(c);
        return COS_ERR_BUSY; /* 尚未完成 */
    }
    uint32_t n = s_scan_count > max_aps ? max_aps : s_scan_count;
    if (n > 0)
        memcpy(out_aps, s_scan_cache, n * sizeof(cos_wifi_ap_t));
    cos_critical_leave(c);
    *out_count = n;
    return COS_OK;
}

cos_result_t cos_net_wifi_connect_async(const char *ssid, const char *password)
{
    if (!g_wifi.initialized)
        cos_net_wifi_init();
    cos_critical_ctx_t c = cos_critical_enter();
    bool enabled = g_wifi.enabled;
    if (enabled)
    {
        /* 先缓存凭据(worker 执行时 ctx 已释放,须拷贝) */
        if (ssid)
        {
            _wifi_copy_str(g_wifi.ssid, sizeof(g_wifi.ssid), ssid);
        }
        if (password)
        {
            _wifi_copy_str(g_wifi.password, sizeof(g_wifi.password), password);
        }
    }
    cos_critical_leave(c);
    if (!enabled)
        return COS_ERR_NET_NOT_CONNECTED;
#if COS_SIMULATOR
    return cos_net_wifi_connect(NULL, NULL);
#else
    _wifi_ensure_worker();
    if (!s_wifi_q)
        return COS_ERR_BUSY;
    cos_wifi_cmd_t cmd = COS_WIFI_CMD_CONNECT;
    if (xQueueSend(s_wifi_q, &cmd, 0) != pdTRUE)
        return COS_ERR_BUSY;
    COS_LOG_I("[%s] connect queued (async)", COS_WIFI_LOG_TAG);
    return COS_OK;
#endif /* COS_SIMULATOR */
}
