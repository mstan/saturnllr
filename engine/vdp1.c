#include "vdp1.h"
#include "memory.h"
#include "perf.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "vdp1_gpu_frame.h"
#include "video_gpu.h"
#endif

#include <stdlib.h>
#include <string.h>

enum {
    VDP1_VRAM = 0x05c00000, VDP1_FRAME = 0x05c80000, VDP1_REGISTERS = 0x05d00000,
    FRAME_WIDTH = 512, FRAME_HEIGHT = 256,
    ERASE_IN_VBLANK = 8, MANUAL_CHANGE = 2, REQUEST_CHANGE = 1, ODD_TEXELS = 0x10,
    DRAW_ON_WRITE = 1, DRAW_ON_CHANGE = 2,
    DRAW_END = 0x8000, DRAW_DONE = 2, COMMAND_BYTES = 32, COMMAND_FETCH_CLOCKS = 16,
    COMMAND_ADDRESS_MASK = SATURN_VDP1_VRAM_SIZE - COMMAND_BYTES,
    RGB_PIXEL = 0x8000, USER_CLIP = 0x0400, CLIP_OUTSIDE = 0x0200, MESH = 0x0100,
    HIGH_SPEED_SHRINK = 0x1000, END_CODE_DISABLE = 0x0080, TRANSPARENT_DISABLE = 0x0040,
    FLIP_X = 0x0010, FLIP_Y = 0x0020
};

typedef struct { int x, y; } Vdp1Point;
typedef struct { int rgb[3]; } Vdp1Shade;
typedef struct {
    unsigned width, height, format, bank, base, end_code;
    uint16_t mode;
    bool flip_x, flip_y, transparent, end_codes, high_speed_shrink, odd_texels;
} Vdp1Texture;

typedef struct {
    Vdp1Point points[4];
    Vdp1Shade shades[4];
    Vdp1Texture texture;
    unsigned width, height, type;
    uint16_t color, mode;
    bool gouraud, empty, edge_left, edge_right, no_margin;
} Vdp1Primitive;

void saturn_vdp1_power_on(SaturnVdp1 *video)
{
    memset(video, 0, sizeof(*video));
    video->system_right = video->user_right = FRAME_WIDTH - 1;
    video->system_bottom = video->user_bottom = FRAME_HEIGHT - 1;
    video->wide_native_width = 320;
#ifdef SATURNLLR_GPU_VIDEO
    saturn_vdp1_mark_vram(video, 0, sizeof(video->vram));
#endif
}

#ifdef SATURNLLR_GPU_VIDEO
void saturn_vdp1_mark_vram(SaturnVdp1 *video, unsigned offset, unsigned bytes)
{
    const unsigned end = (offset + bytes + SATURN_VDP1_UPLOAD_PAGE - 1) / SATURN_VDP1_UPLOAD_PAGE;
    for (unsigned page = offset / SATURN_VDP1_UPLOAD_PAGE; page < end; ++page) {
        const uint64_t bit = UINT64_C(1) << (page % 64);
        video->vram_upload_pages[page / 64] |= bit;
        if (video->drawing && video->draw_waiting_for_vram && (video->draw_retry_pages[page / 64] & bit)) {
            video->draw_clock = 1;
            video->draw_waiting_for_vram = false;
        }
    }
}
#endif

static uint16_t mode_status(const SaturnVdp1 *video)
{
    return (uint16_t)(0x1000 | ((video->plot_trigger & 2) << 7) |
                      ((video->frame_control & 0x1e) << 3) | video->display_mode);
}

static bool read_status(const SaturnVdp1 *video, uint32_t address, uint32_t *value)
{
    switch (address - VDP1_REGISTERS) {
    case 0x10: *value = video->end_status; return true;
    case 0x12: *value = video->last_command; return true;
    case 0x14: *value = video->current_command; return true;
    case 0x16: *value = mode_status(video); return true;
    default: return false;
    }
}

bool saturn_vdp1_read(const SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t *value)
{
    if ((size != 1 && size != 2 && size != 4) || (address & (size - 1)))
        return false;
    if (address - VDP1_VRAM < SATURN_VDP1_VRAM_SIZE) {
        *value = saturn_read_be(video->vram + (address - VDP1_VRAM), size);
        return true;
    }
    if (address >= VDP1_FRAME && address < VDP1_REGISTERS) {
        const unsigned offset = (address - VDP1_FRAME) & (SATURN_VDP1_FRAME_SIZE - 1);
#ifdef SATURNLLR_GPU_VIDEO
        return video->gpu && video->gpu->read(video->gpu_user, video->draw_buffer, offset, size, value);
#else
        *value = saturn_read_be(video->framebuffer[video->draw_buffer] +
                                offset, size);
        return true;
#endif
    }
    if (size < 2 || !read_status(video, address, value))
        return false;
    if (size == 4) {
        uint32_t low;
        if (!read_status(video, address + 2, &low))
            return false;
        *value = (*value << 16) | low;
    }
    return true;
}

static void start_draw(SaturnVdp1 *video, uint64_t clocks)
{
    video->current_command = 0;
    video->end_status &= (uint16_t)~DRAW_DONE;
    video->in_call = false;
    video->drawing = true;
    video->draw_clock = clocks + COMMAND_FETCH_CLOCKS;
#ifdef SATURNLLR_GPU_VIDEO
    video->draw_waiting_for_vram = false;
#endif
}

static bool write_register(SaturnVdp1 *video, uint32_t address, uint16_t value, uint64_t clocks)
{
    switch (address - VDP1_REGISTERS) {
    case 0x00:
        if (value & 7)
            return false; /* Other frame buffer formats need their own pixel path. */
        video->display_mode = value & 15;
        return true;
    case 0x02:
        if (value & 0x0c)
            return false; /* Double interlace is outside the current raster modes. */
        video->frame_control = value & 0x1f;
        video->manual_request = (value & MANUAL_CHANGE) != 0;
        return true;
    case 0x04:
        if ((value & 3) == 3)
            return false;
        if ((value & 3) == DRAW_ON_WRITE)
            start_draw(video, clocks);
        else
            video->plot_trigger = value & 3;
        return true;
    case 0x06: video->erase_data = value; return true;
    case 0x08: video->erase_upper_left = (uint16_t)(value & 0x7fff); return true;
    case 0x0a: video->erase_lower_right = value; return true;
    case 0x0c: video->drawing = false; return true; /* Force termination without fetching END. */
    case 0x0e: return true;
    default: return false;
    }
}

