# ==============================================================================
# simulator/CMakeLists.txt — CantoMk6 桌面模拟器(顶层工程,Windows / Linux)
#
# 用法(Windows,conda elenixos 环境,含 SDL2 + MinGW 工具链):
#   conda activate elenixos
#   cmake -S simulator -B build/sim -G "MinGW Makefiles"
#   cmake --build build/sim -j
#
# 用法(Ubuntu/Debian,系统 SDL2):
#   sudo apt install build-essential cmake libsdl2-dev
#   cmake -S simulator -B build/sim
#   cmake --build build/sim -j
#
# 设计约束(不修改工程其他任何代码,全部适配在本文件 + simulator/ 内完成):
#   1. 先 add_subdirectory(third_party/lvgl) 建出 lvgl 目标
#      (根 CMakeLists.txt 只有 target_link_libraries(... lvgl),没有自己的
#       add_subdirectory —— 必须由模拟器先建,根目录随后复用同一目标)
#   2. 根目录作为子目录加入:add_subdirectory(<root> cantomk6os_build)
#      产出 cantomk6os_lib;COS_PLATFORM=Native 分支注入
#      COS_SYS_ROOT_DIR="${CMAKE_BINARY_DIR}/fs/"(即模拟器 build 目录)
#   3. simulator/ 置于 cantomk6os_lib include 路径首位 → cos_config.h 通过
#      __has_include 解析到 simulator/cos_platform_config.h(而非
#      port/esp32s3/main/ 的版本)
#   4. COS_SIMULATOR 必须以编译宏注入,不能写进 cos_platform_config.h
#      (cos_core.c 在 include cos_config.h 之前就检查该宏;
#       置 1 时 src/port/cos_sim_hw_mock.c 注册假硬件 time/battery/power/sensor)
#   5. JerryScript 选项必须在本文件以 cache 变量预设(add_subdirectory(root)
#      之前):真机由 ESP port 手动编译 jerry 源码绕过 CMake 选项,模拟器走
#      CMake 子目录则由这些 cache 变量生效。JERRY_* 经 jerry-core 的
#      target_compile_definitions(... PUBLIC) 传播给 cantomk6os_lib 与本 exe
#   6. simulator/tools/version.py 桩必须保留:jerryscript/CMakeLists.txt 以
#      ${CMAKE_SOURCE_DIR}/tools/version.py 决定版本号,模拟器为顶层工程时
#      CMAKE_SOURCE_DIR 指向 simulator/
# ==============================================================================
cmake_minimum_required(VERSION 3.12)
project(cantomk6os_sim C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ── 路径 ───────────────────────────────────────────────────────
set(SIM_DIR      ${CMAKE_CURRENT_SOURCE_DIR})
set(PROJECT_ROOT ${SIM_DIR}/..)
get_filename_component(PROJECT_ROOT "${PROJECT_ROOT}" ABSOLUTE)
set(CONDA_PREFIX $ENV{CONDA_PREFIX})

# ── SDL2(Windows: conda elenixos;Linux: 系统 libsdl2-dev) ─────
# Web (Emscripten): SDL2 由 Emscripten 内置端口提供(-sUSE_SDL=2),
# 头文件来自 emsdk sysroot,无需 find_package/pkg-config。
if(EMSCRIPTEN)
    set(SDL2_LIBRARIES    "")
    set(SDL2_INCLUDE_DIRS "")
    # -sUSE_SDL=2 原本只放在 target_link_options(仅链接期生效)。但 CI 是全新
    # emsdk cache,SDL2 port 头(cache/sysroot/include/SDL2/SDL.h)需要 emcc 带
    # -sUSE_SDL=2 才会安装;编译 lvgl 的 lv_sdl_*.c 时不带此标志,就会报
    # 'SDL2/SDL.h' file not found(本地能过仅因 cache 已被旧构建填充)。
    # 加到目录级编译选项:确保所有 .c(含 lvgl SDL 驱动)编译时都触发 SDL2 port
    # 安装并将其头目录加入搜索路径,CI 无需安装宿主 libsdl2-dev。
    add_compile_options(-sUSE_SDL=2)
elseif(WIN32)
    # conda 的 SDL2Config.cmake 在 $CONDA_PREFIX/Library/cmake,
    # 同时提供 SDL2::SDL2 目标与 SDL2_* 兼容变量。
    if(CONDA_PREFIX)
        list(APPEND CMAKE_PREFIX_PATH "${CONDA_PREFIX}/Library")
    endif()
    find_package(SDL2 QUIET)
    if(NOT SDL2_FOUND)
        message(FATAL_ERROR
            "SDL2 not found. Run `conda activate elenixos` (该环境内含 SDL2)。")
    endif()
else()
    # Linux/macOS:优先 pkg-config,拿到统一的 IMPORTED 目标(自带 include/link
    # 旗标)。发行版自带的老式 sdl2-config.cmake 会把链接旗标塞成单个字符串
    # ("-L... -lSDL2"),直接丢给 target_link_libraries 会当成一个参数而链接失败。
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SDL2PC QUIET IMPORTED_TARGET sdl2)
    endif()
    if(SDL2PC_FOUND)
        set(SDL2_LIBRARIES    PkgConfig::SDL2PC)
        set(SDL2_INCLUDE_DIRS "${SDL2PC_INCLUDE_DIRS}")
    else()
        find_package(SDL2 QUIET)
        if(NOT SDL2_FOUND)
            message(FATAL_ERROR
                "SDL2 not found. Ubuntu: sudo apt install libsdl2-dev")
        endif()
    endif()
