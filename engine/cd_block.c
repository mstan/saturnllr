#include "cd_block.h"
#include "perf.h"
#include "clock.h"
#include "memory.h"

#include <stddef.h>
#include <string.h>

enum {
    CD_COMMAND_BASE = 0x05890000, CD_DATA_PORT = 0x05818000, CD_CS2_ALIAS = 0x00080000,
    CD_HIRQ = 0x08, CD_HIRQ_MASK = 0x0c, CD_CR1 = 0x18, CD_CR4 = 0x24,
    CD_CMOK = 0x0001, CD_DRDY = 0x0002, CD_CSCT = 0x0004, CD_BFUL = 0x0008,
    CD_PEND = 0x0010, CD_DCHG = 0x0020,
    CD_ESEL = 0x0040, CD_EHST = 0x0080, CD_ECPY = 0x0100, CD_EFLS = 0x0200,
    CD_SCDQ = 0x0400, CD_MPED = 0x0800,
    CD_STATUS = 0x00, CD_HARDWARE = 0x01, CD_TOC = 0x02, CD_SESSION = 0x03,
    CD_INIT = 0x04, CD_END_TRANSFER = 0x06, CD_PLAY = 0x10, CD_SEEK = 0x11,
    CD_SET_DEV_CONN = 0x30, CD_GET_DEV_CONN = 0x31, CD_GET_LAST_DST = 0x32,
    CD_SET_RANGE = 0x40, CD_GET_RANGE = 0x41, CD_SET_SUBHEADER = 0x42, CD_GET_SUBHEADER = 0x43,
    CD_SET_FILTER_MODE = 0x44, CD_GET_FILTER_MODE = 0x45, CD_SET_FILTER_CONN = 0x46,
    CD_GET_FILTER_CONN = 0x47, CD_RESET_SEL = 0x48,
    CD_GET_BUFSIZE = 0x50, CD_GET_SECNUM = 0x51, CD_CALCULATE_SIZE = 0x52, CD_GET_SIZE = 0x53,
    CD_SET_LENGTH = 0x60, CD_GET_SECTORS = 0x61, CD_DELETE_SECTORS = 0x62, CD_GET_DELETE = 0x63,
    CD_GET_COPY_ERROR = 0x67, CD_CHANGE_DIRECTORY = 0x70, CD_READ_DIRECTORY = 0x71,
    CD_FILE_SCOPE = 0x72, CD_FILE_INFO = 0x73, CD_READ_FILE = 0x74, CD_ABORT_FILE = 0x75,
    CD_AUTH = 0xe0, CD_GET_AUTH = 0xe1,
    CD_STATUS_PAUSE = 0x01, CD_STATUS_STANDBY = 0x02, CD_STATUS_PLAY = 0x03,
    CD_STATUS_SEEK = 0x04, CD_STATUS_NODISC = 0x07, CD_STATUS_ERROR = 0x09,
    CD_STATUS_PERIODIC = 0x20, CD_STATUS_TRANSFER = 0x40, CD_STATUS_WAIT = 0x80,
    CD_DISCONNECTED = 0xff,
    CD_TOC_WORDS = 2 * (SATURN_CD_MAX_TRACKS + 3), CD_FILE_INFO_WORDS = 6,
    CD_COMMAND_LATENCY = 512, CD_REPORT_INTERVAL = 446000,
    CD_SEEK_CLOCKS = 530000, CD_AUTH_CLOCKS = 1850000, CD_DIRECTORY_CLOCKS = 1250000
};

static void reset_selectors(SaturnCdBlock *cd)
{
    cd->free_count = SATURN_CD_BUFFERS;
    for (unsigned i = 0; i < SATURN_CD_BUFFERS; ++i)
        cd->free_slots[i] = (uint8_t)i;
    for (unsigned i = 0; i < SATURN_CD_SELECTORS; ++i) {
        cd->partitions[i].count = 0;
        cd->filters[i] = (SaturnCdFilter){.match = (uint8_t)i, .mismatch = CD_DISCONNECTED};
    }
    cd->data_connection = cd->last_partition = CD_DISCONNECTED;
    cd->transfer = (SaturnCdTransfer){0};
}

void saturn_cd_reset(SaturnCdBlock *cd, const SaturnDiscSource *source)
{
    *cd = (SaturnCdBlock){
        .source = source,
        .response = {0x0043, 0x4442, 0x4c4f, 0x434b}, // CDBLOCK
        .interrupt = CD_CMOK | CD_DCHG | CD_ESEL | CD_EHST | CD_ECPY | CD_EFLS | CD_MPED,
        .report_deadline = CD_REPORT_INTERVAL,
        .clock_hz = SATURN_NTSC_320_HZ,
        .status = source ? CD_STATUS_PAUSE : CD_STATUS_NODISC,
        .fad = source ? source->layout.start_fad[0] : SATURN_CD_FAD_OFFSET
    };
    reset_selectors(cd);
}

static unsigned cd_delay(const SaturnCdBlock *cd, unsigned old_clocks)
{
    return (unsigned)((uint64_t)old_clocks * cd->clock_hz / SATURN_NTSC_320_HZ);
}

void saturn_cd_set_clock(SaturnCdBlock *cd, uint64_t clocks, unsigned clock_hz)
{
    uint64_t *deadlines[] = {&cd->command_deadline, &cd->report_deadline, &cd->drive_deadline,
                             &cd->auth_deadline, &cd->directory_deadline};
    for (unsigned i = 0; i < sizeof(deadlines) / sizeof(*deadlines); ++i) {
        uint64_t *deadline = deadlines[i];
        if (*deadline > clocks)
            *deadline = clocks + (*deadline - clocks) * clock_hz / cd->clock_hz;
    }
    cd->clock_hz = clock_hz;
    cd->sector_remainder = 0;
}

