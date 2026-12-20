# Agent 经验总结：CantoMk6 内存泄漏 Bug 排查与修复

> 来源于一次真实的内存泄漏排查（基于 `memlog report every 1s.txt` 与 `cos_mem_auto.c` 源码分析）。
> 目标：沉淀可复用的排查套路与根因结论，避免下次踩同样的坑。

---

## 一、Bug 一句话结论

**分配器不匹配（allocator mismatch / cross-heap free）**：同一块内存「在哪分配就在哪释放」被破坏。
具体表现为 **strdup 等 libc 堆分配的内存，被 CantoMk6 的 `cos_free` 走 cos 分配器释放**，cos 不认识该指针 → 拒绝释放 → 泄漏。

在内存调试语境里也叫 **foreign pointer（外来指针）释放**，对应 `cos_mem_auto.c` 中的日志：
```text
[ERROR] [MemAuto] Free: foreign pointer 0x3c4f80fc magic=0x0002 - ignored(leak)
```

---

## 二、现象与数据（证据链）

### 1. 内存走势（45 条 MemReport，来自真实设备 ESP32-S3）
| 阶段 | internal free | PSRAM free | DMA free |
|---|---|---|---|
| 开机稳态 | 71.5 KB | 7.51 MB | 64 KB |
| 首次打开应用后 | 24.7 KB（-47K） | 7.49 MB | 17 KB |
| 每次打开应用反复 | 跌到 9~12K，回升到 21~23K | 波动下行 | 1~5K |
| 结束时 | 10.3 KB | 7.34 MB（-173K） | 2.8 KB（largest 仅 36B） |

- 内部 RAM 累计掉 **61KB**；DMA 连续块几乎耗尽（仅剩 1~4KB）。
- 每次「打开应用→运行→返回」净漏约 **1~2KB**，内存底线持续下移。

### 2. 核心错误日志特征
```text
[ERROR] [MemAuto] Free: foreign pointer 0xXXXXXX magic=0xYYYY - ignored(leak)
```
- 日志点：`src/port/memory/cos_mem_auto.c` 的 `cos_free_core()` 与 `cos_realloc_core()`。
- 本项目累计触发 **81 次** foreign pointer 释放。

### 3. magic 值分析（关键判定技巧）
被 free 的指针头部 magic **没有一个是 cos 的 magic（`0xE5A0`）**，包括：
- `0x3f3f`：ESP-IDF 释放后的填充值 = **已被 free 过**（double-free 残留）。
- ASCII 数字串（`0x3132…`）：字符串数据覆盖。
- `0x0002`：恰好等于 LVGL 的 `LV_EVENT_CLICKED`(=2) 事件码 → foreign 指针很可能是 `lv_event_dsc_t`。
  - 结合 SNI-Context 大量 `ADD_RESOURCE: type=LV_EVENT_DSC(34)`，说明 LVGL 事件描述符被错误地交给 cos 释放。

**经验**：magic 不等于本分配器魔数 ≈ 100% 判定为「外来指针」，不要对其执行 free，否则会破坏系统堆（tlsf）。

---

## 三、根因

CantoMk6 的自动内存层（`cos_mem_auto.c`）用 **魔数 header** 包裹每块内存（8 字节对齐）：
```c
typedef struct {
    uint16_t magic;  // = COS_MEM_HEADER_MAGIC (0xE5A0)
    uint8_t  type;   // FAST(DRAM) / LARGE(PSRAM)
    uint8_t  pad;
    size_t   size;
} cos_mem_header_t;
```
- `cos_malloc` / `cos_free` 在前/后 8 字节读写这个 header。
- 但项目里**混用了多个分配器**：
  - `heap_caps`（ESP-IDF，`--wrap malloc`）
  - `jerry`（JS 引擎 context heap）
  - `cJSON`、`LVGL`（用 stdlib `malloc`/`strdup`/`free`）
  - CantoMk6 自己的 `cos_malloc`/`cos_free`
- 当某个模块的字符串用 `strdup`（libc `malloc`）分配，却被另一个模块当成 cos 指针 `cos_free` 时，header 里没有 `0xE5A0`，触发 foreign pointer 防护 → 拒绝并泄漏。

---

## 四、修复方案（已在 `cos_mem_auto.c` 落地）

### 1. free 路径：外来指针防护
```c
void cos_free_core(void *ptr) {
    COS_CHECK_PTR_RETURN(ptr);
    cos_mem_header_t *hdr = (cos_mem_header_t *)ptr - 1;
    if (hdr->magic != COS_MEM_HEADER_MAGIC) {
        COS_LOG_E("Free: foreign pointer %p magic=0x%04x - ignored(leak) caller=%p",
                  ptr, hdr->magic, __builtin_return_address(0));
        // 真实设备打印 backtrace，桌面模拟器逐层 __builtin_return_address
        return;  // 绝不 free 错位地址
    }
    // ... 正常释放
}
```

### 2. realloc 路径：优先信任 magic，而非 type 字节
```c
if (old_hdr->magic != COS_MEM_HEADER_MAGIC ||
    (old_hdr->type != FAST && old_hdr->type != LARGE)) {
    COS_LOG_E("Realloc: foreign pointer ... - alloc new, leak old");
    return cos_malloc_core(new_size);  // 分配新块保活，宁可泄漏旧块也不破坏双池
}
```
> 教训：外部块 header 的 type 字节可能**巧合等于 0/1**，所以不能只看 type，必须校验 magic。

### 3. 真实设备增加 backtrace
```c
#if COS_PLATFORM_ESP32
    esp_backtrace_print(6);
#else
    for (int i = 1; i <= 5; i++) {
        void *ra = __builtin_return_address(i);
        if (!ra) break;
        COS_LOG_E("  caller[%d]=%p", i, ra);
    }
#endif
```
> 注意：桌面模拟器没有 `heap_caps` 后端，`periodic memory report` 不可用，backtrace 只能靠 `__builtin_return_address` 逐层取。

### 4. DRAM 紧张时的回退策略（避免 NULL 传播）
- `cos_malloc_core` / `cos_malloc_zeroed_core`：DRAM 不足时**回退到 PSRAM 池**，而不是返回 NULL（NULL 向上游 LVGL/SNI 传播会破坏内存，表现为 JerryScript assert fatal code=120）。
- `cos_realloc_core`：in-place 失败时用 alloc+copy+free 兜底，同样不返回 NULL。

---

## 五、可复用排查套路（SOP）

1. **大日志不要硬读**：`memlog report every 1s.txt` 很长，用 `grep` / `.py` 脚本抽取 MemReport 序列，先画内存走势表，定位「哪个阶段开始掉」。
2. **看错误日志模式**：统计 `foreign pointer` 出现次数、magic 分布、caller 地址，归类「是什么类型的外来指针」。
3. **magic 反查类型**：magic 值若命中某个库的常量（如 `LV_EVENT_CLICKED=2`、`0x3f3f` 释放填充值），反推该指针来自哪个分配器。
4. **交叉比对资源登记**：对照 SNI-Context 的 `ADD_RESOURCE` / `RELEASE_RESOURCE` 日志，找「登记了但没按正确路径释放」的资源类型（如 `LV_EVENT_DSC`）。
5. **确认分配/释放是否成对同源**：找到 strdup / `malloc` 的调用点，确认释放点是否走同一分配器。
6. **在分配器边界加防护**：统一通过 magic header 识别本池指针，对外部指针拒绝操作 + 日志 + backtrace，既防崩溃又留痕。
7. **修复时宁漏勿崩**：实在无法安全回收的外来指针，记录泄漏并跳过 free，比破坏双池（tlsf/jerry heap）更可接受。

---

## 六、后续建议（未做，按需）

- 统一项目内存 API：明确「cos 模块只用 `cos_malloc/free`，LVGL/cJSON/jerry 用自己的分配器」，并封装适配层，杜绝混用。
- 给 LV_EVENT_DSC 等 LVGL 资源加 cos 包装，或显式用 `lv_..._remove_event_cb` 正确释放，而非交给 cos。
- 桌面模拟器也实现 `heap_caps` 桩，使 periodic memory report 可对比真实设备。

---

# Agent 经验总结：Canto Mk.6 UI 字号 / 圆屏布局 / JS APP 开发

> 来源于多轮 UI 调整（Alarm / Timer / Calendar / Breach 四款 JS APP + 系统键盘 C 组件）的真实开发。
> 目标：沉淀「240×240 圆屏字号体系、marquee 滚动、z 序/圆界、字体接入」的可复用套路。

---

## 一、字号体系（必读，避免瞎设数字）

### 1. 字号不是任意整数,必须落在 8 档区间
`src/ui/font/cos_font.h` 定义枚举,`src/ui/font/backend/cos_font_c_multi.c` 的 `_select_font()` 按区间映射：
```
size ≥ 30 → jbm_30
26..29   → jbm_26
22..25   → jbm_22
20..21   → jbm_20
18..19   → jbm_18
16..17   → jbm_16
13..15   → jbm_13
 ≤ 12    → jbm_10
```
**结论**：JS APP 里 `setFontSize(17)` 与 `setFontSize(16)` 渲染完全一样（都落 jbm_16）。想明显放大,必须跨档（如 16→18）。

### 2. 中文走 fallback 链,不是每个 jbm 都含汉字
- `jbm_10/13/16/18/20/22/26/30` 只含 ASCII；中文 fallback：
  - jbm_13 → `han_sans_13`（GB2312 一级 3755 字,RLE ~0.54MB flash）
  - jbm_16 → `han_sans_16`（177 常用字,小）
  - jbm_18/20/22 → `han_sans_22`（1MB 全量 GB2312）
  - jbm_26/30 → `cos_font_icon`（只有图标,无汉字！）
- **结论**：纯数字/拉丁文本（时间 `12:34`、序列 `1C 55`、终端 `ALL DAEMONS`）可用任意 jbm 档；含中文的 UI 文本别用 26/30 档,会不显示汉字。
- 字体源全部在 `resources/font/`,已显式接入 `port/esp32s3/main/CMakeLists.txt`（jbm_10/13/16/18/20/22/26/30 + han_sans_13/16/22 + icon）。

### 3. 用户口语「字再大/再小」的实际含义
- 「大一点」通常指**跨一档**（如 18→22）,不是 18→19（19 还是 jbm_18,看不出变化）。
- 反复出现的模式：Alarm 时间 22→26、Timer 时间 18→22、Calendar 日期 10→13、键盘 26→20、16。`setFontSize` 一律给 **档位边界值**（10/13/16/18/20/22/26）最稳。

---

## 二、圆屏布局红线（240×240,圆心 120,120,半径 120）

### 1. 任意 (x,y) 须验证在圆内
距离圆心 `d = sqrt((x-120)² + (y-120)²)`,且对象右/下边界也要满足 `d ≤ 120`。
- 关键行：y=206（底部）时圆界仅 `x ∈ [36, 204]`,左右各只有 36px 余量。
- 目标序列胶囊条 `x44..204`、宽 160 是贴底安全上限。
- **经验**：对象放在 y≥185 时,x 必须收缩到圆界内（如 36~44 起、右缘 ≤204）。

### 2. LVGL 默认裁剪溢出子对象
父对象（如终端窗口 `termBox`、节日条 `festBox`）默认 `OVERFLOW` 裁剪,子对象超出会被切掉。
- 滚动 label 直接挂 `pageHack`（full-screen,无裁剪）才不会被父容器裁。
- 注意父对象内的「底部提示」（如 `TAP TO RETRY`）y 坐标别超出父对象高,否则被裁。

### 3. 圆角边缘的视觉贴边
即使理论上在圆内（d<120）,贴边 0~10px 时电容屏显示会被圆边啃掉。目标序列最初 `TGT_X0=36` 用户反馈「最左序列出屏」,右移 8px 到 `44` 后解决。**结论**：圆屏元素左右各留 ≥8px 安全距。

---

## 三、z 序（覆盖关系）坑

### 1. LVGL 绘制顺序 = 父先于子,同父兄弟按创建顺序
后创建的对象盖在先创建的上面。
- **坑**：想让「状态文本 INSTALLED/FAILED」盖在「序列格子」上,但文本若作为胶囊条 `tb` 的子对象（tb 创建早于格子）,会被后创建的格子盖住。
- **修法**：状态文本改为 `pageHack` 直接子对象,且在格子循环**之后**创建（确保它在 last 兄弟之上）。

### 2. label 默认 CLICKABLE 吃掉父按钮点击
- 按钮内放 label,label 默认 `OBJ_FLAG_CLICKABLE` 会截获触摸事件,父按钮 `EVENT_PRESSED` 不触发。
- **修法**：`label.removeFlag(lv.OBJ_FLAG_CLICKABLE)`（本项目 `EVENT_CLICKED` 损坏,统一用 `EVENT_PRESSED`）。

---

## 四、Marquee 滚动（节日/长文本）

### 1. 错误方案：整字符窗口 + 重设文本
```js
pos++; festLbl.setText(full.substring(pos, pos+win));   // 90ms/tick
```
- 中文 13px → 144px/s 太快,且每 tick 重设文本只有 ~11fps 跳变,观感卡顿。

### 2. 正确方案：像素级整体平移 + 多段回绕
```js
var sep = "     ";
var segW = estW(s) + estW(sep);            // 13px 档:中文/全角 13px,ASCII 7px
festLbl.setWidth(3 * segW);
festLbl.setText(s + sep + s + sep + s);    // 3 段拼接,回绕后窗口仍有内容
var x = 6;
festMarq = new lv.timer(function () {
    x -= 1;                                // 1px/40ms ≈ 25px/s,顺滑
    if (x <= 6 - segW) x += segW;          // 滚完一段回绕,视觉无缝
    festLbl.setPos(x, 1);
}, 40, null);
```
- **要求**：`festLbl` 挂 `pageHack`（无裁剪）,且 `setLongMode(LABEL_LONG_CLIP)` 防换行。
- **用户偏好**：无论长短都滚（不要加「短文本静态」分支,实测会被判「又不滚了」）。

### 3. 终端窗口/状态行换行坑（重要）
- LVGL label 默认 `long_mode = WRAP`,文本超宽会换行,第二行被 label 高度裁掉。
- 现象：`resProgress` 显示 `ALL DAEMONS UPLOADED`,13px+字距2 ≈188px 超 184px → 换行,只看到 `ALL DAEMONS`,`UPLOADED` 被裁。
- **修法**：`setLongMode(LABEL_LONG_CLIP)` + 减小字距 + 必要时上移 y 坐标。

---

## 五、系统键盘字号（C 组件）

`src/ui/widgets/keyboard/cos_round_keyboard.c`：
- 字母/数字/符号：`COS_FONT_SIZE_LARGE_MINUS`(22) → `COS_FONT_SIZE_SMALL`(20)
- 中文候选 / 模式键：`COS_FONT_SIZE_TALL`(18) → `COS_FONT_SIZE_EXTRA_SMALL`(16)
- 改 C 组件后需重新编译固件（不是 JS,不能热更）。

---

## 六、验证清单（每次 UI 改动后）

1. `node --check apps/<app>/main.js`（JS 语法）。
2. `read_lints` 看 JS/C 报错。
3. 圆屏元素：手算 `(x-120)²+(y-120)² ≤ 120²` 且边界也满足。
4. 字号值是否落在 8 档区间;含中文则避开 jbm_26/30。
5. 覆盖文本是否创建在正确 z 序（挂在无裁剪父对象、晚于被盖对象创建）。
6. 长文本 label 是否 `setLongMode(CLIP)`（防换行裁切）。
7. C 改动（系统组件）需走 ESP-IDF 完整编译,桌面模拟器无 heap_caps 后端,内存日志不可比。

---

## 七、用户反馈模式（沟通经验）

- 用户会反复微调字号（「再大一点」「不够大」）→ 默认给**跨档**值,而非微调边界内数字。
- 圆屏贴边 / 被裁 / 不滚 → 多数根因是：圆界超界、父对象裁剪、label 默认 WRAP、z 序错。先查这四类,不要急着重排布局。
- 参考外部仓库（如 `third_party/cyberpunk2077-breach-protocol-for-view` 的 `MatrixFinish/consts.ts`、`Sequence.tsx`）时,要**照抄其状态机语义**（左对齐+offset 缩进、逐序列锁定、混合终端颜色）,而不是简化成「一律成功/失败」。

---

# Agent 经验总结：JS APP（`.eapk`）编写 / 打包 / 注册 / 加载 / 挂载 / 图标展示

> 来源于对 `scripts/cos_pkg_builder.py`、`src/services/plugin/cos_plugin_manager.c`、`src/framework/app/cos_app.c`、`src/ui/launcher/cos_launcher_v1.c`、`src/framework/app/cos_app.h` 的源码梳理。
> 目标：沉淀「一个 JS APP 从源码到出现在 Launcher 并能点击运行」的完整链路,避免每次改 APP 都重新摸索。

---

## 一、APP 源码三件套（如何编写）

每个 APP 是一个**目录**,固定三件套（宏见 `src/framework/app/cos_app.h`）：

```
apps/<name>/
├── manifest.json   # 必填: id / name / version / minApiLevel / targetApiLevel
├── main.js         # 固定入口 COS_APP_SCRIPT_ENTRY_FILE_NAME
└── icon.bin        # 48×48 RGBA PNG 图标 COS_APP_ICON_FILE_NAME
```

- `manifest.json`：`id` 用域名式（`com.cantomk6.alarm`）；`minApiLevel`/`targetApiLevel` 当前样例都填 `0`；打包器 `read_manifest()` 校验这 5 个字段缺一则报错。无 `entry` 字段概念,入口恒为 `main.js`。
- 逻辑用 **JerryScript**（JS 引擎）执行,不支持 `entry` 自定义。
- 示例 manifest 见 `apps/alarm/manifest.json`。

## 二、打包（如何生成 `.eapk`）

`scripts/cos_pkg_builder.py` 把目录打成带 `EAPK` magic 的二进制包：header(name/id/version/apiLevel) + 文件表 + 文件体。

```bash
python3.11 scripts/cos_pkg_builder.py apps/alarm eapk-target/alarm.eapk --type app
```

- `--type app` → `EAPK`;`watchface` → `EWPK`。
- **模拟器**：CMake 为每个 app 定义 `<id>_eapk` 目标,POST_BUILD 自动把 `.eapk` 复制到模拟 SD 卡 `sdcard/apps/`,只改 JS 无需重编 C：
  ```bash
  cmake --build simulator/build --target alarm_eapk -j 8
  ```
- **真机 ESP32-S3**：需手动把 `.eapk` 复制到 SD 卡根目录 `apps/` 文件夹,开机或 `plugin scan` 自动安装。

## 三、路径常量（关键,来自 `cos_storage_paths.h`）

