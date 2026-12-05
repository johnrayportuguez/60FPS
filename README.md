# 60FPS

Real-time AI frame interpolation for any video player window, on macOS 10.15+ and Windows 10+.
It captures the player's window, estimates motion with RIFE v4.6 and shows smooth 60 fps output in a
click-through overlay on top of the player. Design and measurements: [docs/benchmarks.md](docs/benchmarks.md).

## Status

- ✅ macOS prototype (`sixtyfps_mac`): ScreenCaptureKit capture → Core ML motion (once per source
  frame, ~17 ms at 480×288 on M1) → Metal warp/blend → overlay at the display rate, paced on a smooth timeline.
  Verified: 24 fps clip → 60 distinct frames/s with even motion steps.
- ⚠️ Catalina fallback capture (`--legacy-capture`, CGWindowListCreateImage) compiles and runs, but macOS 15
  returns stale images from that API, so it must be tested on a real 10.15–12.2 machine. Interpolation on
  10.15–11 still needs the ncnn motion path (Core ML mlprogram needs macOS 12).
- ✅ Menu-bar app `60FPS.app` (Qt 5.15): window picker, interpolation toggle (menu or ⌃⌥F from anywhere),
  motion-quality presets, live status (source → output fps, motion time), settings remembered.
- ✅ Unsigned universal Mac installer (Intel + Apple Silicon, macOS 10.15+): `tools/package_mac.sh` →
  `dist/60FPS-<version>-mac-universal.dmg` (see below).
- 🧪 Windows 10 1903+ / 11 (x64): Windows.Graphics.Capture → ncnn/Vulkan RIFE motion → Direct3D 11 warp/blend in a
  click-through overlay kept directly above the player. Built and packaged by GitHub Actions
  (`60FPS-<version>-Setup.exe` + portable zip). **Not yet tested on a real Windows PC.**
- Not started: signed/notarized Mac release, signed Windows installer.

## Build (macOS)

Dependencies are described in [third_party/README.md](third_party/README.md).

```bash
brew install qt@5   # dev only: Homebrew's Qt runs on this Mac's macOS; release builds need a 10.15-targeted Qt 5.15
cmake -S . -B build -DCMAKE_PREFIX_PATH=/opt/homebrew/opt/qt@5 && cmake --build build -j8
open build/60FPS.app
```

`60FPS.app` lives in the menu bar (the "60" badge). Choose **Choose Window…**, pick the player, and toggle with
**⌃⌥F**. The first launch asks for Screen Recording access. Unsigned dev builds may ask again after each rebuild,
because macOS ties the permission to the code signature.

## Mac installer (.dmg)

```bash
tools/build_qt_mac.sh                     # once: universal Qt 5.15 for 10.15+ -> third_party/qt5-mac
cmake -S . -B build-universal -DCMAKE_PREFIX_PATH=$PWD/third_party/qt5-mac "-DSIXTYFPS_APP_ARCHS=arm64;x86_64"
cmake --build build-universal --target SixtyFPS && tools/package_mac.sh
```

This makes `dist/60FPS-<version>-mac-universal.dmg`. Without `third_party/qt5-mac`, the script falls back to
`build/60FPS.app` with Homebrew's Qt, which only runs on this Mac's architecture and macOS. Open it and drag 60FPS into Applications. The app has an
ad-hoc signature only, so on first launch right-click it and choose **Open** (or allow it in System Settings ›
Privacy & Security). After that, grant Screen Recording.

Current limits:
- On macOS 10.15–11 the app runs but shows frames without interpolation until the ncnn motion path is added
  (the Core ML model needs macOS 12).
- A Gatekeeper-clean release needs `SIGN_ID="Developer ID Application: …"`, then notarization
  (`xcrun notarytool submit … --wait` and `xcrun stapler staple`).

## Windows installer

Every push builds the Windows app on GitHub Actions ([.github/workflows/windows.yml](.github/workflows/windows.yml)).
Download **60FPS-windows** from the run's Artifacts. It contains `60FPS-<version>-Setup.exe` (Inno Setup,
per-user install, no admin needed) and a portable zip.

To build it on a Windows PC, install Visual Studio 2022, Qt 5.15 (msvc2019_64) and Inno Setup 6. Unpack
`ncnn-20261020-windows-vs2022.zip`'s `x64` folder to `third_party/ncnn-win`, then follow the workflow's steps.

The app sits in the system tray. Pick **Choose Window…** and toggle interpolation with **Ctrl+Alt+F**. It needs a
GPU with a Vulkan driver (any current NVIDIA, AMD or Intel driver).
The installer isn't code-signed yet, so Windows SmartScreen will warn on first run. Choose **More info › Run anyway**.

## Command-line tool

Give the app that launches it (Terminal, or Claude) **Screen Recording** permission first.

```bash
build/sixtyfps_mac --list                 # find the player window
build/sixtyfps_mac --app "QuickTime"      # interpolate the largest QuickTime window
```

While it's running, type `i` + Enter to toggle interpolation on and off (A/B compare), and `q` + Enter to quit.
Options:
- `--window ID`
- `--flow 640x384|480x288`: motion resolution; the default is picked from the window size
- `--no-interp`: start in passthrough
- `--legacy-capture`
- `--capturable`: lets screenshots include the overlay
- `--dump DIR`: saves 12 output frames for inspection

The overlay hides itself whenever another window overlaps the player, the player is minimised, or it's on
another Space. It never paints over other apps.

## Regenerating the Core ML models

```bash
python3 -m venv tools/.venv && tools/.venv/bin/pip install torch==2.7.0 coremltools numpy pillow
tools/.venv/bin/python tools/ncnn2coreml.py models/rife-v4.6 --flow-only --size 640x360 --out models/coreml
```

## App icon

`assets/icon/` holds the icon: `icon_1024.png` (master), `60FPS.icns` (bundled into `60FPS.app`) and `60FPS.ico`
(for the Windows build). They're drawn from geometry by `tools/make_icon.py`; rerun it after changing the design.
