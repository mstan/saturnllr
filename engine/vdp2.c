#include "vdp2.h"
#include "memory.h"

#include <string.h>

enum {
    VDP2_BASE = 0x05f80000, VDP2_END = 0x05fc0000,
    VDP2_VRAM = 0x05e00000, VDP2_CRAM = 0x05f00000,
    DISP = 0x8000, EXLTEN = 0x0200, VBLANK = 8, HBLANK = 4, ODD = 2,
    NTSC_LINES = 263, CPU_CLOCKS_PER_DOT = 4
};

static bool memory_span(const SaturnVdp2 *video, uint32_t address, unsigned size,
                         bool *color, unsigned *offset)
{
    if ((size != 1 && size != 2 && size != 4) || (address & (size - 1)) ||
        address < VDP2_VRAM || address >= VDP2_BASE)
        return false;
    *color = address >= VDP2_CRAM;
    if (*color) {
        if (size == 1)
            return false;
        const unsigned mask = (video->ram_control & 0x3000) ? 0xfff : 0x7ff;
        *offset = address & mask;
    } else {
        *offset = address & (sizeof(video->vram) - 1);
    }
    return true;
}

static unsigned cram_word_offset(const SaturnVdp2 *video, unsigned offset)
{
    if (video->ram_control & 0x2000)
        return (offset >> 1 & 0x7fe) | ((offset & 2) << 10);
    return offset;
}

static uint32_t read_cram_word(const SaturnVdp2 *video, unsigned offset)
{
    return saturn_read_be(video->cram + cram_word_offset(video, offset), 2);
}

static void write_cram_word(SaturnVdp2 *video, unsigned offset, uint32_t value)
{
    saturn_write_be(video->cram + cram_word_offset(video, offset), 2, value);
    if (!(video->ram_control & 0x3000))
        saturn_write_be(video->cram + (offset | 0x800), 2, value);
}

static unsigned active_lines(const SaturnVdp2 *video)
{
    return (video->tvmd & 0x10) ? 240 : 224;
}

static void begin_line(SaturnVdp2 *video)
{
    const bool wide = (video->tvmd & 1) != 0;
    const unsigned active_dots = wide ? 352 : 320;
    const unsigned total_dots = (wide || video->wide_clock) ? 455 : 427;
    video->line_start = video->raster_deadline;
    video->hblank = false;
    video->line_blank_clocks = (total_dots - active_dots) * CPU_CLOCKS_PER_DOT;
    video->raster_deadline += active_dots * CPU_CLOCKS_PER_DOT;
}

void saturn_vdp2_power_on(SaturnVdp2 *video)
{
    saturn_vdp2_clock_reset(video, 0, false);
}

void saturn_vdp2_clock_reset(SaturnVdp2 *video, uint64_t clocks, bool wide)
{
    memset(video, 0, sizeof(*video));
    video->wide_clock = wide;
    video->raster_deadline = video->scan_clock = clocks;
    begin_line(video);
}

unsigned saturn_vdp2_advance(SaturnVdp2 *video, uint64_t clocks)
{
    video->scan_clock = clocks;
    unsigned events = 0;
    while (video->raster_deadline <= clocks) {
        if (!video->hblank) {
            video->hblank = true;
            events |= SATURN_HBLANK_IN;
            video->raster_deadline += video->line_blank_clocks;
        } else {
            if (++video->line == NTSC_LINES) {
                video->line = 0;
                events |= SATURN_VBLANK_OUT;
            } else if (video->line == active_lines(video)) {
                events |= SATURN_VBLANK_IN;
            }
            begin_line(video);
        }
    }
    return events;
}

static uint16_t tvstat(const SaturnVdp2 *video)
{
    // ST-058-R2 and Technical Bulletin 37 (blanking while the display is off).
    return ODD | (video->hblank ? HBLANK : 0) |
           (video->line >= active_lines(video) || !(video->tvmd & DISP) ? VBLANK : 0);
}

static bool read_register(SaturnVdp2 *video, unsigned offset, uint32_t *value)
{
    switch (offset) {
    case 0x00: *value = video->tvmd; return true;
    case 0x02:
        if (!(video->external_enable & EXLTEN)) {
            /* In normal and high-resolution NTSC modes HCNT uses half-dot units. */
            video->horizontal_latch = (uint16_t)((video->scan_clock - video->line_start) / 2);
            video->vertical_latch = (uint16_t)video->line;
        }
        *value = video->external_enable;
        return true;
    case 0x04: *value = tvstat(video); return true;
    case 0x06: *value = 0; return true;
    case 0x08: *value = video->horizontal_latch; return true;
    case 0x0a: *value = video->vertical_latch; return true;
    case 0x0e: *value = video->ram_control; return true;
    default: return false;
    }
}

bool saturn_vdp2_read(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t *value)
{
    bool color;
    unsigned offset;
    if (memory_span(video, address, size, &color, &offset)) {
        if (color) {
            *value = read_cram_word(video, offset);
            if (size == 4)
                *value = (*value << 16) | read_cram_word(video, offset + 2);
        } else {
            *value = saturn_read_be(video->vram + offset, size);
        }
        return true;
    }
    if ((size != 2 && size != 4) || (address & (size - 1)) ||
        address < VDP2_BASE || address >= VDP2_END)
        return false;
    offset = (address - VDP2_BASE) & 0x1ff;
    if (!read_register(video, offset, value))
        return false;
    if (size == 4) {
        uint32_t low;
        if (!read_register(video, offset + 2, &low))
            return false;
        *value = (*value << 16) | low;
    }
    return true;
}

static bool write_register(SaturnVdp2 *video, unsigned offset, uint16_t value)
{
    switch (offset) {
    // The first boot profile supports noninterlaced NTSC TV modes.
    case 0x00:
        if (value & 0x00e0 || (value & 7) > 3)
            return false;
        video->tvmd = (uint16_t)(value & 0x811f);
        return true;
    case 0x02:
        if (value & 0x0101)
            return false; /* External sync and external backdrop. */
        video->external_enable = value & (EXLTEN | 2);
        return true;
    case 0x06:
        return !(value & 0x8000); /* The 1 MiB VRAM configuration is unsupported. */
    case 0x04:
    case 0x08:
    case 0x0a:
    case 0x0c:
        return true; /* Read-only and reserved words in the BIOS register clear. */
    case 0x0e:
        if ((value & 0x3000) == 0x3000)
            return false;
        video->ram_control = (uint16_t)(value & 0xb3ff);
        return true;
    default:
        if (offset < 0x10 || offset >= sizeof(video->registers))
            return false;
        video->registers[offset / 2] = (uint16_t)value;
        return true;
    }
}

bool saturn_vdp2_write(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t value)
{
    bool color;
    unsigned offset;
    if (memory_span(video, address, size, &color, &offset)) {
        if (color) {
            if (size == 4) {
                write_cram_word(video, offset, value >> 16);
                offset += 2;
            }
            write_cram_word(video, offset, value);
        } else {
            saturn_write_be(video->vram + offset, size, value);
        }
        return true;
    }
    if ((size != 2 && size != 4) || (address & (size - 1)) ||
        address < VDP2_BASE || address >= VDP2_END)
        return false;
    offset = (address - VDP2_BASE) & 0x1ff;
    if (size == 4)
        return write_register(video, offset, (uint16_t)(value >> 16)) &&
               write_register(video, offset + 2, (uint16_t)value);
    return write_register(video, offset, (uint16_t)value);
}