bool saturn_vdp1_write(SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t value,
                       uint64_t clocks)
{
    if ((size != 1 && size != 2 && size != 4) || (address & (size - 1)))
        return false;
    if (address - VDP1_VRAM < SATURN_VDP1_VRAM_SIZE) {
        const unsigned offset = address - VDP1_VRAM;
        saturn_write_be(video->vram + offset, size, value);
#ifdef SATURNLLR_GPU_VIDEO
        saturn_vdp1_mark_vram(video, offset, size);
#endif
        return true;
    }
    if (address >= VDP1_FRAME && address < VDP1_REGISTERS) {
        const unsigned offset = (address - VDP1_FRAME) & (SATURN_VDP1_FRAME_SIZE - 1);
#ifdef SATURNLLR_GPU_VIDEO
        return video->gpu && video->gpu->write(video->gpu_user, video->draw_buffer, offset, size, value);
#else
        saturn_write_be(video->framebuffer[video->draw_buffer] + offset, size, value);
        return true;
#endif
    }
    if (size == 4)
        return write_register(video, address, (uint16_t)(value >> 16), clocks) &&
               write_register(video, address + 2, (uint16_t)value, clocks);
    return size == 2 && write_register(video, address, (uint16_t)value, clocks);
}

static bool erase(SaturnVdp1 *video, unsigned buffer)
{
    unsigned x0 = (video->erase_upper_left >> 9) * 8;
    unsigned x1 = (video->erase_lower_right >> 9) * 8;
    unsigned y0 = video->erase_upper_left & 0x1ff;
    unsigned y1 = video->erase_lower_right & 0x1ff;
    if (x1 <= x0 || y1 < y0) {
        x1 = x0 + 1;
        y1 = y0;
    }
    if (x1 > FRAME_WIDTH)
        x1 = FRAME_WIDTH;
    if (y1 >= FRAME_HEIGHT)
        y1 = FRAME_HEIGHT - 1;
#ifdef SATURNLLR_GPU_VIDEO
    const SaturnVdp1Erase area = {x0, y0, x1 - 1, y1, video->erase_data};
    return video->gpu && video->gpu->erase(video->gpu_user, video, buffer, &area);
#else
    for (unsigned y = y0; y <= y1; ++y) {
        uint8_t *row = video->framebuffer[buffer] + y * FRAME_WIDTH * 2;
        for (unsigned x = x0; x < x1; ++x)
            saturn_write_be(row + 2 * x, 2, video->erase_data);
    }
    if (video->wide_frames)
        memset(video->wide_frames + buffer * SATURN_VDP1_WIDE_FRAME_SIZE, 0, SATURN_VDP1_WIDE_FRAME_SIZE);
    return true;
#endif
}

static bool change_field(SaturnVdp1 *video, uint64_t clocks)
{
    const bool manual = (video->frame_control & MANUAL_CHANGE) != 0;
    const bool change = !manual || (video->manual_request && (video->frame_control & REQUEST_CHANGE));
    /* A manual erase clears the displayed buffer as that field is scanned out: the field still shows the
     * picture, and the buffer is clear from the next field on (a 30-frame game shows each frame twice). */
    if (video->erase_after_field && !erase(video, video->draw_buffer ^ 1))
        return false;
    video->erase_after_field = manual && video->manual_request && !change &&
                               !(video->display_mode & ERASE_IN_VBLANK);
    const bool clear = !manual || (video->display_mode & ERASE_IN_VBLANK);
    /* The buffer being displayed becomes the next drawing buffer on a change. */
    if (clear && !erase(video, video->draw_buffer ^ 1))
        return false;
    if (change) {
        if (video->profile)
            ++video->profile->live.vdp1_changes;
        video->draw_buffer ^= 1;
        video->last_command = video->current_command;
        video->end_status = (uint16_t)(video->end_status >> 1);
        video->drawing = false;
        if (video->plot_trigger == DRAW_ON_CHANGE)
            start_draw(video, clocks);
    }
    video->manual_request = false;
    return true;
}

/* A vertex or display width is a 13-bit signed word. The VDP1 manual (ST-013-R3, pages 21 and 105) guarantees
   -1024 to 1023 only, but titles draw beyond that: Virtua Fighter 2 and NiGHTS need the real position. */
enum { VERTEX_MIN = -0x1000, VERTEX_MAX = 0xfff };

static int coordinate_word(unsigned word)
{
    return (int)((word & 0x1fffu) ^ 0x1000u) - 0x1000;
}

static int coordinate(const uint8_t *command, unsigned offset)
{
    return coordinate_word(saturn_read_be(command + offset, 2));
}

/* Local coordinates keep the documented 11 bits: accounts of what a larger one does disagree. */
static int local_coordinate(const uint8_t *command, unsigned offset)
{
    return (int)((saturn_read_be(command + offset, 2) & 0x7ffu) ^ 0x400u) - 0x400;
}

/* Clip corners have no sign (page 158). */
static int clip_coordinate(const uint8_t *command, unsigned offset)
{
    return (int)(saturn_read_be(command + offset, 2) & 0x1fffu);
}

#ifndef SATURNLLR_GPU_VIDEO
typedef struct { unsigned dots, read, end_codes; } Vdp1TexelRun;
typedef enum { VDP1_TEXEL_OK, VDP1_TEXEL_END } Vdp1TexelResult;

static uint16_t half_luminance(uint16_t color)
{
    return (uint16_t)((color & RGB_PIXEL) | ((color & 0x7bde) >> 1));
}

static void write_dot(uint8_t *pixel, uint16_t mode, uint16_t color)
{
    switch (mode & 7) {
    case 1: {
        const uint16_t previous = (uint16_t)saturn_read_be(pixel, 2);
        if (!(previous & RGB_PIXEL))
            return;
        color = half_luminance(previous);
        break;
    }
    case 2: color = half_luminance(color); break;
    case 3: {
        const uint16_t previous = (uint16_t)saturn_read_be(pixel, 2);
        if (previous & RGB_PIXEL)
            color = (uint16_t)(half_luminance(color) + (half_luminance(previous) & 0x7fff));
        break;
    }
    default: break;
    }
    saturn_write_be(pixel, 2, color | (mode & RGB_PIXEL));
}