endif()

message(STATUS "SDL2 libs: ${SDL2_LIBRARIES}")
message(STATUS "SDL2 includes: ${SDL2_INCLUDE_DIRS}")

# ── JerryScript 选项(必须在 add_subdirectory(root) 之前) ───────
# 与真机值(port/esp32s3/main/CMakeLists.txt)1:1 对齐:
#   JERRY_VM_HALT=1 JERRY_LINE_INFO=1 JERRY_ERROR_MESSAGES=1
#   JERRY_GLOBAL_HEAP_SIZE=512 JERRY_SYSTEM_ALLOCATOR=0
#   JERRY_EXTERNAL_CONTEXT=1 JERRY_CPOINTER_32_BIT=1
# (VM_HALT/LINE_INFO/ERROR_MESSAGES/CMDLINE* 已由根 CMakeLists 自设,
#  这里补齐根目录没设的;GLOBAL_HEAP_SIZE 按字符串传,jerry 内部转数值)
set(JERRY_EXTERNAL_CONTEXT  ON  CACHE BOOL   "jerry external context"          FORCE)
set(JERRY_SYSTEM_ALLOCATOR  OFF CACHE BOOL   "jerry system allocator"          FORCE)
set(JERRY_CPOINTER_32_BIT   ON  CACHE BOOL   "jerry 32-bit compressed pointers" FORCE)
set(JERRY_GLOBAL_HEAP_SIZE  "512" CACHE STRING "jerry global heap size (KB)"    FORCE)
# 压制 jerry 自己的 -Werror 墙(jerry 用 EXTERNAL_COMPILE_FLAGS 钩子追加,
# 必须逐项 -Wno-error=<w>;jerry 的 -W 旗标清单见 jerryscript/CMakeLists.txt)
# 注意：-Wno-error=logical-op 是 GCC 专有警告，clang(emcc) 会报
# unknown-warning-option（叠加 jerry 的 -Werror 后直接编译失败），Web 构建去掉它。
set(_JERRY_WNO_ERROR
    "-Wno-error=all -Wno-error=extra -Wno-error=format-nonliteral -Wno-error=init-self -Wno-error=sign-conversion -Wno-error=format-security -Wno-error=missing-declarations -Wno-error=shadow -Wno-error=strict-prototypes -Wno-error=undef -Wno-error=old-style-definition")
if(NOT EMSCRIPTEN)
    string(APPEND _JERRY_WNO_ERROR " -Wno-error=logical-op")
endif()
set(EXTERNAL_COMPILE_FLAGS "${_JERRY_WNO_ERROR}"
    CACHE STRING "external compile flags for jerryscript" FORCE)

