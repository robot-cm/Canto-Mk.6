/**
 * @file cos_hot_reload.c
 * @brief 应用热重载实现（支柱 3，docs/simulator-overhaul.md）
 *
 * 设计约束：
 * - 不开线程（LVGL 非线程安全），全部逻辑在主循环里逐帧执行；
 * - 目录扫描 1s 节流，pending 重启每帧处理；
 * - 复用 cos_app_install() 的覆盖式安装（它自己会删旧安装目录，保留 app_data）；
 * - 打包复用 scripts/cos_pkg_builder.py，避免在 C 侧重复实现 eapk 格式。
 *
 * 已知限制：
 * 1. 仅监听 apps/ 下应用目录，表盘（.ewpk）与 resources/ 不在范围内；
 * 2. 后台 App 的旧 JS 实例不会主动销毁，重新进入时才加载新包；
 * 3. 重打包失败不会调用 install，因此旧的已安装版本保持可用。
 */
#include "hotreload/cos_hot_reload.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#else
#include <dirent.h>
#ifndef __EMSCRIPTEN__
#include <sys/wait.h>
#endif
#include <unistd.h>
#endif

#define COS_LOG_TAG "HotReload"
#include "services/log/cos_log.h"
#include "framework/app/cos_app.h"
#include "framework/app/cos_app_list.h"
#include "framework/activity/cos_activity.h"
#include "cJSON.h"

#define HR_MAX_APPS           16
#define HR_SCAN_INTERVAL_S    1
#define HR_RESTART_MAX_RETRY  60   /* 60 帧仍未启动则放弃，避免死循环 */
#define HR_PATH_MAX           1024

#ifndef COS_HOT_RELOAD_APPS_DIR
#define COS_HOT_RELOAD_APPS_DIR ""
#endif
#ifndef COS_HOT_RELOAD_FS_DIR
#define COS_HOT_RELOAD_FS_DIR ""
#endif
#ifndef COS_HOT_RELOAD_PYTHON
#define COS_HOT_RELOAD_PYTHON ""
#endif
#ifndef COS_HOT_RELOAD_PACKER
#define COS_HOT_RELOAD_PACKER ""
#endif

typedef struct
{
    char     name[32];   /**< apps/ 下的目录名 */
    char     id[64];     /**< 包 id（manifest.json 的 id 字段） */
    uint32_t sig;        /**< 目录内全部文件的 FNV-1a 签名 */
} hr_app_t;

static hr_app_t s_apps[HR_MAX_APPS];
static int      s_app_count;
static bool     s_enabled;
static time_t   s_last_scan;
static char     s_pending[64];       /**< 等待转场结束后重启的包 id */
static int      s_pending_retry;

/* ------------------------------------------------------------------ */
/* 工具                                                                */
/* ------------------------------------------------------------------ */
static uint32_t _hr_mix(uint32_t h, const char *s)
{
    while (s && *s)
    {
        h ^= (uint32_t)(unsigned char)*s++;
        h *= 16777619u;
    }
    return h;
}

static int _hr_is_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return 0;
#ifdef _WIN32
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode);
#endif
}

static void _hr_mkdir(const char *path)
{
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0755);
#endif
}

