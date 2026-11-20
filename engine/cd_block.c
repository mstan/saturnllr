#include "cd_block.h"

#include <stddef.h>

enum {
    CD_COMMAND_BASE = 0x05890000, CD_DATA_PORT = 0x05818000,
    CD_HIRQ = 0x08, CD_HIRQ_MASK = 0x0c, CD_CR1 = 0x18, CD_CR4 = 0x24,
    CD_CMOK = 0x0001, CD_DRDY = 0x0002, CD_DCHG = 0x0020,
    CD_ESEL = 0x0040, CD_EHST = 0x0080, CD_ECPY = 0x0100, CD_EFLS = 0x0200,
    CD_MPED = 0x0800,
    CD_STATUS = 0x00, CD_HARDWARE = 0x01, CD_TOC = 0x02,
    CD_INIT = 0x04, CD_END_TRANSFER = 0x06,
    CD_ABORT_FILE = 0x75,
    CD_STATUS_PAUSE = 0x01, CD_STATUS_NODISC = 0x07, CD_STATUS_TRANSFER = 0x40,
    CD_TOC_WORDS = 2 * (SATURN_CD_MAX_TRACKS + 3),
    CD_COMMAND_LATENCY = 512
};

void saturn_cd_reset(SaturnCdBlock *cd, const SaturnDiscSource *source)
{
    *cd = (SaturnCdBlock){
        .source = source,
        .response = {0x0043, 0x4442, 0x4c4f, 0x434b}, // CDBLOCK
        .interrupt = CD_CMOK | CD_DCHG | CD_ESEL | CD_EHST | CD_ECPY | CD_EFLS | CD_MPED
    };
}

static unsigned track_control(const SaturnDiscLayout *disc, unsigned index)
{
    return disc->data_track[index] ? 0x41 : 0x01;
}

static uint32_t toc_entry(const SaturnDiscLayout *disc, unsigned index)
{
    if (index < disc->track_count)
        return ((uint32_t)track_control(disc, index) << 24) | disc->start_fad[index];
    const unsigned last = disc->track_count - 1;
    switch (index) {
    case 99: return ((uint32_t)track_control(disc, 0) << 24) | 0x10000;
    case 100: return ((uint32_t)track_control(disc, last) << 24) | (disc->track_count << 16);
    case 101: return ((uint32_t)track_control(disc, last) << 24) | disc->leadout_fad;
    default: return UINT32_MAX;
    }
}

bool saturn_cd_read(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t *value)
{
    if (address == CD_DATA_PORT && (size == 2 || size == 4) && cd->toc_active) {
        const unsigned words = size / 2;
        if (cd->toc_word + words > CD_TOC_WORDS)
            return false;
        *value = 0;
        for (unsigned i = 0; i < words; ++i) {
            const unsigned position = cd->toc_word++;
            const uint32_t entry = toc_entry(&cd->source->layout, position / 2);
            *value = (*value << 16) | ((position & 1) ? entry & 0xffff : entry >> 16);
        }
        return true;
    }
    const uint32_t offset = address - CD_COMMAND_BASE;
    if (size != 2 || (offset & 3))
        return false;
    if (offset >= CD_CR1 && offset <= CD_CR4)
        *value = cd->response[(offset - CD_CR1) / 4];
    else if (offset == CD_HIRQ)
        *value = cd->interrupt;
    else if (offset == CD_HIRQ_MASK)
        *value = cd->mask;
    else
        return false;
    return true;
}

bool saturn_cd_write(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t value,
                     uint64_t clocks)
{
    const uint32_t offset = address - CD_COMMAND_BASE;
    if (size != 2 || (offset & 3))
        return false;
    if (offset == CD_HIRQ) {
        cd->interrupt &= (uint16_t)value;
        return true;
    }
    if (offset == CD_HIRQ_MASK) {
        cd->mask = (uint16_t)(value & 0x3fff);
        return true;
    }
    if (offset < CD_CR1 || offset > CD_CR4 || cd->command_deadline)
        return false;
    if (offset == CD_CR4) {
        const unsigned command = cd->command[0] >> 8;
        switch (command) {
        case CD_STATUS:
        case CD_HARDWARE:
        case CD_TOC:
        case CD_END_TRANSFER:
        case CD_ABORT_FILE:
            break;
        case CD_INIT:
            if (cd->command[0] & 1)
                return false; // The reset sequence has separate timing.
            break;
        default:
            return false;
        }
        cd->interrupt &= (uint16_t)~CD_CMOK;
        cd->command_deadline = clocks + CD_COMMAND_LATENCY;
    }
    cd->command[(offset - CD_CR1) / 4] = (uint16_t)value;
    return true;
}

void saturn_cd_advance(SaturnCdBlock *cd, uint64_t clocks)
{
    if (!cd->command_deadline || clocks < cd->command_deadline)
        return;
    cd->command_deadline = 0;
    const SaturnDiscLayout *disc = cd->source ? &cd->source->layout : NULL;
    const uint16_t status = disc ? CD_STATUS_PAUSE : CD_STATUS_NODISC;
    cd->response[0] = (uint16_t)((status << 8) | 0xff);
    cd->response[1] = cd->response[2] = cd->response[3] = 0xffff;
    if (disc) {
        const unsigned fad = disc->start_fad[0];
        const unsigned control = track_control(disc, 0);
        cd->response[0] = (uint16_t)((status << 8) | ((control & 0x40) ? 0x80 : 0));
        cd->response[1] = (uint16_t)((control << 8) | 1);
        cd->response[2] = (uint16_t)(0x0100 | (fad >> 16));
        cd->response[3] = (uint16_t)fad;
    }
    switch (cd->command[0] >> 8) {
    case CD_HARDWARE:
        cd->response[0] = (uint16_t)(status << 8);
        cd->response[1] = 2;
        cd->response[2] = 0;
        cd->response[3] = cd->initialized ? 0x0600 : 0xff00;
        break;
    case CD_TOC:
        if (!disc) {
            cd->response[0] = 0xffff;
        } else {
            cd->toc_word = 0;
            cd->toc_active = true;
            cd->response[0] = (uint16_t)((status | CD_STATUS_TRANSFER) << 8);
            cd->response[1] = CD_TOC_WORDS;
            cd->response[2] = cd->response[3] = 0;
            cd->interrupt |= CD_DRDY;
        }
        break;
    case CD_INIT:
        cd->initialized = true;
        break;
    case CD_END_TRANSFER:
        cd->response[1] = cd->toc_active ? (uint16_t)cd->toc_word : 0;
        cd->toc_active = false;
        cd->interrupt |= CD_EHST;
        break;
    case CD_ABORT_FILE:
        /* No file operation is outstanding before filesystem access is enabled. */
        cd->interrupt |= CD_EFLS;
        break;
    default:
        break;
    }
    cd->interrupt |= CD_CMOK;
}
