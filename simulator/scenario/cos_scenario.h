/**
 * @file cos_scenario.h
 * @brief JSON 场景驱动测试引擎（支柱 2，docs/simulator-overhaul.md）
 *
 * 设计要点：
 * - 场景是数据（scenarios/*.json），不是 C 代码；新增测试不改 C。
 * - main.c 只提供少量"宿主能力"（indev 注入/截图/取像素/按键/启动 app），
 *   通过 cos_scenario_host_t 回调下沉，引擎本身不依赖 main.c 的任何静态变量。
 * - 复杂断言仍可用 `call` 动作指向已注册的 C 函数（"先包后拆"）。
 * - 每个场景输出一行机器可读摘要，测试脚本/CI 只 grep 这一行：
 *     SCENARIO <name> pass=<n> fail=<m> audit_errors=<k> frames=<f> rc=<0|1>
 */
#ifndef COS_SCENARIO_H
#define COS_SCENARIO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/** 宿主能力回调集合（全部返回 0 = 成功；未提供的动作直接判失败）。 */
typedef struct
{
    int (*app_launch)(const char *pkg);                             /**< 按包名启动应用 */
    void (*screenshot)(const char *file);                           /**< 抓当前呈现帧到 PPM */
    int (*pixel)(int x, int y, uint32_t *rgb);                      /**< 取像素（0xRRGGBB） */
    int (*swipe)(int x0, int y0, int x1, int y1, int px_per_frame); /**< 真实 indev 拖滑 */
    int (*tap)(int x, int y);                                       /**< 真实 indev 点击 */
    int (*key)(const char *sym);                                    /**< 热键（单字符，小写） */
    int (*hot_reload)(const char *app);                             /**< 立即热重载指定 app（支柱 3） */
    /** 以全新进程运行单个场景文件（目录模式的隔离执行）；未提供则退化为进程内串行 */
    int (*run_child)(const char *scenario_file);
} cos_scenario_host_t;

/** `call` 动作指向的 C 函数：返回 0 = 该断言组通过。 */
typedef int (*cos_scenario_call_fn)(void);

/** 注入宿主能力（main.c 在进入场景模式前调用一次）。 */
void cos_scenario_set_host(const cos_scenario_host_t *host);

/** 注册 `call` 可引用的命名 C 函数（重复注册同名项时后者覆盖）。 */
int cos_scenario_register_call(const char *name, cos_scenario_call_fn fn);

/** 按名字查找已注册函数（供 main.c 旧入口过渡期复用）；找不到返回 NULL。 */
cos_scenario_call_fn cos_scenario_find_call(const char *name);

/**
 * @brief 运行单个场景文件，打印一行 SCENARIO 摘要
 * @return 0 = 全部步骤/断言通过
 */
int cos_scenario_run_file(const char *path);

/**
 * @brief 运行目录下全部 *.json（按文件名字典序，独立计数）
 * @return 0 = 全部通过
 */
int cos_scenario_run_dir(const char *dir);

#ifdef __cplusplus
}
#endif

#endif /* COS_SCENARIO_H */