static unsigned track_control(const SaturnDiscLayout *disc, unsigned index)
{
    return disc->data_track[index] ? 0x41 : 0x01;
}

static unsigned track_at(const SaturnDiscLayout *disc, uint32_t fad)
{
    unsigned track = 0;
    while (track + 1 < disc->track_count && fad >= disc->start_fad[track + 1])
        ++track;
    return track;
}

uint64_t saturn_cd_drive_event(const SaturnCdBlock *cd)
{
    if (!cd->playing || cd->audio_count < SATURN_CD_AUDIO_SECTORS)
        return cd->drive_deadline;
    const SaturnDiscLayout *disc = &cd->source->layout;
    /* A full CDDA FIFO can only become writable at an audio sample event. */
    return disc->data_track[track_at(disc, cd->fad)] ? cd->drive_deadline : 0;
}

static void queue_seek(SaturnCdBlock *cd, uint64_t clocks)
{
#ifdef SATURNLLR_DIRECT_DISC
    const SaturnDiscLayout *disc = &cd->source->layout;
    if (!cd->playing || disc->data_track[track_at(disc, cd->fad)]) {
        cd->drive_deadline = clocks + 1;
        return;
    }
#endif
    cd->drive_deadline = clocks + cd_delay(cd, CD_SEEK_CLOCKS);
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

static void sector_view(const SaturnCdSector *sector, unsigned format, unsigned *offset, unsigned *length)
{
    static const unsigned offsets[] = {16, 16, 12, 0};
    static const unsigned lengths[] = {2048, 2336, 2340, 2352};
    *offset = offsets[format] + (format == 0 && sector->raw[15] == 2 ? 8 : 0);
    *length = lengths[format] + (format == 0 && sector->raw[15] == 2 && (sector->raw[18] & 0x20) ? 276 : 0);
}

static bool read_transfer(SaturnCdBlock *cd, uint16_t *word)
{
    SaturnCdTransfer *transfer = &cd->transfer;
    if (transfer->kind == SATURN_CD_TRANSFER_TOC && transfer->word < CD_TOC_WORDS) {
        const uint32_t entry = toc_entry(&cd->source->layout, transfer->word / 2);
        *word = (uint16_t)((transfer->word & 1) ? entry : entry >> 16);
    } else if (transfer->kind == SATURN_CD_TRANSFER_FILE_INFO && transfer->word < transfer->count * CD_FILE_INFO_WORDS) {
        const SaturnDiscFileInfo *file = &cd->directory[transfer->first + transfer->word / CD_FILE_INFO_WORDS];
        const unsigned values[] = {file->fad >> 16, file->fad, file->size >> 16, file->size,
                                   (unsigned)file->unit << 8 | file->gap,
                                   (unsigned)file->number << 8 | file->attributes};
        *word = (uint16_t)values[transfer->word % CD_FILE_INFO_WORDS];
    } else if (transfer->kind == SATURN_CD_TRANSFER_SECTORS && transfer->sector < transfer->count) {
        const SaturnCdPartition *partition = &cd->partitions[transfer->partition];
        const SaturnCdSector *sector = &cd->sectors[partition->slots[transfer->first + transfer->sector]];
        unsigned offset, length;
        sector_view(sector, cd->sector_format, &offset, &length);
        *word = (uint16_t)saturn_read_be(sector->raw + offset + transfer->byte, 2);
        transfer->byte += 2;
        if (transfer->byte == length) {
            transfer->byte = 0;
            ++transfer->sector;
        }
    } else {
        return false;
    }
    ++transfer->word;
    return true;
}

bool saturn_cd_read(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t *value)
{
    if ((address & ~CD_CS2_ALIAS) == CD_DATA_PORT && (size == 2 || size == 4)) {
        const bool repeat_word = size == 4 && (address & CD_CS2_ALIAS);
        const unsigned words = repeat_word ? 1 : size / 2;
        const SaturnCdTransfer before = cd->transfer;
        *value = 0;
        for (unsigned i = 0; i < words; ++i) {
            uint16_t word;
            if (!read_transfer(cd, &word)) {
                cd->transfer = before;
                return false;
            }
            *value = (*value << 16) | word;
        }
        if (repeat_word)
            *value |= *value << 16;
        return true;
    }
    const uint32_t offset = (address | CD_CS2_ALIAS) - CD_COMMAND_BASE;
    if (size != 2 || (offset & 3))
        return false;
    if (offset >= CD_CR1 && offset <= CD_CR4) {
        *value = cd->response[(offset - CD_CR1) / 4];
        if (offset == CD_CR4)
            cd->response_read = true;
    } else if (offset == CD_HIRQ)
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
    const uint32_t offset = (address | CD_CS2_ALIAS) - CD_COMMAND_BASE;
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
        case CD_SESSION:
        case CD_END_TRANSFER:
        case CD_GET_COPY_ERROR:
        case CD_CHANGE_DIRECTORY:
        case CD_READ_DIRECTORY:
        case CD_FILE_SCOPE:
        case CD_FILE_INFO:
        case CD_READ_FILE:
        case CD_ABORT_FILE:
        case CD_INIT:
        case CD_PLAY:
        case CD_SEEK:
        case CD_SET_DEV_CONN:
        case CD_GET_DEV_CONN:
        case CD_GET_LAST_DST:
        case CD_SET_RANGE:
        case CD_GET_RANGE:
        case CD_SET_SUBHEADER:
        case CD_GET_SUBHEADER:
        case CD_SET_FILTER_MODE:
        case CD_GET_FILTER_MODE:
        case CD_SET_FILTER_CONN:
        case CD_GET_FILTER_CONN:
        case CD_RESET_SEL:
        case CD_GET_BUFSIZE:
        case CD_GET_SECNUM:
        case CD_CALCULATE_SIZE:
        case CD_GET_SIZE:
        case CD_SET_LENGTH:
        case CD_GET_SECTORS:
        case CD_DELETE_SECTORS:
        case CD_GET_DELETE:
        case CD_AUTH:
        case CD_GET_AUTH:
            break;
        default:
            return false;
        }
        cd->interrupt &= (uint16_t)~CD_CMOK;
#ifdef SATURNLLR_DIRECT_DISC
        cd->command_deadline = clocks + (cd->source ? 1 : cd_delay(cd, CD_COMMAND_LATENCY));
#else
        cd->command_deadline = clocks + cd_delay(cd, CD_COMMAND_LATENCY);
#endif
    }
    cd->command[(offset - CD_CR1) / 4] = (uint16_t)value;
    return true;
}

