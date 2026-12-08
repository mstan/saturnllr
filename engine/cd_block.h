#ifndef SATURNLLR_CD_BLOCK_H
#define SATURNLLR_CD_BLOCK_H

#include "saturnllr/disc_layout.h"

enum { SATURN_CD_SELECTORS = 24, SATURN_CD_BUFFERS = 200, SATURN_CD_AUDIO_SECTORS = 2 };

typedef struct {
    uint32_t fad, range;
    uint8_t mode, match, mismatch, file, channel, submode, submode_mask, coding, coding_mask;
} SaturnCdFilter;

typedef struct {
    unsigned count;
    uint8_t slots[SATURN_CD_BUFFERS];
} SaturnCdPartition;

typedef struct {
    uint32_t fad;
#ifdef SATURNLLR_DIRECT_DISC
    const uint8_t *raw;
#else
    uint8_t raw[SATURN_CD_RAW_BYTES];
#endif
} SaturnCdSector;

typedef enum {
    SATURN_CD_TRANSFER_IDLE, SATURN_CD_TRANSFER_TOC, SATURN_CD_TRANSFER_SECTORS, SATURN_CD_TRANSFER_FILE_INFO
} SaturnCdTransferKind;

typedef struct {
    SaturnCdTransferKind kind;
    unsigned word, sector, byte, partition, first, count;
    bool delete_on_finish;
} SaturnCdTransfer;

typedef struct {
    const SaturnDiscSource *source;
    SaturnCdCommandSink command_sink;
    void *command_user;
    uint16_t command[4], response[4], interrupt, mask;
    uint64_t command_deadline, report_deadline, drive_deadline, auth_deadline;
    uint64_t directory_deadline;
    struct SaturnProfiler *profile;
    uint32_t fad, play_start, play_end;
    unsigned actual_words;
    unsigned data_connection, last_partition, status, repeats, sector_format, put_format, auth_type;
    unsigned sector_remainder, audio_head, audio_count, audio_byte;
    unsigned clock_hz;
    bool playing, drive_fixed_speed, initialized, response_read;
    bool reading_file, directory_valid, directory_more, directory_root;
    unsigned directory_count, directory_first, next_directory_first;
    SaturnDiscFileInfo directory[SATURN_DISC_DIRECTORY_WINDOW], next_directory;
    SaturnCdFilter filters[SATURN_CD_SELECTORS];
    SaturnCdPartition partitions[SATURN_CD_SELECTORS];
    SaturnCdSector sectors[SATURN_CD_BUFFERS];
    uint8_t free_slots[SATURN_CD_BUFFERS];
#ifdef SATURNLLR_DIRECT_DISC
    const uint8_t *audio[SATURN_CD_AUDIO_SECTORS];
    uint32_t audio_fad[SATURN_CD_AUDIO_SECTORS]; /* The FAD each audio slot views, to view it again after a state file. */
#else
    uint8_t audio[SATURN_CD_AUDIO_SECTORS][SATURN_CD_RAW_BYTES];
#endif
    unsigned free_count;
    SaturnCdTransfer transfer;
} SaturnCdBlock;

void saturn_cd_reset(SaturnCdBlock *cd, const SaturnDiscSource *source);
#ifdef SATURNLLR_DIRECT_BOOT
void saturn_cd_boot_ready(SaturnCdBlock *cd);
#endif
bool saturn_cd_read(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t *value);
bool saturn_cd_write(SaturnCdBlock *cd, uint32_t address, unsigned size, uint32_t value,
                     uint64_t clocks);
void saturn_cd_advance(SaturnCdBlock *cd, uint64_t clocks);
uint64_t saturn_cd_drive_event(const SaturnCdBlock *cd);
void saturn_cd_set_clock(SaturnCdBlock *cd, uint64_t clocks, unsigned clock_hz);
void saturn_cd_audio_sample(SaturnCdBlock *cd, int16_t stereo[2]);

#endif