# ── 诊断构建(issue #4:Ubuntu 四个 JS App 段错误,堆元数据被静默破坏) ──
# COS_SIM_SANITIZE=address → AddressSanitizer + UndefinedBehaviorSanitizer,
#   全工程(含 lvgl / jerryscript / cantomk6os_lib / 模拟器 exe)插桩。
#   ASan 在越界写/释放后使用的【发生现场】立即报错并打印精确 C 栈,
#   是定位"第一现场"的正解——崩溃点(sni_tb_utf8_sanitize_dup 的 strlen/
#   malloc)只是堆损坏的第一次显性命中,而非破坏者。
# 用法(Ubuntu):
#   cmake -S simulator -B build/sim-asan -DCOS_SIM_SANITIZE=address
#   cmake --build build/sim-asan -j
#   ASAN_OPTIONS=detect_leaks=0 ./build/sim-asan/cantomk6os_sim
#   (detect_leaks=0 关掉 LeakSanitizer:正常退出路径上存在与崩溃无关的
#    存量泄漏报告,会淹没目标输出;需要查泄漏时去掉该变量即可。)
# 注意:
#   - 每个诊断构建必须用独立的 build 目录(本选项把 -O0 -g 写进全局
#     CMAKE_C_FLAGS,与普通构建共用目录会互相污染缓存);
#   - 二进制较慢(约 2~3 倍)属正常,定位完成后仍用普通构建;
#   - Windows/MinGW 未启用(GCC 对 win64 的 ASan 支持不成熟),该选项在
#     WIN32 下直接忽略并给出提示。
set(COS_SIM_SANITIZE "" CACHE STRING
    "simulator diagnostic build: address = ASan+UBSan (empty = off)")
if(COS_SIM_SANITIZE AND NOT WIN32)
    if(NOT COS_SIM_SANITIZE STREQUAL "address")
        message(FATAL_ERROR
            "COS_SIM_SANITIZE only supports 'address' (got '${COS_SIM_SANITIZE}')")
    endif()
    # 直接写全局 CMAKE_C_FLAGS(而非 add_compile_options):jerryscript 的
    # CMake 会以 jerry_add_flags() 继续追加自己的旗标,lvgl/根目录子工程
    # 同样继承该变量 → 一次性覆盖全部子工程。-O0 消除优化造成的变量
    # 重排,-fno-omit-frame-pointer 保证栈回溯完整。
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer -O0 -g")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fsanitize=address")
    message(STATUS "COS_SIM_SANITIZE=address: ASan+UBSan diagnostic build "
                   "(use a dedicated build dir; expect ~2-3x slower runtime)")
elseif(COS_SIM_SANITIZE AND WIN32)
    message(WARNING
        "COS_SIM_SANITIZE='${COS_SIM_SANITIZE}' ignored: ASan is not "
        "enabled on Windows/MinGW builds (use Linux for diagnostics).")
endif()

# ── 对象账本（docs/simulator-overhaul.md 支柱 1） ──────────────
# COS_OBJ_AUDIT=1 → 编入 simulator/obj_audit/（地址→世代号账本），
# src/ 框架级挂点（logo 容器/activity view/root screen/overlay 层）生效。
# 悬空指针访问即时报警（USE-AFTER-FREE / UNKNOWN-POINTER），退出时报告
# 泄漏对象；cos_obj_audit_errors() 是场景引擎（支柱 2）的隐式断言。
# 默认关（零开销）；诊断构建用 -DCOS_OBJ_AUDIT=1 开启。
set(COS_OBJ_AUDIT "" CACHE STRING
    "simulator LVGL object audit ledger (1 = on, empty = off)")
if(COS_OBJ_AUDIT)
    message(STATUS "COS_OBJ_AUDIT=1: object audit ledger enabled")
endif()

# ── LVGL(先建 lvgl 目标,根目录随后复用) ───────────────────────
# LV_BUILD_CONF_DIR 指向 simulator/ → LVGL 编译时用 simulator/lv_conf.h;
# os_desktop.cmake 对 lvgl 目标 PUBLIC 注入 LV_CONF_INCLUDE_SIMPLE +
# LV_KCONFIG_IGNORE,故无需重复定义。
set(LV_BUILD_CONF_DIR "${SIM_DIR}" CACHE PATH "lv_conf.h directory" FORCE)
set(CONFIG_LV_BUILD_DEMOS    OFF CACHE BOOL "" FORCE)
set(CONFIG_LV_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${PROJECT_ROOT}/third_party/lvgl lvgl_build)

# LVGL 的 os_desktop.cmake 用 GLOB_RECURSE 把 src/**.S(ARM NEON / Helium
# 手写汇编)一并收进 lvgl 目标。x86 MinGW 的汇编器无法处理这两个文件
# (它们无条件 #include C 头文件 → "no such instruction: typedef ...")。
# third_party/lvgl 不修改,改在本文件把这两个源标记为 header-only,
# 使其不参与汇编(其符号本就被 __ARM_FEATURE_MVE 守卫,无引用)。
file(GLOB_RECURSE LVGL_ARM_ASM_SOURCES
    "${PROJECT_ROOT}/third_party/lvgl/src/*.S")
