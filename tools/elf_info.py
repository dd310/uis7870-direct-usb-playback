import hashlib
import struct
import sys

EXPECTED_ZIG_VERSION = "0.13.0"


def require(cond, msg):
    if not cond:
        print(f"ERROR: {msg}", file=sys.stderr)
        sys.exit(1)


def sha256_file(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def parse_elf(path):
    with open(path, "rb") as f:
        data = f.read()
    require(len(data) >= 52 and data[:4] == b"\x7fELF", f"Not ELF: {path}")
    require(data[4] == 1, f"Expected ELF32, got class byte {data[4]}: {path}")
    e_shoff = struct.unpack_from("<I", data, 32)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 46)
    sections = []
    for i in range(e_shnum):
        sh = struct.unpack_from("<IIIIII", data, e_shoff + i * e_shentsize)
        sections.append({"name_off": sh[0], "offset": sh[4], "size": sh[5]})

    shstr = sections[e_shstrndx]
    shstr_bytes = data[shstr["offset"]:shstr["offset"] + shstr["size"]]
    sec_by_name = {}
    for s in sections:
        end = shstr_bytes.find(b"\x00", s["name_off"])
        s["name"] = shstr_bytes[s["name_off"]:end].decode("utf-8", "replace")
        sec_by_name[s["name"]] = s

    needed = []
    soname = ""
    if ".dynamic" in sec_by_name and ".dynstr" in sec_by_name:
        dyn = sec_by_name[".dynamic"]
        dstr = sec_by_name[".dynstr"]
        dstr_bytes = data[dstr["offset"]:dstr["offset"] + dstr["size"]]
        for off in range(dyn["offset"], dyn["offset"] + dyn["size"], 8):
            tag, val = struct.unpack_from("<iI", data, off)
            if tag == 0:
                break
            if tag == 1:
                end = dstr_bytes.find(b"\x00", val)
                needed.append(dstr_bytes[val:end].decode("utf-8", "replace"))
            elif tag == 14:
                end = dstr_bytes.find(b"\x00", val)
                soname = dstr_bytes[val:end].decode("utf-8", "replace")

    defined_syms = []
    undef_syms = []
    if ".dynsym" in sec_by_name and ".dynstr" in sec_by_name:
        dsym = sec_by_name[".dynsym"]
        dstr = sec_by_name[".dynstr"]
        dstr_bytes = data[dstr["offset"]:dstr["offset"] + dstr["size"]]
        for off in range(dsym["offset"], dsym["offset"] + dsym["size"], 16):
            st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", data, off)
            if st_name == 0:
                continue
            end = dstr_bytes.find(b"\x00", st_name)
            name = dstr_bytes[st_name:end].decode("utf-8", "replace")
            if st_shndx == 0:
                undef_syms.append(name)
            else:
                defined_syms.append(name)

    return {
        "soname": soname,
        "needed": needed,
        "defined": defined_syms,
        "undef": undef_syms,
        "sections": sec_by_name,
        "data": data,
    }
