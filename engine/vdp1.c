#include "vdp1.h"
#include "memory.h"

#include <stdlib.h>
#include <string.h>

enum {
    VDP1_VRAM = 0x05c00000, VDP1_FRAME = 0x05c80000, VDP1_REGISTERS = 0x05d00000,
    FRAME_WIDTH = 512, FRAME_HEIGHT = 256,
    ERASE_IN_VBLANK = 8, MANUAL_CHANGE = 2, REQUEST_CHANGE = 1,
    DRAW_ON_WRITE = 1, DRAW_ON_CHANGE = 2,
    DRAW_END = 0x8000, DRAW_DONE = 2, COMMAND_BYTES = 32, COMMAND_FETCH_CLOCKS = 16,
    COMMAND_ADDRESS_MASK = SATURN_VDP1_VRAM_SIZE - COMMAND_BYTES,
    RGB_PIXEL = 0x8000, USER_CLIP = 0x0400, CLIP_OUTSIDE = 0x0200, MESH = 0x0100,
    END_CODE_DISABLE = 0x0080, TRANSPARENT_DISABLE = 0x0040, RGB_END_CODE = 0x7fff,
    FLIP_X = 0x0010, FLIP_Y = 0x0020
};

typedef struct { int x, y; } Vdp1Point;

void saturn_vdp1_power_on(SaturnVdp1 *video)
{
    memset(video, 0, sizeof(*video));
    video->system_right = video->user_right = FRAME_WIDTH - 1;
    video->system_bottom = video->user_bottom = FRAME_HEIGHT - 1;
}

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
        *value = saturn_read_be(video->framebuffer[video->draw_buffer] +
                                ((address - VDP1_FRAME) & (SATURN_VDP1_FRAME_SIZE - 1)), size);
        return true;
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
        saturn_write_be(video->vram + (address - VDP1_VRAM), size, value);
        return true;
    }
    if (address >= VDP1_FRAME && address < VDP1_REGISTERS) {
        saturn_write_be(video->framebuffer[video->draw_buffer] +
                        ((address - VDP1_FRAME) & (SATURN_VDP1_FRAME_SIZE - 1)), size, value);
        return true;
    }
    if (size == 4)
        return write_register(video, address, (uint16_t)(value >> 16), clocks) &&
               write_register(video, address + 2, (uint16_t)value, clocks);
    return size == 2 && write_register(video, address, (uint16_t)value, clocks);
}

static void erase(SaturnVdp1 *video, unsigned buffer)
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
    for (unsigned y = y0; y <= y1; ++y) {
        uint8_t *row = video->framebuffer[buffer] + y * FRAME_WIDTH * 2;
        for (unsigned x = x0; x < x1; ++x)
            saturn_write_be(row + 2 * x, 2, video->erase_data);
    }
}

static void change_field(SaturnVdp1 *video, uint64_t clocks)
{
    const bool manual = (video->frame_control & MANUAL_CHANGE) != 0;
    const bool change = !manual || (video->manual_request && (video->frame_control & REQUEST_CHANGE));
    const bool clear = !manual || (video->display_mode & ERASE_IN_VBLANK) ||
                       (video->manual_request && !change);
    /* The buffer being displayed becomes the next drawing buffer on a change. */
    if (clear)
        erase(video, video->draw_buffer ^ 1);
    if (change) {
        video->draw_buffer ^= 1;
        video->last_command = video->current_command;
        video->end_status = (uint16_t)(video->end_status >> 1);
        video->drawing = false;
        if (video->plot_trigger == DRAW_ON_CHANGE)
            start_draw(video, clocks);
    }
    video->manual_request = false;
}

static int coordinate(const uint8_t *command, unsigned offset)
{
    const uint32_t word = saturn_read_be(command + offset, 2) & 0x7ff;
    return (int)(word ^ 0x400u) - 0x400;
}

static uint16_t half_luminance(uint16_t color)
{
    return (uint16_t)(RGB_PIXEL | ((color & 0x7bde) >> 1));
}

