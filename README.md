# DOOM for Android

An Android port of DOOM using the Chocolate DOOM / doomgeneric engine, a Kotlin touch interface, and native rendering and audio backends. The code targets Android 10 and later on ARM64 and x86-64.

## Features

- A centered 4:3 game surface with touch controls in the sidebars on wide displays.
- A virtual movement stick, swipe turning, fire/use/strafe buttons, weapon selection, menu controls, and automap controls. Stick deflection controls movement speed continuously: small movements walk, full deflection runs, and releasing stops. There is no run toggle.
- Gamepad buttons and analog movement.
- Four rendering modes (cycled via the mode button in the top-right menu bar and persisted across launches):
  - **Mode 3 (`GL PBR`, default):** OpenGL ES 3.0 PBR hardware renderer with high-resolution albedo, normal, and packed ORM (AO/roughness/metallic/emissive) maps.
  - **Modes 0–2 (`CLASSIC`, `HD TEX`, `HD 2X`):** Software fallback modes presented over EGL — base 640x400 framebuffer, 4x palette/edge texture enlargement, or texture enlargement plus a 2x edge-directed frame filter (1280x800) with fixed-strength sharpening.
- Bundled AI-generated + PBR texture pack in `app/src/main/assets/texpacks/`.
- Custom ZIP texture pack import: long-press the render mode button in the menu bar to import a `.zip` pack (`walls/`, `flats/`, or `sprites/` at the archive root or under a single top-level directory) or revert to the bundled AI pack. Imports are staged with Zip Slip checks, extension allow-listing (`.png`, `.jpg`, `.jpeg`, `.webp`, `.json`, `.txt`), a 5,000-entry cap, and a 256 MiB uncompressed size limit.
- Optional font highlighting and shadows when filtering is enabled.
- AAudio stereo output, up to 16 sound-effect channels, and a custom MUS music synthesizer. The synthesizer approximates instruments; it does not emulate an OPL chip.
- Haptic effects with a vibration fallback on devices without the required composition primitives.
- Bundled DOOM shareware data, a base-game IWAD selector/importer, and recovery/export tools for saves quarantined by earlier versions. Add-on PWAD loading is not supported by the importer.
- The engine retains its 35 Hz simulation loop. Rendering and audio performance depend on the device.

## Building

Use JDK 17 and an Android SDK installation. Set `ANDROID_HOME` or create an untracked `local.properties` with `sdk.dir` pointing to the SDK.

The project uses Android Gradle Plugin 8.5.2, Gradle 8.7, SDK 35, NDK 27.0.12077973, and CMake 3.22.1. Gradle may download missing SDK components when the SDK is writable and its licenses are accepted.

```bash
./gradlew assembleDebug
```

The debug APK is written to `app/build/outputs/apk/debug/app-debug.apk`.

## Texture pack tools

Offline scripts in `tools/` generate HD + PBR texture packs from a DOOM IWAD and AI-upscaled hero textures:

- `tools/extract_wad_textures.py`: extracts wall textures, flats, 4x nearest-neighbor AI reference images, and `manifest.json` from an IWAD.
- `tools/build_texpack.py`: builds packed `walls/` and `flats/` albedo, tangent-space normal (`_n.png`), and ORM (`_orm.png`) textures plus `pack_manifest.json`.

## Licenses and attribution

Licensed under GPL-2.0. See [LICENSE](LICENSE) and [NOTICE.md](NOTICE.md) for licensing, trademark, and attribution details.

## Host regression checks

On Linux with a C++17 compiler and Bash:

```bash
./tests/native/run.sh
```

This runs MUS parser, analog movement, and menu shortcut regressions with undefined-behavior sanitization. The tests use inert Android/AAudio headers and do not test audio-device behavior or replace an Android build.
