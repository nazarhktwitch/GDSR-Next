# Changelog

## v1.0.0 - GDSR-Next

Fork of GDSR Studio (Reviusion/GDSR-Studio) for GD 2.2091, maintained with upstream support.

- Rebases on Geometry Dash 2.2091 and Geode 6.1.0
- Records to a temporary Matroska (.mkv) first, remuxed to MP4 on stop; keeps the .mkv if remux fails
- ffmpeg stderr logged per-recording for debugging
- Disk-space check before recording; encoder probing with x264 fallback
- Shared pixel buffers: repeated frames are pointer copies, not multi-MB memcpy
- Newest-frame polling fixes 1-5 tick stale frames at 120 fps
- Gentle ~16 ms borrow-FPS pacing instead of 500 ms stalls
- Mic volume slider fixed; font-size slider no longer rebuilds the glyph atlas
- Custom FPS, resolution, rate-control, bitrate, and audio-sync (ms) controls
- Encoder availability shown per-GPU; dynamic version from mod.json
- handleButton blocks only key press while the studio is visible (no stuck jumps)
- F11 fullscreen only while the studio is open; OS cursor forced visible over the studio
