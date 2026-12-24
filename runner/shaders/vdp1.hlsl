#define SATURNLLR_GPU_SHADER
#include "../../engine/vdp1_gpu_frame.h"

ByteAddressBuffer video_memory : register(t0, space0);
ByteAddressBuffer commands : register(t1, space0);
ByteAddressBuffer tiles : register(t2, space0);
RWTexture2D<uint> framebuffer : register(u0, space1);

cbuffer Dispatch : register(b0, space2) {
    uint width, height, scale, origin;
    uint tiles_wide, references_offset, clear_surface, erase_enabled;
    int4 erase_rect;
    uint erase_color;
    uint wide_screen, active_width, reserved;
};

uint byte_at(uint address)
{
    address &= 0x7ffffu;
    return (video_memory.Load(address & ~3u) >> ((address & 3u) * 8)) & 255u;
}

uint word_at(uint address)
{
    return (byte_at(address) << 8) | byte_at(address + 1);
}

float cross2(float2 a, float2 b)
{
    return a.x * b.y - a.y * b.x;
}

float2 corner(SaturnVdp1GpuCommand cmd, uint index)
{
    return float2(cmd.x[index], cmd.y[index]);
}

bool segment(float2 position, float2 a, float2 b, out float t)
{
    const float2 delta = b - a;
    t = saturate(dot(position - a, delta) / max(dot(delta, delta), 0.0001));
    const float2 distance = position - (a + t * delta);
    return max(abs(distance.x), abs(distance.y)) <= 0.5;
}

bool quad_root(float v, float2 q, float2 b, float2 c, float2 d, float2 pad, out float2 uv)
{
    const float2 axis = b + d * v;
    const float length2 = dot(axis, axis);
    const float2 rest = q - c * v;
    const float u = length2 > 0.0001 ? dot(rest, axis) / length2 : 0;
    uv = saturate(float2(u, v));
    const float2 distance = q - c * uv.y - (b + d * uv.y) * uv.x;
    return u >= -pad.x && u <= 1 + pad.x && v >= -pad.y && v <= 1 + pad.y &&
           max(abs(distance.x), abs(distance.y)) <= 0.55;
}

/* Recover the position between the original left and right edges of a quad.
   Clipping does not move any vertex or change its texture coordinates. */
bool quad(SaturnVdp1GpuCommand cmd, float2 position, out float2 uv)
{
    const float2 a = corner(cmd, 0), p1 = corner(cmd, 1), p2 = corner(cmd, 2), p3 = corner(cmd, 3);
    const float2 q = position - a, b = p1 - a, c = p3 - a, d = p2 - p1 - c;
    const float2 pad = 0.75 / max(float2(max(length(b), length(b + d)), max(length(c), length(c + d))), 1);
    const float k0 = cross2(q, b), k1 = cross2(q, d) - cross2(c, b), k2 = -cross2(c, d);
    uv = 0;
    if (abs(k2) > 0.001) {
        const float discriminant = k1 * k1 - 4 * k2 * k0;
        if (discriminant >= 0) {
            const float r = sqrt(discriminant);
            if (quad_root((-k1 - r) / (2 * k2), q, b, c, d, pad, uv))
                return true;
            if (quad_root((-k1 + r) / (2 * k2), q, b, c, d, pad, uv))
                return true;
        }
    } else if (abs(k1) > 0.001) {
        if (quad_root(-k0 / k1, q, b, c, d, pad, uv))
            return true;
    }
    float t;
    if (segment(position, a, p1, t)) { uv = float2(t, 0); return true; }
    if (segment(position, p1, p2, t)) { uv = float2(1, t); return true; }
    if (segment(position, p3, p2, t)) { uv = float2(t, 1); return true; }
    if (segment(position, a, p3, t)) { uv = float2(0, t); return true; }
    return false;
}

uint half_luminance(uint color)
{
    return (color & 0x8000u) | ((color & 0x7bdeu) >> 1);
}

uint3 unpack_channels(uint color)
{
    return (color >> uint3(0, 5, 10)) & 31u;
}

uint gouraud_color(SaturnVdp1GpuCommand cmd, uint color, float2 uv)
{
    if (!(cmd.flags & SATURN_VDP1_GPU_GOURAUD) || !(color & 0x8000u))
        return color;
    const float3 top = lerp((float3)unpack_channels(cmd.shade[0]), (float3)unpack_channels(cmd.shade[1]), uv.x);
    const float3 bottom = lerp((float3)unpack_channels(cmd.shade[3]), (float3)unpack_channels(cmd.shade[2]), uv.x);
    const uint3 shaded = (uint3)clamp((float3)unpack_channels(color) + floor(lerp(top, bottom, uv.y)) - 16, 0, 31);
    return (color & 0x8000u) | shaded.x | (shaded.y << 5) | (shaded.z << 10);
}

