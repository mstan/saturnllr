#define SATURNLLR_GPU_SHADER
#include "../../engine/vdp2_gpu_frame.h"

Texture2D<uint> sprites : register(t0, space0);
ByteAddressBuffer video_memory : register(t1, space0);
ByteAddressBuffer frame : register(t2, space0);
RWTexture2D<float4> output_image : register(u0, space1);

cbuffer Dispatch : register(b0, space2) {
    uint output_width, output_height, sprite_scale, sprite_offset;
    uint fine_lines;
};

uint byte_at(uint address)
{
    return (video_memory.Load(address & ~3u) >> ((address & 3u) * 8)) & 255u;
}

uint word_at(uint address)
{
    return (byte_at(address) << 8) | byte_at(address + 1);
}

uint vram_at(uint address, uint bytes)
{
    address &= 0x7ffff;
    if (bytes == 1)
        return byte_at(address);
    const uint high = word_at(address);
    return bytes == 2 ? high : (high << 16) | word_at((address + 2) & 0x7ffff);
}

uint3 unpack_color(uint color)
{
    return (color >> uint3(0, 8, 16)) & 255;
}

uint rgb555(uint word)
{
    const uint high = ((word << 3) & 0xf8) | ((word << 6) & 0xf800) | ((word << 9) & 0xf80000);
    return high | ((high >> 5) & 0x070707);
}

uint palette_color(uint index, uint mode, out bool special)
{
    const uint offset = 0x80000 + (index & (mode == 1 ? 0x7ff : 0x3ff)) * 2;
    const uint high = word_at(offset);
    special = (high & 0x8000) != 0;
    return mode == 2 ? ((high & 255) << 16) | word_at(offset + 0x800) : rgb555(high);
}

int signed_coefficient(uint value, uint bytes)
{
    const uint shift = bytes == 2 ? 17 : 8;
    return (int)(value << shift) >> shift;
}

/* The software renderer's cell_scroll: margins continue the nearest displayed column. */
float cell_scroll(SaturnVdp2GpuLayer layer, SaturnVdp2GpuLine scan, float x, uint width)
{
    x = x < 0 ? 0 : x >= width ? width - 1 : x;
    int column = ((int)floor(scan.x + x) >> 3) - ((int)floor(scan.x) >> 3) - (int)layer.cell_scroll_delay;
    if (column < 0)
        column = layer.cell_scroll_delay == 1 ? 0 : width / 8;
    const uint entry = vram_at(layer.cell_scroll_table + column * layer.cell_scroll_step, 4);
    return ((entry >> 8) & 0x7ffff) / 256.0;
}

bool source_position(SaturnVdp2GpuLayer layer, SaturnVdp2GpuLine scan, float x, uint width, out float2 position)
{
    if (layer.mosaic_x > 1)
        x = floor(x / layer.mosaic_x) * layer.mosaic_x;
    position = float2(scan.x, scan.y) + x * float2(scan.step_x, scan.step_y);
    if (scan.transparent)
        return false;
    if (layer.coefficient_bytes && layer.coefficient_dx) {
        const uint address = scan.coefficient + (uint)(int)(x * layer.coefficient_dx);
        const uint offset = ((layer.coefficient_offset + (address >> 16)) *
                             layer.coefficient_bytes) & 0x7ffff;
        uint entry;
        if (layer.flags & SATURN_GPU_LAYER_COLOR_COEFFICIENTS) {
            const uint colors = 0x80800 + (offset & 0x7ff);
            entry = word_at(colors);
            if (layer.coefficient_bytes == 4)
                entry = (entry << 16) | word_at(colors + 2);
        } else {
            const bool available = !layer.coefficient_banks ||
                                   (layer.coefficient_banks & (1u << (offset >> 17)));
            entry = available ? vram_at(offset, layer.coefficient_bytes) : 0;
        }
        if (entry & (1u << (layer.coefficient_bytes * 8 - 1)))
            return false;
        const float value = (float)signed_coefficient(entry, layer.coefficient_bytes);
        float2 scale = float2(layer.scale_x, layer.scale_y);
        float2 translation = float2(layer.translation_x, layer.translation_y);
        if (layer.coefficient_mode == 3) {
            translation.x = value * (layer.coefficient_bytes == 2 ? 0.25 : 1.0 / 256.0);
        } else {
            const float factor = value / (layer.coefficient_bytes == 2 ? 1024.0 : 65536.0);
            if (layer.coefficient_mode != 2)
                scale.x = factor;
            if (layer.coefficient_mode != 1)
                scale.y = factor;
        }
        position = position * scale + translation;
    }
    if (layer.cell_scroll_step)
        position.y += cell_scroll(layer, scan, x, width);
    return true;
}