/* No dot of a line between these points can reach plot's frame or margins. */
static bool offscreen(const SaturnVdp1 *video, Vdp1Point a, Vdp1Point b)
{
    const int left = video->wide_frames ? -SATURN_WIDE_MAX_MARGIN : 0;
    const int right = video->wide_frames ? SATURN_VDP1_WIDE_RIGHT : FRAME_WIDTH;
    return (a.y < 0 && b.y < 0) || (a.y >= FRAME_HEIGHT && b.y >= FRAME_HEIGHT) ||
           (a.x < left && b.x < left) || (a.x >= right && b.x >= right);
}

/* Whether the user clip lets a dot through. Beside the picture a rectangle as wide as the picture has no sides,
 * whatever its sense: the lower split-screen view can draw outside the upper rectangle. */
static bool user_clip_passes(const SaturnVdp1 *video, Vdp1Point point, uint16_t mode, bool beside)
{
    if (!(mode & USER_CLIP))
        return true;
    const bool full_width = video->user_left <= 0 && video->user_right >= video->wide_native_width - 1;
    const bool inside_x = beside && full_width ? true : point.x >= video->user_left && point.x <= video->user_right;
    const bool inside = inside_x && point.y >= video->user_top && point.y <= video->user_bottom;
    return inside != ((mode & CLIP_OUTSIDE) != 0);
}

/* A dot can reach the frame the hardware has, the margins beside the picture, or both: the frame is wider than the
 * picture. The shader's rasterize follows the same rules. */
static void plot(SaturnVdp1 *video, Vdp1Point point, uint16_t mode, uint16_t color)
{
    if ((unsigned)point.y >= FRAME_HEIGHT || point.y > video->system_bottom)
        return;
    if ((mode & MESH) && ((point.x ^ point.y) & 1))
        return;

    if ((unsigned)point.x < FRAME_WIDTH && point.x <= video->system_right && user_clip_passes(video, point, mode, false))
        write_dot(video->framebuffer[video->draw_buffer] + (point.y * FRAME_WIDTH + point.x) * 2, mode, color);

    if (video->wide_frames && !video->margins_hidden && (point.x < 0 || point.x >= video->wide_native_width) &&
        point.x >= -SATURN_WIDE_MAX_MARGIN && point.x < SATURN_VDP1_WIDE_RIGHT &&
        video->system_right >= video->wide_native_width - 1 && user_clip_passes(video, point, mode, true))
        write_dot(video->wide_frames + video->draw_buffer * SATURN_VDP1_WIDE_FRAME_SIZE +
                  (point.y * SATURN_VDP1_WIDE_WIDTH + point.x + SATURN_WIDE_MAX_MARGIN) * 2, mode, color);
}

static int line_length(Vdp1Point a, Vdp1Point b)
{
    const int dx = abs(b.x - a.x);
    const int dy = abs(b.y - a.y);
    return dx > dy ? dx : dy;
}

static Vdp1Shade shade_at(Vdp1Shade a, Vdp1Shade b, int point, int distance)
{
    if (distance) {
        for (unsigned i = 0; i < 3; ++i)
            a.rgb[i] += (b.rgb[i] - a.rgb[i]) * point / distance;
    }
    return a;
}

static uint16_t shaded_color(uint16_t color, Vdp1Shade shade)
{
    /* A CLUT can supply either an RGB word or a color-bank word. The
       component arithmetic leaves the lookup word's format bit intact. */
    uint16_t result = color & RGB_PIXEL;
    for (unsigned i = 0; i < 3; ++i) {
        const int component = ((color >> (5 * i)) & 31) + shade.rgb[i] / 256 - 16;
        const unsigned clipped = component < 0 ? 0 : component > 31 ? 31 : (unsigned)component;
        result |= (uint16_t)(clipped << (5 * i));
    }
    return result;
}

static bool diagonal_corner(Vdp1Point previous, Vdp1Point point, Vdp1Point *corner)
{
    if (previous.x == point.x || previous.y == point.y)
        return false;
    const bool same_direction = (previous.x < point.x) == (previous.y < point.y);
    *corner = same_direction ? (Vdp1Point){point.x, previous.y} : (Vdp1Point){previous.x, point.y};
    return true;
}

/* The dots draw_line would count, including the corner beside each diagonal step. */
static unsigned line_dots(Vdp1Point a, Vdp1Point b, bool fill_corner)
{
    const int dx = abs(b.x - a.x), dy = abs(b.y - a.y);
    return (unsigned)((dx > dy ? dx : dy) + 1 + (!fill_corner ? 0 : dx < dy ? dx : dy));
}

static unsigned draw_line(SaturnVdp1 *video, Vdp1Point a, Vdp1Point b, uint16_t mode, uint16_t color,
                          const Vdp1Shade *first, const Vdp1Shade *last, bool fill_corner)
{
    if (offscreen(video, a, b))
        return line_dots(a, b, fill_corner);
    const int dx = abs(b.x - a.x);
    const int dy = abs(b.y - a.y);
    const int sx = a.x < b.x ? 1 : -1;
    const int sy = a.y < b.y ? 1 : -1;
    const int length = dx > dy ? dx : dy;
    int error = dx - dy;
    Vdp1Point previous = a;
    unsigned corners = 0;
    for (int i = 0;; ++i) {
        const uint16_t pixel = first ? shaded_color(color, shade_at(*first, *last, i, length)) : color;
        Vdp1Point corner;
        if (fill_corner && diagonal_corner(previous, a, &corner)) {
            plot(video, corner, mode, pixel);
            ++corners;
        }
        plot(video, a, mode, pixel);
        if (a.x == b.x && a.y == b.y)
            break;
        previous = a;
        const int twice = 2 * error;
        if (twice > -dy) {
            error -= dy;
            a.x += sx;
        }
        if (twice < dx) {
            error += dx;
            a.y += sy;
        }
    }
    return (unsigned)length + 1 + corners;
}

static Vdp1Point edge_point(Vdp1Point a, Vdp1Point b, int step, int length)
{
    if (!length)
        return a;
    return (Vdp1Point){a.x + (b.x - a.x) * step / length, a.y + (b.y - a.y) * step / length};
}