uint read_texel(SaturnVdp1GpuCommand cmd, uint x, uint y)
{
    const uint texel = y * cmd.texture_width + x;
    if (cmd.texture_format == 5)
        return word_at(cmd.texture_address + texel * 2);
    if (cmd.texture_format < 2)
        return (byte_at(cmd.texture_address + texel / 2) >> ((texel & 1) ? 0 : 4)) & 15u;
    return byte_at(cmd.texture_address + texel);
}

/* line_texel in engine/vdp1.c, for a position along the line in dots. Each dot has "scale" pixels, whose
   centers lie at odd multiples of half a pixel. */
uint line_texel(SaturnVdp1GpuCommand cmd, float position, uint dots)
{
    const uint size = cmd.texture_width;
    const bool half_size = (cmd.flags & SATURN_VDP1_GPU_HIGH_SPEED_SHRINK) && dots < size;
    const uint texels = half_size ? size / 2 : size;
    const uint pixel = min((uint)max(floor(position * scale + 0.5 * scale), 0), dots * scale - 1);
    const uint at = 2 * (cmd.flags & SATURN_VDP1_GPU_FLIP_X ? dots * scale - 1 - pixel : pixel) + 1;
    uint texel;
    if (dots < texels) {
        texel = at * texels / (2 * scale * dots);
    } else {
        const uint from_first = max(at, scale) - scale, span = scale * (dots - 1);
        texel = min((from_first * (texels - 1) + span - 1) / (2 * span), texels - 1);
    }
    if (half_size)
        texel = texel * 2 + ((cmd.flags & SATURN_VDP1_GPU_ODD_TEXELS) ? 1 : 0);
    return cmd.flags & SATURN_VDP1_GPU_FLIP_X ? size - 1 - texel : texel;
}

/* "from_start" counts texels from the start of the line, and "v" goes down the character from 0 to 1. "dots" is
   the length of the line. Under high speed shrink end codes stay transparent without ending it; see
   ends_lines in engine/vdp1.c. */
bool sample_color(SaturnVdp1GpuCommand cmd, uint from_start, float v, uint dots, out uint color)
{
    const uint2 size = uint2(cmd.texture_width, cmd.texture_height);
    uint2 texel = uint2(from_start, min((uint)(saturate(v) * size.y), size.y - 1));
    if (cmd.flags & SATURN_VDP1_GPU_FLIP_X)
        texel.x = size.x - 1 - texel.x;
    if (cmd.flags & SATURN_VDP1_GPU_FLIP_Y)
        texel.y = size.y - 1 - texel.y;
    uint pixel = read_texel(cmd, texel.x, texel.y);
    color = 0;
    if (cmd.flags & SATURN_VDP1_GPU_END_CODES) {
        const uint end_code = cmd.texture_format < 2 ? 15 : cmd.texture_format < 5 ? 255 : 0x7fff;
        if (pixel == end_code)
            return false;
        const bool backwards = (cmd.flags & SATURN_VDP1_GPU_FLIP_X) != 0;
        const bool shrunk = (cmd.flags & SATURN_VDP1_GPU_HIGH_SPEED_SHRINK) && dots < size.x;
        const uint before = shrunk ? 0 : backwards ? size.x - 1 - texel.x : texel.x;
        uint found = 0;
        for (uint i = 0; i < before && found < 2; ++i)
            found += read_texel(cmd, backwards ? size.x - 1 - i : i, texel.y) == end_code;
        if (found == 2)
            return false;
    }
    static const uint mask[6] = {15, 15, 63, 127, 255, 65535};
    pixel &= mask[cmd.texture_format];
    if (!pixel && (cmd.flags & SATURN_VDP1_GPU_TRANSPARENT))
        return false;
    color = cmd.texture_format == 1 ? word_at(cmd.color * 8 + pixel * 2) :
            cmd.texture_format == 5 ? pixel : cmd.color | pixel;
    return true;
}

