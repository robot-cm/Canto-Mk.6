---
name: lvgl-design
description: Guidance for unifying the Canto-Mk.6 LVGL 9 UI under Google Material You (Material 3) tokens, with restrained motion. Covers project-specific audit, single-seed tonal palette, style reuse, crown-input focus, and embedded display constraints.
license: Complete terms in LICENSE.txt
---

# LVGL 9 UI 设计 —— Material You 统一改造（Canto-Mk.6 适配版）

设计方向已经确定：Google Material You / Material 3。任务不是发明视觉身份，而是把现有界面收敛到一套完整、一致的 M3 token 上。执行规范就是正确做法；半套 M3、半套旧样式才是问题。

本项目**不存在单一视觉系统**，这是首要问题，不是"稍微调一调"就能解决：

| 现有系统 | 位置 | 问题 |
|---|---|---|
| `COS_COLOR_*` | `src/ui/theme/cos_theme.h:19-39` | 定义了 `COS_COLOR_BLUE 0x2094FA` 作为主色，但 `src/kernel/core/cos_core.c:332` 实际传入主题的是 `lv_palette_main(LV_PALETTE_BLUE)` + `lv_palette_main(LV_PALETTE_RED)`——**令牌与实现脱节** |
| `WOS_COLOR_*` | `src/ui/wos/core/cos_wos_theme.h:15-35` | 独立一套 Monet 紫强调色 + glass card，与 COS 主题并存的第二套设计语言 |
| liquid glass 硬编码 | `src/ui/framework/style/cos_liquid_glass.c:13,30,60` | `0x2a3a5a` / `0x101826` / `0x22304A`，第三套色 |
| 各 App 散落值 | `src/` 下 57 个文件含 `lv_color_hex` / radius / anim | 同一角色多种值 |

必须先做"裁决 + 映射"，再做"重画"。

## 先固定约束（本项目已实测，不要凭通用经验假设）

- **LVGL 版本**：9.3.0（`third_party/lvgl/lv_version.h:9-11`）。全部按 LVGL 9 API 写。
- **分辨率与 PPI**：GC9A01，圆形 240×240，1.28 英寸，物理 PPI ≈ 187.5；`LV_DPI_DEF 130` 是软件 DPI（`port/esp32s3/main/lv_conf.h:64`），与物理值不一致，布局按 240px 画布算，不按 DPI 换算。
- **颜色深度**：`LV_COLOR_DEPTH 16`（RGB565），**不使用** `LV_COLOR_16_SWAP`——字节序交换在 `flush_cb` 里用 SWAR 完成（`cos_dev_display_gc9a01.c`）。tonal 阶梯在 RGB565 下会并色，**必须实测** `surface` 与 `surface-variant` 是否还能区分。
- **缓冲与刷新**：双 PARTIAL 缓冲，各 40 行 ×240 = 19200 B，优先 PSRAM；SPI DMA 26 MHz 异步 flush，`flush_wait_cb` 回收事务。刷新周期以 `port/esp32s3/main/lv_conf.h:62` 的 **20 ms** 为准——`third_party/lvgl/lv_conf.h:65` 写的是 30 ms，两份真机配置冲突，**改样式时不要依赖这份**。
- **输入方式（关键差异）**：触摸是 LVGL POINTER indev（CHSC6X）；**表冠不是 LVGL ENCODER indev，也没有 `lv_group_t`**——项目用 `cos_crown_encoder_report()` → dispatcher → `lv_obj_scroll_by_bounded()` 自定义滚动（`src/input/crown/cos_crown.c`），侧键同理。因此"焦点可见/outline"不会自动生效，见下方"样式系统"的适配方案。模拟器是鼠标 + 键盘，滚轮旁通到表冠回调。
- **Flash/RAM**：8 MB Flash（factory 6.94 MB + spiffs 1 MB）+ 8 MB PSRAM。internal 最大连续块约 32 KB，UI 任务栈强制 internal 24 KB；>16 KB 分配进 PSRAM。任何大对象、缓存、阴影/模糊中间缓冲都要评估落点。
- **圆形可视区**：四角是裁切区，任何贴边元素（按钮、状态栏、角标）必须落在内切安全圆内；240px 下安全区半径约 110px。这是比触摸目标尺寸更硬的约束。

