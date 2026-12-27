#!/usr/bin/env python3
"""Convert a CBMF (v2) bitmap font into a self-contained C header.

The generated header exposes a *Unicode-codepoint* indexed glyph table, so the
firmware can decode UTF-8 once and look glyphs up directly - no GB2312 codec is
needed at runtime.

Format reference: ChineseBitMapMaster/docs/FORMAT.md (CBMF v2).

Usage:
    python tools/cbm2header.py <input.cbm> <output.h> [options]

Options:
    --prefix NAME     Symbol prefix, default "zh_font"
    --no-ascii        Drop the single-byte (ASCII) range, default keeps it
    --drop-blank      Drop glyphs whose bitmap is entirely empty
    --guard NAME      Include guard, default derived from the output file name
"""

from __future__ import annotations

import argparse
import datetime as _dt
import pathlib
import struct
import sys
import zlib

HEADER_SIZE = 48
RANGE_SIZE = 12

ENC_NAMES = {
    0: "single-byte",
    1: "gb2312",
    2: "gbk",
    3: "big5",
    4: "shift-jis",
    5: "euc-kr",
    6: "utf-8",
}

# Python codec per CBMF encoding id (only the ones we can map to Unicode).
ENC_CODECS = {0: "latin-1", 1: "gb2312", 2: "gbk", 3: "big5", 4: "shift_jis", 5: "euc_kr"}


class CbmError(RuntimeError):
    pass


class CbmFont:
    def __init__(self, raw: bytes) -> None:
        if len(raw) < HEADER_SIZE:
            raise CbmError("file is shorter than the 48-byte header")
        if raw[0:4] != b"CBMF":
            raise CbmError("bad magic, expected 'CBMF'")

        (self.version,
         self.flags,
         self.width,
         self.height,
         self.bytes_per_glyph,
         self.glyph_count,
         self.encoding,
         self.range_count,
         self.data_offset,
         self.index_offset,
         self.index_count,
         self.crc32,
         self.file_size) = struct.unpack_from("<BBBBHIBBIIIII", raw, 4)

        if self.version != 2:
            raise CbmError(f"unsupported version {self.version}, expected 2")
        expected_bpg = (self.width + 7) // 8 * self.height
        if self.bytes_per_glyph != expected_bpg:
            raise CbmError(
                f"bytes_per_glyph={self.bytes_per_glyph} contradicts {self.width}x{self.height}"
            )
        if self.file_size != len(raw):
            raise CbmError(f"file_size field {self.file_size} != actual {len(raw)}")
        if zlib.crc32(raw[HEADER_SIZE:]) & 0xFFFFFFFF != self.crc32:
            raise CbmError("crc32 mismatch, file is corrupt")

        self.data_offset = self.data_offset or HEADER_SIZE + RANGE_SIZE * self.range_count
        glyph_bytes = self.glyph_count * self.bytes_per_glyph
        if self.data_offset + glyph_bytes > len(raw):
            raise CbmError("glyph data runs past end of file")

        self._raw = raw
        self.ranges = self._parse_ranges()

    def _parse_ranges(self):
        out = []
        for i in range(self.range_count):
            hi_min, hi_max, lo_min, lo_max, glyph_off, _res = struct.unpack_from(
                "<BBBBII", self._raw, HEADER_SIZE + RANGE_SIZE * i
            )
            if hi_min == 0 and hi_max == 0:
                slots = lo_max - lo_min + 1
                kind = "single-byte"
            else:
                slots = (hi_max - hi_min + 1) * (lo_max - lo_min + 1)
                kind = "double-byte"
            if (lo_max < lo_min) or (kind == "double-byte" and hi_max < hi_min):
                raise CbmError(f"range {i} has inverted bounds")
            if kind == "double-byte" and lo_max > 0xFE:
                raise CbmError(f"range {i} lo_max {lo_max:#04x} exceeds 0xFE")
            out.append(
                dict(hi_min=hi_min, hi_max=hi_max, lo_min=lo_min, lo_max=lo_max,
                     glyph_offset=glyph_off, slots=slots, kind=kind)
            )
        return out

    # -- glyph access -----------------------------------------------------
    def glyph_bytes(self, idx: int) -> bytes:
        off = self.data_offset + idx * self.bytes_per_glyph
        return self._raw[off: off + self.bytes_per_glyph]

    def lsb_first(self) -> bool:
        return bool(self.flags & 0x01)

    def inverted(self) -> bool:
        return bool(self.flags & 0x02)

    # -- code point enumeration -------------------------------------------
    def iter_codepoints(self, include_ascii: bool):
        """Yield (codepoint, glyph_index) for every slot this format can name."""
        codec = ENC_CODECS.get(self.encoding)
        if codec is None:
            raise CbmError(
                f"encoding {self.encoding} ({ENC_NAMES.get(self.encoding, '?')}) "
                "is not mappable to Unicode by this tool"
            )

        for rng in self.ranges:
            if rng["kind"] == "single-byte":
                if rng["hi_min"] == 0 and not include_ascii:
                    continue
                for lo in range(rng["lo_min"], rng["lo_max"] + 1):
                    idx = rng["glyph_offset"] + (lo - rng["lo_min"])
                    try:
                        cp = ord(bytes([lo]).decode(codec))
                    except UnicodeDecodeError:
                        continue
                    yield cp, idx
            else:
                for hi in range(rng["hi_min"], rng["hi_max"] + 1):
                    for lo in range(rng["lo_min"], rng["lo_max"] + 1):
                        idx = (rng["glyph_offset"]
                               + (hi - rng["hi_min"]) * (rng["lo_max"] - rng["lo_min"] + 1)
                               + (lo - rng["lo_min"]))
                        try:
                            cp = ord(bytes([hi, lo]).decode(codec))
                        except UnicodeDecodeError:
                            continue  # unassigned slot in the code page
                        yield cp, idx


