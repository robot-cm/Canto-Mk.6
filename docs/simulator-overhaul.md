# 模拟器大改设计文档（四大支柱）

> 目标：一劳永逸解决"模拟器每次都要事后尸检"的问题，不依赖固件更新，
> 模拟器独立演进为可复现、可断言、可持续集成的测试平台。
> 背景案例：issue #3（JS App 段错误）、issue #4（logo 容器 ABA 悬空指针）。

## 现状问题

| 问题 | 表现 | 本次改造对策 |
|---|---|---|
| 裸指针悬空只能事后尸检 | issue #4 靠 nm 符号表 + 人工推演才锁定 ABA | 支柱 1：对象账本，use-after-free 即时报警 |
| 30 个 `--xxx` probe 硬编码在 main.c（2700+ 行） | 每加一个测试都要改 C、重编译；test_sim.sh 44 项 grep 断言零散 | 支柱 2：JSON 场景引擎，测试即数据 |
| JS App 改一行要重启模拟器 | 改-测循环 >1 分钟 | 支柱 3：应用热重载 |
| 固件/模拟器编译选项分叉 | issue #3 型回归（JerryScript 选项不一致） | 支柱 4：选项单点下发 + CI 双平台 |

实施顺序：支柱 1 → 2 → 3 → 4（3/4 可并行渐进）。

---

## 支柱 1：对象账本（COS_OBJ_AUDIT）

### 原理
issue #4 的教训：`lv_obj_is_valid()` 按**指针身份**在活动树中查找，悬空指针
指向被复用的内存时误判为 valid，导致误删无辜对象。账本方案在**创建/销毁时
记账**，校验时查账而非查树——任何 use-after-free 第一时间指名道姓。

### 约束
- `third_party/lvgl` 不可修改（仓库既有约定，见 simulator/CMakeLists.txt 头注释）。
- 因此账本是**外挂层**：不改 LVGL 源码，通过编译期注入 + 事件钩子实现。

### 文件结构
```
simulator/
  obj_audit/
    cos_obj_audit.h      # 公开 API
    cos_obj_audit.c      # 账本实现（hash 表：地址 → {世代号, 创建点, 状态}）
```

### API 设计
```c
// cos_obj_audit.h
#if defined(COS_SIMULATOR) && defined(COS_OBJ_AUDIT)

// 在 lv_obj 创建后调用（记 +1 账）；__FILE__/__LINE__ 由宏补齐，记录创建点
void cos_obj_audit_track(lv_obj_t *obj, const char *file, int line);

// 在 LV_EVENT_DELETE 回调中调用（记 -1 账，世代号 +1，地址保留用于 ABA 检测）
void cos_obj_audit_untrack(lv_obj_t *obj);

// 校验：地址在账且世代号匹配 → true；已删除 → false 并【立即报警】
//   报警内容：该地址的创建点、删除点、当前嫌疑人调用点，差距 = ABA 复用证据
bool cos_obj_audit_valid(const lv_obj_t *obj);

// 退出时全量报告：泄漏对象（创建了未删除）按创建点聚合
void cos_obj_audit_report(void);

#else  /* 空实现，零开销 */
#define cos_obj_audit_track(obj, ...)      ((void)0)
#define cos_obj_audit_untrack(obj)         ((void)0)
#define cos_obj_audit_valid(obj)           (obj != NULL)
#define cos_obj_audit_report()             ((void)0)
#endif
```

### 挂接点（全部在 simulator/ 层，不改 src/ 与 lvgl/）
1. **创建追踪**：main.c 与模拟器侧统一经 `cos_sim_obj_create(...)` 包装宏创建
   顶层对象？——否。更优做法：给每个 screen/框架级容器挂创建点记录。
   实际落点：`LV_EVENT_DELETE` 全局钩子。LVGL 9 无全局事件，但删除事件会
   传播到对象自身 → 用 `lv_obj_add_event_cb(obj, ..., LV_EVENT_DELETE, ...)`
   需要逐对象挂。**落地方案**：在 `cos_activity`/`cos_core` 等框架创建根容器处
   （src/ 已有 `#if COS_SIMULATOR` 分支惯例）调用 `cos_obj_audit_track`，
   由 DELETE 事件回调里调 `cos_obj_audit_untrack`——src/ 侧改动仅限
   `#if COS_SIMULATOR` 守卫内的 3~5 处，真机零影响。
2. **世代号防 ABA**：同一地址二次 track 时世代号 +1；悬空校验时若账本里
   该地址"已删除但地址后来被新对象占用"，报警中同时打印新旧两个创建点
   （即 issue #4 中"谁复用了谁"的直接证据）。