static void status_report(SaturnCdBlock *cd, unsigned flags)
{
    const SaturnDiscLayout *disc = cd->source ? &cd->source->layout : NULL;
    const unsigned status = cd->status | flags;
    cd->response[0] = (uint16_t)((status << 8) | 0xff);
    cd->response[1] = cd->response[2] = cd->response[3] = 0xffff;
    if (disc) {
        const unsigned fad = cd->fad;
        const unsigned track = track_at(disc, fad);
        const unsigned control = track_control(disc, track);
        cd->response[0] = (uint16_t)((status << 8) | ((control & 0x40) ? 0x80 : 0));
        cd->response[1] = (uint16_t)((control << 8) | (track + 1));
        cd->response[2] = (uint16_t)(0x0100 | (fad >> 16));
        cd->response[3] = (uint16_t)fad;
    }
}

#ifdef SATURNLLR_DIRECT_BOOT
void saturn_cd_boot_ready(SaturnCdBlock *cd)
{
    cd->initialized = true;
    cd->auth_type = 4;
    cd->interrupt &= (uint16_t)~CD_DCHG;
    status_report(cd, CD_STATUS_PERIODIC);
}
#endif

static void results(SaturnCdBlock *cd, unsigned low, unsigned cr2, unsigned cr3, unsigned cr4)
{
    cd->response[0] = (uint16_t)((cd->status << 8) | low);
    cd->response[1] = (uint16_t)cr2;
    cd->response[2] = (uint16_t)cr3;
    cd->response[3] = (uint16_t)cr4;
}

static void reject(SaturnCdBlock *cd)
{
    for (unsigned i = 0; i < 4; ++i)
        cd->response[i] = UINT16_MAX;
}

static void delete_sectors(SaturnCdBlock *cd, unsigned partition, unsigned first, unsigned count)
{
    SaturnCdPartition *buffer = &cd->partitions[partition];
    for (unsigned i = first; i < first + count; ++i)
        cd->free_slots[cd->free_count++] = buffer->slots[i];
    buffer->count -= count;
    memmove(buffer->slots + first, buffer->slots + first + count, buffer->count - first);
    if (cd->free_count)
        cd->interrupt &= (uint16_t)~CD_BFUL;
#ifdef SATURNLLR_DIRECT_DISC
    if (count && cd->playing && !cd->drive_deadline)
        cd->drive_deadline = 1;
#endif
}

static void end_transfer(SaturnCdBlock *cd)
{
    const SaturnCdTransfer *transfer = &cd->transfer;
    const unsigned words = transfer->kind != SATURN_CD_TRANSFER_IDLE ? transfer->word : 0xffffff;
    results(cd, words >> 16, words, 0, 0);
    if (transfer->kind == SATURN_CD_TRANSFER_SECTORS) {
        if (transfer->delete_on_finish)
            delete_sectors(cd, transfer->partition, transfer->first, transfer->count);
        cd->interrupt |= CD_EHST;
    }
    cd->transfer = (SaturnCdTransfer){0};
}

static bool matches_filter(const SaturnCdFilter *f, uint32_t fad, const uint8_t *raw)
{
    if ((f->mode & 0x40) && (fad < f->fad || fad - f->fad >= f->range))
        return false;
    const bool mode2 = raw[15] == 2;
    const unsigned file = mode2 ? raw[16] : 0;
    const unsigned channel = mode2 ? raw[17] : 0;
    const unsigned submode = mode2 ? raw[18] : 0;
    const unsigned coding = mode2 ? raw[19] : 0;
    const bool matches = (!(f->mode & 1) || file == f->file) &&
                         (!(f->mode & 2) || channel == f->channel) &&
                         (!(f->mode & 4) || (submode & f->submode_mask) == f->submode) &&
                         (!(f->mode & 8) || (coding & f->coding_mask) == f->coding);
    return matches != ((f->mode & 0x10) && (f->mode & 0x0f));
}

static unsigned sector_destination(const SaturnCdBlock *cd, const SaturnCdSector *sector)
{
    unsigned index = cd->data_connection;
    for (unsigned i = 0; i < SATURN_CD_SELECTORS && index < SATURN_CD_SELECTORS; ++i) {
        const SaturnCdFilter *f = &cd->filters[index];
        if (matches_filter(f, sector->fad, sector->raw))
            return f->match;
        index = f->mismatch;
    }
    return CD_DISCONNECTED;
}