SaturnVdp2GpuLine line_at(uint layer_index, uint y)
{
    return frame.Load<SaturnVdp2GpuLine>(SATURN_GPU_LINES_OFFSET +
                                         (layer_index * SATURN_GPU_VDP2_LINES + y) * SATURN_GPU_LINE_SIZE);
}

/* How far to go from one console line toward the next. Where a picture is split between lines, the
 * screen continues the way it came; where every line goes its own way, the line is held as on the console. */
float2 line_step(float2 before, float2 after, bool has_before, bool has_after)
{
    const float a = max(abs(before.x), abs(before.y)), b = max(abs(after.x), abs(after.y));
    const bool forward = has_after && (!has_before || b <= 2 * a + 1);
    const float2 step = forward ? after : has_before ? before : 0;
    return (forward ? b : a) > 16 ? 0 : step;
}

bool source_coordinates(SaturnVdp2GpuLayer layer, uint layer_index, uint y, float between, uint height,
                        float x, uint width, out int2 source)
{
    float2 position;
    const bool shown = source_position(layer, line_at(layer_index, y), x, width, position);
    if (shown && between > 0) {
        float2 above = 0, below = 0;
        const bool has_above = y > 0 && source_position(layer, line_at(layer_index, y - 1), x, width, above);
        const bool has_below = y + 1 < height && source_position(layer, line_at(layer_index, y + 1), x, width, below);
        position += between * line_step(position - above, below - position, has_above, has_below);
    }
    source = (int2)floor(position);
    return shown;
}

uint tile_pixel_address(SaturnVdp2GpuLayer layer, uint2 xy, bool repeat_name,
                        inout uint palette, out uint pixel, out uint special)
{
    const uint2 plane_size = uint2(layer.pages_wide, layer.pages_high) * 512;
    const uint2 plane = xy / plane_size;
    uint address = layer.map[plane.y * layer.maps_wide + plane.x];
    xy &= plane_size - 1;
    const uint row = 512 / layer.cell_size;
    const uint page = (xy.y / 512) * layer.pages_wide + xy.x / 512;
    const uint2 cell = (xy & 511) / layer.cell_size;
    address += (page * row * row + cell.y * row + cell.x) * layer.name_bytes;
    const uint name = repeat_name ? layer.screen_over_name : vram_at(address, 2);
    uint character, flip, palette_number;
    if (!repeat_name && layer.name_bytes == 4) {
        character = vram_at(address + 2, 2) & 0x7fff;
        flip = name >> 14;
        palette_number = name & 0x7f;
        special = ((name >> 13) & 1) * SATURN_GPU_SPECIAL_PRIORITY | ((name >> 12) & 1) * SATURN_GPU_SPECIAL_COLOR;
    } else {
        const uint auxiliary = layer.pattern_control & 31;
        special = ((layer.pattern_control >> 9) & 1) * SATURN_GPU_SPECIAL_PRIORITY |
                  ((layer.pattern_control >> 8) & 1) * SATURN_GPU_SPECIAL_COLOR;
        const bool twelve_bits = (layer.pattern_control & 0x4000) != 0;
        const uint low = name & (twelve_bits ? 0xfff : 0x3ff);
        flip = twelve_bits ? 0 : (name >> 10) & 3;
        character = layer.cell_size == 8
            ? low | ((auxiliary & (twelve_bits ? 0x1c : 0x1f)) << 10)
            : (low << 2) | ((auxiliary & (twelve_bits ? 0x10 : 0x1c)) << 10) | (auxiliary & 3);
        palette_number = layer.bits_per_pixel == 8
            ? ((name >> 12) & 7) << 4
            : (name >> 12) | ((layer.pattern_control & 0xe0) >> 1);
    }
    xy &= layer.cell_size - 1;
    if (flip & 1)
        xy.x = layer.cell_size - 1 - xy.x;
    if (flip & 2)
        xy.y = layer.cell_size - 1 - xy.y;
    if (layer.cell_size == 16)
        character += ((xy.y / 8) * 2 + (xy.x / 8)) * (layer.bits_per_pixel / 4);
    if (layer.color_mode < 2)
        palette += (layer.bits_per_pixel == 8 ? palette_number & 0x70 : palette_number) * 16;
    pixel = (xy.y & 7) * 8 + (xy.x & 7);
    return character * 32;
}

uint special_dot(SaturnVdp2GpuLayer layer, uint dot_code)
{
    return (layer.special >> (8 + ((dot_code >> 1) & 7))) & 1 ? SATURN_GPU_SPECIAL_DOT : 0;
}