3. **报警出口**：`COS_LOG_ERROR` + 非零退出计数 `cos_obj_audit_errors()`，
   场景引擎（支柱 2）把该计数作为每个场景的隐式断言。

### 验收标准
- 开 `COS_OBJ_AUDIT=1` 跑现有 test_sim.sh 全部 44 项，零新增报警。
- 专项复现：构造一个"删屏后访问已删除容器"的故意错误用例，账本在
  **访问点**（而非崩溃点）报警并打印创建/删除/访问三点。
- `--stress-test` 40 轮后 `cos_obj_audit_report()` 无泄漏条目（或仅白名单）。

---

## 支柱 2：场景驱动测试（JSON scenario 引擎）

### 现状
main.c 2700+ 行里有 21 个 `--xxx` 入口（`strcmp(argv[1], "--shell-test")` 等，
见 main.c:2107-2678），test_sim.sh 44 项 grep 断言。每新增一个测试 = 改 C +
改 shell + 加 grep，三处同步。

### 目标形态
```bash
./cantomk6os_sim --scenario scenarios/shell.json
./cantomk6os_sim --scenario scenarios/            # 目录模式：顺序跑全部
```

### 文件结构
```
simulator/
  scenario/
    cos_scenario.h       # 场景引擎 API
    cos_scenario.c       # 解析 + 执行（用 third_party/cJSON，已在依赖里）
  scenarios/
    shell.json
    keyboard.json
    ui_framework.json
    launcher.json
    ...（21 个 probe 一一对应）
    demo_journal.json    # 纯 JSON 新场景（不新增 C 代码）
    audit/audit_probe.json  # 仅 COS_OBJ_AUDIT 构建
```

### JSON Schema（v1）
```jsonc
{
  "name": "home_gesture_indev",
  "desc": "主页真实事件路径滑动（lv_indev_read 注入）",
  "setup": {
    "boot_frames": 60,               // 先跑 60 帧 logo/home 稳定
    "env": { "SDL_VIDEODRIVER": "dummy" }
  },
  "steps": [
    { "action": "wait_frames", "frames": 30 },
    { "action": "indev", "type": "press",   "x": 200, "y": 170 },
    { "action": "indev", "type": "drag",    "x": 60,  "y": 170, "steps": 8 },
    { "action": "indev", "type": "release", "x": 60,  "y": 170 },
    { "action": "key", "sym": "C" },              // 键盘事件（CC 面板等）
    { "action": "js_eval", "code": "return cos.app.active()" },  // 可选
    { "action": "screenshot", "file": "shots/home_swipe.ppm" },
    { "action": "pixel", "x": 120, "y": 200, "expect_rgb": [255, 255, 255] },
    { "action": "assert_log", "contains": "page: left" },        // 检查已产出的 log
    { "action": "call", "fn": "sim_probe_cards_page" }  // 兜底：复杂断言仍是 C 函数
  ],
  "asserts": [
    { "type": "log_contains", "pattern": "pass=16 fail=0" },
    { "type": "audit_errors", "op": "==", "value": 0 }   // 支柱 1 隐式断言
  ]
}
```

动作集（v1 已实现，覆盖全部现有 probe）：
`wait_frames` / `indev`（`tap` / `swipe`，drag 为 swipe 别名）/ `key` /
`screenshot` / `pixel` / `assert_log` / `call`（注册表里命名 C 函数，复杂状态
断言的逃生舱）/ `app_launch`（按 pkg 名经 PluginMgr 启动 JS App）。
`js_eval` 留到第二阶段（现有 probe 用 `call` 已能覆盖 JS 桥测试）。

### main.c 迁移映射（21 个入口 → scenarios/）
| 现 probe | 场景文件 | 备注 |
|---|---|---|
| `--shell-test` | shell.json | setup 段含 plugin-scan --force |
| `--keyboard-test` | keyboard_ime.json | |
| `--ui-framework-test` | ui_framework.json | 54 断言暂以 `call` 包住 C 函数 |
| `--ui-framework-demo` | ui_framework_demo.json | |
| `--launcher-test` | launcher.json | |
| `--ui-js-test` | ui_js.json | |
| `--notes-probe` | notes_probe.json | |
| `--breach-launch` | breach_launch.json | app_launch + audit 断言 |
| `--breach-result` | breach_result.json | indev 点击 + wait + pixel |
| `--profmonitor-probe` | profmonitor.json | |
| `--eqsolver-test` | eqsolver.json | |
| `--screen-snap` | screen_snap.json | |
| `--pixel-probe` | pixel_probe.json | |
| `--render-check` | render_check.json | **issue #4 回归常驻** |
| `--watchface-gesture-test` | watchface_gesture.json | |
| `--home-gesture-sim-test` | home_gesture_sim.json | |
| `--home-gesture-indev-test` | home_gesture_indev.json | |
| `--cards-page-test` | cards_page.json | |
| `--cards-api-test` | cards_api.json | |
| `--alarm-test` | alarm.json | 30 断言先 `call` 包住，逐步改 JSON |
| `--stress-test` | stress.json | 40 轮生命周期循环 |