static void schedule_sector(SaturnCdBlock *cd, bool double_speed)
{
    const unsigned periods = double_speed ? 1 : 2; /* Units of 150 sector periods. */
    const unsigned remainder = cd->sector_remainder + (cd->clock_hz % 150) * periods;
    cd->drive_deadline += (cd->clock_hz / 150) * periods + remainder / 150;
    cd->sector_remainder = remainder % 150;
}

void saturn_cd_audio_sample(SaturnCdBlock *cd, int16_t stereo[2])
{
    stereo[0] = stereo[1] = 0;
    if (!cd->audio_count)
        return;
    const uint8_t *sample = cd->audio[cd->audio_head] + cd->audio_byte;
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned word = sample[i * 2] | ((unsigned)sample[i * 2 + 1] << 8);
        stereo[i] = (int16_t)((int)(word ^ 0x8000) - 0x8000);
    }
    cd->audio_byte += 4;
    if (cd->audio_byte == SATURN_CD_RAW_BYTES) {
        cd->audio_byte = 0;
        cd->audio_head = (cd->audio_head + 1) % SATURN_CD_AUDIO_SECTORS;
        --cd->audio_count;
    }
}

#ifndef SATURNLLR_DIRECT_DISC
static bool read_host_sector(SaturnCdBlock *cd, uint32_t fad, uint8_t *raw)
{
    if (!cd->source->read_sector)
        return false;
    const uint64_t start = saturn_profile_exact_begin(cd->profile);
    const bool ok = cd->source->read_sector(cd->source->user, fad, raw);
    saturn_profile_exact_end(cd->profile, SATURN_PERF_FILE_READ, start);
    if (ok && cd->profile)
        ++cd->profile->live.sectors;
    return ok;
}
#else
static const uint8_t *view_host_sector(SaturnCdBlock *cd, uint32_t fad)
{
    const uint8_t *sector = cd->source->view_sector ? cd->source->view_sector(cd->source->user, fad) : NULL;
    if (sector && cd->profile)
        ++cd->profile->live.sectors;
    return sector;
}
#endif

static void advance_drive(SaturnCdBlock *cd, uint64_t clocks)
{
    if (!cd->playing) {
        cd->drive_deadline = 0;
        cd->status = CD_STATUS_PAUSE;
        return;
    }
    const SaturnDiscLayout *disc = &cd->source->layout;
    const bool data = disc->data_track[track_at(disc, cd->fad)];
    SaturnCdSector *sector = NULL;
#ifndef SATURNLLR_DIRECT_DISC
    uint8_t *raw = NULL;
#endif
    bool medium_ok = true;
    if (data && cd->data_connection != CD_DISCONNECTED) {
        if (!cd->free_count) {
            cd->status = CD_STATUS_PAUSE;
            cd->interrupt |= CD_BFUL;
#ifdef SATURNLLR_DIRECT_DISC
            cd->drive_deadline = 0;
#else
            schedule_sector(cd, !cd->drive_fixed_speed);
#endif
            return;
        }
        const unsigned slot = cd->free_slots[cd->free_count - 1];
        sector = &cd->sectors[slot];
        sector->fad = cd->fad;
#ifdef SATURNLLR_DIRECT_DISC
        sector->raw = view_host_sector(cd, cd->fad);
        medium_ok = sector->raw != NULL;
#else
        raw = sector->raw;
#endif
    } else if (!data) {
        if (cd->audio_count == SATURN_CD_AUDIO_SECTORS)
            return;
        const unsigned slot = (cd->audio_head + cd->audio_count) % SATURN_CD_AUDIO_SECTORS;
#ifdef SATURNLLR_DIRECT_DISC
        cd->audio_fad[slot] = cd->fad;
        cd->audio[slot] = view_host_sector(cd, cd->fad);
        medium_ok = cd->audio[slot] != NULL;
#else
        raw = cd->audio[slot];
#endif
    }
#ifndef SATURNLLR_DIRECT_DISC
    medium_ok = !raw || read_host_sector(cd, cd->fad, raw);
#endif
    if (!medium_ok) {
        cd->status = CD_STATUS_ERROR;
        cd->drive_deadline = 0;
        cd->playing = false;
        return;
    }
    if (sector) {
        const unsigned destination = sector_destination(cd, sector);
        cd->last_partition = destination;
        if (destination < SATURN_CD_SELECTORS) {
            SaturnCdPartition *p = &cd->partitions[destination];
            p->slots[p->count++] = cd->free_slots[--cd->free_count];
            cd->interrupt |= CD_CSCT;
        }
    } else if (!data) {
        ++cd->audio_count;
    }
    cd->status = CD_STATUS_PLAY;
#ifdef SATURNLLR_DIRECT_DISC
    if (data && cd->fad + 1 < cd->play_end && disc->data_track[track_at(disc, cd->fad + 1)])
        cd->drive_deadline = clocks;
    else if (data) {
        cd->drive_deadline = clocks;
        schedule_sector(cd, false);
    } else {
        schedule_sector(cd, false);
    }
#else
    schedule_sector(cd, data && !cd->drive_fixed_speed);
#endif
    if (++cd->fad >= cd->play_end) {
        if (cd->repeats) {
            if (cd->repeats != 15)
                --cd->repeats;
            cd->fad = cd->play_start;
            cd->status = CD_STATUS_SEEK;
            queue_seek(cd, clocks);
        } else {
            cd->playing = false;
            cd->status = CD_STATUS_PAUSE;
            cd->drive_deadline = 0;
            cd->interrupt |= cd->reading_file ? CD_EFLS : CD_PEND;
            cd->reading_file = false;
        }
    }
}

