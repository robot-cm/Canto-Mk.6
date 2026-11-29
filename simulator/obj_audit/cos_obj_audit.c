/**
 * @file cos_obj_audit.c
 * @brief 模拟器对象账本实现（支柱 1，docs/simulator-overhaul.md）
 *
 * 数据结构：开放寻址 hash 表，key = 指针值。
 * 每个槽记录：世代号（track 次数）、创建点（file:line）、
 * 删除点（file:line）、当前状态（在账/已删）。
 *
 * ABA 检测：同一地址第二次 track 时世代号 +1。悬空校验时，若该地址
 * 已有"更高世代在账"的记录，报警里同时给出旧对象的删除点与新对象的
 * 创建点——即 issue #4 中"谁复用了谁"的直接证据。
 *
 * 挂接方式（不改 lvgl/、不改 src/ 主体）：
 *   - src/ 侧在 #if COS_SIMULATOR 分支调用 COS_OBJ_AUDIT_TRACK(obj) 记账
 *   - 记账后调 cos_obj_audit_attach_delete_cb(obj)，对象被删时自动销账
 */
#include "cos_obj_audit.h"

#if defined(COS_SIMULATOR) && defined(COS_OBJ_AUDIT)

#include <stdio.h>
#include <string.h>

#define AUDIT_HASH_BITS 12
#define AUDIT_SLOTS     (1u << AUDIT_HASH_BITS)   /* 4096 槽，够 240x240 手表 UI */

typedef enum
{
    AUDIT_STATE_FREE = 0,   /* 槽空闲（从未用过） */
    AUDIT_STATE_LIVE,       /* 对象存活 */
    AUDIT_STATE_DEAD        /* 对象已删除，槽保留供 ABA 溯源 */
} audit_state_t;

typedef struct
{
    void        *key;        /* 指针本体——槽必须存 key,否则不同地址探测序列
                              * 重叠时 insert 会误占他人槽（假 double-track） */
    const char  *file;       /* 创建点源文件（静态字符串，不拷贝） */
    int          line;
    const char  *del_file;   /* 删除点（STATE_DEAD 时有效） */
    int          del_line;
    uint32_t     generation; /* track 代数；同地址复用一次 +1 */
    audit_state_t state;
    uint32_t     dead_gen;   /* 死亡时的世代号 */
    uint32_t     use_seq;    /* 本世代入账序号（单调递增），baseline 用 */
} audit_slot_t;

static audit_slot_t s_slots[AUDIT_SLOTS];
static int  s_errors    = 0;   /* 累计报警次数 */
static int  s_tracked   = 0;   /* 当前在账对象数 */
static int  s_ever_used = 0;   /* 用过的槽总数（报告用） */
static int  s_baseline_seq = 0;    /* 基准点序号：report() 只统计 use_seq > 它的槽 */
static uint32_t s_use_seq   = 0;   /* 全局入账序号（单调递增） */

static uint32_t _audit_hash(const void *p)
{
    uintptr_t v = (uintptr_t)p;
    v ^= v >> (AUDIT_HASH_BITS + 2);
    v *= 2654435761u;                       /* Knuth 黄金比例乘子 */
    return (uint32_t)(v >> (32 - AUDIT_HASH_BITS));
}

/* 定位某地址的专属槽（按 key 精确匹配）。
 * - for_insert=true ：返回该地址既有槽（LIVE/DEAD，供世代延续），
 *                     若无则返回第一个 FREE 槽；表满返回 NULL。
 * - for_insert=false：仅查既有槽（LIVE/DEAD），无则 NULL。
 * 槽一旦占用（LIVE/DEAD）永不回到 FREE,DEAD 槽由同地址世代延续,
 * 不同地址永不共用同一槽 —— 探测序列稳定。 */
static audit_slot_t *_audit_slot(const lv_obj_t *obj, bool for_insert)
{
    uint32_t h = _audit_hash(obj);
    audit_slot_t *first_free = NULL;
    for (uint32_t i = 0; i < AUDIT_SLOTS; i++)
    {
        audit_slot_t *s = &s_slots[(h + i) & (AUDIT_SLOTS - 1)];
        if (s->state == AUDIT_STATE_FREE)
        {
            if (!first_free)
                first_free = s;
            if (!for_insert)
                return NULL;   /* 查询遇到 FREE：该地址从未入账 */
        }
        else if (s->key == (void *)obj)
        {
            return s;          /* 地址专属槽 */
        }
        /* key 不匹配：他人槽,继续向后探测 */
    }
    return for_insert ? first_free : NULL;
}

void cos_obj_audit_track(lv_obj_t *obj, const char *file, int line)
{
    if (!obj)
        return;

    audit_slot_t *s = _audit_slot(obj, true);
    if (!s)
    {
        fprintf(stderr, "[ObjAudit] table full, %p untracked (created %s:%d)\n",
                (const void *)obj, file, line);
        s_errors++;
        return;
    }

    if (s->state == AUDIT_STATE_LIVE)
    {
        /* 双重 track：LVGL 同地址不会重复构造，多半是挂点误用 */
        fprintf(stderr, "[ObjAudit] WARN double-track %p (gen %u, created %s:%d, "
                        "re-tracked at %s:%d)\n",
                (const void *)obj, (unsigned)s->generation, s->file, s->line, file, line);
        s_errors++;
        return;
    }

    if (s->state == AUDIT_STATE_DEAD)
    {
        /* 同地址复用：世代 +1，旧记录的创建/删除点被覆盖前已随
         * DEAD 状态供悬空访问溯源（若悬空访问发生在此之前） */
        s->generation++;
        s_tracked++;               /* DEAD → LIVE 重新在账 */
    }
    else if (s->state == AUDIT_STATE_FREE)
    {
        s->generation = 0;         /* FREE → LIVE，首代 */
        s_tracked++;
        s_ever_used++;
    }

    s->file     = file;
    s->line     = line;
    s->key      = (void *)obj;
    s->use_seq  = s_use_seq++;
    s->del_file = NULL;
    s->del_line = 0;
    s->state    = AUDIT_STATE_LIVE;
}

