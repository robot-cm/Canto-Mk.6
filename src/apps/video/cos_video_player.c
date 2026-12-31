/**
 * @file cos_video_player.c
 * @brief Streamed 4bpp indexed clip playback
 *
 * See cos_video_player.h for the format rationale. The behaviour that matters
 * here:
 *
 *   - Exactly two segment slots exist. `cur` is drawn from, `next` is being
 *     fetched. A seek inside the resident segment is instant; a seek outside
 *     it drops `next` and starts fetching the target segment.
 *   - Loading is incremental (CLIP_PREFETCH_CHUNK frames per clip_tick) so a
 *     single UI callback never blocks for long.
 *   - Every value read from the card is treated as hostile: sizes are checked
 *     against the header, and a segment that disagrees with the index is
 *     rejected rather than drawn.
 */

#include "cos_video_player.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cos_mem.h"
#include "cos_log.h"
#include "cos_service_storage.h"

/* 与 cos_video.c 共用同一个诊断开关(由 CMake 传入) */
#ifndef COS_VIDEO_FPS_PROFILE
#define COS_VIDEO_FPS_PROFILE  0
#endif
#if COS_VIDEO_FPS_PROFILE && defined(COS_PLATFORM_ESP32)
#include "esp_timer.h"
#endif

#define COS_LOG_TAG "Video"

/* index.bin entry, 16 bytes: offset u32, bytes u32, frames u16, rsv u16,
 * max_frame_bytes u32 */
#define CLIP_ENT_SIZE   16

struct clip_player
{
    char      clip_dir[COS_FS_PATH_MAX];
    uint16_t  w, h;
    uint16_t  frames;
    uint16_t  seg_frames;
    uint16_t  segs;
    uint8_t   fps;
    uint8_t   layout;                  /* 0 = contiguous + trailing palette,
                                        * 1 = legacy: palette after each frame */
    uint32_t  frame_ms;
    uint32_t *ent_off;                 /* segs entries from index.bin */
    uint32_t *ent_bytes;
    uint16_t *ent_frames;

    /* two resident segments */
    uint8_t  *buf[2];
    uint32_t  buf_cap[2];
    int       slot_seg[2];             /* segment index in the slot, -1 = none */
    uint32_t  slot_len[2];
    lv_color_t pal[2][CLIP_PAL_COLORS];

    /* decoded RGB565 output of the last clip_get_frame() call */
    uint8_t      *rgb;                 /* w*h*2 bytes                         */
    lv_image_dsc_t rgb_dsc;
    uint16_t      rgb_frame;           /* frame index currently in `rgb`      */

    int       cur;                     /* slot being drawn (0 or 1) */
    int       want_seg;                /* segment the caller wants */
    int       load_slot;               /* slot currently being filled, -1 */
    int       load_seg;                /* segment index being filled */
    int       load_next_seg;           /* first segment not yet loaded */
    uint32_t  load_done;               /* frames loaded into load_seg */
    uint32_t  load_frames;             /* frames expected in load_seg */
    uint8_t  *load_tmp;                /* reassembly buffer across chunks */
    uint32_t  frame_bytes;             /* w*h (4bpp) + palette */
};

/* ------------------------------------------------------------------ */
/* Paths                                                              */
/* ------------------------------------------------------------------ */

static void _dir_base(const char *path, char *dir, size_t dsz,
                      char *base, size_t bsz)
{
    const char *slash = strrchr(path, '/');
    size_t dl = slash ? (size_t)(slash - path) : 0;
    if (dl >= dsz) dl = dsz - 1;
    memcpy(dir, path, dl);
    dir[dl] = '\0';

    const char *bn = slash ? slash + 1 : path;
    snprintf(base, bsz, "%s", bn);
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';
}

/* Replace characters FAT32/exFAT cannot store, using the SAME rule as
 * safe_name() in scripts/video_optimize.py.
 *
 * A source video named "cyberpunk:edgerunners2.mp4" cannot have a folder of
 * that exact name on the card (':' is illegal), yet the packager ran on a
 * Linux host where it is legal. Without this the device looks for a path that
 * does not exist and reports NO CLIP while the file manager (which lists what
 * is really on the card) happily shows the entry. */
