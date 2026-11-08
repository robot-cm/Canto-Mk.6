# 支柱 3 规格：应用热重载（simulator 大改）

- 状态：**已完成**（已批准并实现；验证结果见 `tasks.md` / `checklist.md`）
- 需求来源：`docs/simulator-overhaul.md` 第 208-238 行（支柱 3）
- 交付物：模拟器运行中修改 `apps/<name>/` 下任意文件 → 自动重打包 → 覆盖安装 → 前台 App 自动重启，全程不重启模拟器

---

## 1. 目标与验收标准

| 编号 | 目标 | 验收标准（可观察） |
| --- | --- | --- |
| G1 | 交互模式自动热重载 | `simulator.exe --hot-reload` 启动后，把 `apps/breach/main.js` 中某字符串改掉，≤2 秒内 Breach 界面显示新文案（前台自动重启） |
| G2 | 场景引擎可断言 | `{"action":"hot_reload","app":"breach"}` 返回成功，日志出现 `hot-reload`，场景摘要 `rc=0` |
| G3 | 与支柱 1 兼容 | 热重载前后 `cos_obj_audit_errors()` 不增加；其他 App 不受影响 |
| G4 | 回归不退化 | 默认构建 `test_sim.sh` 46→47 项全 OK；账本构建 47→48 项全 OK |

**非目标（明确不做）**
- 不监听 `apps/*.ewpk` 表盘包（表盘热重载属未来工作）
- 不监听 `resources/`（资源变更仍需重新构建）
- 不处理「后台运行的旧 App 实例」（见 §7 限制）
- 不使用 inotify / ReadDirectoryChangesW（文档明确要求 1s 轮询）

---

## 2. 架构决策（含理由）

| 编号 | 决策 | 理由 |
| --- | --- | --- |
| D1 | 热重载在**主循环逐帧调用**，扫描节流 1s，不开线程 | LVGL 非线程安全；线程回调会与 `lv_timer_handler()` 竞争 |
| D2 | 复用 `cos_app_install()` 覆盖安装，**不先卸载** | `cos_app.c:552-556` 已对已存在目录 `cos_storage_rm_recursive`，且保留 `app_data` |
| D3 | 前台重启 = `cos_activity_back_to_watchface()` + pending 队列 | `cos_app_launch_immediately()` 在转场中会失败（`cos_app_list.c:607`）；必须等 `cos_activity_is_transition_in_progress()` 为假再启动 |
| D4 | 用 `system()` 调 `cos_pkg_builder.py` 重打包 | 打包逻辑已存在于该脚本；复用避免 C 侧重复实现 eapk 格式 |
| D5 | 变更签名 = 递归遍历 `apps/<name>/` 所有普通文件，FNV-1a 混合 `(相对路径, mtime, size)` | 目录 mtime 在部分文件系统上不更新；逐文件签名最可靠 |
| D6 | manifest id 用 cJSON 解析，回退 `com.cantomk6.<name>` | `apps/*/manifest.json` 已有 `id`；回退保证新增 App 不配置也能用 |

---

## 3. 新文件

### 3.1 `simulator/hotreload/cos_hot_reload.h`

```c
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
```

### 3.2 `simulator/hotreload/cos_hot_reload.c`

关键实现约定（按此实现，不引入额外抽象）：

```c
#define COS_LOG_TAG "HotReload"
#define HR_MAX_APPS 16
#define HR_SCAN_INTERVAL_S 1
#define HR_RESTART_MAX_RETRY 60   /* 60 帧仍未启动则放弃，避免死循环 */

typedef struct {
    char     name[32];   /* 目录名 */
    char     id[64];     /* 包 id */
    uint32_t sig;        /* FNV-1a 文件签名 */
} hr_app_t;

static hr_app_t s_apps[HR_MAX_APPS];
static int      s_app_count;
static bool     s_enabled;
static time_t   s_last_scan;
static char     s_pending[64];       /* 待重启包 id */
static int      s_pending_retry;
```

- 编译期路径宏（由 CMake 注入，见 §4.1）：
  `COS_HOT_RELOAD_APPS_DIR`、`COS_HOT_RELOAD_FS_DIR`、`COS_HOT_RELOAD_PYTHON`、`COS_HOT_RELOAD_PACKER`。
  若任一未定义 → `enable()` 打日志 `hot-reload: disabled (build macros missing)` 并直接返回。