def build_records(font: CbmFont, include_ascii: bool, drop_blank: bool):
    records = {}
    duplicates = 0
    blanks = 0
    for cp, idx in font.iter_codepoints(include_ascii):
        if cp > 0xFFFF:
            continue  # BMP only: index table is uint16_t
        if cp in records:
            duplicates += 1
            continue
        bits = font.glyph_bytes(idx)
        if drop_blank and not any(bits):
            blanks += 1
            continue
        records[cp] = bits
    ordered = sorted(records.items())
    return ordered, duplicates, blanks


def render_header(font: CbmFont, ordered, args, src_name: str) -> str:
    count = len(ordered)
    width, height = font.width, font.height
    stride = (width + 7) // 8
    bpg = font.bytes_per_glyph
    prefix = args.prefix
    up = prefix.upper()
    guard = args.guard or (pathlib.Path(args.output).name.replace(".", "_").upper() + "_")

    stamp = _dt.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    lsb_note = "LSB-first" if font.lsb_first() else "MSB-first"
    inv_note = "inverted (1 = background)" if font.inverted() else "1 = foreground"

    out = []
    add = out.append
    add("/*")
    add(" * %s - generated by tools/cbm2header.py, do not edit by hand." % pathlib.Path(args.output).name)
    add(" *")
    add(f" * source   : {src_name}")
    add(f" * generated: {stamp}")
    add(f" * format   : CBMF v2, {width}x{height} px, {bpg} bytes/glyph, "
        f"{font.glyph_count} glyph slots, encoding {ENC_NAMES.get(font.encoding, font.encoding)}")
    add(f" * layout   : row-major, {lsb_note}, {inv_note}")
    add(f" * exported : {count} glyphs indexed by Unicode code point (BMP, ascending)")
    add(" *")
    add(" * The tables are `static const`, so include this header from exactly ONE")
    add(" * translation unit (or the linker keeps one private copy per unit).")
    add(" */")
    add(f"#ifndef {guard}")
    add(f"#define {guard}")
    add("")
    add("#include <stdbool.h>")
    add("#include <stdint.h>")
    add("")
    add(f"#define {up}_WIDTH            {width}")
    add(f"#define {up}_HEIGHT           {height}")
    add(f"#define {up}_STRIDE           {stride}")
    add(f"#define {up}_BYTES_PER_GLYPH  {bpg}")
    add(f"#define {up}_GLYPH_COUNT      {count}")
    add("")
    add(f"/* Code points, strictly ascending: binary-search them in {prefix}_index(). */")
    add(f"static const uint16_t {prefix}_codepoints[{up}_GLYPH_COUNT] = {{")
    for i in range(0, count, 12):
        chunk = ordered[i:i + 12]
        cells = ", ".join("0x%04X" % cp for cp, _ in chunk)
        add("    " + cells + ",")
    add("};")
    add("")
    add(f"/* Bitmap of glyph i, {bpg} bytes: {stride} byte(s) per row, "
        f"{'LSB' if font.lsb_first() else 'MSB'} of row byte 0 is the leftmost pixel. */")
    add(f"static const uint8_t {prefix}_bitmap[{up}_GLYPH_COUNT][{up}_BYTES_PER_GLYPH] = {{")
    for i, (cp, bits) in enumerate(ordered):
        hexes = " ".join("0x%02X," % b for b in bits)
        try:
            label = chr(cp) if 0x20 <= cp < 0x7F else chr(cp)
            if not label.isprintable():
                label = ""
        except ValueError:
            label = ""
        comment = "  /* 0x%04X %s */" % (cp, label) if label else "  /* 0x%04X */" % cp
        add("    {%s},%s" % (hexes, comment))
    add("};")
    add("")
    add(f"/** Glyph index for a Unicode code point, or -1 when the font has no glyph. */")
    add(f"static inline int {prefix}_index(uint32_t cp)")
    add("{")
    add("    if (cp > 0xFFFFu) return -1;")
    add(f"    int lo = 0;")
    add(f"    int hi = {up}_GLYPH_COUNT - 1;")
    add("    while (lo <= hi) {")
    add("        const int mid = (lo + hi) / 2;")
    add(f"        const uint16_t v = {prefix}_codepoints[mid];")
    add("        if (v == (uint16_t)cp) return mid;")
    add("        if (v < (uint16_t)cp) lo = mid + 1;")
    add("        else hi = mid - 1;")
    add("    }")
    add("    return -1;")
    add("}")
    add("")
    add(f"/** True when glyph pixel (x, y) is set; out-of-range reads are false. */")
    add(f"static inline bool {prefix}_pixel(int idx, int x, int y)")
    add("{")
    add("    if (idx < 0 || idx >= %s_GLYPH_COUNT) return false;" % up)
    add("    if (x < 0 || x >= %s_WIDTH || y < 0 || y >= %s_HEIGHT) return false;" % (up, up))
    add(f"    const uint8_t byte = {prefix}_bitmap[idx][y * {up}_STRIDE + (x / 8)];")
    add("    return ((byte >> (7 - (x % 8))) & 1u) != 0;" if not font.lsb_first()
        else "    return ((byte >> (x % 8)) & 1u) != 0;")
    add("}")
    add("")
    add(f"#endif /* {guard} */")
    add("")
    return "\n".join(out)