bool rasterize(SaturnVdp1GpuCommand cmd, float2 position, int2 dot_xy, out uint color)
{
    color = cmd.color;
    if (dot_xy.y < 0 || dot_xy.y > cmd.system_bottom)
        return false;
    /* As in the software renderer's plot: beside the picture, clip rectangles as wide as the picture have no sides. */
    const bool beside = wide_screen && (dot_xy.x < 0 || dot_xy.x >= (int)active_width);
    if (beside && (cmd.flags & SATURN_VDP1_GPU_NO_MARGIN))
        return false;
    if (beside ? cmd.system_right < (int)active_width - 1 : dot_xy.x < 0 || dot_xy.x > cmd.system_right)
        return false;
    if ((cmd.mode & 0x100) && ((dot_xy.x ^ dot_xy.y) & 1))
        return false;
    if (cmd.mode & 0x400) {
        const bool full_width = cmd.user_left <= 0 && cmd.user_right >= (int)active_width - 1;
        const bool inside_x = (beside && full_width) || (dot_xy.x >= cmd.user_left && dot_xy.x <= cmd.user_right);
        const bool inside = inside_x && dot_xy.y >= cmd.user_top && dot_xy.y <= cmd.user_bottom;
        if (inside == ((cmd.mode & 0x200) != 0))
            return false;
    }

    float2 uv;
    if (cmd.type < 2) {
        /* A scaled sprite's second corner can lie left of or above the first, where the character starts. */
        const float2 span = corner(cmd, 2) - corner(cmd, 0);
        float2 at = position;
        if (cmd.flags & SATURN_VDP1_GPU_EDGE_LEFT)
            at.x = max(at.x, cmd.x[0]);
        if (cmd.flags & SATURN_VDP1_GPU_EDGE_RIGHT)
            at.x = min(at.x, cmd.x[2]);
        const float2 offset = (at - corner(cmd, 0)) * float2(span.x < 0 ? -1 : 1, span.y < 0 ? -1 : 1);
        const float2 extent = abs(span) + 1;
        if (any(offset < -0.5) || any(offset >= extent - 0.5))
            return false;
        const uint dots = (uint)extent.x;
        if (!sample_color(cmd, line_texel(cmd, offset.x, dots), offset.y / extent.y, dots, color))
            return false;
        uv = saturate(offset / max(extent - 1, 1));
    } else if (cmd.type < 5) {
        if (!quad(cmd, position, uv))
            return false;
        if (cmd.type == 2) {
            /* The same line, between the same whole dots, as draw_textured_quad steps to. */
            const int2 a = int2(cmd.x[0], cmd.y[0]), b = int2(cmd.x[1], cmd.y[1]);
            const int2 c = int2(cmd.x[2], cmd.y[2]), d = int2(cmd.x[3], cmd.y[3]);
            const uint2 left = abs(d - a), right = abs(c - b);
            const uint lines = max(max(left.x, left.y), max(right.x, right.y));
            const uint step = (uint)round(uv.y * lines);
            const int2 row = abs(b + sign(c - b) * (int2)(right * step / max(lines, 1)) -
                                 a - sign(d - a) * (int2)(left * step / max(lines, 1)));
            const uint dots = max(row.x, row.y) + 1;
            if (!sample_color(cmd, line_texel(cmd, uv.x * (dots - 1), dots), uv.y * lines / (lines + 1), dots, color))
                return false;
        }
    } else {
        static const float2 at[4] = {float2(0, 0), float2(1, 0), float2(1, 1), float2(0, 1)};
        bool hit = false;
        uv = 0;
        for (uint i = 0; i < (cmd.type == 5 ? 4 : 1); ++i) {
            const uint next = (i + 1) & 3;
            float t;
            if (segment(position, corner(cmd, i), corner(cmd, next), t)) {
                uv = lerp(at[i], at[next], t);
                hit = true;
            }
        }
        if (!hit)
            return false;
    }
    color = gouraud_color(cmd, color, uv);
    return true;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    const float2 position = (float2(id.xy) + 0.5) / scale - float2(0.5 + origin, 0.5);
    const int2 dot_xy = int2(id.xy / scale) - int2(origin, 0);
    const uint tile_index = (id.y / 16) * tiles_wide + id.x / 16;
    const uint2 span = tiles.Load2(tile_index * 8);
    const bool erase_pixel = erase_enabled && all(dot_xy >= erase_rect.xy) && all(dot_xy <= erase_rect.zw);
    const bool clear_margin = erase_enabled && wide_screen && (dot_xy.x < 0 || dot_xy.x >= (int)active_width);
    bool dirty = clear_surface || erase_pixel || clear_margin;
    uint current = erase_pixel && !clear_margin ? erase_color : 0;
    for (uint i = 0; i < span.y; ++i) {
        const uint index = tiles.Load(references_offset + (span.x + i) * 4);
        const SaturnVdp1GpuCommand cmd = commands.Load<SaturnVdp1GpuCommand>(index * SATURN_VDP1_GPU_COMMAND_SIZE);
        uint color;
        if (!rasterize(cmd, position, dot_xy, color))
            continue;
        if ((cmd.mode & 3) == 1 || (cmd.mode & 3) == 3) {
            const uint previous = dirty ? current : framebuffer[id.xy];
            if ((cmd.mode & 3) == 1) {
                if (!(previous & 0x8000u))
                    continue;
                color = half_luminance(previous);
            } else if (previous & 0x8000u) {
                color = half_luminance(color) + (half_luminance(previous) & 0x7fffu);
            }
        } else if ((cmd.mode & 3) == 2) {
            color = half_luminance(color);
        }
        current = color | (cmd.mode & 0x8000u);
        dirty = true;
    }
    if (dirty)
        framebuffer[id.xy] = current;
}
