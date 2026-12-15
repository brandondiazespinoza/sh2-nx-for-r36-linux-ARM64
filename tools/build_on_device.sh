#!/bin/sh
# Self-contained on-device builder for 1 GB RAM ARM64 consoles (R36S / RG35XX).
# Runs tools/regen.sh first (with full RAM free), then extracts Zig onto disk
# (not /tmp tmpfs) if gcc/clang is absent, compiles one file at a time (-j1),
# links against libsh2_engine.a -> sh2.bin, and deletes temporary files.
set -eu
export PATH="/sbin:/usr/sbin:$PATH"

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
GAME_DIR="${SH2_GAME_DIR:-$ROOT/game}"
LIB_ENGINE="${SH2_ENGINE_LIB:-$ROOT/build/libsh2_engine.a}"
OUT_BIN="${SH2_OUT_BIN:-$ROOT/sh2.bin}"
GEN_DIR="$ROOT/src/recomp/gen"
OBJ_DIR="$ROOT/build/obj-device"
LIB_DIR="${SH2_LIB_DIR:-$ROOT/lib}"
ZIG_TAR="$ROOT/tools/zig-aarch64-linux.tar.xz"
ZIG_WORK=""
ZIG_CACHE="$ROOT/build/zig-cache"
SWAP_FILE="$ROOT/build/swapfile.tmp"
SWAP_ON=0
LOOP_DEV=""
LOSETUP_CMD=""
UI_PID=""

cleanup_all() {
    if [ -n "$UI_PID" ]; then
        kill "$UI_PID" 2>/dev/null || true
        wait "$UI_PID" 2>/dev/null || true
        UI_PID=""
    fi
    if [ "$SWAP_ON" = "1" ]; then
        swapoff "$SWAP_FILE" 2>/dev/null || true
        SWAP_ON=0
    elif [ "$SWAP_ON" = "2" ] && [ -n "$LOOP_DEV" ]; then
        swapoff "$LOOP_DEV" 2>/dev/null || true
        [ -n "$LOSETUP_CMD" ] && $LOSETUP_CMD -d "$LOOP_DEV" 2>/dev/null || true
        SWAP_ON=0
        LOOP_DEV=""
    elif [ "$SWAP_ON" = "3" ]; then
        swapoff /dev/zram0 2>/dev/null || true
        echo 1 > /sys/block/zram0/reset 2>/dev/null || true
        SWAP_ON=0
    fi
    rm -f "$SWAP_FILE"
}
trap cleanup_all EXIT INT TERM

# Clean any leftover /tmp/sh2-zig-* from interrupted runs so tmpfs RAM is free
rm -rf /tmp/sh2-zig-* /tmp/zig-cache 2>/dev/null || true

if [ ! -f "$GAME_DIR/sh2pc.exe" ]; then
    echo "ERROR: $GAME_DIR/sh2pc.exe not found." >&2
    exit 1
fi
if [ ! -f "$LIB_ENGINE" ]; then
    echo "ERROR: precompiled $LIB_ENGINE not found." >&2
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 is required on the device." >&2
    exit 1
fi

if [ -d "$ROOT/tools/pydeps" ]; then
    export PYTHONPATH="$ROOT/tools/pydeps${PYTHONPATH:+:$PYTHONPATH}"
fi

mkdir -p "$OBJ_DIR" "$GEN_DIR"

# Show an on-screen progress window via SDL2 while compiling (non-fatal if headless)
if [ -f "$ROOT/tools/progress_ui.py" ]; then
    python3 "$ROOT/tools/progress_ui.py" "$ROOT/log.txt" "$OBJ_DIR" "$GEN_DIR" >"$ROOT/build/ui.log" 2>&1 &
    UI_PID=$!
fi

# Enable a temporary 1280 MB swap file so disasm/compilation don't OOM on 1 GB RAM devices
swapoff "$SWAP_FILE" 2>/dev/null || true
rm -f "$SWAP_FILE"
if command -v mkswap >/dev/null 2>&1 && command -v swapon >/dev/null 2>&1; then
    FREE_MB=$(df -m "$ROOT/build" 2>/dev/null | awk 'NR==2 {print $4}')
    if [ -z "$FREE_MB" ] || [ "$FREE_MB" -ge 1600 ]; then
        echo "[0/3] Creating temporary 1280 MB swap file..."
        if dd if=/dev/zero of="$SWAP_FILE" bs=1M count=1280 2>/dev/null; then
            chmod 600 "$SWAP_FILE"
            if mkswap "$SWAP_FILE" >/dev/null 2>&1 && swapon "$SWAP_FILE" 2>/dev/null; then
                SWAP_ON=1
                echo "Temporary swap enabled."
            else
                if command -v losetup >/dev/null 2>&1; then
                    LOSETUP_CMD="losetup"
                elif command -v busybox >/dev/null 2>&1 && busybox losetup --help >/dev/null 2>&1; then
                    LOSETUP_CMD="busybox losetup"
                fi
                if [ -n "$LOSETUP_CMD" ]; then
                    LOOP_DEV=$($LOSETUP_CMD -f 2>/dev/null || true)
                    if [ -n "$LOOP_DEV" ] && $LOSETUP_CMD "$LOOP_DEV" "$SWAP_FILE" 2>/dev/null && mkswap "$LOOP_DEV" >/dev/null 2>&1 && swapon "$LOOP_DEV" 2>/dev/null; then
                        SWAP_ON=2
                        echo "Temporary swap enabled via $LOOP_DEV."
                    else
                        [ -n "$LOOP_DEV" ] && $LOSETUP_CMD -d "$LOOP_DEV" 2>/dev/null || true
                        LOOP_DEV=""
                    fi
                fi
                if [ "$SWAP_ON" = "0" ]; then
                    rm -f "$SWAP_FILE"
                    if [ -w /sys/block/zram0/disksize ] && ! grep -q zram0 /proc/swaps 2>/dev/null; then
                        echo 805306368 > /sys/block/zram0/disksize 2>/dev/null || true
                        if mkswap /dev/zram0 >/dev/null 2>&1 && swapon /dev/zram0 2>/dev/null; then
                            SWAP_ON=3
                            echo "Temporary zram swap (768 MB) enabled."
                        else
                            echo 1 > /sys/block/zram0/reset 2>/dev/null || true
                            echo "Warning: swap and zram failed; continuing without extra swap."
                        fi
                    else
                        echo "Warning: swapon failed (filesystem may not support swap); continuing without swap."
                    fi
                fi
            fi
        else
            echo "Warning: could not allocate swap file; continuing without swap."
            rm -f "$SWAP_FILE"
        fi
    else
        echo "Warning: only ${FREE_MB} MB free; skipping temporary swap."
    fi