- `_hr_signature(dir, &sig)`：
  - Windows：`_findfirst(dir/*)` / `_findnext`；POSIX：`opendir` / `readdir`。
  - 递归最大深度 3；对每个普通文件用 `stat()` 取 `st_mtime`、`st_size`。
  - `sig = 0x811C9DC5`，对 `name + mtime + size` 做 FNV-1a 再折叠。
- `_hr_manifest_id(name, out, cap)`：`fopen("APPS_DIR/name/manifest.json")` → cJSON_Parse → `id` 字符串；失败回退 `snprintf(out, cap, "com.cantomk6.%s", name)`。
- `_hr_list_apps()`：枚举 `COS_HOT_RELOAD_APPS_DIR` 下**目录**（跳过 `.`/`..`），最多 `HR_MAX_APPS` 项。
- `_hr_rebuild(name, id)`：
  1. Windows `_mkdir(out_dir)` / POSIX `mkdir(out_dir, 0755)` 确保 `COS_HOT_RELOAD_FS_DIR/sdcard/apps` 存在；
  2. `snprintf(cmd, ..., "\"%s\" \"%s\" \"%s/%s\" \"%s/sdcard/apps/%s.eapk\" --type app", PYTHON, PACKER, APPS_DIR, name, FS_DIR, id)`；
  3. `system(cmd)`，非 0 视为失败；
  4. 成功后 `cos_app_install("/sdcard/apps/<id>.eapk")`（VFS 路径由 `cos_fs_realpath` 映射到宿主 `build/fs/sdcard/...`，见 `cos_fs_port_posix.c:124-143`）；
  5. 日志：成功 `COS_LOG_I("hot-reload: rebuilt %s -> %s.eapk", name, id)`；失败 `COS_LOG_W("hot-reload: rebuild failed for %s (rc=%d)", name, rc)`。
- `cos_hot_reload_now(app)`：
  - `app == NULL` → 返回 1。
  - 含 `.` → 视为包 id，目录名取最后一个 `.` 之后（`com.cantomk6.breach` → `breach`）；否则 `com.cantomk6.<app>`。
  - 目录不存在 → 日志 `hot-reload: no app dir ...`，返回 1。
  - `_hr_rebuild` 失败 → 返回 1 / 2。
  - 安装成功后判断前台：
    ```c
    const char *last = cos_app_list_get_last_launch_app_id();
    if (last && strcmp(last, id) == 0) {
        cos_activity_back_to_watchface();
        snprintf(s_pending, sizeof(s_pending), "%s", id);
        s_pending_retry = 0;
        COS_LOG_I("hot-reload: foreground app %s will restart after transition", id);
    }
    ```
  - 无论是否前台，都刷新缓存签名（`_hr_update_sig`），避免同一变更被二次触发。
  - 返回 0。
- `cos_hot_reload_poll()`：
  - **pending 处理（每帧，不节流）**：
    ```c
    if (s_pending[0]) {
        if (!cos_activity_is_transition_in_progress()) {
            if (cos_app_launch_immediately(s_pending) == COS_OK) {
                COS_LOG_I("hot-reload: %s restarted", s_pending);
                s_pending[0] = '\0';
            } else if (++s_pending_retry > HR_RESTART_MAX_RETRY) {
                COS_LOG_W("hot-reload: restart %s failed after %d retries",
                          s_pending, HR_RESTART_MAX_RETRY);
                s_pending[0] = '\0';
            }
        }
    }
    ```
  - **目录扫描（节流）**：`s_enabled` 为假直接返回；`time(NULL) - s_last_scan < 1` 返回；首次扫描只记录签名，不重载；之后比较签名，变化则 `cos_hot_reload_now(name)`。
- 依据 `cos_app_list.c:689` 的 `cos_app_list_get_last_launch_app_id()` 与 `cos_activity.h:330/394` 的 API。

---

## 4. 既有文件修改点（精确）

### 4.1 `simulator/CMakeLists.txt`

1. `add_executable(cantomk6os_sim ...)`（当前 238-247 行）新增源文件：
   ```cmake
   ${SIM_DIR}/hotreload/cos_hot_reload.c
   ```