迁移策略：**先包后拆**。第一步所有复杂断言仍复用现有 C 函数（`call` 注册表
直接指向现函数），main.c 只保留 main() + 场景引擎 + `call` 注册表 + SDL
初始化，从 2700 行瘦到 ~600 行；第二步逐场景把可数据化的断言改写为
JSON 步骤。`--xxx` 旧入口保留一个过渡期（等价于执行对应 scenario 文件），
test_sim.sh 改为遍历 scenarios/ 目录 + 解析统一退出码与 JSON 结果摘要。

### 场景结果输出
每个场景跑完输出单行机器可读结果：
```
SCENARIO <name> pass=<n> fail=<m> audit_errors=<k> frames=<f> rc=<0|1>
```
test_sim.sh / CI 只 grep 这一行，废弃 44 项散装 grep。

### 实施状态（已完成）
- 引擎 [`simulator/scenario/cos_scenario.c`](../simulator/scenario/cos_scenario.c)：
  cJSON 解析 + 8 种动作 + 统一摘要行 + `audit_errors` 隐式断言。
- `main.c` 已删除 22 个内联 `--xxx` 分支，改为：
  `--scenario <file|dir>` + 旧 flag → call 注册表的一张映射表。
  6 个原先内联在 main() 的探针块已提取为 `sim_run_*()` 函数。
- `simulator/scenarios/`：22 个场景（21 probe 迁移 + `demo_journal.json`
  纯数据新场景）；账本场景在 `scenarios/audit/`（默认构建不参与）。
- **目录模式按子进程隔离执行**（`run_child`）：实测进程内串行会被前一个
  场景的全局 UI/app 状态污染（假失败甚至崩溃），每个场景独立进程后 22/22 稳定。
- `test_sim.sh`：调用层改为 `run_scenario <name> <log>`，断言 grep 保持不变；
  新增纯 JSON 场景与摘要行契约两项断言。

### 验收标准
- 21 个场景全过且 test_sim.sh 改造后结果与现状等价（44 项断言数量不降）。
- 新增一个纯 JSON 场景（如 cc_panel.json）**不改任何 C 代码**即生效。

---

## 支柱 3：应用热重载

### 目标
改 `apps/<name>/main.js` → 模拟器自动重打包 + 卸载旧 App 实例 + 重载新 EAPK，
全程不重启模拟器。配合支柱 2 的 headless 场景，原生/框架代码改-测闭环约
30 秒（重编译）→ JS 代码改-测闭环 **0 秒**（不重编译）。

### 文件结构
```
simulator/
  hotreload/
    cos_hot_reload.h
    cos_hot_reload.c     # 目录 watcher + 重载编排
```

### 机制
1. **watch**：宿主线程轮询 `apps/` 目录 mtime（跨平台，不引入 inotify/
   ReadDirectoryChangesW 平台分叉；1s 轮询足够）。
2. **重打包**：mtime 变化 → 调 `scripts/cos_pkg_builder.py`（既有脚本，
   CMake 布防同款）产出新 .eapk 到 `fs/sdcard/apps/`。
3. **卸载**：走 PluginMgr 既有卸载路径。**前提约束**（支柱 1 的账本在此
   兜底）：JS App 卸载必须先销毁其全部 LVGL 对象——热重载是最容易复现
   issue #4 型悬空指针的操作，账本会即时抓到插件漏删的对象并报警。
4. **重载**：PluginMgr 重新 scan → manifest 版本号若变则重装。
5. **开关**：`--hot-reload` CLI 参数开启；场景引擎另支持 `{"action":
   "hot_reload", "app": "breach"}` 显式触发（供自动化测试 JS 改动）。

### 验收标准
- 模拟器运行中改 breach/main.js 一个字符串，2 秒内重新启动该 App 显示新文案。
- 故意留一个未销毁容器再热重载 → 账本报警且不影响其他 App。

### 实施状态（已完成）

- 实现文件：`simulator/hotreload/cos_hot_reload.h/.c`，编入 `cantomk6os_sim`。
- 目录扫描改为「逐文件 FNV-1a 签名」（路径 + mtime + size，递归 3 层），
  比目录 mtime 可靠（部分文件系统不更新目录 mtime）。
- 重打包不经过 shell：Windows `_spawnv(_P_WAIT)` / POSIX `fork+execv` 直接以
  argv 调 `cos_pkg_builder.py`（`system()` 的多引号参数在 cmd.exe 下会报
  "filename syntax is incorrect"）。
