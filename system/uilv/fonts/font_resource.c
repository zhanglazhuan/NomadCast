#include "font_resource.h"
#include "font_resource_generated.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_log.h"
#include <stddef.h>
#include <inttypes.h>
#include <stdint.h>
#include <string.h>

static const char *TAG = "font_resource";

/* Resource v1 uses LVGL's large glyph layout, without pointers or bitfields. */
_Static_assert(LV_FONT_FMT_TXT_LARGE, "Font resource requires large glyph descriptors");
_Static_assert(sizeof(lv_font_fmt_txt_glyph_dsc_t) == 16 &&
               offsetof(lv_font_fmt_txt_glyph_dsc_t, bitmap_index) == 0 &&
               offsetof(lv_font_fmt_txt_glyph_dsc_t, adv_w) == 4 &&
               offsetof(lv_font_fmt_txt_glyph_dsc_t, box_w) == 8 &&
               offsetof(lv_font_fmt_txt_glyph_dsc_t, box_h) == 10 &&
               offsetof(lv_font_fmt_txt_glyph_dsc_t, ofs_x) == 12 &&
               offsetof(lv_font_fmt_txt_glyph_dsc_t, ofs_y) == 14,
               "Font resource glyph ABI changed; update the generator/schema");

typedef struct {
    uint32_t magic, version, image_size, bitmap_offset, bitmap_size;
    uint32_t glyph_offset, glyph_count, payload_crc, source_crc, reserved[3];
} font_resource_header_t;

_Static_assert(sizeof(font_resource_header_t) == sizeof(font_resource_expected_header),
               "Font resource header ABI changed");

typedef struct {
    const uint8_t *mapping;
    esp_partition_mmap_handle_t map_handle;
} font_resource_ctx_t;

static font_resource_ctx_t s_font_resource_ctx;

esp_err_t font_resource_init(void)
{
    if (s_font_resource_ctx.mapping) return ESP_OK;

    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "fonts");
    if (!partition) return ESP_ERR_NOT_FOUND;

    font_resource_header_t header;
    if (partition->size < sizeof(header)) return ESP_ERR_INVALID_SIZE;
    esp_err_t err = esp_partition_read(partition, 0, &header, sizeof(header));
    if (err != ESP_OK) return err;
    /* Compare the entire generated header before trusting any offsets/counts.
     * A valid resource for another font/metadata version is also rejected. */
    if (memcmp(&header, font_resource_expected_header, sizeof(header)) != 0)
        return ESP_ERR_INVALID_VERSION;
    if (header.image_size > partition->size) return ESP_ERR_INVALID_SIZE;

    const void *mapping = NULL;
    esp_partition_mmap_handle_t handle;
    err = esp_partition_mmap(partition, 0, header.image_size,
                             ESP_PARTITION_MMAP_DATA, &mapping, &handle);
    if (err != ESP_OK) return err;
    const uint8_t *bytes = mapping;
    if (esp_rom_crc32_le(0, bytes + sizeof(header), header.image_size - sizeof(header)) != header.payload_crc) {
        esp_partition_munmap(handle);
        return ESP_ERR_INVALID_CRC;
    }

    font_harmony_bind(bytes + header.bitmap_offset,
        (const lv_font_fmt_txt_glyph_dsc_t *)(bytes + header.glyph_offset));
    s_font_resource_ctx.mapping = bytes;
    s_font_resource_ctx.map_handle = handle;
    ESP_LOGI(TAG, "Mapped font resource: %" PRIu32 " bytes (no full-font RAM copy)", header.image_size);
    return ESP_OK;
}

const lv_font_t *font_resource_get(void)
{
    return s_font_resource_ctx.mapping ? &font_harmony : &font_emergency;
}