static void service_drive(SaturnCdBlock *cd, uint64_t clocks)
{
    if (!cd->drive_deadline || clocks < cd->drive_deadline)
        return;
#ifdef SATURNLLR_DIRECT_DISC
    const SaturnDiscLayout *disc = &cd->source->layout;
    /* One partition pool's worth of mapped sectors is enough to fill every
       accepting selector. Yield after that much work if filters drop data. */
    for (unsigned i = 0; i < SATURN_CD_BUFFERS; ++i) {
        const bool bulk = cd->playing && disc->data_track[track_at(disc, cd->fad)];
        advance_drive(cd, clocks);
        if (!bulk || !cd->drive_deadline || clocks < cd->drive_deadline)
            return;
    }
    cd->drive_deadline = clocks + 1;
#else
    advance_drive(cd, clocks);
#endif
}

static uint32_t position_fad(const SaturnDiscLayout *disc, uint32_t position, bool end)
{
    if (position & 0x800000)
        return position & 0x7fffff;
    const unsigned track = (position >> 8) & 0xff;
    if (!track)
        return end ? disc->leadout_fad : disc->start_fad[0];
    const unsigned index = track - !end;
    return index < disc->track_count ? disc->start_fad[index] : disc->leadout_fad;
}

static void drive_command(SaturnCdBlock *cd, uint64_t clocks, bool play)
{
    if (!cd->source) {
        reject(cd);
        return;
    }
    const SaturnDiscLayout *disc = &cd->source->layout;
    const uint32_t start = ((uint32_t)(cd->command[0] & 0xff) << 16) | cd->command[1];
    const uint32_t end = ((uint32_t)(cd->command[2] & 0xff) << 16) | cd->command[3];
    const unsigned mode = cd->command[2] >> 8;
    cd->playing = false;
    cd->reading_file = false;
    cd->drive_deadline = 0;
    cd->sector_remainder = cd->audio_byte = cd->audio_count = 0;
    if (!play && (start == 0xffffff || start == 0)) {
        cd->status = start ? CD_STATUS_PAUSE : CD_STATUS_STANDBY;
    } else {
        const unsigned start_fad = start == 0xffffff && cd->play_start ? cd->play_start :
                                   position_fad(disc, start == 0xffffff ? 0 : start, false);
        const unsigned position = play && (mode & 0x80) ? cd->fad : start_fad;
        if (play) {
            if (end != 0xffffff && end && start != 0xffffff && ((start ^ end) & 0x800000)) {
                reject(cd);
                return;
            }
            cd->play_start = start_fad;
            if (end == 0xffffff) {
                if (!cd->play_end)
                    cd->play_end = disc->leadout_fad;
            } else if (end & 0x800000) {
                cd->play_end = start_fad + (end & 0x7fffff);
            } else {
                cd->play_end = position_fad(disc, end, true);
            }
            if ((mode & 0x7f) != 0x7f)
                cd->repeats = mode & 0xf;
        }
        if (position >= disc->leadout_fad || (play && (position >= cd->play_end || cd->play_end > disc->leadout_fad))) {
            cd->status = CD_STATUS_PAUSE;
            reject(cd);
            return;
        }
        cd->fad = position;
        cd->status = CD_STATUS_SEEK;
        cd->playing = play;
        cd->interrupt &= (uint16_t)~CD_PEND;
        queue_seek(cd, clocks);
    }
    status_report(cd, 0);
}

static void authenticate(SaturnCdBlock *cd)
{
    static const char identifier[] = "SEGA SEGASATURN ";
    cd->auth_deadline = 0;
    if (cd->source->layout.data_track[0]) {
        const uint32_t fad = cd->source->layout.start_fad[0];
        /* Image media exposes the data area. Check the actual initial sector. */
        cd->auth_type = 0;
#ifdef SATURNLLR_DIRECT_DISC
        const uint8_t *sector = view_host_sector(cd, fad);
#else
        uint8_t storage[SATURN_CD_RAW_BYTES];
        const uint8_t *sector = read_host_sector(cd, fad, storage) ? storage : NULL;
#endif
        if (sector) {
            const unsigned offset = sector[15] == 2 ? 24 : 16;
            cd->auth_type = memcmp(sector + offset, identifier, sizeof(identifier) - 1) == 0 ? 4 : 2;
        }
    } else {
        cd->auth_type = 1;
    }
    cd->interrupt |= CD_EFLS;
}

