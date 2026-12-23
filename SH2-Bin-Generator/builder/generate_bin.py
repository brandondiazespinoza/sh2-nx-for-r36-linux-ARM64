#!/usr/bin/env python3
"""Cross-platform Silent Hill 2 sh2.bin Generator (Windows, macOS, Linux).

Can be invoked in two ways:
  1. Standalone (macOS / Linux / Windows with Python 3):
       python3 builder/generate_bin.py [optional/path/to/sh2pc.exe]
     Automatically downloads portable Zig 0.15.2 and Capstone 5.0.9 wheel into
     the user's cache dir (no pip/root required), opens a native file picker if
     sh2pc.exe is not passed, and outputs GAME_FILE/sh2.bin.
  2. From generate_bin.ps1 (Windows PowerShell wrapper):
       python.exe builder/generate_bin.py <zig.exe> <sh2pc.exe> <work_dir> <out_bin>
"""

import glob
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import zipfile
from concurrent.futures import ThreadPoolExecutor, as_completed


def get_cache_root():
    sys_name = platform.system().lower()
    if sys_name == "windows":
        base = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~\\AppData\\Local")
        return os.path.join(base, "sh2-builder-tools")
    if sys_name == "darwin":
        return os.path.expanduser("~/Library/Caches/sh2-builder-tools")
    xdg = os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache")
    return os.path.join(xdg, "sh2-builder-tools")


def ensure_capstone(cache_root):
    pydeps = os.path.join(cache_root, "pydeps")
    if os.path.isdir(os.path.join(pydeps, "capstone")):
        if pydeps not in sys.path:
            sys.path.insert(0, pydeps)
    try:
        import capstone  # noqa: F401
        return pydeps if os.path.isdir(pydeps) else None
    except ImportError:
        pass

    os.makedirs(pydeps, exist_ok=True)
    sys_name = platform.system().lower()
    machine = platform.machine().lower()
    if sys_name == "windows":
        tag = "win_amd64.whl"
    elif sys_name == "darwin":
        tag = "macosx_10_9_universal2.whl"
    else:
        tag = "manylinux2014_aarch64.whl" if machine in ("aarch64", "arm64") else "manylinux2014_x86_64.whl"

    print("Downloading portable Capstone 5.0.9 (~1.5 MB, first run only)...")
    with urllib.request.urlopen("https://pypi.org/pypi/capstone/5.0.9/json", timeout=30) as resp:
        meta = json.loads(resp.read().decode("utf-8"))
    whl_url = None
    for item in meta.get("urls", []):
        if item.get("filename", "").endswith(tag):
            whl_url = item.get("url")
            break
    if not whl_url:
        raise RuntimeError(f"Could not find Capstone 5.0.9 wheel for {sys_name}/{machine}")

    whl_path = os.path.join(cache_root, "capstone.whl")
    urllib.request.urlretrieve(whl_url, whl_path)
    with zipfile.ZipFile(whl_path, "r") as zf:
        zf.extractall(pydeps)
    os.remove(whl_path)
    if pydeps not in sys.path:
        sys.path.insert(0, pydeps)
    return pydeps


