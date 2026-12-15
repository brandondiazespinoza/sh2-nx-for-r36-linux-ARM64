#!/bin/bash
# Silent Hill 2 -- PortMaster launcher (sh2-nx runtime, Linux ARM64)
# Supports Knulli, ArkOS, dArkOS, and muOS.

set -e
LAUNCHER_DIR="$(cd "$(dirname "$0")" && pwd)"

# PortMaster control.txt integration (required on muOS and helpful for SDL controller config)
XDG_DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
controlfolder=""
if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
elif [ -d "/roms/ports/PortMaster/" ]; then
  controlfolder="/roms/ports/PortMaster"
fi

if [ -n "$controlfolder" ] && [ -f "$controlfolder/control.txt" ]; then
  # Temporarily disable set -e while sourcing PortMaster helpers
  set +e
  source "$controlfolder/control.txt"
  [ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
  type get_controls >/dev/null 2>&1 && get_controls
  set -e
fi

# Locate the SilentHill2 data directory:
# 1) Next to the .sh script (Knulli / ArkOS / dArkOS)
# 2) In PortMaster's $directory/ports/SilentHill2 (muOS: /mnt/sdcard/ports or /mnt/mmc/ports)
# 3) Explicit muOS SD fallbacks
PORT_DIR=""
for cand in \
  "$LAUNCHER_DIR/SilentHill2" \
  "${directory:+/$directory/ports/SilentHill2}" \
  "/mnt/sdcard/ports/SilentHill2" \
  "/mnt/mmc/ports/SilentHill2" \
  "/roms/ports/SilentHill2"
do
  if [ -n "$cand" ] && [ -d "$cand" ]; then
    PORT_DIR="$cand"
    break
  fi
done

if [ -z "$PORT_DIR" ]; then
  echo "SilentHill2: folder not found next to script or in ports/SilentHill2"
  exit 1
fi

GAME_DIR="$PORT_DIR/game"
LOG="$PORT_DIR/log.txt"
BIN="$PORT_DIR/sh2"
RECOMP_SO="$PORT_DIR/sh2_recomp.so"
ENV_FILE="$PORT_DIR/env.txt"

if [ -n "${sdl_controllerconfig:-}" ] && [ -z "${SDL_GAMECONTROLLERCONFIG:-}" ]; then
  export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
fi

# env.txt: only SH2_* and SDL_* keys are honoured; keys must start at column 0.
if [ -f "$ENV_FILE" ]; then
  while IFS='=' read -r key value; do
    case "$key" in
      \#*|"") continue ;;
      SH2_*|SDL_*) export "$key=$value" ;;
      *) echo "env.txt: ignoring unknown key: $key" >> "$LOG" ;;
    esac
  done < "$ENV_FILE"
fi

# Bundled FFmpeg 6 libs + sh2_recomp.so directory
LIB_DIR="$PORT_DIR/lib"
if [ -d "$LIB_DIR" ]; then
  export LD_LIBRARY_PATH="$PORT_DIR:$LIB_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
else
  export LD_LIBRARY_PATH="$PORT_DIR${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
fi

# Never force wayland unless WAYLAND_DISPLAY exists
if [ -z "${SDL_VIDEODRIVER:-}" ] && [ -n "${WAYLAND_DISPLAY:-}" ]; then
  export SDL_VIDEODRIVER=wayland
fi

if [ ! -f "$GAME_DIR/sh2pc.exe" ]; then
  echo "SilentHill2: sh2pc.exe not found in $GAME_DIR" | tee -a "$LOG"
  echo "Copy your Enhanced Edition sh2pc.exe + data/ + sh2e/ there first." | tee -a "$LOG"
  exit 1
fi
if [ ! -f "$BIN" ]; then
  echo "SilentHill2: sh2 engine binary not found at $BIN" | tee -a "$LOG"
  echo "Re-extract the SilentHill2 release package." | tee -a "$LOG"
  exit 1
fi
if [ ! -f "$RECOMP_SO" ]; then
  echo "SilentHill2: sh2_recomp.so not found at $RECOMP_SO" | tee -a "$LOG"
  echo "Generate sh2_recomp.so on your PC first and place it at $RECOMP_SO." | tee -a "$LOG"
  exit 1
fi
if [ ! -x "$BIN" ]; then
  ${ESUDO:-} chmod 755 "$BIN" 2>/dev/null || chmod +x "$BIN" 2>/dev/null || true
fi
if [ ! -f "$GAME_DIR/sh2e.ini" ]; then
  echo "SilentHill2: warning -- no sh2e.ini in $GAME_DIR, using defaults" | tee -a "$LOG"
fi

cd "$PORT_DIR"
echo "=== Silent Hill 2 (sh2-nx) -- $(date) ===" >> "$LOG"
echo "port dir: $PORT_DIR" >> "$LOG"
echo "game dir: $GAME_DIR" >> "$LOG"
exec "$BIN" "$GAME_DIR" >> "$LOG" 2>&1