if(LVGL_ARM_ASM_SOURCES)
    set_source_files_properties(${LVGL_ARM_ASM_SOURCES}
        TARGET_DIRECTORY lvgl
        PROPERTIES HEADER_FILE_ONLY TRUE)
endif()

# ── CantoMk6 Core Library(根目录作为子目录加入) ───────────────
set(COS_PLATFORM "Native" CACHE STRING "Platform" FORCE)
if(EMSCRIPTEN)
    # 根 CMakeLists.txt 在 COS_IS_WASM 下把 COS_SYS_ROOT_DIR 设为 "/",
    # 与 --preload-file <fs>@/ 挂载到 MEMFS 根的结构一致。
    set(COS_IS_WASM 1 CACHE STRING "WASM build" FORCE)
endif()
add_subdirectory(${PROJECT_ROOT} cantomk6os_build)

# simulator/ 置于 include 路径【首位】(BEFORE + SYSTEM 去警告)。必须 BEFORE:
# 真机遗留的 third_party/lvgl/lv_conf.h(ESP32-S3 + FreeRTOS)也在引用路径上,
# 若不前置,LVGL 的 #include "lv_conf.h" 会先命中它 → LV_USE_OS=FreeRTOS
# → lv_os.h 拉入 lv_freertos.h → 找不到 FreeRTOS.h 而编译失败。
# 前置后全工程解析到 simulator/lv_conf.h(单线程 LV_OS_NONE)。
# 同时 simulator/cos_platform_config.h 优先于 port/esp32s3/main/ 版本;
# esp_shim/ 提供无守卫的 esp_heap_caps.h(src/ 内仅 cos_core.c /
# cos_service_config.c / jerry_port.c 三处 include)与 freertos/FreeRTOS.h
# (src/ 内仅 cos_profmonitor.c 无守卫 include,见下条宏)
target_include_directories(cantomk6os_lib SYSTEM BEFORE PUBLIC
    "${SIM_DIR}"
    "${SIM_DIR}/esp_shim"
    "${SIM_DIR}/obj_audit"
)

# COS_SIMULATOR 必须对 cantomk6os_lib 可见(PUBLIC → exe 一并继承):
#   cos_core.c            #if COS_SIMULATOR → 编入 cos_sim_hw_mock 假硬件
#   cos_port_critical_bare_metal.c → no-op 临界区(否则 x86 发 cli 特权指令崩溃)
#   cos_service_time.c    → 跳过 esp_sntp.h(真机头)
#   cos_net_wifi.c        → 走 socket 模拟后端(配 ws2_32)
# CONFIG_PROFMONITOR_APP_ENABLE: 与真机(port/esp32s3/main/CMakeLists.txt)对齐,
#   打开原生 ProfMonitor app(issue #3:模拟器缺 ProfMonitor)。其 FreeRTOS 依赖
#   由 esp_shim/freertos/ 合成任务模型提供(CPU 负载取自宿主进程自身 CPU 时间),
#   heap_caps 由既有 esp_heap_caps shim 提供。
target_compile_definitions(cantomk6os_lib PUBLIC
    COS_SIMULATOR=1
    CONFIG_PROFMONITOR_APP_ENABLE=1
    # video app(cos_video.c)默认 FPS_PROFILE=1,其 esp_timer_get_time()/
    # g_clip_expand_us 均在 cos_video_player.c 的 COS_PLATFORM_ESP32 分支内,
    # 模拟器无法链接 → 模拟器侧显式关掉(诊断开关本就不该在宿主上跑)。
    COS_VIDEO_FPS_PROFILE=0
)

# 对象账本宏：开启时对 cantomk6os_lib 可见（src/ 侧挂点按它编译），
# exe 一并继承（PUBLIC）。注意 cos_obj_audit.c 本身由 exe 目标编译，
# 其 include 路径/宏在下方 exe 的 target_* 里同样注入。
if(COS_OBJ_AUDIT)
    target_compile_definitions(cantomk6os_lib PUBLIC COS_OBJ_AUDIT=1)
endif()