static unsigned draw_polygon(SaturnVdp1 *video, const Vdp1Point points[4],
                             uint16_t mode, uint16_t color, const Vdp1Shade *shades)
{
    const int left = line_length(points[0], points[3]);
    const int right = line_length(points[1], points[2]);
    const int length = left > right ? left : right;
    unsigned dots = 0;
    for (int step = 0; step <= length; ++step) {
        const Vdp1Point a = edge_point(points[0], points[3], step, length);
        const Vdp1Point b = edge_point(points[1], points[2], step, length);
        if (shades) {
            const Vdp1Shade left_shade = shade_at(shades[0], shades[3], step, length);
            const Vdp1Shade right_shade = shade_at(shades[1], shades[2], step, length);
            dots += draw_line(video, a, b, mode, color, &left_shade, &right_shade, true);
        } else {
            dots += draw_line(video, a, b, mode, color, NULL, NULL, true);
        }
    }
    return dots;
}
#endif

static uint16_t sprite_word(const SaturnVdp1 *video, unsigned address)
{
    return (uint16_t)saturn_read_be(video->vram + (address & (SATURN_VDP1_VRAM_SIZE - 1)), 2);
}

/* added: the colors of an added polygon, which has no table in VRAM. */
static void read_shades(const SaturnVdp1 *video, const uint8_t *command, const uint16_t *added, Vdp1Shade shades[4])
{
    const unsigned table = saturn_read_be(command + 0x1c, 2) * 8;
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned word = added && !table ? added[i] : sprite_word(video, table + i * 2);
        for (unsigned component = 0; component < 3; ++component)
            shades[i].rgb[component] = (int)((word >> (5 * component)) & 31) * 256;
    }
}

static uint16_t color_mode(uint16_t mode)
{
    /* Gouraud shading transforms the source before the two low bits select the framebuffer operation. */
    return (uint16_t)(mode & ~4u);
}

#ifndef SATURNLLR_GPU_VIDEO
static void draw_solid(SaturnVdp1 *video, const Vdp1Primitive *primitive, unsigned *dots)
{
    const unsigned type = primitive->type;
    const uint16_t color = primitive->color, mode = primitive->mode;
    const Vdp1Shade *shades = primitive->gouraud ? primitive->shades : NULL;
    const Vdp1Point *points = primitive->points;
    if (type == 4) {
        *dots = draw_polygon(video, points, mode, color, shades);
    } else if (type == 5) {
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned next = (i + 1) % 4;
            *dots += draw_line(video, points[i], points[next], mode, color,
                               shades ? &shades[i] : NULL, shades ? &shades[next] : NULL, false);
        }
    } else {
        *dots = draw_line(video, points[0], points[1], mode, color, shades, shades ? &shades[1] : NULL, false);
    }
}
#endif

/* Find the corner opposite points[0]. With two coordinates, the second can lie left of or above the first:
   the character then starts at the first one and is inverted (ST-013-R3, page 6). */
static bool scale_sprite(const uint8_t *command, unsigned control, Vdp1Point points[4])
{
    const unsigned zoom = (control >> 8) & 15;
    if (!zoom)
        return true;
    const unsigned anchor_x = zoom & 3, anchor_y = zoom >> 2;
    const int dx = coordinate(command, 0x10), dy = coordinate(command, 0x12);
    /* Page 74 does not define a negative display width. */
    if (!anchor_x || !anchor_y || dx < 0 || dy < 0)
        return false;
    points[0].x -= dx * (int)(anchor_x - 1) / 2;
    points[0].y -= dy * (int)(anchor_y - 1) / 2;
    points[2] = (Vdp1Point){points[0].x + dx, points[0].y + dy};
    return true;
}

#ifndef SATURNLLR_GPU_VIDEO
static unsigned read_texel(const SaturnVdp1 *video, const Vdp1Texture *texture, unsigned x, unsigned y)
{
    const unsigned texel = y * texture->width + x;
    if (texture->format == 5)
        return sprite_word(video, texture->base + texel * 2);
    const unsigned address = texture->base + (texture->format < 2 ? texel / 2 : texel);
    const unsigned pixel = video->vram[address & (SATURN_VDP1_VRAM_SIZE - 1)];
    return texture->format < 2 ? (pixel >> ((texel & 1) ? 0 : 4)) & 15 : pixel;
}

/* ST-013-R3, page 86: the second end code read ends the line. A line under high speed shrink is not ended
   (page 82). Its end codes stay transparent: page 86 gives them their color there, yet the characters NiGHTS
   draws this way have end codes around the picture that never show in published pictures of it. */
static bool ends_lines(const Vdp1Texture *texture, unsigned dots)
{
    return texture->end_codes && !(texture->high_speed_shrink && dots < texture->width);
}

/* The texel, from the start of the line, that each of its dots shows. This gives every row of figure 6.5 of
   ST-013-R3 (page 82). Under high speed shrink a line shows only the even or only the odd texels. A flipped
   character is the mirror image, which the manual leaves open for dots halfway between two texels. */
static unsigned line_texel(const Vdp1Texture *texture, unsigned dots, unsigned dot)
{
    const bool half = texture->high_speed_shrink && dots < texture->width;
    const unsigned texels = half ? texture->width / 2 : texture->width;
    if (texture->flip_x)
        dot = dots - 1 - dot;
    unsigned texel = dots < texels ? (2 * dot + 1) * texels / (2 * dots) :
                                     (2 * dot * (texels - 1) + dots - 2) / (2 * (dots - 1));
    if (half)
        texel = texel * 2 + texture->odd_texels;
    return texture->flip_x ? texture->width - 1 - texel : texel;
}