动态取色在嵌入式上改为：**选一个品牌种子色 → 离线生成完整 tonal palette → 写死为 token，运行时零取色计算**。本项目当前有三套候选色（`COS_COLOR_BLUE 0x2094FA`、`WOS_COLOR_ACCENT 0xB0949E`、logo `0xDE2A00`），**第一步必须裁决唯一一个种子色**，否则后面全是徒劳。

## 改造流程：审计 → token 表 → 样板屏 → 迁移 → 回归

不要从零重画。按顺序做：

1. **盘点**：列出所有现有屏幕。本项目不是多屏架构：只有一个 `root_screen`（`src/framework/activity/cos_activity.c:1328,1483`），界面靠 **8 层 overlay**（`src/ui/widgets/overlay/cos_overlay_layer.h:8-17`：user_top / snapshot / app / header / notification / statusbar / indicator / overlay）+ activity 栈组织。另有 4 处直接挂 `lv_layer_top()` / `lv_layer_sys()` 的旁路（开机动画、锁屏、关机面板、Toast）。截图按"层"而不是按"屏"盘点。
2. **提取现状**：把当前颜色、字号、圆角、间距、动画时长列成表，标注每个值用在哪里。已知 inconsistencies：
   - 圆角并存 16 / 18 / 20 / 24 / 999 / `LV_RADIUS_CIRCLE`；
   - 动画时长并存 60 / 100 / 120 / 150 / 200 / 250 / 300 ms，slider 过渡还是 300 ms `linear`（`cos_theme.c:116`）；
   - `lv_anim_set_time()`（LVGL 9 已移除）仍存在于 `cos_service_display.c:68`、`cos_dictionary.c:659`、`cos_wos_transition.c`、`cos_wos_notification.c`、`cos_slide_widget.c`、`sni_api_lv.c:15395`——**这些是潜在编译/运行问题，迁移时一并改正为 `lv_anim_set_duration()`**。
3. **归类不一致**：区分"同一角色用了不同值"（必须合并）和"不同角色恰好同值"（保留区分）。重点找：同一按钮三种圆角、标题五种字号、灰色四近似值、阴影方向不统一、动画时长随机。本项目还要额外找：COS/WOS/liquid-glass 三套系统对同一角色的不同命名。
4. **定义唯一 token 表**：按 M3 color roles + shape scale + type scale + motion tokens，每个角色一个值。旧值一一映射（见下表）。
5. **先改一屏作为样板**：建议从单 activity 的小页面入手（Gallery 或 Power Off），**不要从 Settings 开始**——它有 4 层栈深和空壳页（`docs/page-switch-audit.md:59-79`），适合单独做信息架构收敛，不适合做视觉样板。确认观感与性能后再批量迁移。
6. **回归**：最小分辨率下不溢出、不截断；圆形四角安全区无内容；表冠滚动顺序与视觉顺序一致；触摸目标 ≥ 44×44 px（240px 画布上约 18% 边长）。

## 颜色 token（M3 roles）

至少定义这些角色，用宏包一层 `lv_color_hex()`。以下为 M3 默认基线示例值，**锁定品牌种子后整体替换**：

```c
#define C_PRIMARY             lv_color_hex(0x6750A4)
#define C_ON_PRIMARY          lv_color_hex(0xFFFFFF)
#define C_PRIMARY_CONTAINER   lv_color_hex(0xEADDFF)
#define C_ON_PRIMARY_CONTAINER lv_color_hex(0x21005D)
#define C_SECONDARY           lv_color_hex(0x625B71)
#define C_ON_SECONDARY        lv_color_hex(0xFFFFFF)
#define C_SECONDARY_CONTAINER lv_color_hex(0xE8DEF8)
#define C_ON_SECONDARY_CONTAINER lv_color_hex(0x1D192B)
#define C_TERTIARY            lv_color_hex(0x7D5260)
#define C_SURFACE             lv_color_hex(0xFEF7FF)
#define C_SURFACE_VARIANT     lv_color_hex(0xE7E0EC)
#define C_ON_SURFACE          lv_color_hex(0x1D1B20)
#define C_ON_SURFACE_VARIANT  lv_color_hex(0x49454F)
#define C_OUTLINE             lv_color_hex(0x79747E)
#define C_OUTLINE_VARIANT     lv_color_hex(0xCAC4D0)
#define C_ERROR               lv_color_hex(0xB3261E)
#define C_ON_ERROR            lv_color_hex(0xFFFFFF)
```