2. 在 `sim_pack_app(...)` 调用列表之后（当前 404 行后，`SIM_FS`/`Python3_EXECUTABLE`/`COS_PKG_BUILDER` 均已定义）追加：
   ```cmake
   # 支柱 3：热重载编译期路径（与 sim_pack_app 的打包约定一致）
   target_compile_definitions(cantomk6os_sim PRIVATE
       COS_HOT_RELOAD_APPS_DIR="${PROJECT_ROOT}/apps"
       COS_HOT_RELOAD_FS_DIR="${SIM_FS}"
       COS_HOT_RELOAD_PYTHON="${Python3_EXECUTABLE}"
       COS_HOT_RELOAD_PACKER="${COS_PKG_BUILDER}"
   )
   ```
3. include 路径**不新增**：头文件以 `#include "hotreload/cos_hot_reload.h"` 引用（`${SIM_DIR}` 已在 exe include 路径中，见 249-259 行）。

### 4.2 `simulator/main.c`

1. 第 69 行 `#include "cos_scenario.h"` 之后加：
   ```c
   #include "hotreload/cos_hot_reload.h"   /* 支柱 3：应用热重载 */
   ```
2. 新增场景宿主包装（与其它 `_sc_host_*` 同区域）：
   ```c
   static int _sc_host_hot_reload(const char *app)
   {
       return cos_hot_reload_now(app);
   }
   ```
3. `_sim_scenario_init()`（2873-2914 行）新增：
   ```c
   host.hot_reload = _sc_host_hot_reload;
   ```
4. CLI：在旧 `--xxx` 分支之后（当前 3050 行后、`sim_console_init()` 前）插入：
   ```c
   /* ── 支柱 3：--hot-reload（保持交互窗口，后台轮询 apps/） ──── */
   if (argc > 1 && strcmp(argv[1], "--hot-reload") == 0)
       cos_hot_reload_enable();
   ```
   说明：`argc > 1` 会触发 `_sim_boot_until_root()` 快进开机（3023-3025 行），属预期，热点是在交互主循环中轮询。
5. 主循环（3084-3102 行）在 `cos_main_loop()` 之后加一行：
   ```c
   cos_hot_reload_poll();
   ```
6. 启动横幅（3064-3078 行）追加一行说明：
   ```c
   printf("   --hot-reload   auto-reload apps/ within 1s\n");
   ```

### 4.3 `simulator/scenario/cos_scenario.h`

- `cos_scenario_host_t` 新增字段（放在 `run_child` 之前）：
  ```c
  int (*hot_reload)(const char *app);   /**< 立即热重载指定 app（支柱 3） */
  ```
- 顶部动作清单注释追加 `hot_reload {app}`。

### 4.4 `simulator/scenario/cos_scenario.c`

1. 新增 include：
   ```c
   #include "hotreload/cos_hot_reload.h"
   ```
2. `_sc_pump()`（`wait_frames`/`app_launch` 等共用的泵帧函数）每帧末尾调用 `cos_hot_reload_poll();`，使 pending 重启在 headless 场景中也能完成转场后的自动启动。
3. `_sc_run_step()`（432-479 行）在 `assert_log` 分支后新增：
   ```c
   else if (strcmp(action, "hot_reload") == 0)
   {
       const char *app = _sc_str(step, "app", NULL);
       if (!app || !s_host.hot_reload)
       {
           st->fail++;
           _sc_fail("hot_reload: missing 'app' or host capability");
       }
       else if (s_host.hot_reload(app) == 0)
       {
           st->pass++;
           printf("[OK]   hot_reload %s\n", app);
       }
       else
       {
           st->fail++;
           printf("[FAIL] hot_reload %s\n", app);
       }
       fflush(stdout);
   }
   ```

### 4.5 新场景 `simulator/scenarios/hot_reload.json`

```json
{
  "name": "hot_reload",
  "steps": [
    { "action": "app_launch", "pkg": "com.cantomk6.breach", "settle_frames": 40 },
    { "action": "hot_reload", "app": "breach" },
    { "action": "wait_frames", "frames": 60, "ms": 20 },
    { "action": "assert_log", "contains": "hot-reload: rebuilt breach" },
    { "action": "assert_log", "contains": "hot-reload: com.cantomk6.breach restarted" }
  ],
  "asserts": [
    { "type": "audit_errors", "op": "==", "value": 0 }
  ]
}
```

### 4.6 `simulator/test_sim.sh`

