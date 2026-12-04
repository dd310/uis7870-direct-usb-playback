import argparse
import json
import os
import subprocess
import struct
import sys

tools_dir = os.path.dirname(os.path.abspath(__file__))
repo_root = os.path.dirname(tools_dir)
sys.path.insert(0, tools_dir)
from elf_info import EXPECTED_ZIG_VERSION, parse_elf, require, sha256_file

EXPECTED_ARM32_EFLAGS = 0x05000200  # ARM EABI v5, soft-float ABI

parser = argparse.ArgumentParser(description="Build the 32-bit USB HAL shim")
parser.add_argument("--diag", action="store_true",
                    help="Diagnostic build (bit-perfect CRC and late-write log in logcat), for build_magisk.py --diag")
args = parser.parse_args()


# Zig: the ZIG environment variable, else a local copy in tools/zig/ (ignored by git), else zig on PATH
zig = os.environ.get("ZIG")
if not zig:
    local_zig = os.path.join(repo_root, "tools", "zig", "zig-windows-x86_64-0.13.0", "zig.exe")
    zig = local_zig if os.path.exists(local_zig) else "zig"

src = os.path.join(tools_dir, "usb_hal_shim.c")
build_dir = os.path.join(tools_dir, "shim_build", "lib")
os.makedirs(build_dir, exist_ok=True)


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.stderr.strip():
        print(r.stderr.strip())
    if r.returncode != 0:
        print("FAILED:", " ".join(cmd), file=sys.stderr)
        if r.stdout.strip():
            print("STDOUT:", r.stdout.strip(), file=sys.stderr)
        sys.exit(1)
    return r.stdout.strip()


zig_ver = run([zig, "version"])
require(zig_ver == EXPECTED_ZIG_VERSION, f"Expected Zig {EXPECTED_ZIG_VERSION}, got {zig_ver!r}")
print(f"Using Zig {zig_ver}: {zig}")

STUBS = {
    "libc.so": """
        void *malloc(unsigned int s) { return 0; }
        void *calloc(unsigned int n, unsigned int s) { return 0; }
        void *realloc(void *p, unsigned int s) { return 0; }
        void free(void *p) {}
        void *memcpy(void *d, const void *s, unsigned int n) { return d; }
        unsigned int strlen(const char *s) { return 0; }
        int strcmp(const char *a, const char *b) { return 0; }
        char *strstr(const char *h, const char *n) { return 0; }
        int pthread_mutex_lock(void *m) { return 0; }
        int pthread_mutex_unlock(void *m) { return 0; }
        int clock_gettime(int clk, void *tp) { return 0; }
        int usleep(unsigned int u) { return 0; }
        unsigned int __stack_chk_guard = 0;
        void __stack_chk_fail(void) {}
    """,
    "libdl.so": """
        void *dlopen(const char *f, int fl) { return 0; }
        void *dlsym(void *h, const char *s) { return 0; }
        int dlclose(void *h) { return 0; }
        char *dlerror(void) { return 0; }
    """,
    "liblog.so": """
        int __android_log_print(int p, const char *t, const char *f, ...) { return 0; }
    """,
}

cc_flags = [
    "-target", "arm-linux-android",
    "-mcpu=cortex_a7", "-mfloat-abi=softfp", "-mthumb",
]

stub_paths = []
for soname, code in STUBS.items():
    sc = os.path.join(build_dir, soname + ".c")
    so_obj = os.path.join(build_dir, soname + ".o")
    so = os.path.join(build_dir, soname)
    with open(sc, "w", encoding="utf-8") as f:
        f.write(code)
    run([zig, "cc"] + cc_flags + ["-c", "-fPIC", "-O1", "-o", so_obj, sc])
    run([zig, "ld.lld", "-shared", "-soname", soname, "-o", so, so_obj])
    stub_paths.append(so)

obj = os.path.join(build_dir, "usb_hal_shim.o")
out_so = os.path.join(build_dir, "audio.usb.default.so")
run([zig, "cc"] + cc_flags + [
    "-c", "-fPIC", "-O2",
    "-Wall", "-Wextra", "-Werror",
    "-Wno-unused-parameter",
    "-fvisibility=hidden",
    "-fstack-protector-strong",
    "-fno-builtin-memcpy",
] + (["-DUSB_HIFI_DIAG"] if args.diag else []) + [
    "-o", obj, src,
])
run([
    zig, "ld.lld", "-shared", "-s",
    "-soname", "audio.usb.default.so",
    "--no-undefined",
    "--hash-style=both",
    "-z", "relro", "-z", "now", "-z", "noexecstack",
    "-o", out_so, obj,
] + stub_paths)

info = parse_elf(out_so)
data = info["data"]
e_flags = struct.unpack_from("<I", data, 36)[0]
debug_secs = [name for name in info["sections"] if name.startswith(".debug")]

print(f"\n=== Built armeabi-v7a -> {out_so} ({len(data)} B) ===")
print(f"  cls={info['cls']} soname={info['soname']!r} e_flags=0x{e_flags:08x}")
print(f"  DT_NEEDED: {info['needed']}")
print(f"  Defined:   {info['defined']}")
print(f"  Undef:     {info['undef']}")

require(info["cls"] == 32, f"Expected ELF32, got {info['cls']}")
require(info["soname"] == "audio.usb.default.so", f"Bad soname: {info['soname']!r}")
require(e_flags == EXPECTED_ARM32_EFLAGS, f"Bad e_flags: 0x{e_flags:08x} != 0x{EXPECTED_ARM32_EFLAGS:08x}")
require(not debug_secs, f"Unstripped debug sections present: {debug_secs}")
require(info["needed"] == ["libc.so", "libdl.so", "liblog.so"], f"Unexpected DT_NEEDED: {info['needed']}")
require(info["defined"] == ["HMI"], f"Expected only HMI exported, got: {info['defined']}")

allowed_undef = {
    "malloc", "calloc", "realloc", "free", "memcpy", "strlen", "strcmp", "strstr",
    "pthread_mutex_lock", "pthread_mutex_unlock",
    "clock_gettime", "usleep",
    "__stack_chk_guard", "__stack_chk_fail",
    "dlopen", "dlsym", "dlclose", "dlerror",
    "__android_log_print",
}
bad = [s for s in info["undef"] if s not in allowed_undef]
require(not bad, f"Unexpected undefined symbols: {bad}")

# Write build stamp sidecar (hmi_verified stays False until verify_shim_hmi.py passes)
stamp = {
    "zig_version": zig_ver,
    "shim_c_sha256": sha256_file(src),
    "build_script_sha256": sha256_file(os.path.abspath(__file__)),
    "shim_so_sha256": sha256_file(out_so),
    "hmi_verified": False,
    "diag": args.diag,
}
stamp_path = os.path.join(build_dir, "shim_stamp.json")
with open(stamp_path, "w", encoding="utf-8") as f:
    json.dump(stamp, f, indent=2)

print(f"  Diag:      {args.diag}")
print(f"  SHA256:    {stamp['shim_so_sha256']}")
print("[OK] All 32-bit ELF/ABI/strip checks passed!")