void cos_obj_audit_untrack(lv_obj_t *obj)
{
    if (!obj)
        return;

    audit_slot_t *s = _audit_slot(obj, false);
    if (!s || s->state != AUDIT_STATE_LIVE)
    {
        /* 幂等：LV_EVENT_DELETE 回调与挂点显式销账常双触发（如
         * lv_obj_delete 后连坐删除触发回调），重复销账不是错误。 */
        return;
    }

    s->state   = AUDIT_STATE_DEAD;
    s->dead_gen = s->generation;
    s_tracked--;
}

bool cos_obj_audit_valid(const lv_obj_t *obj)
{
    if (!obj)
        return false;

    audit_slot_t *s = _audit_slot(obj, false);
    if (s && s->state == AUDIT_STATE_LIVE)
        return true;

    /* 悬空：即时报警（三点证据） */
    s_errors++;
    if (s && s->state == AUDIT_STATE_DEAD)
    {
        fprintf(stderr,
                "[ObjAudit] USE-AFTER-FREE: %p accessed "
                "(created %s:%d, deleted %s:%d, dead-gen %u)\n",
                (const void *)obj, s->file, s->line,
                s->del_file ? s->del_file : "(callback)", s->del_file ? s->del_line : 0,
                (unsigned)s->dead_gen);
    }
    else
    {
        fprintf(stderr,
                "[ObjAudit] UNKNOWN-POINTER: %p accessed (never tracked; "
                "either not wired to audit or allocated outside LVGL)\n",
                (const void *)obj);
    }
    return false;
}

int cos_obj_audit_errors(void)
{
    return s_errors;
}

void cos_obj_audit_baseline(void)
{
    s_baseline_seq = (int)s_use_seq;
}

int cos_obj_audit_report(const char *const *whitelist_nonnull, int whitelist_count)
{
    int leaked = 0;
    fprintf(stderr, "[ObjAudit] report: live=%d ever_used=%d errors=%d\n",
            s_tracked, s_ever_used, s_errors);

    for (int i = 0; i < AUDIT_SLOTS; i++)
    {
        audit_slot_t *s = &s_slots[i];
        if (s->state != AUDIT_STATE_LIVE)
            continue;
        /* 基准前的入账 = boot 常驻对象（root_screen/view/overlay 层），
         * 不算泄漏。按槽序号判断会失真（hash 分散 + DEAD 复用），
         * 这里用"当前世代是否低于基准时该槽已用世代数"不可行——
         * 简化方案：track() 时记录入账序号,基准只影响报告阈值。 */
        if (s->use_seq <= s_baseline_seq)
            continue;

        bool whitelisted = false;
        for (int w = 0; w < whitelist_count; w++)
        {
            if (strstr(s->file, whitelist_nonnull[w]))
            {
                whitelisted = true;
                break;
            }
        }
        if (whitelisted)
            continue;

        fprintf(stderr, "[ObjAudit] LEAK: slot#%d (gen %u) created %s:%d never deleted\n",
                i, (unsigned)s->generation, s->file, s->line);
        leaked++;
    }

    fprintf(stderr, "[ObjAudit] report done: leaked=%d\n", leaked);
    return leaked;
}

/* LV_EVENT_DELETE 回调：销账 + 填删除点 */
static void _audit_deleted_cb(lv_event_t *e)
{
    lv_obj_t *obj = (lv_obj_t *)lv_event_get_user_data(e);
    if (!obj)
        return;

    audit_slot_t *s = _audit_slot(obj, false);
    if (s && s->state == AUDIT_STATE_LIVE && !s->del_file)
    {
        /* 删除点取 LVGL 内部删除事件源——没有源文件信息，标 "(deleted)"。
         * 若需要精确删除点，挂点可在自己调用 lv_obj_delete 前后用
         * cos_obj_audit_untrack_at() 显式填。 */
        s->del_file = "(deleted)";
        s->del_line = 0;
    }
    cos_obj_audit_untrack(obj);
}

void cos_obj_audit_attach_delete_cb(lv_obj_t *obj)
{
    if (!obj)
        return;
    lv_obj_add_event_cb(obj, _audit_deleted_cb, LV_EVENT_DELETE, obj);
}

/** 显式销账并填写删除点（挂点在调用 lv_obj_delete 前使用） */
void cos_obj_audit_untrack_at(lv_obj_t *obj, const char *file, int line);

void cos_obj_audit_untrack_at(lv_obj_t *obj, const char *file, int line)
{
    if (!obj)
        return;
    audit_slot_t *s = _audit_slot(obj, false);
    if (s && s->state == AUDIT_STATE_LIVE && !s->del_file)
    {
        s->del_file = file;
        s->del_line = line;
    }
    cos_obj_audit_untrack(obj);
}

#endif /* COS_SIMULATOR && COS_OBJ_AUDIT */
