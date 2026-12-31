/**
 * @file cos_service_config.c
 * @brief System configuration service
 */

#include "cos_service_config.h"

/* Includes ---------------------------------------------------*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "cJSON.h"
#include "cos_storage_paths.h"
#include "cos_image.h"
#include "cos_msg_list.h"
#include "cos_lang.h"
#define COS_LOG_TAG "ConfigService"
#include "cos_log.h"
#include "cos_basic_widgets.h"
#include "cos_event.h"
#include "cos_service_display.h"
#include "cos_service_audio.h"
#include "cos_test.h"
#include "cos_version.h"
#include "cos_port.h"
#include "cos_swipe_panel.h"
#include "cos_app.h"
#include "cos_watchface.h"
#include "cos_theme.h"
#include "cos_pkg_mgr.h"
#include "cos_service_sensor.h"
#include "cos_service_storage.h"
#include "cos_mem.h"
#include "cos_service_haptic.h"
#include "lvgl.h"
#include "cos_port_critical.h"
/* [DIAG] 内存诊断:崩溃点前打印 PSRAM / 内部 DMA 状态 */
#include "esp_heap_caps.h"

/* Macros and Definitions -------------------------------------*/

/* Lazy flush: poll every 200 ms, write only after 400 ms of quiet. */
#define COS_CONFIG_FLUSH_PERIOD_MS 200
#define COS_CONFIG_FLUSH_DELAY_MS  400

/* Variables --------------------------------------------------*/

/* Function Implementations -----------------------------------*/

/* Keys whose values must never be written to logs (credentials, tokens...). */
static bool _config_contains_nocase(const char *hay, const char *needle)
{
    if (!hay || !needle || needle[0] == '\0')
        return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++)
    {
        size_t i = 0;
        while (i < nlen && p[i]
               && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen)
            return true;
    }
    return false;
}

static bool _config_key_is_secret(const char *key)
{
    return _config_contains_nocase(key, "password")
        || _config_contains_nocase(key, "passwd")
        || _config_contains_nocase(key, "passphrase")
        || _config_contains_nocase(key, "pwd")
        || _config_contains_nocase(key, "secret")
        || _config_contains_nocase(key, "token");
}

/* ---------------- In-memory config cache ----------------
 * The config JSON is loaded once and kept as a cJSON tree in RAM. Reads are
 * served from the tree; writes mutate it, mark it dirty and are flushed to the
 * SD card lazily (debounced) so a burst of sets (e.g. install/uninstall,
 * slider dragging) results in a single file write. Cache access is serialized
 * because some setters (e.g. NTP time backup) may run on non-UI tasks.
 */
static cJSON *s_cfg_root = NULL;
static bool s_cfg_loaded = false;
static bool s_cfg_unreadable = false; /* file exists but failed to parse */
static bool s_cfg_dirty = false;
static uint32_t s_cfg_last_change_tick = 0;
static lv_timer_t *s_cfg_flush_timer = NULL;
static volatile bool s_cfg_lock_busy = false;

static bool _config_lock(void)
{
    for (int i = 0; i < 2000; i++)
    {
        cos_critical_ctx_t c = cos_critical_enter();
        if (!s_cfg_lock_busy)
        {
            s_cfg_lock_busy = true;
            cos_critical_leave(c);
            return true;
        }
        cos_critical_leave(c);
        cos_delay(1);
    }
    COS_LOG_E("Config lock timeout");
    return false;
}

static void _config_unlock(void)
{
    cos_critical_ctx_t c = cos_critical_enter();
    s_cfg_lock_busy = false;
    cos_critical_leave(c);
}

/**
 * Return the cached root, loading it on first use. Caller must hold the
 * config lock.
 *
 * CRITICAL: if the file exists but cannot be parsed/read (e.g. a transient
 * SD-card glitch right after deep-sleep boot), we MUST NOT fall back to an
 * empty object -- doing so and flushing would wipe every other key (including
 * watchface_pack / alarm / countdown). Only a genuinely absent file (first
 * boot) gets a fresh object, and only for setters (create_if_missing).
 */
static cJSON *_config_cache_root(bool create_if_missing)
{
    if (s_cfg_loaded)
    {
        if (s_cfg_root || s_cfg_unreadable || !create_if_missing)
            return s_cfg_root;
        s_cfg_root = cJSON_CreateObject();
        return s_cfg_root;
    }

    s_cfg_loaded = true;
    s_cfg_root = cos_storage_json_load(COS_CONFIG_FILE_PATH);
    if (s_cfg_root)
        return s_cfg_root;

    if (cos_storage_is_file(COS_CONFIG_FILE_PATH))
    {
        s_cfg_unreadable = true;
        COS_LOG_E("[DIAG] cfg.json exists but load failed - abort set to avoid wiping keys");
        return NULL;
    }

    if (create_if_missing)
        s_cfg_root = cJSON_CreateObject();
    return s_cfg_root;
}

