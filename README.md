# Canto Mk.6

基于 **Seeed Studio XIAO ESP32-S3**（ESP32-S3R8, 8MB Flash / 8MB PSRAM）与 **1.28" 圆形触摸 LCD（GC9A01, 240×240, RGB565）** 的轻量级微型设备系统。采用 LVGL 9 + JerryScript 脚本引擎：Core 与系统服务用 C 实现，可安装 App 以 JavaScript 编写并打包为 `.eapk` 置于 SD 卡；另有若干功能完整的原生 C App 直接编译进固件。

## 使用演示

[在线模拟器](https://robot-cm.github.io/Canto-Mk.6/)

https://github.com/user-attachments/assets/9976ee8d-ce73-4c48-807b-9488b6f8d0cd

[▶ 若上方视频无法播放，可观看仓库内录屏（WebM，约 5 分钟）](docs/assets/usage_videos/%E5%BD%95%E5%B1%8F%202026-12-31%2017-53-35.webm)

## 硬件支持

- XIAO ESP32-S3（普通版，非 Sense / Plus；**不使用**摄像头、麦克风、板载 SD）：Xtensa LX7 240MHz，8MB Flash + 8MB PSRAM（Octal）
- 1.28" 圆形触摸 LCD：GC9A01，240×240 RGB565，SPI3 @20MHz，双 40 行（1/6 屏）局部刷新缓冲
- 电容触摸：CHSC6X（I2C 0x2E + INT，非 Wiki 常误称的 CST816S）
- RTC：BM8563（I2C 0x51，CR927 纽扣电池供电）
- microSD/TF 卡：SDSPI（与 LCD 共用 SPI3，CS=GPIO3），FAT 最大 32GB，挂载 `/sdcard`；无卡时回退内部 SPIFFS（1MB）
- 电池：ADC 电压监测（GPIO1，1850–2100mV → 0–100%，20 次均值 + eFuse 校准）；**无充电检测引脚**
- Wi-Fi（ESP32-S3 内置）、BLE（NimBLE，默认关闭，menuconfig 可开启）
- USB：USB-Serial-JTAG 作 console；USB MSC（TinyUSB，SD 卡作 U 盘，默认开）；USB UAC Host（Spotify 耳机，默认不编入）
- 系统 LED（GPIO21）；电源管理 DFS 80–160MHz / Light Sleep / Deep Sleep（仅 RTC 定时唤醒）
- 传感器：核心层预留接口，当前无实际硬件
- 板级引脚与驱动见 `port/esp32s3/main/board_xiao_esp32s3_round.h` 与 `port/esp32s3/main/`

## 系统功能 (Core + Services)

- **内核 (kernel)**：`cos_init()` 系统初始化与主循环（`cos_core.c`）；全局事件广播（`event`）；统一内存分配 API 与追踪（`memory`）；回调调度队列，可由线程/ISR 投递（`scheduler`）；性能诊断 `prof` 命令，未采样时零开销（`diag`）；底层 USB/UART Shell（不依赖 SD 卡与脚本引擎，`shell`）
- **框架 (framework)**：Activity 栈与页面路由（`activity`）；App 生命周期（`app`）；System UI chrome（`chrome`）；多语言（`i18n`）；`.eapk/.ewpk` 包管理（`package`）；表盘框架（含 JS 表盘，`watchface`）
- **脚本引擎**：JerryScript（512KB 堆置于 PSRAM）+ SNI 桥接（JS ↔ C 的 LVGL/服务 API）+ SPM（脚本程序生命周期闸门，同类型仅一个存活程序）。源码见 `src/script_engine/`、`third_party/jerryscript/`
- **控制中心 (Control Center)**：Wi-Fi、蓝牙、省电、野兽模式快速开关，Settings / FlashLight 入口；亮度/蓝牙/Wi-Fi/电源模式落盘 SD（无卡回退 `cfg.json`），待机前写入、开机早于 `cos_init()` 恢复
- **锁屏 (Lock)**：`cos_service_lock`，设置密码后亮屏显示锁屏
- **通知 (Notification)**：`src/ui/wos/` 的通知组件，滑入/滑出 200ms
- **网络服务 (network)**：统一网络 API，涵盖 Wi-Fi（扫描/连接/历史记忆/自动重连）、BLE、SOCKS5 客户端代理（配置 `proxy.*`，密码不出现在明文日志）、VPN 与 socket（lwIP / 模拟器桩）
- **时间 (time)**：RTC 校准/查询/设置，RTC → Flash 备份 → 编译时间三级兜底
- **闹钟 / 倒计时 (alarm / countdown)**：常驻服务每秒轮询，到点把 Alarm / Timer App 拉回前台响铃或提示（响铃 UI 由 JS 呈现）
- **电源管理 (pm)**：熄屏 / Light Sleep / Deep Sleep 状态机，定时深睡与关机，深睡 UI 快照恢复，双击唤醒
- **省电 (power_save)**：低亮度 + 降频 + 熄屏 / L2 策略，与野兽模式（`beast_mode`）互斥，两者皆关为智能模式
- **电池 (battery)**：电量、充放电状态采集与循环计数持久化
- **传感器 (sensor)**：FIFO 缓冲 + 事件回调分发（当前无硬件）
- **音频 (audio) / 触觉 (haptic)**：播放与音量、马达振动反馈
- **显示 (display)**：屏幕亮度调节及亮度动画；图像缓存（`cache`，可用 PSRAM 专用内存池）
- **输入法 (ime)**：Core 层紧凑拼音 → 汉字候选引擎，无 LVGL 依赖
- **权限 (permission)**：类 Android 运行时权限模型（定位、传感器、通知、存储、蓝牙、音频等）
- **存储 (storage) / 配置 (config) / 状态 (state)**：统一文件读写 + LVGL FS 适配；系统配置与运行时持久化状态（`state.json`）
- **插件管理 (plugin)**：扫描 SD 卡 `.eapk/.ewpk` 并注册安装（幂等）；入口恒为 `main.js`
- **日志 (log)**：基于监听器的多级日志分发，支持彩色输出与串口监听
- **Launcher**：`cos_launcher_v1` + `cos_arclist` 圆形弧形 App 网格
- **Watchface**：内置表盘（支持 `/sdcard/watchface` 图片包轮播，双击表盘切换）+ JS 表盘（`cos_watchface_builtin` / `cos_watchface_js`）
- **Material 3 主题与动效**：统一设计 token、表冠可见焦点、轻量状态动效；液体玻璃保留轻量边框方案（无阴影/模糊）

## 内置 App

系统内 App 分两类：**原生 C App**（`src/apps/`，编译进固件，见 `src/framework/app/cos_app_list.h`）与 **JS App**（`apps/`，打包为 `.eapk` 由插件管理器加载）。

### 原生 C App（`src/apps/`）

| App | 功能 |
|-----|------|
| **Album** | 相册：懒加载文件管理器 + JPEG/PNG 解码、缩放平移、收藏星标 |
| **TextHub** | 文本中心：`.txt/.md` 阅读器，单文件夹文件管理 + 分块读取 + 阅读历史 |
| **Video** | 视频播放器：相册式 UI + 悬浮进度/倍速条，播放预编码 RGB565 帧（设备端不解码） |
| **Dictionary** | 词典：ECDICT `.dat` 随机访问查词，圆形键盘输入、结果列表、查词历史 |
| **Notepad** | 记事本：FM 优先的 `.txt/.md` 编辑，每 3 秒自动保存 |
| **Calendar** | 日历：两周网格 + 节日查询（`festival.json`），可年月选择 |
| **Wallpaper** | 表盘壁纸包管理：列出 `/sdcard/watchface` 图片包文件夹，右侧「+」选用/取消轮播包（不预览图片） |
| **EqSolver** | 方程求解器：输入方程 → 内置求解器 → 结果页，复用圆形键盘 |
| **ProfMonitor** | 性能监视器：CPU0/CPU1/SRAM/PSRAM 占用百分比 + 曲线，仅前台采样（条件编译） |
| **Spotify** | 音乐播放器：USB 耳机（UAC）探测 + SD 文件树 + 解码播放 + 歌词 + 音量/速度弧（条件编译） |
| **USBMSC** | SD 卡作为 U 盘暴露给 PC（默认开启，条件编译） |
| **Settings / FlashLight** | 系统 App：系统设置（Wi-Fi/蓝牙/代理/时间/显示/语言/省电/锁屏等）与手电筒（48 色板选色，SD 记忆光色） |

另有 `files`（极简文件浏览器）、`gallery`（极简图片查看器）由 Launcher 调起，`power_off`（SLEEP / TIMER 关机页）由表盘上滑调起，`test`（系统功能测试，条件编译）。

### JS App（`apps/` → `.eapk`）

| App | 功能 |
|-----|------|
| **Alarm** | 多闹钟：重复次数（含 INF）、星期多选、白闪响铃、贪睡，由 Core 服务后台触发 |
| **Timer** | 多倒计时：编号任务列表、表冠 HR/MIN/SEC 选择器、启动/暂停/重置/删除，由 Core 服务后台提醒 |
| **Stopwatch** | 正计时：HH:MM:SS.X + 计次 + 后台续跑（`cos.config` 持久化 + 时间戳差） |
| **Calculator** | 计算器：1 个数字页 + 4 个符号页（算术/函数/逻辑/位运算） |
| **GlobalTime** | 世界时钟：6 个城市时区 |
| **Breach** | 赛博朋克 2077 风格的 Breach Protocol 小游戏 |

## GUI 设计规范（Material 3）

GUI 统一到 **Material 3 暗色方案**：单一品牌种子色 `0x2094FA` 经离线算法生成完整 tonal palette，固件只保留静态 token，运行时零取色计算。规范依据见 [docs/m3.md](docs/m3.md)，改造指引见 [docs/lvgl-design.md](docs/lvgl-design.md)。

### 设计 token（[src/ui/theme/cos_theme.h](src/ui/theme/cos_theme.h)）
- **颜色**：26 个 M3 color roles（`C_PRIMARY` / `C_ON_SURFACE` / `C_SURFACE_CONTAINER_*` 等）。在 RGB565 下已确认 `surface` 与 `surface-variant` 不并色。
- **形状**：`SHAPE_XS/SM/MD/LG/XL/FULL`（4/8/12/16/28/pill），产品级应用的魔法数圆角已统一收敛。
- **字体**：`T_DISPLAY/HEADLINE/TITLE/BODY/LABEL`，映射到现有 JBM + Han Sans 字体栈。
- **动效**：`MOTION_STATE/CONTROL/SHORT/MEDIUM/LONG`（100/150/200/300ms），无随机时长。

调色板由 `python3 scripts/gen_m3_palette.py [seed_hex]` 离线生成（默认 `0x2094FA`）；更换种子色后重新生成并替换 token 即可。旧的 `COS_THEME_*` 别名已指向新 token，原 COS / WOS / liquid-glass / theme-manager 四套主题体系已合并到同一套角色。

### 性能约束（240×240 圆形 + RGB565 + 双 40 行缓冲）
- 去除阴影、模糊、大面积渐变：所有 `shadow_width` 为 0，liquid-glass 仅保留 1px 高光边框。
- 精简动画：删除循环呼吸、打字机、Glitch、逐控件 fade-in、按压缩放等装饰性动画；只保留表达状态变化的短动效。
- 保留的轻量反馈：按钮 state layer 100ms、开关/滑块 150ms、表冠焦点轮廓 100ms 淡入、JS 应用按压脉冲（一次性，约 140ms）。
- 表冠焦点：当前滚动目标显示 2px `C_PRIMARY` 轮廓（M3 可访问性要求），不依赖 LVGL encoder indev / group。
- 编译宏 `COS_MOTION_DISABLE=1` 可将所有 C 层过渡变为即时切换（低端设备默认可关）。
- LVGL 9 API：`lv_anim_set_time` 已全量迁移为 `lv_anim_set_duration`。

### 涉及范围
- 主题注入点 `cos_core.c`：`cos_theme_set(C_PRIMARY, C_SECONDARY, default_font)`，不再硬编码 `LV_PALETTE_BLUE/RED`。
- 集中样式 `cos_theme.c`、表冠焦点 `cos_crown.c`。
- 应用颜色/圆角迁移覆盖 texthub、video、album、notepad、dictionary、calendar、gallery、files、settings、flash_light、profmonitor、eqsolver、spotify、power_off 等产品级应用；`src/test/` 测试代码保留原值。Spotify 品牌绿 `0x1ED760` 作为品牌图形例外保留。
- JS 应用 stopwatch / timer / breach 的装饰性动画已精简（`apps/` 为源码，改动后需重打 `.eapk`，见下节）。

## 刷机说明

1. 下载 3 个 bin 文件（bootloader / partition-table / cantomk6os_esp32s3）
2. 使用 `esptool` 或 Chrome ESP32 烧录工具，按 `build/flash_project_args` 中的偏移写入。分区表见 [port/esp32s3/partitions.csv](port/esp32s3/partitions.csv)：nvs 16KB @0x9000、phy_init 4KB @0xf000、factory 6.94MB @0x10000、spiffs 1MB @0x700000；无 OTA，单 factory，固件更新需 USB 重刷
3. SD 卡示例文件见 `examples-sdcard/`（相册、词典 `ecdict.dat`、`.eapk` 等运行数据的目录结构参考；`examples-sdcard/apps/` 含 6 个预置 `.eapk`）
4. 从源码构建（需先 `source ~/esp/esp-idf/export.sh`；首次构建 `idf.py reconfigure` 会通过 Component Manager 拉取唯一托管依赖 `espressif/tinyusb`，离线机需提前缓存 `managed_components/`）：

```
cd port/esp32s3 && idf.py -p /dev/ttyACM0 build flash monitor
```

关闭可选 App：在 `port/esp32s3/main/CMakeLists.txt` 中将 `COS_USB_MSC_APP_ENABLE`（默认 1）、`COS_USB_UAC_APP_ENABLE`（默认 0）、`COS_PROFMONITOR_APP_ENABLE`（默认 0）设为 0 后重新 configure。

5. 重打 JS App 的 `.eapk`（先同步图标，再逐个打包；产物写入 `eapk-target/`）：

```
python3 scripts/icon/sync_app_icons.py
python3 scripts/cos_pkg_builder.py apps/alarm      eapk-target/alarm.eapk      --type app
python3 scripts/cos_pkg_builder.py apps/breach     eapk-target/breach.eapk     --type app
python3 scripts/cos_pkg_builder.py apps/calculator eapk-target/calculator.eapk --type app
python3 scripts/cos_pkg_builder.py apps/globaltime eapk-target/globaltime.eapk --type app
python3 scripts/cos_pkg_builder.py apps/stopwatch  eapk-target/stopwatch.eapk  --type app
python3 scripts/cos_pkg_builder.py apps/timer      eapk-target/timer.eapk      --type app
```

## 模拟器编译说明

在 PC 上用 SDL2 窗口 1:1 复刻真机（240×240 圆屏、表冠、侧键、假电池/时间/传感器），完整运行 Core + JerryScript，无需硬件即可跑 UI / JS 回归。「让真机代码能在 PC 上编译运行」**不需要改动 `src/`、`port/`、`third_party/` 与根 `CMakeLists.txt`**，全部适配位于 `simulator/`。

> 注意：`src/apps/` 下的改动分两类，都与模拟器适配无关：一是 issue #3 报告的**真机固件 bug 修复**（EqSolver float32 精度与求解日志、ProfMonitor 持久化绝对路径）；二是 **Material 3 改造**（应用颜色/圆角统一到 M3 token，详见上文 GUI 设计规范章节）。

模拟器目录结构：

```
simulator/
├── CMakeLists.txt          # 顶层构建（引用主项目 + LVGL，注入 COS_SIMULATOR=1）
├── main.c                  # 入口：SDL 窗口/输入接线 + 全部 --flag 自检分支
├── lv_conf.h / cos_platform_config.h
├── esp_shim/               # ESP-IDF 垫片（heap_caps / sntp / FreeRTOS，供 ProfMonitor 采样）
├── scenarios/              # 数据驱动场景 JSON（新增测试无需改 C 代码）
├── web/                    # Web 外壳：index.html（圆形表盘 UI/屏幕按键/日志）
├── tools/version.py        # jerryscript 版本号桩
├── test_sim.sh             # 一键构建 + headless 自检脚本
└── build/                  # 构建输出（含 fs/ 模拟文件系统，git 忽略）
```

### 1. 前置条件

- **Windows**：conda 环境 `elenixos`（cmake / gcc / g++ / make / SDL2），构建/测试脚本均按 bash 编写，需在 Git Bash / MSYS2 下运行

```
I:\Anaconda3\Scripts\conda.exe create -n elenixos cmake gcc gxx ninja make sdl2 -c conda-forge -y
```

- **Ubuntu / Debian**：

```
sudo apt install build-essential cmake python3 libsdl2-dev fonts-noto-cjk
```

（`fonts-noto-cjk` 提供中文 TinyTTF 字体，缺失时中文显示为方框。）

### 2. 一键构建 + 自检（推荐）

Windows 在 Git Bash / MSYS2 下、Ubuntu 在任意 bash 下运行：

```
bash simulator/test_sim.sh
```

脚本自动识别平台（`uname -s`），执行「配置 → 构建 → 打包全部 `.eapk` → 逐项跑 headless 自检」并打印结论（`[OK]` / `[FAIL]`）。全部自检统一 `SDL_VIDEODRIVER=dummy`，无需桌面。

> 脚本显式以 **DEV 模式**（`-DCMAKE_BUILD_TYPE=`）配置构建。断言级验证依赖串口日志，而 Release 模式下根 `CMakeLists.txt` 会定义 `COS_LOG_DISABLE=1`，使所有 `COS_LOG_*`（含 JS 侧 `cos.console.log` 的 `[OK]` / `[FAIL]`）变成空操作，断言将全部失效。

### 3. 手动构建

Windows（cmd，需先把 conda 工具链加入 PATH）：

```
set CONDA_PREFIX=I:\Anaconda3\envs\elenixos
set PATH=%CONDA_PREFIX%\Library\bin;%CONDA_PREFIX%\Library\x86_64-w64-mingw32\bin;%CONDA_PREFIX%;%PATH%

cmake -S simulator -B simulator\build -G "MinGW Makefiles" ^
    -DCMAKE_C_COMPILER=%CONDA_PREFIX%\Library\bin\x86_64-w64-mingw32-gcc.exe ^
    -DCMAKE_CXX_COMPILER=%CONDA_PREFIX%\Library\bin\x86_64-w64-mingw32-g++.exe ^
    -DCMAKE_AR=%CONDA_PREFIX%\Library\bin\x86_64-w64-mingw32-ar.exe ^
    -DCMAKE_RANLIB=%CONDA_PREFIX%\Library\bin\x86_64-w64-mingw32-ranlib.exe ^
    -DCMAKE_MAKE_PROGRAM=%CONDA_PREFIX%\Library\bin\mingw32-make.exe

cmake --build simulator\build -j 8
```

Ubuntu / Debian：

```
cmake -S simulator -B simulator/build
cmake --build simulator/build -j 8
```

#### 3.1 诊断构建（AddressSanitizer，可选，仅 Linux）

排查「段错误但崩溃点无辜」的堆损坏（崩溃点只是第一次撞上已坏的堆元数据，真正动手脚的地方在别处），用 ASan 构建可在**越界写 / 释放后使用的发生现场**立即报警，并给出精确 C 栈（含分配 / 释放两端的栈）：

```
cmake -S simulator -B simulator/build-asan -DCOS_SIM_SANITIZE=address
cmake --build simulator/build-asan -j 8
ASAN_OPTIONS=detect_leaks=0 ./simulator/build-asan/cantomk6os_sim
```

- `detect_leaks=0` 关闭 LeakSanitizer：正常退出路径上有与排查目标无关的存量泄漏报告；需要查内存泄漏时去掉该变量即可。
- 必须用**独立 build 目录**（诊断构建强制 `-O0 -g` 全量插桩，与普通构建共用目录会互相污染 CMake 缓存）；运行速度约为普通构建的 1/2 ~ 1/3，属正常现象。
- 诊断构建下，模拟器自身的 SIGSEGV backtrace 会自动让位给 ASan 的信号处理器，不会打印重复崩溃栈。
- Windows/MinGW 构建忽略该选项（GCC 对 win64 的 ASan 支持不成熟），排查请在 Linux 上进行。

### 4. 运行

Windows 上 `SDL2.dll` 所在目录**必须**在 `PATH` 上，否则报 `0xC0000135` / 退出码 `-1073741515`：

```
set PATH=%CONDA_PREFIX%\Library\bin;%PATH%
simulator\build\cantomk6os_sim.exe
```

Ubuntu 无需额外设置：

```
./simulator/build/cantomk6os_sim
```

改动 `apps/` 下的 JS 源码**无需重编 C 代码**，重打对应目标即可（POST_BUILD 自动 stage 到模拟 SD 卡）：

```
cmake --build simulator/build --target alarm_eapk -j 8
```

可用目标：`alarm_eapk`、`breach_eapk`、`calculator_eapk`、`globaltime_eapk`、`stopwatch_eapk`、`timer_eapk`。

> 注意：运行实例读取 `simulator/build/fs/.sys/app/apps/com.cantomk6.<id>/`（boot 时从 eapk 解包）。若改了 JS 但运行仍旧，删除对应安装子目录再启动，boot 会重新安装新包。改图标可跑 `python3 scripts/icon/sync_app_icons.py`。

### 5. 交互方式

模拟器窗口出现后**先点一下窗口**让 SDL 拿到焦点，然后：

| 硬件 | 鼠标 / 键盘操作 |
| --- | --- |
| 触摸屏 | 按住左键拖动 = 触摸滑动；单击 = 点按 |
| 表冠旋转 | 滚轮上/下（或滚轮左右） |
| 表冠按下 | 鼠标中键 |
| 侧键 | 鼠标 X1（后退键） |

键盘热键：

| 键 | 作用 |
| --- | --- |
| `C` | 开/关控制中心 |
| `L` | 打开应用列表（Launcher） |
| `H` | 直接回到表盘 |
| `R` | 返回上一级（等同手势返回） |
| `W` | 切换 WOS 演示 App |
| `Esc` | 退出模拟器 |

启动时会打印上述操作提示。模拟器默认**关闭自动熄屏**（把熄屏超时拉到 1e6 秒），避免放着不动就黑屏、单击又唤不醒（真机 SLEEP 态需双击亮屏）。另有 `--hot-reload` 参数：保持交互窗口，后台轮询 `apps/` 目录，1s 节流自动重载应用。

### 6. 模拟 SD 卡 / 系统盘

根文件系统重定向到 `simulator/build/fs/`（构建时自动铺设），结构对应真机分区：

```
simulator/build/fs/
├── sdcard/                 # 真机 SD 卡
│   ├── apps/               #   .eapk 插件（构建时自动布防内置 App）
│   ├── watchface/          #   表盘图片包（每文件夹一个包：manifest.json + 1:1 图片）
│   ├── album/ 、history/ …  #   相册 / 历史 / 词典等运行数据
└── .sys/                   # 系统分区
    ├── app/apps/<id>/      #   已安装 App（manifest.json / main.js / icon.bin）
    ├── app/app_data/<id>/  #   App 私有配置 config.json（模拟器启动时按需补种）
    ├── res/img、res/font   #   图标 / 字体资源
    └── wf/faces            #   表盘
```

把真机 SD 卡内容拷进 `fs/sdcard/` 即可加载相册、词典（`ecdict.dat`）、`.eapk` 等数据；表盘图片包可用 `scripts/watchface_pack.py` 生成到 `sdcard/watchface/<pack>/`；示例数据目录结构参考 `examples-sdcard/`。

### 7. headless 自检（无需桌面）

单个探针可直接跑（`SDL_VIDEODRIVER=dummy` 表示不弹窗口）：

```
cd simulator/build
SDL_VIDEODRIVER=dummy ./cantomk6os_sim.exe --<flag>   # Windows
SDL_VIDEODRIVER=dummy ./cantomk6os_sim --<flag>        # Ubuntu
```

也可用数据驱动场景（新增测试无需改 C 代码）：`./cantomk6os_sim --scenario ../scenarios/<name>.json`（传目录则批量运行）。

| 开关 | 覆盖内容 |
| --- | --- |
| `--shell-test` | Shell / App / WiFi / BT / Proxy / Plugin / IME |
| `--keyboard-test` | 键盘控件 EN / ZH 输入法 |
| `--ui-framework-test` | 自适应布局系统 54 项断言（4 屏） |
| `--ui-framework-demo` | 渲染层 demo：ArcList / Grid / Liquid Glass / 动画 |
| `--launcher-test` | 真实 Plugin-Manager 应用列表 × 4 屏 |
| `--ui-js-test` | `cos.ui.*` JerryScript 桥接 × 4 屏 |
| `--notes-probe` | `cos.fs.write/read`（字符串+Uint8Array）/ `cos.ime.open` |
| `--alarm-test` | 闹钟：空态 / 列表 / 向导 / 持久化 / 响铃层 / OFF |
| `--breach-launch` | Breach Protocol：Boot + 结构 / Boot→Hack 转场 |
| `--breach-result` | Breach：真实点击启动倒计时 → 超时 → Result overlay |
| `--watchface-gesture-test` | 表盘全屏 CLICKABLE 手势 catcher |
| `--home-gesture-sim-test` | 主页左/右/上滑动路由（PRESS/RELEASE） |
| `--home-gesture-indev-test` | 主页滑动真实事件路径（`lv_indev_read` 注入） |
| `--cards-page-test` | 小卡片页容器 / 种子卡 / chrome 注册 |
| `--cards-api-test` | 小卡片 App 注册接口（register/unregister/dedup） |
| `--stress-test` | 40 轮生命周期压力测试（卡死闪退加固） |
| `--screen-snap` | 截图诊断（watchface / app 页 / 控制中心） |
| `--pixel-probe` | 读取 SDL 纹理逐行亮度诊断 |
| `--render-check` | 导出实际呈现像素（含 overlay）为 PPM |
| `--profmonitor-probe` | 原生 ProfMonitor：启动 / UI / CPU 读数 / SRAM / 持久化 |
| `--eqsolver-test` | EqSolver：单/多变量求解与结果格式化 |
| `--audit-probe` | 对象账本复现探针（仅 `COS_OBJ_AUDIT=1` 时编译） |

`test_sim.sh` 依次运行上述探针及 `demo_journal`、`hot_reload` 场景；`audit_probe` 为条件步。

### 8. Web 模拟器（WASM）

同一套模拟器代码（`simulator/main.c` + Core + LVGL + JerryScript）经 Emscripten 编译成**单个自包含 `index.html`**（`-sSINGLE_FILE=1` 把 `.wasm` 与预载 `.data` 全部 base64 内联），双击即可运行，无需 HTTP 服务器或 Python。SDL2 由 Emscripten 内置端口映射到 Canvas，主循环改为 `emscripten_set_main_loop()`，文件系统经 `--preload-file` 挂到 MEMFS 根 `/`。

前置：Emscripten SDK（`emcc` 在 `PATH` 中）、CMake、Ninja、Python 3。

```
source /path/to/emsdk/emsdk_env.sh
emcmake cmake -S simulator -B build/sim-web -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/sim-web -j"$(nproc)"

# 直接用浏览器打开 build/sim-web/dist/index.html（无需服务器）
```

产物是单文件 `build/sim-web/dist/index.html`。页面右侧提供与桌面版等价的屏幕按钮（表冠 ±、表冠按下、侧键、C/L/H/R/W 热键），画布支持鼠标/触摸（拖动=滑动、点击=点按），滚轮=表冠，中键=表冠按下。热重载（`--hot-reload`）、场景目录子进程模式与网络服务未做 Web 适配。详见 [BUILD.md](BUILD.md) 第 8 节。

### 9. 常见问题

- **`0xC0000135` / 退出码 `-1073741515`**：Windows 找不到 `SDL2.dll`，把 `%CONDA_PREFIX%\Library\bin` 加进 `PATH`。
- **窗口全黑 / 放着不动就黑屏**：模拟器已禁用自动熄屏；若仍异常，确认 `simulator/lv_conf.h` 里 `LV_SDL_ACCELERATED` 为 `0`（软件渲染）。
- **无桌面环境（CI / SSH）**：加 `SDL_VIDEODRIVER=dummy`，或直接跑 `bash simulator/test_sim.sh`（全部自检均为 headless）。
- **断言级验证全 `[FAIL]`**：多半是用 Release 配置过同一 build 目录（日志被 `COS_LOG_DISABLE` 关掉）；删掉 `simulator/build` 重新配置，或用 `bash simulator/test_sim.sh`（脚本会强制 DEV 模式）。
- **改 JS 不生效**：删除 `simulator/build/fs/.sys/app/apps/com.cantomk6.<id>/` 安装子目录后重启，boot 会重新安装新包。
- **cmd.exe 被拦截**：一律走 Git Bash + 原生 cmake（勿用 `.bat`）。

更深入的细节（运行时行为、已知限制）见 [simulator/README.md](simulator/README.md) 与 [BUILD.md](BUILD.md)。

## 更新日志

### 20261220

**表盘图片轮播 + Wallpaper App**

- 内置表盘支持 SD 卡图片轮播：读取 `/sdcard/watchface/<pack>/manifest.json`（`images` 数组；缺省时回退扫描文件夹内图片），背景图按 1:1 cover 铺满 240×240 圆屏；双击表盘切换到下一张；SD 卡不可用/未选择/读取失败时安全隐藏背景，不崩溃。
- 表盘文字保留 `DD:HH:MM` 与「星期 · 节日」两行，均改为纯白 `0xFFFFFF` 增强对比度；新增配置键 `watchface_pack` 记录选中的图片包。
- 新增离线图片包脚本 `scripts/watchface_pack.py`：图片居中裁剪为 1:1、缩放到 240×240、压缩为调色板 PNG（默认 256 色 + optimize）并生成 `manifest.json`，降低存储与解码内存占用。
- 新增原生 C App **Wallpaper**（`com.cantomk6.wallpaper`）：仿 Notepad 风格列出 `/sdcard/watchface` 下所有图片包文件夹，右侧「+」按钮选用/取消选用轮播包（写入 `watchface_pack`），不预览图片内容；空态/SD 不可用安全降级。
- 图标由 `resources/images/icon/wallpaper.png` 转换为 `resources/images/icon/cos_icon_wallpaper.c`（36×36 ARGB8888）并编入固件。
- 验证：模拟器构建通过，`ui_framework` 54/0、`launcher` 40/0、`watchface_gesture` 3/0、`home_gesture_sim` 3/0；带真实图片包冒烟测试确认加载 `/sdcard/watchface/pack1/img_001.png` 正常。

### 20261219

**GUI 改造（Material 3）**

- 统一到 M3 暗色方案：单一品牌种子色 `0x2094FA` → 离线生成 tonal palette → 静态 token，运行时零取色计算；新增离线生成器 `scripts/gen_m3_palette.py` 与设计文档 `docs/m3.md`。
- 建立唯一 token 表（`cos_theme.h`）：M3 color roles / shape scale / type scale / motion tokens；原 COS / WOS / liquid-glass / theme-manager 四套主题体系合并到同一套角色，主题注入点 `cos_core.c` 不再硬编码 `LV_PALETTE_BLUE/RED`。
- 表冠可见焦点：当前滚动目标显示 2px `C_PRIMARY` 轮廓并 100ms 淡入，满足 M3 可访问性要求。
- 圆角收敛 + 颜色迁移：产品级应用的魔法数圆角统一到 `SHAPE_*`，硬编码颜色统一到 M3 token；`src/test/` 保留原值，Spotify 品牌绿作为图形例外保留。
- 性能清理：`shadow_width` 全为 0、去模糊/渐变；删除循环呼吸、打字机、Glitch、逐控件 fade-in、按压缩放等装饰性动画；新增轻量状态反馈（按钮 state layer 100ms、开关/滑块 150ms、JS 按压脉冲一次性约 140ms）；`COS_MOTION_DISABLE=1` 可一键关闭 C 层过渡。
- LVGL 9 API：`lv_anim_set_time` 全量迁移为 `lv_anim_set_duration`。
- 验证：模拟器构建通过，`ui_framework` 54/0、`ui_framework_demo` 24/0、`launcher` 40/0、`ui_js` 24/0 无失败项。

### 20261001

**修复**

- **JS App 全部无法打开（严重）** — `spm_start_program()` 在"同类型脚本程序已存活"时仍会再创建一个程序：旧程序不会被 `spm_app_stop()` 命中（它按 `SCRIPT_TYPE_APPLICATION` 只取第一个），也不再被任何路径销毁，于是永久滞留在 `s_program_list` 中。其 realm 与 SNI context（[sni_context.c](src/script_engine/sni/sni_context.c)）随之泄漏 —— 而 SNI context 对脚本创建的每一个 JS/LVGL 对象都持有强引用（`jerry_value_copy`），因此**每次启动泄漏约 16.5 KB JerryScript 堆**。堆被吃满后 `jerry_parse` 对所有脚本一律失败，表现为：

  ```
  [ScriptEngine] Script Parse Error: null
  [ScriptEngine] ENGINE_RUN: returning result=-701
  [SPM] spm_start_program: execution failed ret=-701
  [AppList] Application encounter a fatal error
  ```

  且**不可恢复** —— 此后所有 JS App 都打不开。修复方式是在 [spm.c](src/script_engine/spm/spm.c) 的 `spm_start_program()` 中按类型强制"同类型仅一个存活程序"，复用既有的 `spm_terminate_programs_by_type()`。该不变式本来就是 `spm_app_stop()` / `spm_app_suspend()` / `spm_app_resume()` 三者的前提（它们都用 `spm_get_program_by_type()` 去找"那个"程序）。

  > 归属说明：`db2f5f6`（计时器/闹钟圆角修复 + ProfMonitor）只改动 App 的 JS 与资源，未触碰 `spm.c`、`sni/*`、`script_engine` 核心，因此该泄漏本身是既有缺陷，`db2f5f6` 只是让它更快触发。已在修复版上实测排除 `roundClip` 相关嫌疑。

  **验证**：`--stress-test` 40 轮 80 次启动，修复前 56 次终止（24 个孤儿程序，堆满后必失败）、修复后 79 次终止（仅剩进程退出时仍存活的 1 个），`Script Parse Error` / `ret=-701` 均为 0；16 个 headless 探针全部通过。

**新增**

- **桌面模拟器（Windows / Linux 双平台）** — 新增 `simulator/`，SDL2 渲染 + 19 个 headless 自检开关，可在 PC 上跑完整 UI / JS 回归，无需真机。
  - Windows：将 `SDL2.dll` 所在目录（如 `...\Library\bin`）加入 `PATH` 后运行 `simulator\build\cantomk6os_sim.exe`
  - Ubuntu：`bash simulator/test_sim.sh`
  - 模拟器目录需自备 SD 卡镜像根 `simulator/build/fs/`，构建时自动铺设

## 硬件兼容性提醒

- 仅测试过普通 **XIAO ESP32-S3**（非 Sense 非 Plus 版），不使用摄像头/麦克风/板载 SD
- 触摸芯片为 **CHSC6X**（非 Wiki 常误称的 CST816S）；RTC 为 BM8563；电池仅 ADC 电压监测，无充电检测引脚
- 测试硬件链接：
    https://shop.seeedstudio.com.cn/Seeed-Studio-XIAO-ESP32S3-Pre-Soldered-p-6334.html
    https://shop.seeedstudio.com.cn/1-28-Round-Touch-Display-for-Seeed-Studio-XIAO-ESP32.html
