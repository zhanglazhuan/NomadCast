"""Compare mmap fonts with the original using real LVGL; inject flash faults.

Run: python tests/font_resource/test_font_resource.py (gcc and managed LVGL).
"""
import importlib.util
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
LVGL = ROOT / "managed_components/lvgl__lvgl"
FONT = ROOT / "system/uilv/fonts"
spec = importlib.util.spec_from_file_location("font_builder", ROOT / "tools/build_font_resource.py")
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)

with tempfile.TemporaryDirectory(prefix="nomadcast-font-") as directory:
    work = Path(directory)
    command = [sys.executable, str(ROOT / "tools/build_font_resource.py"),
               "--source", str(FONT / "font_harmony.c"),
               "--keys", str(ROOT / "system/lang/lang_strings.h"),
               "--strings", str(ROOT / "system/lang/strings_zh_cn.c"),
               "--output-dir", str(work), "--partition-size", "0x300000"]
    subprocess.run(command, check=True)
    image = (work / "fonts.bin").read_bytes()
    header = builder.HEADER.unpack_from(image)
    assert header[0:3] == (builder.MAGIC, builder.VERSION, len(image))
    assert header[3] == builder.HEADER.size and header[5] % 4 == 0
    assert header[5] + header[6] * builder.GLYPH.size == len(image)
    assert zlib.crc32(image[builder.HEADER.size:]) == header[7]
    subprocess.run(command, check=True)
    assert image == (work / "fonts.bin").read_bytes()  # deterministic across builds
    rejected = subprocess.run(command[:-1] + ["0x1000"], capture_output=True)
    assert rejected.returncode != 0 and b"exceeds partition" in rejected.stderr

    headers = {
        "esp_err.h": """#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NOT_FOUND -2
#define ESP_ERR_INVALID_SIZE -3
#define ESP_ERR_INVALID_VERSION -4
#define ESP_ERR_INVALID_CRC -5
#define ESP_ERR_NO_MEM -6
""",
        "esp_log.h": "#pragma once\n#define ESP_LOGI(tag, ...) ((void)(tag))\n",
        "esp_rom_crc.h": "#pragma once\n#include <stdint.h>\nuint32_t esp_rom_crc32_le(uint32_t, const uint8_t *, uint32_t);\n",
        "esp_partition.h": """#pragma once
#include <stddef.h>
#include "esp_err.h"
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_ANY 255
#define ESP_PARTITION_MMAP_DATA 0
typedef struct { size_t size; } esp_partition_t;
typedef unsigned esp_partition_mmap_handle_t;
const esp_partition_t *esp_partition_find_first(int, int, const char *);
esp_err_t esp_partition_read(const esp_partition_t *, size_t, void *, size_t);
esp_err_t esp_partition_mmap(const esp_partition_t *, size_t, size_t, int, const void **, esp_partition_mmap_handle_t *);
void esp_partition_munmap(esp_partition_mmap_handle_t);
""",
    }
    for name, contents in headers.items():
        (work / name).write_text(contents, encoding="utf-8")
    (work / "original.c").write_text('#define font_harmony font_original\n#include "' +
                                     (FONT / "font_harmony.c").as_posix() + '"\n', encoding="utf-8")
    gcc = shutil.which("gcc") or "C:/msys64/ucrt64/bin/gcc.exe"
    sources = [FONT / "font_resource.c", work / "font_harmony_metadata.c", work / "font_emergency.c",
               work / "original.c", ROOT / "tests/font_resource/test_font_resource.c",
               LVGL / "src/font/fmt_txt/lv_font_fmt_txt.c", LVGL / "src/misc/lv_utils.c",
               LVGL / "src/font/lv_font_montserrat_14.c"]
    executable = work / "test_font.exe"
    # GCC builds differ in their default bidi checks; require the same strict
    # policy locally and in CI, including characters inside generated comments.
    subprocess.run([gcc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wbidi-chars=any",
                    "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                    "-DLV_CONF_SKIP", "-DLV_FONT_FMT_TXT_LARGE=1", "-DLV_USE_FONT_COMPRESSED=0",
                    "-DLV_USE_LOG=0", "-DLV_USE_ASSERT_MALLOC=0", "-DLV_USE_ASSERT_NULL=0",
                    "-I", str(work), "-I", str(FONT), "-I", str(LVGL),
                    *map(str, sources), "-o", str(executable)], check=True)
    for mode in ("valid", "missing", "empty", "version", "identity", "offset", "crc", "glyph_crc",
                 "short_header", "short_partition", "read", "mmap"):
        subprocess.run([str(executable), str(work / "fonts.bin"), mode], check=True)
        print(f"PASS: {mode}")
print("Font resource tests passed (full Unicode/ASCII kerning equivalence and flash failure recovery).")
