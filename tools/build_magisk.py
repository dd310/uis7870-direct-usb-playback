import argparse
import hashlib
import json
import os
import re
import struct
import sys
import zipfile

tools_dir = os.path.dirname(os.path.abspath(__file__))
repo_root = os.path.dirname(tools_dir)
sys.path.insert(0, tools_dir)
from elf_info import EXPECTED_ZIG_VERSION, require, sha256_file

mod_root = os.path.join(repo_root, "magisk_usb_direct_hifi")
shim_c = os.path.join(tools_dir, "usb_hal_shim.c")
build_shim_py = os.path.join(tools_dir, "build_usb_shim.py")
build_dir = os.path.join(tools_dir, "shim_build", "lib")
built_shim = os.path.join(build_dir, "audio.usb.default.so")
stamp_path = os.path.join(build_dir, "shim_stamp.json")

parser = argparse.ArgumentParser(description="Package uis7870-usb-direct-hifi.zip")
parser.add_argument(
    "--audio-dump",
    default=os.path.join(os.path.dirname(repo_root), "audio_dump"),
    help="Path to extracted audio_dump/ for build-time SHA-256 verification (default: ../audio_dump)",
)
parser.add_argument(
    "--skip-dump-check",
    action="store_true",
    help="Allow packaging without an extracted audio_dump/ (skips customize.sh SHA-256 cross-check)",
)
parser.add_argument(
    "--diag",
    action="store_true",
    help="Package the diagnostic shim (build_usb_shim.py --diag) as uis7870-usb-direct-hifi-diag.zip",
)
args = parser.parse_args()
out_zip = os.path.join(
    os.path.dirname(repo_root), "uis7870-usb-direct-hifi-diag.zip" if args.diag else "uis7870-usb-direct-hifi.zip"
)

# 1. Require freshly compiled & HMI-verified shim via shim_stamp.json (immune to python -O)
require(os.path.exists(built_shim), f"Missing built shim: {built_shim} (run build_usb_shim.py first)")
require(os.path.exists(stamp_path), f"Missing build stamp: {stamp_path} (run build_usb_shim.py + verify_shim_hmi.py)")
stamp = json.load(open(stamp_path, encoding="utf-8"))
require(
    stamp.get("zig_version") == EXPECTED_ZIG_VERSION,
    f"Expected stamp zig_version {EXPECTED_ZIG_VERSION!r}, got {stamp.get('zig_version')!r}",
)
require(stamp.get("hmi_verified") is True, "Shim has not passed verify_shim_hmi.py!")
require(
    stamp.get("diag") is args.diag,
    f"The built shim is {'not ' if args.diag else ''}the diagnostic build: run build_usb_shim.py"
    f"{' --diag' if args.diag else ''} and verify_shim_hmi.py first",
)
require(
    stamp.get("shim_c_sha256") == sha256_file(shim_c),
    "usb_hal_shim.c changed since build_usb_shim.py ran — rebuild and re-verify first!",
)
require(
    stamp.get("build_script_sha256") == sha256_file(build_shim_py),
    "build_usb_shim.py changed since build ran — rebuild and re-verify first!",
)
shim_sha = sha256_file(built_shim)
require(stamp.get("shim_so_sha256") == shim_sha, "audio.usb.default.so SHA-256 mismatch vs stamp!")
print(f"[OK] Verified fresh, HMI-checked shim SHA-256: {shim_sha}")

# 2. Verify customize.sh SHA-256 constants against audio_dump (never skip silently)
cust_path = os.path.join(mod_root, "customize.sh")
require(os.path.exists(cust_path), f"Missing {cust_path}")
cust_text = open(cust_path, "r", encoding="utf-8").read()

dump_base = os.path.join(args.audio_dump, "vendor", "lib")
dump_alsa = os.path.join(dump_base, "libalsautils.so")
dump_usb = os.path.join(dump_base, "hw", "audio.usb.default.so")
dump_policy = os.path.join(args.audio_dump, "system", "system", "lib64", "libaudiopolicymanagercustom.so")
if args.skip_dump_check:
    print(f"[SKIPPED] audio_dump SHA-256 cross-check (--skip-dump-check)")