static Vdp1TexelResult draw_texel(SaturnVdp1 *video, const Vdp1Texture *texture, Vdp1TexelRun *run,
                                  Vdp1Point point, const Vdp1Point *corner, unsigned x, unsigned y,
                                  const Vdp1Shade *shade)
{
    const unsigned source_x = texture->flip_x ? texture->width - 1 - x : x;
    const unsigned source_y = texture->flip_y ? texture->height - 1 - y : y;
    if (ends_lines(texture, run->dots)) {
        /* The texels a smaller sprite leaves out are read as well. */
        for (; run->read <= x; ++run->read) {
            const unsigned column = texture->flip_x ? texture->width - 1 - run->read : run->read;
            if (read_texel(video, texture, column, source_y) == texture->end_code && ++run->end_codes == 2)
                return VDP1_TEXEL_END;
        }
    }
    const unsigned format = texture->format;
    const unsigned pixel = read_texel(video, texture, source_x, source_y);
    if (texture->end_codes && pixel == texture->end_code)
        return VDP1_TEXEL_OK;
    static const unsigned pen_mask[6] = {15, 15, 63, 127, 255, 65535};
    const unsigned pen = pixel & pen_mask[format];
    if (!pen && texture->transparent)
        return VDP1_TEXEL_OK;
    uint16_t color = format == 1 ? sprite_word(video, texture->bank * 8 + pen * 2) :
                     format == 5 ? (uint16_t)pen : (uint16_t)(texture->bank | pen);
    if (shade)
        color = shaded_color(color, *shade);
    if (corner)
        plot(video, *corner, texture->mode, color);
    plot(video, point, texture->mode, color);
    return VDP1_TEXEL_OK;
}

static void draw_textured_quad(SaturnVdp1 *video, const Vdp1Point points[4], const Vdp1Texture *texture,
                               const Vdp1Shade *shades, unsigned *dots)
{
    unsigned extension_dots = 0;
    if (video->wide_timing && video->wide_frames &&
        ((points[0].x < 0 && points[1].x < 0 && points[2].x < 0 && points[3].x < 0) ||
         (points[0].x > video->system_right && points[1].x > video->system_right &&
          points[2].x > video->system_right && points[3].x > video->system_right))) {
        /* Extra offscreen polygons rasterize into host margins. Their command
           still takes fetch time, while their pixels take no Saturn draw time. */
        dots = &extension_dots;
    }
    const int left = line_length(points[0], points[3]), right = line_length(points[1], points[2]);
    const int height = left > right ? left : right;
    for (int v = 0; v <= height; ++v) {
        const Vdp1Point a = edge_point(points[0], points[3], v, height);
        const Vdp1Point b = edge_point(points[1], points[2], v, height);
        const int dx = abs(b.x - a.x), dy = abs(b.y - a.y);
        const int sx = a.x < b.x ? 1 : -1, sy = a.y < b.y ? 1 : -1;
        const int width = dx > dy ? dx : dy;
        if (!ends_lines(texture, (unsigned)width + 1) && offscreen(video, a, b)) {
            *dots += line_dots(a, b, true);
            continue;
        }
        const unsigned sample_y = (unsigned)v * texture->height / (unsigned)(height + 1);
        const Vdp1Shade first = shades ? shade_at(shades[0], shades[3], v, height) : (Vdp1Shade){0};
        const Vdp1Shade last = shades ? shade_at(shades[1], shades[2], v, height) : (Vdp1Shade){0};
        Vdp1TexelRun run = {.dots = (unsigned)width + 1};
        Vdp1Point point = a;
        Vdp1Point previous = a;
        int error = dx - dy;
        for (int u = 0; u <= width; ++u) {
            const unsigned sample_x = line_texel(texture, run.dots, (unsigned)u);
            const Vdp1Shade shade = shade_at(first, last, u, width);
            Vdp1Point corner;
            const bool fill_corner = diagonal_corner(previous, point, &corner);
            *dots += fill_corner ? 2 : 1;
            const Vdp1TexelResult result = draw_texel(video, texture, &run, point, fill_corner ? &corner : NULL,
                                                      sample_x, sample_y,
                                                      shades ? &shade : NULL);
            if (result == VDP1_TEXEL_END)
                break;
            previous = point;
            const int twice = 2 * error;
            if (twice > -dy) {
                error -= dy;
                point.x += sx;
            }
            if (twice < dx) {
                error += dx;
                point.y += sy;
            }
        }
    }
    if (video->profile)
        video->profile->live.vdp1_dots += extension_dots;
}
#endif

static bool preserve_projected_side_quad(const SaturnVdp1 *video, const unsigned words[4],
                                         Vdp1Primitive *primitive)
{
    int x[4], min_x = 0, max_x = 0;
    for (unsigned i = 0; i < 4; ++i) {
        x[i] = (int)(words[i] ^ 0x8000u) - 0x8000 + video->local_x;
        if (!i || x[i] < min_x)
            min_x = x[i];
        if (!i || x[i] > max_x)
            max_x = x[i];
    }
    if (min_x < video->wide_native_width && max_x >= 0)
        return false;

    /* Widened culling can submit a quad entirely to one side of the original
       viewport. Feed its real edges to the clipper before an X wraps to the
       opposite side. The original edges also preserve texture interpolation. */
    if (min_x >= video->wide_native_width + SATURN_WIDE_MAX_MARGIN || max_x < -SATURN_WIDE_MAX_MARGIN) {
        primitive->empty = true;
        return true;
    }
#ifndef SATURNLLR_GPU_VIDEO
    /* The software interpolator walks offscreen dots too. Keep its walk within the VDP1 span. */
    if (max_x - min_x > VERTEX_MAX - VERTEX_MIN) {
        primitive->empty = true;
        return true;
    }
#endif
    for (unsigned i = 0; i < 4; ++i)
        primitive->points[i].x = x[i];
    return true;
}

/* What a sum of a vertex, local coordinates and display width beyond 13 bits draws is not established. */
static bool in_vertex_range(const Vdp1Primitive *primitive, bool check_x)
{
    const unsigned count = primitive->type == 6 ? 2 : 4;
    for (unsigned i = 0; i < count; ++i) {
        const Vdp1Point point = primitive->points[i];
        if (point.y < VERTEX_MIN || point.y > VERTEX_MAX || (check_x && (point.x < VERTEX_MIN || point.x > VERTEX_MAX)))
            return false;
    }
    return true;
}