static void _sanitize_name(const char *in, char *out, size_t sz)
{
    size_t n = 0;
    for (const char *p = in; *p && n + 1 < sz; p++) {
        unsigned char c = (unsigned char)*p;
        bool bad = (c < 32) || c == ':' || c == '\\' || c == '/' ||
                   c == '*' || c == '?' || c == '"' || c == '<' ||
                   c == '>' || c == '|';
        out[n++] = bad ? '_' : (char)c;
    }
    /* FAT silently drops trailing dots and spaces */
    while (n > 0 && (out[n - 1] == '.' || out[n - 1] == ' ')) n--;
    out[n] = '\0';
    if (n == 0) {
        strncpy(out, "clip", sz - 1);
        out[sz - 1] = '\0';
    }
}

static void _clip_dir_of(const char *video, char *out, size_t sz)
{
    char dir[COS_FS_PATH_MAX], base[COS_FS_PATH_MAX], safe[COS_FS_PATH_MAX];
    _dir_base(video, dir, sizeof(dir), base, sizeof(base));
    _sanitize_name(base, safe, sizeof(safe));
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(out, sz, "%s/.clip/%s", dir, safe);
#pragma GCC diagnostic pop
}

/* ------------------------------------------------------------------ */
/* Probe                                                              */
/* ------------------------------------------------------------------ */

/* meta.txt = "fps w h frames seg_frames segs dur_ms" (one line) */
static bool _read_meta(const char *clip_dir, clip_info_t *info)
{
    char path[COS_FS_PATH_MAX + 16];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(path, sizeof(path), "%s/meta.txt", clip_dir);
#pragma GCC diagnostic pop

    /* meta.txt is a short one-line header: only read its prefix. */
    char *txt = cos_storage_read_file_prefix(path, 128);
    if (!txt) return false;

    long fps = 0, w = 0, h = 0, frames = 0, segf = 0, segs = 0, dur = 0;
    int got = sscanf(txt, "%ld %ld %ld %ld %ld %ld %ld",
                     &fps, &w, &h, &frames, &segf, &segs, &dur);
    cos_free(txt);
    if (got < 6) return false;

    if (fps < 1 || fps > 60) return false;
    if (w < 1 || w > CLIP_MAX_SIDE || h < 1 || h > CLIP_MAX_SIDE) return false;
    if (frames < 1 || frames > 0xFFFF) return false;
    if (segf < 1 || segf > 1024) return false;
    if (segs < 1 || segs > 4096) return false;
    if ((long)segf * segs < frames) return false;     /* index cannot cover */

    info->w = (uint16_t)w;
    info->h = (uint16_t)h;
    info->fps = (uint8_t)fps;
    info->frames = (uint16_t)frames;
    info->seg_frames = (uint16_t)segf;
    info->segs = (uint16_t)segs;
    info->scale_px = (uint8_t)(w > h ? w : h);
    info->dur_ms = (uint32_t)((dur > 0) ? dur : (long)(frames * 1000 / fps));
    return true;
}

bool clip_probe(const char *video_path, clip_info_t *out)
{
    if (!video_path || !video_path[0] || !out) return false;
    memset(out, 0, sizeof(*out));
    strncpy(out->path, video_path, sizeof(out->path) - 1);

    _clip_dir_of(video_path, out->clip_dir, sizeof(out->clip_dir));
    if (!cos_storage_is_dir(out->clip_dir)) return false;
    return _read_meta(out->clip_dir, out);
}

/* ------------------------------------------------------------------ */
/* index.bin                                                          */
/* ------------------------------------------------------------------ */

static void _free_all(clip_player_t *p)
{
    if (!p) return;
    cos_free(p->ent_off);
    cos_free(p->ent_bytes);
    cos_free(p->ent_frames);
    cos_free(p->load_tmp);
    cos_free(p->rgb);
    for (int i = 0; i < 2; i++) {
        cos_free(p->buf[i]);
        p->buf[i] = NULL;
    }
    p->ent_off = NULL;
    p->ent_bytes = NULL;
    p->ent_frames = NULL;
    p->load_tmp = NULL;
    p->rgb = NULL;
}