static void selector_command(SaturnCdBlock *cd, unsigned command)
{
    const unsigned argument = cd->command[0] & 0xff;
    const unsigned selector = cd->command[2] >> 8;
    if (command >= CD_SET_RANGE && command < CD_RESET_SEL && selector >= SATURN_CD_SELECTORS) {
        reject(cd);
        return;
    }
    SaturnCdFilter *filter = selector < SATURN_CD_SELECTORS ? &cd->filters[selector] : NULL;
    switch (command) {
    case CD_SET_DEV_CONN:
        if (!filter && selector != CD_DISCONNECTED) {
            reject(cd);
            break;
        }
        cd->data_connection = selector;
        cd->interrupt |= CD_ESEL;
        break;
    case CD_GET_DEV_CONN:
        results(cd, 0, 0, cd->data_connection << 8, 0);
        break;
    case CD_GET_LAST_DST:
        results(cd, 0, 0, cd->last_partition << 8, 0);
        break;
    case CD_SET_RANGE:
        filter->fad = (argument << 16) | cd->command[1];
        filter->range = ((uint32_t)(cd->command[2] & 0xff) << 16) | cd->command[3];
        cd->interrupt |= CD_ESEL;
        break;
    case CD_GET_RANGE:
        results(cd, filter->fad >> 16, filter->fad, (selector << 8) | (filter->range >> 16), filter->range);
        break;
    case CD_SET_SUBHEADER:
        filter->channel = (uint8_t)argument;
        filter->submode_mask = (uint8_t)(cd->command[1] >> 8);
        filter->coding_mask = (uint8_t)cd->command[1];
        filter->file = (uint8_t)cd->command[2];
        filter->submode = (uint8_t)(cd->command[3] >> 8);
        filter->coding = (uint8_t)cd->command[3];
        cd->interrupt |= CD_ESEL;
        break;
    case CD_GET_SUBHEADER:
        results(cd, filter->channel, (filter->submode_mask << 8) | filter->coding_mask,
                (selector << 8) | filter->file, (filter->submode << 8) | filter->coding);
        break;
    case CD_SET_FILTER_MODE:
        if (argument & 0x80)
            *filter = (SaturnCdFilter){.match = filter->match, .mismatch = filter->mismatch};
        else
            filter->mode = (uint8_t)argument;
        cd->interrupt |= CD_ESEL;
        break;
    case CD_GET_FILTER_MODE:
        results(cd, filter->mode, 0, selector << 8, 0);
        break;
    case CD_SET_FILTER_CONN: {
        const unsigned yes = cd->command[1] >> 8, no = cd->command[1] & 0xff;
        if (((argument & 1) && yes >= SATURN_CD_SELECTORS && yes != CD_DISCONNECTED) ||
            ((argument & 2) && no >= SATURN_CD_SELECTORS && no != CD_DISCONNECTED)) {
            reject(cd);
            break;
        }
        if (argument & 1)
            filter->match = (uint8_t)yes;
        if (argument & 2)
            filter->mismatch = (uint8_t)no;
        cd->interrupt |= CD_ESEL;
        break;
    }
    case CD_GET_FILTER_CONN:
        results(cd, 0, (filter->match << 8) | filter->mismatch, selector << 8, 0);
        break;
    case CD_RESET_SEL:
        if (!argument && !filter) {
            reject(cd);
            break;
        }
        if (cd->transfer.kind == SATURN_CD_TRANSFER_SECTORS &&
            ((argument & 4) || (!argument && cd->transfer.partition == selector))) {
            status_report(cd, CD_STATUS_WAIT);
            break;
        }
        if (!argument) {
            delete_sectors(cd, selector, 0, cd->partitions[selector].count);
        } else {
            for (unsigned i = 0; i < SATURN_CD_SELECTORS; ++i) {
                SaturnCdFilter *f = &cd->filters[i];
                if (argument & 4)
                    delete_sectors(cd, i, 0, cd->partitions[i].count);
                if (argument & 0x10)
                    *f = (SaturnCdFilter){.match = f->match, .mismatch = f->mismatch};
                if (argument & 0x40)
                    f->match = (uint8_t)i;
                if (argument & 0xa0)
                    f->mismatch = CD_DISCONNECTED;
            }
            if (argument & 0x20)
                cd->data_connection = CD_DISCONNECTED;
        }
        cd->interrupt |= CD_ESEL;
        break;
    }
}

static void sector_command(SaturnCdBlock *cd, unsigned command)
{
    const unsigned partition = cd->command[2] >> 8;
    if (partition >= SATURN_CD_SELECTORS) {
        reject(cd);
        return;
    }
    const SaturnCdPartition *buffer = &cd->partitions[partition];
    const unsigned available = buffer->count;
    if (command == CD_GET_SECNUM) {
        results(cd, 0, 0, 0, available);
        return;
    }
    const unsigned first = cd->command[1] == UINT16_MAX && available ? available - 1 : cd->command[1];
    const unsigned count = cd->command[3] == UINT16_MAX && first < available ?
                           available - first : cd->command[3];
    if (!count || first >= available || count > available - first ||
        (command != CD_CALCULATE_SIZE && cd->transfer.kind != SATURN_CD_TRANSFER_IDLE)) {
        status_report(cd, CD_STATUS_WAIT);
        return;
    }
    if (command == CD_CALCULATE_SIZE) {
        unsigned words = 0;
        for (unsigned i = first; i < first + count; ++i) {
            unsigned offset, length;
            sector_view(&cd->sectors[buffer->slots[i]], cd->sector_format, &offset, &length);
            words += length / 2;
        }
        cd->actual_words = words;
        cd->interrupt |= CD_ESEL;
    } else if (command == CD_DELETE_SECTORS) {
        delete_sectors(cd, partition, first, count);
        cd->interrupt |= CD_EHST;
    } else {
        cd->transfer = (SaturnCdTransfer){
            .kind = SATURN_CD_TRANSFER_SECTORS, .partition = partition, .first = first, .count = count,
            .delete_on_finish = command == CD_GET_DELETE
        };
        status_report(cd, CD_STATUS_TRANSFER);
        cd->interrupt |= CD_DRDY;
    }
}

static bool directory_index(const SaturnCdBlock *cd, uint32_t id, unsigned *index)
{
    if (!cd->directory_valid)
        return false;
    if (id < 2) {
        *index = id;
        return true;
    }
    if (id < cd->directory_first || id - cd->directory_first >= cd->directory_count)
        return false;
    *index = 2 + id - cd->directory_first;
    return true;
}

