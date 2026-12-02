#include "font_resource.h"
#include "font_resource_generated.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const lv_font_t font_original;
static uint8_t *image;
static size_t image_size;
static esp_partition_t partition;
static bool present = true, read_failure, map_failure;
static int maps, unmaps;

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_ANY);
    assert(strcmp(label, "fonts") == 0);
    return present ? &partition : NULL;
}

esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *out, size_t size)
{
    assert(p == &partition && off + size <= p->size);
    if (read_failure) return ESP_FAIL;
    memcpy(out, image + off, size);
    return ESP_OK;
}

esp_err_t esp_partition_mmap(const esp_partition_t *p, size_t off, size_t size,
                            int memory, const void **out, esp_partition_mmap_handle_t *handle)
{
    assert(p == &partition && off == 0 && size == image_size);
    assert(memory == ESP_PARTITION_MMAP_DATA);
    maps++;
    if (map_failure) return ESP_ERR_NO_MEM;
    *out = image;
    *handle = 123;
    return ESP_OK;
}

void esp_partition_munmap(esp_partition_mmap_handle_t handle)
{
    assert(handle == 123);
    unmaps++;
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *bytes, uint32_t size)
{
    crc = ~crc;
    while (size--) {
        crc ^= *bytes++;
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

/* Only the raw bitmap branch is used here. Real LVGL owns cmap lookup, glyph
 * metrics and kerning, and both the original and mapped fonts use that code. */
uint32_t lv_draw_buf_width_to_stride(uint32_t width, lv_color_format_t format)
{
    assert(format == LV_COLOR_FORMAT_A8);
    return (width + 3) & ~3U;
}

void lv_draw_buf_flush_cache(const lv_draw_buf_t *buffer, const lv_area_t *area)
{
    (void)buffer;
    (void)area;
}

/* Platform services referenced by LVGL's other entry points, unused by glyph
 * lookup. These keep the same harness linkable with both ELF and MinGW. */
void *lv_malloc_zeroed(size_t size) { return calloc(1, size); }
void lv_free(void *ptr) { free(ptr); }
void *lv_memcpy(void *dest, const void *src, size_t size) { return memcpy(dest, src, size); }
lv_fs_res_t lv_fs_open(lv_fs_file_t *file, const char *path, lv_fs_mode_t mode)
{
    (void)file; (void)path; (void)mode;
    assert(false);
    return LV_FS_RES_NOT_IMP;
}
lv_fs_res_t lv_fs_write(lv_fs_file_t *file, const void *buffer, uint32_t size, uint32_t *written)
{
    (void)file; (void)buffer; (void)size; (void)written;
    assert(false);
    return LV_FS_RES_NOT_IMP;
}
lv_fs_res_t lv_fs_close(lv_fs_file_t *file)
{
    (void)file;
    assert(false);
    return LV_FS_RES_NOT_IMP;
}
void lv_image_cache_drop(const void *src) { (void)src; assert(false); }

static void compare_glyph(const lv_font_t *font, uint32_t cp, uint32_t next)
{
    lv_font_glyph_dsc_t expected = {0}, actual = {0};
    bool found = font_original.get_glyph_dsc(&font_original, &expected, cp, next);
    assert(font->get_glyph_dsc(font, &actual, cp, next) == found);
    if (!found) return;
    assert(expected.adv_w == actual.adv_w && expected.box_w == actual.box_w &&
           expected.box_h == actual.box_h && expected.ofs_x == actual.ofs_x &&
           expected.ofs_y == actual.ofs_y && expected.format == actual.format &&
           expected.stride == actual.stride);
    expected.resolved_font = &font_original;
    actual.resolved_font = font;
    expected.req_raw_bitmap = actual.req_raw_bitmap = true;
    const void *a = font_original.get_glyph_bitmap(&expected, NULL);
    const void *b = font->get_glyph_bitmap(&actual, NULL);
    size_t bytes = (actual.box_w * actual.box_h + 1) / 2;
    assert(memcmp(a, b, bytes) == 0);
}

static void check_fallback(void)
{
    const lv_font_t *font = font_resource_get();
    assert(font == &font_emergency && font->fallback == &lv_font_montserrat_14);
    assert(font->line_height == font_original.line_height && font->base_line == font_original.base_line);
    lv_font_glyph_dsc_t glyph = {0};
    assert(font->get_glyph_dsc(font, &glyph, 0x7535, 0)); /* 电 */
    assert(font->get_glyph_dsc(font, &glyph, 0x5145, 0)); /* 充 */
    assert(font->fallback->get_glyph_dsc(font->fallback, &glyph, '5', '%'));
    const lv_font_fmt_txt_dsc_t *dsc = font->dsc;
    const lv_font_fmt_txt_cmap_t *cmap = dsc->cmaps;
    for (int i = 0; i < cmap->list_length; i++) compare_glyph(font, cmap->unicode_list[i], 0);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    FILE *file = fopen(argv[1], "rb");
    assert(file);
    assert(fseek(file, 0, SEEK_END) == 0);
    image_size = ftell(file);
    rewind(file);
    image = malloc(image_size);
    uint8_t *backup = malloc(image_size);
    assert(image && backup && fread(image, 1, image_size, file) == image_size);
    fclose(file);
    memcpy(backup, image, image_size);
    partition.size = 0x300000;
    assert(esp_rom_crc32_le(0, (const uint8_t *)"123456789", 9) == 0xCBF43926);
    check_fallback();

    const char *mode = argv[2];
    esp_err_t expected = ESP_OK;
    if (strcmp(mode, "missing") == 0) { present = false; expected = ESP_ERR_NOT_FOUND; }
    else if (strcmp(mode, "empty") == 0) { memset(image, 0xFF, 48); expected = ESP_ERR_INVALID_VERSION; }
    else if (strcmp(mode, "version") == 0) { image[4]++; expected = ESP_ERR_INVALID_VERSION; }
    else if (strcmp(mode, "identity") == 0) { image[32]++; expected = ESP_ERR_INVALID_VERSION; }
    else if (strcmp(mode, "offset") == 0) { memset(image + 12, 0xFF, 4); expected = ESP_ERR_INVALID_VERSION; }
    else if (strcmp(mode, "crc") == 0) { image[100] ^= 0x80; expected = ESP_ERR_INVALID_CRC; }
    else if (strcmp(mode, "glyph_crc") == 0) { image[image_size - 10] ^= 0x80; expected = ESP_ERR_INVALID_CRC; }
    else if (strcmp(mode, "short_header") == 0) { partition.size = 20; expected = ESP_ERR_INVALID_SIZE; }
    else if (strcmp(mode, "short_partition") == 0) { partition.size = image_size - 1; expected = ESP_ERR_INVALID_SIZE; }
    else if (strcmp(mode, "read") == 0) { read_failure = true; expected = ESP_FAIL; }
    else if (strcmp(mode, "mmap") == 0) { map_failure = true; expected = ESP_ERR_NO_MEM; }
    else assert(strcmp(mode, "valid") == 0);

    assert(font_resource_init() == expected);
    if (expected != ESP_OK) {
        check_fallback();
        assert(unmaps == ((expected == ESP_ERR_INVALID_CRC) ? 1 : 0));
        assert(maps == ((expected == ESP_ERR_INVALID_CRC || map_failure) ? 1 : 0));
        memcpy(image, backup, image_size);
        present = true;
        read_failure = map_failure = false;
        partition.size = 0x300000;
        assert(font_resource_init() == ESP_OK);
    }
    const lv_font_t *font = font_resource_get();
    assert(font == &font_harmony);
    const lv_font_fmt_txt_dsc_t *dsc = font->dsc;
    assert(dsc->glyph_bitmap >= image && dsc->glyph_bitmap < image + image_size);
    assert((const uint8_t *)dsc->glyph_dsc >= image && (const uint8_t *)dsc->glyph_dsc < image + image_size);
    int before_maps = maps;
    assert(font_resource_init() == ESP_OK && maps == before_maps);
    if (strcmp(mode, "valid") == 0) {
        for (uint32_t cp = 32; cp <= 65535; cp++) compare_glyph(font, cp, 'A');
        for (uint32_t a = 32; a < 127; a++) {
            for (uint32_t b = 32; b < 127; b++) compare_glyph(font, a, b);
        }
    }
    free(backup);
    free(image);
    return 0;
}
