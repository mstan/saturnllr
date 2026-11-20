#include "vdp2.h"
#include "memory.h"

enum {
    VDP2_BASE = 0x05f80000, VDP2_END = 0x05fc0000,
    VDP2_VRAM = 0x05e00000, VDP2_CRAM = 0x05f00000,
    DISP = 0x8000, VBLANK = 8, HBLANK = 4, ODD = 2,
    NTSC_LINES = 263, CPU_CLOCKS_PER_DOT = 4
};

static bool memory_span(const SaturnVdp2 *video, uint32_t address, unsigned size,
                         bool *color, unsigned *offset)
{
    if ((size != 2 && size != 4) || (address & (size - 1)) ||
        address < VDP2_VRAM || address >= VDP2_BASE)
        return false;
    *color = address >= VDP2_CRAM;
    if (*color) {
        const unsigned mask = (video->ram_control & 0x3000) ? 0xfff : 0x7ff;
        *offset = address & mask;
    } else {
        *offset = address & (sizeof(video->vram) - 1);
    }
    return true;
}

static uint16_t tvstat(const SaturnVdp2 *video, uint64_t clocks)
{
    // ST-058-R2 and Technical Bulletin 37 (blanking while the display is off).
    const bool wide = (video->tvmd & 1) != 0;
    const unsigned active_dots = wide ? 352 : 320;
    const unsigned total_dots = wide ? 455 : 427;
    const unsigned active_lines = (video->tvmd & 0x10) ? 240 : 224;
    const uint64_t dots = clocks / CPU_CLOCKS_PER_DOT;
    const unsigned x = (unsigned)(dots % total_dots);
    const unsigned y = (unsigned)((dots / total_dots) % NTSC_LINES);
    return ODD | (x >= active_dots ? HBLANK : 0) |
           (y >= active_lines || !(video->tvmd & DISP) ? VBLANK : 0);
}

bool saturn_vdp2_read(const SaturnVdp2 *video, uint32_t address, unsigned size,
                      uint64_t system_clocks, uint32_t *value)
{
    bool color;
    unsigned offset;
    if (memory_span(video, address, size, &color, &offset)) {
        *value = saturn_read_be((color ? video->cram : video->vram) + offset, size);
        return true;
    }
    if (size != 2 || address < VDP2_BASE || address >= VDP2_END)
        return false;
    switch ((address - VDP2_BASE) & 0x1ff) {
    case 0x00: *value = video->tvmd; return true;
    case 0x02: *value = 0; return true;
    case 0x04: *value = tvstat(video, system_clocks); return true;
    case 0x06: *value = 0; return true;
    case 0x0e: *value = video->ram_control; return true;
    default: return false;
    }
}

bool saturn_vdp2_write(SaturnVdp2 *video, uint32_t address, unsigned size, uint32_t value)
{
    bool color;
    unsigned offset;
    if (memory_span(video, address, size, &color, &offset)) {
        saturn_write_be((color ? video->cram : video->vram) + offset, size, value);
        return true;
    }
    if (size != 2 || address < VDP2_BASE || address >= VDP2_END)
        return false;
    offset = (address - VDP2_BASE) & 0x1ff;
    switch (offset) {
    // The first boot profile supports noninterlaced NTSC TV modes.
    case 0x00:
        if (value & 0x00e0 || (value & 7) > 3)
            return false;
        video->tvmd = (uint16_t)(value & 0x811f);
        return true;
    // External latch and extended color memory have separate hardware paths.
    case 0x02:
        return value == 0;
    case 0x06:
        return value == 0;
    case 0x0c:
        return true; // Reserved. The BIOS register clear spans this word.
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
