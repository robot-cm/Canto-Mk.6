/**
 * @file cos_service_config.h
 * @brief System configuration service
 */

#ifndef COS_SERVICE_CONFIG_H
#define COS_SERVICE_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ---------------------------------------------------*/
#include <stdint.h>
#include <stdbool.h>
#include "cos_core.h"
#include "cos_config.h"
#include "cos_storage_paths.h"
#include "cJSON.h"
#include "cos_lang.h"
/* Public macros ----------------------------------------------*/
/* Configuration Keys */
/************************** Keys for system configuration information **************************/
#define COS_CONFIG_KEY_DEVICE_NAME_STR "device_name"
#define COS_CONFIG_KEY_LANGUAGE_STR "language"
#define COS_CONFIG_KEY_WATCHFACE_ID_STR "wf_id"
/* Watchface image carousel: selected pack folder under /sdcard/watchface ("" = none) */
#define COS_CONFIG_KEY_WATCHFACE_PACK_STR "watchface_pack"
#define COS_CONFIG_KEY_BLUETOOTH_BOOL "bluetooth"
#define COS_CONFIG_KEY_DISPLAY_BRIGHTNESS_NUMBER "display_brightness"
#define COS_CONFIG_KEY_SPEAKER_VOLUME_NUMBER "speaker_volume"
#define COS_CONFIG_KEY_MUTE_BOOL "mute"
#define COS_CONFIG_KEY_SLEEP_TIMEOUT_SEC_NUMBER "sleep_timeout_sec"
#define COS_CONFIG_KEY_AOD_MODE_BOOL "aod_mode"
#define COS_CONFIG_KEY_WAKE_ON_RAISE_BOOL "wake_on_raise"
#define COS_CONFIG_KEY_VIBRATOR_STRENGTH_NUMBER "vibrator_strength"
#define COS_CONFIG_KEY_APP_ORDER_ARRAY "app_order"
#define COS_CONFIG_KEY_APP_DISABLED "app_disabled"
/* Launcher square-screen layout: "grid" (LayoutManager grid) or
   "bubble" (Apple-style honeycomb). Round screens always use ArcList. */
#define COS_CONFIG_KEY_LAUNCHER_SQUARE_MODE "launcher_square_mode"
/* Launcher implementation: "v2" (new ArcList/Grid + PhysicsEngine) or
   "v1" (previous framework Home). v2 is the default. */
#define COS_CONFIG_KEY_LAUNCHER_MODE "launcher_mode"
#define COS_CONFIG_KEY_PASSWORD_HASH_STR "password_hash"
#define COS_CONFIG_KEY_PASSWORD_ENABLED_BOOL "password_enabled"
#define COS_CONFIG_KEY_SOCKS5_ENABLED_BOOL "socks5_enabled"
#define COS_CONFIG_KEY_SOCKS5_SERVER_STR "socks5_server"
#define COS_CONFIG_KEY_SOCKS5_PORT_NUMBER "socks5_port"
#define COS_CONFIG_KEY_SOCKS5_USERNAME_STR "socks5_username"
#define COS_CONFIG_KEY_SOCKS5_PASSWORD_STR "socks5_password"
/* VPN (WireGuard/Tailscale via microlink) */
#define COS_CONFIG_KEY_VPN_ENABLED_BOOL "vpn_enabled"
/* Developer mode: runtime toggle for interactive shell + serial log output
   (Control Center "DEV" switch). Boot default follows the build profile. */
#define COS_CONFIG_KEY_DEV_MODE_BOOL "dev_mode"
#define COS_CONFIG_KEY_VPN_AUTH_KEY_STR "vpn_auth_key"
#define COS_CONFIG_KEY_VPN_DEVICE_NAME_STR "vpn_device_name"
#define COS_CONFIG_KEY_TIMEZONE_OFFSET_MIN_NUMBER "timezone_offset_min"
#define COS_CONFIG_KEY_NTP_SERVER_STR "ntp_server"
/************************** Default values **************************/
#define COS_CONFIG_DEFAULT_DEVICE_NAME "Canto Mk.6"
/* Default language string is determined by COS_CONFIG_DEFAULT_LANGUAGE in cos_config.h */
#define COS_CONFIG_DEFAULT_LANG_STR (COS_CONFIG_DEFAULT_LANGUAGE == 1 ? "简体中文" : "English")
#define COS_CONFIG_DEFAULT_WATCHFACE_ID_STR "cn.sab1e.clock"
/* Public typedefs --------------------------------------------*/

/* Public function prototypes --------------------------------*/

/**
 * @brief Initialize on first system run
 */
void cos_service_config_init(void);

/**
 * @brief Force writing any pending (debounced) configuration changes to disk
 * @note Writes are normally flushed automatically after a short quiet period
 *       and before system sleep; call this explicitly if an immediate
 *       persistence guarantee is required.
 */
void cos_config_flush(void);
/**
 * @brief Set boolean type configuration item
 * @param key Configuration item key
 * @param value Boolean value
 * @return Operation result
 */
cos_result_t cos_config_set_bool(const char *key, bool value);
/**
 * @brief Set string type configuration item
 * @param key Configuration item key
 * @param value String value
 * @return Operation result
 */
cos_result_t cos_config_set_string(const char *key, const char *value);

/**
 * @brief Set string configuration item WITHOUT logging the value
 * @param key Configuration item key
 * @param value String value (e.g. a secret such as a proxy password)
 * @return Operation result
 * @note Unlike cos_config_set_string(), this intentionally does NOT log
 *       `value` to the system log, so secrets stay out of plaintext logs.
 */
cos_result_t cos_config_set_string_silent(const char *key, const char *value);
/**
 * @brief Set number type configuration item
 * @param key Configuration item key
 * @param value Number value
 * @return Operation result
 */
cos_result_t cos_config_set_number(const char *key, double value);
/**
 * @brief Get boolean type configuration item
 * @param key Configuration item key
 * @param default_value Default value (returned when configuration item does not exist or type mismatch)
 * @return Retrieved boolean value or default value
 */
bool cos_config_get_bool(const char *key, bool default_value);
/**
 * @brief Get string type configuration item
 * @param key Configuration item key
 * @param default_value Default value (returned when configuration item does not exist or type mismatch)
 * @return Retrieved string value or default value
 * @warning The returned string needs to be freed using `cos_malloc(str)` when no longer needed
 */
char *cos_config_get_string(const char *key, const char *default_value);
/**
 * @brief Get number type configuration item
 * @param key Configuration item key
 * @param default_value Default value (returned when configuration item does not exist or type mismatch)
 * @return Retrieved number value or default value
 */
double cos_config_get_number(const char *key, double default_value);
/**
 * @brief Add new configuration item to system configuration file
 * @param key Configuration item key to add (string)
 * @param value Configuration item value to add (string)
 * @return Returns result
 */
cos_result_t cos_config_add_item(const char *key, const char *value);

/**
 * @brief Get configuration value as JSON object
 * @param key Configuration item key
 * @return cJSON object or NULL if not found or not an object/array
 * @warning Caller must call cJSON_Delete() on the returned object
 */
cJSON *cos_config_get_json(const char *key);

/**
 * @brief Set configuration value from JSON object
 * @param key Configuration item key
 * @param json_value JSON object or array to set
 * @return Operation result
 */
cos_result_t cos_config_set_json(const char *key, cJSON *json_value);
#ifdef __cplusplus
}
#endif

#endif /* COS_SERVICE_CONFIG_H */
