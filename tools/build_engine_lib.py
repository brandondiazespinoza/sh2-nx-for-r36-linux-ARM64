import os
import glob
import hashlib
import subprocess
from concurrent.futures import ThreadPoolExecutor, as_completed

ROOT = r"C:\Users\brand\Downloads\SH2-Gemini-handoff-2026-11-12\sh2-r36s-port"
ZIG = r"C:\Users\brand\Downloads\SH4-Builder-Windows(10)\SH4-Builder-Windows\SH4-Build-Output\.sh4-builder-work\.tools\zig-0.15.2\zig.exe"
SYSROOT_LIB = r"C:\Users\brand\Downloads\SH4-Builder-Windows(10)\SH4-Builder-Windows\SH4-Build-Output\.sh4-builder-work\.tools\sysroot-aarch64\usr\lib\aarch64-linux-gnu"

os.chdir(ROOT)

RT_SRCS = sorted(
    glob.glob("upstream/src/runtime/*.c")
    + [
        "upstream/src/d3d8/d3d8.c",
        "upstream/src/d3d8/d3d8_res.c",
        "upstream/src/d3d8/d3d8_shader.c",
        "upstream/src/d3d8/gl.c",
        "upstream/src/d3d8/launcher.c",
    ]
    + glob.glob("upstream/src/game/*.c")
    + glob.glob("upstream/src/win32/*.c")
)
ETC_SRCS = [
    "upstream/third_party/etcpak/ProcessRGB.cpp",
    "upstream/third_party/etcpak/Tables.cpp",
    "upstream/third_party/etcpak/Dither.cpp",
    "upstream/third_party/etcpak/sh2_etc_wrap.cpp",
]
ENGINE_SRCS = RT_SRCS + ETC_SRCS
GEN_SRCS = sorted(glob.glob("upstream/src/recomp/gen/*.c"))

splash_sha1 = hashlib.sha1(open("upstream/assets/splash.png", "rb").read()).hexdigest()

BASE_CFLAGS = [
    "-target", "aarch64-linux-gnu",
    "-std=gnu11",
    "-O3", "-mcpu=cortex_a35", "-fno-math-errno",
    "-DRECOMP_NO_ICALL_TRACE", "-DSH2_LINUX", "-DSH2_GLES",
    f'-DSRC_DIR="{ROOT.replace(chr(92), "/")}/upstream"',
    f'-DSPLASH_SHA1="{splash_sha1}"',
    "-fwrapv", "-fno-strict-aliasing", "-include", "stdbool.h",
    "-Wall", "-Wno-unused-label", "-Wno-unused-variable",
    "-Wno-unused-but-set-variable", "-Wno-unused-function", "-Wno-macro-redefined",
    "-Iupstream/src", "-Iupstream/src/runtime", "-Iupstream/src/d3d8",
    "-Iupstream/src/game", "-Iupstream/src/recomp/gen",
    "-Iupstream/third_party/xboxrecomp/templates/runtime",
    "-Ibuild/sys-inc", "-Ibuild/ffmpeg-inc",
]

BASE_CXXFLAGS = [
    "-target", "aarch64-linux-gnu",
    "-std=c++20",
    "-O3", "-mcpu=cortex_a35", "-fno-math-errno",
    "-fno-exceptions", "-fno-rtti",
    "-Wno-logical-not-parentheses", "-Wno-return-type",
    "-Iupstream/third_party/etcpak",
]


def obj_name(src):
    rel = src.replace("\\", "/").replace("upstream/", "").replace("third_party/", "")
    return rel.replace("/", "_").replace(".", "_") + ".o"


def compile_one(src, obj_dir):
    dst = os.path.join(obj_dir, obj_name(src))
    if os.path.exists(dst) and os.path.getmtime(dst) >= os.path.getmtime(src):
        return dst
    is_cpp = src.endswith(".cpp")
    cmd = [ZIG, "c++" if is_cpp else "cc"]
    cmd += (BASE_CXXFLAGS if is_cpp else BASE_CFLAGS)
    cmd += ["-c", src, "-o", dst]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"Compile failed for {src}:\n{r.stderr}")
    return dst


def main():
    eng_dir = "build/obj-engine"
    gen_dir = "build/obj-gen-test"
    os.makedirs(eng_dir, exist_ok=True)
    os.makedirs(gen_dir, exist_ok=True)

    print(f"Compiling {len(ENGINE_SRCS)} engine files (non-LTO ELF aarch64)...")
    eng_objs = []
    with ThreadPoolExecutor(max_workers=8) as ex:
        for fut in as_completed([ex.submit(compile_one, s, eng_dir) for s in ENGINE_SRCS]):
            eng_objs.append(fut.result())
    eng_objs.sort()

    lib_path = "build/libsh2_engine.a"
    if os.path.exists(lib_path):
        os.remove(lib_path)
    subprocess.run([ZIG, "ar", "rcs", lib_path] + eng_objs, check=True)
    lib_sz = os.path.getsize(lib_path)
    lib_sha = hashlib.sha256(open(lib_path, "rb").read()).hexdigest()
    print(f"Built {lib_path}: size={lib_sz} sha256={lib_sha}")

    print(f"Compiling {len(GEN_SRCS)} generated files for link verification...")
    gen_objs = []
    with ThreadPoolExecutor(max_workers=8) as ex:
        for fut in as_completed([ex.submit(compile_one, s, gen_dir) for s in GEN_SRCS]):
            gen_objs.append(fut.result())
    gen_objs.sort()

    test_bin = "build/sh2-split-test.bin"
    ld_cmd = [
        ZIG, "cc", "-target", "aarch64-linux-gnu",
        "-O3", "-mcpu=cortex_a35",
    ] + gen_objs + [lib_path, "-o", test_bin, f"-L{SYSROOT_LIB}",
        "SilentHill2/lib/libavformat.so.60",
        "SilentHill2/lib/libavcodec.so.60",
        "SilentHill2/lib/libswscale.so.7",
        "SilentHill2/lib/libswresample.so.4",
        "SilentHill2/lib/libavutil.so.58",
        "-Wl,--no-gc-sections", "-Wl,--allow-shlib-undefined",
        "-lSDL2", "-lm", "-lpthread", "-ldl",
    ]
    subprocess.run(ld_cmd, check=True)
    bin_sz = os.path.getsize(test_bin)
    print(f"Verified split link -> {test_bin}: size={bin_sz}")


if __name__ == "__main__":
    main()
