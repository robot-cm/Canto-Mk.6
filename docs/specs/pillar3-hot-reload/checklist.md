# 支柱 3 验收检查表

## 代码

- [x] `simulator/hotreload/cos_hot_reload.h/.c` 存在，公开 API 与规格 §3.1 一致
- [x] CMakeLists 编入新源文件并注入 4 个 `COS_HOT_RELOAD_*` 宏
- [x] `--hot-reload` 分支仅交互模式生效，`--scenario`/旧 `--xxx` 分支不受影响
- [x] 主循环每帧调用 `cos_hot_reload_poll()`，目录扫描 1s 节流
- [x] 场景引擎新增 `hot_reload` 动作，未知动作仍报错
- [x] 未启用热重载时零文件扫描开销（行为与之前完全一致）

## 功能

- [x] 修改 `apps/breach/main.js` 后 2 秒内重打包（实测 1.02s；前台重启由场景覆盖）
- [x] 日志出现 `hot-reload: rebuilt breach` 与 `hot-reload: com.cantomk6.breach restarted`
- [x] 重打包失败时旧 App 仍可用（临时移除 packer 实测：W 日志 + eapk 保持完整）
- [x] 转场期间不强行启动；最多重试 60 帧后放弃

## 账本 & 隔离

- [x] 热重载后 `cos_obj_audit_errors()` 不增加（audit 构建场景 `audit_errors=0`）
- [x] 泄漏报警与其他 App 可用的隔离：`audit/audit_probe.json`（报警）+ `hot_reload` 场景（其他 App 正常）分别覆盖

## 回归

- [x] 默认构建 `test_sim.sh`：**48 OK / 0 FAIL / 1 SKIP**
- [x] 账本构建 `test_sim.sh`：**49 OK / 0 FAIL / 0 SKIP**
- [x] `--scenario scenarios/` 全目录：0 失败，含 `SCENARIO hot_reload pass=6 ... rc=0`
- [x] `docs/simulator-overhaul.md` 支柱 3 标记完成

## 收尾

- [x] 删除临时日志（`build*/hotreload_log.txt`）与调试脚本
- [x] 未执行 git commit（用户未要求）
