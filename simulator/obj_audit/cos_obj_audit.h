/**
 * @file cos_obj_audit.h
 * @brief 模拟器对象账本（支柱 1，docs/simulator-overhaul.md）
 *
 * 外挂层 LVGL 对象生命周期追踪：创建时记账（地址 → 世代号 + 创建点），
 * 删除时销账（世代号 +1，地址槽保留）。校验时查账而非查树——
 * 治 lv_obj_is_valid() 按指针身份误判的 ABA 问题（issue #4 型）：
 * 悬空指针访问在【访问点】即时报警，打印创建/删除/访问三点证据。
 *
 * 仅在 COS_SIMULATOR + COS_OBJ_AUDIT 下编译，真机零开销。
 */
#ifndef COS_OBJ_AUDIT_H
#define COS_OBJ_AUDIT_H

#ifdef __cplusplus
extern "C" {
#endif

#if defined(COS_SIMULATOR) && defined(COS_OBJ_AUDIT)

#include "lvgl.h"
#include <stdbool.h>

/**
 * @brief 对象创建后记账（由 LV_EVENT_DELETE 之外的挂点调用）
 * @param obj   刚创建的 lv_obj_t
 * @param file  创建点源文件（用宏自动补齐）
 * @param line  创建点行号
 */
void cos_obj_audit_track(lv_obj_t *obj, const char *file, int line);

/**
 * @brief 对象删除时销账（挂在 LV_EVENT_DELETE 回调里调用）
 * 世代号 +1，地址槽保留用于 ABA 复用检测。
 */
void cos_obj_audit_untrack(lv_obj_t *obj);

/**
 * @brief 校验对象：账在且世代号匹配 → true；悬空 → false 并【立即报警】
 * 报警内容：该地址的创建点、删除点、以及本次可疑访问点；
 * 若该地址已被新对象复用，同时打印新对象的创建点（ABA 证据）。
 */
bool cos_obj_audit_valid(const lv_obj_t *obj);

/**
 * @brief 给对象挂 LV_EVENT_DELETE 回调，删除时自动销账（挂点用）。
 * 记账后必须调用，否则删除时会计成 untrack-of-UNKNOWN。
 */
void cos_obj_audit_attach_delete_cb(lv_obj_t *obj);

/**
 * @brief 显式销账并填写删除点（挂点在调用 lv_obj_delete 前使用，
 * 比自动回调多一个精确删除点；与 attach 回调二选一即可，都用也幂等——
 * 先到先填，第二次 untrack 会命中 DEAD 而报警，故【只用其一】）。
 */
void cos_obj_audit_untrack_at(lv_obj_t *obj, const char *file, int line);

/**
 * @return 累计报警次数（场景引擎把它当隐式断言用）
 */
int cos_obj_audit_errors(void);

/**
 * @brief 标记基准点：此后 report() 只统计基准之后新入账且仍存活的对象
 * （boot 流程的常驻对象——root_screen/view/overlay 层——不算泄漏）。
 */
void cos_obj_audit_baseline(void);

/**
 * @brief 退出时全量报告：仍在账（创建了未删除）的对象按创建点聚合
 * @param whitelist_nonnull 允许存活的创建点关键字数组（可为 NULL）
 * @param whitelist_count   白名单条数
 * @return 泄漏条目数（不在白名单内的）
 */
int cos_obj_audit_report(const char *const *whitelist_nonnull, int whitelist_count);

/** 便捷宏：带创建点记账 */
#define COS_OBJ_AUDIT_TRACK(obj) cos_obj_audit_track((obj), __FILE__, __LINE__)

#else /* 未启用：空实现，零开销 */

#define cos_obj_audit_track(obj, file, line)      ((void)0)
#define cos_obj_audit_untrack(obj)                ((void)0)
#define cos_obj_audit_valid(obj)                  ((obj) != NULL)
#define cos_obj_audit_attach_delete_cb(obj)       ((void)0)
#define cos_obj_audit_untrack_at(obj, file, line) ((void)0)
#define cos_obj_audit_errors()                    (0)
#define cos_obj_audit_baseline()                  ((void)0)
#define cos_obj_audit_report(w, c)                (0)
#define COS_OBJ_AUDIT_TRACK(obj)                  ((void)0)

#endif /* COS_SIMULATOR && COS_OBJ_AUDIT */

#ifdef __cplusplus
}
#endif

#endif /* COS_OBJ_AUDIT_H */