| 环节 | 路径 |
|---|---|
| SD 安装源（模拟器自动 / 真机手动） | `/sdcard/apps/*.eapk` |
| 安装解包目录（运行实例实际读取） | `/.sys/app/apps/<pkg_id>/`（含 manifest+main.js+icon.bin） |
| APP 数据目录 | `/.sys/app/app_data/<pkg_id>/` |
| Launcher 图标 | `<安装目录>/icon.bin`（48×48 RGBA PNG） |

> 运行实例读的是**解包目录**,不是 SD 上的 `.eapk`。改了 JS 重打包后若运行没变：删除该 app 的安装子目录再启动（boot 重装）,或 `plugin scan --force`（BUILD.md §5）。

## 四、注册（Plugin Manager 扫描）

`src/services/plugin/cos_plugin_manager.c`：boot 时 `cos_core.c` → `cos_plugin_manager_init()` → `scan(false)`：

1. 打开 `COS_SD_APPS_DIR`,筛 `.eapk`/`.ewpk`;**SD 缺失不算错误**（Shell 仍可用,这是 Core 救援入口原则）。
2. 读包头 `cos_pkg_read_header()` 取 `pkg_id` 去重：`cos_app_list_contains(id)` 且安装目录内 `manifest.json` 存在 → skip（幂等）。
3. 否则 `cos_app_install(full)` → `cos_pkg_mgr_unpack()` 解包到 `/.sys/app/apps/<pkg_id>/`。

Shell 手动触发：
```
plugin scan            # 只装新包
plugin scan --force    # 强制重装(用于更新后的包)
app list / app start <id> / app stop <id> / app disable <id>
```

## 五、加载与运行（`cos_app.c`）

`cos_app_install()`：

- 校验 `pkg_id` 合法（`cos_storage_is_valid_filename`）、`min_api_level ≤ CANTOMK6_OS_API_LEVEL`,否则返回 `COS_ERR_SDK_VERSION`（`cos_app.c:537`）。
- 解包到 `COS_APP_INSTALLED_DIR/<pkg_id>`,创建 `app_data/<pkg_id>`,加入 order 列表后 `_cos_app_list_refresh()`（同时并入系统内置 app `COS_SYS_APP_*` 与原生 C app `COS_NATIVE_APP_*`）。
- 发 `COS_EVENT_APP_INSTALLED` 事件 → Launcher 收到后重建。
- 运行时：Launcher 经 `cos_app_launch_immediately(id)` → script engine 从 `<安装目录>/main.js` 用 JerryScript 执行。

## 六、挂到 APP 页 & 展示图标（Launcher）

`src/ui/launcher/cos_launcher_v1.c`（默认 v2 走 `cos_launcher_build_home`,逻辑相同）：

- 收集：`cos_app_get_installed()` + `cos_app_list_get_id(i)` 遍历,加入 `s_apps[]`（`kind = LAUNCHER_APP_KIND_PLUGIN`,带 `app_id`）；系统 Gallery/Album/Files 为本地 native。
- 图标：对每个 plugin 拼 `COS_APP_INSTALLED_DIR "<id>/" COS_APP_ICON_FILE_NAME`,`cos_storage_is_file` 存在则作为该格图标,否则 `NULL`（占位白格）。
- 渲染：`cos_framework_home_create(parent, profile, names, icons)` 生成网格;卡片点击 → `cos_app_launch_immediately(id)`。
- 实时重建：安装/卸载事件触发 `cos_launcher_rebuild()`。

**图标生成**：`scripts/icon/sync_app_icons.py` 把 `resources/images/icon/*.webp`(512px 透明) 缩到 **48×48 RGBA PNG** 写入各 app `icon.bin`,并同步到模拟器运行 FS。
> 重要：LVGL fork 只能解 PNG（lodepng）,**不能解 webp**。图标必须是 `icon.bin`(PNG),不是 webp。

## 七、验证清单（每次改 APP 后）

1. `node --check apps/<app>/main.js`（JS 语法）。
2. 重新打包：`python3.11 scripts/cos_pkg_builder.py apps/<app> eapk-target/<app>.eapk --type app`。
3. 模拟器走 `<id>_eapk` 目标（自动复制到 SD 卡）；真机手动拷 `.eapk` 到 SD `apps/`。
4. 运行实例读的是解包目录 `/.sys/app/apps/<id>/`,改包后务必 `plugin scan --force` 或删安装目录重启,否则旧包仍生效。
5. 图标不显示：确认 `icon.bin` 是 48×48 RGBA **PNG**（非 webp）,且路径在 `<安装目录>/icon.bin`、`cos_storage_is_file` 为真。
6. 启动失败：查 `minApiLevel` 是否 ≤ `CANTOMK6_OS_API_LEVEL`;manifest 5 字段是否齐全。

## 八、一句话总结

`cos_pkg_builder.py` 打包 JS 目录为 `.eapk` → 放到 SD 卡 `apps/`（模拟器自动、真机手动）→ 开机或 `plugin scan` 自动解包安装到 `/.sys/app/apps/<pkg_id>/` → Launcher 列出并点击运行 `main.js` → 图标从同目录 `icon.bin`(48×48 PNG) 读取。

## 九、原生 C APP 重写经验（Texthub，2026-08）

### 9.1 为什么 texthub JS app 会 OOM 崩溃

旧版 `apps/texthub`（JS/JerryScript）启动即遍历 `/sdcard/texthub/` 下**几万个文件**，
同步建数组塞进固定 **512KB JerryScript heap**，日志先是大量 `[MemAuto]` 分配，随后
`JERRY_FATAL_OUT_OF_MEMORY`。教训：**JS runtime 的堆是固定大小的，禁止在 JS 里做大目录全量枚举**；
数据量大、需要低延迟 IO 的 APP 直接用 C 重写（参考 album：JS → C 的成功先例）。

### 9.2 原生 C APP 注册方式（三处，缺一不可）

1. `src/framework/app/cos_app_list.h`：枚举加 `COS_NATIVE_APP_TEXTHUB`（`COS_NATIVE_APP_LAST` 自动 +1）。
2. `src/framework/app/cos_app_list.c`：三数组同步加
   `cos_native_app_id_list[] = {..., "com.cantomk6.texthub"}`、
   `cos_native_app_icon_list[] = {..., COS_IMG_TEXTHUB}`、
   `cos_native_app_entry_list[] = {..., cos_texthub_enter}`（数组大小 = `COS_NATIVE_APP_LAST`）。
3. `src/ui/widgets/image/cos_image_resuorces.h`（注意拼写 resuorces）：
   `#define COS_IMG_TEXTHUB "/sdcard/theme/icons/texthub.bin"` —— **图标从 SD 卡读**，不是 Flash。

**编译**：`COS_CORE_SRCS` 是 `GLOB_RECURSE src/**/*.c`，新 C app 丢进 `src/apps/<name>/` 自动编译，**不用改 CMake**。

### 9.3 图标生成

`scripts/icon/webp2bin.py` 的 `SYSTEM_ICONS` 加 `"texthub": ("texthub", 48)` →
`python3 scripts/icon/webp2bin.py texthub --force` 生成 `resources/images/icon/bin/texthub.bin`
（LVGL 二进制格式：12B 头 + ARGB8888）。**烧录时需手动把该 .bin 拷到 SD 卡 `/sdcard/theme/icons/`**。

### 9.4 关键 API 确认（均已编译验证）

- 存储：`cos_storage_file_open_read/close/seek(fp,uint32_t)/read(fp,buf,size)→ssize_t/size(fp,&u32)`、
  `cos_storage_dir_open/read(dir,buf,size)/close`、`cos_storage_is_dir/is_file`、
  `cos_storage_mkdir_recursive`、`cos_storage_read_file/write_file`、`COS_FILE_INVALID`（cos_fs_port.h）。
- 内存：`cos_malloc/cos_malloc_zeroed/cos_strdup/cos_realloc/cos_free`（cos_mem.h）。
- 常量：`COS_FS_PATH_MAX=256`、`COS_FS_NAME_MAX=256`（cos_config_defaults.h）。
- 圆屏：`cos_round_clip(lv_obj_t*)`。
- 字体：**直接 `&cos_font_jbm_13` 会编译错**（jbm 字体在 cos_font_c_multi.c 才 `LV_FONT_DECLARE`），
  一律用 `cos_label_set_font_size(lbl, COS_FONT_SIZE_MICRO/TINY)`（13px=MICRO 档 jbm_13、10px=TINY 档 jbm_10，自带 han_sans 中文 fallback）。
- 图标字体：`COS_FONT_ICON` 是 `lv_font_t` 结构体，**必须 `&COS_FONT_ICON`** 传给 `lv_obj_set_style_text_font`。

### 9.5 踩坑记录

- `lv_obj_scroll_to_bottom()` **不存在**（LVGL9），滚到底用 `lv_obj_scroll_to_y(obj, LV_COORD_MAX, LV_ANIM_OFF)`（内部 clamp）。
- `lv_obj_add_event_cb` 的 user_data 是 `void*`，回调签名参数不要写 `const void*`。
- Xtensa 上 `uint32_t` = `long unsigned int`，snprintf 用 `%u` 要 cast `(unsigned)`。
- LVGL9 事件冒泡：子对象默认无 `LV_OBJ_FLAG_EVENT_BUBBLE`，弹层 panel 点击不会冒泡到下方 mask，无需手动拦事件。
- label 要可点击响应父级时：`lv_obj_remove_flag(lbl, LV_OBJ_FLAG_CLICKABLE)`，否则子 label 截走父按钮的点击。

### 9.6 Texthub C 版设计（懒加载 + 分块）

- **FM 弹层**：树节点按需加载，只对展开的目录 `cos_storage_dir_open`；收起/关闭时 `cos_free` 子树。
  根目录固定在 `/sdcard/texthub/`，可递归展开任意子目录（深度上限 6、单目录 300 条上限防爆）。
- **大文件分块**：≤128KB 一次读入；更大按 16KB 段（行对齐）随滚动加载，
  `LV_EVENT_SCROLL_END` 检测 `scroll_y >= scroll_bottom-6` 翻段、顶部 `<=0` 回段。
- **历史**：打开文件即写 `/sdcard/history/texthub/latest.txt`，启动先读并校验 `以 /sdcard/texthub/ 开头 && 是文件`，否则打开 FM。
- UI 全英文、控件疏松（行高 36）；文件名超长用 `LV_LABEL_LONG_MODE_SCROLL_CIRCULAR` 跑马灯；
  目录行右侧箭头用 `RI_ARROW_RIGHT_S_LINE/DOWN_S_LINE`，关闭用 `RI_CLOSE_FILL`（均在 cos_font_icon.c 子集，**不要在 C 里用子集外码点**，会显示空白）。

## 十、LVGL 显示性能优化（参考 Seeed lvgl_workshop，2026-08）

参考:wiki.seeedstudio.com/round_display_animation_workshop(7-9FPS→30FPS) + 本地
third_party/lvgl_workshop-for-view(仅参考,不改)。Canto Mk.6 已实施的项:

### 10.1 已实施(全部编译验证)

1. **CPU 240MHz**:sdkconfig `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240`
   (原 160MHz,渲染是 CPU 密集型)。CPU 频率改 sdkconfig 即可,IDF 自动重编。
2. **编译优化 -Og→PERF(-O2)**:`CONFIG_COMPILER_OPTIMIZATION_PERF=y`。
   **副作用**:-O2 开启 `-Werror=format-truncation` 等优化类警告,原项目大量
   snprintf 截断(UI 场景可接受)会编译失败——在 `port/esp32s3/main/CMakeLists.txt`
   的警告抑制列表追加 `-Wno-error=format-truncation/-Wno-error=array-bounds/
   -Wno-error=stringop-overflow/-Wno-error=maybe-uninitialized`(遵循该项目
   "不改原代码、用编译选项抑制"的既有约定)。
3. **异步 DMA flush**(最大收益):`spi_device_queue_trans` + `post_cb`。
   - 同步 `spi_device_transmit` 让 CPU 在 flush 期间空转,双缓冲形同虚设;
     异步后渲染 buffer B 与 buffer A 的 DMA 传输并行。
   - `spi_transaction_t` 必须用**静态数组**(按 slot 索引),不能是栈上局部
     (queue_trans 异步,事务结构在传输完成前必须有效)。
   - `post_cb`(设备级,SPI 驱动任务上下文,非 ISR)里调
     `lv_display_flush_ready((lv_display_t*)t->user)`(t->user 存 disp)。
   - 双 slot 轮换:LVGL 双缓冲最多 2 个 flush 在途,2 块 internal DMA 缓冲恰好匹配。
   - 失败回退:queue 失败时同步 transmit + flush_ready,保证画面不丢。
4. **SWAR 字节交换**:GC9A01 需大端 RGB565,flush 前交换。32-bit 一次换 2 像素:
   `((v & 0xFF00FF00) >> 8) | ((v & 0x00FF00FF) << 8)`,8 路展开,比逐 16-bit 快数倍
   (Xtensa 无 SIMD 指令集扩展)。
5. **内部 DMA 缓冲双 slot**:`s_spi_flush_buf[2][19200]`(DRAM_ATTR, aligned(4)),
   共 38.4KB internal DRAM(原 19.2KB,净增 19.2KB)——因 SPI DMA 不认 PSRAM 地址,
   LVGL PSRAM buffer 必须 memcpy 到 internal 缓冲(直接当 tx_buffer 会让驱动内部
   临时 malloc 失败 ESP_ERR_NO_MEM)。

### 10.2 明确不做/放弃的

- **LTO:IDF v5.3 已移除官方 LTO 支持**(无 Kconfig、无文档),sdkconfig 手写
  `CONFIG_COMPILER_OPTIMIZATION_LTO=y` 会被 reconfigure 静默清除。手动 -flto
  是实验性的,与 IDF 链接系统(--wrap=malloc 等)兼容性风险高,放弃。
- **SPI 频率 26→40/80MHz**:教程 Phase 2 推荐 80MHz,但本项目 LCD 与 SD 卡
  共用 SPI3 总线,提频影响 SD 时序稳定性,属硬件时序改动,需真机验证后才可动。
- **LV_COLOR_16_SWAP**:曾造成双重交换纯色错乱,维持 flush_cb 手动交换(现在
  是 SWAR 版本,开销已很低)。
- **ESP32-S3 SIMD 补丁(lvgl_s3_simd_patch)**:教程配套,需第三方 patch,
  本地 third_party 无此补丁,不引入。

### 10.3 验证结果

- 固件 5.47MB(< 7.44MB 工厂分区),LTO/-O2 后体积略减。
- 编译产物确认:`build/config/sdkconfig.h` 有 CPU 240 + PERF;
  elf 的 `s_spi_flush_buf` 0x9600(双 slot)在 internal DRAM。
- 预期:渲染与传输并行 + CPU 提速 1.5x,动画帧率显著提升(真机 FPS 待验证)。

### 10.4 真机踩坑:异步 flush 与同步命令混用崩溃(2026-08-27 修复)

**症状**:烧录后 `assert failed: spi_device_transmit spi_master.c:1266
(ret_trans == trans_desc)`,崩溃栈在 flush_cb → display_set_window →
display_send_cmd → spi_device_transmit。

**根因**(IDF esp_driver_spi v5.x):
- `spi_device_transmit`(同步)内部是"queue 一份栈上拷贝 + get_trans_result
  取回第一个完成的事务 + 断言取回的就是自己"。它**隐含假设队列里没有
  其他 pending 事务**。
- 异步 flush(queue_trans 的像素事务还挂在队列/正在传输)时,flush_cb 再调
  同步 transmit 发窗口命令 → get_trans_result 先取回异步像素事务 → 断言失败。

**教训/方案**(照 IDF esp_lcd_panel_io_spi 的 lcd_spi_trans_descriptor_t 重写):
1. **所有事务(含窗口命令)都用 queue_trans 排队**,FIFO 保证命令在像素前;
   绝不在有在途事务时用同步 spi_device_transmit。
2. **事务级区分**:IDF v5.x 的 spi_transaction_t 没有事务级 pre_cb/post_cb,
   只有设备级(spi_device_interface_config_t,每事务都触发,ISR 上下文)。
   做法:自定义描述符,spi_transaction_t 作为第一个成员,pre_cb 里
   container_of 还原描述符,读 dc_level 位切换 DC 引脚(异步安全,无队列竞态)。
3. **flush 完成同步不用 ISR 里的 lv_display_flush_ready**——LVGL 的
   wait_for_flushing 支持 flush_wait_cb(lv_display_set_flush_wait_cb):
   在 LVGL 任务上下文用 `spi_device_get_trans_result` 循环取回在途事务
   (pending 计数),LVGL 随后自动清 disp->flushing。避开 ISR 调 LVGL
   timer resume 的断言/竞态风险,且渲染下一帧与上一帧 DMA 并行(收益保留)。
4. 在途事务计数(volatile int)仅 LVGL 任务单线程访问,无需原子。

**性能验证**:LVGL 9 双缓冲 partial 模式,每次 draw_buf_flush 前都调
wait_for_flushing → flush_wait_cb;渲染 B 与 A 的 DMA 并行,wait 只在
渲染完成后检查(若 A 已完则零等待),总帧时 ≈ max(render, xfer) + xfer。

### 10.5 真机踩坑:check_trans_valid 会改写描述符的 rxlength(2026-08-27 修复)

**症状**:稳定复现 `spi_master: check_trans_valid(1039): rx length > tx length
in full duplex mode` + `GC9A01: flush queue failed (5/6 queued)`。6 个事务中
只有最后 1 个(像素,length 每帧变化)被拒,命令事务(length 固定)正常。

**根因**(esp_driver_spi/src/gpspi/spi_master.c check_trans_valid,~line 1063):
```c
//In Full duplex mode, default rxlength to be the same as length, if not filled in.
if (trans_desc->rxlength == 0 && !is_half_duplex) {
    trans_desc->rxlength = trans_desc->length;   // 直接改写传入的描述符!
}
```
全双工下驱动把 rxlength==0 自动改写为 length(MISO 相位需等长)。若复用
描述符且每次只重写 length:上一帧的大 length 残留在 rxlength 里,本帧 partial
区域变小时 `rxlength > length` → 1039 行拒绝。

**修复**:每帧整体 memset 描述符(清零 rxlength),再重设 length/tx_buffer/
dc_level。注意 check_trans_valid 在 queue 时与 ISR 执行时都会改描述符,
对复用描述符这是确定性副作用,不是偶然内存破坏。

**通用教训**:复用 spi_transaction_t 时,任何被驱动读取/改写的字段都要每帧
重建;不要只改自己关心的字段。queue 前描述符的 length/rxlength/flags
必须是干净的"新建"状态。

## 十一、Texthub 文件树看不到文件的 Bug（2026-08-27 修复）

### 11.1 症状

进入 Texthub（原生 C app,`src/apps/texthub/cos_texthub.c`）后,FM 文件树弹层能显示
目录层级(`texthub/` → `Global Text Archive...` → `03_FINISHED...` → `Art/`),
但**目录里的 `.txt`/`.md` 文件永远不出现在列表里**,看起来"看不到文件"。

