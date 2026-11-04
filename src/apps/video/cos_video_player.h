/**
 * @file cos_video_player.h
 * @brief Streamed 4bpp indexed video clip player for the 240x240 panel
 *
 * Package produced by scripts/video_optimize.py:
 *
 *   <dir>/.clip/<name>/index.bin    24B header + one entry per segment
 *   <dir>/.clip/<name>/seg_0000.bin 4bpp indexed pixels + 16-colour palette
 *   <dir>/.clip/<name>/seg_0001.bin ...
 *   <dir>/.clip/<name>/meta.txt     "fps w h frames seg_frames segs dur_ms"
 *
 * Why segmented instead of one big blob:
 *   A minutes-long clip at 10 fps is tens of MB. Keeping it in one file forces
 *   either a huge allocation or a seek-per-frame on the SD card. Segments are
 *   small (SEG_FRAMES frames), so the player holds exactly two of them: the one
 *   being displayed and the one being prefetched. Memory is constant no matter
 *   how long the video is, and SD reads stay sequential.
 *
 * Why 4bpp indexed instead of RGB565:
 *   240x135 at 4bpp is ~16 KB per frame vs ~65 KB. Each segment carries its OWN
 *   16-colour palette, so colour adapts to the segment's content instead of
 *   being fixed for the whole clip.
 *
 * Why the frames are not handed to LVGL as an image:
 *   LVGL's software blender only implements I1 among the indexed formats
 *   (I2/I4/I8 fall into `default:` and draw nothing). So the widget paints the
 *   index buffer itself is decoded into RGB565; see clip_get_frame().
 */
#ifndef COS_VIDEO_PLAYER_H
#define COS_VIDEO_PLAYER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "cos_storage_paths.h"          /* COS_FS_PATH_MAX */

/* Container format (keep in sync with scripts/video_optimize.py). */
#define CLIP_MAGIC          "CLIP"      /* index.bin magic, 4 bytes      */
#define CLIP_VERSION        2           /* v2 = segmented + 4bpp         */
#define CLIP_INDEX_HDR      24          /* header size of index.bin      */
#define CLIP_META_MAXLEN    96
#define CLIP_PAL_COLORS     16          /* 4bpp = 16 palette entries     */

/* Long-edge cap for a frame: one screen. */
#define CLIP_MAX_SIDE       240
/* Frames per segment. Bounded so two resident segments always fit in PSRAM:
 * 64 frames of 240x240 at 4bpp = 64 * 28.8 KB = 1.8 MB, x2 = 3.7 MB. */
#define CLIP_SEG_FRAMES     64
/* Frames fetched per clip_tick() call.
 *
 * _load_chunk() reads a chunk with ONE seek + ONE read (frames are contiguous
 * in the segment file), so the cost per call is dominated by fixed overhead,
 * not by bytes. Measured on the 240x134 clip: an 8-frame (129 KB) chunk took
 * 11.5 ms, i.e. ~11 MB/s -- slow because each frame used to be its own
 * seek+read. With one bulk transfer a bigger chunk is strictly cheaper per
 * byte, so fetch a quarter of the segment at a time; 4 calls fill a segment
 * while 64 frames still play, and each UI callback stays ~1 MB of contiguous
 * I/O instead of 129 KB of scattered I/O. */
#define CLIP_PREFETCH_CHUNK 16
/* Period of the loader timer. Must stay below the frame interval (100 ms at
 * 10 fps) so the next segment is usually complete before it is needed. */
#define CLIP_LOAD_TICK_MS   25

typedef struct
{
    char     path[COS_FS_PATH_MAX];     /* source video path (.mp4/...)  */
    char     clip_dir[COS_FS_PATH_MAX]; /* <video dir>/.clip/<name>      */
    uint16_t w, h;
    uint16_t frames;
    uint16_t seg_frames;                /* frames per segment            */
    uint16_t segs;
    uint8_t  fps;
    uint8_t  scale_px;                  /* long edge actually encoded    */
    uint32_t dur_ms;
} clip_info_t;

typedef struct clip_player clip_player_t;

/** Read meta.txt + index.bin header. True when a usable package exists. */
bool clip_probe(const char *video_path, clip_info_t *out);

/** Open for playback. Returns NULL when missing / corrupt / out of memory. */
clip_player_t *clip_open(const char *video_path, clip_info_t *info);

/** Release the player and both segment buffers. NULL is a no-op. */
void clip_close(clip_player_t *p);

int      clip_frame_count(const clip_player_t *p);
uint32_t clip_frame_ms(const clip_player_t *p);
uint32_t clip_duration_ms(const clip_player_t *p);
uint16_t clip_frame_w(const clip_player_t *p);
uint16_t clip_frame_h(const clip_player_t *p);

/**
 * @brief Make frame `idx` the current frame.
 * Starts the async load if the frame is in a segment that is not resident.
 * @return true when the frame is ready to draw immediately.
 */
bool clip_seek(clip_player_t *p, int idx);

/**
 * @brief Advance the prefetch state machine.
 *
 * Call once per UI tick. Loads at most CLIP_PREFETCH_CHUNK frames of the next
 * segment per call, and adopts the newly loaded segment once complete.
 *
 * @param want  index of the next frame that will be shown
 * @return true when the resident frames changed (caller should redraw)
 */
bool clip_tick(clip_player_t *p, int want);

/**
 * @brief Decode frame `frame_idx` into RGB565 and get a descriptor for it.
 *
 * The 4bpp indices + segment palette are expanded into an RGB565 buffer
 * (pure memory work, ~1-2 ms), and the returned descriptor is handed to
 * lv_image_set_src().
 *
 * Painting thousands of lv_draw_rects per frame (one per 2x2 index block)
 * saturated the draw list and made playback stutter; a straight RGB565 blit
 * through the image pipeline is what the display path is optimised for.
 *
 * @param p         player
 * @param frame_idx which frame to decode
 * @return image descriptor (valid until the next call), or NULL while the
 *         frame's segment is not resident yet.
 */
const lv_image_dsc_t *clip_get_frame(clip_player_t *p, int frame_idx);

/** Palette of the resident segment, for the caller's own use. */
const lv_color_t *clip_palette(const clip_player_t *p);

/** True when the wanted frame's segment is loaded and drawable. */
bool clip_ready(const clip_player_t *p);

#ifdef __cplusplus
}
#endif

#endif /* COS_VIDEO_PLAYER_H */
