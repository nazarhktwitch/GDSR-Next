# GDSR-Next

Record Geometry Dash without leaving the game.

GDSR-Next is a fork of [GDSR Studio](https://github.com/Reviusion/GDSR-Studio) by Reviusion, maintained with upstream support. Press F8 in-game to open a panel.

## What it does

- Live preview - see what's being recorded
- Video recording - H.264 (software x264 or hardware NVENC / AMF / QSV) or MJPEG
- Three audio tracks - game, mic, and game+mic mixed, saved as separate MP4 tracks
- Audio mixer - separate desktop and mic channels with gain, mute, and peak meters
- Performance presets - Potato / Low / Balanced / Quality
- Custom FPS, resolution, bitrate, rate control, and audio sync offset
- Smooth recording - capture runs off GD's render thread; borrow-FPS pacing keeps the game steady

## Installation

You need [Geode](https://geode-sdk.org) for Geometry Dash 2.2091 on Windows.

1. Download `gdsr-next.geode` from the [Releases](https://github.com/nazarhktwitch/GDSR-Next/releases) page
2. Drop it into `GAMEPATH\GeometryDash\geode\mods\`
3. Launch GD - the mod loads automatically

Press **F8** to open the studio.

### Hotkeys

| Key | Action      |
|-----|-------------|
| F8  | Toggle menu |
| F11 | Fullscreen  |

## Building from source

Requirements:
- Windows 10/11
- Visual Studio 2022 Build Tools
- CMake 3.21+
- Geode SDK (`GEODE_SDK` env variable)
- ffmpeg.exe in `resources/`

The recommended way is the [Geode CLI](https://docs.geode-sdk.org):

```
geode build
```

Or build manually with CMake:

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config RelWithDebInfo --parallel 8
```

The built `.geode` package auto-installs into your running GD instance.

## License

[MIT](LICENSE)
