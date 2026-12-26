#include "native_misses.h"

#include <stdlib.h>
#include <string.h>

static bool same_arrival(const SaturnNativeMiss *a, const SaturnNativeMiss *b)
{
    return a->target_pc == b->target_pc && a->source_pc == b->source_pc && a->reason == b->reason &&
           a->entry == b->entry && a->cpu == b->cpu && a->interpreted == b->interpreted;
}

/* The slot of this arrival's row, or the empty one where it belongs. */
static uint32_t *find_slot(const SaturnNativeMisses *misses, const SaturnNativeMiss *arrival)
{
    uint64_t key = (uint64_t)arrival->target_pc << 32 | arrival->source_pc;
    key ^= (uint64_t)arrival->reason << 28 ^ (uint64_t)arrival->entry << 24 ^ (uint64_t)arrival->cpu << 23 ^
           (uint64_t)arrival->interpreted << 22;
    key = (key ^ key >> 33) * UINT64_C(0xff51afd7ed558ccd);
    const size_t slots = 2 * misses->room;
    size_t slot = (size_t)(key >> 32) % slots;
    while (misses->slots[slot] && !same_arrival(&misses->rows[misses->slots[slot] - 1], arrival))
        slot = (slot + 1) % slots;
    return &misses->slots[slot];
}

static bool make_room(SaturnNativeMisses *misses)
{
    if (misses->room == SATURN_NATIVE_MISS_ROWS)
        return false;
    const size_t room = misses->room ? 2 * misses->room : SATURN_NATIVE_MISS_FIRST_ROWS;
    SaturnNativeMiss *rows = malloc(room * sizeof(*rows));
    uint32_t *slots = calloc(2 * room, sizeof(*slots));
    if (!rows || !slots) {
        free(rows);
        free(slots);
        return false;
    }
    if (misses->count)
        memcpy(rows, misses->rows, misses->count * sizeof(*rows));
    free(misses->rows);
    free(misses->slots);
    misses->rows = rows;
    misses->slots = slots;
    misses->room = room;
    for (size_t i = 0; i < misses->count; ++i)
        *find_slot(misses, &rows[i]) = (uint32_t)i + 1;
    return true;
}

size_t saturn_native_misses_add(SaturnNativeMisses *misses, const SaturnNativeMiss *arrival, const uint8_t *code)
{
    uint32_t *slot = misses->room ? find_slot(misses, arrival) : NULL;
    if (slot && *slot) {
        SaturnNativeMiss *row = &misses->rows[*slot - 1];
        ++row->hits;
        row->last_field = arrival->last_field;
        return *slot - 1;
    }
    if (misses->count == misses->room) {
        if (!make_room(misses)) {
            ++misses->lost;
            return SIZE_MAX;
        }
        slot = find_slot(misses, arrival);
    }
    SaturnNativeMiss *row = &misses->rows[misses->count++];
    *row = *arrival;
    row->hits = 1;
    row->instructions = 0;
    row->has_code = code != NULL;
    if (code)
        memcpy(row->code, code, sizeof(row->code));
    *slot = (uint32_t)misses->count;
    return misses->count - 1;
}

void saturn_native_misses_clear(SaturnNativeMisses *misses)
{
    if (misses->room)
        memset(misses->slots, 0, 2 * misses->room * sizeof(*misses->slots));
    misses->count = 0;
    misses->lost = 0;
}

void saturn_native_misses_free(SaturnNativeMisses *misses)
{
    free(misses->rows);
    free(misses->slots);
    *misses = (SaturnNativeMisses){0};
}