### 11.2 排查过程（与 SPI 显示问题无关）

- 一开始怀疑 SD 挂载/读取问题,但日志 `[LVGL_FS] open path: /sdcard/theme/icons/album.bin`
  成功,说明 SD 挂载与 `cos_storage_*` 读取链路正常。
- `COS_FS_NAME_MAX=256`、`COS_FS_PATH_MAX=256`(cos_config_defaults.h),
  长目录名/长路径不会截断;目录树最深 4 层,未超 `TH_FM_DEPTH_MAX=6`,路径长度也未超 256。
- 排除显示层:同一时间点没有 `flush queue failed` 日志,UI 标题渲染正常 → 与第 10.4/10.5
  的 SPI 问题是两个独立维度(一个是驱动丢帧,一个是应用数据层内容缺失)。

### 11.3 根因（一个被忽略的过滤条件）

`_fm_build_items()` 把**所有非目录节点**直接从可见列表排除:

```c
static void _fm_build_items(th_node_t *n, int depth, int *cnt)
{
    if (*cnt >= TH_FM_MAX_VISIBLE) return;
    if (!n || !n->is_dir) return;          // ← bug:文件节点直接 return,进不了 s_fm_items
    ...
}
```

而 `_fm_rebuild()` 的渲染循环里其实已经写好了文件行分支(白色文件名、点击 `_open_path`),
但文件永远不被加入 `s_fm_items`,那个分支成了死代码。
`_fm_node_load()` 的 pass1/pass2 分别 `cos_storage_dir_open/close`,目录枚举本身正确
(子目录和 `.txt/.md` 都保留,其余文件按 `_is_text_ext` 过滤),问题仅出在"可见列表构建"这一层。

**修复**:让文件节点也进入可见列表,只有目录才递归展开子节点:

```c
static void _fm_build_items(th_node_t *n, int depth, int *cnt)
{
    if (*cnt >= TH_FM_MAX_VISIBLE) *cnt >= TH_FM_MAX_VISIBLE) return;
    if (!n) return;
    s_fm_items[*cnt].node = n;
    s_fm_items[*cnt].depth = depth;
    (*cnt)++;

    /* only directories recurse (files are leaves: click opens them) */
    if (n->is_dir && n->expanded && n->children) {
        for (int i = 0; i < n->child_count && *cnt < TH_FM_MAX_VISIBLE; i++) {
            _fm_build_items(&n->children[i], depth + 1, cnt);
        }
    }
}
```

### 11.4 通用教训

1. **"渲染循环有、收集循环没有"是典型死代码陷阱**:先确认数据是否进了被遍历的数组,
   再调渲染细节。两层逻辑(`build_items` 收集 / `rebuild` 渲染)不一致时,优先查收集层。
2. **懒加载树的设计语义**:本文件树是一次展开一层(`expanded` 才递归),不是一次性全量
   扫描。这与第 9.1 的教训一致——JS 全量枚举几万文件会 OOM,所以改成 C + 懒加载。
   用户说"不会递归目录吗"时,要区分"设计上不递归(每次只读一层)"与"递归了但文件没显示"。
3. **目录过滤 vs 显示过滤要分开**:枚举时(`_fm_node_load`)按 `_is_text_ext` 过滤非文本文件是合理的;
   但"显示在树上"的过滤(`_fm_build_items`)不应再加一道 `!is_dir` 的硬排除——否则叶子节点消失。
4. **逐层展开交互**:修复后需用户手动点击目录展开;若需要"进来直接平铺所有 txt",应另加
   扁平浏览模式,而不是把懒加载改成全量(会回到 OOM 老路)。

### 11.5 验证清单（树/列表类 UI）

- 渲染前有 `items` 计数是否 > 0:用 `COS_LOG_I("fm items=%d", s_fm_item_count)` 打点,
  确认收集层真的产出了条目(而非渲染层没画出来)。
- 区分两类"看不到":空数据(收集返回 0) vs 空渲染(数据有但没画)。先打印数据量再查绘制。
- 混合"容器展开 + 叶子操作"的树,展开回调只改 `expanded` 标记然后 `_fm_rebuild()`,
  不要在展开回调里直接手动增删行,,统一走重建路径最稳。

---

## 十二、Album C 重写：懒加载文件管理器 + 历史记录 + 字母键盘密码（2026-08）

> 目标：把 Album 从「单目录平铺 + 无导航」改造成「仿 Texthub 文件管理器 + 历史恢复 + 单目录浏览」，
> 同时把关屏密码（settings/pwd 与 lock page）从数字键盘升级为共享字母键盘（任意字符）。
> 来源：真实改写 `src/apps/album/cos_album.c`、`src/apps/settings/cos_settings.c`、`src/ui/pages/lock/cos_lock_page.c`。

### 12.1 总体改动范围（含一处 app 外修改）

| 文件 | 归属 | 改动 |
|---|---|---|
| `src/apps/album/cos_album.c` | app 内 | 新增懒加载文件管理器、history、单目录扫描 |
| `src/apps/settings/cos_settings.c` | app 内 | 密码输入改用 `cos_input_page` 共享键盘（任意字符） |
| `src/ui/pages/lock/cos_lock_page.c` | **app 外** | 锁屏验证键盘换成同一个共享圆键盘（用户已确认） |

**app 外修改原因**：密码改为字母键盘后，锁屏原 numpad 无法输入字母密码，必须同步替换，否则字母密码无法解锁。

### 12.2 Album C 文件管理器设计（复用 Texthub FM 套路）

- **复用而非复制**：Album 的 `_fm_*` 系列（`_fm_node_load` 懒加载、`_fm_build_items` 收集、`_fm_rebuild` 渲染、`_fm_children_free` 释放子树）直接移植自 Texthub，仅做三处定制：
  1. 过滤规则：`_is_image_ext`（`.jpg/.jpeg/.png`），且 `_is_dir || image` 才入树（参考 11.4 教训：**叶子节点必须进可见列表**）。
  2. 根目录固定 `/sdcard/album/`，只浏览相册目录（符合 Album 定位）。
  3. 行高 36px（疏松），目录在前按名排序（`qsort` + `_fm_cmp`：目录优先、同类型 `strcasecmp`）。
- **历史恢复**（仿 Texthub）：打开图片即写 `/sdcard/history/album/history.txt`；启动先读并校验「前缀 `/sdcard/album/` + `cos_storage_is_file`」，合法则直接打开，否则进 FM。删除图片后 history 指向已删文件 → 下次启动校验失败 → 自动进 FM。
- **单目录浏览**：原 Album 是「递归扫描全部图片」，改为「打开某图 → 取其目录 → 扫描该目录图片 → 定位该图」。翻页列表只是当前目录的平铺数组（仍按名排序），不再是全文件系统递归（避免 JS 版 OOM 老路，见 9.1）。

### 12.3 查看器缩放/平移手势（单点触摸硬件）

- 硬件只有单点触摸（CHSC6X），**无 pinch**，所以用「tap 切换 zoom 档 / drag 平移」模拟：
  - `_img_event_cb` 在 `PRESSED` 记录起点；`PRESSING` 超 8px 判为拖拽；`RELEASED` 若无拖拽则切 zoom。
  - zoom 用 `ALBUM_ZOOM_LEVELS[] = {256,384,512,768}`（Q16 倍率），`lv_image_set_scale`；放大后图片溢出圆 clip，拖动改 `lv_obj_set_x/y` 实现 pan。`_apply_view` 里先按 `_fit_scale` 求基准倍率，再乘 zoom，并对 pan 做 clamp 防止露边。
  - **放大时右滑 = 拖图看细节**，故 `_swipe_back_cb` 在 `s_zoom_idx>0` 时返回 `true`（吞掉系统退出手势）；未放大时仍允许右滑退出。

### 12.4 密码改用共享字母键盘（settings + 锁屏）

- `cos_input_page` 是 WiFi/Alarm 共用的输入框页面（圆键盘），API：
  ```c
  typedef enum { COS_INPUT_TEXT, COS_INPUT_PASSWORD } cos_input_mode_t;
  lv_obj_t *cos_input_page_enter(const char *title, int max_len, cos_input_mode_t mode,
                                cos_input_result_cb_t cb, const char *init);
  ```
  `@ok`/`@cancel` 键分别发 `LV_EVENT_READY` / LVGL 内置 cancel 事件（已实测）。
- **settings/pwd**（`cos_settings.c`）：移除 Simple(4/6位) 开关；密码可为任意字符；流程 = 三步状态机（`COS_PWD_STEP_NEW_1/NEW_2` 或 `CHANGE_OLD/NEW_1/NEW_2`）；旧密码错 3 次中止；空密码拒绝；用 `cos_malloc`+`memcpy` 存密码（不要用 `cos_strdup` 混入 libc 分配器，见第一节跨堆教训）。
- **锁屏**（`cos_lock_page.c`）同步换键盘：移除 `cos_numpad` 依赖，改用 `cos_round_keyboard_create` + `lv_textarea`（password mode）；`@ok` 触发验证；错误时 shake（lv_anim）+ 红字 + 清空；布局按 240×240 下半屏定位（键盘 y=120~240，输入框 y<120）。

### 12.5 验证 / 踩坑

- **编译前必查的前向声明**：C 里「使用在定义之前」的函数要显式前向声明，否则 ESP-IDF（`-Werror` 隐含）报 implicit declaration。`_show_current` 被 `_open_image_path` 调用、`_fm_open` 被 `_fm_open_cb` 调用，二者定义均在调用点之后，必须加 `static void xxx(void);` 前向声明（lint 工具不一定报，但编译器会）。
- **图标仅能用 cos_font_icon 子集**：`RI_*_LINE/FILL` 等码点来自 `src/ui/symbol/cos_icon.h`，C 里引用前必须 `search_content` 确认宏存在；用子集外码点会显示空白。本次用到：`RI_FOLDER_3_LINE`、`RI_ARROW_DOWN_S_LINE`、`RI_ARROW_RIGHT_S_LINE`、`RI_CLOSE_FILL`、`RI_DELETE_BIN_5_LINE`、`RI_KEYBOARD_BOX_FILL`。
- **字体**：`lv_font_montserrat_12/14/16` 已在 `port/esp32s3/main/lv_conf.h` 启用（`LV_FONT_MONTSERRAT_12/14 = 1`），可直接 `&lv_font_montserrat_14`；但若不确定，优先用 `cos_label_set_font_size(lbl, COS_FONT_SIZE_*)` 自动选档（见第二节）。
- **LVGL9 API 确认**：`lv_image_decoder_get_info(path, &hdr)`、`lv_sqrt32`、`lv_obj_set_style_bg_opa(mask, 160, 0)`（0~255 合法）均可用；`lv_textarea_set_placeholder_text` 在 password mode 下显示正常。
- **history 校验**：读文件后必须 `cos_free`（`cos_storage_read_file` 返回 malloc 内存）；路径结尾 `\n` 要 trim，否则前缀比较失败。
- 编译命令：`cd port/esp32s3 && source ~/esp/esp-idf/export.sh && idf.py build`（整固件重编，不能热更）。唯一残留 warning 是无关的原 `_bt_paired_fill` snprintf 截断，非本次改动。

### 12.6 字节级教训

- 「复用既有实现」永远先做最小必要改造：本会话 Album 的 FM 直接复用 Texthub 的两层模型（collect vs render），只改过滤/根/行高，避开 11.4 记录的「叶子节点被硬排除」坑。
- app 内改动与 app 外改动要分清并在总结里单列；底层（锁屏页）改动需用户明确同意，否则优先只改 app 内。

---

## 十三、Album 大图解码失败（TJpgDec scale 语义，2026-08-27 修复）

### 13.1 症状

打开一张 1920×1080 JPEG（如 Cyberpunk 游戏截图）时,Album 提示「解码失败」,退出回 Launcher。日志:

```text
Album: decode /sdcard/album//_1920x1080Corporate_Pl_q70_1920x1080.jpg
Album: jpeg 1920x1079 scale=4 -> 480x269
Album: jd_decomp FAIL rc=5 w=1920 h=1079 scale=4
```

而 ≤1024 宽的小图（scale≤2）能正常显示。

### 13.2 排查过程

1. `jd_prepare` 成功、`MemAuto` 内存分配成功(258248 字节,PSRAM 充足)、`cos_storage` I/O 正常
   → 不是内存、不是 IO、不是文件格式问题。
2. **rc=5 = JDR_PAR(参数错误)**,失败点在 `jd_decomp` 入口,而非解码过程。
3. 查 `tjpgd.c` 的 `jd_decomp` 第一行:
   ```c
   if(scale > (JD_USE_SCALE ? 3 : 0)) return JDR_PAR;
   ```
   TJpgDec 的 `scale` 参数是**右移位数 0~3**:`0=原图 / 1=1/2 / 2=1/4 / 3=1/8`,**最大 3**。
4. 原 Album 的 `_decode_jpeg` 把 scale 当成 "缩小倍数" 从 1 左移(1→2→4→8):
   ```c
   uint8_t scale = 1;
   while (scale < 8 && (w / scale > ALBUM_DECODE_MAX || h / scale > ALBUM_DECODE_MAX)) {
       scale <<= 1;
   }
   ```
   1920×1079 → scale=4 → 超出 3 → `JDR_PAR`。**所有 1025~4096 宽的图都必然失败。**

### 13.3 根因

**API 语义混淆**:把 TJpgDec 的 `scale`(右移位数 0~3)误当成"缩小分母倍"(1/2/4/8)。
这是第三方库(TJpgDec)的约定,不是 Album 自己定义的缩放逻辑,必须先读库源码确认参数语义。

**附带发现**:`_jd_out` 的边界块行距 `src += bw*2` 其实是**对的**——
`tjpgd.c` 的 `jd_mcu_output` 在边界裁剪时已经把输出块"压缩"成紧凑行(每行 rx 像素),
所以不必按整块宽前进。这个怀疑点排除,无需改动。

另外 `_jd_in` 每次解码文件末尾都会读不足 `JD_SZBUF`,原来会打印 `short read`,
这是 EOF 正常行为,非错误,已移除该噪音日志。

### 13.4 修复(`src/apps/album/cos_album.c`)

改为右移位数 0~3:

```c
/* TJpgDec scale = right shift count: 0=full, 1=1/2, 2=1/4, 3=1/8 (max) */
uint8_t scale = 0;
uint16_t ow = w, oh = h;
while (scale < 3 && (ow > ALBUM_DECODE_MAX || oh > ALBUM_DECODE_MAX)) {
    scale++;
    ow >>= 1;
    oh >>= 1;
}
```

1920×1079 → scale=2(1/4) → 480×269 ≤ 512(`ALBUM_DECODE_MAX`) → `jd_decomp` 参数合法。

### 13.5 通用教训

1. **第三方库的"scale / level / mode"类参数,先读库源码确认语义和单位**。库的 scale 常是
   右移位数或枚举,不是自由倍数;本项目自创的 `1/2/4/8` 与库约定不符,属于"想当然"型 bug。
2. **解码失败先打印 `jd_prepare` 与 `jd_decomp` 的返回码**,用 `JRESULT` 枚举反查失败阶段
   (准备 vs 解码 vs 参数),比看像素数据更高效。日志里一句 `rc=5` 直接锁定入口检查。
3. **大图必然走多档 downscale**,scale 上限要受库限制。1/8 仍超 `ALBUM_DECODE_MAX` 的图
   (原始 > 4096px)只能判 "too large",这是设计上限,在日志里明示 "even at 1/8"。
4. **解码末尾的 `short read` 是 EOF 常态**,不应作为 ERROR/WARN 刷屏;只有 `jd_in` 返回 0
   (真实读不出)才需要关注——而 TJpgDec 对 0 已返回 0 触发 `JDR_INP`,会按错误处理。

### 13.6 验证清单(图像解码类)

- 准备/解码分离:分别打印 `jd_prepare` 与 `jd_decomp` 的 `JRESULT`,定位失败阶段。
- `rc` 对照 `JRESULT` 枚举:`JDR_PAR` 多半是 scale 参数、尺寸参数超范围;`JDR_FMT` 是数据格式;
  `JDR_MEM` 是 workbuf 不足;`JDR_INP` 是输入流断开。
- 缩略缩放统一用库的语义(本项目 TJpgDec 右移位数),不要自创比例体系。
- 边界块、最后一行错位通常是解码器已处理(紧凑输出),优先确认库行为再改应用层拷贝逻辑。

---

## 十四、定时关机「设 2 分钟却 2 小时不醒」—— UI 字段单位陷阱

> 来源：XIAO ESP32-S3 + Round Display 1.28″ 定时关机（TIMER 模式）实测。
> 现象：UI 显示 `00:02:00`，用户以为 2 分钟，实际等 2 分钟根本不醒，深睡 + 唤醒机制本身完全正常。

### 14.1 Bug 一句话结论

**UI 字段布局与用户直觉反转**：关机页 TIMER 设置用的是 `DD:HH:MM`（天:时:分），而用户按
`HH:MM:SS`（时:分:秒）去读。于是：
- 显示 `00:02:00` → 用户以为 = 2 分钟 → 实际 = `0天2时0分` = **7200 秒（2 小时）**
- 显示 `00:00:10` → 用户以为 = 10 秒 → 实际 = `0天0时10分` = **600 秒（10 分钟）**

深睡 + RTC 定时器唤醒从头到尾都是好的，只是"定时太长"导致用户以为"根本不开机"。

### 14.2 证据链（串口日志铁证）

UI START 时打印实际换算值，一眼定位：
```text
Wake timer START: 00:02:00 -> 7200 s    ← 2分钟直觉 vs 7200秒实际
Wake timer START: 00:00:10 -> 600 s     ← 10秒直觉 vs 600秒实际
...
I (54259) Board: Power off (timed): one-shot sleep 7200 s
--- Error: device reports readiness to read but returned no data (device disconnected...) ---
--- Waiting for the device to reconnect... -----------------------------------------
```
最后两行是 **深睡成功** 的特征（ESP32-S3 深睡时 USB 串口掉线，monitor 报 device disconnected 并等待重连），
**不是崩溃**。唤醒后 USB 重新枚举，monitor 自动重连。

### 14.3 根因代码（`src/apps/power_off/cos_power_off_page.c`）

```c
static lv_obj_t *s_fld[3] = {NULL, NULL, NULL};  /* DD / HH / MM */
static int      s_val[3]  = {0, 1, 0};           /* 默认 1 小时 */
static const int s_max[3] = {30, 23, 59};        /* 各字段上限 */
...
uint32_t total = (uint32_t)s_val[0] * 86400u   /* DD */
              + (uint32_t)s_val[1] * 3600u      /* HH */
              + (uint32_t)s_val[2] * 60u;       /* MM */
if (total < 60u) total = 60u;   /* 最小 1 分钟 */
```