BLOB_MAGIC = b"ZFCB"
BLOB_VERSION = 1
BLOB_HEADER_SIZE = 48


def _c_identifier(name: str) -> str:
    """Mirror CMake's string(MAKE_C_IDENTIFIER) used by data_file_embed_asm.cmake."""
    ident = "".join(c if c.isalnum() else "_" for c in name)
    if ident and ident[0].isdigit():
        ident = "_" + ident
    return ident


def build_blob(font: CbmFont, ordered) -> bytes:
    """Pack the font into a flat little-endian blob (48-byte header + tables)."""
    count = len(ordered)
    stride = (font.width + 7) // 8
    cp_off = BLOB_HEADER_SIZE
    bm_off = cp_off + count * 2
    codepoints = b"".join(struct.pack("<H", cp) for cp, _ in ordered)
    bitmaps = b"".join(bits for _, bits in ordered)
    payload = codepoints + bitmaps
    total = BLOB_HEADER_SIZE + len(payload)
    crc = zlib.crc32(payload) & 0xFFFFFFFF

    header = struct.pack(
        "<4sHBBBBHIIII20s",
        BLOB_MAGIC,          # 0  magic 'Z','F','C','B'
        BLOB_VERSION,        # 4  version
        font.width,          # 6
        font.height,         # 7
        stride,              # 8  bytes per row
        font.bytes_per_glyph,  # 9
        count,               # 10 glyph count (uint16)
        cp_off,              # 12 code point table offset
        bm_off,              # 16 bitmap offset
        total,               # 20 total size
        crc,                 # 24 crc32 of payload
        b"\x00" * 20,        # 28 reserved
    )
    assert len(header) == BLOB_HEADER_SIZE, len(header)
    return header + payload