static void finish_directory(SaturnCdBlock *cd)
{
    cd->directory_deadline = 0;
    cd->directory_valid = cd->source->read_directory(cd->source->user,
        cd->directory_root ? NULL : &cd->next_directory, cd->next_directory_first,
        cd->directory, &cd->directory_count, &cd->directory_more);
    cd->directory_first = cd->next_directory_first;
    cd->status = cd->directory_valid ? CD_STATUS_PAUSE : CD_STATUS_ERROR;
    if (cd->directory_valid)
        cd->fad = cd->directory[0].fad;
    cd->interrupt |= CD_EFLS;
}

static void filesystem_command(SaturnCdBlock *cd, unsigned command, uint64_t clocks)
{
    const unsigned partition = cd->command[2] >> 8;
    const uint32_t id = ((uint32_t)(cd->command[2] & 0xff) << 16) | cd->command[3];
    unsigned index = 0;
    const bool indexed = directory_index(cd, id, &index);
    const bool all = id == 0xffffff;
    if (!cd->source) {
        reject(cd);
        return;
    }
    if (cd->directory_deadline || cd->auth_deadline) {
        status_report(cd, CD_STATUS_WAIT);
        return;
    }
    switch (command) {
    case CD_CHANGE_DIRECTORY:
    case CD_READ_DIRECTORY: {
        const bool change = command == CD_CHANGE_DIRECTORY;
        const bool root = change && all;
        if (!cd->source->read_directory || partition >= SATURN_CD_SELECTORS ||
            (!root && (change ? !indexed || !(cd->directory[index].attributes & SATURN_DISC_DIRECTORY) :
                                !cd->directory_valid))) {
            reject(cd);
            break;
        }
        if (cd->transfer.kind != SATURN_CD_TRANSFER_IDLE) {
            status_report(cd, CD_STATUS_WAIT);
            break;
        }
        cd->directory_root = root;
        cd->next_directory = cd->directory[change ? index : 0];
        cd->next_directory_first = change || id < 2 ? 2 : id;
        cd->playing = cd->reading_file = false;
        cd->drive_deadline = 0;
        cd->audio_byte = cd->audio_count = 0;
        cd->interrupt &= (uint16_t)~CD_EFLS;
#ifdef SATURNLLR_DIRECT_DISC
        finish_directory(cd);
#else
        cd->directory_deadline = clocks + cd_delay(cd, CD_DIRECTORY_CLOCKS);
        cd->status = CD_STATUS_SEEK;
#endif
        break;
    }
    case CD_FILE_SCOPE:
        if (!cd->directory_valid)
            reject(cd);
        else
            results(cd, 0, cd->directory_count, (cd->directory_more ? 0 : 0x100) | (cd->directory_first >> 16),
                    cd->directory_first);
        break;
    case CD_FILE_INFO:
        if (cd->transfer.kind != SATURN_CD_TRANSFER_IDLE) {
            status_report(cd, CD_STATUS_WAIT);
        } else if (!indexed && !(all && cd->directory_valid && cd->directory_count)) {
            reject(cd);
        } else {
            cd->transfer = (SaturnCdTransfer){
                .kind = SATURN_CD_TRANSFER_FILE_INFO,
                .first = all ? 2 : index, .count = all ? cd->directory_count : 1
            };
            results(cd, 0, cd->transfer.count * CD_FILE_INFO_WORDS, 0, 0);
            cd->response[0] |= CD_STATUS_TRANSFER << 8;
            cd->interrupt |= CD_DRDY;
        }
        break;
    case CD_READ_FILE: {
        if (partition >= SATURN_CD_SELECTORS || !indexed) {
            reject(cd);
            break;
        }
        if (cd->transfer.kind != SATURN_CD_TRANSFER_IDLE) {
            status_report(cd, CD_STATUS_WAIT);
            break;
        }
        const SaturnDiscFileInfo *file = &cd->directory[index];
        const unsigned offset = (unsigned)(cd->command[0] & 0xff) << 16 | cd->command[1];
        const unsigned sectors = (unsigned)(((uint64_t)file->size + 2047) / 2048);
        if (offset >= sectors || file->unit || file->gap ||
            file->fad >= cd->source->layout.leadout_fad ||
            sectors > cd->source->layout.leadout_fad - file->fad) {
            reject(cd);
            break;
        }
        delete_sectors(cd, partition, 0, cd->partitions[partition].count);
        cd->data_connection = partition;
        cd->play_start = cd->fad = file->fad + offset;
        cd->play_end = file->fad + sectors;
        cd->filters[partition] = (SaturnCdFilter){
            .fad = cd->play_start, .range = sectors - offset, .mode = 0x41, .match = (uint8_t)partition,
            .mismatch = CD_DISCONNECTED, .file = file->number
        };
        cd->repeats = cd->sector_remainder = cd->audio_byte = cd->audio_count = 0;
        cd->playing = cd->reading_file = true;
        cd->status = CD_STATUS_SEEK;
        queue_seek(cd, clocks);
        cd->interrupt &= (uint16_t)~(CD_EFLS | CD_PEND);
        break;
    }
    }
}