static bool decode_primitive(const SaturnVdp1 *video, const uint8_t *command, const uint16_t *added, unsigned control,
                             Vdp1Primitive *primitive)
{
    const uint16_t mode = (uint16_t)saturn_read_be(command + 4, 2);
    const unsigned format = (mode >> 3) & 7;
    const unsigned calculation = mode & 7;
    const unsigned type = control & 15;
    const bool textured = type < 3;
    if (calculation == 5 || (textured && format > 5))
        return false;
    *primitive = (Vdp1Primitive){.type = type, .color = (uint16_t)saturn_read_be(command + 6, 2),
                                .mode = color_mode(mode), .gouraud = calculation >= 4,
                                .no_margin = video->wide_sprite_edges};
    unsigned x_words[4], extended_x = 0;
    for (unsigned i = 0; i < 4; ++i) {
        x_words[i] = saturn_read_be(command + 0x0c + 4 * i, 2);
        extended_x |= (x_words[i] + 0x1000) & 0xe000;
        primitive->points[i] = (Vdp1Point){coordinate_word(x_words[i]) + video->local_x,
                                           coordinate(command, 0x0e + 4 * i) + video->local_y};
    }
    if (primitive->gouraud)
        read_shades(video, command, added, primitive->shades);
    if (!textured)
        return in_vertex_range(primitive, true);

    const unsigned size = saturn_read_be(command + 0x0a, 2);
    const unsigned source_width = ((size >> 8) & 63) * 8;
    const unsigned source_height = size & 255;
    if (!source_width || !source_height) {
        primitive->empty = true;
        return true;
    }
    primitive->texture = (Vdp1Texture){
        .width = source_width, .height = source_height, .format = format,
        .bank = primitive->color, .base = saturn_read_be(command + 8, 2) * 8,
        .end_code = format < 2 ? 15 : format < 5 ? 255 : 0x7fff,
        .mode = primitive->mode, .flip_x = (control & FLIP_X) != 0, .flip_y = (control & FLIP_Y) != 0,
        .transparent = (mode & TRANSPARENT_DISABLE) == 0, .end_codes = (mode & END_CODE_DISABLE) == 0,
        .high_speed_shrink = (mode & HIGH_SPEED_SHRINK) != 0, .odd_texels = (video->frame_control & ODD_TEXELS) != 0
    };
    if (type == 2) {
        const bool projected = video->wide_projected_x && (extended_x || !in_vertex_range(primitive, true)) &&
                               preserve_projected_side_quad(video, x_words, primitive);
        return primitive->empty || in_vertex_range(primitive, !projected);
    }

    Vdp1Point *points = primitive->points;
    if (!type)
        points[2] = (Vdp1Point){points[0].x + (int)source_width - 1, points[0].y + (int)source_height - 1};
    else if (!scale_sprite(command, control, points))
        return false;
    points[1] = (Vdp1Point){points[2].x, points[0].y};
    points[3] = (Vdp1Point){points[0].x, points[2].y};
    primitive->width = (unsigned)abs(points[2].x - points[0].x) + 1;
    primitive->height = (unsigned)abs(points[2].y - points[0].y) + 1;
    /* A band or rule across the picture can be one sprite or two halves. Smaller ones only happen to touch the side. */
    if (video->wide_sprite_edges && points[2].x > points[0].x && 2 * (int)primitive->width >= video->wide_native_width) {
        primitive->edge_left = points[0].x <= 0 && points[2].x >= 0;
        primitive->edge_right = points[2].x >= video->wide_native_width - 1 && points[0].x < video->wide_native_width;
        primitive->no_margin = !primitive->edge_left && !primitive->edge_right;
    }
    return in_vertex_range(primitive, true);
}

#ifndef SATURNLLR_GPU_VIDEO
static void draw_sprite(SaturnVdp1 *video, const Vdp1Primitive *primitive, unsigned *dots)
{
    const Vdp1Texture *texture = &primitive->texture;
    const bool gouraud = primitive->gouraud;
    const Vdp1Shade *corners = primitive->shades;
    if (primitive->type == 2) {
        draw_textured_quad(video, primitive->points, texture, gouraud ? corners : NULL, dots);
        return;
    }
    const unsigned width = primitive->width, height = primitive->height;
    const Vdp1Point *points = primitive->points;
    const int step_x = points[2].x < points[0].x ? -1 : 1, step_y = points[2].y < points[0].y ? -1 : 1;
    for (unsigned y = 0; y < height; ++y) {
        const int row = points[0].y + (int)y * step_y;
        if (!ends_lines(texture, width) &&
            offscreen(video, (Vdp1Point){points[0].x, row}, (Vdp1Point){points[2].x, row})) {
            *dots += width;
            continue;
        }
        const unsigned sample_y = y * texture->height / height;
        Vdp1TexelRun run = {.dots = width};
        const Vdp1Shade first = gouraud ? shade_at(corners[0], corners[3], (int)y, (int)height - 1) : (Vdp1Shade){0};
        const Vdp1Shade last = gouraud ? shade_at(corners[1], corners[2], (int)y, (int)height - 1) : (Vdp1Shade){0};
        const int before = primitive->edge_left ? points[0].x + SATURN_WIDE_MAX_MARGIN : 0;
        const int after = primitive->edge_right ? SATURN_VDP1_WIDE_RIGHT - 1 - points[2].x : 0;
        for (int column = -before; column < (int)width + after; ++column) {
            const bool drawn = column >= 0 && column < (int)width; /* The rest takes the Saturn no time. */
            const int x = drawn ? column : column < 0 ? 0 : (int)width - 1;
            const unsigned sample_x = line_texel(texture, width, (unsigned)x);
            const Vdp1Point point = {points[0].x + column * step_x, row};
            const Vdp1Shade shade = shade_at(first, last, x, (int)width - 1);
            *dots += drawn;
            const Vdp1TexelResult result = draw_texel(video, texture, &run, point, NULL, sample_x, sample_y,
                                                      gouraud ? &shade : NULL);
            if (result == VDP1_TEXEL_END)
                break;
        }
    }
}
#endif

static bool set_coordinates(SaturnVdp1 *video, const uint8_t *command, unsigned type)
{
    switch (type) {
    case 8:
        video->user_left = clip_coordinate(command, 0x0c);
        video->user_top = clip_coordinate(command, 0x0e);
        video->user_right = clip_coordinate(command, 0x14);
        video->user_bottom = clip_coordinate(command, 0x16);
        return true;
    case 9:
        video->system_right = clip_coordinate(command, 0x14);
        video->system_bottom = clip_coordinate(command, 0x16);
        return true;
    case 10:
        video->local_x = local_coordinate(command, 0x0c);
        video->local_y = local_coordinate(command, 0x0e);
        return true;
    default:
        return false;
    }
}