def render_blob_header(font: CbmFont, count: int, args, src_name: str,
                       bin_name: str, blob_size: int) -> str:
    """Emit a thin header that only reads the embedded .bin (no big tables)."""
    width, height = font.width, font.height
    stride = (width + 7) // 8
    bpg = font.bytes_per_glyph
    prefix = args.prefix
    up = prefix.upper()
    guard = args.guard or (pathlib.Path(args.output).name.replace(".", "_").upper() + "_")

    var = args.blob_symbol or _c_identifier(bin_name)
    cp_off = BLOB_HEADER_SIZE
    bm_off = cp_off + count * 2

    stamp = _dt.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    lsb_note = "LSB-first" if font.lsb_first() else "MSB-first"
    inv_note = "inverted (1 = background)" if font.inverted() else "1 = foreground"
    shift = "(x % 8)" if font.lsb_first() else "(7 - (x % 8))"

    out = []
    add = out.append
    add("/*")
    add(" * %s - generated by tools/cbm2header.py --blob, do not edit by hand."
        % pathlib.Path(args.output).name)
    add(" *")
    add(f" * source   : {src_name}")
    add(f" * blob     : {bin_name} ({blob_size} bytes), embedded by CMake")
    add(f" *           target_add_binary_data(${{COMPONENT_LIB}} \"{bin_name}\" BIN)")
    add(f" * generated: {stamp}")
    add(f" * format   : CBMF v2 derived, {width}x{height} px, {bpg} bytes/glyph, "
        f"{font.glyph_count} glyph slots, encoding {ENC_NAMES.get(font.encoding, font.encoding)}")
    add(f" * layout   : row-major, {lsb_note}, {inv_note}")
    add(f" * exported : {count} glyphs indexed by Unicode code point (BMP, ascending)")
    add(" *")
    add(" * No glyph tables live in this header: everything is read straight out of")
    add(" * the embedded blob in flash, so the IDE/compiler never sees a big array.")
    add(" */")
    add(f"#ifndef {guard}")
    add(f"#define {guard}")
    add("")
    add("#include <stdbool.h>")
    add("#include <stddef.h>")
    add("#include <stdint.h>")
    add("")
    add(f"#define {up}_WIDTH            {width}")
    add(f"#define {up}_HEIGHT           {height}")
    add(f"#define {up}_STRIDE           {stride}")
    add(f"#define {up}_BYTES_PER_GLYPH  {bpg}")
    add(f"#define {up}_GLYPH_COUNT      {count}")
    add(f"#define {up}_BLOB_SIZE        {blob_size}")
    add("")
    add("/* Blob header layout (all little-endian). */")
    add(f"#define {up}_BLOB_MAGIC         0x{int.from_bytes(BLOB_MAGIC, 'little'):08X}u  /* 'ZFCB' */")
    add(f"#define {up}_BLOB_VERSION       {BLOB_VERSION}")
    add(f"#define {up}_BLOB_HEADER_SIZE   {BLOB_HEADER_SIZE}")
    add(f"#define {up}_BLOB_CODEPOINT_OFF {cp_off}")
    add(f"#define {up}_BLOB_BITMAP_OFF    {bm_off}")
    add("")
    add("/* Created by target_add_binary_data() in main/CMakeLists.txt. */")
    add(f"extern const uint8_t _binary_{var}_start[];")
    add(f"extern const uint8_t _binary_{var}_end[];")
    add("")
    add(f"/** Base address of the font blob in flash-mapped .rodata. */")
    add(f"static inline const uint8_t *{prefix}_blob(void)")
    add("{")
    add(f"    return _binary_{var}_start;")
    add("}")
    add("")
    add(f"/** Size of the embedded blob in bytes. */")
    add(f"static inline size_t {prefix}_blob_size(void)")
    add("{")
    add(f"    return (size_t)(_binary_{var}_end - _binary_{var}_start);")
    add("}")
    add("")
    add("/** Unaligned little-endian readers: flash access need not be word aligned. */")
    add("static inline uint16_t zh_font_rd16(const uint8_t *p)")
    add("{")
    add("    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));")
    add("}")
    add("")
    add("static inline uint32_t zh_font_rd32(const uint8_t *p)")
    add("{")
    add("    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);")
    add("}")
    add("")
    add("/** Cheap O(1) sanity check: magic, version, geometry and table offsets. */")
    add(f"static inline bool {prefix}_validate(void)")
    add("{")
    add(f"    const uint8_t *b = {prefix}_blob();")
    add(f"    if ({prefix}_blob_size() < {up}_BLOB_SIZE) return false;")
    add(f"    if (zh_font_rd32(b) != {up}_BLOB_MAGIC) return false;")
    add(f"    if (zh_font_rd16(b + 4) != {up}_BLOB_VERSION) return false;")
    add(f"    if (b[6] != {up}_WIDTH || b[7] != {up}_HEIGHT) return false;")
    add(f"    if (b[8] != {up}_STRIDE || b[9] != {up}_BYTES_PER_GLYPH) return false;")
    add(f"    if (zh_font_rd16(b + 10) != {up}_GLYPH_COUNT) return false;")
    add(f"    if (zh_font_rd32(b + 12) != {up}_BLOB_CODEPOINT_OFF) return false;")
    add(f"    if (zh_font_rd32(b + 16) != {up}_BLOB_BITMAP_OFF) return false;")
    add(f"    if (zh_font_rd32(b + 20) != {up}_BLOB_SIZE) return false;")
    add("    return true;")
    add("}")
    add("")
    add("/** Code point of glyph idx, or 0 when idx is out of range. */")
    add(f"static inline uint32_t {prefix}_codepoint(int idx)")
    add("{")
    add(f"    if (idx < 0 || idx >= {up}_GLYPH_COUNT) return 0;")
    add(f"    return zh_font_rd16({prefix}_blob() + {up}_BLOB_CODEPOINT_OFF + (size_t)idx * 2u);")
    add("}")
    add("")
    add(f"/** Glyph index for a Unicode code point, or -1 when the font has no glyph. */")
    add(f"static inline int {prefix}_index(uint32_t cp)")
    add("{")
    add("    if (cp > 0xFFFFu) return -1;")
    add(f"    const uint8_t *base = {prefix}_blob() + {up}_BLOB_CODEPOINT_OFF;")
    add("    int lo = 0;")
    add(f"    int hi = {up}_GLYPH_COUNT - 1;")
    add("    while (lo <= hi) {")
    add("        const int mid = (lo + hi) / 2;")
    add("        const uint32_t v = zh_font_rd16(base + (size_t)mid * 2u);")
    add("        if (v == cp) return mid;")
    add("        if (v < cp) lo = mid + 1;")
    add("        else hi = mid - 1;")
    add("    }")
    add("    return -1;")
    add("}")
    add("")
    add(f"/** True when glyph pixel (x, y) is set; out-of-range reads are false. */")
    add(f"static inline bool {prefix}_pixel(int idx, int x, int y)")
    add("{")
    add(f"    if (idx < 0 || idx >= {up}_GLYPH_COUNT) return false;")
    add(f"    if (x < 0 || x >= {up}_WIDTH || y < 0 || y >= {up}_HEIGHT) return false;")
    add(f"    const uint8_t *glyph = {prefix}_blob() + {up}_BLOB_BITMAP_OFF")
    add(f"        + (size_t)idx * {up}_BYTES_PER_GLYPH;")
    add(f"    const uint8_t byte = glyph[(size_t)y * {up}_STRIDE + (size_t)(x / 8)];")
    add("    return ((byte >> %s) & 1u) != 0;" % shift)
    add("}")
    add("")
    add(f"#endif /* {guard} */")
    add("")
    return "\n".join(out)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description="Convert CBMF v2 bitmap font to a C header and/or blob")
    ap.add_argument("input")
    ap.add_argument("output", help="header output path")
    ap.add_argument("--prefix", default="zh_font")
    ap.add_argument("--no-ascii", action="store_true", help="drop the single-byte range")
    ap.add_argument("--drop-blank", action="store_true", help="drop all-zero glyphs")
    ap.add_argument("--guard", default=None)
    ap.add_argument("--blob", default=None,
                    help="also write a flat .bin here and emit a thin header that reads it")
    ap.add_argument("--blob-symbol", default=None,
                    help="override the embedded symbol basename (default: blob file name)")
    args = ap.parse_args(argv)

    raw = pathlib.Path(args.input).read_bytes()
    try:
        font = CbmFont(raw)
    except CbmError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    ordered, duplicates, blanks = build_records(font, not args.no_ascii, args.drop_blank)
    if not ordered:
        print("error: no glyph exported", file=sys.stderr)
        return 1

    src_name = pathlib.Path(args.input).name
    if args.blob:
        blob_path = pathlib.Path(args.blob)
        blob = build_blob(font, ordered)
        blob_path.parent.mkdir(parents=True, exist_ok=True)
        blob_path.write_bytes(blob)
        text = render_blob_header(font, len(ordered), args, src_name, blob_path.name, len(blob))
    else:
        text = render_header(font, ordered, args, src_name)

    pathlib.Path(args.output).parent.mkdir(parents=True, exist_ok=True)
    pathlib.Path(args.output).write_text(text, encoding="utf-8", newline="\n")

    payload = len(ordered) * font.bytes_per_glyph + len(ordered) * 2
    print(f"source      : {args.input} ({len(raw)} bytes)")
    print(f"font        : {font.width}x{font.height}, {font.bytes_per_glyph} B/glyph, "
          f"{font.glyph_count} slots, {ENC_NAMES.get(font.encoding, font.encoding)}")
    print(f"exported    : {len(ordered)} glyphs"
          + (" (ascii included)" if not args.no_ascii else " (ascii dropped)"))
    if duplicates:
        print(f"duplicates  : {duplicates} skipped")
    if blanks:
        print(f"blank       : {blanks} skipped")
    print(f"tables      : {payload} bytes ({payload / 1024:.1f} KiB) of glyph data")
    if args.blob:
        print(f"blob        : {len(blob)} bytes -> {args.blob}")
        print(f"symbols     : _binary_{_c_identifier(pathlib.Path(args.blob).name)}_start/_end")
    print(f"header size : {len(text)} bytes ({len(text.splitlines())} lines)")
    print(f"written     : {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
