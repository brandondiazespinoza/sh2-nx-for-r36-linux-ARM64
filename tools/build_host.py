#!/usr/bin/env python3
"""Build the open-source host `sh2` (Linux ARM64) for the split architecture.

The host is compiled from src/runtime + src/win32 + src/d3d8 + src/game + etcpak and linked against
the generated recompiled module `sh2_recomp.so` (DT_NEEDED + RUNPATH $ORIGIN, no dlopen).
Everything is relative to the repository; nothing is hardcoded to a machine.

Toolchain (first match wins):
  --zig PATH  |  $ZIG  |  `zig` in PATH      -> `zig cc/c++ -target aarch64-linux-gnu`
  otherwise                                  -> aarch64-linux-gnu-gcc / aarch64-linux-gnu-g++

Headers/libs of SDL2 and FFmpeg for aarch64 are needed to cross-build:
  --sysroot DIR        aarch64 sysroot (usr/include, usr/lib/aarch64-linux-gnu)
  --include DIR        extra include dir (repeatable)       [$SH2_INCLUDE, os.pathsep separated]
  --libdir DIR         extra library dir with libSDL2.so (repeatable) [$SH2_LIBDIR]
  --ffmpeg-libdir DIR  dir with the 5 FFmpeg .so (default: release/SilentHill2/lib)

Usage:
  python tools/build_host.py --recomp-so path/to/sh2_recomp.so [--out build/sh2]
"""
import argparse
import concurrent.futures
import glob
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SONAME = "sh2_recomp.so"
FFMPEG_LIBS = ["libavformat.so.60", "libavcodec.so.60", "libswscale.so.7",
               "libswresample.so.4", "libavutil.so.58"]


def p(*parts):
    return os.path.join(ROOT, *parts)


def find_toolchain(zig_arg):
    zig = zig_arg or os.environ.get("ZIG") or shutil.which("zig")
    if zig and (os.path.isfile(zig) or shutil.which(zig)):
        base = [zig]
        return {"kind": "zig", "cc": base + ["cc", "-target", "aarch64-linux-gnu"],
                "cxx": base + ["c++", "-target", "aarch64-linux-gnu"]}
    gcc = shutil.which("aarch64-linux-gnu-gcc")
    gxx = shutil.which("aarch64-linux-gnu-g++")
    if gcc and gxx:
        return {"kind": "gcc", "cc": [gcc], "cxx": [gxx]}
    sys.exit("error: no toolchain. Set ZIG=<path to zig> (or --zig), or install aarch64-linux-gnu-gcc/g++.")


def run(cmd, what):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"error: {what} failed:\n{' '.join(cmd)}\n{r.stdout}{r.stderr}")
    return r