static bool advance_command(SaturnVdp1 *video, const uint8_t *command, unsigned address, unsigned jump)
{
    uint32_t next = (address + COMMAND_BYTES) & COMMAND_ADDRESS_MASK;
    switch (jump & 3) {
    case 0: break;
    case 2:
        if (video->in_call)
            return false;
        video->in_call = true;
        video->return_command = next;
        /* fall through to the target shared with assign */
    case 1: next = (saturn_read_be(command + 2, 2) * 8) & COMMAND_ADDRESS_MASK; break;
    case 3:
        if (video->in_call) {
            next = video->return_command;
            video->in_call = false;
        }
        break;
    }
    video->current_command = (uint16_t)(next / 8);
    return true;
}

static bool at_place(const SaturnVdp1 *video, const SaturnAddedPlace *place)
{
    return !memcmp(video->vram + place->address + place->from, place->bytes, place->size);
}

/* Finds the added list that goes with the commands about to be drawn: the newest that has all its places there, or else
 * the one that has the most. */
static void choose_added(SaturnVdp1 *video)
{
    SaturnAddedDrawing *added = video->added;
    if (!added)
        return;
    if (added->drawing) {
        const SaturnAddedList *old = &added->lists[added->drawing - 1];
        for (unsigned i = 0; i < old->place_count; ++i)
            added->place_at[old->places[i].address / COMMAND_BYTES] = 0;
    }
    added->drawing = 0;
    unsigned most = 0;
    bool whole = false;
    for (unsigned back = 0; back < SATURN_ADDED_PENDING && back < added->numbers && !whole; ++back)
        for (unsigned i = 0; i < SATURN_ADDED_LISTS; ++i) {
            const SaturnAddedList *list = &added->lists[i];
            if (list->number != added->numbers - back)
                continue;
            unsigned there = 0;
            for (unsigned k = 0; k < list->place_count; ++k)
                there += at_place(video, &list->places[k]);
            if (there > most) {
                most = there;
                added->drawing = i + 1;
                whole = there == list->place_count;
            }
        }
    if (!added->drawing)
        return;
    SaturnAddedList *list = &added->lists[added->drawing - 1];
    list->drawn = true;
    for (unsigned i = 0; i < list->place_count; ++i)
        added->place_at[list->places[i].address / COMMAND_BYTES] = (uint16_t)(i + 1);
}

/* The polygons a title added in front of this command. */
static const SaturnAddedPolygon *added_before(SaturnVdp1 *video, unsigned address, unsigned *count)
{
    SaturnAddedDrawing *added = video->added;
    const unsigned number = added && added->drawing ? added->place_at[address / COMMAND_BYTES] : 0;
    *count = 0;
    if (!number)
        return NULL;
    const SaturnAddedList *list = &added->lists[added->drawing - 1];
    const SaturnAddedPlace *place = &list->places[number - 1];
    if (!at_place(video, place)) {
        added->report.misplaced += place->count;
        return NULL;
    }
    *count = place->count;
    return list->polygons + place->first;
}

#ifndef SATURNLLR_GPU_VIDEO
static bool execute_command(SaturnVdp1 *video, const uint8_t *command, const uint16_t *added, unsigned control,
                            unsigned *dots)
{
    const unsigned type = control & 15;
    if (type >= 8)
        return set_coordinates(video, command, type);
    Vdp1Primitive primitive;
    if (type == 3 || type == 7 || !decode_primitive(video, command, added, control, &primitive))
        return false;
    if (primitive.empty)
        return true;
    video->margins_hidden = primitive.no_margin;
    if (type < 3)
        draw_sprite(video, &primitive, dots);
    else
        draw_solid(video, &primitive, dots);
    return true;
}
#endif

#ifdef SATURNLLR_GPU_VIDEO
static void pack_primitive(const SaturnVdp1 *video, const Vdp1Primitive *primitive, SaturnVdp1GpuCommand *out)
{
    const Vdp1Texture *texture = &primitive->texture;
    *out = (SaturnVdp1GpuCommand){
        .system_right = video->system_right, .system_bottom = video->system_bottom,
        .user_left = video->user_left, .user_top = video->user_top,
        .user_right = video->user_right, .user_bottom = video->user_bottom,
        .type = primitive->type, .mode = primitive->mode, .color = primitive->color,
        .texture_address = texture->base, .texture_width = texture->width,
        .texture_height = texture->height, .texture_format = texture->format,
        .flags = (texture->flip_x ? SATURN_VDP1_GPU_FLIP_X : 0) |
                 (texture->flip_y ? SATURN_VDP1_GPU_FLIP_Y : 0) |
                 (texture->transparent ? SATURN_VDP1_GPU_TRANSPARENT : 0) |
                 (texture->end_codes ? SATURN_VDP1_GPU_END_CODES : 0) |
                 (texture->high_speed_shrink ? SATURN_VDP1_GPU_HIGH_SPEED_SHRINK : 0) |
                 (texture->odd_texels ? SATURN_VDP1_GPU_ODD_TEXELS : 0) |
                 (primitive->gouraud ? SATURN_VDP1_GPU_GOURAUD : 0) |
                 (primitive->edge_left ? SATURN_VDP1_GPU_EDGE_LEFT : 0) |
                 (primitive->edge_right ? SATURN_VDP1_GPU_EDGE_RIGHT : 0) |
                 (primitive->no_margin ? SATURN_VDP1_GPU_NO_MARGIN : 0)
    };
    for (unsigned i = 0; i < 4; ++i) {
        out->x[i] = primitive->points[i].x;
        out->y[i] = primitive->points[i].y;
        const int *rgb = primitive->shades[i].rgb;
        out->shade[i] = (uint32_t)(rgb[0] / 256 | (rgb[1] / 256) << 5 | (rgb[2] / 256) << 10);
    }
}

