#include "smpc.h"
#include "clock.h"

#include <string.h>

enum {
    SMPC_BASE = 0x00100000, SMPC_END = 0x00180000,
    SMPC_MSHON = 0x00,
    SMPC_SSHON = 0x02, SMPC_SSHOFF = 0x03,
    SMPC_SNDON = 0x06, SMPC_SNDOFF = 0x07, SMPC_INTBACK = 0x10,
    SMPC_CKCHG352 = 0x0e, SMPC_CKCHG320 = 0x0f, SMPC_NMIREQ = 0x18,
    SMPC_SETTIME = 0x16, SMPC_SETSMEM = 0x17,
    SMPC_RESENAB = 0x19, SMPC_RESDISA = 0x1a,
    SMPC_CONTINUE = 0x80, SMPC_BREAK = 0x40, SMPC_PERIPHERALS_ENABLED = 0x08,
    SMPC_STATUS_PACKET = 0x40, SMPC_MORE_PERIPHERALS = 0x20,
    SMPC_FIRST_PERIPHERALS = 0xc0,
    SMPC_COMMAND_CLOCKS = 807, SMPC_DATA_CLOCKS = 26874,
    SMPC_SETTIME_CLOCKS = 1882, SMPC_SETSMEM_CLOCKS = 1075
};