def parse_dynamic(path):
    """Minimal ELF64-LE reader: returns (NEEDED, RUNPATH, RPATH, SONAME)."""
    with open(path, "rb") as f:
        d = f.read()
    e_shoff, = struct.unpack_from("<Q", d, 40)
    e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", d, 58)
    secs = [struct.unpack_from("<IIQQQQIIQQ", d, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    dyn = [s for s in secs if s[1] == 6]  # SHT_DYNAMIC
    needed, runpath, rpath, soname = [], [], [], []
    if not dyn:
        return needed, runpath, rpath, soname
    s = dyn[0]
    stroff = secs[s[6]][4]

    def cstr(i):
        a = stroff + i
        return d[a:d.index(b"\0", a)].decode()
    for q in range(s[4], s[4] + s[5], 16):
        tag, val = struct.unpack_from("<qQ", d, q)
        if tag == 0:
            break
        if tag == 1:
            needed.append(cstr(val))
        elif tag == 14:
            soname.append(cstr(val))
        elif tag == 15:
            rpath.append(cstr(val))
        elif tag == 29:
            runpath.append(cstr(val))
    return needed, runpath, rpath, soname


def verify(binary):
    readelf = next((shutil.which(n) for n in ("aarch64-linux-gnu-readelf", "llvm-readelf", "readelf")
                    if shutil.which(n)), None)
    if readelf:
        out = subprocess.run([readelf, "-d", binary], capture_output=True, text=True).stdout
        print(out.rstrip())
        has_needed = f"[{SONAME}]" in out and "(NEEDED)" in out
        has_runpath = "$ORIGIN" in out and ("(RUNPATH)" in out or "(RPATH)" in out)
    else:
        print("(readelf not found; using the built-in ELF reader)")
        needed, runpath, rpath, _ = parse_dynamic(binary)
        print("  NEEDED :", needed)
        print("  RUNPATH:", runpath, " RPATH:", rpath)
        has_needed = SONAME in needed
        has_runpath = "$ORIGIN" in runpath or "$ORIGIN" in rpath
    ok = True
    if not has_needed:
        print(f"FAIL: no DT_NEEDED {SONAME}")
        ok = False
    if not has_runpath:
        print("FAIL: no RUNPATH/RPATH $ORIGIN")
        ok = False
    if ok:
        print(f"OK: DT_NEEDED {SONAME} + RUNPATH $ORIGIN")
    return ok


def make_stub(tc, out_dir, extra=()):
    os.makedirs(out_dir, exist_ok=True)
    src = os.path.join(out_dir, "stub.c")
    with open(src, "w") as f:
        f.write("int recomp_dispatch_init(void) { return 0; }\n")
        for name in sorted(set(extra) - {"recomp_dispatch_init"}):
            # link-only placeholders: data for g_*, functions for everything else
            f.write(f"char {name}[64];\n" if name.startswith("g_") else f"void {name}(void) {{}}\n")
    so = os.path.join(out_dir, SONAME)
    run(tc["cc"] + ["-shared", "-fPIC", "-O1", f"-Wl,-soname,{SONAME}", src, "-o", so], "stub .so")
    return so


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--recomp-so", help="generated sh2_recomp.so to link against")
    ap.add_argument("--out", default=p("build", "sh2"))
    ap.add_argument("--zig")
    ap.add_argument("--sysroot")
    ap.add_argument("--include", action="append", default=[])
    ap.add_argument("--libdir", action="append", default=[])
    ap.add_argument("--ffmpeg-libdir", default=p("release", "SilentHill2", "lib"))
    ap.add_argument("--debug", action="store_true", help="keep symbols / -g")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()

    tc = find_toolchain(a.zig)
    CPU = "-mcpu=cortex_a35" if tc["kind"] == "zig" else "-mcpu=cortex-a35"
    obj_dir = p("build", "obj-host")
    os.makedirs(obj_dir, exist_ok=True)
    out = os.path.abspath(a.out)
    os.makedirs(os.path.dirname(out), exist_ok=True)

    includes = [p("src"), p("src", "runtime"), p("src", "d3d8"), p("src", "game"),
                p("third_party", "xboxrecomp", "templates", "runtime")]
    includes += [os.path.abspath(x) for x in a.include]
    includes += [x for x in os.environ.get("SH2_INCLUDE", "").split(os.pathsep) if x]
    libdirs = [os.path.abspath(x) for x in a.libdir]
    libdirs += [x for x in os.environ.get("SH2_LIBDIR", "").split(os.pathsep) if x]
    sysflags = []
    if a.sysroot:
        sr = os.path.abspath(a.sysroot)
        if tc["kind"] == "gcc":
            sysflags += [f"--sysroot={sr}"]
        else:
            includes += [os.path.join(sr, "usr", "include"),
                         os.path.join(sr, "usr", "include", "aarch64-linux-gnu")]
            libdirs += [os.path.join(sr, "usr", "lib", "aarch64-linux-gnu"), os.path.join(sr, "usr", "lib")]
    inc_flags = [f"-I{d}" for d in includes]

    with open(p("assets", "splash.png"), "rb") as f:
        splash_sha1 = hashlib.sha1(f.read()).hexdigest()

    dbg = ["-g"] if a.debug else ["-g0"]
    c_flags = ["-std=gnu11", "-O3", CPU, "-fno-math-errno", "-fwrapv", "-fno-strict-aliasing",
               "-DSH2_LINUX", "-DSH2_GLES", "-DRECOMP_NO_ICALL_TRACE", "-D_GNU_SOURCE", "-DNDEBUG",
               "-include", "stdbool.h", "-w"] + dbg + sysflags + inc_flags
    cxx_flags = ["-std=c++20", "-O3", CPU, "-fno-math-errno", "-fno-exceptions", "-fno-rtti",
                 "-w", f"-I{p('third_party', 'etcpak')}"] + dbg + sysflags

    if not glob.glob(p("src", "game", "*.c")):
        sys.exit("error: src/game/*.c is empty (check repo checkout / .gitignore).")
    c_srcs = sorted(sum((glob.glob(p("src", d, "*.c")) for d in ("runtime", "win32", "d3d8", "game")), []))
    cxx_srcs = [p("third_party", "etcpak", n) for n in
                ("ProcessRGB.cpp", "Tables.cpp", "Dither.cpp", "sh2_etc_wrap.cpp")]

    def compile_one(src):
        rel = os.path.relpath(src, ROOT).replace("\\", "/")
        dst = os.path.join(obj_dir, rel.replace("/", "_").replace(".", "_") + ".o")
        extra = []
        if src.endswith("launcher.c"):
            extra = [f'-DSRC_DIR="{ROOT.replace(chr(92), "/")}"', f'-DSPLASH_SHA1="{splash_sha1}"']
        cmd = (tc["cxx"] + cxx_flags if src.endswith(".cpp") else tc["cc"] + c_flags + extra) + ["-c", src, "-o", dst]
        run(cmd, f"compile {rel}")
        return dst

    print(f"toolchain: {tc['kind']}  |  {len(c_srcs)} C + {len(cxx_srcs)} C++ files")
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        objs = sorted(ex.map(compile_one, c_srcs + cxx_srcs))

    stub = False
    recomp_so = os.path.abspath(a.recomp_so) if a.recomp_so else None
    if not recomp_so or not os.path.isfile(recomp_so):
        if a.recomp_so:
            print(f"warning: {a.recomp_so} not found.")
        recomp_so = make_stub(tc, p("build", "stub"))
        stub = True
        print("WARNING: linking against a STUB sh2_recomp.so (link-only placeholder symbols).\n"
              "         The resulting `sh2` will NOT run: replace the stub with the real sh2_recomp.so\n"
              "         generated by SH2-Bin-Generator from your own sh2pc.exe.")

    ff = [os.path.join(os.path.abspath(a.ffmpeg_libdir), n) for n in FFMPEG_LIBS]
    miss = [x for x in ff if not os.path.isfile(x)]
    if miss:
        sys.exit("error: missing FFmpeg libs (pass --ffmpeg-libdir):\n  " + "\n  ".join(miss))

    ld = tc["cxx"] + ["-O3", CPU] + sysflags + objs + [recomp_so] + ff
    ld += [f"-L{d}" for d in libdirs]
    ld += ["-Wl,--export-dynamic", "-Wl,--enable-new-dtags", "-Wl,-rpath,$ORIGIN",
           "-Wl,--no-gc-sections", "-Wl,--allow-shlib-undefined", "-Wl,--no-as-needed"]
    if not a.debug:
        ld += ["-Wl,-s"]
    ld += ["-lSDL2", "-lm", "-lpthread", "-ldl", "-o", out]
    if stub:
        # The stub only needs to satisfy the linker: add every symbol lld reports as undefined.
        extra = set()
        for _ in range(12):
            r = subprocess.run(ld, capture_output=True, text=True)
            if r.returncode == 0:
                break
            new = set(re.findall(r"undefined symbol: (\S+)", r.stderr)) - extra
            if not new:
                sys.exit(f"error: link failed:\n{r.stdout}{r.stderr}")
            extra |= new
            make_stub(tc, p("build", "stub"), extra)
        else:
            sys.exit("error: stub link did not converge")
    else:
        run(ld, "link")
    print(f"built {out} ({os.path.getsize(out):,} bytes)")

    if not verify(out):
        sys.exit(1)
    if stub:
        print("remember: stub build, not runnable.")


if __name__ == "__main__":
    main()
