/**
 * @file cos_service_relic.h
 * @brief Relic Services — 学习设备使用习惯并执行外部 LLM 生成的细粒度规则
 *
 * 分工:
 *   - 手表侧(本服务): 记录 App 使用/深睡唤醒事件(三维度: 星期/小时/分钟),
 *     写入 /sdcard/history/relic/usage.json; 仅在完整系统启动时读取
 *     /sdcard/relic/extern.json 并执行规则(App 排序 / L2 自动待机阈值 /
 *     blockonly 触屏轮询周期)。
 *   - PC 侧(外部 LLM): 读取 usage.json, 学习规律并生成符合规范的 extern.json。
 *     本服务不做机器学习。
 *
 * BlockOnly 阶段(深睡轮询触摸/极简时钟,不加载完整系统):
 *   - 唤醒事件写入 RTC_DATA_ATTR 环形缓冲(由板级实现),不写 SD。
 *   - 完整系统启动后由本服务排空 RTC 缓冲并写入 usage.json。
 *   - 规则仅在完整系统启动时重新加载, 计算出的参数写入 RTC 内存供 blockonly 使用。
 */

#ifndef COS_SERVICE_RELIC_H
#define COS_SERVICE_RELIC_H

#ifdef __cplusplus
extern "C" {
#endif

/* Includes ---------------------------------------------------*/
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "cos_config.h"
#include "cos_storage_paths.h"

/* Public macros ----------------------------------------------*/

/** 规则文件(SD 卡,由外部 LLM 生成) */
#define COS_RELIC_RULES_PATH COS_RELIC_RULES_FILE
/** 使用记录目录(SD 卡) */
#define COS_RELIC_USAGE_DIR COS_RELIC_HISTORY_DIR
/** 使用记录文件(SD 卡) */
#define COS_RELIC_USAGE_PATH COS_RELIC_USAGE_FILE

/* Public typedefs --------------------------------------------*/

/**
 * @brief 唤醒类型(同时用于 RTC 事件 kind 与规则 when.wake)
 */
typedef enum
{
    COS_RELIC_WAKE_MANUAL = 0, /**< 普通开机/手动唤醒 */
    COS_RELIC_WAKE_GLANCE = 1, /**< 深睡唤醒仅看时间(blockonly 极简时钟) */
    COS_RELIC_WAKE_APP    = 2, /**< 深睡唤醒后进入完整系统使用 App */
} cos_relic_wake_kind_t;

/**
 * @brief 深睡唤醒事件(板级 RTC 内存记录,完整启动后由服务排空写 SD)
 */
typedef struct
{
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  min;
    uint8_t  dow;  /**< 0=Sunday .. 6=Saturday */
    uint8_t  kind; /**< cos_relic_wake_kind_t */
} cos_relic_wake_event_t;

/**
 * @brief 状态快照(供 Shell `relic status` 展示)
 */
typedef struct
{
    bool     rules_loaded;
    uint32_t rule_count;
    uint32_t enabled_rule_count;
    uint32_t l2_idle_ms;           /**< 0 = 未应用(使用默认值) */
    uint32_t blockonly_fast_ms;    /**< 0 = 默认 */
    uint32_t blockonly_slow_ms;    /**< 0 = 默认 */
    uint32_t blockonly_slow_after; /**< 0 = 默认 */
    uint32_t app_count;
    uint32_t total_launches;
    uint32_t total_seconds;
    uint32_t wake_glance;
    uint32_t wake_app;
} cos_relic_status_t;

/* Public function prototypes --------------------------------*/

/**
 * @brief Initialize Relic service (完整系统启动时调用一次)
 *
 * 顺序: 排空 RTC 唤醒事件 -> 加载/合并/保存 usage.json ->
 *       加载 extern.json -> 评估并应用规则(L2 阈值 / blockonly 参数 / App 排序)。
 */
void cos_service_relic_init(void);

/**
 * @brief App 启动通知(由 cos_app_launch_immediately 调用)
 */
void cos_service_relic_on_app_launch(const char *app_id);

/**
 * @brief 立即将 usage.json 落盘(脏数据才会写)
 */
void cos_service_relic_flush(void);

/**
 * @brief 重新读取 extern.json 并重新应用规则(调试用,正常运行只在启动时加载)
 * @return true 成功加载, false 失败(保持旧规则/默认值)
 */
bool cos_service_relic_reload(void);

/**
 * @brief 获取当前状态快照
 */
void cos_service_relic_get_status(cos_relic_status_t *out);

/**
 * @brief 清空内存与 SD 上的使用记录(调试用)
 */
void cos_service_relic_reset_usage(void);

/* 板级钩子(弱符号默认实现,真机由 port/esp32s3/main/main.c 覆盖) */

/**
 * @brief 排空板级 RTC 唤醒事件缓冲(最多 max_events 条),返回实际条数
 */
uint32_t cos_board_relic_drain_rtc_events(cos_relic_wake_event_t *out, uint32_t max_events);

/**
 * @brief 设置 blockonly 触屏轮询参数(ms; 0 表示使用板级默认值)
 */
void cos_board_relic_set_blockonly_params(uint32_t fast_ms, uint32_t slow_ms,
                                          uint32_t slow_after_wakes);

/**
 * @brief 获取本次启动的唤醒类型(cos_relic_wake_kind_t)
 */
uint8_t cos_board_relic_get_wake_kind(void);

#ifdef __cplusplus
}
#endif

#endif /* COS_SERVICE_RELIC_H */