bool special_selected(uint mode, uint special, uint character_bit)
{
    return (special & character_bit) && (mode == 1 || (special & SATURN_GPU_SPECIAL_DOT));
}

/* `marked` is the color data's top bit. */
bool background_pixel(SaturnVdp2GpuLayer layer, int2 coordinate, uint cram_mode, out uint color, out bool marked,
                      out uint special)
{
    color = 0;
    marked = false;
    special = (layer.special >> 4) & 3;
    const uint2 size = uint2(layer.width, layer.height);
    const uint2 cutoff = layer.screen_over == 3 ? uint2(512, 512) : size;
    const bool outside = any(coordinate < 0) || any((uint2)coordinate >= cutoff);
    if (outside && layer.screen_over >= 2)
        return false;
    const uint2 xy = (uint2)coordinate & (size - 1);
    uint palette = layer.palette;
    uint pixel = xy.y * size.x + xy.x;
    uint address = layer.base;
    if (!(layer.flags & SATURN_GPU_LAYER_BITMAP))
        address = tile_pixel_address(layer, xy, outside && layer.screen_over == 1, palette, pixel, special);
    const bool opaque = (layer.flags & SATURN_GPU_LAYER_OPAQUE) != 0;
    if (layer.color_mode >= 2) {
        const uint bytes = layer.bits_per_pixel / 8;
        const uint data = vram_at(address + pixel * bytes, bytes);
        if (layer.color_mode == 2) {
            const uint index = data & 0x7ff;
            special |= special_dot(layer, index);
            color = palette_color(palette + index, cram_mode, marked);
            return index || opaque;
        }
        marked = (data & (1u << (layer.bits_per_pixel - 1))) != 0;
        color = layer.color_mode == 3 ? rgb555(data) : data & 0xffffff;
        return marked || opaque;
    }
    const uint packed = vram_at(address + (layer.bits_per_pixel == 8 ? pixel : pixel / 2), 1);
    const uint pen = layer.bits_per_pixel == 8 ? packed : (packed >> ((pixel & 1) ? 0 : 4)) & 15;
    special |= special_dot(layer, pen);
    color = palette_color(palette + pen, cram_mode, marked);
    return pen || opaque;
}

struct Pixel {
    uint3 color;
    uint rank, ratio, layer;
    bool direct, calculate;
    uint shadow;
};

/* The Vdp2Shadow values of engine/vdp2_render.c. */
#define SPRITE_SHADOW 1u
#define SHADOW_BEHIND 2u

void insert_pixel(inout Pixel top, inout Pixel next, inout Pixel below, Pixel pixel)
{
    if (pixel.rank > top.rank) {
        const Pixel previous = top;
        top = pixel;
        pixel = previous;
    }
    if (pixel.rank > next.rank) {
        const Pixel previous = next;
        next = pixel;
        pixel = previous;
    }
    if (pixel.rank > below.rank)
        below = pixel;
}

/* The software renderer's top_weight, for the one ratio register that arrives unconverted. */
uint top_weight(uint ratio)
{
    return 31 - (ratio & 31);
}

uint3 blend(uint3 top, uint3 next, uint ratio, bool add)
{
    return add ? min(top + next, 255) : (top * ratio + next * (32 - ratio)) / 32;
}

Pixel sprite_pixel(uint word, SaturnVdp2GpuRegisters regs)
{
    static const uint3 formats[8] = {
        uint3(11, 14, 3), uint3(11, 13, 7), uint3(11, 14, 1), uint3(11, 13, 3),
        uint3(10, 13, 3), uint3(11, 12, 7), uint3(10, 12, 7), uint3(9, 12, 7)
    };
    const uint control = regs.sprite_control;
    const uint type = control & 7;
    const uint3 format = formats[type];
    const bool direct = (control & 32) && (word & 0x8000);
    const bool marked = type >= 2 && !direct && !(control & 16) && (word & 0x8000);
    if (type >= 2 && !direct)
        word &= 0x7fff;
    const uint mask = (1u << format.x) - 1;
    const uint pen = word & mask;
    Pixel result = (Pixel)0;
    const uint priority = regs.sprite_priority[direct ? 0 : (word >> format.y) & format.z];
    if (!direct && (pen == mask - 1 || (!word && marked && (regs.shadow_control & 0x100)))) {
        result.rank = priority ? priority * 8 + 6 : 0;
        result.shadow = SHADOW_BEHIND;
        return result;
    }
    if (!word)
        return result;
    const uint ratio_mask = (1u << (format.y - format.x)) - 1;
    const uint ratio_index = direct ? 0 : (word >> format.x) & ratio_mask;
    const uint compare = (control >> 8) & 7;
    const uint choice = (control >> 12) & 3;
    bool special = false;
    const uint color = direct ? rgb555(word) : palette_color(regs.sprite_palette + pen, regs.color_ram_mode, special);
    const bool calculate = choice == 0 ? priority <= compare : choice == 1 ? priority == compare :
                           choice == 2 ? priority >= compare : direct || special;
    result.color = unpack_color(color);
    result.rank = priority ? priority * 8 + 6 : 0;
    result.ratio = regs.sprite_ratio[ratio_index];
    result.layer = 5;
    result.direct = direct;
    result.calculate = calculate && (regs.color_calculation & 0x40);
    result.shadow = marked ? SPRITE_SHADOW : 0;
    return result;
}