/* Drop and reload the cache from disk (used at init). */
static void _config_cache_reload(void)
{
    if (!_config_lock())
        return;
    if (s_cfg_root)
    {
        cJSON_Delete(s_cfg_root);
        s_cfg_root = NULL;
    }
    s_cfg_loaded = false;
    s_cfg_unreadable = false;
    s_cfg_dirty = false;
    cJSON *root = _config_cache_root(false);
    if (!root && s_cfg_unreadable)
    {
        COS_LOG_E("[DIAG] cfg.json exists but failed to parse - keeping file, using in-memory defaults");
    }
    _config_unlock();
}

static void _config_mark_dirty(void)
{
    s_cfg_dirty = true;
    s_cfg_last_change_tick = cos_tick_get();
}

static void _config_flush_internal(bool force)
{
    if (!_config_lock())
        return;
    if (s_cfg_dirty && s_cfg_root)
    {
        if (force
            || (uint32_t)(cos_tick_get() - s_cfg_last_change_tick) >= COS_CONFIG_FLUSH_DELAY_MS)
        {
            cos_result_t ret = cos_storage_json_save(COS_CONFIG_FILE_PATH, s_cfg_root);
            if (ret == COS_OK)
            {
                s_cfg_dirty = false;
            }
            else
            {
                COS_LOG_E("Config flush failed (%d), will retry", (int)ret);
            }
        }
    }
    _config_unlock();
}

void cos_config_flush(void)
{
    _config_flush_internal(true);
}

static void _config_flush_timer_cb(lv_timer_t *timer)
{
    LV_UNUSED(timer);
    _config_flush_internal(false);
}

static void _config_sleep_event_cb(cos_event_t *e)
{
    LV_UNUSED(e);
    _config_flush_internal(true);
}

static void _config_broadcast_update(void)
{
    cos_event_post(COS_EVENT_SYSTEM_CONFIG_UPDATE, NULL, NULL);
}

cos_result_t cos_config_set_bool(const char *key, bool value)
{
    COS_CHECK_PTR_RETURN_VAL(key, COS_ERR_VAR_NULL);

    COS_LOG_I("Try set \"%s\" = \"%s\"", key, value ? "true" : "false");

    if (!_config_lock())
        return COS_ERR_BUSY;
    cJSON *root = _config_cache_root(true);
    if (!root)
    {
        _config_unlock();
        return COS_ERR_JSON_ERROR;
    }

    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item)
        cJSON_SetBoolValue(item, value);
    else
        cJSON_AddBoolToObject(root, key, value);
    _config_mark_dirty();
    _config_unlock();

    COS_LOG_I("Successfully set config item: %s=%s", key, value ? "true" : "false");
    _config_broadcast_update();
    return COS_OK;
}

cos_result_t cos_config_set_string(const char *key, const char *value)
{
    COS_CHECK_PTR_RETURN_VAL(key && value, COS_ERR_VAR_NULL);

    const char *log_value = _config_key_is_secret(key) ? "***" : value;
    COS_LOG_I("Try set \"%s\" = \"%s\"", key, log_value);

    if (!_config_lock())
        return COS_ERR_BUSY;
    cJSON *root = _config_cache_root(true);
    if (!root)
    {
        _config_unlock();
        return COS_ERR_JSON_ERROR;
    }

    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item)
        cJSON_SetValuestring(item, value);
    else
        cJSON_AddStringToObject(root, key, value);
    _config_mark_dirty();
    _config_unlock();

    COS_LOG_I("Successfully set config item: %s=%s", key, log_value);
    _config_broadcast_update();
    return COS_OK;
}

cos_result_t cos_config_set_string_silent(const char *key, const char *value)
{
    COS_CHECK_PTR_RETURN_VAL(key && value, COS_ERR_VAR_NULL);

    /* NOTE: deliberately does NOT log `value` (secrets: proxy password, etc.) */
    if (!_config_lock())
        return COS_ERR_BUSY;
    cJSON *root = _config_cache_root(true);
    if (!root)
    {
        _config_unlock();
        return COS_ERR_JSON_ERROR;
    }

    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item)
        cJSON_SetValuestring(item, value);
    else
        cJSON_AddStringToObject(root, key, value);
    _config_mark_dirty();
    _config_unlock();

    _config_broadcast_update();
    return COS_OK;
}

