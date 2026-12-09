#!/usr/bin/env python3
"""Extract the vendor UEFI drivers from a Qualcomm bootloader partition.

xbl_a carries a 3 MiB firmware volume whose main file is a gzip-compressed nested
volume (GUID 1d301fe9-be79-4353-91c2-d23bc959ae0c). Recursing through guided sections
and nested volumes yields the DXE drivers Mu-Silicium needs as board input.
"""
import gzip
import struct
import sys
import uuid
from pathlib import Path

FVH = b"_FVH"
GZIP_GUID = uuid.UUID("1d301fe9-be79-4353-91c2-d23bc959ae0c")
PE32, PE32PLUS, TE, GUIDED, FV_IMAGE = 0x10, 0x14, 0x12, 0x02, 0x17


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u24(b, o):
    return b[o] | (b[o + 1] << 8) | (b[o + 2] << 16)


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


class Extractor:
    def __init__(self, outdir):
        self.out = Path(outdir)
        self.out.mkdir(parents=True, exist_ok=True)
        self.manifest = []
        self.count = 0

    def save(self, blob, fguid, kind, stype):
        if len(blob) < 0x40:
            return
        name = "%03d_%s_%s_%02x.bin" % (self.count, str(fguid)[:8], kind, stype)
        (self.out / name).write_bytes(blob)
        self.manifest.append("%s guid=%s section=%02x size=0x%x" % (name, fguid, stype, len(blob)))
        self.count += 1

    def walk_sections(self, body, fguid):
        off = 0
        while off + 4 <= len(body):
            ssize = u24(body, off)
            stype = body[off + 3]
            if ssize < 4 or off + ssize > len(body):
                break
            payload = body[off + 4:off + ssize]
            if stype in (PE32, PE32PLUS, TE):
                self.save(payload, fguid, "pe", stype)
            elif stype == GUIDED:
                if len(payload) >= 20:
                    sguid = uuid.UUID(bytes_le=payload[0:16])
                    data_offset = u16(payload, 16)
                    data = payload[data_offset:]
                    if sguid == GZIP_GUID:
                        try:
                            data = gzip.decompress(data)
                        except Exception as exc:  # noqa: BLE001
                            print("[gz] failed %s: %s" % (fguid, exc))
                            data = b""
                        if data:
                            self.walk_any(data, fguid)
            elif stype == FV_IMAGE:
                self.walk_any(payload, fguid)
            off += (ssize + 3) & ~3

    def walk_any(self, data, fguid):
        idx = data.find(FVH)
        if idx >= 0 and idx >= 0x28:
            self.walk_fv(data, idx - 0x28, fguid)
        else:
            self.walk_sections(data, fguid)

    def walk_fv(self, data, start, parent=None):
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
            size = u24(data, off + 20)
            if size < 24 or off + size > end:
                break
            self.walk_sections(data[off + 24:off + size], fguid)
            off += (size + 7) & ~7


def main(src, outdir):
    data = Path(src).read_bytes()
    ex = Extractor(outdir)
    off = 0
    while True:
        idx = data.find(FVH, off)
        if idx < 0:
            break
        ex.walk_fv(data, idx - 0x28)
        off = idx + 4
    (ex.out / "manifest.txt").write_text("\n".join(ex.manifest) + "\n")
    print("[done] %d images" % ex.count)
    for line in ex.manifest[:50]:
        print("  " + line)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
