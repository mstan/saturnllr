#include "vdp1.h"
#include "memory.h"

enum { VDP1_VRAM = 0x05c00000, VDP1_REGISTERS = 0x05d00000 };

bool saturn_vdp1_read(const SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t *value)
{
    const uint32_t offset = address - VDP1_VRAM;
    if ((size == 1 || size == 2 || size == 4) && offset <= SATURN_VDP1_VRAM_SIZE - size) {
        *value = saturn_read_be(video->vram + offset, size);
        return true;
    }
    return false;
}

bool saturn_vdp1_write(SaturnVdp1 *video, uint32_t address, unsigned size, uint32_t value)
{
    const uint32_t offset = address - VDP1_VRAM;
    if ((size == 1 || size == 2 || size == 4) && offset <= SATURN_VDP1_VRAM_SIZE - size) {
        saturn_write_be(video->vram + offset, size, value);
        return true;
    }
    if (size != 2)
        return false;
    switch (address - VDP1_REGISTERS) {
    case 0x00: video->display_mode = (uint16_t)(value & 15); return true;
    case 0x02: video->frame_control = (uint16_t)(value & 31); return true;
    case 0x04:
        if (value & 1)
            return false; // An immediate draw requires the command processor.
        video->plot_trigger = (uint16_t)(value & 2);
        return true;
    case 0x06: video->erase_data = (uint16_t)value; return true;
    case 0x08: video->erase_upper_left = (uint16_t)(value & 0x7fff); return true;
    case 0x0a: video->erase_lower_right = (uint16_t)(value & 0x7fff); return true;
    default: return false;
    }
}