**三重叠加误导**：
1. 无单位标签（屏幕上只有 `00:02:00`，没有 DD/HH/MM 标注）→ 用户按时钟习惯读成 时:分:秒。
2. `s_max={30,23,59}` 暗示"天"位最多 30，进一步强化"这是天"的语义，但与用户直觉冲突。
3. 最小兜底 `if (total<60) total=60` 把 <1 分钟的设定顶到 1 分钟，进一步掩盖短定时需求。

### 14.4 修复

布局改为 `HH:MM:SS`（时:分:秒），与用户直觉一致；上限 `{99,59,59}`，最小兜底 1 秒：
```c
static lv_obj_t *s_fld[3] = {NULL, NULL, NULL};  /* HH / MM / SS */
static int      s_val[3]  = {0, 1, 0};           /* 默认 1 分钟 */
static const int s_max[3] = {99, 59, 59};        /* 最大 99:59:59 */
...
uint32_t total = (uint32_t)s_val[0] * 3600u    /* HH */
              + (uint32_t)s_val[1] * 60u       /* MM */
              + (uint32_t)s_val[2];            /* SS */
if (total == 0u) total = 1u;   /* 最小 1 秒 */
```
现在 `00:02:00` = 120 秒、`00:00:10` = 10 秒，符合直觉，10 秒快测即可验证。

### 14.5 通用教训

1. **带冒号的数值 UI 一定要显式标注单位**（`HH:MM:SS` 旁边配文字，或字段下方写 `H M S`）。
   没有标注的多段数字，用户必然按最常见的时间格式（时:分:秒）去读，与代码语义（DD:HH:MM、
   MM:SS、度:分:秒……）冲突时就是隐形 bug。
2. **「以为不开机」先别怀疑底层驱动**。串口日志里只要出现 `esp_deep_sleep_start` 前后正确的
   `one-shot sleep N s` 且之后 device disconnected —— 说明深睡已成功，问题在"N 是不是你以为的 N"。
3. **换算 bug 用「直觉值 vs 实际值」并排打印即可秒定位**：在 START/确认入口 log 出
   `显示字符串 -> 换算秒数`（如 `00:02:00 -> 7200 s`），无需动深睡/定时器一行代码就能锁定。
4. **最小兜底要匹配新单位**：原 `if<60→60` 是为"分钟级最小 1 分钟"设计的，改成秒级后必须改 `if==0→1`，
   否则会破坏短定时（10 秒被顶到废逻辑）。改动换算粒度时同步检查所有兜底。
5. **深睡串口掉线是预期行为，不是死机**：ESP32-S3 深睡期间 USB UART 断连，monitor 报
   `device disconnected / waiting to reconnect`，唤醒后自动恢复；区分"深睡掉线"与"panic 死机"
   看掉线前最后一条日志是否定格在 `one-shot sleep … s`（正常）还是卡在断言/错误（异常）。

---

# Agent 经验总结：Watchface 渲染崩溃 `draw_letter_cb` LoadProhibited —— 压缩字库与 `CONFIG_LV_CONF_SKIP` 配置陷阱

> 来源：XIAO ESP32-S3 + Round Display 1.28″，CantoMk6（Canto Mk.6）Builtin watchface 首屏（2026-09-06）。
> 现象：boot 动画结束、进入 watchface 后立即 `Guru Meditation Error: Core 0 panic'ed (LoadProhibited)`，
> backtrace 定格在 `lv_draw_sw_letter.c:179 draw_letter_cb`。

### 15.1 Bug 一句话结论

**不是内存不足，是压缩字库没被解码**：中文字符在 16px 子集字库里查不到 → fallback 到全量
`cos_font_han_sans_22`（`bitmap_format=1`，即 `LV_FONT_FMT_TXT_COMPRESSED`），而 LVGL 编译时
`LV_USE_FONT_COMPRESSED` 实际为 **0**，`lv_font_get_bitmap_fmt_txt()` 命中
`#if !LV_USE_FONT_COMPRESSED` 分支 → `LV_LOG_WARN` + `return NULL` → 渲染线程把 NULL 当位图解引用 → 崩溃。

启用压缩的开关写在了 **`lv_conf.h` 里，但那个文件根本没被编译**（`CONFIG_LV_CONF_SKIP=y`），
LVGL 的真实配置来源是 **sdkconfig 的 Kconfig**。

### 15.2 崩溃现场

```text
[INFO] [WFBuiltin] Builtin watchface: enter
[DEBUG] [AppHeader] Hide app header
Guru Meditation Error: Core  0 panic'ed (LoadProhibited). Exception was unhandled.
EXCVADDR: 0x00000010
--- 0x420fb882: draw_letter_cb at .../third_party/lvgl/src/draw/sw/lv_draw_sw_letter.c:179
--- 0x420d2cf5: lv_draw_unit_draw_letter at .../lv_draw_label.c:631
--- 0x420f83a8: render_thread_cb at .../lv_draw_sw.c:365
```

两条判读要点：
1. 崩在 **render thread**（`prvRunThread`），不在 UI 线程 → UI 线程打日志覆盖不到崩溃点，
   必须在 UI 线程"模拟渲染调用链"复现（见 15.3）。
2. `EXCVADDR: 0x00000010` 是典型的 **NULL 指针 + 小偏移** 解引用，对应 `glyph_draw_dsc->glyph_data` 为 NULL。

### 15.3 证据链：如何在 UI 线程复现渲染路径

在 `cos_watchface_builtin.c` 加临时探针，逐字符走一遍与崩溃栈相同的 API：

```c
lv_font_glyph_dsc_t gd;
bool ok = lv_font_get_glyph_dsc(ft[fi], &gd, cp, 0);
lv_draw_buf_t *db = lv_draw_buf_create(gd.box_w, gd.box_h, LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO);
lv_draw_buf_t *r  = db ? lv_font_get_glyph_bitmap(&gd, db) : NULL;
COS_LOG_I("[bm] ... db=%p bm=%p d0=%02x d1=%02x d2=%02x", (void *)db, (void *)r, ...);
```

输出（关键四行）：

```text
[bm] jbm 'b' cp=98    gid=67   adv=16 box=12x20 fmt=4 db=0x3fcccda8 bm=0x3fcccda8 d0=bb d1=ff d2=dd  ← 正常
[bm] han '?' cp=27721 gid=2852 adv=22 box=22x21 fmt=4 db=0x3fcccda8 bm=0x0        d0=00 d1=00 d2=00  ← 元凶
[bm]    resolved=0x3c2bf4d0 han16=0x3c3e5880 han22=0x3c2bf4d0                                        ← fallback 命中 han22
[bm]    fdsc bpp=4 bfmt=1 cmap=37 gbmp=0x3c2dd204 gdsc[2852]=0x3c2cdb34 bw=22 bh=21 bi=427412
```

四层排除：
- `db` 非空 → **不是** draw buffer 分配失败（"DRAM 紧张"假说排除）
- `gid=2852`、`box=22x21` 非零 → **不是** cmap 查表错乱 / gid 越界（第一版假说，被此读数推翻）
- `resolved == han22` → 确认走 fallback 链，`'汉'` 不在 han16 的 176 字子集里
- `bfmt=1` + `bm=NULL` → 精准锁定"压缩字库没解码"

### 15.4 根因（三层）

**第一层：为什么会 fallback 到 han22。**
`cos_font_han_sans_16` 是 176 字子集（生成时带 `--lv-fallback cos_font_han_sans_22`），
子集外的汉字全部落到全量 22px 字库；该字库由 `lv_font_conv` **默认压缩**生成 → `bitmap_format=1`。
（对比：`jbm_22/26/30` 生成时显式 `--no-compress`，`bitmap_format=0`，所以它们一直是好的 ——
这正好解释了"只有中文崩"。）

**第二层：为什么压缩字库解不出来。**
`lv_font_fmt_txt.c` 中 gid≠0、box≠0 时，唯一能返回 NULL 的路径：

```c
#if LV_USE_FONT_COMPRESSED
    ...decompress...; return draw_buf;     /* 非空 */
#else
    LV_LOG_WARN("Compressed fonts is used but LV_USE_FONT_COMPRESSED is not enabled...");
    return NULL;                           /* ← 命中这里 */
#endif
```
PLAIN 分支与该宏无关 → 只有压缩字库受影响，与"jbm / montserrat 全部正常"完全吻合。

**第三层（真正的坑）：宏为什么是 0。**

```text
sdkconfig:2028: CONFIG_LV_CONF_SKIP=y
```

`lv_conf_internal.h` 的处理：

```c
#include "lv_conf_kconfig.h"                              /* 36-42 行 */
#if defined(CONFIG_LV_CONF_SKIP) && !defined(LV_CONF_SKIP)
    #define LV_CONF_SKIP
#endif
...
#if !defined(LV_CONF_SKIP) || defined(LV_CONF_PATH)
    #include "lv_conf.h"          /* ← 被 SKIP，整份 lv_conf.h 不参与编译 */
#endif
...
#ifndef LV_USE_FONT_COMPRESSED                            /* 1900-1907 行 */
    #ifdef CONFIG_LV_USE_FONT_COMPRESSED
        #define LV_USE_FONT_COMPRESSED CONFIG_LV_USE_FONT_COMPRESSED
    #else
        #define LV_USE_FONT_COMPRESSED 0                  /* ← 最终值 */
    #endif
#endif
```

本工程有 **三份 `lv_conf.h`**（`port/esp32s3/main/`、`third_party/lvgl/`、模拟器目录），
`third_party/lvgl/lv_conf.h:153` 甚至写着 `#define LV_USE_FONT_COMPRESSED 1` 且带注释说明"压缩字体…" ——
**但它是死配置，从未参与编译**。历史排查一直在改这个文件，所以"改了没用"。

### 15.5 修复

改 **sdkconfig**（Kconfig 才是真实来源），而不是 `lv_conf.h`：

```bash
sed -i 's/# CONFIG_LV_USE_FONT_COMPRESSED is not set/CONFIG_LV_USE_FONT_COMPRESSED=y/' sdkconfig
idf.py reconfigure      # 必须：重新生成 build/config/sdkconfig.h
idf.py build            # 宏影响 lv_global.h 结构体布局，会全量重编
```

验证：
```text
build/config/sdkconfig.h:957:#define CONFIG_LV_USE_FONT_COMPRESSED 1
```

真机复测（探针日志）：
```text
[bm] han '?' cp=27721 gid=2852 box=22x21 bm=0x3fcccde0 d0=00 d1=00 d2=11   ← bm 非空，有真实 alpha
```
watchface 正常显示，心跳持续 1600+ ticks 无崩溃。

**正面副作用**：`cos_font_icon` 也是压缩字库，此前"右滑打开 Control Center 渲染图标字符崩溃重启"
大概率同一根因，一并修复。

### 15.6 关键排查手法：dump 宏的"真实编译值"（本次最值钱的一招）

**不要相信"文件里写了什么"，要直接问编译器"看到了什么"。**

1. 从 `compile_commands.json` 取目标源文件的编译命令，把 `-c` 换成 `-E -dM`
   （去掉 `-o` / `-MMD` / `-MF` / `-MT`）：

```bash
cd port/esp32s3 && python3 -c "
import json,subprocess
for e in json.load(open('build/compile_commands.json')):
    if e['file'].endswith('lv_font_fmt_txt.c'):
        toks=e['command'].split(); out=[]; i=0
        while i<len(toks):
            t=toks[i]
            if t=='-c': out.append('-E -dM')
            elif t in ('-o','-MF','-MT'): i+=1
            elif t.startswith('-MMD'): pass
            else: out.append(t)
            i+=1
        p=subprocess.run(' '.join(out),shell=True,capture_output=True,text=True)
        print([l for l in p.stdout.splitlines() if 'LV_USE_FONT_COMPRESSED' in l])
        break"
```
输出 `#define LV_USE_FONT_COMPRESSED 0` → 宏真值实锤。
（坑：`-c` 必须按 **token** 精确替换；用 `str.replace('-c', ...)` 会污染 `-fdiagnostics-color`
之类的选项导致编译失败。）

2. 再换 `-E -H` 打印 header 树 → 树里**只有 `lv_conf_internal.h`，从未出现 `lv_conf.h`**，
   直接暴露 `LV_CONF_SKIP` 生效、用户配置被旁路。

3. 交叉验证：`grep CONFIG_LV_USE_FONT_COMPRESSED sdkconfig build/config/sdkconfig.h`。

### 15.7 通用教训

1. **LVGL 有两套配置来源，先确认用哪套**：`CONFIG_LV_CONF_SKIP=y` 时 **`lv_conf.h` 整个失效**，
   一切以 sdkconfig（Kconfig）为准。在 ESP-IDF + LVGL 项目里改配置前
   **先 `grep CONFIG_LV_CONF_SKIP sdkconfig`**，再决定改 `lv_conf.h` 还是 `sdkconfig`；
   "改了 `lv_conf.h` 没效果"的第一嫌疑就是这个。
2. **"配置改了没生效"优先怀疑编译单元没看到它**：用 15.6 的 `-E -dM` 直接问编译器，
   比反复读源码/加日志快一个数量级；`-E -H` 还能看出实际 include 的是哪一份同名头文件
   （本工程有三份 `lv_conf.h`）。
3. **崩溃点在渲染线程时，在 UI 线程"复现调用链"最有效**：按崩溃栈的同一组 API
   （`lv_font_get_glyph_dsc` → `lv_font_get_glyph_bitmap`）自己调一遍并打印返回值，
   能在不破坏系统的前提下拿到崩溃现场变量（`db` / `bm` / `box` / `gid`），把"猜测"变成"读数"。
4. **用"路径排除法"读返回值**：`db` 非空排除内存分配；`gid` / `box` 非零排除 cmap 与索引；
   `resolved_font` 排除 fallback 链异常 —— 排除一层、收敛一层。
   本 bug 第一版假说（cmap 查表错乱 / gid 越界）就是被"gid 与 box 都正常"这一读数推翻的。
5. **DRAM 只剩 ~74 KB 不等于内存是根因**。本次 `DRAM free=74895` 看着紧张，但 draw buffer 分配成功、
   崩在 NULL 解引用 → 内存只是背景噪声。看到"内存小"先验证能否分配成功，别急着查泄漏。
6. **`lv_font_conv` 的压缩属性要显式确认**：`bitmap_format=1`（压缩）必须配套
   `LV_USE_FONT_COMPRESSED=1`；`--no-compress` 生成的是 `0`，无需该宏。
   同一项目两种字库并存时，"只有某几个字库崩"就是最强的分流线索。
7. **子集字库 + fallback 是隐形炸弹**：子集外的字才走 fallback 全量字库，
   若两者压缩属性不同，只有出现子集外字符时才崩。排查务必确认 **fallback 目标字库**
   （`--lv-fallback` 指向谁）及其属性。
8. **临时探针必须可回收**：探针集中写进一个带"temp 诊断，定位后删除"注释的块，
   定位后用 `git diff HEAD -- <file>` 核对 —— 若该文件相对 HEAD 的 diff 恰好只有探针
   （本例 +135 行、无其他改动），`git checkout -- <file>` 即可原子还原，不留残渣。

### 15.8 验证清单（字体 / 渲染类改动后）

- [ ] 中英文混排首屏不崩（**子集内 + 子集外汉字都要测**，后者才会走 fallback）
- [ ] 探针日志确认 `bm != NULL` 且首字节有真实 alpha（不是全 0）
- [ ] `idf.py reconfigure` 后核对 `build/config/sdkconfig.h` 里出现新宏
- [ ] 改宏后**全量重编**（宏会改变 LVGL 全局结构体布局，增量编译容易留下不一致的 .o）
- [ ] 定位完成后 `git diff HEAD -- <探针文件>`，确认只剩探针后清理干净

---

## 十七、控制中心四项设置的 SD 快照 `/sdcard/history/cc/settings.txt`

### 17.1 存什么、为什么另开一份

亮度 / 蓝牙开关 / WiFi 开关 / 电源模式（beastmode·powersave·智能）四项，
`key=value` 文本另存一份到 SD 卡：

```text
brightness=42
bt=1
wifi=0
power=beastmode
```

**为什么要再存一份**：cfg.json 落在"已挂载卷"上，而无卡时那个卷是**内部
SPIFFS 兜底**。真卡上的快照让用户的选择能跟着卡走（换设备、重刷内部
分区都不丢），而且拔卡插读卡器就能看/改。

### 17.2 三个必须避开的坑

1. **无卡时绝不能崩、也不能悄悄改行为**。快照层在无真 SD 卡时**完全透明**：
   写是空操作（RAM/服务状态仍是权威），读返回"没有快照"，四个消费者继续
   走 cfg.json 原路径。所以每个调用点都可以无条件调用。
2. **"文件里没有这一行" ≠ "值是 0"**。结构体每个字段都配 `has_*` 标志位：
   只写了 `bt=1` 的文件，恢复时**不得**把亮度和 WiFi 重置成默认值。
   这是最容易写错的地方，也最容易在真机上表现为"改了一项、别的项被莫名重置"。
3. **深睡/关机是"整机断电"语义**。延迟写（deferred writer）可能还没落卡就
   断电了，所以快照必须走 `cos_storage_write_file_immediate()`。

### 17.3 落盘与恢复时机

| 时机 | 动作 | 位置 |
|---|---|---|
| CC 里拨开关 / 亮度松手 | 单键写 | `cos_control_center.c` 四个回调 |
| 退出省电模式 | 写 power + 复位 WiFi/BT | `cos_service_power_save.c` |
| 进/出性能模式 | 写 power | `cos_service_beast_mode.c` |
| 关机深睡 | 全量落盘（immediate） | `board_poweroff_enter_deep_sleep()` |
| L2 待机深睡 | 全量落盘（immediate） | `board_standby_enter_deep_sleep()` |
| **开机 / 深睡唤醒** | 全量恢复 | `app_main` 步骤 7.8，**早于 `cos_init()`** |

**恢复必须早于 `cos_init()`**，三条理由：
- `cos_service_config_init()` 会用 cfg.json 设一次亮度和蓝牙；
- CC widget 在 `cos_init()` 内创建，靠读服务状态决定开关位置；
- power_save / beast_mode 服务 init 时会把"当前 PM 配置"快照成 `_pm_normal_config`，
  此处先恢复模式，快照到的才是正确基线。

light sleep **不做任何处理**：CPU 还在跑，RAM/LVGL/服务状态全部保留，
没有"恢复"这回事。

### 17.4 app 侧的两个陷阱

- **`board_sd_is_real()` 曾被 `#if CONFIG_USB_MSC_APP_ENABLE` 整块包住**。
  这个 config 默认关，于是"是否真卡"的判断在普通构建里根本不存在。
  已把 `s_sd_is_real` 与 `board_sd_is_real()` 提到条件编译之外，
  挂载成功处无条件置位。
