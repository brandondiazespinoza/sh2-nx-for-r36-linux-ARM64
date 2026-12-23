# Silent Hill 2 — `sh2_recomp.so` Generator (PortMaster ARM64)

Cross-platform standalone tool (**Windows**, **macOS**, **Linux**) that generates the ARM64 `sh2_recomp.so` recompiled module from your own copy of Silent Hill 2 PC (`sh2pc.exe`, Enhanced Edition) and outputs it to:

```text
GAME_FILE/sh2_recomp.so
```

You only need to generate `sh2_recomp.so` **once**. Future port updates only replace the open-source `sh2` engine binary on your console. No game assets or proprietary Konami binaries are included in this repository.

---

## Quick Start / Uso Rápido

### Windows
1. Double-click **`Generar_SH2_BIN.bat`**.
2. Select your **`sh2pc.exe`** file in the file dialog.
3. Grab your generated library at **`GAME_FILE\sh2_recomp.so`**.
*(No need to install Python or Zig — portable tools are downloaded automatically on first run).*

### macOS
1. Double-click **`Generate_SH2_BIN.command`** (or run `./generate_sh2_bin.sh` in Terminal).
2. Select your **`sh2pc.exe`** file in the Finder dialog.
3. Grab your generated library at **`GAME_FILE/sh2_recomp.so`**.

### Linux
1. Run **`./generate_sh2_bin.sh`** (or `python3 builder/generate_bin.py /path/to/sh2pc.exe`).
2. Select your **`sh2pc.exe`** file.
3. Grab your generated library at **`GAME_FILE/sh2_recomp.so`**.

---

## Console Installation (PortMaster / R36S / RG35XX)
1. Copy `Silent Hill 2.sh` and the `SilentHill2/` folder from the PortMaster release package into your SD card's `ports/` directory.
2. Copy the generated **`GAME_FILE/sh2_recomp.so`** into `ports/SilentHill2/sh2_recomp.so`.
3. Copy your Silent Hill 2 PC game files (`sh2pc.exe`, `data/`, `sh2e/`, `sh2e.ini`, `language.ini`) into `ports/SilentHill2/game/`.