static void plot(SaturnVdp1 *video, Vdp1Point point, uint16_t mode, uint16_t color)
{
    if ((unsigned)point.x >= FRAME_WIDTH || (unsigned)point.y >= FRAME_HEIGHT ||
        point.x > video->system_right || point.y > video->system_bottom)
        return;
    if (mode & USER_CLIP) {
        const bool inside = point.x >= video->user_left && point.x <= video->user_right &&
                            point.y >= video->user_top && point.y <= video->user_bottom;
        if (inside == ((mode & CLIP_OUTSIDE) != 0))
            return;
    }
    if ((mode & MESH) && ((point.x ^ point.y) & 1))
        return;

    uint8_t *pixel = video->framebuffer[video->draw_buffer] + (point.y * FRAME_WIDTH + point.x) * 2;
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

static int line_length(Vdp1Point a, Vdp1Point b)
{
    const int dx = abs(b.x - a.x);
    const int dy = abs(b.y - a.y);
    return dx > dy ? dx : dy;
}

static unsigned draw_line(SaturnVdp1 *video, Vdp1Point a, Vdp1Point b, uint16_t mode, uint16_t color)
{
    const int dx = abs(b.x - a.x);
    const int dy = abs(b.y - a.y);
    const int sx = a.x < b.x ? 1 : -1;
    const int sy = a.y < b.y ? 1 : -1;
    int error = dx - dy;
    for (;;) {
        plot(video, a, mode, color);
        if (a.x == b.x && a.y == b.y)
            break;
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
    return (unsigned)(dx > dy ? dx + 1 : dy + 1);
}

static Vdp1Point edge_point(Vdp1Point a, Vdp1Point b, int step, int length)
{
    if (!length)
        return a;
    return (Vdp1Point){a.x + (b.x - a.x) * step / length, a.y + (b.y - a.y) * step / length};
}

static unsigned draw_polygon(SaturnVdp1 *video, const Vdp1Point points[4],
                             uint16_t mode, uint16_t color)
{
    const int left = line_length(points[0], points[3]);
    const int right = line_length(points[1], points[2]);
    const int length = left > right ? left : right;
    unsigned dots = 0;
    for (int step = 0; step <= length; ++step) {
        const Vdp1Point a = edge_point(points[0], points[3], step, length);
        const Vdp1Point b = edge_point(points[1], points[2], step, length);
        dots += draw_line(video, a, b, mode, color);
    }
    return dots;
}

static bool draw_solid(SaturnVdp1 *video, const uint8_t *command, unsigned type, unsigned *dots)
{
    const uint16_t mode = (uint16_t)saturn_read_be(command + 4, 2);
    const uint16_t color = (uint16_t)saturn_read_be(command + 6, 2);
    const unsigned calculation = mode & 7;
    if (calculation > 3 || (calculation >= 2 && !(color & RGB_PIXEL)))
        return false;

    Vdp1Point points[4];
    for (unsigned i = 0; i < 4; ++i) {
        points[i] = (Vdp1Point){coordinate(command, 0x0c + 4 * i) + video->local_x,
                                coordinate(command, 0x0e + 4 * i) + video->local_y};
    }
    if (type == 4) {
        *dots = draw_polygon(video, points, mode, color);
    } else if (type == 5) {
        for (unsigned i = 0; i < 4; ++i)
            *dots += draw_line(video, points[i], points[(i + 1) % 4], mode, color);
    } else {
        *dots = draw_line(video, points[0], points[1], mode, color);
    }
    return true;
}

static bool draw_sprite(SaturnVdp1 *video, const uint8_t *command, unsigned control, unsigned *dots)
{
    const uint16_t mode = (uint16_t)saturn_read_be(command + 4, 2);
    if (((mode >> 3) & 7) != 5 || (mode & 7) > 3)
        return false;
    const unsigned size = saturn_read_be(command + 0x0a, 2);
    const unsigned width = ((size >> 8) & 63) * 8;
    const unsigned height = size & 255;
    const unsigned base = saturn_read_be(command + 8, 2) * 8;
    const Vdp1Point origin = {coordinate(command, 0x0c) + video->local_x,
                              coordinate(command, 0x0e) + video->local_y};
    for (unsigned y = 0; y < height; ++y) {
        const unsigned source_y = (control & FLIP_Y) ? height - 1 - y : y;
        const unsigned row = base + source_y * width * 2;
        unsigned end_codes = 0;
        for (unsigned x = 0; x < width; ++x) {
            const unsigned source_x = (control & FLIP_X) ? width - 1 - x : x;
            const unsigned address = (row + source_x * 2) & (SATURN_VDP1_VRAM_SIZE - 1);
            const uint16_t color = (uint16_t)saturn_read_be(video->vram + address, 2);
            ++*dots;
            if (color == RGB_END_CODE && !(mode & END_CODE_DISABLE)) {
                if (++end_codes == 2)
                    break;
                continue;
            }
            if (color || (mode & TRANSPARENT_DISABLE))
                plot(video, (Vdp1Point){origin.x + (int)x, origin.y + (int)y}, mode, color);
        }
    }
    return true;
}

static bool execute_command(SaturnVdp1 *video, const uint8_t *command, unsigned control, unsigned *dots)
{
    const unsigned type = control & 15;
    switch (type) {
    case 0:
        return draw_sprite(video, command, control, dots);
    case 4:
    case 5:
    case 6:
        return draw_solid(video, command, type, dots);
    case 8:
        video->user_left = coordinate(command, 0x0c);
        video->user_top = coordinate(command, 0x0e);
        video->user_right = coordinate(command, 0x14);
        video->user_bottom = coordinate(command, 0x16);
        return true;
    case 9:
        video->system_right = coordinate(command, 0x14);
        video->system_bottom = coordinate(command, 0x16);
        return true;
    case 10:
        video->local_x = coordinate(command, 0x0c);
        video->local_y = coordinate(command, 0x0e);
        return true;
    default:
        return false;
    }
}

SaturnVdp1Result saturn_vdp1_advance(SaturnVdp1 *video, uint64_t clocks, bool new_field)
{
    if (new_field)
        change_field(video, clocks);
    while (video->drawing && video->draw_clock <= clocks) {
        const uint32_t address = (uint32_t)video->current_command * 8;
        const uint8_t *command = video->vram + address;
        const unsigned control = saturn_read_be(command, 2);
        if (control & DRAW_END) {
            video->end_status |= DRAW_DONE;
            video->drawing = false;
            return SATURN_VDP1_DRAW_END;
        }
        const unsigned jump = (control >> 12) & 7;
        unsigned dots = 0;
        if (!(jump & 4) && !execute_command(video, command, control, &dots))
            return SATURN_VDP1_UNSUPPORTED;

        uint32_t next = (address + COMMAND_BYTES) & COMMAND_ADDRESS_MASK;
        switch (jump & 3) {
        case 0: break;
        case 2:
            if (video->in_call)
                return SATURN_VDP1_UNSUPPORTED;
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
        video->draw_clock += COMMAND_FETCH_CLOCKS + dots;
    }
    return SATURN_VDP1_IDLE;
}