SaturnVdp1Result saturn_vdp1_gpu_decode(SaturnVdp1 *video, SaturnVdp1GpuCommand *commands, unsigned capacity,
                                       unsigned *count)
{
    const uint16_t start = video->current_command;
    const uint32_t start_return = video->return_command;
    const bool start_in_call = video->in_call;
    const int local_x = video->local_x, local_y = video->local_y;
    const int system_right = video->system_right, system_bottom = video->system_bottom;
    const int user_left = video->user_left, user_top = video->user_top;
    const int user_right = video->user_right, user_bottom = video->user_bottom;
    uint64_t visited_main[SATURN_VDP1_VRAM_SIZE / COMMAND_BYTES / 64] = {0};
    uint64_t visited_call[SATURN_VDP1_VRAM_SIZE / COMMAND_BYTES / 64];
    uint32_t visited_return = UINT32_MAX;
    memset(video->draw_retry_pages, 0, sizeof(video->draw_retry_pages));
    *count = 0;
    choose_added(video);
    for (;;) {
        const unsigned address = (uint32_t)video->current_command * 8;
        const unsigned index = address / COMMAND_BYTES, page = address / SATURN_VDP1_UPLOAD_PAGE;
        const uint64_t bit = UINT64_C(1) << (index % 64);
        uint64_t *visited = visited_main;
        if (video->in_call) {
            if (video->return_command != visited_return) {
                memset(visited_call, 0, sizeof(visited_call));
                visited_return = video->return_command;
            }
            visited = visited_call;
        }
        if (visited[index / 64] & bit)
            break;
        visited[index / 64] |= bit;
        video->draw_retry_pages[page / 64] |= UINT64_C(1) << (page % 64);
        unsigned added_count;
        const SaturnAddedPolygon *added = added_before(video, address, &added_count);
        for (unsigned i = 0; i < added_count; ++i) {
            Vdp1Primitive primitive;
            if (*count == capacity ||
                !decode_primitive(video, added[i].command, added[i].shade, saturn_read_be(added[i].command, 2), &primitive))
                ++video->added->report.left_out;
            else if (!primitive.empty)
                pack_primitive(video, &primitive, &commands[(*count)++]);
        }
        const uint8_t *command = video->vram + address;
        const unsigned control = saturn_read_be(command, 2);
        if (video->profile)
            ++video->profile->live.vdp1_commands;
        if (control & DRAW_END)
            return SATURN_VDP1_DRAW_END;

        const unsigned jump = (control >> 12) & 7;
        if (!(jump & 4)) {
            const unsigned type = control & 15;
            if (type >= 8) {
                if (!set_coordinates(video, command, type))
                    return SATURN_VDP1_UNSUPPORTED;
            } else {
                Vdp1Primitive primitive;
                if (type == 3 || type == 7 || !decode_primitive(video, command, NULL, control, &primitive))
                    return SATURN_VDP1_UNSUPPORTED;
                if (!primitive.empty) {
                    if (*count == capacity)
                        return SATURN_VDP1_UNSUPPORTED;
                    pack_primitive(video, &primitive, &commands[(*count)++]);
                }
            }
        }
        if (!advance_command(video, command, address, jump))
            return SATURN_VDP1_UNSUPPORTED;
    }
    /* A live list can temporarily link back to its head while the SH-2
       updates it. Keep the prior framebuffer until the list can finish. */
    video->current_command = start;
    video->return_command = start_return;
    video->in_call = start_in_call;
    video->local_x = local_x;
    video->local_y = local_y;
    video->system_right = system_right;
    video->system_bottom = system_bottom;
    video->user_left = user_left;
    video->user_top = user_top;
    video->user_right = user_right;
    video->user_bottom = user_bottom;
    return SATURN_VDP1_IDLE;
}
#endif

static SaturnVdp1Result advance_draw(SaturnVdp1 *video, uint64_t clocks, bool new_field)
{
    if (new_field && !change_field(video, clocks))
        return SATURN_VDP1_UNSUPPORTED;
#ifdef SATURNLLR_GPU_VIDEO
    if (video->drawing && video->draw_clock <= clocks) {
        if (!video->gpu)
            return SATURN_VDP1_UNSUPPORTED;
        const SaturnVdp1Result result = video->gpu->plot(video->gpu_user, video);
        if (result == SATURN_VDP1_IDLE) {
            video->draw_waiting_for_vram = true;
            video->draw_clock = UINT64_MAX;
            return result;
        }
        if (result != SATURN_VDP1_DRAW_END)
            return result;
        video->end_status |= DRAW_DONE;
        video->drawing = false;
        return SATURN_VDP1_DRAW_END;
    }
#else
    while (video->drawing && video->draw_clock <= clocks) {
        const uint32_t address = (uint32_t)video->current_command * 8;
        if (!address && !video->in_call)
            choose_added(video);
        unsigned added_count, no_time = 0;
        const SaturnAddedPolygon *added = added_before(video, address, &added_count);
        for (unsigned i = 0; i < added_count; ++i)
            if (!execute_command(video, added[i].command, added[i].shade, saturn_read_be(added[i].command, 2), &no_time))
                ++video->added->report.left_out;
        const uint8_t *command = video->vram + address;
        const unsigned control = saturn_read_be(command, 2);
        if (video->profile)
            ++video->profile->live.vdp1_commands;
        if (control & DRAW_END) {
            video->end_status |= DRAW_DONE;
            video->drawing = false;
            return SATURN_VDP1_DRAW_END;
        }
        const unsigned jump = (control >> 12) & 7;
        unsigned dots = 0;
        if (!(jump & 4) && !execute_command(video, command, NULL, control, &dots))
            return SATURN_VDP1_UNSUPPORTED;
        if (video->profile)
            video->profile->live.vdp1_dots += dots;

        if (!advance_command(video, command, address, jump))
            return SATURN_VDP1_UNSUPPORTED;
        video->draw_clock += COMMAND_FETCH_CLOCKS + dots;
    }
#endif
    return SATURN_VDP1_IDLE;
}

SaturnVdp1Result saturn_vdp1_advance(SaturnVdp1 *video, uint64_t clocks, bool new_field)
{
    if (!new_field && (!video->drawing || video->draw_clock > clocks))
        return SATURN_VDP1_IDLE;
    const uint64_t start = saturn_profile_exact_begin(video->profile);
    const SaturnVdp1Result result = advance_draw(video, clocks, new_field);
    saturn_profile_exact_end(video->profile, SATURN_PERF_VDP1_DRAW, start);
    return result;
}