cos_result_t cos_config_set_number(const char *key, double value)
{
    COS_CHECK_PTR_RETURN_VAL(key, COS_ERR_VAR_NULL);

    COS_LOG_I("Try set \"%s\" = \"%g\"", key, value);

    if (!_config_lock())
        return COS_ERR_BUSY;
    cJSON *root = _config_cache_root(true);
    if (!root)
    {
        _config_unlock();
        return COS_ERR_JSON_ERROR;
    }

    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item)
        cJSON_SetNumberValue(item, value);
    else
        cJSON_AddNumberToObject(root, key, value);
    _config_mark_dirty();
    _config_unlock();

    COS_LOG_I("Successfully set config item: %s=%g", key, value);
    _config_broadcast_update();
    return COS_OK;
}

bool cos_config_get_bool(const char *key, bool default_value)
{
    if (!key || !_config_lock())
        return default_value;
    bool result = default_value;
    cJSON *root = _config_cache_root(false);
    if (root)
    {
        cJSON *item = cJSON_GetObjectItem(root, key);
        if (item && cJSON_IsBool(item))
            result = cJSON_IsTrue(item);
    }
    _config_unlock();
    return result;
}

char *cos_config_get_string(const char *key, const char *default_value)
{
    if (!key || !_config_lock())
        return cos_strdup(default_value);
    char *result = NULL;
    cJSON *root = _config_cache_root(false);
    if (root)
    {
        cJSON *item = cJSON_GetObjectItem(root, key);
        if (item && cJSON_IsString(item))
            result = cos_strdup(item->valuestring);
    }
    _config_unlock();
    if (!result)
        result = cos_strdup(default_value);
    return result;
}

double cos_config_get_number(const char *key, double default_value)
{
    if (!key || !_config_lock())
        return default_value;
    double result = default_value;
    cJSON *root = _config_cache_root(false);
    if (root)
    {
        cJSON *item = cJSON_GetObjectItem(root, key);
        if (item && cJSON_IsNumber(item))
            result = item->valuedouble;
    }
    _config_unlock();
    return result;
}

cos_result_t _create_default_cfg_json(const char *path)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
    {
        return COS_ERR_JSON_ERROR;
    }

    cJSON_AddStringToObject(root, COS_CONFIG_KEY_DEVICE_NAME_STR, COS_CONFIG_DEFAULT_DEVICE_NAME);
    cJSON_AddStringToObject(root, COS_CONFIG_KEY_LANGUAGE_STR, COS_CONFIG_DEFAULT_LANG_STR);
    cJSON_AddStringToObject(root, COS_CONFIG_KEY_WATCHFACE_ID_STR, COS_CONFIG_DEFAULT_WATCHFACE_ID_STR);

    cJSON *app_order_array = cJSON_CreateArray();
    if (app_order_array)
        cJSON_AddItemToObject(root, COS_CONFIG_KEY_APP_ORDER_ARRAY, app_order_array);

    // Save file using storage service JSON API
    cos_result_t ret = cos_storage_json_save(path, root);

    cJSON_Delete(root);

    return ret;
}