旧 → 新映射（写入迁移表，逐项销账）：

| 旧定义 / 位置 | 旧用途 | 新 token |
|---|---|---|
| `lv_palette_main(LV_PALETTE_BLUE)`（`cos_core.c:332`） | 主题 primary（实际生效） | `C_PRIMARY` |
| `COS_COLOR_BLUE 0x2094FA` | 名义 primary | 并入 `C_PRIMARY`，删除重复定义 |
| `lv_palette_main(LV_PALETTE_RED)` / `COS_COLOR_RED 0xFF3B30` | secondary / danger | danger → `C_ERROR`；secondary → `C_SECONDARY` |
| `COS_COLOR_DARK_GREY_2 0x242424`（按钮底） | button | `C_PRIMARY` 或 `C_SURFACE_VARIANT`，按角色定 |
| `VIEW_BG_COLOR`/`LIST_BG_COLOR` = `COS_COLOR_BLACK`（`cos_theme.c:22-24`） | 背景 | `C_SURFACE` |
| `SWITCH_BG_COLOR`/`SLIDER_MAIN_COLOR` = `0xAEB4BF`（`cos_theme.c:26-28`） | 控件 | `C_ON_SURFACE_VARIANT`（关闭态）/ `C_PRIMARY`（选中态） |
| `SLIDER_BG_COLOR 0x262737`（`cos_theme.c:29`） | 轨道 | `C_SURFACE_VARIANT` |
| `WOS_COLOR_CARD 0x1A1E26`、`WOS_COLOR_ACCENT 0xB0949E` | glass card / 强调 | `C_SURFACE` 层级 / `C_PRIMARY`，保留 WOS 语义命名做兼容别名 |
| `0x2a3a5a` / `0x101826` / `0x22304A`（liquid glass） | 卡片 / 图标底 | `C_SURFACE` 分层 + `lv_color_mix()` |
| `COS_THEME_LOGO_PRIMARY_COLOR 0xDE2A00` | logo 专用 | 可保留为品牌图形例外，不进 UI 色板 |

不要直接拿 `lv_palette_main()` 当品牌色，也不要混用 `lv_theme_default` 的蓝——`cos_core.c:332` 正是当前问题的源头。RGB565 下检查 tonal 阶梯是否并色，尤其 `surface` 与 `surface-variant` 的区分；若并色，优先拉开这两者的明度差而不是加边框补救。

## 形状与层级

- 圆角按 M3 shape scale：xs 4 / sm 8 / md 12 / lg 16 / xl 28；按钮用 pill（`LV_RADIUS_CIRCLE` 或等于高度一半）。把现有 18 / 20 / 24 收敛到 16 或 28，999 一律改 `LV_RADIUS_CIRCLE`。
- M3 的 elevation 用 tonal surface tint，不用阴影。LVGL 上用 `lv_color_mix(C_SURFACE, C_PRIMARY, ratio)` 生成不同层级表面色，ratio 取 0 / 5% / 8% / 11% / 12%。项目已有阴影优化经验（`cos_liquid_glass.c:19-22` 注释说明 16px 模糊阴影是逐像素开销大户并已移除）——**继续保持 shadow_width = 0**，不要回退。
- 分组优先用留白、表面色层级和字号，而不是给每块内容套卡片。圆形 240px 画布上，每多套一层卡片就少一圈可用内容区的呼吸空间。
- 注意 `style_view` 的尺寸/坐标样式不可删：`cos_theme.c:80-85` 注释记录过"移除后 view 塌缩到内容大小并停在左上角"的实测事故，改为逐 App 自己 set_size 之前必须保留。

## 字体

项目用的是 **JetBrains Mono + Han Sans fallback** 链（`src/config/cos_config_defaults.h:176-183`），不是 Roboto/Google Sans；替换字体等于重做 CJK 子集，成本高。策略是**保留现有字体栈，只收敛字号角色**：

