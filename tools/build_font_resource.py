#!/usr/bin/env python3
"""Split the canonical LVGL C font into mmap data and small firmware metadata.

No TTF converter or host C compiler is needed during an ESP-IDF build. The
original generated font remains the source of truth, including its kerning.
Image v1 stores little-endian, large-format LVGL glyph records (16 bytes).
"""
import argparse
import ast
from pathlib import Path
import re
import struct
import zlib

HEADER = struct.Struct("<12I")
GLYPH = struct.Struct("<IIHHhh")
MAGIC = 0x5446434E  # NCFT
VERSION = 1


def uncomment(text):
    # Preserve quoted text (e.g. https:// URLs in translations).
    return re.sub(r'"(?:\\.|[^"\\])*"|/\*.*?\*/|//[^\n]*',
                  lambda m: m.group() if m.group().startswith('"') else "", text, flags=re.S)


def array(source, name):
    pattern = (r"static\s+(?:LV_ATTRIBUTE_LARGE_CONST\s+)?const\s+\w+\s+"
               + re.escape(name) + r"\[\]\s*=\s*\{(.*?)\};")
    match = re.search(pattern, source, re.S)
    if not match:
        raise ValueError(f"missing font array: {name}")
    return match


def integers(text):
    return [int(value, 0) for value in re.findall(r"-?0x[0-9a-fA-F]+|-?\d+", uncomment(text))]


def fields(text):
    return dict(re.findall(r"\.(\w+)\s*=\s*([\w-]+)", text))


def emergency_text(keys_source, strings_source):
    keys = re.findall(r"\bSTR_\w+\b", uncomment(keys_source))
    strings = [ast.literal_eval(s) for s in re.findall(r'"(?:\\.|[^"\\])*"',
               uncomment(strings_source).split("=", 1)[1])]
    if keys[-1] != "STR_COUNT" or len(keys) - 1 != len(strings):
        raise ValueError("translation keys and Chinese strings are not aligned")
    return "".join(value for key, value in zip(keys, strings)
                   if key.startswith("STR_BATTERY_") or key in ("STR_CONFIRM", "STR_CANCEL"))


def glyph_id(source, codepoint):
    """Resolve the existing converter's cmaps when making the emergency subset."""
    for entry in re.findall(r"\{([^{}]+)\}", array(source, "cmaps").group(1)):
        f = fields(entry)
        relative = codepoint - int(f["range_start"])
        if not 0 <= relative < int(f["range_length"]):
            continue
        kind = f["type"]
        offset = relative
        if "SPARSE" in kind:
            unicode = integers(array(source, f["unicode_list"]).group(1))
            if relative not in unicode:
                continue
            offset = unicode.index(relative)
        if "FULL" in kind:
            offsets = integers(array(source, f["glyph_id_ofs_list"]).group(1))
            offset = offsets[offset]
            if "FORMAT0" in kind and relative and not offset:
                continue
        return int(f["glyph_id_start"]) + offset
    raise ValueError(f"emergency character U+{codepoint:04X} is missing from source font")


def c_bytes(data):
    return "\n".join("    " + ", ".join(f"0x{b:02x}" for b in data[i:i + 16]) + ","
                     for i in range(0, len(data), 16))