- **弱符号钩子**：服务侧声明 `bool board_sd_is_real(void) __attribute__((weak))`
  返回 false，板级提供强定义覆盖。这样模拟器/无板构建不需要额外改动就能链接。
  验证：`nm cantomk6os_esp32s3.elf | grep board_sd_is_real` 应为唯一的 `T`（强定义），
  不是 `W`。

### 17.5 验证清单

- [ ] 真卡：拨一次 WiFi 开关，`cat /sdcard/history/cc/settings.txt` 出现 `wifi=1`
- [ ] 无卡：开机日志出现 `Snapshot skipped: no real SD card`，四项设置仍按
      cfg.json 恢复（行为与改动前完全一致）
- [ ] 关机再开机 → 亮度/BT/WiFi/电源模式全部保持
- [ ] shell `cc show` 打印快照内容；`cc save` / `cc load` 手动落盘/恢复
- [ ] 手工把某一行删掉 → 重启后该项**保持原值**，不被重置成默认
- [ ] `nm` 确认 `board_sd_is_real` 是 `T` 而非 `W`（弱定义没被覆盖会永远返回 false）
- [ ] 快照文本的纯逻辑用离线单测跑过往返（尤其 `wifi=0` 这种"假值"不能丢）

---

## 十六、Album 双击放大倍数契约：9.3x → 4.0x（2026-09）

> 修正 §12.3：那节写的 `ALBUM_ZOOM_LEVELS[] = {256,384,512,768}` 档位缩放早已被
> 1:1 瓦片浏览（`_tile_*`）取代，该常量在代码里已不存在，不要再照着它改。

### 16.1 结论：倍数不是常量，是"编码长边 ÷ 150"

常态视图 `_fit_scale()` 把整图塞进 `ALBUM_IMG_MAX = 150` 的框，所以**整图长边永远
显示成 150px**；双击进 `_tile_enter()` 的 1:1 模式后瓦片不设缩放（默认 256），即
**1 编码像素 = 1 屏幕像素**。于是

    双击放大倍数 = meta.txt 里的编码长边 / 150

排查这类"手感不对"的问题，先 `cat .tiles/<名>/meta.txt`，第一个数 ÷ 150 就是答案。

### 16.2 为什么会到 9.3x

`enc_size_for_budget()` 的预算是 `1.2 × 原图文件大小`，而 RGB565 是 2 B/px、JPEG 才
~0.3 B/px，**RGB565 反而"比输入的 JPEG 还大"**。结果是原图越大、允许的编码分辨率
越高，双击跳得越狠：

| 输入 | 编码长边 | 改前倍数 | 1:1 一屏可见 |
|---|---|---|---|
| 2560×1440 / 2.2 MB | 1394 | **9.3x** | 17% 宽 |
| 1600×900 / 867 KB | 843 | 5.6x | 28% |
| 1024×576 / 354 KB | 538 | 3.6x | 45% |
| 640×360 / 139 KB | 512 | 3.4x | 47% |
| 480×270 / 79 KB | 480 | 3.2x | 50% |

同一批相册里 3.2x ~ 9.3x 都出现，且 1:1 时只能看到 17% 宽 —— 这就是"放太大"的来源。

### 16.3 修法：把倍数变成一个显式参数

脚本加 `--zoom`（默认 4.0），把预编码长边夹在 `--zoom × FIT_BOX_PX(150)`：

- 三条约束夹同一个长边，**取更严的那个**：`--zoom`（倍数上限，默认 600px）、
  `--budget`（thumb+tiles ≤ 1.2× 输入）、`--enc-min`（512px 质量下限）。
- `--zoom` 压过 `--enc-min`：两者冲突时以用户显式选的倍数为准。
- `--zoom > 6` 直接拒绝 —— 窗口最多驻留 4×4 块，编码再宽只会让每次平移多读瓦片。
- app **一行渲染逻辑都不用改**：`meta.txt` 记录的是真实尺寸，设备照它摆瓦片。
  想调倍数只改这一个数，重新跑脚本即可，不用重刷固件。

选 4.0x 的取舍（240px 圆屏）：一屏显示 40% 宽度、整图 3×2 = 6 块瓦片、
SD 占用 ~470 KB（1394px 时是 3.1 MB，6.6 倍）。3x 以下跳得不明显，
6x 以上每次平移要重读大量瓦片。

### 16.4 app 侧只动了三处

1. 角标 `"1:1"` → 真实倍数 `"4.0x"`。`"1:1"` 描述的是像素映射，用户想知道的是
   "放大几倍"，而预编码本来就是有意缩小过的，两者不是一回事。
   **用整数十分位拼字符串，不用 `%f`** —— newlib-nano 的浮点 printf 不保证可用。
2. `meta.txt` 来自 SD，属于不可信输入：原来只判 `> 0`，补上 `ts`/`ow`/`oh` 上界，
   否则 `rx * ow`、`c * s_ts` 会整型溢出。
3. 进入守卫 `ow <= 240 && oh <= 240` **保持原值不动**（≈1.6x），只加注释说明它
   等价于"放大不足 1.6x 就别跳"；脚本保证不会产出这种包，它只挡手工假包。

### 16.5 验证清单

- [ ] 重跑脚本，汇总行出现 `double-tap zoom: 4.0x .. 4.0x on the device`
- [ ] `.tiles/<名>/meta.txt` 第一个数 ÷ 150 **等于** 设备角标显示的数字
- [ ] 老包（编码 1394px）仍能显示，但角标会是 9.3x —— 要统一必须重跑脚本
- [ ] `--zoom 8` 必须报错退出；`--zoom 2` 必须只告警
- [ ] app 改完 `idf.py build` 无新增 warning（`cos_album.c:1646` 那条 `%s` 截断是既有问题）
---

## 十八、FM 从「文件树」改为「单文件夹窗口」（Texthub + Album，2026-10）

> 需求：把 Texthub / Album 的 FM 从懒加载**树**改成常见桌面 OS 文件管理器的
> **单文件夹窗口**（一次只列一个目录），并在 FM 顶部加「上一级」按钮与当前路径
> （过长时滚动）。240×240 圆形屏。

### 18.1 树 → 单文件夹：模型整体换掉，别在树上打补丁

原 FM 是 `th_node_t`（含 `children/child_count/expanded/loaded/depth`）+ `_fm_build_items`
扁平化 + `_fm_rebuild` 虚拟列表 + `_fm_exp_*` 展开记录。改单文件夹后这些全部作废：

| 旧（树） | 新（单文件夹） |
|---|---|
| `th_node_t{ name, path, is_dir, expanded, loaded, depth, children }` | `th_entry_t{ name, is_dir }`（path 现场拼，不存） |
| `_fm_node_load()` 递归懒加载 | `_fm_read_dir(dir)` 只读一层 |
| `_fm_build_items()` 扁平化 | 不需要，`s_fm_items` 本身就是可见列表 |
| `_fm_expand_path/_fm_reveal` 按路径展开父链 | `_fm_nav(dir)` 直接切目录 |
| 历史第 4 行 `p1\|p2\|p3` 展开记录 | 历史第 4/3 行 = **当前目录** |

**教训**：这种"交互范式"级改动，先换数据结构再写 UI，比在旧树上打补丁干净得多
（旧树上每个函数都依赖 `expanded/children`，补丁会越补越乱）。

### 18.2 单文件夹窗口的正确交互语义（用户隐含期待）

- **整行可点**：点目录 = 进入，点文件 = 打开。树时代是"只点右侧小箭头"，
  换窗口视图后整行可点是桌面 OS 的默认期待；箭头/文件夹图标退化为纯视觉提示。
- **进入目录后列表回到顶部**（`lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF)`），
  和资源管理器一致；不要保留上一个目录的滚动位置。
- **根目录时「上一级」变暗且无动作**，不能靠"再上一级"跑出根目录（双保险：
  `strncmp(parent, ROOT, rl)==0` 且 `parent[rl]=='\0' || '/'`，防前缀误判如
  `/sdcard/album2`）。
- **关闭仍是右上角 [X]**，不要占用「上一级」做关闭。

### 18.3 头部路径滚动（像素级，不是 SCROLL_CIRCULAR）

用 `LV_LABEL_LONG_MODE_SCROLL_CIRCULAR` 在头部会：① 需要 label 自带滚动容器；
② 速度不可控。改法和 §4.2 一致——**固定宽度、不裁剪的宿主 + 定时器平移 label**：

```c
host = lv_obj_create(panel);            // W=144 H=18, remove_style_all, 不 SCROLLABLE
lbl  = lv_label_create(host);           // LONG_MODE_CLIP, 宽=144
/* 先量文本宽度:setWidth(144) + lv_obj_update_layout(lbl) 后 get_width() */
if (need > 144) { lv_obj_set_width(lbl, need); timer = lv_timer_create(cb, 40, NULL); }
```
- `cb` 里 `x -= 1; if (x <= -seg) x += seg; lv_obj_set_x(lbl, x);`，`seg = need + 24`。
- **宿主必须裁剪子对象**（默认 OVERFLOW 即裁），否则路径会画到 [X] 按钮上。
- 定时器在 `_fm_close` 里 `lv_timer_delete`（不是 pause）：每次开 FM 重建，
  pause 会泄漏定时器实例。

### 18.4 目录路径拼接的两个坑

1. **Album 的 `ALBUM_DIR` 末尾带 `/`**（`"/sdcard/album/"`）。直接 `"%s/%s"` 会得到
   `album//name`，很多 FS 层不折叠双斜杠。改单文件夹时新增 `ALBUM_FM_ROOT`
   （`"/sdcard/album"`，无尾斜杠）专供 FM 用；`ALBUM_DIR` 保留给既有代码。
2. 拼接前统一判断尾斜杠：`(dl > 0 && dir[dl-1]=='/') ? "" : "/"`。
3. 数组尺寸检查用 `dl + nl + 2 > sizeof(full)`（+1 斜杠 +1 `\0`），
   不要写成 `dl + 1 + nl + 1 >` 之外还漏判尾斜杠分支。

### 18.5 顺带发现的功能性 bug（原代码就有）

Texthub 原 `_fm_open()` 里 `s_fm_root->path = TH_DIR`（**无尾斜杠**），但
`_fm_expand_path/_fm_reveal` 用 `path + strlen(TH_DIR)` 跳过前缀，随后先 `skip '/'`。
两处拼写不一致（`TH_DIR` vs `TH_DIR "/"`）导致"恢复上次位置"在部分路径上静默失效。
改成单文件夹后用 `_fm_nav(dir)` 直接设目录，这类"两处常量拼写不一致"的坑一并消失。
**教训**：路径根常量只保留**一种**写法，需要另一种就派生
（`_parent_of()`/`_dir_of()`），不要在多个函数里各写一遍。

### 18.6 验证清单（FM 类改动）

- [ ] 根目录点不动「上一级」（变暗），子目录点一次回上一级，连点可回到根
- [ ] 进入深层目录，路径栏放得下→静态；放不下→自动滚动回绕，且不覆盖 [X]
- [ ] 点目录进入、点图片打开；空目录显示 `EMPTY FOLDER`
- [ ] 退出 App 再进：FM 回到上次浏览的目录（历史第 4/3 行）；
      旧版本历史文件（含 `|` 的展开记录）不报错，回落根目录
- [ ] 圆屏：panel `212x216 @ (14,12)`，列表 `(6,40) 200x148` 全在圆内
- [ ] `idf.py build` 通过；`-Wall -Wextra` 无新增 warning

---

## 十九、新增 Video App（com.cantomk6.videos，2026-10）

> 需求：新 C App，UI 仿 Album；胶囊上方加"小悬浮进度条"（可拖拽 seek）；
> 双击把进度条切换成速率条（0.2x–4x，可拖），再双击切回；读 `/sdcard/videos`；
> 10fps；配套脚本像 `album_optimize.py` 一样预处理（10fps + 缩小到略缩图大小）。

### 19.1 关键决策：**不做运行时解码**，改为预编码帧包

固件里没有视频解码器（只有 TJpgDec + LodePNG）。给 240px 圆屏加 H.264 解码器
不划算，所以沿用 Album 已证明的路子：**脚本把每一帧压成 LVGL RGB565 bin**
（12B 头 + w*h*2），设备端"播放"= 一次 seek + 一次 read。

```
videos/<name>.mp4                    源视频原样拷贝
videos/.clip/<name>/clip.bin         32B 头 + 帧数据 + 偏移表
videos/.clip/<name>/meta.txt         "fps w h frames scale dur_ms"
```

- 帧率 10fps、长边 ≤240px（== `CLIP_MAX_SIDE`），一帧最大 115KB，双缓冲 230KB PSRAM。
- 偏移表 `frames+1` 个 u32（末尾哨兵 = 文件大小），读取时先校验**单调且落在文件内**，
  再按 `offsets[i+1]-offsets[i]` 校验长度必须**恰好等于** `12+w*h*2`——
  截断/旧包会在这里被挡住，而不是画出一帧撕裂的图。
- `.clip` 放隐藏目录，文件管理器天然跳过 dot-entry，不会污染列表。

### 19.2 clip.bin 头（`struct.pack` 的坑）

```
[0..3] "CLIP" [4] ver [5] fps [6] scale [7] rsv
[8..9] w [10..11] h [12..13] frames [14..15] rsv [16..19] dur_ms [20..31] rsv
```
**不要用 `"<4sBBBBHHHHII12x"` 数 pad**：`<` 无对齐，4+4*1+4*2+2*4 只有 24B，
`12x` 会变成 36B（多 4 字节），帧偏移全部错位，且只有到设备上才炸。
改为 **显式 `hdr += b"\x00" * (32 - len(hdr))`**，并 `assert len(hdr)==32`。
脚本里还加了 `offsets[0] == 32+(n+1)*4`、`offsets[-1] == filesize` 的自检。

### 19.3 悬浮条：一个控件两种语义

- 位置：`LV_ALIGN_BOTTOM_MID, 0, -74`，150x16 胶囊，正好在 Album 胶囊（-12，56 高）上方；
  数值文本用 `COS_FONT_SIZE_TINY` 挂在条上方 13px 处。
- **PROGRESS**：knob 位置 = `frame/(total-1) * (BAR_W-KNOB)`，右侧显示 `0:12/0:43`。
  用 `total-1` 做分母，最后一帧 knob 才能压到最右。
- **RATE**：内部存 permille（200..4000），拖动即时 `lv_timer_set_period()`，
  切到该模式时**暂停播放**（否则拖的同时画面在跑，用户没法对准）。
- 双击（`VIDEO_DOUBLE_TAP_MS=300`，复用 Album 的 tap 判定）切换语义；
  **单击 = 播放/暂停，但速率模式下不响应**（用户正在调参）。
- 拖拽时 `s_bar_drag=true`，播放 tick 直接 return，避免"用户按住不动但画面在跳"。

### 19.4 定时器 / 生命周期

`lv_timer_t` 每帧读 SD，**离开界面必须停**：`on_pause` → `_play_stop()`（pause），
`on_resume` 恢复（速率模式除外），`on_destroy` → `lv_timer_delete` + `clip_close`。
只 pause 不 delete 会在重进时泄漏定时器实例（和 §18.3 的 marquee 同一类坑）。

### 19.5 脚本（scripts/video_optimize.py）

- ffmpeg 优先用系统 `ffmpeg`，否则回退 `imageio_ffmpeg` 自带二进制；都没有就报错退出。
- **`subprocess.run(cmd, capture_output=True, text=True, errors="ignore")` 会崩**：
  `errors` 撞了 `Popen` 的 `errors` 参数（它取值为异常类），传 `"ignore"` 直接
  `TypeError`/`SubprocessError`。改成 `stderr=PIPE` + 手动 `.decode("utf-8","ignore")`。
- 抽取用 `ffmpeg -vf fps=N,scale=W:H -f rawvideo -pix_fmt rgb24 -`，
  按 `w*h*3` 整数块读 pipe，Python 只做 RGB→RGB565；`numpy` 可选加速。
- **预算策略**：`--scale` 固定档；否则从 240→200→160→128→96 **逐档下降**，
  取第一个"整段都装得下"的档；**只有最小档也装不下才截断**，并在输出里显式
  `[TRUNCATED: 53.1s of 60.0s]`。截断静默发生是最坏体验，比画质降一档差得多。
- 消费者提前退出（达到字节上限）时要 `proc.kill()`，否则 ffmpeg 会打
  `Error writing trailer / Broken pipe` 污染输出。

### 19.6 图标

`resources/images/icon/videos.png`（96x96）→ `webp2bin.py` 现支持 `.png` 源 →
`cp bin/video.bin <SD>/theme/icons/videos.bin`（注意 `COS_IMG_VIDEO` 是**复数**
`videos.bin`，与 app id 一致；脚本产物名是 `video.bin`，拷贝时改名）。
图标缺失时 launcher 回退到 mono 字母 'V'，不会崩。

### 19.7 验证清单

- [ ] `python3 scripts/video_optimize.py -i <in> -o <out> --dry-run` 先看体积
- [ ] 产物 `videos/.clip/*/meta.txt` 的 w/h/frames 与 clip.bin 头一致
- [ ] 设备：进 App 自动播、循环；单指点暂停；拖动进度条 seek 生效
- [ ] 双击 → 变金色速率条 + 暂停；拖到 4.0x 播放明显变快；再双击回到进度条
- [ ] 删视频时 `.clip` 目录一并删除（否则同名新视频会捡到旧包）
- [ ] 240x240 帧居中绘制不溢出圆形；240x135 帧上下留白正常

---

## 二十、Video App 改为流式（调色板 4bpp + 分块），并彻底剥离音频

> 反馈：设备没有喇叭；几分钟的视频几十 MB，"不是流式加载的吗"。
> 结论：上一版**不是**流式——预处理把整段压成一个 `clip.bin`，
> 播放虽按帧 seek，但"整包"这个前提就注定长视频不成立。

### 20.1 先回答：原视频音频去哪了

**直接被丢掉了**，但不是"解码后丢弃"——抽取帧那条 ffmpeg 命令
（`-f rawvideo -pix_fmt rgb24 -`）只走视频流，音频压根没读出来。
更糟的是上一版还把**带音轨的源 `.mp4` 原样拷进卡里**，在无喇叭设备上
纯属白占几十 MB。现在：`-an` 显式丢弃 + **不拷贝源文件**，卡上只剩帧包。

### 20.2 流式的正确做法：分块 + 双缓冲预取

```
<dir>/.clip/<name>/index.bin     24B 头 + 每段 16B
<dir>/.clip/<name>/seg_0000.bin  4bpp 像素 + 16 色调色板
<dir>/.clip/<name>/meta.txt      "fps w h frames seg_frames segs dur_ms"
```

- `SEG_FRAMES = 64`，播放器**只保留两段**：`cur` 正在画、`next` 正在预取。
  **内存恒定，与视频长度无关**（240×240 最坏 2×1.85MB，240×135 约 2.07MB）。