- 安装复用 `cos_app_install()` 的覆盖式安装（自动删旧目录、保留 `app_data`），
  无需先 uninstall；**打包失败不会调用 install**，旧版本保持可用。
- 前台 App：`cos_activity_back_to_watchface()` + pending 队列，等
  `cos_activity_is_transition_in_progress()` 为假后 `cos_app_launch_immediately()`
  自动重启（最多 60 帧重试）。
- 入口：交互模式 `--hot-reload`；场景 `{"action":"hot_reload","app":"breach"}`
  （`_sc_pump()` 每帧推进 pending 重启，headless 也能完成前台重启）。
- 新场景：`simulator/scenarios/hot_reload.json`；`test_sim.sh [24]` 断言
  `SCENARIO hot_reload pass=6 fail=0 audit_errors=0 rc=0`。
- 已知限制：后台 App 的旧 JS 实例不主动销毁（重新进入时加载新包）；
  仅监听 `apps/`（表盘 `.ewpk`、`resources/` 不在范围）。

---

## 支柱 4：跨平台一致性 + CI

### 4a. 编译选项单点下发
现状：JerryScript 选项在 simulator/CMakeLists.txt:89-92 与
port/esp32s3/main/CMakeLists.txt **两处手抄**（issue #3 根因即分叉）。

方案：新建 **`cmake/options.cmake`** 作为唯一事实源：
```cmake
# cmake/options.cmake —— 固件/模拟器共用的编译选项单点
set(JERRY_VM_HALT           1)
set(JERRY_LINE_INFO         1)
set(JERRY_ERROR_MESSAGES    1)
set(JERRY_GLOBAL_HEAP_SIZE  512)
set(JERRY_SYSTEM_ALLOCATOR  0)
set(JERRY_EXTERNAL_CONTEXT  1)
set(JERRY_CPOINTER_32_BIT   1)
# ... 后续所有必须两端一致的选项（LVGL conf 校验清单见 4b）
```
- simulator/CMakeLists.txt 与 port/esp32s3/main/CMakeLists.txt 均 `include()`
  该文件（port 侧原本手动 set 的重复项删除）。
- 附 `docs/options-checklist.md`：列出"必须两端一致"的选项全集与检查方法。

### 4b. CI 双平台 job
现 `.github/workflows/build.yml`（7a47923 新拉的多平台构建）追加：

```yaml
sim-linux:
  runs-on: ubuntu-latest
  steps:
    - apt install libsdl2-dev fonts-noto-cjk
    - cmake -S simulator -B build/sim            # 普通构建
    - cmake --build build/sim -j
    - bash simulator/test_sim.sh                 # 44 项回归
sim-linux-asan:
  runs-on: ubuntu-latest
  steps:
    - cmake -S simulator -B build/sim-asan -DCOS_SIM_SANITIZE=address
    - cmake --build build/sim-asan -j
    - ASAN_OPTIONS=detect_leaks=0
      ./build/sim-asan/cantomk6os_sim --scenario scenarios/
```
（Windows job 沿用 build.yml 既有配置；`-rdynamic`/场景摘要行保证 CI 无需
GUI 即可断言。）

### 验收标准
- 删掉 port/ 或 simulator/ 任何一处 JerryScript 选项副本后 grep 校验只剩
  options.cmake 一处。
- CI 在 Ubuntu 上自动跑场景回归 + ASan 构建绿灯。

---

## 实施排期与里程碑

| 阶段 | 内容 | 产出 | 验证 |
|---|---|---|---|
| M1（支柱1） | obj_audit + src/ 挂点 + 故意错误复现用例 | simulator/obj_audit/ | stress + render-check 零报警；复现用例正确报警 |
| M2（支柱2） | 场景引擎 + 21 场景迁移 + main.c 瘦身 | simulator/scenario/, scenarios/, test_sim.sh 重写 | 与现状等价 + 纯 JSON 新场景生效 |
| M3（支柱3） | 热重载 | simulator/hot_reload/ | 改 JS 2 秒生效；漏删对象被抓 |
| M4（支柱4） | options.cmake 单点 + CI 双 job | cmake/options.cmake, build.yml | grep 单点校验 + CI 绿 |

每个里程碑独立提交、独立可回滚；M2 完成前旧 `--xxx` 入口与场景入口并存。

## 明确不做（本期范围外）
- 不改 `third_party/lvgl`、`third_party/jerryscript` 源码。
- 不做 Linux 之外的 ASan（MinGW 支持不成熟，维持现状）。
- 不引入新第三方依赖（watcher 用轮询；JSON 用既有 cJSON）。