fi

echo "[1/3] Generating recompiled C sources from sh2pc.exe..."
(cd "$ROOT" && sh tools/regen.sh)

CC="${CC:-}"
CC_TARGET=""
if [ -z "$CC" ]; then
    if command -v gcc >/dev/null 2>&1; then
        CC=gcc
    elif command -v clang >/dev/null 2>&1; then
        CC=clang
    elif [ -f "$ZIG_TAR" ]; then
        ZIG_WORK="$ROOT/build/zig-tmp"
        mkdir -p "$ZIG_WORK" "$ZIG_CACHE"
        echo "[2/3] Extracting portable Zig ARM64 compiler to disk..."
        tar -xJf "$ZIG_TAR" -C "$ZIG_WORK" --strip-components=1
        chmod +x "$ZIG_WORK/zig" 2>/dev/null || true
        if ! "$ZIG_WORK/zig" version >/dev/null 2>&1; then
            echo "  SD mount is noexec; falling back to /tmp/sh2-zig..."
            rm -rf "$ZIG_WORK"
            ZIG_WORK="/tmp/sh2-zig-$$"
            mkdir -p "$ZIG_WORK"
            tar -xJf "$ZIG_TAR" -C "$ZIG_WORK" --strip-components=1
            chmod +x "$ZIG_WORK/zig"
        fi
        export ZIG_GLOBAL_CACHE_DIR="$ZIG_CACHE"
        export ZIG_LOCAL_CACHE_DIR="$ZIG_CACHE"
        CC="$ZIG_WORK/zig cc"
        CC_TARGET="-target aarch64-linux-gnu"
    else
        echo "ERROR: gcc, clang, or $ZIG_TAR is required." >&2
        exit 1
    fi
fi

echo "[2/3] Compiling generated chunks sequentially (-j1 for 1 GB RAM)..."
CFLAGS="$CC_TARGET -std=gnu11 -O2 -mcpu=cortex_a35 -fno-math-errno -fwrapv -fno-strict-aliasing \
 -include stdbool.h -DRECOMP_NO_ICALL_TRACE -DSH2_LINUX -DSH2_GLES \
 -I$ROOT/src -I$ROOT/src/runtime -I$GEN_DIR \
 -I$ROOT/third_party/xboxrecomp/templates/runtime"

OBJS=""
for src in "$GEN_DIR"/recomp_*.c; do
    [ -f "$src" ] || continue
    base=$(basename "$src" .c)
    obj="$OBJ_DIR/$base.o"
    echo "  CC $base.c"
    $CC $CFLAGS -c "$src" -o "$obj"
    OBJS="$OBJS $obj"
done

echo "[3/3] Linking $OUT_BIN against libsh2_engine.a..."
SDL_LINK=""
for cand in /usr/lib/libSDL2-2.0.so.0 /usr/lib/aarch64-linux-gnu/libSDL2-2.0.so.0 /usr/lib/libSDL2.so; do
    if [ -f "$cand" ]; then SDL_LINK="$cand"; break; fi
done

$CC $CC_TARGET -O2 -mcpu=cortex_a35 $OBJS "$LIB_ENGINE" -o "$OUT_BIN" \
    "$LIB_DIR/libavformat.so.60" \
    "$LIB_DIR/libavcodec.so.60" \
    "$LIB_DIR/libswscale.so.7" \
    "$LIB_DIR/libswresample.so.4" \
    "$LIB_DIR/libavutil.so.58" \
    $SDL_LINK \
    -Wl,--no-gc-sections -Wl,--allow-shlib-undefined -Wl,-rpath,'$ORIGIN/lib' \
    -lm -lpthread -ldl

chmod +x "$OUT_BIN"

echo "Cleaning temporary compiler, source, and object files..."
rm -rf "$GEN_DIR"/recomp_*.c "$GEN_DIR"/recomp_dispatch.c "$GEN_DIR"/recomp_stubs_unresolved.c \
       "$GEN_DIR"/recomp_funcs.h "$GEN_DIR"/recomp_types.h \
       "$OBJ_DIR" "$ZIG_CACHE" "$ROOT/build/disasm" "$ROOT/build/func_id" "$ROOT/build/abi" "$ROOT/build/recomp" \
       "$ROOT/build/sh2pc_ee.exe" "$ROOT/build/sh2pc.xbe" "$ROOT/build"/*.json "$ROOT/build"/*.log \
       "$ZIG_TAR" "$ROOT/tools/pydeps" "$LIB_ENGINE"
[ -n "$ZIG_WORK" ] && rm -rf "$ZIG_WORK"

echo "Done: $OUT_BIN"