- 预取是增量的：`clip_tick()` 每次只读 `CLIP_PREFETCH_CHUNK=8` 帧，
  loader 定时器周期 25ms < 帧间隔 100ms，所以**下一段通常在需要之前就已就绪**。
- seek 落在常驻段内 → 立即生效；落在别的段 → 丢掉预取、直接取目标段。

### 20.3 关键发现：LVGL **不支持** I2/I4/I8 混合

查 `lv_draw_sw_blend_to_rgb565.c` 的 switch：**只有 `LV_COLOR_FORMAT_I1`
有对应分支**，I2/I4/I8 全掉进 `default:` → `Not supported source color format`
→ **什么都不画（黑屏）**，且不报错。

所以 4bpp 不能交给 `lv_image`。改为**自绘**：控件在 `LV_EVENT_DRAW_MAIN`
里拿 `lv_event_get_layer(e)` + `clip_draw_area()`，把索引展开成矩形。
**必须按行合并同色连续段**：240×135 有 8100 个 2×2 块，逐块 `lv_draw_rect`
会塞满 draw list；合并后通常降到几百个矩形。

### 20.4 4bpp 布局与调色板

- 索引：**每字节两像素，高半字节 = 偶数列**（LVGL I4 约定），行宽 `w/2`。
- 宽高**强制偶数**（`fw -= fw & 1`）：否则 `w/2` 取整会让行错位、整幅图斜切。
- 调色板**每段一份**（段文件末尾 64B），用 PIL `MEDIANCUT + FLOYDSTEINBERG`
  按该段内容自适应，比全局 16 色好得多。实测 240×135 色块视频效果可用。

### 20.5 脚本的两处硬坑（这次又踩到）

1. `subprocess.run(..., errors="ignore")` —— `errors` 是 `Popen` 的参数
   （期望异常类），传字符串直接炸。改 `stderr=PIPE` + 手动 `.decode()`。
2. `struct.pack` 的 pad 字节数**数不清**：`"<4sBBBBHHHHII12x"` 是 36 不是 32，
   偏移全错。**统一改成显式补零** `hdr += b"\x00"*(N-len(hdr))` + `assert len==N`，
   再在验证脚本里断言 `off == 24 + segs*16`、`bytes == frames*(fb+64)`、
   `filesize == bytes`、段偏移首尾相接。

### 20.6 删除语义变了

卡上**没有源视频了**，所以"删除"= 删 `.clip` 包目录。不要再找 `.mp4` 再删，
否则永远删不掉。`_trash_cb` 现在用 `clip_probe()` 重新推导包路径再
`cos_storage_rm_recursive`。

### 20.7 布局回归

自绘画布不能压到悬浮条：画布带 **y 46..136**（高 90），
`LV_ALIGN_CENTER, 0, -29`；条在 y150..166，数值标签 ~137..150。
上一版给的 104 高会盖住条的数值文字——**每次改布局都按 y 坐标画一遍区间**。

### 20.8 体积参考（10fps）

| 分辨率 | 每帧 | 每秒 | 3 分钟 |
|---|---|---|---|
| 240×135 4bpp | 16 KB | 0.16 MB | ~30 MB |
| 160×90 4bpp  |  7 KB | 0.07 MB | ~13 MB |

音频 0，源文件 0。实测 8 秒带音轨 875KB 的 mp4 → 包 1.29MB（240px）。

---

## 二十一、回归修复：Video 显示 EMPTY + FM 交互（2026-10）

> 反馈三点：① videos 目录有 13 个 seg 却显示 EMPTY；② 三个 App 的 FM 顶部
> 只有当前路径，列表里没有 `..`；③ 整行点击打开 → 易误触，右侧箭头特性丢了。

### 21.1 EMPTY 的根因：改了数据模型却没改扫描逻辑

改成"只留 `.clip` 包、不拷源视频"之后，`videos/` 根目录**下已经没有任何文件了**，
唯一内容是隐藏目录 `.clip/`。但两处列表代码仍在按"源文件"扫描：

- `_load_dir_videos()` 扫 `dir` 下的 `*.mp4` → 一个都没有 → `s_count=0`
- `_fm_read_dir()` 扫 `dir` 下的非目录条目，还要求"旁边有 .clip 包"
  → 只有 `.clip/` 且被 `name[0]=='.'` 跳过 → 空列表

**教训：改存储模型时，必须把所有"读取该模型"的入口一起改。**
正确做法是把"枚举 clip 包"收敛成**一个**函数 `_scan_clip_dir(dir, out, max)`，
播放器列表和 FM 都调它，就不会再各写一套、各错一套。

```c
/* 一个视频 = <dir>/.clip/<name>/ 一个目录
 * 对外仍用合成的 "<dir>/<name>.mp4" 表示它,
 * 这样 _base()/标题/历史/stars 全都不用改 */
```

补充：合成路径让 `clip_probe()` 反推回 `.clip/<name>`，
所以**播放器、删除、定位、历史四条链路零改动**。

### 21.2 FM 交互：别用整行做"打开"

上一版把点击区从"右侧小箭头"放大到整行，理由是"桌面 OS 都这样"。
在 240px 圆屏 + 触摸上这是错的：**手指拖动滚动列表时必然落在某一行上**，
抬手就误打开。桌面 Windows/macOS 的整行打开是配合滚轮/触控板的，
没有"拖动即点击"的冲突。

现在统一规则（三个 App 一致）：
- 行本身 `lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE)` —— 不响应点击
- 右缘 `30 x ROW_H` 的 `open` 按钮 —— **唯一**的打开入口
- 目录 → 右箭头图标；文件 → 播放/文本/图片图标（提示将发生什么）
- `..` 行 → 上箭头图标

### 21.3 `..` 行：列表内的父级入口

桌面 OS 的"单文件夹窗口"列表里本来就有 `..`，加回来：

- 只在**非根目录**插入（`strcmp(dir, ROOT) != 0`），所以它永远不能越过根
- 排序键最小（`FM_ENT_PARENT` 枚举值 0 / `is_parent` 优先比较），恒在首行
- 点击复用头部 `[↑]` 的 `_fm_up_cb()`，**父路径越界保护只有一份实现**
- `..` 的 `is_dir` 必须是真（图标/颜色走目录样式）但 `is_parent` 单独标记，
  否则路径拼接会得到 `<dir>/..`，虽然能解析但不好调试

### 21.4 `cos_realloc` 不清零 → 新字段是垃圾

给 `th_entry_t` / `_fm_entry_t` 加 `is_parent` 之后，条目是用
`cos_realloc` 扩容出来的，**新槽位的 `is_parent` 是随机值**。
不显式初始化就会随机出现"幽灵 .. 行"或"文件被当成父级"。
所有填充条目的地方都必须 `e->is_parent = false;`（已在代码中注明原因）。

### 21.5 验证清单

- [ ] `videos/` 只有 `.clip/<name>/` 时，App 能列出并播放
- [ ] FM 顶层（`/sdcard/videos`）列表首行**没有** `..`
- [ ] 进入子目录后首行出现 `..`，点它回到上级，连点到根后 `..` 消失
- [ ] 手指拖列表滚动**不会**打开任何东西
- [ ] 只有点右缘箭头/图标才会进入目录或打开文件

---

## 二十二、NO CLIP 的根因：段内字节数公式两端不一致（2026-10）

> meta `10 240 134 769 64 13 76900`，FM 能列出视频但打开即 NO CLIP。

### 22.1 一个公式，两种写法

段文件布局的真实定义（**每段末尾只有一份调色板**）：

```
[f0][f1]...[fn-1][palette64]
=> 段字节数 = n * (w*h/2) + 64
```

但 C 侧写成了：

```c
uint32_t expect = (uint32_t)frm * (p->frame_bytes + CLIP_PAL_COLORS * 4);
//                             ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^ 每帧都加 64
```

即 `n*(pix+64)`，**要求每帧后面都跟一份调色板**。而 Python 侧当时确实是
"每帧追加一份调色板"，两边各自自洽、但**互不匹配**：

| | Python 产出 | C 期望 | 结果 |
|---|---|---|---|
| 240x134, 64 帧 | 1033216 | 1033216 | 恰好都满足？no |

先看数值：`pix=16080`，`64*16080+64=1029184` 才是新格式。
**1033216 = 64*(16080+64)**，正好是"每帧带调色板"的旧格式大小——
所以你卡上的包是旧脚本产物，而 C 侧读取 stride 用的是又另一种算术，
三者对不上，`_read_index` 直接判 sanity 失败 → `clip_open` 返回 NULL → NO CLIP。

### 22.2 修法：兼容两种布局，按段字节数反推

```c
uint32_t expect_a = frm * pix + pal;        /* 新: 末尾一份调色板 */
uint32_t expect_b = frm * (pix + pal);      /* 旧: 每帧一份     */
uint8_t  layout   = (byt == expect_a) ? 0 : (byt == expect_b) ? 1 : 0xFF;
```
- 读取 stride 跟着 layout 走：`i*pix` 或 `i*(pix+64)`
- 调色板恒在段末尾 64 字节，**两种布局都成立**，不用分支
- 混合布局直接拒绝（跨段 stride 不一致会画出花屏）
- **混合检查必须从第 1 段开始比较**，第 0 段是"定义者"，
  否则 `p->layout` 未初始化，第一段就误判

这样**旧包不需要重新编码**（769 帧重跑要很久），新包也照常工作。

### 22.3 顺带修的三个 bug

1. `entries.append([idx, len(payload), len(chunks)])` 里 `len(chunks)` 是帧数、
   但之前把"像素+调色板"两项都 append 进 `chunks`，导致**帧数翻倍**
   （13 段应是 769 帧，会算成 1538）。
2. 偏移表 `base = CLIP_INDEX_HDR + segs*16` 只有段数确定后才能算，
   之前用 `offset = CLIP_INDEX_HDR` 递推，**首段偏移少了 segs*16**。
3. `_load_palette` 里 `len - sizeof(pal)` 无保护，`len<64` 时无符号下溢成巨大值。

### 22.4 教训

**跨语言的自定义二进制格式，字节数公式必须只有一个权威定义**，
并且两端都要有"按字节数反推/断言"的自检：

- 写端：`assert sum(frames_of_seg) == nframes`、`assert len(hdr)==N`
- 读端：`byt` 必须精确等于某个已知公式；对不上就**明确拒绝并打日志**
  （而不是继续按错误 stride 读，那样只会得到花屏而看不出原因）

我这次就是"写端和读端各写一遍公式、彼此都没错、但对不上"，
而且 C 侧的 `expect` 算术写成了看着合理的 `frm*(pix+pal)`——
**这种"看起来对"的公式最危险**。

---

## 二十三、只播封面 / 单击无响应 / 息屏唤醒即退出（2026-10）

> 日志已显示包打开成功（769 帧 13 段），但画面停在首帧、单击不响应、
> 息屏后滑动亮屏会退出 App。三个独立 bug。

### 23.1 【只播封面】画帧时根本没用到帧索引

`clip_draw_area()` 里：

```c
int s = p->cur;
const uint8_t *row = p->buf[s] + (size_t)y * stride;   // 永远是段首
```

槽位缓冲存的是**整段**，起点是段内第 0 帧。函数不知道要画哪一帧，
所以每次重绘都画 segment 的第 0 帧 —— 表现就是"卡在封面"。
**播放器其实在正常推进**（进度条、日志都正常），只是画的人一直画同一帧。

修法：`clip_draw_area(..., int frame_idx)` 显式传帧号，
内部算段内偏移：

```c
uint32_t seg_first = p->slot_seg[s] * p->seg_frames;
uint32_t local     = frame_idx - seg_first;
uint32_t stride    = pix + (p->layout ? 64 : 0);   // 两种布局都覆盖
uint8_t *frame_base = p->buf[s] + local * stride;
```

**教训**：把"定位哪一帧"和"绘制这一帧"拆成两个函数时，
**帧号必须显式穿过边界**。只传"哪个缓冲"是典型的信息丢失。

### 23.2 【只播封面】loader 从不推进

`_load_tick()` 原本只调 `clip_ready()`（纯查询）就返回了，
**没有任何代码调用 `clip_tick()` 去真正读下一个 chunk**。
唯一调用点藏在 `_play_tick()` 的"目标帧未就绪"分支里，
所以一旦首段还没就绪，加载就永远推不动。

修法：`_load_tick` 里调 `clip_tick(p, want)` 驱动加载，
并且 **`want` 要用 `s_frame + 1`**（播放时），
否则它会一直把加载目标拉回旧段，和播放计时器互相打架。

### 23.3 【单击无响应】单击动作被双击判定吞掉

两个问题叠加：
1. 单击在 `RELEASED` 里**立即**执行播放/暂停，但双击还要等 300ms 判定。
   于是双击的第一下先触发暂停 → 界面闪一下 → 第二下才切模式。
2. 用户感知到的是"单击没反应"（其实被后续逻辑覆盖了）。

修法：单击**延迟**到 `VIDEO_DOUBLE_TAP_MS` 后由一次性 timer 执行；
双击时先取消该 timer 再切模式。timer 回调里要 `lv_timer_delete(t)`
（LVGL 定时器默认重复），并在 `on_pause`/`_teardown` 里清掉。

### 23.4 【息屏唤醒即退出】唤醒触摸被当成右滑退出手势

`cos_service_pm.c` 的唤醒方式：

```c
/* AOD/SLEEP: 双击任意处亮屏 */
if (pm_state != COS_PM_DISPLAY_ON) { ... cos_pm_wake_up(); return; }
```

**唤醒那一次 PRESSED 会继续派发给 App**。如果抬手时手指恰好向右划，
就命中 `_indev_swipe_back_cb` 的 `LV_DIR_RIGHT` → `cos_activity_back()` → 退出。

App 侧修法：记录 `s_resume_tick`，`WAKE_GRACE_MS`(1200ms) 内的
`on_swipe_back` 一律 `return true`（**吞掉**，不退出）。
用户此刻的意图是"点亮屏幕"，不是导航。

### 23.5 顺带：息屏不会触发 on_pause

activity 的 `on_pause` **只在 activity 切换时**调用，
**息屏不会**。所以屏幕黑了之后，播放计时器和 loader 还在读 SD 卡。
`_load_tick` 里加了 `cos_pm_get_state() != COS_PM_DISPLAY_ON` 就
`_play_stop()` 并直接 return（连 SD 都不碰），唤醒后自动恢复。

### 23.6 验证清单

- [ ] 播放时画面在动（不是停在封面），进度条同步走
- [ ] 单击 → 约 300ms 后暂停；再单击恢复
- [ ] 双击 → 立刻切成速率条，**中间不闪暂停**
- [ ] 息屏静置：LOG 无 SD 读；唤醒后自动继续播
- [ ] 息屏后随手向右划亮屏 → **不退出** App

---

## 二十四、卡顿 + 全红 + 双击失效 + 播放时熄屏（2026-10）

> 播放很卡；画面"全部红色化"；双击不生效；看视频时自动熄屏。

### 24.1 【卡顿】per-rect 绘制是根本瓶颈，不是硬件

上一版把 4bpp 索引按 2x2 块合并成 `lv_draw_rect` 画出来。**测试画面（彩条）
合并后只有几十个 rect，看似没问题；真实视频噪声大，平均每行 30 个 run**：

```
120 列 x 67 行 x ~30 run/行 ≈ 2000 rect/帧 → 20000 rect/秒 @10fps
每个 lv_draw_rect 要走 task 创建 + 属性拷贝 + blend 配置, 5-20µs
=> 20-40ms/帧,再加 SD 读和 UI 其他任务,100ms 帧预算被吃光
```

**修法：把 4bpp 解码挪到播放器内部，一次展开成 RGB565 行缓冲，
绘制走 `lv_image_set_src()`。**

- 解码成本：16KB 读 + 64KB 写/帧，纯内存操作 1-2ms（PSRAM，无 draw-list 开销）
- 内存代价：单帧 RGB565 缓冲 240x134x2 = 63KB（双缓冲都不需要，
  `lv_image_set_src` 同步换源；`clip_get_frame` 对同一帧返回缓存描述符）
- 绘制：走 LVGL 图片管线，与 Album 完全同路径

**教训：在 LVGL 里画逐像素内容，`lv_draw_rect` 千次调用是死路；
正确姿势是"自己解成原生格式 + `lv_image` 显示"。**

### 24.2 【全红】数据端验证过没问题，是设备端调色板未加载

用 SMPTE 彩条复现:脚本端调色板（16 项 RGBA）和按 C 端逻辑解码出的帧
**完全正确**（本机回放图像正常）。排除:数据、nibble 顺序、`lv_color_t`
的 `{b,g,r}` 内存序、`lv_color_make`、`lv_color_to_u16`、显示驱动的
`_swap16_swar`（全局 flush 字节交换，对整屏一致，Album 正常说明链路通）。

结论指向**设备上 `_load_palette()` 读取失败**（`p->pal` 来自
`cos_malloc_zeroed`，全 0 = 黑，但**索引→RGB565 LUT 展开**会把"索引超出
已加载调色板范围"呈现为其他颜色）。改成 RGB565 LUT 后:

```c
lut[i] = ((c->red & 0xF8) << 8) | ((c->green & 0xFC) << 3) | (c->blue >> 3);
```

一次性预展开,解码循环只做查表 + 写 u16,顺带把 24.1 的性能问题一起解决。
**LUT 必须在调色板加载成功后重建** —— `_load_palette` 更新 `p->pal[s]`
后,下次 `clip_get_frame` 重新展开（`rgb_frame` 强制失效即可,当前实现
按帧号缓存,切段后 local 帧号变了自然重解）。

### 24.3 【双击失效】单击立即执行会吃掉双击的第一下

上一版单击在 `RELEASED` 里立即生效,双击判定窗口 300ms 内的第二次 tap
再切模式 —— 结果是:第一下先暂停（闪一下）,第二下切速率条。
**感知上就是"双击没反应"。**

修法:单击动作延迟到判定窗口结束（一次性 `lv_timer`）,双击则先取消该
timer 再切模式。注意三点:
- timer 回调里 `lv_timer_delete(t)`（LVGL 默认重复触发）
- `on_pause` / `_teardown_player` 里删除 pending 的 tap timer
  （否则它会对着已销毁的 clip 执行）
- 双击后 `s_last_tap_t = 0` 防三击被当成新一对的第一次

### 24.4 【播放时熄屏】PM 的 keep_screen_on 是引用计数

`cos_pm_set_keep_screen_on(true/false)` 引用计数,**start/stop 必须配对**。
`_play_start` 申请、`_play_stop` 释放;`_play_stop` 开头加了
`if (!s_playing) return;` 防重复释放导致计数为负（虽然 uint8 下溢只是
多计一次,但配对调用是纪律）。

### 24.5 验证清单