def ensure_zig(cache_root):
    os.makedirs(cache_root, exist_ok=True)
    sys_name = platform.system().lower()
    machine = platform.machine().lower()
    zig_bin_name = "zig.exe" if sys_name == "windows" else "zig"

    for root_d, _, files in os.walk(cache_root):
        if zig_bin_name in files:
            candidate = os.path.join(root_d, zig_bin_name)
            if os.path.isfile(candidate):
                return candidate

    path_zig = shutil.which(zig_bin_name)
    if path_zig:
        return path_zig

    arch = "aarch64" if machine in ("aarch64", "arm64") else "x86_64"
    if sys_name == "windows":
        os_tag, ext = "windows", "zip"
    elif sys_name == "darwin":
        os_tag, ext = "macos", "tar.xz"
    else:
        os_tag, ext = "linux", "tar.xz"

    archive_name = f"zig-{arch}-{os_tag}-0.15.2.{ext}"
    url = f"https://ziglang.org/download/0.15.2/{archive_name}"
    archive_path = os.path.join(cache_root, archive_name)
    print(f"Downloading portable Zig 0.15.2 ({archive_name}, ~50 MB, first run only)...")
    urllib.request.urlretrieve(url, archive_path)
    if ext == "zip":
        with zipfile.ZipFile(archive_path, "r") as zf:
            zf.extractall(cache_root)
    else:
        with tarfile.open(archive_path, "r:*") as tf:
            tf.extractall(cache_root)
    os.remove(archive_path)

    for root_d, _, files in os.walk(cache_root):
        if zig_bin_name in files:
            candidate = os.path.join(root_d, zig_bin_name)
            if sys_name != "windows":
                os.chmod(candidate, 0o755)
            return candidate
    raise RuntimeError("Failed to locate zig after extraction")


def pick_exe_file():
    sys_name = platform.system().lower()
    if sys_name == "darwin":
        try:
            r = subprocess.run(
                ["osascript", "-e", 'POSIX path of (choose file with prompt "Select your Silent Hill 2 sh2pc.exe:")'],
                capture_output=True, text=True,
            )
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
        except OSError:
            pass
    elif sys_name == "linux":
        for cmd in (
            ["zenity", "--file-selection", "--title=Select your Silent Hill 2 sh2pc.exe", "--file-filter=*.exe"],
            ["kdialog", "--getopenfilename", ".", "*.exe"],
        ):
            if shutil.which(cmd[0]):
                r = subprocess.run(cmd, capture_output=True, text=True)
                if r.returncode == 0 and r.stdout.strip():
                    return r.stdout.strip()

    try:
        import tkinter as tk
        from tkinter import filedialog
        root = tk.Tk()
        root.withdraw()
        path = filedialog.askopenfilename(
            title="Select your Silent Hill 2 sh2pc.exe",
            filetypes=[("Silent Hill 2 Executable", "sh2pc.exe *.exe"), ("All files", "*.*")],
        )
        root.destroy()
        if path:
            return path
    except Exception:
        pass

    print("Enter the path to your sh2pc.exe file (or drag & drop it here):")
    entered = input("> ").strip().strip('"').strip("'")
    return entered


def run_step(cmd, cwd, log_path=None, extra_pypath=None):
    env = os.environ.copy()
    if extra_pypath:
        old = env.get("PYTHONPATH", "")
        env["PYTHONPATH"] = f"{extra_pypath}{os.pathsep}{old}" if old else extra_pypath
    if log_path:
        with open(log_path, "w", encoding="utf-8", errors="replace") as f:
            r = subprocess.run(cmd, cwd=cwd, stdout=f, stderr=subprocess.STDOUT, env=env)
        if r.returncode != 0:
            tail = ""
            try:
                with open(log_path, "r", encoding="utf-8", errors="replace") as f:
                    tail = "".join(f.readlines()[-30:])
            except OSError:
                pass
            raise RuntimeError(f"Command failed ({r.returncode}): {' '.join(cmd)}\n{tail}")
    else:
        r = subprocess.run(cmd, cwd=cwd, env=env)
        if r.returncode != 0:
            raise RuntimeError(f"Command failed ({r.returncode}): {' '.join(cmd)}")


def run_xb_module(py, mod_name, args, cwd, log_path=None, extra_pypath=None):
    ins = f"sys.path.insert(0, os.getcwd()); "
    if extra_pypath:
        ins = f"sys.path.insert(0, {extra_pypath!r}); " + ins
    bootstrap = (
        "import os, sys, runpy; "
        + ins +
        "mod = sys.argv[1]; "
        "sys.argv = [mod] + sys.argv[2:]; "
        "runpy.run_module(mod, run_name='__main__', alter_sys=True)"
    )
    run_step([py, "-c", bootstrap, mod_name] + args, cwd=cwd, log_path=log_path, extra_pypath=extra_pypath)