/** 递归遍历目录，把 (相对文件名, mtime, size) 混入签名（最多 3 层）。 */
static void _hr_sig_dir(const char *dir, uint32_t *sig, int depth)
{
    if (depth > 3)
        return;

    char full[HR_PATH_MAX];
#ifdef _WIN32
    char pattern[HR_PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s/*", dir);
    struct _finddata_t fd;
    intptr_t handle = _findfirst(pattern, &fd);
    if (handle == -1)
        return;
    do
    {
        if (strcmp(fd.name, ".") == 0 || strcmp(fd.name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", dir, fd.name);
        if (fd.attrib & _A_SUBDIR)
        {
            _hr_sig_dir(full, sig, depth + 1);
        }
        else
        {
            struct stat st;
            if (stat(full, &st) != 0)
                continue;
            char meta[48];
            *sig = _hr_mix(*sig, fd.name);
            snprintf(meta, sizeof(meta), "|%lu|%lu",
                     (unsigned long)st.st_mtime, (unsigned long)st.st_size);
            *sig = _hr_mix(*sig, meta);
        }
    } while (_findnext(handle, &fd) == 0);
    _findclose(handle);
#else
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
        {
            _hr_sig_dir(full, sig, depth + 1);
        }
        else
        {
            char meta[48];
            *sig = _hr_mix(*sig, e->d_name);
            snprintf(meta, sizeof(meta), "|%ld|%ld",
                     (long)st.st_mtime, (long)st.st_size);
            *sig = _hr_mix(*sig, meta);
        }
    }
    closedir(d);
#endif
}

static uint32_t _hr_signature(const char *name)
{
    char dir[HR_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/%s", COS_HOT_RELOAD_APPS_DIR, name);
    uint32_t sig = 0x811C9DC5u;
    _hr_sig_dir(dir, &sig, 0);
    return sig;
}

/** 读取 manifest.json 的 id；失败回退 com.cantomk6.<name>。 */
static void _hr_manifest_id(const char *name, char *out, size_t cap)
{
    char path[HR_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s/manifest.json", COS_HOT_RELOAD_APPS_DIR, name);

    FILE *f = fopen(path, "rb");
    if (f)
    {
        char buf[65536];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        cJSON *root = cJSON_Parse(buf);
        if (root)
        {
            cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
            if (id && cJSON_IsString(id) && id->valuestring && id->valuestring[0])
            {
                snprintf(out, cap, "%s", id->valuestring);
                cJSON_Delete(root);
                return;
            }
            cJSON_Delete(root);
        }
    }
    snprintf(out, cap, "com.cantomk6.%s", name);
}

static hr_app_t *_hr_find(const char *name)
{
    for (int i = 0; i < s_app_count; i++)
        if (strcmp(s_apps[i].name, name) == 0)
            return &s_apps[i];
    return NULL;
}

static void _hr_store_sig(const char *name, const char *id, uint32_t sig)
{
    hr_app_t *e = _hr_find(name);
    if (!e)
    {
        if (s_app_count >= HR_MAX_APPS)
            return;
        e = &s_apps[s_app_count++];
        snprintf(e->name, sizeof(e->name), "%s", name);
    }
    snprintf(e->id, sizeof(e->id), "%s", id);
    e->sig = sig;
}

/** 枚举 apps/ 下的目录名（最多 HR_MAX_APPS 项），返回数量。 */
static int _hr_list_dirs(char names[][32], int cap)
{
    int n = 0;
#ifdef _WIN32
    char pattern[HR_PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s/*", COS_HOT_RELOAD_APPS_DIR);
    struct _finddata_t fd;
    intptr_t handle = _findfirst(pattern, &fd);
    if (handle == -1)
        return 0;
    do
    {
        if (!(fd.attrib & _A_SUBDIR))
            continue;
        if (strcmp(fd.name, ".") == 0 || strcmp(fd.name, "..") == 0)
            continue;
        if (n >= cap)
            break;
        snprintf(names[n], 32, "%s", fd.name);
        n++;
    } while (_findnext(handle, &fd) == 0);
    _findclose(handle);
#else
    DIR *d = opendir(COS_HOT_RELOAD_APPS_DIR);
    if (!d)
        return 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
    {
        if (e->d_name[0] == '.')
            continue;
        char full[HR_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", COS_HOT_RELOAD_APPS_DIR, e->d_name);
        if (!_hr_is_dir(full))
            continue;
        if (n >= cap)
            break;
        snprintf(names[n], 32, "%s", e->d_name);
        n++;
    }
    closedir(d);
#endif
    return n;
}

/* ------------------------------------------------------------------ */
/* 重打包 + 覆盖安装                                                    */
/* ------------------------------------------------------------------ */
/* 直接以 argv 数组启动 python，不经过 shell：
 * Windows 的 system()/cmd.exe 对「多个带引号参数」的处理有歧义，
 * 实测会报 "The filename, directory name, or volume label syntax is incorrect"。
 * _spawnv(P_WAIT)/fork+execv 完全绕过 shell 引号规则。 */
static int _hr_run_packer(const char *src_dir, const char *out_eapk)
{
#if defined(__EMSCRIPTEN__)
    /* Browser build has no subprocess support: hot-reload is unavailable. */
    (void)src_dir;
    (void)out_eapk;
    return 1;
#elif defined(_WIN32)
    const char *argv[7];
    argv[0] = COS_HOT_RELOAD_PYTHON;
    argv[1] = COS_HOT_RELOAD_PACKER;
    argv[2] = src_dir;
    argv[3] = out_eapk;
    argv[4] = "--type";
    argv[5] = "app";
    argv[6] = NULL;
    intptr_t rc = _spawnv(_P_WAIT, COS_HOT_RELOAD_PYTHON, argv);
    return rc == 0 ? 0 : 1;
#else
    pid_t pid = fork();
    if (pid < 0)
        return 1;
    if (pid == 0)
    {
        char *argv[7];
        argv[0] = (char *)COS_HOT_RELOAD_PYTHON;
        argv[1] = (char *)COS_HOT_RELOAD_PACKER;
        argv[2] = (char *)src_dir;
        argv[3] = (char *)out_eapk;
        argv[4] = (char *)"--type";
        argv[5] = (char *)"app";
        argv[6] = NULL;
        execv(COS_HOT_RELOAD_PYTHON, argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0)
        return 1;
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
#endif
}

static int _hr_rebuild(const char *name, const char *id)
{
    char out_dir[HR_PATH_MAX];
    snprintf(out_dir, sizeof(out_dir), "%s/sdcard/apps", COS_HOT_RELOAD_FS_DIR);
    _hr_mkdir(out_dir);

    char src_dir[HR_PATH_MAX];
    snprintf(src_dir, sizeof(src_dir), "%s/%s", COS_HOT_RELOAD_APPS_DIR, name);

    char eapk_host[HR_PATH_MAX];
    snprintf(eapk_host, sizeof(eapk_host), "%s/%s.eapk", out_dir, id);

    COS_LOG_I("hot-reload: rebuilding %s ...", name);
    int rc = _hr_run_packer(src_dir, eapk_host);
    if (rc != 0)
    {
        COS_LOG_W("hot-reload: rebuild failed for %s (rc=%d)", name, rc);
        return 1;
    }

    char eapk_vfs[HR_PATH_MAX];
    snprintf(eapk_vfs, sizeof(eapk_vfs), "/sdcard/apps/%s.eapk", id);
    cos_result_t ir = cos_app_install(eapk_vfs);
    if (ir != COS_OK)
    {
        COS_LOG_W("hot-reload: install failed for %s (%d)", id, (int)ir);
        return 2;
    }

    COS_LOG_I("hot-reload: rebuilt %s -> %s.eapk", name, id);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 公开 API                                                            */
/* ------------------------------------------------------------------ */
int cos_hot_reload_is_enabled(void)
{
    return s_enabled ? 1 : 0;
}

void cos_hot_reload_enable(void)
{
    if (s_enabled)
        return;
    if (COS_HOT_RELOAD_APPS_DIR[0] == '\0' || COS_HOT_RELOAD_FS_DIR[0] == '\0' ||
        COS_HOT_RELOAD_PYTHON[0] == '\0' || COS_HOT_RELOAD_PACKER[0] == '\0')
    {
        COS_LOG_W("hot-reload: disabled (build macros missing)");
        return;
    }

    s_enabled = true;
    s_app_count = 0;

    char names[HR_MAX_APPS][32];
    int n = _hr_list_dirs(names, HR_MAX_APPS);
    for (int i = 0; i < n; i++)
    {
        char id[64];
        _hr_manifest_id(names[i], id, sizeof(id));
        _hr_store_sig(names[i], id, _hr_signature(names[i]));
    }

    s_last_scan = time(NULL);
    COS_LOG_I("hot-reload: watching %s (poll 1s, %d apps)",
              COS_HOT_RELOAD_APPS_DIR, s_app_count);
}

void cos_hot_reload_poll(void)
{
    /* pending 重启：每帧处理（转场结束后才能 launch）。 */
    if (s_pending[0])
    {
        if (!cos_activity_is_transition_in_progress())
        {
            if (cos_app_launch_immediately(s_pending) == COS_OK)
            {
                COS_LOG_I("hot-reload: %s restarted", s_pending);
                s_pending[0] = '\0';
                s_pending_retry = 0;
            }
            else if (++s_pending_retry > HR_RESTART_MAX_RETRY)
            {
                COS_LOG_W("hot-reload: restart %s failed after %d retries",
                          s_pending, HR_RESTART_MAX_RETRY);
                s_pending[0] = '\0';
                s_pending_retry = 0;
            }
        }
    }

    /* 目录扫描：1s 节流，仅在 enable() 后生效。 */
    if (!s_enabled)
        return;

    time_t now = time(NULL);
    if (now < s_last_scan)
        s_last_scan = now;
    if (now - s_last_scan < HR_SCAN_INTERVAL_S)
        return;
    s_last_scan = now;

    char names[HR_MAX_APPS][32];
    int n = _hr_list_dirs(names, HR_MAX_APPS);
    for (int i = 0; i < n; i++)
    {
        uint32_t sig = _hr_signature(names[i]);
        hr_app_t *e = _hr_find(names[i]);
        if (!e)
        {
            /* 新出现的应用目录：只记账，避免启动瞬间误重载。 */
            char id[64];
            _hr_manifest_id(names[i], id, sizeof(id));
            _hr_store_sig(names[i], id, sig);
            continue;
        }
        if (sig != e->sig)
        {
            /* 先记账再重载：重打包失败时不进入每秒重试风暴，
             * 等待下一次真实文件变更再触发。 */
            e->sig = sig;
            COS_LOG_I("hot-reload: change detected in %s", names[i]);
            cos_hot_reload_now(names[i]);
        }
    }
}

int cos_hot_reload_now(const char *app)
{
    if (!app || app[0] == '\0')
        return 1;

    /* 包 id → 目录名（com.cantomk6.breach → breach） */
    const char *name = app;
    char id[64];
    const char *dot = strrchr(app, '.');
    if (dot && dot[1])
    {
        name = dot + 1;
        snprintf(id, sizeof(id), "%s", app);
    }
    else
    {
        _hr_manifest_id(name, id, sizeof(id));
    }

    char dir[HR_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/%s", COS_HOT_RELOAD_APPS_DIR, name);
    if (!_hr_is_dir(dir))
    {
        COS_LOG_W("hot-reload: no app dir %s", dir);
        return 1;
    }

    int rc = _hr_rebuild(name, id);
    if (rc != 0)
        return rc;

    /* 刷新缓存签名，避免同一变更在下一轮扫描被二次触发。 */
    _hr_store_sig(name, id, _hr_signature(name));

    /* 前台 App：退回表盘，等转场结束后由 poll 自动重启。 */
    const char *last = cos_app_list_get_last_launch_app_id();
    if (last && strcmp(last, id) == 0)
    {
        cos_activity_back_to_watchface();
        snprintf(s_pending, sizeof(s_pending), "%s", id);
        s_pending_retry = 0;
        COS_LOG_I("hot-reload: foreground app %s will restart after transition", id);
    }

    return 0;
}