- [ ] 播放流畅（解码 1-2ms + blit,10fps 帧预算 100ms 绰绰有余）
- [ ] 颜色正确（与脚本端解码图一致）
- [ ] 双击立即切速率条,单击约 300ms 后暂停/恢复,互不干扰
- [ ] 播放中不熄屏;暂停后恢复默认熄屏策略
- [ ] 退出 App 后 `keep_screen_on` 已释放（看别的 app 能正常熄屏）

---

## 二十五、tidy 拆目录的附属文件 bug + 生成期拆分（2026-10）

> 原需求：`album_optimize.py` 要在生成期就拆大目录，避免 C app 处理。
> 实际排查发现设备端 tidy 本身就有 bug。

### 25.1 设备端 tidy 的真实参数（`cos_album.c` / `cos_texthub.c`）

```c
#define ALBUM_TIDY_LOCK      "/sdcard/album/TIDY_LOCK"   // 锁文件,存在则跳过
#define ALBUM_TIDY_THRESHOLD 100    // 文件夹内文件数 > 100 就拆分
#define ALBUM_TIDY_CHUNK     100    // 拆分后每份最多 100
#define ALBUM_MAX            256    // 单目录读取上限(超出截断)
```

Texthub 完全同构（`TH_TIDY_*`，`TH_FM_MAX_CHILD=300`）。
**上次"整理分割大文件夹"就是它在首次打开时自动做的。**

### 25.2 【核心 bug】tidy 只搬图片，不搬 `.thumb`/`.tiles`

`_tidy_list()` 第 2539 行：

```c
if (name[0] == '\0' || name[0] == '.') continue;  /* . .. .thumb ... */
```

`.thumb` / `.tiles` 以 '.' 开头 → **被当隐藏项跳过**，既不算文件也不递归。
于是拆分时图片移到 `xxx_1/`，附属文件留在 `xxx/`：

- 设备查找是**严格同目录**（`<img dir>/.thumb/<base>.bin`）
- 结果：子目录里的图全部无法显示缩略图、双击放大失效

**修法**：`_tidy_move_assets(src_dir, dst_dir, fname)`，在图片 move 成功后
把 `.thumb/<base>.bin` 和整个 `.tiles/<base>/` 一起搬过去。
找不到就静默跳过（没预编码过的图本来就没有）。

### 25.3 顺带：tidy 后历史/星标路径全部失效

历史文件和星标文件里存的是**绝对路径**。文件移动后：

- `s_hist_img` / `s_fm_anchor`（Album）、`s_fm_anchor`（Texthub）指向旧路径
- `stars.txt` / `th_stars.txt` 每一行都指向旧路径

→ 下次进 App 恢复失败、星标点不开。
**修法**：`_tidy_fix_recorded_path(old, new)`，move 成功后原地重写。
星标文件按行精确匹配替换（**不能用 strstr 全局替换**，否则路径前缀相同
的其他条目会被误改）。

### 25.4 生成期拆分：在 PATH 层拆，不要在文件层拆

`album_optimize.py` 新增 `split_large_dirs(items, chunk, threshold)`：

```python
# 按目录分组 -> 超过 threshold 的按排序切成 <dir>_1, <dir>_2 ...
# 返回重写后的 (rel, full) 列表
```

**关键设计：只改 `rel`（输出相对路径），不动文件。**
因为 `process_one()` 的 `.thumb`/`.tiles` 是从 `out_full` 的目录推导的：

```python
img_dir = os.path.dirname(out_full)   # 图片在哪个目录,附属文件就在哪
```

路径一改，附属文件天然跟着走 —— **不需要任何额外的搬运逻辑**。
这比"先输出再搬文件"可靠得多。

新参数 `--max-per-dir`（默认 100，对齐 `TIDY_CHUNK`；0 关闭）。

### 25.5 分工建议

| 场景 | 工具 |
|---|---|
| 首次从原图生成 | `album_optimize.py`（自带拆分） |
| 图片已在卡上、附属文件错位 | `album_repair.py --prune` |
| 旧卡已有大目录 | 设备端 tidy 现在能正确处理（已修） |

### 25.6 验证清单

- [ ] 250 张 → 100/100/50，无目录超上限
- [ ] `album/<dir>_1/.thumb` 与 `.tiles` 数量 == 该目录图片数
- [ ] 设备 tidy 拆一个大目录后，子目录里每张图都能缩略图 + 双击放大
- [ ] tidy 后重进 App 能恢复上次浏览的图片
- [ ] tidy 后星标列表里的条目仍能打开

---

## 二十六、【真·根因】整段共用一个调色板 → 颜色错乱（2026-11）

> 颜色始终不对。用户提供了原片 `cyberpunk:edgerunners2.mp4`，实测定位。

### 26.1 错误的三次迭代

| 版本 | 做法 | 结果 |
|---|---|---|
| v1 | RGB565 帧 | 正常，但体积大 |
| v2 | 4bpp + **每段共用段末一份调色板** | **63/64 帧颜色错乱** |
| v3 | 4bpp + **每帧自带调色板** | 正确 |

v2 的动机是省空间（64B×64 帧 → 64B/段），但**根本性错误**：

```python
last_pal = palette_rgba(q)   # 只保留最后一帧的调色板
```

median-cut 是**逐帧自适应**的，所以"第 0 帧的索引 5"和"第 30 帧的索引 5"
是两个完全不同的颜色。共用一份调色板 = 63 帧全部按错误的颜色表解释。

### 26.2 为什么表现是"整体偏暗发红"而不是"花屏"

错误调色板恰好也是**本帧的真子集**（同场景相邻帧颜色相近），所以：

- 空间结构完全正确（索引值没变）
- 颜色整体偏移 → 偏暗、偏红、对比度异常

`ref mean RGB (117,137,138)` vs `dev (116,137,137)` —— **修复后数值几乎重合**。
错误的 v2 则是 `(131) vs (9)`，亮度差 14 倍。

### 26.3 定位方法（可复用）

不要靠肉眼看"像不像"，直接**逐帧对比均值**：

```python
# 参考: ffmpeg 按同样 fps/scale 抽帧
raw = subprocess.run([ffmpeg, '-i', src, '-vf','fps=10,scale=240:134',
                      '-f','rawvideo','-pix_fmt','rgb24','-']).stdout
# 设备: 完整复刻 clip_get_frame() 的段内定位 + 4bpp 解包 + 该帧调色板
# 比较每帧 mean RGB, 跨段边界(63/64)也要比
```

**关键：一定要跨段边界取样**。共用调色板的 bug 在第 0 帧恰好不明显
（用的是最后一帧的颜色，同场景相近），越往后越偏。

### 26.4 修复要点（两端都要改）

**Python**：
```python
buf.append(pack_4bpp(q))
buf.append(palette_rgba(q))        # 调色板黏在它自己的帧后面
# 段布局: [f0][pal0][f1][pal1]...   ->  n*(pix+64)
```

**C (`clip_get_frame`)**：
```c
const uint8_t *frame_base = p->buf[s] + local * (pix + pal_bytes);
_build_lut_from(frame_base + pix, lut);   // 读这一帧自己的调色板
```

**C (`_load_chunk`)**：每帧必须把**像素和调色板一起**读进槽位，
`copy = stride`（layout 1），否则解码时无调色板可读。

### 26.5 兼容旧包

`_read_index` 靠段字节数反推布局：
`byt == frm*(pix+64)` → layout 1（正确），`byt == frm*pix+64` → layout 0（旧）。

layout 0 仍能打开（不至于 NO CLIP），但颜色依旧是错的 ——
**旧包必须用新脚本重新生成**，无法在设备端补救。

### 26.6 开销

每帧多 64B 调色板：240×134 时 `(16080+64)/16080 = 1.004`，**约 0.4%**。
为了一点体积牺牲正确性是不划算的买卖。

### 26.7 教训

**"能省一点空间"的优化，如果破坏了语义正确性，就绝不该做。**
逐帧自适应的调色板天然是 per-frame 数据，硬要提升成 per-segment
就是把它变成了"近似"，而近似在这里的代价是整片颜色报废。

---

## 二十七、NO CLIP 第二因：文件名含冒号，FAT 存不下（2026-11）

> 修好颜色后重新生成，再次 NO CLIP。但 FM 能列出条目。

### 27.1 现象组合本身就是线索

| 现象 | 含义 |
|---|---|
| FM 列表**能看到**条目 | 目录确实存在（列表是读磁盘真实目录名） |
| 打开 → **NO CLIP** | `clip_probe` 用**名字推导路径**失败 |

两者矛盾 → **磁盘上的目录名 ≠ 设备推导出的目录名**。

### 27.2 根因：`:` 在 FAT32/exFAT 上是非法字符

源文件 `cyberpunk:edgerunners2.mp4`，脚本在 Linux 上创建了
`.clip/cyberpunk:edgerunners2/` —— **Linux 允许冒号**。

但把 `videos/` 拷到 SD 卡（FAT32/exFAT）时：

- 冒号非法 → 拷贝失败，或被静默改名
- 设备按原名推导 `.clip/cyberpunk:edgerunners2`
- 磁盘上实际叫别的名字 → **找不到 → NO CLIP**

而 FM 列表读的是**磁盘真实目录名**，所以能看到一个"孤儿"条目。

### 27.3 修法：两端用同一套清洗规则

```python
_FS_BAD = ':\\/*?"<>|'
def safe_name(name): ...     # 非法字符 -> '_'，去掉尾部 '.'/' '
```
```c
static void _sanitize_name(...)   // C 端逐字符等价实现
```

**必须两端完全一致**，否则又是一次"名字推导不上"。
已用 6 组用例（含 `: * ? . | < > " 空格`）验证两端输出逐字节相同。

顺带处理：FAT 会**静默丢弃尾部空格和点**，所以两端都 `rstrip(" .")`，
否则 `test.` → 磁盘 `test` → 推导 `test.` → 又不匹配。

### 27.4 教训：跨文件系统边界的名字必须归一化

开发机（ext4/btrfs）允许的字符 **比目标卡（FAT32）多**：
`: * ? " < > | \ /` 以及结尾的 `.` / 空格。

**只要产物要落到可移动介质上，生成期就必须按目标 FS 的规则清洗名字**，
不能假定"Linux 能建就能拷"。

这类 bug 的特征是"列表有、打开失败"——因为列目录读真实名、
打开走推导名，两条路径的取名方式不一致时就分裂了。

### 27.5 同时加了诊断日志

`clip_open` 现在第一步就打印：
```
Video: probe <dir> | meta fps=10 240x134 frames=769 segf=64 segs=13
```
`_read_index` 的每个失败点也分开了：
short read / bad magic / **version mismatch（提示重跑脚本）** / size mismatch。

以后再遇到 NO CLIP，日志一行就能定位到是哪一层拒绝的。

---

## 二十八、lv_image 的 ADV_HITTEST 吞掉手势 + 帧率预测日志（2026-11）

> 双击/单击失效;要求新增可编译开关控制的帧率预测日志。

### 28.1 【手势失效】lv_image 默认开 ADV_HITTEST

`lv_image` 构造函数里有：

```c
lv_obj_add_flag(obj, LV_OBJ_FLAG_ADV_HITTEST);   // 仅非透明像素命中
```

所以把画面从"自绘 canvas"改回 `lv_image` 后:

- 帧是 240x134,放进 238x90 的 `LV_IMAGE_ALIGN_CONTAIN` 盒子里
- 上下/左右留黑边(letterbox),这些透明区域**不响应点击**
- 圆屏四角也裁掉了 → 用户在黑边/角落点按,事件永远不派发

**修法**:`lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_ADV_HITTEST)`,
让整个盒子都是可点区域。`lv_image_set_src` 不会重新加回该标志,修复持久。

**教训**:用 `lv_image` 承载交互时,先查它构造函数的默认 flag——
ADV_HITTEST 是"图片专用"的隐藏陷阱,和"点击目标应是可见矩形"的直觉相反。

### 28.2 帧率预测日志(编译开关)

需求:根据设备实际播放情况,预测当前分辨率下还能支持多高的帧率,
做成编译开关,发布可关闭。

实现(cos_video.c):

```c
#ifndef COS_VIDEO_FPS_PROFILE
#define COS_VIDEO_FPS_PROFILE  0     /* 默认关闭 */
#endif
```

`_play_tick` 里测"推进一帧 + 渲染"的耗时,滚动累计 30 帧后输出:

```
Video: fps profile 240x134 | avg 6ms max 18ms => stable ~55 fps (budget 18ms/frame)
```

预测口径:`fps = 1000 / max(avg, 1.5x max)` —— 给峰值留 1.5 倍余量。
只统计解码+渲染,**不含 SD 读**(读已在 loader 里预取,不占播放路径)。

开关方式:默认关闭;诊断时加 `-DCOS_VIDEO_FPS_PROFILE=1` 编译,或用
`CONFIG_` 项接入 menuconfig。每个 clip 播放时重置一次统计,避免跨视频混淆。

### 28.3 验证清单

- [ ] 画面中央、黑边、圆屏角落都能触发单击/双击
- [ ] 开关 0 编译:无 profile 代码(无额外开销)
- [ ] 开关 1 编译:播放 30 帧后输出预测日志,数值合理

---

## 二十九、手势用透明按钮层 + LV_USE_FLOAT=0 的浮点格式化坑（2026-11）

> 双击/单击很难生效;倍速栏只显示 "x" 没有数字;fps profile 日志没出现。

### 29.1 【手势】lv_image 作手势目标不可靠 → 换透明 lv_button 层

lv_image 的问题有三重:
1. 尺寸跟随位图:240x134 放进 238x90 CONTAIN,四周透明
2. ADV_HITTEST 只认非透明像素
3. `src=NULL`(还没首帧)时根本没有命中区域

即使移除了 ADV_HITTEST,"点击目标"仍受图像几何牵制,体验飘忽。

**修法**:`lv_image` 只负责显示,上面叠一个**透明 `lv_button`** 作为手势层:

```c
s_gesture = lv_button_create(s_root);
lv_obj_remove_style_all(s_gesture);
lv_obj_set_size(s_gesture, 238, 90);
lv_obj_set_style_bg_opa(s_gesture, LV_OPA_TRANSP, 0);
lv_obj_add_flag(s_gesture, LV_OBJ_FLAG_CLICKABLE);
// 事件绑在 s_gesture 上
```

固定尺寸 + 透明背景 + CLICKABLE,命中区域和显示彻底解耦。
**教训:显示控件和交互控件要分离,别让一个控件同时干两件脆弱的活。**

### 29.2 【手势】阈值太紧

- `VIDEO_DRAG_PX` 8 → 16:手指轻触抖 6-10px 会被误判成拖拽,取消 tap
- `VIDEO_DOUBLE_TAP_MS` 300 → 400:240px 手表上二次点击常落在 300ms 外

### 29.3 【速率无数字】LV_USE_FLOAT=0 禁用 %f

`CONFIG_LV_USE_FLOAT is not set` → `LV_USE_FLOAT=0` →

```c
// lv_sprintf_builtin.c
#define PRINTF_DISABLE_SUPPORT_FLOAT    (!LV_USE_FLOAT)
```

于是 `lv_label_set_text_fmt("%.2fx", 1.5)` 只输出 "x",数字被吞。

**修法**:手工格式化整数(permille 已存整数,天然无浮点):

```c
uint32_t whole = s_rate_milli / 1000u;
uint32_t frac  = s_rate_milli % 1000u / 10u;
lv_label_set_text_fmt(s_bar_val, "%lu.%02lux", whole, frac);
```

**教训:嵌入式 LVGL 里 `%f` 可能被编译期掐掉,凡是 `lv_*_set_text_fmt`
含浮点的地方,要么用整数手动拼,要么先确认 `LV_USE_FLOAT`。**
这个坑极其隐蔽:不报错、不崩溃,只是格式化结果静默残缺。

### 29.4 fps profile 日志没出现的原因

`#ifndef COS_VIDEO_FPS_PROFILE` 默认 0,之前只改了 C 源没接进构建,
`idf.py build` 不会带 `-D`。现在接进了 CMake:

```cmake
set(COS_VIDEO_FPS_PROFILE 0 CACHE STRING "...")
if(COS_VIDEO_FPS_PROFILE)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC COS_VIDEO_FPS_PROFILE=1)
endif()
```

开关方式:`idf.py build -DCOS_VIDEO_FPS_PROFILE=1`(或 menuconfig)。
已验证:开关 1 时 `"fps profile"` 字符串编进 libmain.a,开关 0 时不编。

---

## 三十、播放结束不循环 + 用 LVGL 原生点击识别 + 双条布局（2026-11）

> 视频播完不要重播;双击仍难生效;缩小胶囊、做两条(进度条/速率条),速率显示在右侧。

### 30.1 播完不循环,静等触摸

`_play_tick` 原来 `next >= total` 时 `next = 0` 无限循环。改为:

```c
if (next >= total) { _play_stop(); return; }   // 停在最后一帧
```

`_play_stop()` 会释放 `cos_pm_set_keep_screen_on(false)`,于是屏幕交回
系统熄屏策略,自然进入"熄屏等触摸唤醒"。

配套三处 **不要在唤醒/恢复时重启已结束的片子**:

```c
int total = clip_frame_count(s_player);
if (total > 0 && s_frame < total - 1) _play_start();
```
- `_load_tick` 的 `s_screen_off` 恢复分支
- `_on_resume`
- 单击处理:已到最后一帧时先 `_seek_frame(0)` 再 `_play_start()`(重播)

### 30.2 【双击难生效·真因】用 LVGL 原生点击识别,别自己数时间戳

`lv_indev.c` 的 `indev_proc_short_click()` 已经实现了完整的点击连击判定:

```c
indev->pointer.short_click_streak++;                       // 连击计数
if (lv_tick_elaps(last) > indev->long_press_time) streak=1; // 超时重置
if (dx*dx+dy*dy > scroll_limit*scroll_limit)  streak=1;     // 移太远重置
switch ((streak-1)%3) { case 0: SINGLE; case 1: DOUBLE; case 2: TRIPLE; }
```

默认 `long_press_time=400ms`、`scroll_limit=10px`。

自己维护 `s_last_tap_t` + 一次性 timer 的方案有三个问题:
1. 与 `lv_indev` 的连击状态**各记各的**,两边判定不一致
2. 回调里 `lv_timer_delete(t)` 删自己,边界情况易残留
3. 一旦按下-抬起间隔与自定窗口不匹配,双击**完全不触发**

改为直接用原生事件:

```c
lv_obj_add_event_cb(s_gesture, cb, LV_EVENT_SHORT_CLICKED, NULL);   // 单击
lv_obj_add_event_cb(s_gesture, cb, LV_EVENT_DOUBLE_CLICKED, NULL);  // 双击
```

**额外好处**:`SHORT_CLICKED` 只在连击结算后发出,双击的第一次点击
**不会**触发单击动作,不需要"先执行再回滚",也就没有闪一下的问题。