def get_defined_subs(lib_path):
    data = open(lib_path, "rb").read()
    if not data.startswith(b"!<arch>\n"):
        return set()
    pos = 8
    defined = set()
    while pos < len(data):
        hdr = data[pos:pos + 60]
        if len(hdr) < 60:
            break
        size = int(hdr[48:58].decode("ascii", "ignore").strip() or "0")
        pos += 60
        obj = data[pos:pos + size]
        pos += size + (size & 1)
        if not obj.startswith(b"\x7fELF"):
            continue
        e_shoff = struct.unpack_from("<Q", obj, 40)[0]
        e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", obj, 58)
        shdrs = [struct.unpack_from("<IIQQQQIIQQ", obj, e_shoff + i * e_shentsize) for i in range(e_shnum)]
        for sh in shdrs:
            if sh[1] == 2:
                sym_off, sym_sz, link, entsz = sh[4], sh[5], sh[6], sh[9]
                str_off, str_sz = shdrs[link][4], shdrs[link][5]
                strtab = obj[str_off:str_off + str_sz]
                for j in range(0, sym_sz, entsz):
                    st_name, st_info, _, st_shndx = struct.unpack_from("<IBBH", obj, sym_off + j)
                    if st_shndx != 0 and (st_info >> 4) in (1, 2):
                        end = strtab.find(b"\x00", st_name)
                        name = strtab[st_name:end].decode("ascii", "ignore")
                        if name.startswith("sub_") and len(name) == 12:
                            defined.add(name)
    return defined