```c
/* 现有 7 档：jbm_10 / 13 / 16 / 18 / 20 / 26 / 30 */
#define T_DISPLAY   cos_font_jbm_30   /* 表盘大数字、开机 */
#define T_HEADLINE  cos_font_jbm_26   /* 页面标题 */
#define T_TITLE     cos_font_jbm_20   /* 区块标题 */
#define T_BODY      cos_font_jbm_16   /* 正文，最小可用字号 */
#define T_LABEL     cos_font_jbm_13   /* 标签、状态栏 */
/* jbm_10 仅用于极密集的调试/诊断界面，不进正式 UI */
```

- 正文不低于 14px（按 PPI 判断）：本项目 PPI ≈ 187.5，16px 正文是合理下限；13px 只做标签，10px 不进产品界面。
- 压缩字体必须开：`LV_USE_FONT_COMPRESSED 1`，否则图标字符渲染崩溃（`port/esp32s3/main/lv_conf.h:124,147-152`）。
- 行距与字距在生成时定，运行时用 `lv_obj_set_style_text_line_space` 微调。
- 不要：全大写标签、给标题单个词加粗变色、每个标题上方的 eyebrow 小字、链接后追加 `→`。

## 样式系统（统一的关键）

先建一套 `lv_style_t`，初始化一次，按角色挂到对象上。项目已有 `cos_theme.c` 的集中式样式（button/view/label/list/switch/roller/slider），**方向正确，继续扩展而不是另起炉灶**；要删的是散落在 57 个 App 文件里的 `lv_obj_set_style_*`。

```c
static lv_style_t st_surface, st_card, st_title, st_body, st_btn_filled;

lv_style_init(&st_btn_filled);
lv_style_set_bg_color(&st_btn_filled, C_PRIMARY);
lv_style_set_bg_opa(&st_btn_filled, LV_OPA_COVER);
lv_style_set_radius(&st_btn_filled, LV_RADIUS_CIRCLE);
lv_style_set_pad_hor(&st_btn_filled, 24);
lv_style_set_pad_ver(&st_btn_filled, 12);
lv_style_set_text_color(&st_btn_filled, C_ON_PRIMARY);
```

状态用 selector：pressed / focused / checked / disabled / error。M3 的 state layer 用 `on-surface` 或 `primary` 的低透明度叠加实现：

```c
lv_obj_set_style_bg_color(btn, C_PRIMARY, LV_PART_MAIN | LV_STATE_PRESSED);
lv_obj_set_style_bg_opa(btn, LV_OPA_80, LV_PART_MAIN | LV_STATE_PRESSED);
lv_obj_set_style_outline_width(btn, 2, LV_PART_MAIN | LV_STATE_FOCUSED);
```

**表冠无 `lv_group` 的适配（必做）**：LVGL 的 `LV_STATE_FOCUSED` 和 outline 不会自动出现。二选一：
- 方案 A（推荐）：创建 `lv_indev_create()` + `LV_INDEV_TYPE_ENCODER` + `lv_group_create()`，把表冠事件转成 group 的 `LV_EVENT_KEY`，让焦点/outline 由 LVGL 管理；
- 方案 B（低风险过渡）：保留现有 dispatcher 滚动，在 `cos_crown_encoder_set_target_obj()` 指向的对象上手动维护一个"当前项"样式（加 `C_OUTLINE` 2px），并保证滚动目标顺序 = 视觉顺序。

无论哪种，编码器/按键用户必须有可见焦点——这是 M3 可访问性的硬要求，不能因为"项目是手表、主要是触摸"就省掉。

完全自定义容器先 `lv_obj_remove_style_all(obj)`。现有 `_theme_apply_cb`（`cos_theme.c:155-201`）会在每类控件上挂样式并给 button/switch 加 200ms 点击防抖定时器（`_DEBOUNCE_PERIOD 200`）——迁移时保留防抖，但注意它和 M3 state layer 的 100ms 反馈不要互相打架。

## 精简动画