void saturn_cd_advance(SaturnCdBlock *cd, uint64_t clocks)
{
    service_drive(cd, clocks);
    if (cd->auth_deadline && clocks >= cd->auth_deadline)
        authenticate(cd);
    if (cd->directory_deadline && clocks >= cd->directory_deadline)
        finish_directory(cd);
    if (clocks >= cd->report_deadline) {
        cd->report_deadline = clocks + cd_delay(cd, CD_REPORT_INTERVAL);
        if (cd->response_read && !cd->command_deadline)
            status_report(cd, CD_STATUS_PERIODIC);
        cd->interrupt |= CD_SCDQ;
    }
    if (!cd->command_deadline || clocks < cd->command_deadline)
        return;
    cd->command_deadline = 0;
    cd->response_read = false;
    const SaturnDiscLayout *disc = cd->source ? &cd->source->layout : NULL;
    status_report(cd, 0);
    const unsigned command = cd->command[0] >> 8;
    switch (command) {
    case CD_HARDWARE:
        results(cd, 0, 2, 0, cd->initialized ? 0x0600 : 0xff00);
        break;
    case CD_TOC:
        if (!disc) {
            reject(cd);
        } else if (cd->transfer.kind != SATURN_CD_TRANSFER_IDLE) {
            status_report(cd, CD_STATUS_WAIT);
        } else {
            cd->transfer = (SaturnCdTransfer){.kind = SATURN_CD_TRANSFER_TOC};
            results(cd, 0, CD_TOC_WORDS, 0, 0);
            cd->response[0] |= CD_STATUS_TRANSFER << 8;
            cd->interrupt |= CD_DRDY;
        }
        break;
    case CD_SESSION: {
        const unsigned session = cd->command[0] & 255;
        if (disc && session <= 1) {
            const uint32_t position = session ? disc->start_fad[0] - SATURN_CD_FAD_OFFSET : disc->leadout_fad;
            results(cd, 0, 0, 0x0100 | position >> 16, position);
        } else {
            results(cd, 0, 0, 0xffff, 0xffff);
        }
        break;
    }
    case CD_INIT:
        cd->initialized = true;
        cd->drive_fixed_speed = (cd->command[0] & 0x10) != 0;
        cd->audio_byte = cd->audio_count = 0;
        if (cd->command[0] & 1) {
            reset_selectors(cd);
            cd->playing = cd->reading_file = cd->directory_valid = false;
            cd->drive_deadline = cd->auth_deadline = cd->directory_deadline = 0;
            cd->status = disc ? CD_STATUS_PAUSE : CD_STATUS_NODISC;
            cd->sector_format = cd->put_format = 0;
            cd->interrupt |= CD_ESEL | CD_EHST | CD_ECPY | CD_EFLS;
        }
        break;
    case CD_END_TRANSFER:
        end_transfer(cd);
        break;
    case CD_PLAY:
    case CD_SEEK:
        drive_command(cd, clocks, command == CD_PLAY);
        break;
    case CD_SET_DEV_CONN:
    case CD_GET_DEV_CONN:
    case CD_GET_LAST_DST:
    case CD_SET_RANGE:
    case CD_GET_RANGE:
    case CD_SET_SUBHEADER:
    case CD_GET_SUBHEADER:
    case CD_SET_FILTER_MODE:
    case CD_GET_FILTER_MODE:
    case CD_SET_FILTER_CONN:
    case CD_GET_FILTER_CONN:
    case CD_RESET_SEL:
        selector_command(cd, command);
        break;
    case CD_GET_BUFSIZE:
        results(cd, 0, cd->free_count, SATURN_CD_SELECTORS << 8, SATURN_CD_BUFFERS);
        break;
    case CD_SET_LENGTH: {
        const unsigned get = cd->command[0] & 0xff, put = cd->command[1] >> 8;
        if ((get >= 4 && get != 0xff) || (put >= 4 && put != 0xff)) {
            reject(cd);
        } else if (cd->transfer.kind != SATURN_CD_TRANSFER_IDLE) {
            status_report(cd, CD_STATUS_WAIT);
        } else {
            if (get != 0xff)
                cd->sector_format = get;
            if (put != 0xff)
                cd->put_format = put;
            cd->interrupt |= CD_ESEL;
        }
        break;
    }
    case CD_GET_SIZE:
        results(cd, cd->actual_words >> 16, cd->actual_words, 0, 0);
        break;
    case CD_GET_SECNUM:
    case CD_CALCULATE_SIZE:
    case CD_GET_SECTORS:
    case CD_DELETE_SECTORS:
    case CD_GET_DELETE:
        sector_command(cd, command);
        break;
    case CD_AUTH:
        if (!disc || (cd->command[2] >> 8) >= SATURN_CD_SELECTORS) {
            reject(cd);
        } else {
            cd->auth_type = 0xff;
            cd->interrupt &= (uint16_t)~CD_EFLS;
#ifdef SATURNLLR_DIRECT_DISC
            authenticate(cd);
#else
            cd->auth_deadline = clocks + cd_delay(cd, CD_AUTH_CLOCKS);
#endif
        }
        break;
    case CD_GET_AUTH:
        if (cd->auth_deadline)
            reject(cd);
        else
            results(cd, 0, cd->auth_type, 0, 0);
        break;
    case CD_CHANGE_DIRECTORY:
    case CD_READ_DIRECTORY:
    case CD_FILE_SCOPE:
    case CD_FILE_INFO:
    case CD_READ_FILE:
        filesystem_command(cd, command, clocks);
        break;
    case CD_ABORT_FILE:
        if (cd->reading_file || cd->auth_deadline || cd->directory_deadline) {
            cd->status = disc ? CD_STATUS_PAUSE : CD_STATUS_NODISC;
            if (cd->reading_file)
                cd->drive_deadline = 0;
        }
        if (cd->reading_file)
            cd->playing = cd->reading_file = false;
        cd->auth_deadline = cd->directory_deadline = 0;
        cd->interrupt |= CD_EFLS;
        break;
    case CD_GET_COPY_ERROR:
        results(cd, 0, 0, 0, 0);
        break;
    default:
        break;
    }
    cd->interrupt |= CD_CMOK;
    if (cd->command_sink)
        cd->command_sink(cd->command_user, clocks, cd->command, cd->response, cd->interrupt);
}