def build_sh2_bin(zig, game_exe, work, out_bin, extra_pypath=None):
    t0 = time.time()
    builder_dir = os.path.abspath(os.path.dirname(__file__))
    py = sys.executable
    xb = os.path.join(builder_dir, "third_party", "xboxrecomp")
    lib_engine = os.path.join(builder_dir, "build", "libsh2_engine.a")
    engine_subs_json = os.path.join(builder_dir, "tools", "engine_subs.json")
    pre_seeds = os.path.join(builder_dir, "tools", "seeds.json")

    if not os.path.isfile(game_exe):
        raise RuntimeError(f"Missing {game_exe}")
    if not os.path.isfile(engine_subs_json) and not os.path.isfile(lib_engine):
        raise RuntimeError(f"Missing {engine_subs_json} (or {lib_engine})")

    if os.path.exists(work):
        shutil.rmtree(work, ignore_errors=True)
    b = os.path.join(work, "build")
    gen_dir = os.path.join(work, "gen")
    obj_dir = os.path.join(work, "obj")
    os.makedirs(b, exist_ok=True)
    os.makedirs(gen_dir, exist_ok=True)
    os.makedirs(obj_dir, exist_ok=True)
    os.makedirs(os.path.dirname(out_bin), exist_ok=True)

    shutil.copytree(os.path.join(builder_dir, "tools"), os.path.join(work, "tools"), dirs_exist_ok=True)

    print("[1/4] Applying patches & converting sh2pc.exe -> XBE...")
    ee_exe = os.path.join(b, "sh2pc_ee.exe")
    xbe_path = os.path.join(b, "sh2pc.xbe")
    run_step([py, "tools/patch_exe.py", game_exe, ee_exe], cwd=work, extra_pypath=extra_pypath)
    run_step([py, "tools/pe2xbe.py", ee_exe, xbe_path, "--imports", os.path.join(b, "imports.json")], cwd=work, extra_pypath=extra_pypath)

    print("[2/4] Disassembling and analyzing sh2pc.exe...")
    run_xb_module(py, "tools.xbe_parser", [xbe_path, "--json", os.path.join(b, "sh2pc_analysis.json"), "--quiet"], cwd=xb, extra_pypath=extra_pypath)
    if os.path.isfile(pre_seeds):
        seeds_file = pre_seeds
    else:
        os.makedirs(os.path.join(work, "game"), exist_ok=True)
        shutil.copy2(game_exe, os.path.join(work, "game", "sh2pc.exe"))
        run_xb_module(py, "tools.disasm", [xbe_path, "--text-only", "-o", os.path.join(b, "disasm"), "--force"], cwd=xb, log_path=os.path.join(b, "disasm.log"), extra_pypath=extra_pypath)
        run_step([py, "tools/seeds.py"], cwd=work, extra_pypath=extra_pypath)
        seeds_file = os.path.join(b, "seeds.json")

    run_xb_module(py, "tools.disasm", [xbe_path, "--text-only", "-o", os.path.join(b, "disasm"), "--force", "--seed-functions", seeds_file], cwd=xb, log_path=os.path.join(b, "disasm.log"), extra_pypath=extra_pypath)
    run_xb_module(py, "tools.func_id", [
        xbe_path,
        "--functions", os.path.join(b, "disasm", "functions.json"),
        "--strings", os.path.join(b, "disasm", "strings.json"),
        "--xrefs", os.path.join(b, "disasm", "xrefs.json"),
        "-o", os.path.join(b, "func_id"),
    ], cwd=xb, log_path=os.path.join(b, "func_id.log"), extra_pypath=extra_pypath)
    run_xb_module(py, "tools.abi_analysis", [
        xbe_path,
        "--disasm-dir", os.path.join(b, "disasm"),
        "--func-id-dir", os.path.join(b, "func_id"),
        "--output-dir", os.path.join(b, "abi"),
    ], cwd=xb, log_path=os.path.join(b, "abi.log"), extra_pypath=extra_pypath)

    print("[3/4] Generating recompiled C modules...")
    run_xb_module(py, "tools.recomp", [
        xbe_path,
        "--all", "--split", "250", "--game-name", "sh2",
        "--gen-dir", gen_dir,
        "--setjmp", "0x570124", "--longjmp", "0x57011E",
        "--disasm-dir", os.path.join(b, "disasm"),
        "--func-id-dir", os.path.join(b, "func_id"),
        "--abi-dir", os.path.join(b, "abi"),
        "-o", os.path.join(b, "recomp"),
    ], cwd=xb, log_path=os.path.join(b, "recomp.log"), extra_pypath=extra_pypath)

    c_files = sorted(glob.glob(os.path.join(gen_dir, "*.c")))
    if not c_files:
        raise RuntimeError("No generated C files found")

    if os.path.isfile(engine_subs_json):
        engine_subs = set(json.load(open(engine_subs_json, "r", encoding="utf-8")))
    else:
        engine_subs = get_defined_subs(lib_engine)
    funcs_h = os.path.join(gen_dir, "recomp_funcs.h")
    if engine_subs and os.path.isfile(funcs_h):
        with open(funcs_h, "a", encoding="utf-8") as fh:
            fh.write("\n/* Manual override _gen prototypes */\n")
            for s in sorted(engine_subs):
                fh.write(f"void {s}_gen(void);\n")
    hunks_path = os.path.join(builder_dir, "tools", "recomp_hunks.json")
    recomp_hunks = json.load(open(hunks_path, "r", encoding="utf-8")) if os.path.isfile(hunks_path) else {}
    def_re = re.compile(r"^((?:void|uint32_t|int32_t|uint64_t|int64_t)\s+)(sub_[0-9A-Fa-f]{8})(\s*\(.*)$")
    fn_pat = re.compile(r"^(?:void|uint32_t|int32_t|uint64_t|int64_t)\s+(sub_[0-9A-Fa-f]{8})\s*\(void\)\s*\{", re.M)
    for cf in c_files:
        base = os.path.basename(cf)
        with open(cf, "r", encoding="utf-8", errors="ignore") as f:
            text = f.read().replace("\r\n", "\n")
        changed = False
        if base == "recomp_dispatch.c":
            new_text = text.replace(
                "static recomp_func_t *g_flat_table = NULL;",
                "recomp_func_t *g_flat_table = NULL;\n\nextern void ee_populate_flat_table(recomp_func_t *flat_table, uint32_t flat_base, uint32_t flat_span);",
            ).replace(
                "        g_flat_table[g_recomp_table[i].xbox_va - g_flat_base] =\n            g_recomp_table[i].func;\n    }\n    return 1;",
                "        g_flat_table[g_recomp_table[i].xbox_va - g_flat_base] =\n            g_recomp_table[i].func;\n    }\n    ee_populate_flat_table(g_flat_table, g_flat_base, g_flat_span);\n    return 1;",
            )
            if new_text != text:
                text = new_text
                changed = True
        else:
            if recomp_hunks:
                for m in reversed(list(fn_pat.finditer(text))):
                    fn_name = m.group(1)
                    if fn_name in recomp_hunks:
                        start = m.start()
                        end = text.find("\n}\n", start)
                        if end != -1:
                            body = text[start:end + 3]
                            for old_blk, new_blk in recomp_hunks[fn_name]:
                                body = body.replace(old_blk, new_blk, 1)
                            text = text[:start] + body + text[end + 3:]
                            changed = True
            if engine_subs:
                lines = text.splitlines(keepends=True)
                for i, line in enumerate(lines):
                    m = def_re.match(line.rstrip("\r\n"))
                    if m and m.group(2) in engine_subs and not line.rstrip().endswith(";"):
                        lines[i] = f"{m.group(1)}{m.group(2)}_gen{m.group(3)}\n"
                        changed = True
                if changed:
                    text = "".join(lines)
        if changed:
            with open(cf, "w", encoding="utf-8") as f:
                f.write(text)

    # Compile generated modules at -O3 -fPIC for maximum FPS in sh2_recomp.so.
    opt_flag = os.environ.get("SH2_RECOMP_OPT", "-O3")
    cflags = [
        zig, "cc", "-target", "aarch64-linux-gnu", "-std=gnu11",
        opt_flag, "-g0", "-fPIC", "-mcpu=cortex_a35", "-fno-math-errno",
        "-DRECOMP_NO_ICALL_TRACE", "-DSH2_LINUX", "-DSH2_GLES",
        "-fwrapv", "-fno-strict-aliasing", "-include", "stdbool.h", "-include", "stdlib.h",
        "-w",
        f"-I{os.path.join(builder_dir, 'src')}",
        f"-I{os.path.join(builder_dir, 'src', 'runtime')}",
        f"-I{os.path.join(builder_dir, 'src', 'recomp')}",
        f"-I{gen_dir}",
        f"-I{os.path.join(xb, 'templates', 'runtime')}",
    ]

    def compile_one(src):
        dst = os.path.join(obj_dir, os.path.basename(src)[:-2] + ".o")
        r = subprocess.run(cflags + ["-c", src, "-o", dst], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f"Compile failed for {os.path.basename(src)}:\n{r.stderr}")
        return dst

    workers = max(2, os.cpu_count() or 4)
    print(f"[4/4] Compiling {len(c_files)} ARM64 PIC modules ({workers} threads, {opt_flag}) & linking sh2_recomp.so...")
    objs = []
    with ThreadPoolExecutor(max_workers=workers) as ex:
        for fut in as_completed([ex.submit(compile_one, s) for s in c_files]):
            objs.append(fut.result())
    objs.sort()

    ld_cmd = [
        zig, "cc", "-target", "aarch64-linux-gnu", "-shared", opt_flag, "-g0", "-mcpu=cortex_a35",
        "-Wl,-soname,sh2_recomp.so", "-Wl,-Bsymbolic", "-Wl,--allow-shlib-undefined",
    ] + objs + ["-o", out_bin, "-lm"]
    r = subprocess.run(ld_cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"Link failed:\n{r.stderr}")

    elapsed = time.time() - t0
    print(f"SUCCESS in {elapsed:.1f}s: {out_bin} ({os.path.getsize(out_bin):,} bytes)")
    return 0


