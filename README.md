# Silent Hill 2: Enhanced Edition — PortMaster (ARM64)

Clean-room static recompilation port of **Silent Hill 2 PC (Enhanced Edition)** for Linux ARM64 handhelds (**R36S**, **RG35XX Pro**, ArkOS, dArkOS, Knulli, muOS).

> **Legal / Clean-Room Notice:** This repository contains **zero** proprietary Konami binaries, recompiled game code, or game assets. Users must supply their own legal copy of `sh2pc.exe` (Enhanced Edition) and game data.

---

## Updatable Split Architecture (`sh2` + `sh2_recomp.so`)

This port separates the open-source host engine from the user-generated recompiled game module:
- **`sh2`** (~2.8 MB, open-source): Host runtime, SDL2/OpenGL ES 2.0 renderer, audio mixer, controller mapping, and Enhanced Edition overrides. Included in Releases.
- **`sh2_recomp.so`** (~12 MB, user-generated): Generated **once** on your PC from your own `sh2pc.exe` using `SH2-Bin-Generator`.

Because they are split, **future port updates only replace `sh2` on your console** — you never have to recompile `sh2pc.exe` again.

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
- `release/` — PortMaster launcher (`Silent Hill 2.sh`), `Cover.png`, `port.json`, `env.txt`, `README.txt`
