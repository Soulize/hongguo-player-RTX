#!/usr/bin/env python3
"""红果客户端 (hgplayer) 内嵌前端资源读写工具.

Wails/Wails v2 前端以 Go `embed.FS` 形式编译进 PE。Go 链接器把 []embed.file
放在 .rdata 中，每条记录 48 字节:

    offset +0x00  char*  name
    offset +0x08  size_t nameLen
    offset +0x10  char*  data
    offset +0x18  size_t dataLen
    offset +0x20  byte[16] hash  (Go embed 的 truncated SHA-256 槽位)

名称与数据都指向 .rdata 内的只读字符串, 这些指针在 .reloc 中有对应的
IMAGE_REL_BASED_DIR64 条目, 因此可在不破坏 PE 的前提下重新指向新数据。

本工具提供:
    list    列出现有资源
    extract 按表精确导出资源
    patch   用新资源替换/追加, 重写表与新数据段, 并同步更新
            section 头 / SizeOfImage / 重定位表 / 校验和

资源表定位不依赖写死的偏移: 通过扫描 .rdata 中所有形如
{ptr,name,ptr,ptr,ptr,ptr,ptr,ptr} 的 48 字节记录来识别。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys

IMAGE_REL_BASED_HIGHLOW = 3
IMAGE_REL_BASED_DIR64 = 10
SCN_CNT_CODE = 0x00000020
SCN_CNT_INITIALIZED_DATA = 0x00000040
SCN_MEM_READ = 0x40000000
SCN_MEM_WRITE = 0x80000000
SCN_MEM_EXECUTE = 0x20000000


class PEError(RuntimeError):
    pass


class PE:
    """最小 PE64 读写器, 只覆盖本工具需要的字段。"""

    def __init__(self, path: str):
        self.path = path
        with open(path, "rb") as f:
            self.buf = bytearray(f.read())
        d = self.buf
        if d[:2] != b"MZ":
            raise PEError("not a PE (missing MZ)")
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        if d[pe:pe + 4] != b"PE\0\0":
            raise PEError("not a PE (missing PE signature)")
        self.pe_off = pe
        self.coff = pe + 4
        self.opt = pe + 24
        magic = struct.unpack_from("<H", d, self.opt)[0]
        if magic != 0x20B:
            raise PEError(f"only PE32+ supported, found magic {magic:#x}")
        self.nsec = struct.unpack_from("<H", d, self.coff + 2)[0]
        self.optsize = struct.unpack_from("<H", d, self.coff + 16)[0]
        self.image_base = struct.unpack_from("<Q", d, self.opt + 24)[0]
        self.file_align = struct.unpack_from("<I", d, self.opt + 36)[0]
        self.sect_align = struct.unpack_from("<I", d, self.opt + 32)[0]
        self.sect_table = self.opt + self.optsize
        self.sections = []
        for i in range(self.nsec):
            o = self.sect_table + i * 40
            self.sections.append({
                "index": i,
                "name": d[o:o + 8].rstrip(b"\0").decode("latin1"),
                "vsize": struct.unpack_from("<I", d, o + 8)[0],
                "va": struct.unpack_from("<I", d, o + 12)[0],
                "rawsize": struct.unpack_from("<I", d, o + 16)[0],
                "rawptr": struct.unpack_from("<I", d, o + 20)[0],
                "chars": struct.unpack_from("<I", d, o + 36)[0],
                "hdr_off": o,
            })

    # ---------- 地址换算 ----------
    def va_to_off(self, va: int) -> int:
        rva = va - self.image_base
        for s in self.sections:
            span = max(s["vsize"], s["rawsize"])
            if s["va"] <= rva < s["va"] + span:
                delta = rva - s["va"]
                if delta >= s["rawsize"]:
                    raise PEError(f"va {va:#x} points into uninitialized tail of {s['name']}")
                return s["rawptr"] + delta
        raise PEError(f"va {va:#x} not inside any section")

    def off_to_rva(self, off: int) -> int:
        for s in self.sections:
            if s["rawptr"] <= off < s["rawptr"] + s["rawsize"]:
                return s["va"] + (off - s["rawptr"])
        raise PEError(f"file offset {off:#x} not inside any section")

    def section_by_name(self, name: str) -> dict:
        for s in self.sections:
            if s["name"] == name:
                return s
        raise PEError(f"section {name!r} not found")

    def read_at(self, va: int, length: int) -> bytes:
        """Go 字符串无 NUL 终止符, 必须按显式长度读取 (相邻字面量直接拼接)。"""
        off = self.va_to_off(va)
        if length <= 0 or length > 4096:
            raise PEError(f"implausible string length {length} at va {va:#x}")
        end = off + length
        if end > len(self.buf):
            raise PEError(f"string at va {va:#x} crosses end of file")
        return bytes(self.buf[off:end])

    # ---------- 资源表 ----------
    def find_embed_table(self) -> list[dict]:
        """在 .rdata 中识别 Go embed.file 数组.

        识别条件: 连续记录中 name 指针指向 rdata 且 nameLen 合理,
        内容形如 frontend/... 或 assets/...; 记录之间紧密相邻(48 字节)。
        """
        rd = self.section_by_name(".rdata")
        start = rd["rawptr"]
        end = rd["rawptr"] + rd["rawsize"]
        hits: list[tuple[int, list[dict]]] = []
        off = start
        # 粗略扫描: 每条记录必须 8 字节对齐
        while off + 48 <= end:
            (nptr, nlen, dptr, dlen) = struct.unpack_from("<QQQQ", self.buf, off)
            ok = False
            name = b""
            if nlen and 0 < nlen < 200 and nptr >= self.image_base:
                try:
                    name = self.read_at(nptr, nlen)
                except PEError:
                    name = b""
                if name and all(0x20 <= c < 0x7F for c in name) and (
                    name.startswith(b"frontend/") or name.startswith(b"assets/")
                    or name.startswith(b"dist/") or name.startswith(b"static/")
                ):
                    ok = True
            if not ok:
                off += 1
                continue
            recs = []
            cur = off
            while cur + 48 <= end:
                (nptr, nlen, dptr, dlen) = struct.unpack_from("<QQQQ", self.buf, cur)
                try:
                    name = self.read_at(nptr, nlen)
                except PEError:
                    break
                if not name or not all(0x20 <= c < 0x7F for c in name):
                    break
                if dlen:
                    try:
                        self.va_to_off(dptr)
                    except PEError:
                        break
                    if dptr < self.image_base:
                        break
                recs.append({
                    "rec_off": cur,
                    "name": name.decode("utf-8", "replace"),
                    "name_ptr": nptr,
                    "data_ptr": dptr,
                    "data_len": dlen,
                })
                cur += 48
            if len(recs) >= 2:
                hits.append((off, recs))
                off = cur
            else:
                off += 1
        if not hits:
            raise PEError("Go embed.file table not found")
        # Codec helpers and the Wails frontend can each have their own embed.FS.
        # Select the application frontend by its complete entry path, never by
        # which unrelated table happens to contain the most files.
        frontends = [hit for hit in hits if any(
            record["name"] == "frontend/dist/index.html" for record in hit[1])]
        if len(frontends) == 1:
            return frontends[0][1]
        if len(hits) == 1:
            return hits[0][1]
        raise PEError(f"ambiguous frontend embed tables: {[(hex(o), len(r)) for o, r in hits]}")

    def read_resource(self, rec: dict) -> bytes:
        if rec["data_len"] == 0:
            return b""
        off = self.va_to_off(rec["data_ptr"])
        return bytes(self.buf[off:off + rec["data_len"]])

    # ---------- 重定位 ----------
    def reloc_entries(self) -> tuple[int, int, int, list[dict]]:
        """返回 (reloc section rawptr, rawsize, va, blocks)."""
        rel = self.section_by_name(".reloc")
        p = rel["rawptr"]
        end = p + rel["rawsize"]
        blocks = []
        while p + 8 <= end:
            page, bsize = struct.unpack_from("<II", self.buf, p)
            if bsize == 0:
                break
            entries = []
            q = p + 8
            while q < p + bsize:
                e = struct.unpack_from("<H", self.buf, q)[0]
                q += 2
                if e == 0:
                    continue
                entries.append({"typ": e >> 12, "off": e & 0xFFF, "slot_off": q - 2})
            blocks.append({"page_rva": page, "size": bsize, "entries": entries, "hdr_off": p})
            p += bsize
        return rel["rawptr"], rel["rawsize"], rel["va"], blocks


def sha16(data: bytes) -> bytes:
    return hashlib.sha256(data).digest()[:16]


def cmd_list(pe: PE, args) -> int:
    recs = pe.find_embed_table()
    print(f"embed table: {len(recs)} records @ file 0x{recs[0]['rec_off']:x} "
          f"(rva 0x{pe.off_to_rva(recs[0]['rec_off']):x})")
    for r in recs:
        print(f"  {r['name']:<52} len={r['data_len']:>9} data_va=0x{r['data_ptr']:x}")
    return 0


def cmd_extract(pe: PE, args) -> int:
    recs = pe.find_embed_table()
    outdir = args.out
    os.makedirs(outdir, exist_ok=True)
    manifest = []
    for r in recs:
        if r["data_len"] == 0:
            continue
        data = pe.read_resource(r)
        rel = os.path.relpath(r["name"], args.strip_prefix) if args.strip_prefix else r["name"]
        dst = os.path.join(outdir, *rel.split("/"))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as f:
            f.write(data)
        manifest.append({
            "name": r["name"],
            "path": os.path.relpath(dst, outdir).replace("\\", "/"),
            "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        })
        print(f"  extracted {r['name']} -> {dst} ({len(data)} bytes)")
    if args.manifest:
        with open(args.manifest, "w", encoding="utf-8") as f:
            json.dump({"source": os.path.abspath(pe.path), "files": manifest}, f, indent=2)
        print(f"manifest -> {args.manifest}")
    return 0


def _align_up(value: int, align: int) -> int:
    return (value + align - 1) // align * align


NEW_SECT_NAME = b".hgp\0\0\0\0"


def cmd_patch(pe: PE, args) -> int:
    """把新资源写进一个新增的只读 section, 再改表记录指向它。

    不能原地扩展 .rdata: 它与 .data 的虚拟地址之间只剩 0xB60 字节, 页对齐后
    没有可用空间。新增 section 同时避免改动既有 section 的 RVA, 因此除了表记录
    本身, 不影响任何既有代码/数据的重定位。
    """
    d = pe.buf
    recs = pe.find_embed_table()
    by_name = {r["name"]: r for r in recs}

    updates: dict[str, bytes] = {}
    for spec in args.set:
        if "=" not in spec:
            raise PEError(f"bad --set {spec!r}, expected NAME=FILE")
        name, path = spec.split("=", 1)
        if name not in by_name:
            raise PEError(f"unknown resource {name!r}; see `list`")
        with open(path, "rb") as f:
            updates[name] = f.read()
    if not updates:
        raise PEError("nothing to patch; pass --set name=file")

    # 已有 .hgp section 时复用(支持对已打补丁的文件再次修改)
    existing = next((s for s in pe.sections if s["name"] == ".hgp"), None)
    if existing is not None:
        raise PEError("target already contains a .hgp section; patch the pristine binary instead")

    if pe.nsec >= 96:
        raise PEError("no section header room")

    sect_align, file_align = pe.sect_align, pe.file_align

    # ---- 组装新 section 内容 ----
    blob = bytearray()
    placements: dict[str, tuple[int, int]] = {}
    for name, data in updates.items():
        while len(blob) % 16:
            blob += b"\0"
        placements[name] = (len(blob), len(data))
        blob += data
    while len(blob) % 16:
        blob += b"\0"
    raw_size = _align_up(len(blob), file_align)
    blob += b"\0" * (raw_size - len(blob))

    # 新 section 的 VA 接在镜像末尾
    last_end = max(s["va"] + _align_up(max(s["vsize"], s["rawsize"]), sect_align)
                   for s in pe.sections)
    new_rva = _align_up(last_end, sect_align)
    new_raw = _align_up(max(s["rawptr"] + s["rawsize"] for s in pe.sections), file_align)

    out = bytearray(d)
    if len(out) < new_raw:
        out += b"\0" * (new_raw - len(out))
    out += blob

    # ---- 新增 section 头 ----
    hdr_off = pe.sect_table + pe.nsec * 40
    if hdr_off + 40 > struct.unpack_from("<I", d, pe.opt + 60)[0]:
        raise PEError("no room for an extra section header (SizeOfHeaders)")
    struct.pack_into("<8sIIIIIIHHI", out, hdr_off,
                     NEW_SECT_NAME, len(blob), new_rva, raw_size, new_raw,
                     0, 0, 0, 0,
                     SCN_CNT_INITIALIZED_DATA | SCN_MEM_READ)
    struct.pack_into("<H", out, pe.coff + 2, pe.nsec + 1)

    # ---- 改表记录: 数据指针指向新 section ----
    # 这些槽位在原 .reloc 中已有 DIR64 条目, 加载器会自行加上实际基址偏移。
    for name, (delta_in_blob, ln) in placements.items():
        rec = by_name[name]
        base_va = pe.image_base + new_rva + delta_in_blob
        struct.pack_into("<Q", out, rec["rec_off"] + 16, base_va)
        struct.pack_into("<Q", out, rec["rec_off"] + 24, ln)
        struct.pack_into("<16s", out, rec["rec_off"] + 32, sha16(updates[name]))
        _assert_relocated(pe, rec["rec_off"] + 16)

    # ---- 更新 SizeOfImage ----
    size_image = _align_up(new_rva + len(blob), sect_align)
    struct.pack_into("<I", out, pe.opt + 56, size_image)

    # ---- 校验和 ----
    struct.pack_into("<I", out, pe.opt + 64, 0)
    struct.pack_into("<I", out, pe.opt + 64, compute_pe_checksum(out, pe.opt + 64))

    with open(args.out, "wb") as f:
        f.write(out)
    print(f"patched -> {args.out}")
    for name, (off, ln) in placements.items():
        print(f"  {name} -> va {pe.image_base + new_rva + off:#x}, {ln} bytes")
    print(f"  new section .hgp: va {pe.image_base + new_rva:#x}, raw {new_raw:#x}, "
          f"{raw_size} bytes, SizeOfImage {size_image:#x}")
    return 0


def _assert_relocated(pe: PE, slot_off: int) -> None:
    """确认表记录的数据指针槽位在 .reloc 中有 DIR64 条目, 否则 ASLR 下会失效。"""
    slot_rva = pe.off_to_rva(slot_off)
    page, off = slot_rva & ~0xFFF, slot_rva & 0xFFF
    _, _, _, blocks = pe.reloc_entries()
    for b in blocks:
        if b["page_rva"] == page:
            for e in b["entries"]:
                if e["off"] == off:
                    if e["typ"] != IMAGE_REL_BASED_DIR64:
                        raise PEError(f"unexpected reloc type {e['typ']} at rva {slot_rva:#x}")
                    return
    raise PEError(f"no relocation covers table slot at rva {slot_rva:#x}; patch would break under ASLR")


def compute_pe_checksum(buf: bytes | bytearray, checksum_off: int) -> int:
    total = 0
    length = len(buf)
    i = 0
    while i + 1 < length:
        if i == checksum_off or i == checksum_off + 2:
            w = 0
        else:
            w = buf[i] | (buf[i + 1] << 8)
        total += w
        total = (total & 0xFFFF) + (total >> 16)
        i += 2
    if i < length:
        total += buf[i]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return (total + length) & 0xFFFFFFFF


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("target", help="原始 exe 路径")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("list", help="列出内嵌资源")
    p.set_defaults(fn=cmd_list)

    p = sub.add_parser("extract", help="导出内嵌资源")
    p.add_argument("--out", required=True)
    p.add_argument("--strip-prefix", default="frontend/dist")
    p.add_argument("--manifest")
    p.set_defaults(fn=cmd_extract)

    p = sub.add_parser("patch", help="替换资源并产出新 exe")
    p.add_argument("--set", action="append", default=[], metavar="NAME=FILE")
    p.add_argument("--out", required=True)
    p.set_defaults(fn=cmd_patch)

    args = ap.parse_args(argv)
    try:
        pe = PE(args.target)
        return args.fn(pe, args)
    except PEError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