def _download_file(url, dst_path, timeout=45):
    req = urllib.request.Request(url, headers={"User-Agent": "sh2-bin-generator"})
    with urllib.request.urlopen(req, timeout=timeout) as r, open(dst_path, "wb") as f:
        shutil.copyfileobj(r, f)


def fetch_ots_map_fixes(game_file_dir):
    """Automatically download Zealot OTSMod map fixes into GAME_FILE/otsmod/, with manual fallback."""
    url = "https://github.com/zealottormunds/sh2cammod/releases/download/v1.0/SH2.Zealot.s.Camera.Mod.v1.2.Free.Camera.rar"
    ots_dir = os.path.join(game_file_dir, "otsmod")
    want = ("er01.map", "ob.map", "ob01.map")
    if all(os.path.isfile(os.path.join(ots_dir, m)) for m in want):
        print(f"OTS map fixes already present in {ots_dir}")
        return

    print("\nDownloading 3rd-person camera map fixes (Zealot OTSMod)...")
    tmp = tempfile.mkdtemp(prefix="sh2-ots-")
    try:
        rar_path = os.path.join(tmp, "otsmod.rar")
        _download_file(url, rar_path, timeout=45)
        ext_dir = os.path.join(tmp, "ext")
        os.makedirs(ext_dir, exist_ok=True)
        extracted = False
        cmds = [
            ["tar", "-xf", rar_path, "-C", ext_dir],
            ["7z", "x", "-y", f"-o{ext_dir}", rar_path],
            ["unrar", "x", "-o+", rar_path, ext_dir],
            ["unar", "-f", "-o", ext_dir, rar_path],
        ]
        for cmd in cmds:
            exe = shutil.which(cmd[0])
            if not exe:
                continue
            r = subprocess.run([exe] + cmd[1:], capture_output=True, text=True)
            if r.returncode == 0:
                extracted = True
                break
        if extracted:
            found = {}
            for root, _, files in os.walk(ext_dir):
                for fn in files:
                    low = fn.lower()
                    if low in want:
                        found[low] = os.path.join(root, fn)
            if all(m in found for m in want):
                os.makedirs(ots_dir, exist_ok=True)
                for m in want:
                    shutil.copy2(found[m], os.path.join(ots_dir, m))
                print(f"OK: OTS map fixes saved to {ots_dir}")
                return
    except Exception as exc:
        print(f"Warning: could not auto-download/extract OTS map fixes ({exc}).")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(
        "\n[Manual step if you use 3rd-person Camera Mod]\n"
        "Could not automatically fetch/extract OTSMod map fixes.\n"
        "Download SH2.Zealot.s.Camera.Mod.v1.2.Free.Camera.rar manually from:\n"
        "  https://github.com/zealottormunds/sh2cammod/releases/tag/v1.0\n"
        "and copy plugins/OTSMod/{er01.map, ob.map, ob01.map} into SilentHill2/otsmod/ on your SD card.\n"
    )


