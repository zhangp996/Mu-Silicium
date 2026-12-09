#!/usr/bin/env python3
"""Build the board's vendor driver package from the phone's own XBL volume.

Reads the platform's APRIORI.inc / DXE.inc module lists, matches each required
QcomPkg module to the PE image extracted from xbl_a (module name comes from the
build path embedded in every Qualcomm driver), and writes the standard EDK II
binary INF + .efi pair under Binaries/<device>/QcomPkg/Drivers/<Name>/.
"""
import re
import struct
import sys
import uuid
from pathlib import Path

GZIP_GUID = uuid.UUID("1d301fe9-be79-4353-91c2-d23bc959ae0c")
MODULE_TYPE_BY_FFS = {0x07: "DXE_DRIVER", 0x09: "DXE_DRIVER", 0x0A: "DXE_DRIVER", 0x0B: None}
BUILD_PATH = re.compile(r"QcomPkg/(?:Drivers|Library)/([A-Za-z0-9_]+)/")


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u24(b, o):
    return b[o] | (b[o + 1] << 8) | (b[o + 2] << 16)


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def walk_sections(body, fguid, ftype, sink, path_hint=""):
    off = 0
    while off + 4 <= len(body):
        ssize = u24(body, off)
        stype = body[off + 3]
        if ssize < 4 or off + ssize > len(body):
            break
        payload = body[off + 4:off + ssize]
        if stype in (0x10, 0x12) and payload[:2] == b"MZ":
            name = ""
            m = BUILD_PATH.search(payload[:262144].decode("latin-1", "ignore"))
            if m:
                name = m.group(1)
            sink.append({"guid": str(fguid), "name": name, "ffs_type": ftype, "data": payload})
        elif stype == 0x02 and len(payload) >= 20:
            if uuid.UUID(bytes_le=payload[0:16]) == GZIP_GUID:
                data_offset = u16(payload, 16)
                import gzip
                try:
                    data = gzip.decompress(payload[max(0, data_offset - 4):])
                except Exception:  # noqa: BLE001
                    data = b""
                if data:
                    walk_any(data, fguid, sink)
        elif stype == 0x17:
            walk_any(payload, fguid, sink)
        off += (ssize + 3) & ~3


def walk_fv(data, start, sink):
    try:
        fv_len = u64(data, start + 0x20)
        header_len = u16(data, start + 0x30)
    except Exception:  # noqa: BLE001
        return
    if fv_len <= 0 or fv_len > len(data) - start:
        return
    off = start + header_len
    end = start + fv_len
    while off + 24 <= end:
        if data[off:off + 24] == b"\xff" * 24:
            break
        fguid = uuid.UUID(bytes_le=data[off:off + 16])
        ftype = data[off + 18]
        size = u24(data, off + 20)
        if size < 24 or off + size > end:
            break
        walk_sections(data[off + 24:off + size], fguid, ftype, sink)
        off += (size + 7) & ~7


def walk_any(data, fguid, sink):
    idx = data.find(b"_FVH")
    if idx >= 0x28:
        walk_fv(data, idx - 0x28, sink)
    else:
        walk_sections(data, fguid, 0x07, sink)


def collect(src):
    data = Path(src).read_bytes()
    images = []
    off = 0
    while True:
        idx = data.find(b"_FVH", off)
        if idx < 0:
            break
        walk_fv(data, idx - 0x28, images)
        off = idx + 4
    return images


def required_modules(platform_pkg):
    names = []
    for inc in ("APRIORI.inc", "DXE.inc", "RAW.inc"):
        p = platform_pkg / "Include" / inc
        if not p.exists():
            continue
        for m in re.finditer(r"Binaries/[^/]+/QcomPkg/Drivers/([A-Za-z0-9_]+)/([A-Za-z0-9_]+)\.inf",
                             p.read_text()):
            pair = (m.group(1), m.group(2))
            if pair not in names:
                names.append(pair)
    return names


def main(src, platform_pkg, device, out_root):
    images = collect(src)
    by_name = {}
    for img in images:
        if img["name"] and img["name"].lower() not in by_name:
            by_name[img["name"].lower()] = img
    desired = required_modules(Path(platform_pkg))
    out = Path(out_root) / device / "QcomPkg" / "Drivers"
    written, missing = [], []
    for dirname, infname in desired:
        name = dirname
        img = by_name.get(name.lower())
        if not img:
            img = by_name.get(infname.lower())
        if not img:
            # Some vendor images carry the module name only in their strings, not as a
            # build path; match on the name itself as a fallback.
            needles = (name.encode(), name.encode("utf-16-le"),
                       infname.encode(), infname.encode("utf-16-le"))
            for cand in images:
                if any(n in cand["data"] for n in needles):
                    img = cand
                    break
        if not img:
            missing.append(dirname + "/" + infname)
            continue
        d = out / dirname
        d.mkdir(parents=True, exist_ok=True)
        (d / (infname + ".efi")).write_bytes(img["data"])
        module_type = MODULE_TYPE_BY_FFS.get(img["ffs_type"]) or "DXE_DRIVER"
        (d / (infname + ".inf")).write_text(
            "## @file\n"
            "# Binary vendor driver extracted from the IN2020's own XBL volume.\n"
            "##\n\n"
            "[Defines]\n"
            "  INF_VERSION    = 0x00010005\n"
            "  BASE_NAME      = %s\n"
            "  FILE_GUID      = %s\n"
            "  MODULE_TYPE    = %s\n"
            "  VERSION_STRING = 1.0\n\n"
            "[Binaries]\n"
            "  PE32|%s.efi|*\n" % (infname, img["guid"], module_type, infname))
        written.append(dirname + "/" + infname)
    print("[binaries] written %d, missing %d" % (len(written), len(missing)))
    if missing:
        print("[binaries] missing:", " ".join(missing))
    (Path(out_root) / device / "missing.txt").write_text("\n".join(missing) + "\n")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4])