/* A window's left edge and the end of its right one, both signed. */
float2 row_edges(uint y, uint w)
{
    const uint horizontal = frame.Load(SATURN_GPU_BACKDROP_OFFSET + y * SATURN_GPU_BACKDROP_SIZE + 8 + w * 4);
    return float2((int)(horizontal << 16) >> 16, ((int)horizontal >> 16) + 1.0);
}

bool window_hides(SaturnVdp2GpuRegisters regs, uint window, float x, uint y, float between)
{
    bool any = false, all = true;
    for (uint w = 0; w < 2; ++w) {
        if (!(window & (2u << (2 * w))))
            continue;
        const SaturnVdp2GpuWindow rect = regs.window[w];
        float2 edges = row_edges(y, w);
        if (between > 0 && edges.y > edges.x) {
            const float2 above = y > 0 ? row_edges(y - 1, w) : 0;
            const float2 below = y + 1 < regs.native_height ? row_edges(y + 1, w) : 0;
            edges += between * line_step(edges - above, below - edges, above.y > above.x, below.y > below.x);
        }
        const bool inside = x >= edges.x && x < edges.y &&
                            y >= rect.top && y <= rect.bottom;
        const bool marked = inside != (((window >> (2 * w)) & 1) != 0);
        any = any || marked;
        all = all && marked;
    }
    return (window & 0x80) ? all : any;
}

/* The software renderer's side_column. Between the dots of a finer picture, each source dot stays whole. */
float side_column(float x, float width, uint side_layers, uint layer)
{
    if (x >= 0 && x < width)
        return x;
    const float column = floor(x), part = x - column;
    if (side_layers & (1u << (layer + 8)))
        return (x < 0 ? -1 - column : 2 * width - 1 - column) + part;
    if (side_layers & (1u << (layer + 16)))
        return (x < 0 ? 0 : width - 1) + part;
    return x;
}