void cos_service_config_init()
{
    COS_LOG_D("Init cos_config");
    cos_storage_mkdir_if_not_exist(COS_SYS_DIR);
    cos_storage_mkdir_if_not_exist(COS_CONFIG_DIR);

    cos_storage_mkdir_if_not_exist(COS_APP_DIR);
    cos_storage_mkdir_if_not_exist(COS_APP_INSTALLED_DIR);
    cos_storage_mkdir_if_not_exist(COS_APP_DATA_DIR);

    cos_storage_mkdir_if_not_exist(COS_WATCHFACE_DIR);
    cos_storage_mkdir_if_not_exist(COS_WATCHFACE_INSTALLED_DIR);
    cos_storage_mkdir_if_not_exist(COS_WATCHFACE_DATA_DIR);

    cos_storage_mkdir_if_not_exist(COS_SYS_RES_DIR);
    cos_storage_mkdir_if_not_exist(COS_SYS_RES_IMG_DIR);
    cos_storage_mkdir_if_not_exist(COS_SYS_RES_FONT_DIR);

    // Check and create default config file using storage service JSON API
    if (!cos_storage_is_file(COS_CONFIG_FILE_PATH))
    {
        if (_create_default_cfg_json(COS_CONFIG_FILE_PATH) != COS_OK)
        {
            COS_LOG_E("Create default config json failed");
            COS_LOG_E("[DIAG] PSRAM free=%u largest=%u | INT|DMA free=%u largest=%u",
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
            /* SD/SPIFFS 是不可信/可故障存储:写失败绝不能 panic(Core 稳定性)。
             * 降级为内存默认配置继续启动,后续各 get_* 返回默认值。 */
            COS_LOG_W("Config file unavailable - continuing with in-memory defaults");
        }
    }
    /* Load the config once into the in-memory cache. If the file exists but
     * fails to parse, the cache stays empty and the file is kept untouched so
     * get_* fall back to defaults instead of wiping saved keys. */
    _config_cache_reload();

    /* Debounced flush timer + flush before sleep so recent sets persist. */
    if (!s_cfg_flush_timer)
    {
        s_cfg_flush_timer = lv_timer_create(_config_flush_timer_cb, COS_CONFIG_FLUSH_PERIOD_MS, NULL);
    }
    cos_event_subscribe(COS_EVENT_SYSTEM_SLEEP, _config_sleep_event_cb, NULL);

    /************************** Load system settings **************************/
    if (cos_config_get_bool(COS_CONFIG_KEY_BLUETOOTH_BOOL, false))
    {
        cos_bluetooth_enable();
        COS_LOG_I("Bluetooth enable");
    }
    else
    {
        cos_bluetooth_disable();
        COS_LOG_I("Bluetooth disable");
    }

    uint8_t brightness = (uint8_t)cos_config_get_number(COS_CONFIG_KEY_DISPLAY_BRIGHTNESS_NUMBER, 50);
    if (brightness < COS_DISPLAY_BRIGHTNESS_MIN || brightness > COS_DISPLAY_BRIGHTNESS_MAX)
        brightness = 50;
    cos_display_set_brightness(brightness, COS_DISPLAY_DURATION_OFF, false);
    COS_LOG_I("Display brightness set: %d", brightness);

    bool mute = cos_config_get_bool(COS_CONFIG_KEY_MUTE_BOOL, false);
    if (mute)
    {
        cos_service_audio_set_mute(true);
        COS_LOG_I("Silent mode ON");
    }
    else
    {
        uint8_t volume = (uint8_t)cos_config_get_number(COS_CONFIG_KEY_SPEAKER_VOLUME_NUMBER, 20);
        cos_service_audio_set_volume(volume);
        COS_LOG_I("Volume: %d", volume);
    }

    uint8_t strength =
        (uint8_t)cos_config_get_number(COS_CONFIG_KEY_VIBRATOR_STRENGTH_NUMBER, COS_HAPTIC_STRENGTH_NORMAL);
    cos_haptic_set_strength(strength);
    COS_LOG_I("Vibrator strength: %d", strength);
}

cos_result_t cos_config_add_item(const char *key, const char *value)
{
    if (!key || !value)
    {
        COS_LOG_E("Invalid parameters: key or value is NULL");
        return COS_ERR_VAR_NULL;
    }

    if (!_config_lock())
        return COS_ERR_BUSY;
    cJSON *root = _config_cache_root(false);
    if (!root)
    {
        _config_unlock();
        return COS_ERR_FILE_ERROR;
    }

    if (cJSON_HasObjectItem(root, key))
    {
        _config_unlock();
        COS_LOG_W("Key '%s' already exists in config", key);
        return COS_ERR_JSON_ERROR;
    }

    cJSON_AddStringToObject(root, key, value);
    _config_mark_dirty();
    _config_unlock();

    _config_broadcast_update();
    return COS_OK;
}

cJSON *cos_config_get_json(const char *key)
{
    if (!key || !_config_lock())
        return NULL;
    cJSON *result = NULL;
    cJSON *root = _config_cache_root(false);
    if (root)
    {
        cJSON *item = cJSON_GetObjectItem(root, key);
        if (item && (cJSON_IsObject(item) || cJSON_IsArray(item)))
            result = cJSON_Duplicate(item, true);
    }
    _config_unlock();
    return result;
}

cos_result_t cos_config_set_json(const char *key, cJSON *json_value)
{
    COS_CHECK_PTR_RETURN_VAL(key && json_value, COS_ERR_VAR_NULL);

    COS_LOG_I("Try set JSON \"%s\"", key);

    if (!_config_lock())
        return COS_ERR_BUSY;
    cJSON *root = _config_cache_root(true);
    if (!root)
    {
        _config_unlock();
        return COS_ERR_JSON_ERROR;
    }

    cJSON *item = cJSON_GetObjectItem(root, key);
    if (item)
    {
        if (!cJSON_ReplaceItemInObject(root, key, json_value))
        {
            _config_unlock();
            return COS_ERR_JSON_ERROR;
        }
    }
    else
    {
        cJSON_AddItemToObject(root, key, json_value);
    }
    _config_mark_dirty();
    _config_unlock();

    COS_LOG_I("Successfully set JSON config item: %s", key);
    _config_broadcast_update();
    return COS_OK;
}
