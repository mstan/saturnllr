#include "vdp2.h"
#include "memory.h"

#include <string.h>

enum {
    DISPLAY_ENABLE = 0x8000, BACK_COLOR_BORDER = 0x0100, RGB_SPRITES = 0x0020,
    LINE_SCROLL_X = 2, LINE_SCROLL_Y = 4, LINE_ZOOM_X = 8,
    SPRITE_FRAME_WIDTH = 512
};

typedef struct {
    unsigned base, map[4], width, height, cell_size, name_bytes, pages_wide, pages_high;
    unsigned palette, bits_per_pixel, priority, mix, scroll_flags, scroll_table;
    int scroll_x, scroll_y, step_x, step_y, color_offset[3];
    uint16_t pattern_control;
    bool bitmap, opaque, sprites;
} Vdp2Layer;

static uint16_t reg(const SaturnVdp2 *video, unsigned offset)
{
    return video->registers[offset / 2];
}

static uint32_t vram_at(const SaturnVdp2 *video, unsigned address, unsigned size)
{
    return saturn_read_be(video->vram + (address & (sizeof(video->vram) - 1)), size);
}

static int signed_field(unsigned value, unsigned bits)
{
    const unsigned sign = 1u << (bits - 1);
    return (int)((value & (sign * 2 - 1)) ^ sign) - (int)sign;
}

static unsigned table_address(const SaturnVdp2 *video, unsigned offset)
{
    return (((reg(video, offset) & 7u) << 16) | reg(video, offset + 2)) * 2;
}

static void color_offset(const SaturnVdp2 *video, unsigned selector, int value[3])
{
    if (reg(video, 0x110) & (1u << selector)) {
        const unsigned bank = (reg(video, 0x112) & (1u << selector)) ? 0x11a : 0x114;
        for (unsigned component = 0; component < 3; ++component)
            value[component] = signed_field(reg(video, bank + 2 * component), 9);
    }
}

static bool prepare_layer(const SaturnVdp2 *video, unsigned index, Vdp2Layer *layer)
{
    const unsigned config = index < 2 ? (reg(video, 0x028) >> (8 * index)) & 0xff :
                                       (reg(video, 0x02a) >> (4 * (index - 2))) & 3;
    const unsigned depth = index < 2 ? (config >> 4) & 7 : (config >> 1) & 1;
    const unsigned map_bank = (reg(video, 0x03c) >> (4 * index)) & 7;
    const unsigned size = (config >> 2) & 3;
    const unsigned plane = (reg(video, 0x03a) >> (2 * index)) & 3;
    if (depth > 1 || plane == 2)
        return false;
    layer->bits_per_pixel = depth ? 8 : 4;
    layer->opaque = (reg(video, 0x020) & (0x100u << index)) != 0;
    layer->priority = (reg(video, 0x0f8 + (index & 2)) >> (8 * (index & 1))) & 7;
    layer->mix = 32;
    if (reg(video, 0x0ec) & (1u << index))
        layer->mix -= (reg(video, 0x108 + (index & 2)) >> (8 * (index & 1))) & 31;
    layer->palette = ((reg(video, 0x0e4) >> (4 * index)) & 7) * 256;
    color_offset(video, index, layer->color_offset);

    layer->bitmap = index < 2 && (config & 2);
    if (layer->bitmap) {
        layer->width = 512u << (size >> 1);
        layer->height = 256u << (size & 1);
        layer->base = map_bank * 0x20000;
        layer->palette += ((reg(video, 0x02c) >> (8 * index)) & 7) * 256;
    } else {
        layer->pattern_control = reg(video, 0x030 + 2 * index);
        layer->name_bytes = (layer->pattern_control & 0x8000) ? 2 : 4;
        layer->cell_size = config & 1 ? 16 : 8;
        layer->pages_wide = plane ? 2 : 1;
        layer->pages_high = (plane & 2) ? 2 : 1;
        const unsigned names_per_row = 512 / layer->cell_size;
        const unsigned page_bytes = names_per_row * names_per_row * layer->name_bytes;
        const unsigned pages = layer->pages_wide * layer->pages_high;
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned map = reg(video, 0x040 + 4 * index + (i & 2));
            const unsigned page_number = (map_bank << 6) | ((map >> (8 * (i & 1))) & 63);
            layer->map[i] = (page_number & ~(pages - 1)) * page_bytes;
        }
        layer->width = 1024 * layer->pages_wide;
        layer->height = 1024 * layer->pages_high;
    }

    layer->step_x = layer->step_y = 256;
    if (index < 2) {
        const unsigned scroll = 0x070 + 16 * index;
        layer->scroll_x = (reg(video, scroll) & 0x7ff) * 256 + (reg(video, scroll + 2) >> 8);
        layer->scroll_y = (reg(video, scroll + 4) & 0x7ff) * 256 + (reg(video, scroll + 6) >> 8);
        layer->step_x = (reg(video, scroll + 8) & 7) * 256 + (reg(video, scroll + 10) >> 8);
        layer->step_y = (reg(video, scroll + 12) & 7) * 256 + (reg(video, scroll + 14) >> 8);
        layer->scroll_flags = (reg(video, 0x09a) >> (8 * index)) & 0x3f;
        if (layer->scroll_flags & 1)
            return false; /* Vertical cell scroll is a separate fetch. */
        layer->scroll_table = table_address(video, 0x0a0 + 4 * index) & ~3u;
    } else {
        layer->scroll_x = (reg(video, 0x090 + 4 * (index - 2)) & 0x7ff) * 256;
        layer->scroll_y = (reg(video, 0x092 + 4 * (index - 2)) & 0x7ff) * 256;
    }
    return true;
}

