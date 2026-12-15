#!/usr/bin/env python3
"""Minimal SDL2 progress screen for on-device Silent Hill 2 compilation.

Uses ctypes + libSDL2-2.0.so.0 with a built-in 5x7 bitmap font so it has zero
external dependencies (no pygame, no SDL_ttf) and exits cleanly on SIGTERM.
"""

import ctypes
import ctypes.util
import glob
import os
import signal
import sys
import time

# 5x7 bitmap font (each glyph is 7 rows of 5-bit integers, MSB = left pixel)
FONT_5X7 = {
    " ": (0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00),
    "A": (0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "B": (0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E),
    "C": (0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E),
    "D": (0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E),
    "E": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F),
    "F": (0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10),
    "G": (0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F),
    "H": (0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11),
    "I": (0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "J": (0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C),
    "K": (0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11),
    "L": (0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F),
    "M": (0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11),
    "N": (0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11),
    "O": (0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "P": (0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10),
    "Q": (0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D),
    "R": (0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11),
    "S": (0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E),
    "T": (0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04),
    "U": (0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E),
    "V": (0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04),
    "W": (0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11),
    "X": (0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11),
    "Y": (0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04),
    "Z": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F),
    "0": (0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E),
    "1": (0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E),
    "2": (0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F),
    "3": (0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E),
    "4": (0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02),
    "5": (0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E),
    "6": (0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E),
    "7": (0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08),
    "8": (0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E),
    "9": (0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C),
    ".": (0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C),
    ",": (0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x08),
    ":": (0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00),
    "-": (0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00),
    "/": (0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10),
    "!": (0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04),
    "(": (0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02),
    ")": (0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08),
    "%": (0x19, 0x1A, 0x02, 0x04, 0x08, 0x0B, 0x13),
    "[": (0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E),
    "]": (0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E),
}


class SDLRect(ctypes.Structure):
    _fields_ = [
        ("x", ctypes.c_int),
        ("y", ctypes.c_int),
        ("w", ctypes.c_int),
        ("h", ctypes.c_int),
    ]


def load_sdl2():
    candidates = [
        "libSDL2-2.0.so.0",
        "libSDL2.so",
        ctypes.util.find_library("SDL2"),
    ]
    lib = None
    for name in candidates:
        if not name:
            continue
        try:
            lib = ctypes.CDLL(name)
            break
        except OSError:
            continue
    if lib is None:
        return None

    lib.SDL_Init.argtypes = [ctypes.c_uint32]
    lib.SDL_Init.restype = ctypes.c_int
    lib.SDL_CreateWindow.argtypes = [
        ctypes.c_char_p, ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int, ctypes.c_uint32,
    ]
    lib.SDL_CreateWindow.restype = ctypes.c_void_p
    lib.SDL_CreateRenderer.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_uint32]
    lib.SDL_CreateRenderer.restype = ctypes.c_void_p
    lib.SDL_GetRendererOutputSize.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int)
    ]
    lib.SDL_GetRendererOutputSize.restype = ctypes.c_int
    lib.SDL_ShowCursor.argtypes = [ctypes.c_int]
    lib.SDL_ShowCursor.restype = ctypes.c_int
    lib.SDL_SetRenderDrawColor.argtypes = [
        ctypes.c_void_p, ctypes.c_uint8, ctypes.c_uint8, ctypes.c_uint8, ctypes.c_uint8
    ]
    lib.SDL_SetRenderDrawColor.restype = ctypes.c_int
    lib.SDL_RenderClear.argtypes = [ctypes.c_void_p]
    lib.SDL_RenderClear.restype = ctypes.c_int
    lib.SDL_RenderFillRect.argtypes = [ctypes.c_void_p, ctypes.POINTER(SDLRect)]
    lib.SDL_RenderFillRect.restype = ctypes.c_int
    lib.SDL_RenderDrawRect.argtypes = [ctypes.c_void_p, ctypes.POINTER(SDLRect)]
    lib.SDL_RenderDrawRect.restype = ctypes.c_int
    lib.SDL_RenderPresent.argtypes = [ctypes.c_void_p]
    lib.SDL_RenderPresent.restype = None
    lib.SDL_PumpEvents.argtypes = []
    lib.SDL_PumpEvents.restype = None
    lib.SDL_DestroyRenderer.argtypes = [ctypes.c_void_p]
    lib.SDL_DestroyRenderer.restype = None
    lib.SDL_DestroyWindow.argtypes = [ctypes.c_void_p]
    lib.SDL_DestroyWindow.restype = None
    lib.SDL_Quit.argtypes = []
    lib.SDL_Quit.restype = None
    return lib


def draw_text(sdl, ren, text, cx, y, scale, color):
    text = text.upper()
    char_w = 6 * scale
    total_w = len(text) * char_w - scale
    x0 = cx - total_w // 2
    sdl.SDL_SetRenderDrawColor(ren, color[0], color[1], color[2], 255)
    rect = SDLRect(0, 0, scale, scale)
    for idx, ch in enumerate(text):
        glyph = FONT_5X7.get(ch, FONT_5X7[" "])
        gx = x0 + idx * char_w
        for row_i, row_bits in enumerate(glyph):
            if not row_bits:
                continue
            rect.y = y + row_i * scale
            for col_i in range(5):
                if row_bits & (1 << (4 - col_i)):
                    rect.x = gx + col_i * scale
                    sdl.SDL_RenderFillRect(ren, ctypes.byref(rect))