# 与真机编译器行为对齐:ESP-IDF 的 GCC 13 把「隐式函数声明」仅当警告,
# 而 MinGW 的 GCC 16(>=14 起)默认将其视为硬错误。src/kernel/core/cos_core.c
# 依赖隐式声明调用 cos_service_time_init / cos_service_beast_mode_init
# (未显式包含其头文件,真机全程只报 warning)。src/ 不可改,故在模拟器侧
# 把这些 GCC14+ 新增的默认错误降级回警告。
target_compile_options(cantomk6os_lib PRIVATE
    -Wno-error=implicit-function-declaration
    -Wno-error=incompatible-pointer-types
    -Wno-error=int-conversion
    -Wno-error=implicit-int)

if(EMSCRIPTEN)
    # src/services/time/cos_service_time.c 在 COS_SIMULATOR 分支没有显式包含
    # <time.h>/<sys/time.h>（glibc 下由 lvgl.h 间接带入，musl/emcc 下不会），
    # src/ 不可改，故在 Web 构建统一强制包含。
    target_compile_options(cantomk6os_lib PRIVATE
        -include "${SIM_DIR}/web/em_force_include.h")
endif()

# ── 模拟器可执行 ───────────────────────────────────────────────
# main.c:SDL 窗口/输入接线(触摸/表冠/侧键/键盘)+ --xxx 冒烟测试分支
# 字体/图标 .c:与真机同款 C 字体 + 系统图标,编进 exe(真机编进 flash;
# RemixIcon.c 已由根 CMakeLists 收进 cantomk6os_lib,此处不重复)
file(GLOB SIM_ICON_SRC ${PROJECT_ROOT}/resources/images/icon/cos_icon_*.c)
file(GLOB SIM_FONT_SRC
    ${PROJECT_ROOT}/resources/font/cos_font_jbm_*.c
    ${PROJECT_ROOT}/resources/font/cos_font_han_sans_*.c
    ${PROJECT_ROOT}/resources/font/cos_font_icon.c
)

add_executable(cantomk6os_sim
    ${SIM_DIR}/main.c
    ${SIM_DIR}/obj_audit/cos_obj_audit.c
    ${SIM_DIR}/scenario/cos_scenario.c
    ${SIM_DIR}/hotreload/cos_hot_reload.c
    ${SIM_DIR}/esp_shim/esp_heap_caps.c
    ${SIM_DIR}/esp_shim/esp_sntp_shim.c
    ${SIM_DIR}/esp_shim/freertos_shim.c
    ${SIM_ICON_SRC}
    ${SIM_FONT_SRC}
)

target_include_directories(cantomk6os_sim PRIVATE
    "${SIM_DIR}"
    "${SIM_DIR}/obj_audit"
    "${SIM_DIR}/scenario"
    "${SIM_DIR}/esp_shim"
    "${PROJECT_ROOT}/src"
    "${PROJECT_ROOT}/resources"
    "${PROJECT_ROOT}/third_party/lvgl"
    "${PROJECT_ROOT}/third_party/cJSON"
    ${SDL2_INCLUDE_DIRS}
)

target_compile_definitions(cantomk6os_sim PRIVATE
    COS_SIMULATOR=1
    LV_CONF_INCLUDE_SIMPLE=1
    LV_KCONFIG_IGNORE=1
    COS_PLATFORM="Native"
    # Linux/glibc:CMAKE_C_STANDARD 11 走严格 -std=c11,默认不暴露 POSIX/GNU 扩展,
    # 导致 clock_gettime(CLOCK_MONOTONIC)、ucontext 的 REG_RIP 等不可见。
    # 显式开启 _GNU_SOURCE(隐含 _POSIX_C_SOURCE/_DEFAULT_SOURCE);MinGW/macOS 忽略。
    _GNU_SOURCE=1
)

# 对象账本（exe 侧：cos_obj_audit.c 编在 exe 目标里，同样要吃到宏）
if(COS_OBJ_AUDIT)
    target_compile_definitions(cantomk6os_sim PRIVATE COS_OBJ_AUDIT=1)
endif()

# 同 cantomk6os_lib:GCC14+ 默认错误降级(见上方说明)
target_compile_options(cantomk6os_sim PRIVATE
    -Wno-error=implicit-function-declaration
    -Wno-error=incompatible-pointer-types
    -Wno-error=int-conversion
    -Wno-error=implicit-int)