typedef struct { int x, y, step_x; } Vdp2Line;

static Vdp2Line prepare_line(const SaturnVdp2 *video, const Vdp2Layer *layer, unsigned y)
{
    Vdp2Line line = {layer->scroll_x, layer->scroll_y + (int)y * layer->step_y, layer->step_x};
    const unsigned flags = layer->scroll_flags;
    if (flags & 14) {
        const unsigned interval = 1u << (flags >> 4);
        const unsigned fields = !!(flags & LINE_SCROLL_X) + !!(flags & LINE_SCROLL_Y) + !!(flags & LINE_ZOOM_X);
        unsigned data = layer->scroll_table + (y / interval) * fields * 4;
        if (flags & LINE_SCROLL_X) {
            line.x += signed_field(vram_at(video, data, 4) >> 8, 19);
            data += 4;
        }
        if (flags & LINE_SCROLL_Y) {
            line.y = layer->scroll_y + signed_field(vram_at(video, data, 4) >> 8, 19) +
                     (int)(y & (interval - 1)) * layer->step_y;
            data += 4;
        }
        if (flags & LINE_ZOOM_X)
            line.step_x = (int)((vram_at(video, data, 4) >> 8) & 0x7ff);
    }
    return line;
}

static unsigned tile_pixel_address(const SaturnVdp2 *video, const Vdp2Layer *layer,
                                   unsigned x, unsigned y, unsigned *palette, unsigned *pixel)
{
    const unsigned plane_width = layer->pages_wide * 512;
    const unsigned plane_height = layer->pages_high * 512;
    unsigned address = layer->map[(y / plane_height) * 2 + (x / plane_width)];
    x &= plane_width - 1;
    y &= plane_height - 1;
    const unsigned row = 512 / layer->cell_size;
    const unsigned page = (y / 512) * layer->pages_wide + x / 512;
    address += (page * row * row + ((y & 511) / layer->cell_size) * row +
                (x & 511) / layer->cell_size) * layer->name_bytes;
    const unsigned name = vram_at(video, address, 2);
    unsigned character;
    unsigned flip;
    unsigned palette_number;
    if (layer->name_bytes == 4) {
        character = vram_at(video, address + 2, 2) & 0x7fff;
        flip = name >> 14;
        palette_number = name & 0x7f;
    } else {
        const unsigned auxiliary = layer->pattern_control & 0x1f;
        const bool twelve_bits = (layer->pattern_control & 0x4000) != 0;
        const unsigned low = name & (twelve_bits ? 0x0fff : 0x03ff);
        flip = twelve_bits ? 0 : (name >> 10) & 3;
        if (layer->cell_size == 8)
            character = low | ((auxiliary & (twelve_bits ? 0x1c : 0x1f)) << 10);
        else
            character = (low << 2) | ((auxiliary & (twelve_bits ? 0x10 : 0x1c)) << 10) | (auxiliary & 3);
        palette_number = layer->bits_per_pixel == 8 ? ((name >> 12) & 7) << 4 :
                         (name >> 12) | (layer->pattern_control & 0xe0) >> 1;
    }
    x &= layer->cell_size - 1;
    y &= layer->cell_size - 1;
    if (flip & 1)
        x = layer->cell_size - 1 - x;
    if (flip & 2)
        y = layer->cell_size - 1 - y;
    if (layer->cell_size == 16)
        character += ((y / 8) * 2 + x / 8) * (layer->bits_per_pixel / 4);
    *palette += (layer->bits_per_pixel == 8 ? palette_number & 0x70 : palette_number) * 16;
    *pixel = (y & 7) * 8 + (x & 7);
    return character * 32;
}