/* header: "CLIP" | ver(1) | fps(1) | rsv(1) | rsv(1) | w(2) | h(2) |
 *         frames(2) | seg_frames(2) | segs(2) | rsv(2) | dur_ms(4) = 24 B */
static bool _read_index(clip_player_t *p, uint16_t *out_frames,
                        uint32_t *out_dur)
{
    char path[COS_FS_PATH_MAX + 16];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(path, sizeof(path), "%s/index.bin", p->clip_dir);
#pragma GCC diagnostic pop

    cos_file_t fp = cos_storage_file_open_read(path);
    if (fp == COS_FILE_INVALID) {
        COS_LOG_E("Video: open FAIL %s", path);
        return false;
    }

    uint8_t hdr[CLIP_INDEX_HDR];
    ssize_t n = cos_storage_file_read(fp, hdr, sizeof(hdr));
    if (n != (ssize_t)sizeof(hdr)) {
        COS_LOG_E("Video: index header short read %d/%d @ %s",
                  (int)n, (int)sizeof(hdr), path);
        cos_storage_file_close(fp);
        return false;
    }
    if (memcmp(hdr, CLIP_MAGIC, 4) != 0) {
        COS_LOG_E("Video: bad magic %02x%02x%02x%02x (want CLIP) @ %s",
                  hdr[0], hdr[1], hdr[2], hdr[3], path);
        cos_storage_file_close(fp);
        return false;
    }
    if (hdr[4] != CLIP_VERSION) {
        COS_LOG_E("Video: index version %u, device expects %u @ %s "
                  "(re-run video_optimize.py)",
                  hdr[4], (unsigned)CLIP_VERSION, path);
        cos_storage_file_close(fp);
        return false;
    }

    uint16_t w     = (uint16_t)(hdr[8]  | (hdr[9]  << 8));
    uint16_t h     = (uint16_t)(hdr[10] | (hdr[11] << 8));
    uint16_t fr    = (uint16_t)(hdr[12] | (hdr[13] << 8));
    uint16_t segf  = (uint16_t)(hdr[14] | (hdr[15] << 8));
    uint16_t segs  = (uint16_t)(hdr[16] | (hdr[17] << 8));
    uint32_t dur   = (uint32_t)hdr[20] | ((uint32_t)hdr[21] << 8) |
                     ((uint32_t)hdr[22] << 16) | ((uint32_t)hdr[23] << 24);

    if (w < 1 || w > CLIP_MAX_SIDE || h < 1 || h > CLIP_MAX_SIDE ||
        fr < 1 || segf < 1 || segf > 1024 || segs < 1 || segs > 4096 ||
        (uint32_t)segf * segs < fr) {
        COS_LOG_E("Video: index header out of range %ux%u fr=%u segf=%u segs=%u",
                  w, h, fr, segf, segs);
        cos_storage_file_close(fp);
        return false;
    }

    p->w = w;
    p->h = h;
    p->frames = fr;
    p->seg_frames = segf;
    p->segs = segs;
    p->frame_bytes = (uint32_t)w * h / 2;            /* 4bpp */

    uint32_t tbl = (uint32_t)segs * CLIP_ENT_SIZE;
    uint8_t *raw = (uint8_t *)cos_malloc(tbl);
    if (!raw || cos_storage_file_read(fp, raw, tbl) != (ssize_t)tbl) {
        COS_LOG_E("Video: index table read FAIL (%u segs)", segs);
        cos_free(raw);
        cos_storage_file_close(fp);
        return false;
    }
    cos_storage_file_close(fp);

    p->ent_off    = (uint32_t *)cos_malloc((size_t)segs * sizeof(uint32_t));
    p->ent_bytes  = (uint32_t *)cos_malloc((size_t)segs * sizeof(uint32_t));
    p->ent_frames = (uint16_t *)cos_malloc((size_t)segs * sizeof(uint16_t));
    if (!p->ent_off || !p->ent_bytes || !p->ent_frames) {
        COS_LOG_E("Video: index arrays OOM");
        cos_free(raw);
        return false;
    }

    bool sane = true;
    for (int i = 0; i < segs; i++) {
        const uint8_t *e = raw + (size_t)i * CLIP_ENT_SIZE;
        uint32_t off = (uint32_t)e[0] | ((uint32_t)e[1] << 8) |
                       ((uint32_t)e[2] << 16) | ((uint32_t)e[3] << 24);
        uint32_t byt = (uint32_t)e[4] | ((uint32_t)e[5] << 8) |
                       ((uint32_t)e[6] << 16) | ((uint32_t)e[7] << 24);
        uint16_t frm = (uint16_t)(e[8] | (e[9] << 8));
        /* Two on-card layouts exist and both are accepted:
         *   A (current): [f0][f1]...[fn-1][palette]      = n*pix + 64
         *   A : [f0][f1]...[fn-1][palette]              = n*pix + 64
         *       (WRONG: one palette cannot describe n quantised frames)
         *   B : [f0][pal0][f1][pal1]...                  = n*(pix+64)
         *       (correct: every frame keeps its own palette)
         *
         * Layout A shipped briefly and painted 63 of every 64 frames with
         * another frame's colours, so it is no longer produced. It is still
         * recognised so an old package opens instead of being rejected, but
         * the decode path must use the matching stride either way. */
        uint32_t pix = p->frame_bytes;
        uint32_t pal = CLIP_PAL_COLORS * 4;
        uint32_t expect_a = (uint32_t)frm * pix + pal;
        uint32_t expect_b = (uint32_t)frm * (pix + pal);

        uint8_t layout;
        if (byt == expect_b)      layout = 1;
        else if (byt == expect_a) layout = 0;
        else {
            COS_LOG_E("Video: seg %d size %u != %u or %u (frames %u)",
                      i, (unsigned)byt, (unsigned)expect_b,
                      (unsigned)expect_a, frm);
            sane = false;
            break;
        }
        if (frm == 0 || frm > segf || off < CLIP_INDEX_HDR + tbl) {
            COS_LOG_E("Video: seg %d invalid off=%u frames=%u",
                      i, (unsigned)off, frm);
            sane = false;
            break;
        }
        if (i > 0 && layout != p->layout) {
            /* mixed layouts in one index would need per-segment strides;
             * reject rather than render garbage. Compare from segment 1 on:
             * segment 0 is what *defines* the layout. */
            COS_LOG_E("Video: seg %d layout %u != %u", i, layout, p->layout);
            sane = false;
            break;
        }
        p->layout = layout;
        p->ent_off[i] = off;
        p->ent_bytes[i] = byt;
        p->ent_frames[i] = frm;
    }
    cos_free(raw);
    if (!sane) return false;

    *out_frames = fr;
    *out_dur = dur;
    return true;
}