def prompt_language_packs(game_file_dir):
    """Optionally download Enhanced Edition language packs into GAME_FILE/game/lang/<sub >/."""
    packs = [
        ("1", "es_es", "Spanish (Castilian)", "SH2EE_LangPack_Castilian_Spanish.zip"),
        ("2", "pt_br", "Portuguese (BR)",     "SH2EE_LangPack_Brazilian_Portuguese.zip"),
        ("3", "pl",    "Polish",              "SH2EE_LangPack_Polish.zip"),
        ("4", "uk",    "Ukrainian",           "SH2EE_LangPack_Ukrainian.zip"),
        ("5", "zh_cn", "Chinese (Simp.)",     "SH2EE_LangPack_Chinese_Simplified.zip"),
    ]
    print("\nOptional: Enhanced Edition Language Packs (saved to GAME_FILE/game/lang/):")
    print("  [0] None (skip)")
    for num, sub, label, _ in packs:
        print(f"  [{num}] {label:20s} -> lang/{sub}/")
    print("  [6] All of the above")
    try:
        choice = input("Select language pack(s) [e.g. 1 or 1,2 or 6, Enter=0]: ").strip()
    except EOFError:
        choice = ""
    if not choice or choice == "0":
        return

    tokens = {t.strip() for t in choice.replace(" ", ",").split(",") if t.strip()}
    selected = packs if "6" in tokens else [p for p in packs if p[0] in tokens]
    if not selected:
        return

    lang_base = os.path.join(game_file_dir, "game", "lang")
    tmp = tempfile.mkdtemp(prefix="sh2-lang-")
    try:
        for _, sub, label, zname in selected:
            url = f"https://enhanced.townofsilenthill.com/files/SH2EE/langpacks/{zname}"
            zp = os.path.join(tmp, zname)
            print(f"Downloading {label} ({zname})...")
            try:
                _download_file(url, zp, timeout=60)
                dst_root = os.path.join(lang_base, sub)
                cnt = 0
                with zipfile.ZipFile(zp) as z:
                    for info in z.infolist():
                        if info.is_dir():
                            continue
                        name = info.filename.replace("\\", "/")
                        if not name.startswith("lang/") or name.endswith("desktop.ini"):
                            continue
                        rel = name[len("lang/"):]
                        out_p = os.path.join(dst_root, *rel.split("/"))
                        os.makedirs(os.path.dirname(out_p), exist_ok=True)
                        with z.open(info) as src, open(out_p, "wb") as dst:
                            dst.write(src.read())
                        cnt += 1
                print(f"  OK: {cnt} files -> {dst_root}")
            except Exception as exc:
                print(f"  Warning: failed {label}: {exc}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    # Mode A: legacy 4-arg invocation from generate_bin.ps1
    if len(sys.argv) >= 5:
        zig = os.path.abspath(sys.argv[1])
        game_exe = os.path.abspath(sys.argv[2])
        work = os.path.abspath(sys.argv[3])
        out_bin = os.path.abspath(sys.argv[4])
        rc = build_sh2_bin(zig, game_exe, work, out_bin)
        if rc == 0:
            game_file_dir = os.path.dirname(out_bin)
            fetch_ots_map_fixes(game_file_dir)
            prompt_language_packs(game_file_dir)
        return rc

    # Mode B: cross-platform standalone invocation (Windows / macOS / Linux)
    print("==========================================================")
    print("  Silent Hill 2 - sh2_recomp.so Generator (Win/macOS/Linux)")
    print("==========================================================\n")

    builder_dir = os.path.abspath(os.path.dirname(__file__))
    root_dir = os.path.abspath(os.path.join(builder_dir, ".."))
    out_bin = os.path.join(root_dir, "GAME_FILE", "sh2_recomp.so")

    game_exe = sys.argv[1] if len(sys.argv) >= 2 else pick_exe_file()
    if not game_exe or not os.path.isfile(game_exe):
        print(f"ERROR: sh2pc.exe not found: {game_exe}", file=sys.stderr)
        return 1

    cache_root = get_cache_root()
    extra_pypath = ensure_capstone(cache_root)
    zig = ensure_zig(cache_root)

    work = tempfile.mkdtemp(prefix="sh2-bin-work-")
    try:
        rc = build_sh2_bin(zig, os.path.abspath(game_exe), work, out_bin, extra_pypath=extra_pypath)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    if rc == 0:
        game_file_dir = os.path.dirname(out_bin)
        fetch_ots_map_fixes(game_file_dir)
        prompt_language_packs(game_file_dir)
    return rc


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"\nERROR: {exc}", file=sys.stderr)
        sys.exit(1)
