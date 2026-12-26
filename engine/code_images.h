#ifndef SATURNLLR_CODE_IMAGES_H
#define SATURNLLR_CODE_IMAGES_H

#include "code_writes.h"

#include <stdio.h>

/* Preparation records every distinct program that runs in a declared work-RAM window.
   An image is identified by the words it executed: while they all stand in memory it is
   the same program, whatever happens to its data. Writes are watched on those words only,
   so nothing here depends on when, how often or by which device a window is loaded.
   A program that patches itself keeps every value such a word held while it ran, and every
   distinct store to its executed words with the writer. */
enum {
    SATURN_CODE_WINDOWS = 64, SATURN_CODE_IMAGES = 256,
    /* A program that changes at most this many of its executed words, and at most one in
       sixteen, patches itself. More is another program. */
    SATURN_CODE_PATCHED_WORDS = 64,
    /* Stores kept until the program runs on, which tells a patch from a load. */
    SATURN_CODE_PENDING_STORES = 256, SATURN_CODE_HELD_VALUES = 1024
};

typedef struct {
    uint32_t source, target;
    uint16_t word;
    uint8_t kind;
} SaturnExecutionTarget;

typedef struct {
    uint16_t value, last;  /* The value held longest so far, and the one last seen. */
    uint16_t longest, run; /* For how many samples. */
} SaturnCodeWord;

typedef struct {
    unsigned window;
    uint64_t first_field, last_field;
    unsigned samples;
    size_t executed_words, patched_words;
    uint8_t *executed, *patched; /* One bit per window word. */
    uint8_t *changed;            /* The words that changed while they had not been executed. */
    SaturnCodeWord *words;
    SaturnExecutionTarget *targets;
    size_t target_count, target_slots;
    struct { uint32_t word; uint16_t value; } *held; /* The values of patched words while this program ran. */
    size_t held_count;
    bool held_lost;
    SaturnCodeWrites *writes;
} SaturnCodeImage;

typedef struct {
    uint32_t base, size;
    unsigned bank;
    SaturnCodeImage *current;
    bool changed, active; /* An executed word was written; the window ran in this field. */
    SaturnCodeWrite *pending; /* Stores to executed words since the window last ran. */
    size_t pending_count;
    uint64_t pending_lost, pending_quiet_lost;
    uint8_t *touched; /* Other words that changed since then, within [first, last). */
    size_t touched_first, touched_last;
} SaturnCodeWindow;

typedef struct {
    const uint8_t *ram[2];
    SaturnCodeWindow windows[SATURN_CODE_WINDOWS];
    unsigned window_count, image_count;
    SaturnCodeImage *images[SATURN_CODE_IMAGES]; /* In order of first execution. */
    uint64_t pages[2][256];                      /* The windows on each 4 KiB page. */
    uint8_t guard[2][1024 * 1024 / 16];          /* Executed words of the current images. */
    uint64_t field, stale_fetches;
    bool failed; /* Out of images or memory: the record is incomplete. */
} SaturnCodeImages;

void saturn_code_images_free(SaturnCodeImages *images);
bool saturn_code_images_window(SaturnCodeImages *images, uint32_t base, size_t size,
                               const uint8_t *low_ram, const uint8_t *high_ram);
void saturn_code_images_execute(SaturnCodeImages *images, unsigned bank, uint32_t offset, uint16_t word);
void saturn_code_images_transfer(SaturnCodeImages *images, SaturnExecutionTarget edge, bool executed_source);
/* Before a store to a word some current image executed. */
void saturn_code_images_written(SaturnCodeImages *images, unsigned bank, uint32_t offset, const SaturnCodeWrite *store);
/* Before a change of any other word in a window. */
void saturn_code_images_touched(SaturnCodeImages *images, unsigned bank, uint32_t offset);
/* Sample the windows that ran in the field that just ended. */
void saturn_code_images_field(SaturnCodeImages *images, uint64_t field);
/* The image's bytes, big-endian, and its own execution evidence. */
bool saturn_code_image_write(const SaturnCodeImages *images, unsigned index, FILE *bytes, FILE *map);

/* Before a store of size bytes, most significant first in value. by names the writer. */
static inline void saturn_code_images_store(SaturnCodeImages *images, unsigned bank, uint32_t offset,
                                            unsigned size, uint32_t value, const SaturnCodeWrite *by)
{
    if (!images->window_count)
        return;
    for (uint32_t at = offset & ~1u; at < offset + size; at += 2) {
        if (!images->pages[bank][at >> 12])
            continue;
        const uint8_t *ram = images->ram[bank] + at;
        uint8_t bytes[2] = {ram[0], ram[1]};
        for (unsigned i = 0; i < 2; ++i)
            if (at + i - offset < size)
                bytes[i] = (uint8_t)(value >> (8 * (size - (at + i - offset) - 1)));
        if (!(images->guard[bank][at >> 4] >> ((at >> 1) & 7) & 1)) {
            if (bytes[0] != ram[0] || bytes[1] != ram[1])
                saturn_code_images_touched(images, bank, at);
            continue;
        }
        SaturnCodeWrite store = *by;
        store.address = (bank ? 0x06000000u : 0x00200000u) + at;
        store.before = (uint16_t)((uint16_t)ram[0] << 8 | ram[1]);
        store.after = (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
        store.effect = store.before == store.after ? SATURN_CODE_STORE_SAME : SATURN_CODE_STORE_UNBOUND;
        store.first_field = store.last_field = images->field;
        store.hits = 1;
        saturn_code_images_written(images, bank, at, &store);
    }
}

#endif