target_link_libraries(cantomk6os_sim PRIVATE
    cantomk6os_lib
    lvgl
    ${SDL2_LIBRARIES}
)

# Linux: 把符号表留在可执行文件里，崩溃时 backtrace_symbols 才能打印符号名；
# -O0/-g 让 addr2line 能把 CRASH backtrace 的地址映射回源码行（issue #3 排障）。
if(UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    target_link_options(cantomk6os_sim PRIVATE -rdynamic)
endif()

# Winsock2 for the real network socket backend (src/services/network/cos_net_sock_sim.c)
if(WIN32)
    target_link_libraries(cantomk6os_sim PRIVATE ws2_32)

    # ── Windows 运行时 DLL 布防(免手动配 PATH) ──────────────────
    # conda-forge 的 sdl2 包现为 SDL2-on-SDL3 兼容层:SDL2.dll 只是薄壳,
    # 启动时再动态加载 SDL3.dll(缺失会弹 "Failed loading SDL3 library." 对话框)。
    # 把 SDL2.dll + SDL3.dll 一起拷到 exe 同目录,双击/命令行可直接运行,
    # 不再依赖 %CONDA_PREFIX%\Library\bin 在 PATH 上。
    set(_SDL_RUNTIME_DIRS "")
    if(CONDA_PREFIX)
        list(APPEND _SDL_RUNTIME_DIRS "${CONDA_PREFIX}/Library/bin")
    endif()
    if(SDL2_DIR)
        get_filename_component(_sdl2_bin "${SDL2_DIR}/../bin" ABSOLUTE)
        list(APPEND _SDL_RUNTIME_DIRS "${_sdl2_bin}")
    endif()
    set(_SDL_RUNTIME_DLLS "")
    foreach(_dll SDL2.dll SDL3.dll)
        foreach(_dir ${_SDL_RUNTIME_DIRS})
            if(EXISTS "${_dir}/${_dll}")
                list(APPEND _SDL_RUNTIME_DLLS "${_dir}/${_dll}")
                break()
            endif()
        endforeach()
    endforeach()
    if(_SDL_RUNTIME_DLLS)
        add_custom_command(TARGET cantomk6os_sim POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_SDL_RUNTIME_DLLS} $<TARGET_FILE_DIR:cantomk6os_sim>
            COMMENT "Staging SDL runtime DLLs next to cantomk6os_sim.exe"
        )
    endif()
elseif(NOT EMSCRIPTEN)
    # Linux: src/port/critical/cos_port_critical_posix.c 与
    # src/port/file_system/cos_fs_port_posix.c 用 pthread;main.c 用 libm。
    find_package(Threads REQUIRED)
    target_link_libraries(cantomk6os_sim PRIVATE Threads::Threads m)
endif()

# ── 模拟器文件系统布局(fs/ 与根注入的 COS_SYS_ROOT_DIR 一致) ──
set(SIM_FS "${CMAKE_BINARY_DIR}/fs")

if(NOT EMSCRIPTEN)
add_custom_command(TARGET cantomk6os_sim POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/res/img"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/res/font"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/config"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/app/apps"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/app/app_data"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/wf/faces"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/wf/wf_data"
    COMMENT "Creating simulator filesystem layout"
)

