PUT YOUR CANTO MK6 ALBUM PHOTOS HERE, USE COMMAND TO PREPROCESS PNG OR JPEG:
python3.11 scripts/album_optimize.py --input <IN> --output <OUT>

PUT <OUT> DIRECTLY TO /sdcard/album/

ALLOW FLODER-WRAPPED

Sample images:
  example_red.jpg / example_blue.jpg  - solid-color 240x240 samples
  TIDY_LOCK                           - keeps the app from re-sorting the folder
  (the samples are pre-normalized with --no-tiles --no-thumb because a
   240px image has no HD zoom data; real photos should run the default
   flags to generate .thumb/ and .tiles/ assets)
