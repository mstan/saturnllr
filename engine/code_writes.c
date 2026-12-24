#include "code_writes.h"

static bool same_store(const SaturnCodeWrite *a, const SaturnCodeWrite *b)
{
    return a->address == b->address && a->before == b->before && a->after == b->after && a->pc == b->pc &&
           a->writer == b->writer && a->pc_state == b->pc_state && a->effect == b->effect;
}

static bool quiet_writer_full(SaturnCodeWrites *writes, const SaturnCodeWrite *store)
{
    unsigned slot = (store->pc >> 1 ^ store->pc >> 9 ^ (unsigned)store->writer * 67) % SATURN_CODE_QUIET_WRITERS;
    for (unsigned i = 0; i < SATURN_CODE_QUIET_WRITERS; ++i, slot = (slot + 1) % SATURN_CODE_QUIET_WRITERS) {
        if (writes->quiet[slot].words && (writes->quiet[slot].pc != store->pc || writes->quiet[slot].writer != store->writer ||
                                          writes->quiet[slot].pc_state != store->pc_state))
            continue;
        if (writes->quiet[slot].words == SATURN_CODE_QUIET_WORDS)
            return true;
        writes->quiet[slot].pc = store->pc;
        writes->quiet[slot].writer = (uint8_t)store->writer;
        writes->quiet[slot].pc_state = (uint8_t)store->pc_state;
        ++writes->quiet[slot].words;
        return false;
    }
    return true;
}

void saturn_code_writes_add(SaturnCodeWrites *writes, const SaturnCodeWrite *store)
{
    uint64_t key = (uint64_t)store->address << 32 | store->pc;
    key ^= (uint64_t)store->after << 40 ^ (uint64_t)store->before << 12 ^ (uint64_t)store->writer << 60 ^ (uint64_t)store->effect << 57;
    key = (key ^ key >> 33) * UINT64_C(0xff51afd7ed558ccd);
    unsigned slot = (unsigned)(key >> 40) % SATURN_CODE_WRITE_SLOTS;
    while (writes->slots[slot]) {
        SaturnCodeWrite *row = &writes->rows[writes->slots[slot] - 1];
        if (same_store(row, store)) {
            row->hits += store->hits;
            row->last_field = store->last_field;
            return;
        }
        slot = (slot + 1) % SATURN_CODE_WRITE_SLOTS;
    }
    const bool quiet = store->before == store->after;
    if (writes->count == SATURN_CODE_WRITE_ROWS || (quiet && quiet_writer_full(writes, store))) {
        *(quiet ? &writes->quiet_lost : &writes->lost) += store->hits;
        return;
    }
    writes->rows[writes->count++] = *store;
    writes->slots[slot] = (uint16_t)writes->count;
}