/* ------------------------------------------------------------------ */
/* Open / close                                                       */
/* ------------------------------------------------------------------ */

clip_player_t *clip_open(const char *video_path, clip_info_t *info)
{
    clip_info_t meta;
    if (!clip_probe(video_path, &meta)) {
        COS_LOG_W("Video: no clip package for %s",
                  video_path ? video_path : "?");
        return NULL;
    }
    /* One line that makes a rejection self-explanatory in the field: every
     * sanity check below compares against these numbers. */
    COS_LOG_I("Video: probe %s | meta fps=%u %ux%u frames=%u segf=%u segs=%u",
              meta.clip_dir, meta.fps, meta.w, meta.h,
              meta.frames, meta.seg_frames, meta.segs);

    clip_player_t *p = (clip_player_t *)cos_malloc_zeroed(sizeof(*p));
    if (!p) return NULL;
    p->cur = 0;
    p->want_seg = -1;
    p->load_slot = -1;
    p->load_seg = -1;
    p->load_next_seg = 0;
    p->slot_seg[0] = p->slot_seg[1] = -1;
    strncpy(p->clip_dir, meta.clip_dir, sizeof(p->clip_dir) - 1);
    p->fps = meta.fps ? meta.fps : 10;
    p->frame_ms = (uint32_t)(1000u / p->fps);
    if (p->frame_ms == 0) p->frame_ms = 1;

    uint16_t frames = 0;
    uint32_t dur = 0;
    if (!_read_index(p, &frames, &dur)) {
        _free_all(p);
        cos_free(p);
        return NULL;
    }
    if (p->w != meta.w || p->h != meta.h || frames != meta.frames) {
        COS_LOG_E("Video: meta/index disagree (%ux%u x%u vs %ux%u x%u)",
                  meta.w, meta.h, meta.frames, p->w, p->h, frames);
        _free_all(p);
        cos_free(p);
        return NULL;
    }

    /* both slots sized for the largest segment (last one may be shorter) */
    uint32_t need = 0;
    for (int i = 0; i < p->segs; i++) {
        if (p->ent_bytes[i] > need) need = p->ent_bytes[i];
    }
    for (int i = 0; i < 2; i++) {
        p->buf[i] = (uint8_t *)cos_malloc(need);
        if (!p->buf[i]) {
            COS_LOG_E("Video: seg buf%d malloc FAIL %u", i, (unsigned)need);
            _free_all(p);
            cos_free(p);
            return NULL;
        }
        p->buf_cap[i] = need;
        p->slot_len[i] = 0;
    }

    /* decoded-frame output buffer (RGB565, one frame) */
    p->rgb = (uint8_t *)cos_malloc((size_t)p->w * p->h * 2);
    if (!p->rgb) {
        COS_LOG_E("Video: rgb buf malloc FAIL (%ux%u)", p->w, p->h);
        _free_all(p);
        cos_free(p);
        return NULL;
    }
    p->rgb_frame = 0xFFFF;
    memset(&p->rgb_dsc, 0, sizeof(p->rgb_dsc));
    p->rgb_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    p->rgb_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
    p->rgb_dsc.header.w      = p->w;
    p->rgb_dsc.header.h      = p->h;
    p->rgb_dsc.header.stride = p->w * 2;
    p->rgb_dsc.data          = p->rgb;
    p->rgb_dsc.data_size     = (uint32_t)p->w * p->h * 2;

    COS_LOG_I("Video: opened %s (%ux%u, %u frames @%ufps, %u segs x%u, %ums)",
              meta.clip_dir, p->w, p->h, p->frames, p->fps,
              p->segs, p->seg_frames, (unsigned)dur);

    if (info) {
        *info = meta;
        info->w = p->w;
        info->h = p->h;
        info->frames = p->frames;
        info->seg_frames = p->seg_frames;
        info->segs = p->segs;
        info->dur_ms = dur ? dur : (uint32_t)p->frames * p->frame_ms;
    }
    return p;
}

