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

static unsigned active_line_clocks(const SaturnVdp2 *video)
{
    return ((video->tvmd & 1) ? 352 : 320) * CPU_CLOCKS_PER_DOT;
}

static unsigned line_clocks(const SaturnVdp2 *video)
{
    return ((video->tvmd & 1) || video->wide_clock ? 455 : 427) * CPU_CLOCKS_PER_DOT;
}

uint32_t saturn_vdp2_field_clocks(const SaturnVdp2 *video)
{
    return NTSC_LINES * line_clocks(video);
}

static uint64_t line_end(const SaturnVdp2 *video)
{
    return video->raster_deadline + (video->hblank ? 0 : video->line_blank_clocks);
}

static void begin_line(SaturnVdp2 *video)
{
    const unsigned active = active_line_clocks(video);
    video->line_start = video->raster_deadline;
    video->hblank = false;
    video->line_blank_clocks = line_clocks(video) - active;
    video->raster_deadline += active;
}

void saturn_vdp2_power_on(SaturnVdp2 *video)
{
    saturn_vdp2_clock_reset(video, 0, false);
}

void saturn_vdp2_clock_reset(SaturnVdp2 *video, uint64_t clocks, bool wide)
{
    memset(video, 0, sizeof(*video));
#ifdef SATURNLLR_GPU_VIDEO
    saturn_vdp2_mark_vram(video, 0, sizeof(video->vram));
    video->cram_upload_needed = true;
#endif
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

uint64_t saturn_vdp2_event_deadline(const SaturnVdp2 *video, bool horizontal)
{
    if (horizontal)
        return video->raster_deadline;
    const unsigned vertical = video->line < active_lines(video) ? active_lines(video) : NTSC_LINES;
    return line_end(video) + (vertical - video->line - 1) * line_clocks(video);
}

typedef struct {
    uint64_t start, clocks;
    unsigned line;
    bool hblank;
} RasterPosition;

static RasterPosition raster_at(const SaturnVdp2 *video, uint64_t clocks)
{
    if (clocks <= video->scan_clock)
        return (RasterPosition){video->line_start, video->scan_clock, video->line, video->hblank};
    const uint64_t end = line_end(video);
    if (clocks < end)
        return (RasterPosition){video->line_start, clocks, video->line, clocks >= end - video->line_blank_clocks};
    const unsigned period = line_clocks(video);
    const uint64_t elapsed = clocks - end;
    const unsigned offset = (unsigned)(elapsed % period);
    const unsigned line = (unsigned)((video->line + 1 + elapsed / period) % NTSC_LINES);
    return (RasterPosition){clocks - offset, clocks, line, offset >= active_line_clocks(video)};
}

static uint16_t tvstat(const SaturnVdp2 *video, const RasterPosition *raster)
{
    // ST-058-R2 and Technical Bulletin 37 (blanking while the display is off).
    return ODD | (raster->hblank ? HBLANK : 0) |
           (raster->line >= active_lines(video) || !(video->tvmd & DISP) ? VBLANK : 0);
}

static bool read_register(SaturnVdp2 *video, const RasterPosition *raster, unsigned offset, uint32_t *value)
{
    switch (offset) {
    case 0x00: *value = video->tvmd; return true;
    case 0x02:
        if (!(video->external_enable & EXLTEN)) {
            /* In normal and high-resolution NTSC modes HCNT uses half-dot units. */
            video->horizontal_latch = (uint16_t)((raster->clocks - raster->start) / 2);
            video->vertical_latch = (uint16_t)raster->line;
        }
        *value = video->external_enable;
        return true;
    case 0x04: *value = tvstat(video, raster); return true;
    case 0x06: *value = 0; return true;
    case 0x08: *value = video->horizontal_latch; return true;
    case 0x0a: *value = video->vertical_latch; return true;
    case 0x0e: *value = video->ram_control; return true;
    default: return false;
    }
}

bool saturn_vdp2_read_at(SaturnVdp2 *video, uint32_t address, unsigned size, uint64_t clocks, uint32_t *value)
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
    const RasterPosition raster = raster_at(video, clocks);
    if (!read_register(video, &raster, offset, value))
        return false;
    if (size == 4) {
        uint32_t low;
        if (!read_register(video, &raster, offset + 2, &low))
            return false;
        *value = (*value << 16) | low;
    }
    return true;
}

bool saturn_vdp2_read(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t *value)
{
    return saturn_vdp2_read_at(video, address, size, video->scan_clock, value);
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

#ifdef SATURNLLR_GPU_VIDEO
void saturn_vdp2_mark_vram(SaturnVdp2 *video, unsigned offset, unsigned bytes)
{
    const unsigned end = (offset + bytes + SATURN_VDP2_UPLOAD_PAGE - 1) / SATURN_VDP2_UPLOAD_PAGE;
    for (unsigned i = offset / SATURN_VDP2_UPLOAD_PAGE; i < end; ++i)
        video->vram_upload_pages[i / 64] |= UINT64_C(1) << (i % 64);
}
#endif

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
#ifdef SATURNLLR_GPU_VIDEO
            video->cram_upload_needed = true;
#endif
        } else {
            saturn_write_be(video->vram + offset, size, value);
#ifdef SATURNLLR_GPU_VIDEO
            saturn_vdp2_mark_vram(video, offset, size);
#endif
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
