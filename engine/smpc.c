#include "smpc.h"

#include <string.h>

enum {
    SMPC_BASE = 0x00100000, SMPC_END = 0x00180000,
    SMPC_SNDON = 0x06, SMPC_SNDOFF = 0x07, SMPC_INTBACK = 0x10,
    SMPC_RESENAB = 0x19, SMPC_RESDISA = 0x1a,
    SMPC_CONTINUE = 0x80, SMPC_BREAK = 0x40, SMPC_PERIPHERALS_ENABLED = 0x08,
    SMPC_STATUS_PACKET = 0x40, SMPC_MORE_PERIPHERALS = 0x20,
    SMPC_FIRST_PERIPHERALS = 0xc0,
    SMPC_COMMAND_CLOCKS = 807, SMPC_DATA_CLOCKS = 26874
};

void saturn_smpc_power_on(SaturnSmpc *smpc)
{
    *smpc = (SaturnSmpc){.reset_disabled = true};
}

bool saturn_smpc_read(const SaturnSmpc *smpc, uint32_t address, unsigned size, uint32_t *value)
{
    if (size != 1 || address < SMPC_BASE || address >= SMPC_END)
        return false;
    const unsigned offset = address & 0x7f;
    if (offset >= 0x21 && offset <= 0x5f && (offset & 1)) {
        *value = smpc->output[(offset - 0x21) / 2];
        return true;
    }
    switch (offset) {
    case 0x61: *value = smpc->status; return true;
    case 0x63: *value = smpc->busy; return true;
    default: return false;
    }
}

static void continue_intback(SaturnSmpc *smpc, uint8_t value, uint64_t clocks)
{
    if (value & SMPC_BREAK) {
        smpc->awaiting_continue = false;
        smpc->busy = false;
    } else if ((smpc->input[0] ^ value) & SMPC_CONTINUE) {
        smpc->awaiting_continue = false;
        smpc->peripheral_packet = true;
        smpc->completion_clock = clocks + SMPC_DATA_CLOCKS;
    }
}

static bool start_command(SaturnSmpc *smpc, uint8_t command, uint64_t clocks)
{
    if (smpc->completion_clock || smpc->awaiting_continue)
        return false;
    switch (command) {
    case SMPC_INTBACK: {
        const unsigned modes = smpc->input[1] >> 4;
        const bool peripherals = (smpc->input[1] & SMPC_PERIPHERALS_ENABLED) != 0;
        if (smpc->input[0] > 1 || (!smpc->input[0] && !peripherals) ||
            (peripherals && ((modes & 3) == 2 || (modes >> 2) == 2)))
            return false;
        smpc->port_modes = (uint8_t)modes;
        smpc->want_peripherals = peripherals;
        smpc->peripheral_packet = smpc->input[0] == 0;
        smpc->completion_clock = clocks + SMPC_DATA_CLOCKS;
        break;
    }
    case SMPC_RESENAB:
    case SMPC_RESDISA:
    case SMPC_SNDOFF:
    case SMPC_SNDON:
        smpc->completion_clock = clocks + SMPC_COMMAND_CLOCKS;
        break;
    default:
        return false;
    }
    smpc->busy = true;
    smpc->command = command;
    return true;
}

bool saturn_smpc_write(SaturnSmpc *smpc, uint32_t address, unsigned size, uint32_t value,
                       uint64_t clocks)
{
    if (size != 1 || address < SMPC_BASE || address >= SMPC_END)
        return false;
    const unsigned offset = address & 0x7f;
    if (offset <= 0x0d && (offset & 1)) {
        if (offset == 1 && smpc->awaiting_continue)
            continue_intback(smpc, (uint8_t)value, clocks);
        smpc->input[offset / 2] = (uint8_t)value;
        return true;
    }
    switch (offset) {
    case 0x1f: return start_command(smpc, (uint8_t)value, clocks);
    case 0x63:
        if (!smpc->completion_clock && !smpc->awaiting_continue)
            smpc->busy = (value & 1) != 0;
        return true;
    case 0x79:
    case 0x7b:
        return !(value & 3); /* SH-2 direct I/O has a separate bus protocol. */
    case 0x7d:
    case 0x7f:
        return !(value & 3); /* No direct I/O or external latch is active. */
    default:
        return false;
    }
}

static void report_status(SaturnSmpc *smpc, bool sound_running)
{
    /* Fresh NTSC-U console with no battery-backed clock or cartridge. */
    static const uint8_t initial_rtc[] = {0x19, 0x94, 0x61, 1, 0, 0, 0};
    smpc->output[0] = smpc->reset_disabled ? 0x40 : 0;
    memcpy(&smpc->output[1], initial_rtc, sizeof(initial_rtc));
    smpc->output[8] = 0;
    smpc->output[9] = 4;
    smpc->output[10] = (uint8_t)(0x3e | sound_running);
    smpc->output[11] = 0x40;
    smpc->status = SMPC_STATUS_PACKET;
    if (smpc->want_peripherals) {
        smpc->status |= SMPC_MORE_PERIPHERALS;
        smpc->awaiting_continue = true;
        smpc->busy = true;
    }
}

static void report_peripherals(SaturnSmpc *smpc, const SaturnDigitalPad pads[2])
{
    memset(smpc->output, 0xff, 31);
    unsigned next = 0;
    for (unsigned port = 0; port < 2; ++port) {
        if (((smpc->port_modes >> (port * 2)) & 3) == 3)
            continue;
        const SaturnDigitalPad *pad = &pads[port];
        smpc->output[next++] = pad->connected ? 0xf1 : 0xf0;
        if (pad->connected) {
            const uint16_t wire = (uint16_t)~(pad->pressed & 0xfff8);
            smpc->output[next++] = 0x02;
            smpc->output[next++] = (uint8_t)(wire >> 8);
            smpc->output[next++] = (uint8_t)wire;
        }
    }
    smpc->status = SMPC_FIRST_PERIPHERALS | smpc->port_modes;
}

SaturnSmpcEvent saturn_smpc_advance(SaturnSmpc *smpc, const SaturnDigitalPad pads[2],
                                   bool sound_running, uint64_t clocks)
{
    if (!smpc->completion_clock || clocks < smpc->completion_clock)
        return SATURN_SMPC_NONE;
    smpc->completion_clock = 0;
    smpc->busy = false;
    smpc->output[31] = smpc->command;
    if (smpc->command == SMPC_INTBACK) {
        if (smpc->peripheral_packet)
            report_peripherals(smpc, pads);
        else
            report_status(smpc, sound_running);
        return SATURN_SMPC_INTERRUPT;
    }
    if (smpc->command == SMPC_SNDON)
        return SATURN_SMPC_SOUND_START;
    if (smpc->command == SMPC_SNDOFF)
        return SATURN_SMPC_SOUND_STOP;
    smpc->reset_disabled = smpc->command == SMPC_RESDISA;
    return SATURN_SMPC_NONE;
}