void clip_close(clip_player_t *p)
{
    if (!p) return;
    _free_all(p);
    cos_free(p);
}

/* ------------------------------------------------------------------ */
/* Accessors                                                          */
/* ------------------------------------------------------------------ */

int      clip_frame_count(const clip_player_t *p) { return p ? p->frames : 0; }
uint32_t clip_frame_ms(const clip_player_t *p) { return p ? p->frame_ms : 40; }
uint16_t clip_frame_w(const clip_player_t *p) { return p ? p->w : 0; }
uint16_t clip_frame_h(const clip_player_t *p) { return p ? p->h : 0; }
uint32_t clip_duration_ms(const clip_player_t *p)
{
    return p ? (uint32_t)p->frames * p->frame_ms : 0;
}
const lv_color_t *clip_palette(const clip_player_t *p)
{
    return p ? p->pal[p->cur] : NULL;
}

bool clip_ready(const clip_player_t *p)
{
    if (!p || p->want_seg < 0) return false;
    return p->slot_seg[p->cur] == p->want_seg;
}

/* ------------------------------------------------------------------ */
/* Segment loading                                                    */
/* ------------------------------------------------------------------ */

/* Read the palette (last 64 bytes of a segment) into slot `s`. */
static void _load_palette(clip_player_t *p, int s, int seg, uint32_t len)
{
    char path[COS_FS_PATH_MAX + 32];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(path, sizeof(path), "%s/seg_%04d.bin", p->clip_dir, seg);
#pragma GCC diagnostic pop

    uint8_t pal[CLIP_PAL_COLORS * 4];
    /* Guard the subtraction: an unsigned underflow would seek to a huge
     * offset. (len is already validated against the frame count.) */
    if (len < sizeof(pal)) return;

    cos_file_t fp = cos_storage_file_open_read(path);
    if (fp == COS_FILE_INVALID) {
        COS_LOG_E("Video: seg palette open FAIL %s", path);
        return;
    }
    /* Both layouts end the segment with a palette, so the trailing 64 bytes
     * are valid in either case (layout 1 just repeats it per frame). */
    bool ok = cos_storage_file_seek(fp, len - (uint32_t)sizeof(pal)) == COS_OK &&
              cos_storage_file_read(fp, pal, sizeof(pal)) ==
              (ssize_t)sizeof(pal);
    cos_storage_file_close(fp);
    if (!ok) return;

    for (int i = 0; i < CLIP_PAL_COLORS; i++) {
        uint8_t r = pal[i * 4 + 0], g = pal[i * 4 + 1];
        uint8_t b = pal[i * 4 + 2];
        p->pal[s][i] = lv_color_make(r, g, b);
    }
}