def build(source, text):
    bitmap_match = array(source, "glyph_bitmap")
    glyph_match = array(source, "glyph_dsc")
    bitmap = bytes(integers(bitmap_match.group(1)))
    names = ("bitmap_index", "adv_w", "box_w", "box_h", "ofs_x", "ofs_y")
    glyphs = [tuple(int(fields(entry)[name]) for name in names)
              for entry in re.findall(r"\{([^{}]+)\}", uncomment(glyph_match.group(1)))]
    if not glyphs or ".bitmap_format = 0" not in source or ".bpp = 4" not in source:
        raise ValueError("resource v1 requires an uncompressed 4bpp font")
    if re.search(r"\.stride\s*=\s*[1-9]", source):
        raise ValueError("resource v1 requires an unpadded font")
    for index, _, width, height, _, _ in glyphs:
        if index + (width * height + 1) // 2 > len(bitmap):
            raise ValueError("glyph bitmap exceeds the source array")

    glyph_offset = (HEADER.size + len(bitmap) + 3) & ~3
    payload = bitmap + bytes(glyph_offset - HEADER.size - len(bitmap))
    payload += b"".join(GLYPH.pack(*glyph) for glyph in glyphs)
    # The source identity ties the retained cmaps/kerning to the external data.
    header = HEADER.pack(MAGIC, VERSION, HEADER.size + len(payload), HEADER.size,
                         len(bitmap), glyph_offset, len(glyphs), zlib.crc32(payload),
                         zlib.crc32(source.encode("utf-8")), 0, 0, 0)

    metadata = source
    for match in sorted((bitmap_match, glyph_match), key=lambda m: m.start(), reverse=True):
        metadata = metadata[:match.start()] + metadata[match.end():]
    metadata = metadata.replace("static const lv_font_fmt_txt_dsc_t font_dsc", "static lv_font_fmt_txt_dsc_t font_dsc")
    metadata = metadata.replace(".glyph_bitmap = glyph_bitmap", ".glyph_bitmap = NULL")
    metadata = metadata.replace(".glyph_dsc = glyph_dsc", ".glyph_dsc = NULL")
    metadata += """
void font_harmony_bind(const uint8_t *bitmap, const lv_font_fmt_txt_glyph_dsc_t *glyphs)
{
    font_dsc.glyph_bitmap = bitmap;
    font_dsc.glyph_dsc = glyphs;
}
"""

    codepoints = sorted({ord(char) for char in text if ord(char) > 126})
    emergency_bitmap = bytearray()
    emergency_glyphs = ["    {0},"]
    for codepoint in codepoints:
        glyph = list(glyphs[glyph_id(source, codepoint)])
        index, _, width, height, _, _ = glyph
        glyph[0] = len(emergency_bitmap)
        emergency_bitmap.extend(bitmap[index:index + (width * height + 1) // 2])
        emergency_glyphs.append("    {" + ", ".join(f".{key} = {value}" for key, value in zip(names, glyph)) + "},")
    emergency = """/* Generated emergency Chinese subset; ASCII/symbols use Montserrat. */
#include "lvgl.h"
static const uint8_t emergency_bitmap[] = {
""" + c_bytes(emergency_bitmap) + "\n};\n"
    emergency += "static const lv_font_fmt_txt_glyph_dsc_t emergency_glyphs[] = {\n" + "\n".join(emergency_glyphs) + "\n};\n"
    emergency += "static const uint16_t emergency_unicode[] = {" + ", ".join(map(str, codepoints)) + "};\n"
    public_font = fields(source[source.index("/*Initialize a public general font descriptor*/"):])
    emergency += f"""static const lv_font_fmt_txt_cmap_t emergency_cmap[] = {{{{
    .range_start = 0, .range_length = 65535, .glyph_id_start = 1,
    .unicode_list = emergency_unicode, .list_length = {len(codepoints)},
    .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY
}}}};
static const lv_font_fmt_txt_dsc_t emergency_dsc = {{
    .glyph_bitmap = emergency_bitmap, .glyph_dsc = emergency_glyphs,
    .cmaps = emergency_cmap, .cmap_num = 1, .bpp = 4
}};
const lv_font_t font_emergency = {{
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = {int(public_font['line_height'])}, .base_line = {int(public_font['base_line'])},
    .underline_position = {int(public_font['underline_position'])}, .underline_thickness = {int(public_font['underline_thickness'])},
    .dsc = &emergency_dsc, .fallback = &lv_font_montserrat_14
}};
"""
    generated_header = """/* Generated from font_harmony.c; never edit. */
#pragma once
#include "lvgl.h"
extern const lv_font_t font_harmony;
extern const lv_font_t font_emergency;
void font_harmony_bind(const uint8_t *, const lv_font_fmt_txt_glyph_dsc_t *);
static const uint8_t font_resource_expected_header[] = {
""" + c_bytes(header) + "\n};\n" + "#define FONT_RESOURCE_HEADER_BYTES " + ", ".join(f"0x{b:02x}" for b in header) + "\n"
    return header + payload, metadata, emergency, generated_header


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--keys", type=Path, required=True)
    parser.add_argument("--strings", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--partition-size", type=lambda v: int(v, 0), required=True)
    args = parser.parse_args()
    source = args.source.read_text(encoding="utf-8")
    text = emergency_text(args.keys.read_text(encoding="utf-8"), args.strings.read_text(encoding="utf-8"))
    image, metadata, emergency, header = build(source, text)
    if len(image) > args.partition_size:
        parser.error(f"font image {len(image)} exceeds partition {args.partition_size}")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    (args.output_dir / "fonts.bin").write_bytes(image)
    for name, content in (("font_harmony_metadata.c", metadata), ("font_emergency.c", emergency),
                          ("font_resource_generated.h", header)):
        (args.output_dir / name).write_text(content, encoding="utf-8")
    print(f"Font resource: {len(image)} / {args.partition_size} bytes")


if __name__ == "__main__":
    main()
