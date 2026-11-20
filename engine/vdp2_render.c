#include "vdp2.h"
#include "memory.h"

#include <string.h>

enum {
    DISPLAY_ENABLE = 0x8000, BACK_COLOR_BORDER = 0x0100, RGB_SPRITES = 0x0020,
    LINE_SCROLL_X = 2, LINE_SCROLL_Y = 4, LINE_ZOOM_X = 8,
    SPRITE_FRAME_WIDTH = 512, ROTATION_LAYER = 4, SPRITE_LAYER = 5, FIXED_ONE = 65536
};

typedef struct {
    int64_t origin[2], horizontal[2], vertical[2];
} Vdp2Rotation;

typedef struct {
    unsigned base, map[16], width, height, cell_size, name_bytes, pages_wide, pages_high, maps_wide;
    unsigned palette, bits_per_pixel, priority, mix, scroll_flags, scroll_table;
    int scroll_x, scroll_y, step_x, step_y, color_offset[3];
    uint16_t pattern_control;
    bool bitmap, opaque, sprites, rotates;
    Vdp2Rotation rotation;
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

static int64_t fixed_floor(int64_t value)
{
    return value / FIXED_ONE - (value < 0 && value % FIXED_ONE != 0);
}

static int64_t project(const int matrix[3], const int vector[3])
{
    int64_t output = 0;
    for (unsigned i = 0; i < 3; ++i)
        output += fixed_floor((int64_t)matrix[i] * vector[i]);
    return output;
}

static void prepare_rotation(const SaturnVdp2 *video, unsigned select, Vdp2Rotation *rotation)
{
    const unsigned table = (table_address(video, 0x0bc) & ~0x83u) | select * 0x80;
    int shifted_start[3], shifted_view[3], center[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int view = signed_field(vram_at(video, table + 0x34 + i * 2, 2), 14) * FIXED_ONE;
        center[i] = signed_field(vram_at(video, table + 0x3c + i * 2, 2), 14) * FIXED_ONE;
        shifted_start[i] = signed_field(vram_at(video, table + i * 4, 4) & ~63u, 29) - view;
        shifted_view[i] = view - center[i];
    }
    const int vertical[3] = {
        signed_field(vram_at(video, table + 0x0c, 4) & ~63u, 19),
        signed_field(vram_at(video, table + 0x10, 4) & ~63u, 19), 0
    };
    const int horizontal[3] = {
        signed_field(vram_at(video, table + 0x14, 4) & ~63u, 19),
        signed_field(vram_at(video, table + 0x18, 4) & ~63u, 19), 0
    };
    for (unsigned axis = 0; axis < 2; ++axis) {
        int matrix[3];
        for (unsigned i = 0; i < 3; ++i)
            matrix[i] = signed_field(vram_at(video, table + 0x1c + axis * 12 + i * 4, 4) & ~63u, 20);
        const int shift = signed_field(vram_at(video, table + 0x44 + axis * 4, 4) & ~63u, 30);
        const int scale = signed_field(vram_at(video, table + 0x4c + axis * 4, 4), 24);
        rotation->origin[axis] = fixed_floor(scale * project(matrix, shifted_start)) +
                                 project(matrix, shifted_view) + center[axis] + shift;
        rotation->vertical[axis] = fixed_floor(scale * project(matrix, vertical));
        rotation->horizontal[axis] = fixed_floor(scale * project(matrix, horizontal));
    }
}

static bool prepare_layer(const SaturnVdp2 *video, unsigned index, Vdp2Layer *layer)
{
    const bool rotates = index == ROTATION_LAYER;
    const unsigned select = rotates ? reg(video, 0x0b0) & 3 : 0;
    if (select > 1)
        return false;
    const unsigned config = rotates ? reg(video, 0x02a) >> 8 :
                            index < 2 ? (reg(video, 0x028) >> (8 * index)) & 0xff :
                            (reg(video, 0x02a) >> (4 * (index - 2))) & 3;
    const unsigned depth = index < 2 || rotates ? (config >> 4) & 7 : (config >> 1) & 1;
    const unsigned map_bank = rotates ? (reg(video, 0x03e) >> (4 * select)) & 7 :
                              (reg(video, 0x03c) >> (4 * index)) & 7;
    const unsigned size = (config >> 2) & 3;
    const unsigned plane_control = reg(video, 0x03a) >> (2 * index + 4 * select);
    const unsigned plane = plane_control & 3;
    if (depth > 1 || plane == 2)
        return false;
    if (rotates && ((plane_control & 12) || (reg(video, 0x0b4) & (1u << (8 * select)))))
        return false; /* Alternate screen-over behavior and coefficient tables need their own sampling. */
    layer->rotates = rotates;
    layer->bits_per_pixel = depth ? 8 : 4;
    layer->opaque = (reg(video, 0x020) & (0x100u << index)) != 0;
    layer->priority = rotates ? reg(video, 0x0fc) & 7 :
                      (reg(video, 0x0f8 + (index & 2)) >> (8 * (index & 1))) & 7;
    layer->mix = 32;
    if (reg(video, 0x0ec) & (1u << index))
        layer->mix -= rotates ? reg(video, 0x10c) & 31 :
                      (reg(video, 0x108 + (index & 2)) >> (8 * (index & 1))) & 31;
    layer->palette = (rotates ? reg(video, 0x0e6) & 7 : (reg(video, 0x0e4) >> (4 * index)) & 7) * 256;
    color_offset(video, index, layer->color_offset);

    layer->bitmap = (index < 2 || rotates) && (config & 2);
    if (layer->bitmap) {
        layer->width = rotates ? 512 : 512u << (size >> 1);
        layer->height = 256u << (size & 1);
        layer->base = map_bank * 0x20000;
        layer->palette += (rotates ? reg(video, 0x02e) & 7 : (reg(video, 0x02c) >> (8 * index)) & 7) * 256;
    } else {
        layer->pattern_control = reg(video, 0x030 + 2 * index);
        layer->name_bytes = (layer->pattern_control & 0x8000) ? 2 : 4;
        layer->cell_size = config & 1 ? 16 : 8;
        layer->pages_wide = plane ? 2 : 1;
        layer->pages_high = (plane & 2) ? 2 : 1;
        layer->maps_wide = rotates ? 4 : 2;
        const unsigned names_per_row = 512 / layer->cell_size;
        const unsigned page_bytes = names_per_row * names_per_row * layer->name_bytes;
        const unsigned pages = layer->pages_wide * layer->pages_high;
        const unsigned maps = layer->maps_wide * layer->maps_wide;
        const unsigned map_register = rotates ? 0x050 + select * 16 : 0x040 + 4 * index;
        for (unsigned i = 0; i < maps; ++i) {
            const unsigned map = reg(video, map_register + (i & ~1u));
            const unsigned page_number = (map_bank << 6) | ((map >> (8 * (i & 1))) & 63);
            layer->map[i] = (page_number & ~(pages - 1)) * page_bytes;
        }
        layer->width = 512 * layer->maps_wide * layer->pages_wide;
        layer->height = 512 * layer->maps_wide * layer->pages_high;
    }

    layer->step_x = layer->step_y = 256;
    if (rotates) {
        prepare_rotation(video, select, &layer->rotation);
    } else if (index < 2) {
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

typedef struct { int64_t x, y, step_x, step_y; } Vdp2Line;

static Vdp2Line prepare_line(const SaturnVdp2 *video, const Vdp2Layer *layer, unsigned y)
{
    if (layer->rotates) {
        const Vdp2Rotation *rot = &layer->rotation;
        return (Vdp2Line){rot->origin[0] + y * rot->vertical[0], rot->origin[1] + y * rot->vertical[1],
                          rot->horizontal[0], rot->horizontal[1]};
    }
    Vdp2Line line = {layer->scroll_x, layer->scroll_y + (int)y * layer->step_y, layer->step_x, 0};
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
    return (Vdp2Line){line.x * 256, line.y * 256, line.step_x * 256, 0};
}

static unsigned tile_pixel_address(const SaturnVdp2 *video, const Vdp2Layer *layer,
                                   unsigned x, unsigned y, unsigned *palette, unsigned *pixel)
{
    const unsigned plane_width = layer->pages_wide * 512;
    const unsigned plane_height = layer->pages_high * 512;
    unsigned address = layer->map[(y / plane_height) * layer->maps_wide + (x / plane_width)];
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

static uint32_t rgb555(unsigned word)
{
    const unsigned high = ((word << 3) & 0xf8) | ((word << 6) & 0xf800) | ((word << 9) & 0xf80000);
    return high | ((high >> 5) & 0x070707);
}

static uint32_t palette_color(const SaturnVdp2 *video, unsigned index)
{
    const unsigned mode = (video->ram_control >> 12) & 3;
    if (mode == 2) {
        const unsigned offset = (index & 0x3ff) * 2;
        const uint32_t high = saturn_read_be(video->cram + offset, 2) & 255;
        return high << 16 | saturn_read_be(video->cram + 0x800 + offset, 2);
    }
    const unsigned mask = mode == 1 ? 0x7ff : 0x3ff;
    return rgb555(saturn_read_be(video->cram + (index & mask) * 2, 2));
}

static bool background_pixel(const SaturnVdp2 *video, const Vdp2Layer *layer,
                             unsigned x, unsigned y, uint32_t *color)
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
    *color = palette_color(video, palette + pen);
    return true;
}

static void composite(uint8_t pixel[3], uint32_t color, const int offset[3], unsigned ratio)
{
    for (unsigned i = 0; i < 3; ++i) {
        const int adjusted = (int)((color >> (i * 8)) & 255) + offset[i];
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
    const unsigned color_calculation = reg(video, 0x0ec);
    if ((enabled & 0x20) || (video->ram_control & 0x3000) == 0x3000 || (reg(video, 0x022) & enabled & 0x1f) ||
        reg(video, 0x0d0) || reg(video, 0x0d2) || reg(video, 0x0d4) || reg(video, 0x0d6) ||
        reg(video, 0x0e8) || reg(video, 0x0ea) || reg(video, 0x0ee) || (color_calculation & 0x60) ||
        ((color_calculation & 0xff00) && (color_calculation & enabled & 0x1f)))
        return false;

    Vdp2Layer layers[6] = {0};
    for (unsigned i = 0; i < SPRITE_LAYER; ++i) {
        if ((enabled & (1u << i)) && !prepare_layer(video, i, &layers[i]))
            return false;
    }
    if (video->tvmd & DISPLAY_ENABLE) {
        Vdp2Layer *sprite_layer = &layers[SPRITE_LAYER];
        sprite_layer->sprites = true;
        sprite_layer->priority = reg(video, 0x0f0) & 7;
        sprite_layer->mix = 32;
        color_offset(video, 6, sprite_layer->color_offset);
    }

    /* Visit contributing layers from back to front, preserving hardware tie order. */
    static const unsigned tie_order[] = {3, 2, 1, 0, ROTATION_LAYER, SPRITE_LAYER};
    unsigned order[6], count = 0;
    for (unsigned i = 0; i < sizeof(tie_order) / sizeof(tie_order[0]); ++i) {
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
        const uint32_t back_color = rgb555(vram_at(video, back + (back_per_line ? y * 2 : 0), 2));
        Vdp2Line lines[SPRITE_LAYER];
        for (unsigned i = 0; i < SPRITE_LAYER; ++i)
            lines[i] = prepare_line(video, &layers[i], y);
        for (unsigned x = 0; x < *width; ++x, rgb += 3) {
            composite(rgb, back_color, back_offset, 32);
            for (unsigned n = 0; n < count; ++n) {
                const unsigned i = order[n];
                const Vdp2Layer *const layer = &layers[i];
                uint32_t color;
                if (layer->sprites) {
                    const unsigned word = saturn_read_be(sprites + (y * SPRITE_FRAME_WIDTH + x) * 2, 2);
                    if (!word)
                        continue;
                    if (!(word & 0x8000) || !(reg(video, 0x0e0) & RGB_SPRITES))
                        return false;
                    color = rgb555(word);
                } else {
                    const unsigned sx = (unsigned)fixed_floor(lines[i].x + x * lines[i].step_x) & (layer->width - 1);
                    const unsigned sy = (unsigned)fixed_floor(lines[i].y + x * lines[i].step_y) & (layer->height - 1);
                    if (!background_pixel(video, layer, sx, sy, &color))
                        continue;
                }
                composite(rgb, color, layer->color_offset, layer->mix);
            }
        }
    }
    return true;
}