/* Begin (or restart) loading segment `seg` into the non-current slot. */
static void _begin_load(clip_player_t *p, int seg)
{
    if (seg < 0 || seg >= p->segs) return;
    int s = 1 - p->cur;
    if (p->slot_seg[s] == seg) {          /* already resident: no work */
        p->load_slot = -1;
        return;
    }
    p->load_slot = s;
    p->load_seg = seg;
    p->load_done = 0;
    p->load_frames = p->ent_frames[seg];
    p->slot_seg[s] = -1;
}

/* Copy `n` frames worth of bytes from the segment file into the slot. */
static bool _load_chunk(clip_player_t *p, int n)
{
    if (p->load_slot < 0) return false;
    int s = p->load_slot, seg = p->load_seg;
    if (p->load_done >= p->load_frames) return false;

    uint32_t per = p->frame_bytes;
    uint32_t left_frames = p->load_frames - p->load_done;
    if ((uint32_t)n > left_frames) n = (int)left_frames;

    char path[COS_FS_PATH_MAX + 32];
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
    snprintf(path, sizeof(path), "%s/seg_%04d.bin", p->clip_dir, seg);
#pragma GCC diagnostic pop

    cos_file_t fp = cos_storage_file_open_read(path);
    if (fp == COS_FILE_INVALID) {
        COS_LOG_E("Video: seg open FAIL %s", path);
        return false;
    }

    /* Frame stride depends on the on-card layout (see _read_index):
     *   layout 1: [f][pal] per frame  -> i*(per+64); read pixels AND palette
     *   layout 0: pixels only         -> i*per, single palette at the end
     * The palette must be copied into the slot as well: decode reads it from
     * the frame, and leaving it behind would reintroduce the shared-palette
     * colour bug. */
    const uint32_t pal_bytes = CLIP_PAL_COLORS * 4;
    const uint32_t stride  = per + (p->layout ? pal_bytes : 0);
    const uint32_t copy    = p->layout ? stride : per;   /* bytes per frame */

    uint32_t first = p->load_done;
    if ((size_t)first * stride + (size_t)n * copy > p->buf_cap[s]) {
        COS_LOG_E("Video: seg %d overflows slot (%u frames @%u > %u)",
                  seg, (unsigned)n, (unsigned)stride, (unsigned)p->buf_cap[s]);
        cos_storage_file_close(fp);
        return false;
    }

    /* ONE seek + ONE read for the whole chunk.
     *
     * The previous version seeked and read each frame separately: 8 syscalls
     * per 129 KB chunk, each triggering its own FAT cluster walk, measured at
     * ~11 MB/s (11.5 ms per chunk) which dominated the frame time. The frames
     * are contiguous in the segment file, so the whole range can be fetched in
     * a single transfer -- that is what FAT/SD do efficiently.
     *
     * Consecutive frames are laid out back to back at i*stride, so a single
     * read of n*copy bytes starting at first*stride lands every frame exactly
     * where clip_get_frame() expects it. */
    uint32_t src_off = first * stride;
    uint32_t want    = (uint32_t)n * copy;
    bool ok = true;
    if (cos_storage_file_seek(fp, src_off) != COS_OK ||
        cos_storage_file_read(fp, p->buf[s] + src_off, want) != (ssize_t)want) {
        COS_LOG_E("Video: seg %d bulk read FAIL (off=%u len=%u)",
                  seg, (unsigned)src_off, (unsigned)want);
        ok = false;
    }
    cos_storage_file_close(fp);
    if (!ok) return false;

    p->load_done += (uint32_t)n;
    /* bytes actually resident in the slot (pixels + per-frame palettes when
     * layout 1). Legacy layout 0 additionally needs its trailing palette, which
     * _load_palette fetches at completion. */
    p->slot_len[s] = p->load_done * copy;

    if (p->load_done >= p->load_frames) {
        if (!p->layout) {
            /* layout 0: the segment has exactly one palette, at its very end */
            _load_palette(p, s, seg, p->ent_bytes[seg]);
            p->slot_len[s] = p->ent_bytes[seg];
        }
        p->slot_seg[s] = seg;
        p->load_slot = -1;
        if (seg + 1 > p->load_next_seg) p->load_next_seg = seg + 1;
        return true;                     /* segment complete */
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Seek / tick                                                        */
/* ------------------------------------------------------------------ */

bool clip_seek(clip_player_t *p, int idx)
{
    if (!p) return false;
    if (idx < 0) idx = 0;
    if (idx >= (int)p->frames) idx = (int)p->frames - 1;

    int seg = idx / p->seg_frames;

    if (p->want_seg != seg) {
        p->want_seg = seg;
        if (p->slot_seg[p->cur] == seg) {
            p->load_slot = -1;           /* target is already resident */
        } else {
            /* a seek elsewhere invalidates whatever was being prefetched */
            _begin_load(p, seg);
        }
    }
    return p->slot_seg[p->cur] == seg;
}

bool clip_tick(clip_player_t *p, int want)
{
    if (!p) return false;
    bool redraw = false;

    int seg = want / p->seg_frames;
    if (seg < 0) seg = 0;
    if (seg >= p->segs) seg = p->segs - 1;

    /* target segment arrived: adopt it as the drawing slot */
    for (int s = 0; s < 2; s++) {
        if (p->slot_seg[s] == seg && s != p->cur) {
            p->cur = s;
            redraw = true;
        }
    }

    if (p->slot_seg[p->cur] != seg) {
        if (p->load_slot < 0 || p->load_seg != seg) _begin_load(p, seg);
        _load_chunk(p, CLIP_PREFETCH_CHUNK);
        return redraw;
    }

    /* current segment resident: keep the next one warm in the other slot */
    int next_seg = seg + 1;
    if (next_seg < p->segs) {
        if (p->load_slot < 0 && p->slot_seg[1 - p->cur] != next_seg) {
            _begin_load(p, next_seg);
        }
        if (p->load_slot >= 0 && p->load_seg == next_seg) {
            _load_chunk(p, CLIP_PREFETCH_CHUNK);
        }
    }
    return redraw;
}

/* ------------------------------------------------------------------ */
/* Frame decode: 4bpp indices -> RGB565                               */
/* ------------------------------------------------------------------ */

/* 4bpp: two indices per byte, high nibble first (LVGL convention). */
static inline uint8_t _index_at(const uint8_t *row, int x)
{
    uint8_t b = row[x >> 1];
    return (x & 1) ? (b & 0x0F) : (b >> 4);
}

/* Expand a 16-entry RGB888 palette into RGB565 lookup values.
 *
 * This reads the palette that belongs to THE FRAME BEING DRAWN, not pic->pal
 * (the segment's trailing palette). Sharing one palette across a segment was
 * the colour bug: median-cut adapts per frame, so index N means a different
 * colour in every frame, and 63 of 64 frames were painted with the wrong one.
 *
 * @param src  16 RGBA entries (r,g,b,a) as stored on the card
 * @param lut  receives 16 RGB565 values */
static void _build_lut_from(const uint8_t *src, uint16_t *lut)
{
    for (int i = 0; i < CLIP_PAL_COLORS; i++) {
        const uint8_t *e = src + i * 4;
        lut[i] = (uint16_t)(((e[0] & 0xF8) << 8) |
                            ((e[1] & 0xFC) << 3) |
                            (e[2] >> 3));
    }
}

#if COS_VIDEO_FPS_PROFILE
uint32_t g_clip_expand_us;      /* 纯 4bpp->RGB565 展开耗时(us),诊断用 */
#endif

const lv_image_dsc_t *clip_get_frame(clip_player_t *p, int frame_idx)
{
    if (!p || !p->rgb) return NULL;
    int s = p->cur;
    if (p->slot_seg[s] < 0) return NULL;

    if (frame_idx < 0) frame_idx = 0;
    if (frame_idx >= (int)p->frames) frame_idx = (int)p->frames - 1;

    /* same frame already decoded: reuse it (a redraw without a new frame) */
    if (p->rgb_frame == (uint16_t)frame_idx) return &p->rgb_dsc;

    /* locate the frame inside the resident segment (see _read_index for the
     * two on-card layouts) */
    uint32_t seg_first = (uint32_t)p->slot_seg[s] * p->seg_frames;
    if (frame_idx < (int)seg_first) return NULL;
    uint32_t local = (uint32_t)frame_idx - seg_first;

    const uint32_t pix = p->frame_bytes;
    const uint32_t pal_bytes = CLIP_PAL_COLORS * 4;
    /* layout 1: [pixels][palette] per frame; layout 0: pixels only, one
     * palette at the very end of the segment */
    const uint32_t stride_bytes = pix + (p->layout ? pal_bytes : 0);
    if ((size_t)local * stride_bytes + pix + (p->layout ? pal_bytes : 0) >
        p->buf_cap[s]) {
        return NULL;
    }
    const uint8_t *frame_base = p->buf[s] + (size_t)local * stride_bytes;

    uint16_t lut[CLIP_PAL_COLORS];
    if (p->layout) {
        /* this frame's own palette sits right after its pixels */
        _build_lut_from(frame_base + pix, lut);
    } else {
        /* legacy single-palette layout: the segment's trailing palette */
        uint32_t seg_first_byte = 0;   /* buf holds the segment from frame 0 */
        (void)seg_first_byte;
        _build_lut_from(p->buf[s] + p->slot_len[s] - pal_bytes, lut);
    }

    /* Expand 4bpp -> RGB565.
     *
     * Both the source segment and the destination frame live in PSRAM (the
     * allocator sends anything >= 8 KB there), and PSRAM is SPI-attached: the
     * cost is dominated by ACCESS COUNT, not bytes. Two 16-bit stores per
     * source byte measured ~356 ns/pixel, i.e. 11 ms per 240x134 frame.
     *
     * So widen the stores: each source byte yields 2 pixels = 32 bits, which
     * halves the number of write transactions, and 4 source bytes produce 8
     * pixels = 64 bits built in registers before a single store. The inner
     * loop is written so the compiler keeps the whole 32-bit word in a
     * register and emits one str per 2 source bytes. */
    const int32_t fw = p->w, fh = p->h;
    const int32_t src_stride = fw / 2;
    uint32_t *dst = (uint32_t *)(void *)p->rgb;
#if COS_VIDEO_FPS_PROFILE
    int64_t exp_t0 = esp_timer_get_time();
#endif

    for (int32_t y = 0; y < fh; y++) {
        const uint8_t *row = frame_base + (size_t)y * src_stride;
        uint32_t *out = dst + (size_t)y * (fw / 2);   /* fw/2 x 32-bit words */
        /* One source byte = 2 pixels = one 16-bit half-word (hi nibble is the
         * LEFT pixel). Pack two bytes into one 32-bit store, four bytes per
         * loop iteration to give the compiler room to schedule the loads. */
        for (int32_t i = 0; i < src_stride; i += 2) {
            uint32_t a = row[i];
            /* src_stride is even (fw is even) so i+1 is always in range, but
             * keep the guard for the odd-width safety case */
            uint32_t b = (i + 1 < src_stride) ? row[i + 1] : 0u;
            uint32_t w0 = (uint32_t)lut[a >> 4] | ((uint32_t)lut[a & 0x0F] << 16);
            uint32_t w1 = (uint32_t)lut[b >> 4] | ((uint32_t)lut[b & 0x0F] << 16);
            *out++ = w0;
            *out++ = w1;
        }
    }

#if COS_VIDEO_FPS_PROFILE
    g_clip_expand_us = (uint32_t)(esp_timer_get_time() - exp_t0);
#endif
    p->rgb_frame = (uint16_t)frame_idx;
    return &p->rgb_dsc;
}