[numthreads(8, 8, 1)]
void main(uint3 index : SV_DispatchThreadID)
{
    if (index.x >= output_width || index.y >= output_height)
        return;
    const SaturnVdp2GpuRegisters regs = frame.Load<SaturnVdp2GpuRegisters>(0);
    if (regs.black) {
        output_image[index.xy] = float4(0, 0, 0, 1);
        return;
    }
    const uint native_width = regs.native_width;
    const uint margin = regs.margin;
    // Whole dots by whole numbers: a rounded quotient would show some columns' neighbours.
    const uint across = index.x * (native_width + 2 * margin);
    const float x = (float)((int)(across / output_width) - (int)margin) + (float)(across % output_width) / output_width;
    const uint y = index.y * regs.native_height / output_height;
    const float between = fine_lines ? (float)(index.y * regs.native_height % output_height) / output_height : 0;
    const bool side = x < 0 || x >= native_width;
    const uint enabled = regs.enabled;
    const uint color_calculation = regs.color_calculation;
    const uint line_mix = regs.line_mix;
    const SaturnVdp2GpuBackdrop backdrop = frame.Load<SaturnVdp2GpuBackdrop>(SATURN_GPU_BACKDROP_OFFSET + y * SATURN_GPU_BACKDROP_SIZE);
    Pixel top;
    top.color = unpack_color(backdrop.back_color);
    top.rank = 0;
    top.ratio = top_weight(line_mix >> 8);
    top.layer = 5;
    top.direct = true;
    top.calculate = false;
    top.shadow = 0;
    Pixel next = top, below = top;
    for (uint layer_index = 0; layer_index < SATURN_GPU_VDP2_LAYERS; ++layer_index) {
        const uint bit = 1u << layer_index;
        if (!(enabled & bit))
            continue;
        float sample_x = x;
        bool visible = !side || (regs.side_layers & bit);
        if (layer_index == regs.hud_layer && regs.hud_count) {
            for (uint i = 0; i < regs.hud_count; ++i) {
                const SaturnVdp2GpuHudRegion region = regs.hud[i];
                if (y < (region.top_left >> 16) || y >= (region.bottom_right >> 16))
                    continue;
                const uint left = region.top_left & 0xffff, right = region.bottom_right & 0xffff;
                const float source_x = x - region.offset;
                if (source_x >= left && source_x < right) {
                    sample_x = source_x;
                    visible = true;
                    break;
                }
                float from_left = x - left;
                if (side && regs.hud_repeat)
                    from_left -= floor(from_left / regs.hud_repeat) * regs.hud_repeat;
                if (from_left >= 0 && from_left < right - left)
                    visible = false;
            }
        }
        if (!visible)
            continue;
        const SaturnVdp2GpuLayer layer = frame.Load<SaturnVdp2GpuLayer>(SATURN_GPU_LAYERS_OFFSET + layer_index * SATURN_GPU_LAYER_SIZE);
        if (window_hides(regs, layer.window, x, y, between))
            continue;
        sample_x = side_column(sample_x, native_width, regs.side_layers, layer_index);
        /* A rotation screen keeps its normal-resolution dots, drawn at the scale of the sprites. */
        if (regs.high_resolution && layer_index == SATURN_GPU_ROTATION_LAYER)
            sample_x = (sample_x - (float)(index.x % sprite_scale) * (native_width + 2 * margin) / output_width) / 2;
        int2 source;
        uint color, special;
        bool marked;
        if (!source_coordinates(layer, layer_index, y, between, regs.native_height, sample_x, native_width, source))
            continue;
        if (!background_pixel(layer, source, regs.color_ram_mode, color, marked, special))
            continue;
        const uint base_priority = layer.rank >> 3, priority_mode = layer.special & 3, color_mode = (layer.special >> 2) & 3;
        const uint priority = !priority_mode ? base_priority : (base_priority & 6) |
                              (special_selected(priority_mode, special, SATURN_GPU_SPECIAL_PRIORITY) ? 1 : 0);
        if (!priority)
            continue;
        Pixel background;
        background.color = unpack_color(color);
        background.rank = priority * 8 + (layer.rank & 7);
        background.ratio = layer.mix;
        background.layer = layer_index;
        background.direct = layer.color_mode >= 3;
        background.shadow = 0;
        background.calculate = (color_calculation & bit) && (!color_mode || (color_mode == 3 ? marked :
                               special_selected(color_mode, special, SATURN_GPU_SPECIAL_COLOR)));
        insert_pixel(top, next, below, background);
    }
    bool shadowed = false;
    if (regs.sprites_enabled) {
        const uint2 sample_xy = (index.xy + uint2(sprite_offset, 0)) / sprite_scale;
        const uint word = sprites.Load(int3(sample_xy, 0));
        if (word) {
            const Pixel drawn = sprite_pixel(word, regs);
            if (drawn.shadow == SHADOW_BEHIND) {
                shadowed = drawn.rank > top.rank && ((regs.shadow_control >> top.layer) & 1);
            } else {
                insert_pixel(top, next, below, drawn);
                shadowed = top.shadow == SPRITE_SHADOW;
            }
        }
    }
    if (top.calculate) {
        if (regs.line_enabled & (1u << top.layer)) {
            below = next;
            next.color = unpack_color(backdrop.line_color);
            next.ratio = top_weight(line_mix);
            next.direct = false;
            next.calculate = (color_calculation & 0x20) != 0;
        }
        if ((color_calculation & 0x400) && next.calculate && (below.direct || !regs.color_ram_mode))
            next.color = blend(next.color, below.color, 16, false);
        const uint ratio = (color_calculation & 0x200) ? next.ratio : top.ratio;
        /* In high resolution, color RAM modes 1 and 2 calculate only over an RGB second image. */
        if (!regs.high_resolution || next.direct || !regs.color_ram_mode)
            top.color = blend(top.color, next.color, ratio, (color_calculation & 0x100) != 0);
    }
    /* The top image selects the color offset. Only the back screen has no priority. */
    const uint offset = top.layer == 5 && top.rank ? SATURN_GPU_SPRITE_COLOR_OFFSET : top.layer;
    top.color = (uint3)clamp((int3)top.color + int3(regs.color_offset[offset][0], regs.color_offset[offset][1],
                                                    regs.color_offset[offset][2]), 0, 255);
    if (shadowed)
        top.color /= 2;
    output_image[index.xy] = float4((float3)top.color / 255, 1);
}