只保留能表达"发生了什么"的动画，删掉所有装饰性动画（入场 stagger、循环呼吸、渐变流动、每个控件 fade-in、每次按下缩放）。项目已有 `cos_anim_scale_create` / transform_scale / fade / move 等通用能力（`src/ui/widgets/anim/cos_anim.c`），工具齐全，问题在于**各处随意传时长**。

保留清单：
- 状态反馈：pressed 的 state layer 变化，≤ 100ms 或不做动画。
- 页面/弹层切换：150–200ms，`lv_anim_path_ease_out`。项目 WOS 的 `OPEN_MS 200 / CLOSE_MS 150 / SLIDE_MS 200 / PULL_MS 250`（`cos_wos_transition.c:11-14`）基本符合，把 250 降到 200 即可。
- 开关、滑块、chip 选中：120–150ms。slider 当前 300ms linear（`cos_theme.c:116`）改为 150ms ease_out。
- 加载指示：仅在不遮挡操作时保留。

时长 token：短 100 / 中 200 / 长 300ms，不要出现随机值。需要强调曲线时写自定义 path 回调近似 cubic-bezier，否则用 `lv_anim_path_ease_out`。

```c
#define MOTION_SHORT 100
#define MOTION_MEDIUM 200
#define MOTION_LONG 300

lv_anim_t a;
lv_anim_init(&a);
lv_anim_set_var(&a, obj);
lv_anim_set_values(&a, 0, 100);
lv_anim_set_duration(&a, MOTION_MEDIUM);   /* LVGL 9：不是 lv_anim_set_time */
lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
lv_anim_start(&a);
```

提供编译宏或运行时标志关闭动画（例如 `COS_MOTION_DISABLE`），**低端设备默认关**：本项目 SPI 是软件渲染 + 双缓冲，全屏淡入淡出会直接掉帧。

## LVGL 9 API 备忘（避免写成 v8）

- `lv_scr_act()` → `lv_screen_active()`
- `lv_disp_*` → `lv_display_*`；`lv_disp_draw_buf_init` → `lv_display_set_buffers`
- `lv_indev_drv_t` → `lv_indev_create()` + `lv_indev_set_read_cb()`
- `lv_img_*` → `lv_image_*`；`lv_btn_*` → `lv_button_*`；`lv_btnmatrix` → `lv_buttonmatrix`
- `lv_anim_del` → `lv_anim_delete`；`lv_obj_del` → `lv_obj_delete`
- `lv_anim_set_time` → **`lv_anim_set_duration`**（项目里仍有 6 处漏改，见上文）
- `LV_MEM_CUSTOM` 已移除，改用 `LV_USE_STDLIB_MALLOC`（项目用 `LV_STDLIB_CLIB`，已正确）
- 推荐 `lv_tick_set_cb` 提供 tick；项目当前用 `esp_timer_get_time()` + `lv_tick_inc()`（`main.c:338-339`），可保留但注意 LVGL 9 的 `LV_TICK_CUSTOM` 已不存在
- selector 参数是 `lv_style_selector_t`，如 `LV_PART_MAIN | LV_STATE_PRESSED`

## 自检

每屏改完对照三点：
1. 是否还有未映射到 token 的硬编码颜色/字号/圆角/时长？（搜 `lv_color_hex`、`set_radius`、`lv_anim_set_duration` 的字面量）
2. 同一角色是否只用一个值？（所有主按钮同一套样式，所有标题同一套样式；COS 与 WOS 不再各有一套）
3. 去掉一个装饰后是否更好？

性能底线：避免大面积阴影、模糊、渐变；避免频繁全屏 invalidate；长列表只创建可见项。240×240 圆形 + RGB565 + 双 40 行缓冲下，任何"看起来很轻"的效果都可能在真机上变成 DMA 排队瓶颈——**用模拟器截图确认视觉，用真机确认帧率，两者都要过**。

## 文案

界面文字只做一件事：帮人理解和操作。用用户语言命名，动词开头说明结果（"保存"不是"提交"），同一动作全程同名。空状态是行动邀请，错误说明发生了什么与怎么修，不道歉不含糊。小屏上标题尽量短，按钮不超过 6 个汉字——240px 圆形画布上按实际字体宽度再压，超出安全圆的内容直接裁掉。