1. 在 `[22] Pure-JSON scenario` 之后新增：
   ```bash
   echo "==> [24] 支柱 3 应用热重载 (scenarios/hot_reload.json)"
   HRLOG="$BUILD_DIR/hotreload_log.txt"
   if run_scenario hot_reload "$HRLOG"; then
     ok "热重载场景退出码 0（重打包/覆盖安装/前台重启）"
   else
     bad "热重载场景退出码非 0"
   fi
   ```
   （编号按现有顺序顺延，实际插入位置为 208 行后。）
2. 断言段新增：
   ```bash
   echo "-- 支柱 3：应用热重载 --"
   grep -q "^SCENARIO hot_reload pass=[1-9][0-9]* fail=0 audit_errors=0" "$HRLOG" \
     && ok "热重载场景摘要行 rc=0 且账本无新增错误" \
     || bad "热重载场景摘要不符"
   ```
3. 场景文件也位于 `scenarios/`，`--scenario scenarios/` 目录模式会自动覆盖；因该模式不在 test_sim.sh 中，故仍需上面的显式调用。

---

## 5. 错误处理

| 场景 | 行为 |
| --- | --- |
| 编译期路径宏缺失 | 禁用并打日志，不影响模拟器启动 |
| `cos_pkg_builder.py` 失败 / python 不存在 | 打 W 日志，旧版本继续运行，不卸载现有 App |
| eapk 头损坏 | `cos_app_install` 返回失败，日志报错，保留原安装目录（install 前已删旧目录的风险见 §7） |
| 转场期间 | pending 每帧重试，最多 60 帧后放弃并打 W 日志 |
| 同一文件连续变更 | 每次扫描只处理最新签名一次，不会重复重载 |
| 非 app 目录 / 空目录 | 跳过 |

---

## 6. 验证步骤（实现后必须执行）

### 6.1 默认构建

```powershell
$env:PATH = "I:\Anaconda3\envs\elenixos\Library\bin;" + $env:PATH
I:\Anaconda3\envs\elenixos\Library\bin\cmake.exe --build i:\ESP32Watch\simulator\build -j
# 期望：编译通过，新增 cos_hot_reload.c 参与编译
```

### 6.2 场景回归

```powershell
cd i:\ESP32Watch\simulator\build
.\cantomk6os_sim.exe --scenario ..\scenarios\hot_reload.json
# 期望：SCENARIO hot_reload pass>=5 fail=0 audit_errors=0 frames=... rc=0
```

```bash
C:\Program Files\Git\bin\bash.exe simulator/test_sim.sh
# 期望：47 OK / 0 FAIL / 1 SKIP（默认构建）
```

### 6.3 账本构建

```powershell
I:\Anaconda3\envs\elenixos\Library\bin\cmake.exe --build i:\ESP32Watch\simulator\build-audit -j
cd i:\ESP32Watch\simulator\build-audit
.\cantomk6os_sim.exe --scenario ..\scenarios\hot_reload.json
# 期望：audit_errors=0；test_sim.sh 48 OK / 0 FAIL / 0 SKIP
```

### 6.4 手工交互验收（G1）

1. `cd i:\ESP32Watch\simulator\build && .\cantomk6os_sim.exe --hot-reload`
2. 热键 `L` 打开 App 列表 → 启动 Breach
3. 修改 `i:\ESP32Watch\apps\breach\main.js` 中任一处可见文案
4. 2 秒内观察：Breach 先退回表盘、再自动重启并显示新文案；控制台出现 `hot-reload: rebuilt breach` 与 `hot-reload: com.cantomk6.breach restarted`

### 6.5 账本报警隔离验收（G3）

- 在 `apps/breach/main.js` 中临时泄漏一个容器（参考 `scenarios/audit/audit_probe.json` 的写法），热重载后账本应报警且**其他 App 仍可启动**（`L` → Calculator 正常）。

---

## 7. 已知限制（写入代码注释）

1. 后台 App 的旧 JS 实例不会主动销毁；重新进入该 App 时才会加载新包。
2. `cos_app_install` 在解包失败时会先删掉旧安装目录（`cos_app.c:555`），因此重打包失败属于「宁可降级不可用也不留旧版」；本规格通过「打包成功才安装」规避（`system()` 失败不调用 install）。
3. 仅监听 `apps/`（应用），表盘 `.ewpk` 不在范围。

---

## 8. 审批项

- [ ] 批准本规格后开始实现（编码顺序见 `tasks.md`）
- [ ] 默认构建 + 账本构建双回归通过后才标记支柱 3 完成
- [ ] 用户未要求提交，本轮不执行 git commit