def read_progress(log_path, obj_dir, gen_dir):
    pct = 0.03
    status = "PREPARING FIRST-TIME SETUP..."
    try:
        with open(log_path, "r", encoding="utf-8", errors="ignore") as f:
            data = f.read()
    except OSError:
        data = ""

    if "Cleaning temporary" in data:
        return 0.97, "CLEANING TEMPORARY FILES..."
    if "[3/3] Linking" in data:
        return 0.90, "STEP 3/3: LINKING SH2.BIN..."
    if "[2/3] Compiling" in data:
        total = len(glob.glob(os.path.join(gen_dir, "recomp_*.c")))
        done = len(glob.glob(os.path.join(obj_dir, "recomp_*.o")))
        if total > 0:
            pct = 0.45 + 0.43 * min(1.0, done / float(total))
            return pct, f"STEP 2/3: COMPILING MODULES ({done}/{total})..."
        return 0.50, "STEP 2/3: COMPILING MODULES..."
    if "[1/3] Generating" in data:
        gen_count = len(glob.glob(os.path.join(gen_dir, "recomp_*.c")))
        if gen_count > 0:
            return 0.35, f"STEP 1/3: GENERATING C CODE ({gen_count})..."
        return 0.22, "STEP 1/3: ANALYZING SH2PC.EXE..."
    if "[0/3] Creating temporary" in data:
        return 0.08, "CREATING TEMPORARY SWAP FILE..."
    return pct, status


def main():
    if len(sys.argv) < 4:
        return 0
    log_path, obj_dir, gen_dir = sys.argv[1], sys.argv[2], sys.argv[3]

    running = True

    def handle_sig(_signum, _frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGTERM, handle_sig)
    signal.signal(signal.SIGINT, handle_sig)

    sdl = load_sdl2()
    if sdl is None:
        return 0

    SDL_INIT_VIDEO = 0x00000020
    SDL_WINDOWPOS_CENTERED = 0x2FFF0000
    SDL_WINDOW_FULLSCREEN_DESKTOP = 0x00001001
    SDL_RENDERER_ACCELERATED = 0x00000002
    SDL_RENDERER_SOFTWARE = 0x00000001

    if sdl.SDL_Init(SDL_INIT_VIDEO) != 0:
        return 0

    win = sdl.SDL_CreateWindow(
        b"Silent Hill 2 Setup",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        640,
        480,
        SDL_WINDOW_FULLSCREEN_DESKTOP,
    )
    if not win:
        sdl.SDL_Quit()
        return 0

    ren = sdl.SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED)
    if not ren:
        ren = sdl.SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE)
    if not ren:
        sdl.SDL_DestroyWindow(win)
        sdl.SDL_Quit()
        return 0

    sdl.SDL_ShowCursor(0)
    w_c = ctypes.c_int(640)
    h_c = ctypes.c_int(480)
    sdl.SDL_GetRendererOutputSize(ren, ctypes.byref(w_c), ctypes.byref(h_c))
    w = max(320, w_c.value)
    h = max(240, h_c.value)

    scale_title = max(2, min(5, w // 180))
    scale_body = max(1, min(3, w // 280))

    tick = 0
    while running:
        sdl.SDL_PumpEvents()
        pct, status = read_progress(log_path, obj_dir, gen_dir)

        # Dark Silent Hill atmosphere background
        sdl.SDL_SetRenderDrawColor(ren, 12, 14, 18, 255)
        sdl.SDL_RenderClear(ren)

        cx = w // 2
        cy = h // 2

        draw_text(sdl, ren, "SILENT HILL 2", cx, cy - h // 4, scale_title, (215, 220, 225))
        draw_text(
            sdl, ren,
            "COMPILING FILES, THIS MAY TAKE A FEW MINUTES",
            cx, cy - h // 10, scale_body, (180, 188, 196),
        )
        draw_text(
            sdl, ren,
            "PLEASE DO NOT TURN OFF YOUR CONSOLE",
            cx, cy - h // 10 + 14 * scale_body, scale_body, (140, 148, 158),
        )

        # Progress bar frame
        bar_w = int(w * 0.72)
        bar_h = max(16, h // 24)
        bar_x = cx - bar_w // 2
        bar_y = cy + h // 20
        outer = SDLRect(bar_x, bar_y, bar_w, bar_h)
        sdl.SDL_SetRenderDrawColor(ren, 90, 98, 108, 255)
        sdl.SDL_RenderDrawRect(ren, ctypes.byref(outer))

        fill_w = max(4, int((bar_w - 4) * pct))
        inner = SDLRect(bar_x + 2, bar_y + 2, fill_w, bar_h - 4)
        sdl.SDL_SetRenderDrawColor(ren, 165, 55, 55, 255)
        sdl.SDL_RenderFillRect(ren, ctypes.byref(inner))

        # Subtle moving pulse inside the bar so the user sees activity
        pulse_w = max(8, bar_w // 12)
        pulse_x = bar_x + 2 + ((tick * 12) % max(1, bar_w - 4 - pulse_w))
        pulse = SDLRect(pulse_x, bar_y + 2, pulse_w, bar_h - 4)
        sdl.SDL_SetRenderDrawColor(ren, 210, 95, 95, 255)
        sdl.SDL_RenderFillRect(ren, ctypes.byref(pulse))

        dots = "." * ((tick % 3) + 1)
        pct_text = f"{int(pct * 100)}% - {status.rstrip('.')} {dots}"
        draw_text(sdl, ren, pct_text, cx, bar_y + bar_h + 12 * scale_body, scale_body, (205, 210, 215))

        sdl.SDL_RenderPresent(ren)
        tick += 1
        for _ in range(5):
            if not running:
                break
            time.sleep(0.1)

    sdl.SDL_DestroyRenderer(ren)
    sdl.SDL_DestroyWindow(win)
    sdl.SDL_Quit()
    return 0


if __name__ == "__main__":
    sys.exit(main())
