# Silent Hill 2: Enhanced Edition — PortMaster (ARM64)

Clean-room static recompilation port of **Silent Hill 2 PC (Enhanced Edition)** for Linux ARM64 handhelds (**R36S**, **RG35XX Pro**, ArkOS, dArkOS, Knulli, muOS, ArchR).

### Credits / Créditos — `sh2-nx` by [cutarev](https://github.com/cutarev/sh2-nx/commits?author=cutarev)
This port is based on **[`sh2-nx`](https://github.com/cutarev/sh2-nx/commits?author=cutarev)** by **cutarev** — the original clean-room static recompilation of *Silent Hill 2 PC* for Nintendo Switch and Linux built on `xboxrecomp`, featuring a custom Win32/D3D8-to-OpenGL translation layer, SDL2 input, FFmpeg Bink playback, CRI ADX audio, and Enhanced Edition hooks. Without cutarev's foundational work, this ARM64 handheld port would not exist.

> **AI-Assisted Development / Desarrollo asistido por IA:** This Linux ARM64 PortMaster adaptation (including OpenGL ES 3.2 tuning, split `sh2` + `sh2_recomp.so` architecture, launcher, OTA updater, and camera/control additions) was created with the assistance of AI.
>
> **Legal / Clean-Room Notice:** This repository contains **zero** proprietary Konami binaries, recompiled game code, or game assets. Users must supply their own legal copy of `sh2pc.exe` (Enhanced Edition) and game data.

---

## Updatable Split Architecture (`sh2` + `sh2_recomp.so`)

This port separates the open-source host engine from the user-generated recompiled game module:
- **`sh2`** (~2.8 MB, open-source): Host runtime, SDL2/OpenGL ES 2.0 renderer, audio mixer, controller mapping, and Enhanced Edition overrides. Included in Releases.
- **`sh2_recomp.so`** (~12 MB, user-generated): Generated **once** on your PC from your own `sh2pc.exe` using `SH2-Bin-Generator`.

Because they are split, **future port updates only replace `sh2` on your console** — you never have to recompile `sh2pc.exe` again.

> **Upgrading from a pre-release version (`sh2.bin`):** If you previously installed a pre-release build where you had to generate a monolithic `sh2.bin`, you **must recompile your copy** using `SH2-Bin-Generator` (to generate `sh2_recomp.so`) and **delete the old `sh2.bin` executable** from `SilentHill2/`.
>
> **Actualización desde una versión de prelanzamiento (`sh2.bin`):** Si ya tenías instalada una versión anterior donde todavía se generaba `sh2.bin`, **es necesario volver a compilar tu copia** con `SH2-Bin-Generator` (para generar `sh2_recomp.so`) y **eliminar el viejo ejecutable `sh2.bin`** de `SilentHill2/`.

---

## Default Controls

- **D-Pad / Left Analog:** Move James
- **Right Analog:** Camera control
- **A:** Action / Interact / Confirm
- **B:** Cancel
- **X (Hold) + A:** Ready weapon + Attack
- **Y:** Flashlight On/Off
- **L1 / R1:** Strafe Left / Strafe Right
- **L2 / R2:** Quick Turn / Map (configurable)
- **SELECT:** Inventory / Status screen
- **START:** Pause
- **SELECT + R1:** Screenshot
- **SELECT + START:** Quit to PortMaster

External Bluetooth/USB controllers are automatically detected and hot-switched on input.

---

## Repository Layout

- `src/` — Open-source runtime (`win32`, `d3d8`, `game`, `runtime`, `recomp` dispatcher)
- `third_party/` — `xboxrecomp` toolchain templates and headers
- `tools/` — Clean-room patcher, `pe2xbe`, `seeds.json`, `recomp_hunks.json`, `engine_subs.json`
- `SH2-Bin-Generator/` — Cross-platform (Windows / macOS / Linux) `sh2_recomp.so` generator
- `release/` — PortMaster launcher (`Silent Hill 2.sh`), `Cover.png`, `port.json`, `env.txt`, `README.txt`, and `SilentHill2/lib/` (FFmpeg shared libraries, see below)
- `CMakeLists.txt`, `Makefile`, `tools/build_host.py` — build the host `sh2`

---

## Building the host (`sh2`)

The host does **not** need `src/recomp/gen/`; it links against the generated `sh2_recomp.so` (`DT_NEEDED` + `RUNPATH $ORIGIN`, no `dlopen`) and exports its engine symbols (`-rdynamic`).

```sh
# zig in PATH (or ZIG=/path/to/zig), or aarch64-linux-gnu-gcc/g++
make RECOMP_SO=/path/to/sh2_recomp.so SYSROOT=/path/to/aarch64-sysroot
# or: python3 tools/build_host.py --recomp-so /path/to/sh2_recomp.so --sysroot ... --include ... --libdir ...
# output: build/sh2  (checked at the end: NEEDED sh2_recomp.so, RUNPATH $ORIGIN)
```

Without `--recomp-so` a link-only **stub** is used (the result will not run). CMake alternative: `cmake -S . -B build -DSH2_RECOMP_SO=/path/to/sh2_recomp.so`.
Cross-building needs the aarch64 headers/libs of SDL2 and FFmpeg (`--sysroot`, `--include`, `--libdir`).

---

## Bundled third-party libraries (LGPL)

`release/SilentHill2/lib/` ships unmodified FFmpeg shared libraries (`libavcodec.so.60`, `libavformat.so.60`, `libavutil.so.58`, `libswresample.so.4`, `libswscale.so.7`), licensed under the **LGPL v2.1+** (https://ffmpeg.org/legal.html). They are dynamically linked and can be replaced by any compatible build. They are bundled because handheld firmwares such as Knulli do not provide them. FFmpeg source: https://ffmpeg.org/download.html. See `release/SilentHill2/lib/NOTICE-LGPL.txt`.