### 30.3 单一"双模式条"→ 两条常驻条

旧设计:一个条 + 双击切模式(进度↔速率)。问题是:
- 任何时刻只有一半功能可见
- 切换依赖那个不稳的双击
- 用户不知道当前是哪种模式

新布局(240 圆屏,已解析验证四角全在圆内、无重叠):

| 元素 | y | x | 说明 |
|---|---|---|---|
| 名称 | 24..42 | 全宽 | 滚动 |
| 画面 | 46..135 | 1..239 | 238x89 CONTAIN |
| 进度条 | 137..151 | 16..144 | 蓝色,右侧 `0:12/0:43` |
| 速率条 | 153..167 | 16..144 | 琥珀色,右侧 `1.50x` |
| 胶囊 | 180..220 | 54..186 | 132x40(原 156x56) |

### 30.4 圆屏布局必须"逐角验证",不能只看肉眼

胶囊从 156x56 缩到 140x44 时,**底角仍在圆外**:

```
W=140 H=44 y190..234 x50..190 -> (50,234) 和 (190,234) 超出圆
```

因为圆在底部收窄极快。用解析式逐角检查后定到 `132x40 @ y180`:

```python
def inside(x,y,r=120): return (x-120)**2+(y-120)**2 <= r*r
all(inside(x,y) for x in (x1,x2) for y in (y1,y2))
```

**教训:圆屏上任何矩形控件都要做"四角在圆内"检查**,
靠目测或经验数字会反复返工。

### 30.5 单击/双击与拖动的关系

拖动判定(PRESSING 里超过 `VIDEO_DRAG_PX`)不再用来"取消 tap"——
LVGL 自己在移动超 `scroll_limit` 时就不发 SHORT_CLICKED 了。
现在这个标志只用于按压高亮,逻辑更简单。

---

## 三十一、帧耗时实测 18ms：PSRAM 逐像素写 + -Og + XIP（2026-11）

> 打开 profile 开关后实测:
> `per-frame avg 18197us (decode 11473us + set_src 6724us) max 180390us
>  => spin limit ~3 fps | now 44ms/frame, CPU 41%`

### 31.1 先用数字反推,别猜

240x134 = 32160 像素,decode 11473us → **356 ns/像素**。

正常内存展开(查表+写 2 字节)应该是 **个位数纳秒**,356ns 说明
**每次写都在付访问延迟,而不是带宽**。→ 定位到 PSRAM 小事务。

### 31.2 根因链

1. **缓冲都在 PSRAM**:`COS_MEM_POOL_ALLOC_THRESHOLD = 8KB`,
   帧缓冲 64KB、段缓冲 1MB 全部走 PSRAM。
2. **PSRAM 是 SPI/OCT 挂载**,单次随机访问有固定延迟;
   逐 16-bit 写无法利用突发传输,代价全在事务开销上。
3. **内部 DRAM 放不下**:steady-state 只剩 ~12KB(代码注释里已写明),
   64KB 帧缓冲无处可挪 —— 不能靠"放内部"解决。
4. **`-Og` 拖慢**:全局 `CONFIG_COMPILER_OPTIMIZATION_DEBUG=y`。
5. **Flash 是 DIO/40MHz**:代码 XIP 取指带宽低,`-Og` 的冗长代码更吃亏。

### 31.3 修的:合并写事务

```c
// 改前:每源字节 2 次 16-bit 写
out[x] = lut[b>>4]; out[x+1] = lut[b & 0x0F];

// 改后:每源字节 1 次 32-bit 写(2 像素打包)
uint32_t w = (uint32_t)lut[b>>4] | ((uint32_t)lut[b & 0x0F] << 16);
*out++ = w;
```
小端下 `w` 的低 16 位是左像素,与 `out[0],out[1]` 逐字节等价
(已用独立测试程序比对确认)。

### 31.4 修的:单文件 -O2

```cmake
set_source_files_properties(
    ".../cos_video.c" ".../cos_video_player.c"
    PROPERTIES COMPILE_OPTIONS "-O2")
```
GCC 取最后一个 `-O`,已确认 compile_commands.json 里是 `-Og -O2`。

### 31.5 仍存在的固有成本(无法消除)

- `lv_image_set_src()` **每次都 `lv_obj_invalidate()`**(lv_image.c:155),
  即每帧强制重绘整块画面 → 6.7ms/set_src 属正常代价,
  除非改成直接操作 draw buffer 绕开 LVGL 重绘。
- 帧数据必须每帧展开一次(4bpp 索引 → RGB565),这是格式决定的。

### 31.6 Flash 模式(未改,有风险)

`sdkconfig` 当前 `CONFIG_ESPTOOLPY_FLASHMODE_DIO` + `FLASHFREQ_40M`,
理论可提到 QIO/80MHz 提速 XIP。**但 QIO 依赖硬件走线支持,误改会变砖**,
所以没有擅自修改,仅记录为可选优化项。

### 31.7 教训

性能问题先用"单位量"(ns/像素、MB/s)把数量级算出来,
就能立刻区分"算法问题"和"访存问题"。
356ns/像素这种数字一眼就知道不是算法错,而是每次访问都在付延迟。

---

## 三十二、三个 App 的底部胶囊统一为 132x40（2026-11）

> 把 Album / Texthub 的悬浮胶囊改成和 Video 一致的大小。

### 32.1 顺带修掉的圆屏裁切

三个 App 原本是 156x56 @ `BOTTOM_MID, 0, -12`,即 y172..228、x42..198。
逐角验证:

```
(42,228) 和 (198,228) 在圆外   -> 底角被 round mask 切掉
```

改成 **132x40 @ y180**(x54..186)后四角全部在圆内。

**又一次印证 30.4 的结论:圆屏上的矩形控件必须逐角验算。**
这次两个 App 的胶囊底部两角一直是缺的,只是没人注意到——
因为切掉的正好是圆角边缘,看起来"像是设计的圆角"。

### 32.2 统一参数

| 项 | 值 |
|---|---|
| 胶囊 | 132 x 40,圆角 20(= h/2) |
| 位置 | `set_pos((240-132)/2, 240-20-40)` = y180 |
| 按钮 | 3 个 38 x 32,左右边距 6 |

Video 用宏 (`CAPSULE_W/H/Y`),Album/Texthub 直接写字面量并注明
"match the Video app",避免以后再次漂移。

### 32.3 未动的部分

底部指示标签(`BOTTOM_LEFT, 8, -16`,即 y212..224)与胶囊在
x54..104 / y212..220 有轻微重叠。三个 App 一致,且 Video 一直是
这么显示的没有视觉问题(胶囊从 x54 起,短文本不会压上),
所以保持原样,不引入新的差异。

---

# Agent 经验总结：Material 3 改造、表盘图片轮播与「深睡后配置被清空」排查（2026-12）

> 来源：多轮真实改造与真机串口日志（XIAO ESP32-S3 + Round Display，Reset reason=8 deep-sleep wake）。
> 覆盖：M3 token 化、去 CPU/内存装饰、表盘重做、图片包轮播、Wallpaper C App、README 重写。
> **本次最值钱的一条**：深睡后壁纸丢失，不是加载时机、不是配置写入失败，而是**开机诊断代码用 `fopen(...,"wb")` 打开真实 `cfg.json` 并写入 `{}`，每次启动都把配置文件清空**。

---

## 一、Bug 一句话结论

**启动诊断代码拿真实配置文件做了写测试**：`port/esp32s3/main/main.c` 的 `[DIAG-FS]` 块在 SD 挂载后
`fopen("/sdcard/.sys/config/cfg.json", "wb")` 并 `fputs("{}", f)` —— `wb` 模式**先截断文件**，
于是**每次开机（含深睡唤醒，深睡唤醒=完整重启）都把 cfg.json 重置为空对象**。
所有保存的键（`watchface_pack`、`wf_id`、闹钟、倒计时、代理…）全部丢失，表盘日志表现为
`carousel: no pack selected ... want=0`。

---

## 二、Material 3 改造落地要点（可复用）

### 2.1 单一 token 表 + 离线调色板，运行时零取色计算
- 种子色 `0x2094FA`（原名义主色 `COS_COLOR_BLUE`，与运行时实际 `LV_PALETTE_BLUE`≈`0x2196F3` 一致）。
- `scripts/gen_m3_palette.py` 离线生成 tonal palette（CIELAB L* 近似 HCT tone + gamut clip），
  固化 26 个色角色到 `src/ui/theme/cos_theme.h` 的 `C_*` 宏；固件只查表，不做颜色运算。
  - 坑：逆变换 `f⁻¹(t)` 在 `t ≤ (6/29)³` 分支**不要多乘 3**，否则低亮度 tone 全错（曾生成出比 tone 4 还亮的 tone 6）。
- 四类 token 集中一处：颜色 `C_*` / 形状 `SHAPE_XS..FULL` / 字体 `T_DISPLAY..LABEL` / 动效 `MOTION_*`。
  旧 `COS_THEME_*` 别名指向新 token，四套并存主题（COS/WOS/liquid-glass/theme-manager）合并。
- 主题注入点 `cos_core.c` 从硬编码 `lv_palette_main(LV_PALETTE_BLUE/RED)` 改为 `cos_theme_set(C_PRIMARY, C_SECONDARY, ...)`。

### 2.2 去 CPU/内存开销（用户明确要求）
- 所有 `shadow_width` 清零；去模糊/大面积渐变；liquid-glass 只留 1px 高光边框。
- 删装饰性动画：循环呼吸（400ms 无限）、按压缩放、逐控件 fade-in、JS 打字机、Glitch 40ms 无限循环、状态闪烁。
- 保留的轻量反馈都受 `COS_MOTION_DISABLE` 控制：按钮 state layer 100ms、开关/滑块 150ms、
  表冠焦点轮廓淡入 100ms、JS 按压脉冲一次性约 140ms。
- LVGL9 API：`lv_anim_set_time` → `lv_anim_set_duration` 全量迁移。
- 坑：`replace_all("lv_anim_set_time(",...)` 会误伤 `sni_api_lv_anim_set_time(` 这个 **JS 绑定函数名**
  （它包含该子串）。函数名必须保留，只改函数体内的 LVGL 调用。

### 2.3 表盘重做
- 主时间 `DD:HH:MM`（40px 大号），辅助行 `英文星期缩写 · 节日名`（小号），无标题，纯白 `0xFFFFFF`。
- 节日从 Calendar 获取：在 `cos_calendar.c/h` 导出 `cos_calendar_festival_name()`，
  惰性加载 `/sdcard/calendar/festival.json` 并缓存在**独立**静态数组（与 App 的 `s_fests` 解耦，加载不触发 UI）。
- 主时间仅分钟变化时重绘，辅助行仅日期变化时重绘，不做每秒 `lv_label_set_text`。
- **中文字号坑**：16px 档 `jbm_16` 的 fallback 是 `han_sans_16`（仅 177 字旧提示文案子集），
  节日汉字不在子集 → 回退到全量 `han_sans_22`，看起来比英文大很多。
  改用 `COS_FONT_SIZE_MICRO`(13px) → `jbm_13` fallback 到 `han_sans_13`（全 CJK），中英文一致变小。
  **排查套路：先查字体 fallback 链，别急着调字号数字。**

---

## 三、表盘图片轮播 + Wallpaper C App

### 3.1 数据契约
```
/sdcard/watchface/<pack>/manifest.json   # {"name":..., "images":["img_001.png",...]}
/sdcard/watchface/<pack>/img_001.png     # 1:1 比例，脚本预生成
```
- 选中包名存配置键 `watchface_pack`（由 Wallpaper App 写入）。
- 表盘 on_enter/on_resume 加载；双击表盘切下一张；SD 不可用/未选包/解码失败一律隐藏背景，不崩。
- 内存：切图时先 `lv_image_set_src(new)` 再 `lv_image_cache_drop(old)` —— **顺序不能反**：
  旧图仍被 widget 引用时 drop 不掉，先切换释放引用才能真正回收解码缓存。

### 3.2 配套脚本与 App
- `scripts/watchface_pack.py`：居中裁剪 1:1 → 缩放 240×240 → 调色板 PNG（`--colors 256` + optimize）→ 写 manifest。
- Wallpaper C App（`src/apps/wallpaper/`）：仿 Notepad，列出 `/sdcard/watchface` 下所有文件夹，
  右侧「+」选用/取消（写 `watchface_pack`），不预览图片。
  - 图标用 `resources/images/icon/wallpaper.png` → `python3 scripts/icon/webp2c.py ... --size 36 --name wallpaper`
    生成 `cos_icon_wallpaper.c`（编译进 Flash，**不依赖 SD 上的 icon.bin**）。
  - 注册四处：`cos_app_list.h` 枚举、`cos_app_list.c` 三数组 + `_app_list_resolve_icon` 特例、
    `cos_image_resuorces.h` 占位宏、`port/esp32s3/main/CMakeLists.txt` 显式加入图标 .c。
  - **新增 .c 文件后必须重新 `cmake -S simulator -B simulator/build`**：根 CMake 用 `GLOB_RECURSE`，
    不重跑 configure 不会纳入新源文件。

---

## 四、深睡后壁纸丢失：两次误判与最终根因（本次核心）

### 4.1 现象与日志
```text
Board: Reset reason: 8 (deep-sleep wake)
[WFBuiltin] carousel: no pack selected (sdcard unavailable or empty config)
[WFBuiltin] carousel: no background, schedule retry (5 left, want=0)
```
`want=0` = 配置键 `watchface_pack` 根本没读到。**这个标志位直接把问题从"加载层"移到"配置层"。**

### 4.2 误判一：加载时机（错）
症状是"冷启动丢、去 App 转一圈返回就好"，且 `on_enter` 失败、`on_resume` 成功，
很像 SD/解码器未就绪 → 加了"2 秒后重试、最多 5 次"的兜底。
但用户烧录后仍 `want=0` —— **重试再多次也读不到一个已被清空的文件**。
教训：重试只能治"偶发时序"，治不了"持久化被破坏"；看到 `want=0` 应先查配置文件内容。

### 4.3 误判二：config set 空对象覆盖（真隐患，但非本次主因）
所有 `cos_config_set_*` 原本是 `load cfg.json → 改一键 → save 整个文件`，
load 失败时 `cJSON_CreateObject()` 空白对象再 save，会把其他键全抹掉。已修：
`_config_load_for_set()` —— 文件存在但 load 失败就**放弃写入**，仅首次启动（文件不存在）才新建空对象；
`cos_service_config_init()` 里 cfg.json 存在但解析失败也**保留文件**，不再 `_create_default_cfg_json` 覆盖。
这个是真 bug，但不是本次 `want=0` 的原因（启动时几十次 set 都显示 Successfully）。

### 4.4 真因：启动诊断代码每次清空 cfg.json
日志铁证（开机早期、SD 挂载后、`cos_init()` 之前）：
```text
[DIAG-FS] 5 fopen /sdcard/.sys/config/cfg.json wb -> OK errno=0 (Success)
```
`port/esp32s3/main/main.c` 的 `[DIAG-FS]` 块（定位历史 `fopen("wb") errno=22` 的临时实验）：
```c
f = fopen("/sdcard/.sys/config/cfg.json", "wb");   // 截断真实配置
if (f) { fputs("{}", f); fclose(f); }              // 写空对象
```
深睡唤醒 = 完整重启 → 每次唤醒都重跑这段 → 配置必被清空。
"去 App 重新设置"只是把键临时写回，下次启动又被清掉，所以用户反复遇到。

### 4.5 修复
1. 删除整个 `[DIAG-FS]` 诊断块（历史遗留，拿真实配置文件做写测试，还在 SD 上留下 `_fs_test.txt` 垃圾）。
2. 表盘兜底重试收紧为"仅配置已选包但加载失败时重试"；未选包是正常状态，停止重试。
3. 保留 4.3 的 config set 防护与 ENOENT 日志静默作为兜底。

### 4.6 顺带消除的日志噪音
`config.json` 的 ERROR 来自 alarm/countdown 每秒 tick 读**尚未创建**的 app 私有配置：
- `cos_fs_port_posix.c`：`fopen` 失败且 `errno == ENOENT` 时不再打 ERROR（文件不存在是正常状态，调用方已 `if (!data) return;`）。
- `cos_service_storage.c`：`cos_storage_read_file_immediate` 打不开文件不再打 ERROR（底层只对真实错误记录）。
- 真实错误（权限、IO）仍会打印，不会被掩盖。
- 注意：真机日志若仍出现这些 ERROR，说明**固件未重新烧录**（模拟器验证通过不代表真机生效）。

---

## 五、通用教训（跨项目可复用）

1. **调试/诊断代码绝不能写真实配置文件**。要测写权限就用 `_fs_test.txt` 这类专用临时文件，
   `fopen(path,"wb")` 会**先截断**，哪怕只写 `{}` 也是破坏性操作。
2. **深睡唤醒 = 完整重启**：所有"开机时执行一次"的代码都会重跑。排查"唤醒后状态丢失"时，
   先全书搜索启动路径里对目标文件的写操作，再看业务层。
3. **日志里的 `[DIAG-*]` 块是重点嫌疑人**：这类历史实验代码常有副作用，且早就没人记得。
   本次从一行 `fopen cfg.json wb` 直接锁定根因，比继续改业务层快几个数量级。
4. **"配置读不到"和"配置加载失败"是两类问题**：前者查持久化/配置文件内容，后者查时序/解码。
   用日志里的标志（如 `want=0`、直接打印配置值）先分流，再决定修哪层。
5. **时间/日期类 UI 的中文 fallback 链**要实测：子集字库不含的字符会跳到全量字库，字号突变是常见"中文太大"根因。
6. **错误日志要区分"正常缺失"与"真实故障"**：ENOENT 对可选文件是常态，按 ERROR 刷屏会淹没真问题；
   在文件系统边界统一静默处理，调用方用返回值判断。
7. **新增源文件要重新 configure**：`GLOB_RECURSE` 不会自动感知新文件；图标 .c 还要显式加入真机 CMake 列表。

---

## 六、验证清单（本次改动后）

- [ ] 真机：Wallpaper App 选包 → 深睡 → 唤醒，壁纸保持（日志不再 `want=0`）
- [ ] 启动日志不再出现 `[DIAG-FS] ... cfg.json wb`
- [ ] `cat /sdcard/.sys/config/cfg.json` 里 `watchface_pack` 键跨重启仍在
- [ ] 双击表盘切下一张；SD 卡拔出/无包时表盘正常显示纯文字，不崩
- [ ] 节日中文与英文同为 13px 档，无字号突变
- [ ] `node --check apps/{stopwatch,timer,breach}/main.js`；模拟器 `ui_framework`/`launcher`/`watchface_gesture` 全过
- [ ] 真机 ERROR 日志无 `app_data/.../config.json` 的 ENOENT 噪音（确认已烧录新固件）