else:
    for dump_file in (dump_alsa, dump_usb, dump_policy):
        require(
            os.path.exists(dump_file),
            f"audio_dump file missing: {dump_file} "
            f"(pass --audio-dump <path> or --skip-dump-check to build without a ROM dump)",
        )
    stock_alsa = bytearray(open(dump_alsa, "rb").read())
    stock_alsa_sha = hashlib.sha256(stock_alsa).hexdigest()
    stock_usb_sha = sha256_file(dump_usb)

    orig_rates = struct.pack(
        "<13I",
        384000, 192000, 176400, 96000, 88200, 48000, 44100,
        32000, 24000, 22050, 16000, 12000, 8000,
    )
    new_rates = struct.pack(
        "<13I",
        192000, 176400, 96000, 88200, 48000, 44100,
        32000, 24000, 22050, 16000, 12000, 11025, 8000,
    )
    # proxy_scan_rates: push.w {r4-r8,sb,lr}; sub sp, 0x2c (the 6 bytes the patch replaces)
    require(stock_alsa[0x22FC:0x2302] == bytes.fromhex("2de9f0438bb0"), "Unexpected 32-bit proxy_scan_rates prologue")
    require(bytes(stock_alsa[0x1634:0x1634 + 52]) == orig_rates, "Unexpected 32-bit rate table")

    def patch_alsa(data, scan_rates_code):
        out = bytearray(data)
        out[0x22FC:0x22FC + len(scan_rates_code)] = scan_rates_code
        out[0x1634:0x1634 + 52] = new_rates
        return out

    # 1.0-r6 made proxy_scan_rates return 0 (movs r0, #0; bx lr); this version returns -1
    r6_alsa = patch_alsa(stock_alsa, bytes.fromhex("00207047"))
    scan_rates_code = bytes.fromhex("0020c0437047")  # movs r0, #0; mvns r0, r0; bx lr
    patched_alsa = patch_alsa(stock_alsa, scan_rates_code)
    require(patch_alsa(r6_alsa, scan_rates_code) == patched_alsa, "Patching the 1.0-r6 file gives another result")
    patched_alsa_sha = hashlib.sha256(patched_alsa).hexdigest()

    # getHifiOutputForDevices @ file 0x255F4 (64-bit): the 16 bytes that set up and call the "in use"
    # log line are replaced; an output with no active client (mActiveClients begin == end) is skipped
    stock_policy = open(dump_policy, "rb").read()
    policy_site = 0x255F4
    policy_stock_code = bytes.fromhex("60008052e1031aaae2031baaf4720094")
    require(stock_policy[policy_site:policy_site + 16] == policy_stock_code, "Unexpected getHifiOutputForDevices code")
    require(stock_policy.count(policy_stock_code) == 1, "getHifiOutputForDevices patch site is not unique")
    beq_imm19 = ((0x25590 - (policy_site + 8)) >> 2) & 0x7FFFF
    policy_new_code = struct.pack(
        "<4I",
        0xA9400000 | (0x170 // 8) << 15 | 11 << 10 | 8 << 5 | 10,  # ldp x10, x11, [x8, #0x170]
        0xEB000000 | 11 << 16 | 10 << 5 | 31,                       # cmp x10, x11
        0x54000000 | beq_imm19 << 5 | 0x0,                          # b.eq 0x25590
        0xD503201F,                                                 # nop
    )
    patched_policy = stock_policy[:policy_site] + policy_new_code + stock_policy[policy_site + 16:]

    # The installer's own patch lines (printf '<octal bytes>' | dd of="$DST_..." bs=1 seek=<offset>) must
    # write exactly these bytes at these offsets
    patch_lines = re.findall(r"""printf '((?:\\[0-7]{3})+)'[\s\\]*\|\s*dd of="\$(\w+)" bs=1 seek=(\d+) """, cust_text)
    installer_patches = sorted(
        (dst, int(seek), bytes(int(o, 8) for o in re.findall(r"\\([0-7]{3})", octal)))
        for octal, dst, seek in patch_lines
    )
    require(
        installer_patches == sorted([
            ("DST_ALSA", 0x22FC, scan_rates_code),
            ("DST_ALSA", 0x1634, new_rates),
            ("DST_POLICY", policy_site, policy_new_code),
        ]),
        "customize.sh patch lines (bytes or offsets) differ from the checked patches!",
    )

    for var, expected in (
        ("STOCK_ALSA_SHA", stock_alsa_sha),
        ("PATCHED_ALSA_SHA", patched_alsa_sha),
        ("R6_PATCHED_ALSA_SHA", hashlib.sha256(r6_alsa).hexdigest()),
        ("STOCK_USBHAL_SHA", stock_usb_sha),
        ("STOCK_POLICY_SHA", hashlib.sha256(stock_policy).hexdigest()),
        ("PATCHED_POLICY_SHA", hashlib.sha256(patched_policy).hexdigest()),
    ):
        m = re.search(rf'^{var}="([0-9a-f]{{64}})"$', cust_text, re.M)
        require(bool(m) and m.group(1) == expected, f"customize.sh {var} mismatch vs audio_dump!")
    print(f"[OK] Verified customize.sh patch lines and SHA-256 constants against {args.audio_dump}")


def diag_module_prop(data):
    # The same module id (it replaces the normal module when installed); the version and the
    # description say it is the diagnostic build
    text = data.decode("utf-8")
    text, n_ver = re.subn(r"^(version=.+)$", r"\1-diag", text, flags=re.M)
    text, n_desc = re.subn(
        r"^description=",
        "description=DIAGNOSTIC BUILD: bit-perfect CRC and late-write log in logcat (tag usb_hifi_shim); "
        "install the normal zip of the same version to go back. ",
        text,
        flags=re.M,
    )
    require(n_ver == 1 and n_desc == 1, "module.prop needs exactly one version= and one description= line")
    return text.encode("utf-8")


# 3. Package ZIP cleanly (never rewrites source files on disk; LF-normalizes text in memory only)
expected_entries = {
    "META-INF/com/google/android/update-binary",
    "META-INF/com/google/android/updater-script",
    "customize.sh",
    "module.prop",
    "post-fs-data.sh",
    "service.sh",
    "uninstall.sh",
    "files/usb_audio_policy_configuration.xml",
}

with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    seen = set()
    for dp, _, fns in os.walk(mod_root):
        for fn in sorted(fns):
            full = os.path.join(dp, fn)
            rel = os.path.relpath(full, mod_root).replace(os.sep, "/")
            if rel.endswith(".so"):
                continue
            data = open(full, "rb").read().replace(b"\r\n", b"\n")
            if args.diag and rel == "module.prop":
                data = diag_module_prop(data)
            zi = zipfile.ZipInfo(rel)
            zi.compress_type = zipfile.ZIP_DEFLATED
            mode = 0o100755 if (rel.endswith(".sh") or rel.endswith("update-binary")) else 0o100644
            zi.external_attr = mode << 16
            zf.writestr(zi, data)
            seen.add(rel)
            print(f"  {oct(mode)}  {len(data):6d} B  {rel}")

    missing = expected_entries - seen
    require(not missing, f"Missing module files: {missing}")
    extra = seen - expected_entries
    require(not extra, f"Unexpected extra files in magisk_usb_direct_hifi/: {extra}")

    shim_rel = "system/vendor/lib/hw/audio.usb.default.so"
    shim_data = open(built_shim, "rb").read()
    zi = zipfile.ZipInfo(shim_rel)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.external_attr = 0o100644 << 16
    zf.writestr(zi, shim_data)
    print(f"  {oct(0o100644)}  {len(shim_data):6d} B  {shim_rel}")

zip_sha = sha256_file(out_zip)
print(f"\nCreated: {out_zip} ({os.path.getsize(out_zip)} bytes)")
print(f"ZIP SHA256:  {zip_sha}")
print(f"SHIM SHA256: {shim_sha}")
