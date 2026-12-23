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

## Installation Guide (Using Releases)

### 1. Generate `sh2_recomp.so` on your PC
1. Download **`SH2-Bin-Generator-Windows-v*.zip`**, **`SH2-Bin-Generator-macOS-v*.zip`**, or **`SH2-Bin-Generator-Linux-v*.zip`** from the [Releases page](https://github.com/brandondiazespinoza/sh2-nx-for-r36-linux-ARM64/releases) and extract it.
2. Run the launcher for your OS:
   - **Windows:** double-click `Generar_SH2_BIN.bat`
   - **macOS:** double-click `Generate_SH2_BIN.command` (or run `./generate_sh2_bin.sh` in Terminal)
   - **Linux:** run `chmod +x generate_sh2_bin.sh && ./generate_sh2_bin.sh`
   *(First run automatically downloads portable Zig 0.15.2 and Capstone into your user cache.)*
3. Select your legal Enhanced Edition **`sh2pc.exe`** when prompted.
4. Once compilation finishes:
   - `GAME_FILE/sh2_recomp.so` is created.
   - `GAME_FILE/otsmod/` (3rd-person camera map fixes) is downloaded automatically (if your system lacks `.rar` extraction, the script prints the link to copy them manually).
   - You can optionally pick Enhanced Edition **Language Packs** (`es_es`, `pt_br`, `pl`, `uk`, `zh_cn`), saved to `GAME_FILE/game/lang/`.

### 2. Install the Port on your SD Card
1. Download **`SilentHill2-r36s-release-v*.zip`** from [Releases](https://github.com/brandondiazespinoza/sh2-nx-for-r36-linux-ARM64/releases) and extract it.
2. Copy `Silent Hill 2.sh` and the `SilentHill2/` folder into your handheld's `ports/` directory:
   - **R36S (ArkOS / dArkOS):** `/roms/ports/` (or `/ports/`)
   - **RG35XX Pro (Knulli / ArchR):** `/roms/ports/`
   - **muOS:** `Silent Hill 2.sh` in `ROMS/PORTS/` and `SilentHill2/` in `ports/`
3. Copy `GAME_FILE/sh2_recomp.so` into `ports/SilentHill2/sh2_recomp.so` (next to `sh2`).
4. *(Optional, for 3rd-person Camera Mod)* Copy `GAME_FILE/otsmod/` into `ports/SilentHill2/otsmod/`.

### 3. Copy Your Game Files
Copy from your PC installation into `ports/SilentHill2/game/`:
- **`sh2pc.exe`**
- **`data/`** (full folder)
- **`sh2e/`** (full folder, or **Lite**: keep only `sh2e/pic/etc/start0*`, `sh2e/menu/mc/savebg*`, `sh2e/sound/`, and `sh2e/font/`)
- *(Optional)* Copy `GAME_FILE/game/lang/` into `ports/SilentHill2/game/lang/` if you downloaded Language Packs.

Launch **Silent Hill 2** from **Ports**! Use **Check for Updates** in the main menu to update `sh2` in the future without recompiling `sh2_recomp.so`.

---

## Guía de Instalación (usando Releases)

### 1. Generar `sh2_recomp.so` en tu PC
1. Descarga **`SH2-Bin-Generator-Windows-v*.zip`**, **`SH2-Bin-Generator-macOS-v*.zip`** o **`SH2-Bin-Generator-Linux-v*.zip`** desde [Releases](https://github.com/brandondiazespinoza/sh2-nx-for-r36-linux-ARM64/releases) y descomprímelo.
2. Ejecuta el archivo según tu sistema:
   - **Windows:** doble clic en `Generar_SH2_BIN.bat`
   - **macOS:** doble clic en `Generate_SH2_BIN.command` (o `./generate_sh2_bin.sh` en Terminal)
   - **Linux:** `chmod +x generate_sh2_bin.sh && ./generate_sh2_bin.sh`
   *(La primera vez descarga automáticamente Zig 0.15.2 y Capstone en caché local).*
3. Selecciona tu **`sh2pc.exe`** (Enhanced Edition) cuando te lo pida.
4. Al terminar:
   - Se creará `GAME_FILE/sh2_recomp.so`.
   - Se descargará automáticamente `GAME_FILE/otsmod/` (arreglos de mapa para 3ª persona; si tu sistema no tiene extractor `.rar`, te mostrará el enlace para copiarlos manualmente).
   - Opcionalmente podrás elegir **Language Packs** (`es_es`, `pt_br`, `pl`, `uk`, `zh_cn`), que se guardan en `GAME_FILE/game/lang/`.

### 2. Instalar el Port en tu Tarjeta SD
1. Descarga **`SilentHill2-r36s-release-v*.zip`** desde [Releases](https://github.com/brandondiazespinoza/sh2-nx-for-r36-linux-ARM64/releases) y descomprímelo.
2. Copia `Silent Hill 2.sh` y la carpeta `SilentHill2/` dentro de `ports/` en tu consola:
   - **R36S (ArkOS / dArkOS):** `/roms/ports/` (o `/ports/`)
   - **RG35XX Pro (Knulli / ArchR):** `/roms/ports/`
   - **muOS:** `Silent Hill 2.sh` en `ROMS/PORTS/` y `SilentHill2/` en `ports/`
3. Copia `GAME_FILE/sh2_recomp.so` dentro de `ports/SilentHill2/sh2_recomp.so` (junto a `sh2`).
4. *(Opcional, para el mod de 3ª persona)* Copia `GAME_FILE/otsmod/` dentro de `ports/SilentHill2/otsmod/`.

### 3. Copiar los Archivos del Juego
Copia desde tu PC hacia `ports/SilentHill2/game/`:
- **`sh2pc.exe`**
- **`data/`** (carpeta completa)
- **`sh2e/`** (carpeta completa, o **modo Lite**: deja solo `sh2e/pic/etc/start0*`, `sh2e/menu/mc/savebg*`, `sh2e/sound/` y `sh2e/font/`)
- *(Opcional)* Copia `GAME_FILE/game/lang/` dentro de `ports/SilentHill2/game/lang/` si descargaste paquetes de idioma.

Abre **Silent Hill 2** desde **Ports**. Para futuras actualizaciones solo usa **Check for Updates** en el menú principal sin volver a compilar `sh2_recomp.so`.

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
