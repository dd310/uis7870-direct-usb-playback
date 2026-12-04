import json
import os
import struct
import sys

tools_dir = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, tools_dir)
from elf_info import require, sha256_file

build_dir = os.path.join(tools_dir, "shim_build", "lib")
path = os.path.join(build_dir, "audio.usb.default.so")
stamp_path = os.path.join(build_dir, "shim_stamp.json")

require(os.path.exists(path), f"Missing shim binary: {path}")
require(os.path.exists(stamp_path), f"Missing build stamp: {stamp_path}")

data = open(path, "rb").read()
require(data[:4] == b"\x7fELF" and data[4] == 1, f"Not 32-bit ELF: {path}")
e_type, e_mach = struct.unpack_from("<HH", data, 16)
e_phoff, e_shoff, e_flags = struct.unpack_from("<III", data, 28)
e_phent, e_phnum, e_shent, e_shnum, e_shstr = struct.unpack_from("<HHHHH", data, 42)
require(e_type == 3, f"Not ET_DYN: {e_type}")
require(e_mach == 40, f"Not EM_ARM: {e_mach}")
require(e_flags == 0x05000200, f"Unexpected ARM e_flags: 0x{e_flags:08x}")

loads = []
for i in range(e_phnum):
    pt, po, pv, pp, pf, pm, pfl, pa = struct.unpack_from("<IIIIIIII", data, e_phoff + i * e_phent)
    if pt == 1:
        loads.append((pv, pf, po))


def v2f(va):
    for v, f, o in loads:
        if v <= va < v + f:
            return o + (va - v)
    return None


secs = [struct.unpack_from("<IIIIIIIIII", data, e_shoff + i * e_shent) for i in range(e_shnum)]
shstr_b = data[secs[e_shstr][4]:secs[e_shstr][4] + secs[e_shstr][5]]
smap = {shstr_b[s[0]:shstr_b.find(b"\x00", s[0])].decode(): s for s in secs}

debug_secs = [k for k in smap if k.startswith(".debug")]
require(not debug_secs, f"Unstripped debug sections: {debug_secs}")

ds, dstr = smap[".dynsym"], smap[".dynstr"]
dstr_b = data[dstr[4]:dstr[4] + dstr[5]]
hmi_va = None
hmi_sz = None
for off in range(ds[4], ds[4] + ds[5], 16):
    st_name, st_val, st_sz, st_info, st_oth, st_sh = struct.unpack_from("<IIIBBH", data, off)
    if dstr_b[st_name:dstr_b.find(b"\x00", st_name)] == b"HMI":
        hmi_va, hmi_sz = st_val, st_sz
        break

require(hmi_va is not None, "HMI symbol not found in .dynsym!")
require(hmi_sz == 128, f"Expected 32-bit HMI size 128, got {hmi_sz}")

fo = v2f(hmi_va)
require(fo is not None, f"HMI vaddr 0x{hmi_va:x} not in PT_LOAD")
tag, mv, hv, id_p, name_p, auth_p, methods_p = struct.unpack_from("<IHHIIII", data, fo)
require(tag == 0x48574D54, f"Bad HMI tag: 0x{tag:08x}")
require(mv == 0x0001 and hv == 0x0100, f"Bad HMI versions: mod=0x{mv:x} hal=0x{hv:x}")

rel_targets = set()
if ".rel.dyn" in smap:
    rd = smap[".rel.dyn"]
    for off in range(rd[4], rd[4] + rd[5], 8):
        r_off, r_info = struct.unpack_from("<II", data, off)
        r_type = r_info & 0xFF
        if r_type == 23:  # R_ARM_RELATIVE
            rel_targets.add(r_off)

methods_slot = hmi_va + 0x14
require(methods_slot in rel_targets, f"HMI.methods @ 0x{methods_slot:x} missing R_ARM_RELATIVE relocation!")
require(methods_p != 0 and v2f(methods_p) is not None, f"Invalid HMI.methods target: 0x{methods_p:x}")

open_fn = struct.unpack_from("<I", data, v2f(methods_p))[0]
require(methods_p in rel_targets, f"methods->open @ 0x{methods_p:x} missing R_ARM_RELATIVE relocation!")
text_sec = smap[".text"]
text_start, text_end = text_sec[3], text_sec[3] + text_sec[5]
mode_str = "Thumb" if (open_fn & 1) else "ARM"
require(text_start <= (open_fn & ~1) < text_end, f"methods->open 0x{open_fn:x} outside .text [0x{text_start:x}, 0x{text_end:x})")

# Stamp hmi_verified=True only if the binary hash matches the build stamp
stamp = json.load(open(stamp_path, encoding="utf-8"))
cur_sha = sha256_file(path)
require(cur_sha == stamp.get("shim_so_sha256"), "Shim SHA-256 mismatch vs shim_stamp.json")
stamp["hmi_verified"] = True
with open(stamp_path, "w", encoding="utf-8") as f:
    json.dump(stamp, f, indent=2)

print(
    f"[OK] 32-bit HMI @ 0x{hmi_va:x} sz={hmi_sz} tag=0x{tag:08x} "
    f"mod=0x{mv:04x} hal=0x{hv:04x} methods=0x{methods_p:x} open=0x{open_fn:x} ({mode_str}, relocs + stripped verified)"
)