# ── 内置资源布防(与真机 flash 资源 1:1) ───────────────────────
# 系统图标 .bin → fs/.sys/res/img/(LVGL lodepng 按 magic bytes 解码,不挑扩展名)
# 应用图标 → fs/sdcard/theme/icons/ 由 cos_seed_sdcard.py 从 examples-sdcard 布防
file(GLOB RES_ICON_BINS ${PROJECT_ROOT}/resources/images/icon/bin/*.bin)
foreach(bin ${RES_ICON_BINS})
    get_filename_component(fname ${bin} NAME)
    add_custom_command(TARGET cantomk6os_sim POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/res/img"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${bin}" "${SIM_FS}/.sys/res/img/${fname}"
    )
endforeach()
endif()

# 宿主系统 CJK 字体 → fs/.sys/res/font/font.ttf(TinyTTF 中文渲染)
# Windows 取 simhei/msyh;Ubuntu/Debian 取 Noto CJK / 文泉驿 / Droid 回退。
set(SIM_CJK_CANDIDATES
    "C:/Windows/Fonts/simhei.ttf"
    "C:/Windows/Fonts/msyh.ttc"
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
    "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc"
    "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc"
    "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc"
    "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc"
    "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf"
)
set(SIM_CJK_FONT "")
foreach(_f ${SIM_CJK_CANDIDATES})
    if(NOT SIM_CJK_FONT AND EXISTS "${_f}")
        set(SIM_CJK_FONT "${_f}")
    endif()
endforeach()

if(NOT EMSCRIPTEN)
if(SIM_CJK_FONT)
    add_custom_command(TARGET cantomk6os_sim POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SIM_CJK_FONT}"
            "${SIM_FS}/.sys/res/font/font.ttf"
        COMMENT "Copying CJK font ${SIM_CJK_FONT} for CJK support"
    )
else()
    message(WARNING
        "No CJK font found - Chinese characters will show as boxes. "
        "Ubuntu: sudo apt install fonts-noto-cjk")
endif()
endif()

# ── 打包 8 个官方 app 为 .eapk 并布防到模拟 SD 卡 ──────────────
# 插件管理器开机扫描 /sdcard/apps/ 自动注册 .eapk(与真机 SD 卡布防一致)
find_package(Python3 QUIET COMPONENTS Interpreter)
if(NOT Python3_EXECUTABLE)
    set(Python3_EXECUTABLE python)
endif()

set(COS_PKG_BUILDER "${PROJECT_ROOT}/scripts/cos_pkg_builder.py")
set(SIM_SAMPLES_PY  "${PROJECT_ROOT}/scripts/cos_make_samples.py")
set(SIM_SEED_SD_PY  "${PROJECT_ROOT}/scripts/cos_seed_sdcard.py")

# helper:打包一个 app → .sys/app/<pkg>.eapk + 布防到模拟 SD 卡
# (SD 布防挂在 <name>_eapk 目标的 POST_BUILD 上:改 apps/<name>/ 下任意
#  .js/.json 会重新打包并重新布防,即使 C 源码未动也不会布防过期包)
function(sim_pack_app name)
    set(APP_SRC  "${PROJECT_ROOT}/apps/${name}")
    set(APP_EAPK "${SIM_FS}/.sys/app/com.cantomk6.${name}.eapk")
    add_custom_command(
        OUTPUT "${APP_EAPK}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/app"
        COMMAND ${Python3_EXECUTABLE} "${COS_PKG_BUILDER}"
                "${APP_SRC}" "${APP_EAPK}" --type app
        DEPENDS "${APP_SRC}/manifest.json" "${APP_SRC}/main.js" "${APP_SRC}/icon.bin" "${COS_PKG_BUILDER}"
        COMMENT "Building seed plugin package com.cantomk6.${name}.eapk"
    )
    add_custom_target(${name}_eapk DEPENDS "${APP_EAPK}")
    add_dependencies(cantomk6os_sim ${name}_eapk)
    add_custom_command(TARGET ${name}_eapk POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/sdcard/apps"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${APP_EAPK}" "${SIM_FS}/sdcard/apps/com.cantomk6.${name}.eapk"
        COMMENT "Staging com.cantomk6.${name}.eapk onto simulated SD card"
    )
endfunction()

sim_pack_app(alarm)
sim_pack_app(breach)
sim_pack_app(calculator)
sim_pack_app(globaltime)
sim_pack_app(stopwatch)
sim_pack_app(timer)
# texthub 已从 apps/ 移除(fc4dbc8)，不再打包

# ── 支柱 3：热重载编译期路径 ──────────────────────────────────
# 与 sim_pack_app 的打包约定一致：apps/<name>/ → build/fs/sdcard/apps/<id>.eapk。
# Python/脚本路径必须在 find_package(Python3)/COS_PKG_BUILDER 之后注入。
target_compile_definitions(cantomk6os_sim PRIVATE
    COS_HOT_RELOAD_APPS_DIR="${PROJECT_ROOT}/apps"
    COS_HOT_RELOAD_FS_DIR="${SIM_FS}"
    COS_HOT_RELOAD_PYTHON="${Python3_EXECUTABLE}"
    COS_HOT_RELOAD_PACKER="${COS_PKG_BUILDER}"
)

if(NOT EMSCRIPTEN)
# ── Seed sample media(Gallery/Files 类 app 首跑内容) ─────────
add_custom_command(TARGET cantomk6os_sim POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/gallery" "${SIM_FS}/files"
    COMMAND ${Python3_EXECUTABLE} "${SIM_SAMPLES_PY}" "${SIM_FS}"
    COMMENT "Seeding sample gallery images and text files"
)

# ── Seed SD card from examples-sdcard/ (与真机 SD 卡目录结构对齐) ──
# 复制 examples-sdcard/* → fs/sdcard/(跳过 apps/,模拟器自行打包最新 .eapk)。
# 包含 album 示例图、calendar、flash、history、prof_monitor、relic、
# texthub、theme/icons、watchface 图片包等。
add_custom_command(TARGET cantomk6os_sim POST_BUILD
    COMMAND ${Python3_EXECUTABLE} "${SIM_SEED_SD_PY}" "${SIM_FS}"
    COMMENT "Seeding simulator SD card from examples-sdcard"
)
endif()

# ── Web (Emscripten) 目标：HTML + JS + WASM ───────────────────
if(EMSCRIPTEN)
    # --preload-file 在【链接期】扫描 fs/，因此 staging 必须作为链接前的
    # 目标依赖，不能像桌面版那样挂 POST_BUILD（那时数据已被烘焙进 .data）。
    add_custom_target(sim_web_fs_stage
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/res/img"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/res/font"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/config"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/app/apps"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/app/app_data"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/wf/faces"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/.sys/wf/wf_data"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${PROJECT_ROOT}/resources/images/icon/bin"
                "${SIM_FS}/.sys/res/img"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${SIM_FS}/gallery" "${SIM_FS}/files"
        COMMAND ${Python3_EXECUTABLE} "${SIM_SAMPLES_PY}" "${SIM_FS}"
        COMMAND ${Python3_EXECUTABLE} "${SIM_SEED_SD_PY}" "${SIM_FS}"
        COMMENT "Staging simulated filesystem for web build"
    )
    add_dependencies(cantomk6os_sim sim_web_fs_stage)

    # 不拷宿主 CJK TTF（约 19MB）：Web 构建使用 COS_FONT_C_MULTI，中文字形由
    # 编译进 wasm 的 cos_font_han_sans_* 提供，避免 .data 体积膨胀。
    set(SIM_WEB_DIST "${CMAKE_BINARY_DIR}/dist")
    set_target_properties(cantomk6os_sim PROPERTIES
        OUTPUT_NAME "index"
        SUFFIX ".html"
        RUNTIME_OUTPUT_DIRECTORY "${SIM_WEB_DIST}"
    )
    # 让 HTML 外壳成为链接步骤的依赖：改动 index.html 后重新构建即可更新产物
    set_property(TARGET cantomk6os_sim APPEND PROPERTY
        LINK_DEPENDS "${SIM_DIR}/web/index.html")
    target_link_options(cantomk6os_sim PRIVATE
        "-sUSE_SDL=2"
        "-sALLOW_MEMORY_GROWTH=1"
        "-sINITIAL_MEMORY=33554432"
        "-sSTACK_SIZE=1048576"
        "-sFORCE_FILESYSTEM=1"
        "-sENVIRONMENT=web"
        # 把 .wasm 与 --preload-file 的 .data 以 base64 内联进 index.js：
        # file:// 下浏览器禁止 fetch 本地文件(CORS)，内联后无需任何 HTTP 服务器，
        # 双击 index.html 即可运行（代价是 JS 体积约增大 1/3）。
        "-sSINGLE_FILE=1"
        "-sEXPORTED_FUNCTIONS=_main,_sim_web_hotkey,_sim_web_crown,_sim_web_crown_press,_sim_web_side_press"
        "-sEXPORTED_RUNTIME_METHODS=ccall,cwrap"
        "--shell-file" "${SIM_DIR}/web/index.html"
        "--preload-file" "${SIM_FS}@/"
    )
    # SINGLE_FILE 只内联 .wasm；把 --preload-file 的 .data 也注入外壳，
    # 使 dist/ 只剩一个自包含 index.html，双击即可运行（无需 HTTP 服务器）。
    add_custom_command(TARGET cantomk6os_sim POST_BUILD
        COMMAND ${Python3_EXECUTABLE} "${SIM_DIR}/web/inline_data.py"
                "${SIM_WEB_DIST}/index.html" "${SIM_WEB_DIST}/index.data"
        COMMENT "Inlining preloaded .data into single-file index.html"
    )
    message(STATUS "[CantoMk6] Web target: ${SIM_WEB_DIST}/index.html (self-contained, no HTTP server needed)")
endif()
