PUT YOUR CANTO MK6 VIDEOS HERE, USE COMMAND TO PREPROCESS MP4 / MOV / MKV / AVI / WEBM:
python3.11 scripts/video_optimize.py --input <IN> --output <OUT>

THEN COPY <OUT>/videos ONTO /sdcard/videos/

WHAT THE SCRIPT DOES
  - keeps 10 fps (the panel is tuned for it)
  - drops the audio track entirely (-an): the device has no speaker
  - does NOT copy the source video, only the pre-encoded clip package
  - downscales to 240px long edge by default (240/200/160/128/96 ladder)
  - quantises each segment to its OWN 16-colour palette, 4bpp
    => ~16 KB per 240x135 frame = ~0.16 MB/s  (3 min ~ 30 MB)

OUTPUT LAYOUT (only the hidden package, nothing else)
  videos/.clip/<name>/index.bin     24B header + 16B per segment
  videos/.clip/<name>/seg_0000.bin  4bpp pixels + 16-colour palette
  videos/.clip/<name>/seg_0001.bin  ...
  videos/.clip/<name>/meta.txt      "fps w h frames seg_frames segs dur_ms"
  videos/manifest.json              what was produced

The app hides dot-entries, so .clip never shows up in the file manager.
A folder without a valid .clip package is not listed: run the script first.

HOW PLAYBACK WORKS
  The clip is split into segments. The device keeps exactly TWO resident
  (one being drawn, one prefetched), so memory use is ~2-4 MB no matter how
  long the video is, and SD reads stay sequential. Seeking jumps segments;
  playback resumes as soon as the target segment is loaded.

HANDY OPTIONS
  --rotate 90          portrait phone clip -> fills the round panel
  --start 5 --end 65   keep only 5s..65s
  --scale 160          smaller/lighter (3 min ~ 13 MB)
  --dry-run            report sizes only, write nothing
  --clean              delete the output videos/ folder first

FOLDER-WRAPPED INPUT IS ALLOWED.

IMPORTANT: videos/ HOLDS NOTHING BUT THE HIDDEN .clip/ FOLDER.
There are no .mp4 files on the card at all -- do not be alarmed.
The Video app lists the packages inside .clip/, and the FM shows them as
"<name>.mp4" with a right-side arrow to open them; a ".." row appears once
you are inside a sub-folder.