static bool background_pixel(const SaturnVdp2 *video, const Vdp2Layer *layer,
                             unsigned x, unsigned y, uint16_t *color)
{
    unsigned palette = layer->palette;
    unsigned pixel = y * layer->width + x;
    const unsigned source = layer->bitmap ? layer->base : tile_pixel_address(video, layer, x, y, &palette, &pixel);
    unsigned pen;
    if (layer->bits_per_pixel == 8) {
        pen = vram_at(video, source + pixel, 1);
    } else {
        const unsigned packed = vram_at(video, source + pixel / 2, 1);
        pen = (packed >> ((pixel & 1) ? 0 : 4)) & 15;
    }
    if (pen == 0 && !layer->opaque)
        return false;
    const unsigned cram_mask = (video->ram_control & 0x1000) ? 0x7ff : 0x3ff;
    *color = (uint16_t)saturn_read_be(video->cram + ((palette + pen) & cram_mask) * 2, 2);
    return true;
}

static void composite(uint8_t pixel[3], unsigned color, const int offset[3], unsigned ratio)
{
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned component = (color >> (i * 5)) & 31;
        const int adjusted = (int)((component << 3) | (component >> 2)) + offset[i];
        const unsigned output = adjusted < 0 ? 0 : adjusted > 255 ? 255 : (unsigned)adjusted;
        pixel[i] = ratio == 32 ? (uint8_t)output : (uint8_t)((output * ratio + pixel[i] * (32 - ratio)) / 32);
    }
}

bool saturn_vdp2_render(const SaturnVdp2 *video, const uint8_t *sprites, uint8_t *rgb,
                        size_t capacity, unsigned *width, unsigned *height)
{
    if (video->tvmd & 2)
        return false; /* Only normal-resolution, noninterlaced scanout is implemented. */
    *width = video->tvmd & 1 ? 352 : 320;
    *height = video->tvmd & 0x10 ? 240 : 224;
    if (capacity < (size_t)*width * *height * 3)
        return false;
    if (!(video->tvmd & (DISPLAY_ENABLE | BACK_COLOR_BORDER))) {
        memset(rgb, 0, (size_t)*width * *height * 3);
        return true;
    }

    const unsigned enabled = (video->tvmd & DISPLAY_ENABLE) ? reg(video, 0x020) : 0;
    if ((enabled & 0x30) || (video->ram_control & 0x2000) || (reg(video, 0x022) & enabled & 0x1f) ||
        reg(video, 0x0d0) || reg(video, 0x0d2) || reg(video, 0x0d4) || reg(video, 0x0d6) ||
        reg(video, 0x0e8) || reg(video, 0x0ea) || reg(video, 0x0ee) || (reg(video, 0x0ec) & 0xffe0))
        return false;

    Vdp2Layer layers[5] = {0};
    for (unsigned i = 0; i < 4; ++i) {
        if ((enabled & (1u << i)) && !prepare_layer(video, i, &layers[i]))
            return false;
    }
    if (video->tvmd & DISPLAY_ENABLE) {
        layers[4].sprites = true;
        layers[4].priority = reg(video, 0x0f0) & 7;
        layers[4].mix = 32;
        color_offset(video, 6, layers[4].color_offset);
    }

    /* Visit contributing layers from back to front, preserving hardware tie order. */
    static const unsigned tie_order[] = {3, 2, 1, 0, 4};
    unsigned order[5], count = 0;
    for (unsigned i = 0; i < 5; ++i) {
        const unsigned index = tie_order[i];
        if (!layers[index].priority)
            continue;
        unsigned j = count++;
        while (j && layers[order[j - 1]].priority > layers[index].priority) {
            order[j] = order[j - 1];
            --j;
        }
        order[j] = index;
    }

    const unsigned back = table_address(video, 0x0ac);
    const bool back_per_line = (reg(video, 0x0ac) & 0x8000) != 0;
    int back_offset[3] = {0};
    color_offset(video, 5, back_offset);
    for (unsigned y = 0; y < *height; ++y) {
        const unsigned back_color = vram_at(video, back + (back_per_line ? y * 2 : 0), 2);
        Vdp2Line lines[4];
        for (unsigned i = 0; i < 4; ++i)
            lines[i] = prepare_line(video, &layers[i], y);
        for (unsigned x = 0; x < *width; ++x, rgb += 3) {
            composite(rgb, back_color, back_offset, 32);
            for (unsigned n = 0; n < count; ++n) {
                const unsigned i = order[n];
                const Vdp2Layer *const layer = &layers[i];
                uint16_t color;
                if (layer->sprites) {
                    color = (uint16_t)saturn_read_be(sprites + (y * SPRITE_FRAME_WIDTH + x) * 2, 2);
                    if (!color)
                        continue;
                    if (!(color & 0x8000) || !(reg(video, 0x0e0) & RGB_SPRITES))
                        return false;
                } else {
                    const unsigned sx = ((uint32_t)(lines[i].x + (int)x * lines[i].step_x) >> 8) & (layer->width - 1);
                    const unsigned sy = ((uint32_t)lines[i].y >> 8) & (layer->height - 1);
                    if (!background_pixel(video, layer, sx, sy, &color))
                        continue;
                }
                composite(rgb, color, layer->color_offset, layer->mix);
            }
        }
    }
    return true;
}
