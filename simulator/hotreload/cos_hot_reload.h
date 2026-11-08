/**
 * @file cos_hot_reload.h
 * @brief 应用热重载（支柱 3，docs/simulator-overhaul.md）
 *
 * 交互模式用 `--hot-reload` 开启：主循环 1s 轮询 apps/<name>/ 的文件签名，
 * 变化时调 scripts/cos_pkg_builder.py 重打包，再 cos_app_install() 覆盖安装；
 * 若被改动的 App 正在前台，则退回表盘并在转场结束后自动重启。
 *
 * 场景引擎用 {"action":"hot_reload","app":"breach"} 立即触发同一条路径。
 */
#ifndef COS_HOT_RELOAD_H
#define COS_HOT_RELOAD_H

#ifdef __cplusplus
extern "C" {
#endif

/** 开始轮询 apps 目录（仅交互模式 `--hot-reload` 调用；幂等）。 */
void cos_hot_reload_enable(void);

/** 是否已启用目录轮询。 */
int cos_hot_reload_is_enabled(void);

/**
 * @brief 主循环每帧调用（内部：pending 重启每帧处理；目录扫描 1s 节流）。
 *        未 enable 时仍会处理 pending 重启（供场景模式使用）。
 */
void cos_hot_reload_poll(void);

/**
 * @brief 立即重载指定应用（重打包 + 覆盖安装 + 必要时前台重启）。
 * @param app 目录名（"breach"）或包 id（"com.cantomk6.breach"）
 * @return 0=成功；1=应用/目录无效或重打包失败；2=安装失败
 */
int cos_hot_reload_now(const char *app);

#ifdef __cplusplus
}
#endif

#endif /* COS_HOT_RELOAD_H */
