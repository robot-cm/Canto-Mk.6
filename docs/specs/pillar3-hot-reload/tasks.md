# 支柱 3 任务清单（应用热重载）

> 规格：`docs/specs/pillar3-hot-reload/spec.md`
> 完成定义：全部任务完成 + `checklist.md` 全勾选

## [x] T1 新增热重载模块

- 文件：`simulator/hotreload/cos_hot_reload.h`、`simulator/hotreload/cos_hot_reload.c`
- 内容：按规格 §3 实现 `enable/is_enabled/poll/now`、签名遍历、manifest id 解析、
  argv 直启 python 重打包、`cos_app_install` 覆盖安装、前台 pending 重启
- 实现偏差：`system()` 在 Windows cmd.exe 下多引号参数会报
  "filename syntax is incorrect"，改为 `_spawnv(_P_WAIT)` / `fork+execv`（无 shell）
- 完成标准：单文件可编译；无全局构造函数；未启用时只处理 pending，不做文件扫描 ✅

## [x] T2 CMake 接入

- 文件：`simulator/CMakeLists.txt`
- 改动：exe 源列表加 `hotreload/cos_hot_reload.c`；`sim_pack_app` 之后追加 4 个 `COS_HOT_RELOAD_*` 编译宏
- 完成标准：默认构建与账本构建均重新编译成功 ✅

## [x] T3 main.c 接入

- 文件：`simulator/main.c`
- 改动：include；`_sc_host_hot_reload`；`host.hot_reload`；`--hot-reload` 分支；主循环 `cos_hot_reload_poll()`；横幅提示
- 完成标准：`--hot-reload` 启动打印监听日志，无热重载时行为不变 ✅

## [x] T4 场景引擎扩展

- 文件：`simulator/scenario/cos_scenario.h`、`simulator/scenario/cos_scenario.c`
- 改动：host 新增 `hot_reload` 回调；`_sc_pump` 每帧调用 `cos_hot_reload_poll()`；`_sc_run_step` 新增 `hot_reload` 动作
- 完成标准：未知动作错误不受影响；既有场景全部仍通过 ✅

## [x] T5 新增场景与测试脚本

- 文件：`simulator/scenarios/hot_reload.json`、`simulator/test_sim.sh`
- 改动：按规格 §4.5 新增场景；§4.6 新增 `[24]` 调用与断言
- 完成标准：`run_scenario hot_reload` 返回 0；摘要 `pass=6 fail=0 audit_errors=0 rc=0` ✅

## [x] T6 双构建回归

- 命令：规格 §6.1-6.3
- 实际结果：
  - 默认构建：`test_sim.sh` **48 OK / 0 FAIL / 1 SKIP**
  - 账本构建：`test_sim.sh` **49 OK / 0 FAIL / 0 SKIP**
  - 两套构建 `--scenario scenarios/hot_reload.json` 均 `pass=6 fail=0 audit_errors=0 rc=0`
  - `--scenario scenarios/` 目录模式 0 失败，含 `SCENARIO hot_reload ... rc=0` ✅

## [x] T7 文档收尾

- 文件：`docs/simulator-overhaul.md`（支柱 3 章节）
- 改动：追加「实施状态（已完成）」段落，列出实现文件、CLI/场景入口、已知限制
- 完成标准：文档与代码一致；未修改支柱 4 章节 ✅

## [x] T8 验收（自动化等价）

- 交互模式 `--hot-reload` 实测：向 `apps/breach/main.js` 追加一行后
  **1.02 秒**内日志出现 `hot-reload: rebuilt breach`（< 2 秒验收）
- 前台重启：`hot_reload` 场景覆盖（`com.cantomk6.breach restarted` + `audit_errors=0`）
- 失败路径：临时重命名 `scripts/cos_pkg_builder.py` → 日志 `rebuild failed for breach`，
  旧 eapk 保持完整，不调用 install ✅

## 执行顺序

T1 → T2 →（T3、T4 可并行）→ T5 → T6 → T7 → T8