void saturn_smpc_power_on(SaturnSmpc *smpc)
{
    *smpc = (SaturnSmpc){.reset_disabled = true, .clock_hz = SATURN_NTSC_320_HZ,
                         .rtc = {0x19, 0x93, 0x5c, 0x31, 0x23, 0x59, 0x59}};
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

static unsigned from_bcd(uint8_t value)
{
    return 10u * (value >> 4) + (value & 15);
}

static uint8_t to_bcd(unsigned value)
{
    return (uint8_t)((value / 10 << 4) | (value % 10));
}

static unsigned days_in_month(unsigned year, unsigned month)
{
    static const uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return days[month - 1] + (month == 2 && leap);
}

static bool valid_rtc(const uint8_t rtc[7])
{
    for (unsigned i = 0; i < 7; ++i) {
        if (i != 2 && ((rtc[i] >> 4) > 9 || (rtc[i] & 15) > 9))
            return false;
    }
    const unsigned month = rtc[2] & 15;
    const unsigned year = 100 * from_bcd(rtc[0]) + from_bcd(rtc[1]);
    const unsigned day = from_bcd(rtc[3]);
    return (rtc[2] >> 4) <= 6 && month >= 1 && month <= 12 && day &&
           day <= days_in_month(year, month) && rtc[4] <= 0x23 && rtc[5] <= 0x59 && rtc[6] <= 0x59;
}

static void advance_rtc(SaturnSmpc *smpc, uint64_t clocks)
{
    const uint64_t elapsed = (clocks - smpc->rtc_clock) / smpc->clock_hz;
    if (!elapsed)
        return;
    smpc->rtc_clock += elapsed * smpc->clock_hz;
    uint8_t *rtc = smpc->rtc;
    const uint64_t seconds = elapsed + 3600 * from_bcd(rtc[4]) + 60 * from_bcd(rtc[5]) + from_bcd(rtc[6]);
    const uint64_t days = seconds / 86400;
    rtc[4] = to_bcd((unsigned)(seconds / 3600 % 24));
    rtc[5] = to_bcd((unsigned)(seconds / 60 % 60));
    rtc[6] = to_bcd((unsigned)(seconds % 60));
    if (days) {
        unsigned year = 100 * from_bcd(rtc[0]) + from_bcd(rtc[1]);
        unsigned month = rtc[2] & 15;
        uint64_t day = from_bcd(rtc[3]) + days;
        unsigned length;
        while (day > (length = days_in_month(year, month))) {
            day -= length;
            if (++month == 13) {
                month = 1;
                year = (year + 1) % 10000;
            }
        }
        rtc[0] = to_bcd(year / 100);
        rtc[1] = to_bcd(year % 100);
        rtc[2] = (uint8_t)((((rtc[2] >> 4) + days) % 7 << 4) | month);
        rtc[3] = to_bcd((unsigned)day);
    }
}

bool saturn_smpc_load_battery(SaturnSmpc *smpc, const uint8_t rtc[7], bool rtc_set, const uint8_t memory[4])
{
    if (!valid_rtc(rtc))
        return false;
    memcpy(smpc->rtc, rtc, sizeof(smpc->rtc));
    memcpy(smpc->memory, memory, sizeof(smpc->memory));
    smpc->rtc_set = rtc_set;
    return true;
}

bool saturn_smpc_get_battery(SaturnSmpc *smpc, uint64_t clocks, uint8_t rtc[7], uint8_t memory[4])
{
    if (clocks > smpc->rtc_clock)
        advance_rtc(smpc, clocks);
    memcpy(rtc, smpc->rtc, sizeof(smpc->rtc));
    memcpy(memory, smpc->memory, sizeof(smpc->memory));
    return smpc->rtc_set;
}

static bool clock_command(unsigned command)
{
    return command == SMPC_CKCHG320 || command == SMPC_CKCHG352;
}

static unsigned command_clocks(uint8_t command, const uint8_t input[7])
{
    switch (command) {
    case SMPC_INTBACK: {
        const unsigned modes = input[1] >> 4;
        const bool peripherals = (input[1] & SMPC_PERIPHERALS_ENABLED) != 0;
        if (input[0] > 1 || (!input[0] && !peripherals) ||
            (peripherals && ((modes & 3) == 2 || (modes >> 2) == 2)))
            return 0;
        return SMPC_DATA_CLOCKS;
    }
    case SMPC_SETTIME:
        return valid_rtc(input) ? SMPC_SETTIME_CLOCKS : 0;
    case SMPC_SETSMEM:
        return SMPC_SETSMEM_CLOCKS;
    case SMPC_RESENAB:
    case SMPC_RESDISA:
    case SMPC_SNDOFF:
    case SMPC_SNDON:
    case SMPC_SSHON:
    case SMPC_SSHOFF:
    case SMPC_MSHON:
    case SMPC_NMIREQ:
        return SMPC_COMMAND_CLOCKS;
    case SMPC_CKCHG320: return SATURN_NTSC_320_HZ / 10;
    case SMPC_CKCHG352: return SATURN_NTSC_352_HZ / 10;
    default:
        return 0;
    }
}

static void begin_command(SaturnSmpc *smpc, uint8_t command, const uint8_t input[7],
                          unsigned latency, uint64_t clocks)
{
    if (command == SMPC_INTBACK) {
        smpc->port_modes = input[1] >> 4;
        smpc->want_peripherals = (input[1] & SMPC_PERIPHERALS_ENABLED) != 0;
        smpc->peripheral_packet = input[0] == 0;
    } else if (command == SMPC_SETTIME || command == SMPC_SETSMEM) {
        memcpy(smpc->setting, input, sizeof(smpc->setting));
    } else if (clock_command(command)) {
        smpc->clock_reset_pending = true;
        smpc->clock_wakeup = false;
    }
    smpc->busy = true;
    smpc->command = command;
#ifdef SATURNLLR_FUNCTION_CPU
    (void)latency;
    smpc->completion_clock = clocks + 1;
#else
    smpc->completion_clock = clocks + latency;
#endif
}

static void begin_pending(SaturnSmpc *smpc, uint64_t clocks)
{
    if (smpc->pending_clocks) {
        begin_command(smpc, smpc->pending_command, smpc->pending_input, smpc->pending_clocks, clocks);
        smpc->pending_clocks = 0;
    }
}

static void abort_peripheral_read(SaturnSmpc *smpc, uint64_t clocks)
{
    smpc->awaiting_continue = false;
    smpc->completion_clock = 0;
    smpc->status &= (uint8_t)~SMPC_MORE_PERIPHERALS;
    smpc->busy = false;
    begin_pending(smpc, clocks);
}

static void continue_intback(SaturnSmpc *smpc, uint8_t value, uint64_t clocks)
{
    if (value & SMPC_BREAK) {
        abort_peripheral_read(smpc, clocks);
    } else if ((smpc->input[0] ^ value) & SMPC_CONTINUE) {
        smpc->awaiting_continue = false;
        smpc->peripheral_packet = true;
#ifdef SATURNLLR_FUNCTION_CPU
        smpc->completion_clock = clocks + 1;
#else
        smpc->completion_clock = clocks + smpc->clock_hz / 1000;
#endif
    }
}

static bool write_command(SaturnSmpc *smpc, uint8_t command, uint64_t clocks)
{
    unsigned latency = command_clocks(command, smpc->input);
    if (!latency)
        return false;
    if (!clock_command(command) && smpc->clock_hz != SATURN_NTSC_320_HZ)
        latency = (unsigned)((uint64_t)latency * smpc->clock_hz / SATURN_NTSC_320_HZ);
    if (smpc->completion_clock || smpc->awaiting_continue) {
        smpc->pending_command = command;
        smpc->pending_clocks = latency;
        memcpy(smpc->pending_input, smpc->input, sizeof(smpc->pending_input));
    } else {
        begin_command(smpc, command, smpc->input, latency, clocks);
    }
    return true;
}

void saturn_smpc_vblank_in(SaturnSmpc *smpc, uint64_t clocks)
{
    if (clock_command(smpc->command) && smpc->completion_clock && clocks >= smpc->completion_clock)
        smpc->clock_wakeup = true;
    if (smpc->awaiting_continue ||
        (smpc->command == SMPC_INTBACK && smpc->peripheral_packet && smpc->completion_clock))
        abort_peripheral_read(smpc, clocks);
}

uint64_t saturn_smpc_event_deadline(const SaturnSmpc *smpc)
{
    if (clock_command(smpc->command) && !smpc->clock_wakeup)
        return 0;
    return smpc->completion_clock;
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
    case 0x1f: return write_command(smpc, (uint8_t)value, clocks);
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

static void report_status(SaturnSmpc *smpc, bool sound_running, uint64_t clocks)
{
    advance_rtc(smpc, clocks);
    smpc->output[0] = (smpc->rtc_set ? 0x80 : 0) | (smpc->reset_disabled ? 0x40 : 0);
    memcpy(&smpc->output[1], smpc->rtc, sizeof(smpc->rtc));
    smpc->output[8] = 0;
    smpc->output[9] = SATURN_SMPC_NORTH_AMERICA_REGION;
    smpc->output[10] = (uint8_t)(0x2e | (smpc->slave_on ? 0x10 : 0) |
                                (smpc->clock_hz == SATURN_NTSC_352_HZ ? 0x40 : 0) | sound_running);
    smpc->output[11] = 0x40;
    memcpy(&smpc->output[12], smpc->memory, sizeof(smpc->memory));
    smpc->status = SMPC_STATUS_PACKET;
    if (smpc->want_peripherals) {
        smpc->status |= SMPC_MORE_PERIPHERALS;
        smpc->awaiting_continue = true;
        smpc->busy = true;
    }
}

static void report_peripherals(SaturnSmpc *smpc, const SaturnDigitalPad live_pads[2])
{
    memset(smpc->output, 0xff, 31);
    unsigned ports = 0;
    for (unsigned port = 0; port < 2; ++port)
        if (((smpc->port_modes >> (port * 2)) & 3) != 3)
            ports |= 1u << port;
    SaturnDigitalPad pads[2] = {live_pads[0], live_pads[1]};
    if (ports) {
        const uint64_t index = smpc->pad_polls++;
        if (smpc->pad_poll)
            smpc->pad_poll(smpc->pad_user, index, ports, pads);
    }
    unsigned next = 0;
    for (unsigned port = 0; port < 2; ++port) {
        if (!(ports & (1u << port)))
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
    if (smpc->clock_reset_pending) {
        smpc->clock_reset_pending = false;
        const bool wide = smpc->command == SMPC_CKCHG352;
        const unsigned next_hz = wide ? SATURN_NTSC_352_HZ : SATURN_NTSC_320_HZ;
        advance_rtc(smpc, clocks);
        smpc->rtc_clock = clocks - (clocks - smpc->rtc_clock) * next_hz / smpc->clock_hz;
        smpc->clock_hz = next_hz;
        smpc->slave_on = false;
        return wide ? SATURN_SMPC_CLOCK_352 : SATURN_SMPC_CLOCK_320;
    }
    if (!smpc->completion_clock || clocks < smpc->completion_clock ||
        (clock_command(smpc->command) && !smpc->clock_wakeup))
        return SATURN_SMPC_NONE;
    const uint64_t completion = smpc->completion_clock;
    smpc->completion_clock = 0;
    smpc->busy = false;
    smpc->output[31] = smpc->command;
    SaturnSmpcEvent event = SATURN_SMPC_NONE;
    switch (smpc->command) {
    case SMPC_INTBACK:
        if (smpc->peripheral_packet)
            report_peripherals(smpc, pads);
        else
            report_status(smpc, sound_running, completion);
        event = SATURN_SMPC_INTERRUPT;
        break;
    case SMPC_SNDON:
        event = SATURN_SMPC_SOUND_START;
        break;
    case SMPC_SNDOFF:
        event = SATURN_SMPC_SOUND_STOP;
        break;
    case SMPC_SSHON:
        smpc->slave_on = true;
        event = SATURN_SMPC_SLAVE_START;
        break;
    case SMPC_SSHOFF:
        smpc->slave_on = false;
        event = SATURN_SMPC_SLAVE_STOP;
        break;
    case SMPC_CKCHG320:
    case SMPC_CKCHG352:
    case SMPC_NMIREQ:
        smpc->clock_wakeup = false;
        event = SATURN_SMPC_NMI;
        break;
    case SMPC_SETTIME:
        memcpy(smpc->rtc, smpc->setting, sizeof(smpc->rtc));
        smpc->rtc_clock = completion;
        smpc->rtc_set = true;
        break;
    case SMPC_SETSMEM:
        memcpy(smpc->memory, smpc->setting, sizeof(smpc->memory));
        break;
    case SMPC_RESENAB:
    case SMPC_RESDISA:
        smpc->reset_disabled = smpc->command == SMPC_RESDISA;
        break;
    }
    if (!smpc->awaiting_continue)
        begin_pending(smpc, completion);
    return event;
}
