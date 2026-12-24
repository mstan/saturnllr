#include "function_images.h"

#include <stdlib.h>
#include <string.h>

enum { UNBOUND, IMMUTABLE, RETIRED };

static unsigned wram_bank(uint32_t base, uint32_t size)
{
    if (base >= 0x00200000 && size <= 0x100000 && base - 0x00200000 <= 0x100000 - size)
        return 0;
    if (base >= 0x06000000 && size <= 0x100000 && base - 0x06000000 <= 0x100000 - size)
        return 1;
    return 2;
}

/* The range holding the byte at offset, or the first one after it. */
static size_t range_at(const Sh2FunctionCode *unit, uint32_t offset)
{
    size_t first = 0, last = unit->code_count;
    while (first < last) {
        const size_t mid = first + (last - first) / 2;
        if (unit->code[mid].offset + unit->code[mid].size <= offset)
            first = mid + 1;
        else
            last = mid;
    }
    return first;
}

static bool code_at(const Sh2FunctionCode *unit, uint32_t offset, size_t size)
{
    const size_t range = range_at(unit, offset);
    return range < unit->code_count && unit->code[range].offset < offset + size;
}

/* Live words belong to code in work RAM. The firmware ROM's cannot change. */
static bool live_words_valid(const Sh2FunctionCode *unit)
{
    if (unit->live_count && (!unit->live || wram_bank(unit->base, unit->size) == 2))
        return false;
    for (size_t i = 0; i < unit->live_count; ++i) {
        const Sh2FunctionLiveWord *live = &unit->live[i];
        if ((live->offset & 1) || (i && live[-1].offset >= live->offset) || live->offset >= unit->size ||
            !code_at(unit, live->offset, 2) || !live->values || !live->value_count ||
            (live->mask != 0xffff && live->mask != 0xff00 && live->mask != 0x00ff))
            return false;
        for (unsigned j = 1; j < live->value_count; ++j)
            if ((live->values[j] ^ live->values[0]) & ~live->mask)
                return false;
    }
    return true;
}

static void add_fixed(SaturnFunctionProof *proof, uint32_t first, uint32_t last)
{
    if (first < last)
        proof->fixed[proof->fixed_count++] = (Sh2FunctionCodeRange){first, last - first};
}

/* Split the code around its live bytes. What is left never changes while the module is bound. */
static bool split_code(SaturnFunctionProof *proof, const Sh2FunctionCode *unit)
{
    proof->bytes = malloc(unit->size);
    proof->fixed = malloc((unit->code_count + unit->live_count) * sizeof(*proof->fixed));
    if (!proof->bytes || !proof->fixed)
        return false;
    size_t live = 0;
    for (size_t i = 0; i < unit->code_count; ++i) {
        uint32_t at = unit->code[i].offset;
        const uint32_t end = at + unit->code[i].size;
        for (; live < unit->live_count && unit->live[live].offset < end; ++live) {
            const Sh2FunctionLiveWord *word = &unit->live[live];
            add_fixed(proof, at, word->offset + (word->mask == 0x00ff));
            at = word->offset + (word->mask == 0xff00 ? 1 : 2);
        }
        add_fixed(proof, at, end);
    }
    return true;
}

bool saturn_function_images_set(SaturnFunctionImages *images, const Sh2FunctionCode *const *code, size_t count)
{
    if (!code || !count)
        return false;
    for (size_t i = 0; i < count; ++i) {
        const Sh2FunctionCode *unit = code[i];
        if (!unit || !unit->size || !unit->index || !unit->index_words || !unit->code || !unit->code_count ||
            ((unit->base | unit->size | unit->first_entry) & 1) ||
            (unit->alias_mask != 0 && unit->alias_mask != 0x20000000) ||
            ((unit->base || unit->size != SATURN_BIOS_SIZE) && wram_bank(unit->base, unit->size) == 2) ||
            unit->first_entry - unit->base >= unit->size ||
            unit->index_words > (unit->size - (unit->first_entry - unit->base)) / 2)
            return false;
        uint32_t end = 0;
        for (size_t j = 0; j < unit->code_count; ++j) {
            const Sh2FunctionCodeRange range = unit->code[j];
            if (!range.size || ((range.offset | range.size) & 1) ||
                range.offset < end || range.offset > unit->size || range.size > unit->size - range.offset)
                return false;
            end = range.offset + range.size;
        }
        if (!live_words_valid(unit))
            return false;
    }
    SaturnFunctionImages next = {.code = code, .count = count, .binding = calloc(count, sizeof(*next.binding)),
                                 .writes = calloc(count, sizeof(*next.writes)),
                                 .stores = calloc(1, sizeof(*next.stores)),
                                 .proofs = calloc(count, sizeof(*next.proofs))};
    bool allocated = next.binding && next.writes && next.stores && next.proofs;
    for (size_t i = 0; allocated && i < count; ++i)
        allocated = wram_bank(code[i]->base, code[i]->size) == 2 || split_code(&next.proofs[i], code[i]);
    if (!allocated) {
        saturn_function_images_free(&next);
        return false;
    }
    saturn_function_images_free(images);
    *images = next;
    return true;
}

bool saturn_function_handoffs_set(SaturnFunctionImages *images, const SaturnFunctionHandoff *handoffs, size_t count)
{
    if (count && !handoffs)
        return false;
    for (size_t i = 0; i < count; ++i) {
        const SaturnFunctionHandoff *handoff = &handoffs[i];
        size_t found = 0;
        while (found < images->count && images->code[found] != handoff->from)
            ++found;
        if (found == images->count || !handoff->from->base || ((handoff->source | handoff->destination) & 1) ||
            (handoff->restart && (handoff->destination & 0x07ffffff) >= SATURN_BIOS_SIZE) ||
            (handoff->source & ~handoff->from->alias_mask) - handoff->from->base >= handoff->from->size)
            return false;
        if (handoff->reload_size &&
            (handoff->restart || wram_bank(handoff->reload_base, handoff->reload_size) == 2 ||
             (handoff->from->base < handoff->reload_base + handoff->reload_size &&
              handoff->reload_base < handoff->from->base + handoff->from->size)))
            return false;
    }
    images->handoffs = handoffs;
    images->handoff_count = count;
    return true;
}

void saturn_function_images_reset(SaturnFunctionImages *images)
{
    for (size_t i = 0; i < images->count; ++i) {
        images->binding[i] = UNBOUND;
        images->proofs[i].written = false;
        images->proofs[i].watched = 0;
    }
    memset(images->wram, 0, sizeof(images->wram));
}

void saturn_function_images_power_on(SaturnFunctionImages *images)
{
    saturn_function_images_reset(images);
    if (images->count) {
        memset(images->writes, 0, images->count * sizeof(*images->writes));
        memset(images->stores, 0, sizeof(*images->stores));
    }
}

void saturn_function_images_free(SaturnFunctionImages *images)
{
    for (size_t i = 0; images->proofs && i < images->count; ++i) {
        free(images->proofs[i].bytes);
        free(images->proofs[i].fixed);
    }
    free(images->stores);
    free(images->proofs);
    free(images->binding);
    free(images->writes);
    memset(images, 0, sizeof(*images));
}

static void mark_code(SaturnFunctionImages *images, unsigned bank, const Sh2FunctionCode *unit)
{
    const uint32_t offset = unit->base & (SATURN_FUNCTION_WRAM_BYTES - 1);
    for (size_t i = 0; i < unit->code_count; ++i) {
        const Sh2FunctionCodeRange range = unit->code[i];
        const uint32_t start = offset + range.offset;
        for (uint32_t at = start; at < start + range.size; at += 2)
            images->wram[bank][at >> 4] |= (uint8_t)(1u << ((at >> 1) & 7));
    }
}

static void rebuild_code_guard(SaturnFunctionImages *images)
{
    memset(images->wram, 0, sizeof(images->wram));
    for (size_t i = 0; i < images->count; ++i) {
        const Sh2FunctionCode *unit = images->code[i];
        const unsigned bank = wram_bank(unit->base, unit->size);
        if (bank < 2 && (images->binding[i] == IMMUTABLE || images->proofs[i].watched))
            mark_code(images, bank, unit);
    }
}

bool saturn_function_images_owns(const SaturnFunctionImages *images, size_t module,
                                 unsigned bank, uint32_t offset, size_t size)
{
    if (module == SATURN_NO_FUNCTION_MODULE)
        return false;
    const Sh2FunctionCode *unit = images->code[module];
    if (wram_bank(unit->base, unit->size) != bank)
        return false;
    const uint32_t base = unit->base & (SATURN_FUNCTION_WRAM_BYTES - 1);
    if (offset < base) {
        if (offset + size <= base)
            return false;
        size -= base - offset;
        offset = base;
    }
    return code_at(unit, offset - base, size);
}

bool saturn_function_images_contains(const SaturnFunctionImages *images, size_t module, uint32_t pc)
{
    if (module == SATURN_NO_FUNCTION_MODULE)
        return false;
    const Sh2FunctionCode *unit = images->code[module];
    return (pc & ~unit->alias_mask) - unit->base < unit->size;
}

bool saturn_function_images_compiled(const SaturnFunctionImages *images, uint32_t pc)
{
    for (size_t i = 0; i < images->count; ++i)
        if (images->binding[i] == IMMUTABLE && saturn_function_images_contains(images, i, pc) &&
            code_at(images->code[i], (pc & ~images->code[i]->alias_mask) - images->code[i]->base, 2))
            return true;
    return false;
}

static uint16_t word_of(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] << 8 | bytes[1]);
}

/* The aligned word at `at` once the store is done. */
static uint16_t word_after(const uint8_t *ram, uint32_t at, uint32_t offset, size_t size, const uint8_t *input)
{
    uint8_t bytes[2] = {ram[at], ram[at + 1]};
    for (unsigned i = 0; i < 2; ++i)
        if (at + i - offset < size)
            bytes[i] = input[at + i - offset];
    return word_of(bytes);
}

/* What a change of one word means to a module. */
static SaturnCodeStore word_effect(const Sh2FunctionCode *unit, uint32_t at, uint16_t after)
{
    const uint32_t word = at - (unit->base & (SATURN_FUNCTION_WRAM_BYTES - 1));
    if (word >= unit->size || !code_at(unit, word, 2))
        return SATURN_CODE_STORE_SAME;
    const Sh2FunctionLiveWord *live = sh2_function_live_at(unit, word);
    return live && sh2_function_live_allows(live, after) ? SATURN_CODE_STORE_LIVE : SATURN_CODE_STORE_BREAK;
}

bool saturn_function_images_breaks(const SaturnFunctionImages *images, size_t module, unsigned bank, uint32_t offset,
                                   size_t size, const uint8_t *ram, const uint8_t *input)
{
    if (!saturn_function_images_owns(images, module, bank, offset, size))
        return false;
    for (uint32_t at = offset & ~1u; at < offset + size; at += 2) {
        const uint16_t after = word_after(ram, at, offset, size, input);
        if (after != word_of(ram + at) && word_effect(images->code[module], at, after) == SATURN_CODE_STORE_BREAK)
            return true;
    }
    return false;
}

bool saturn_function_images_store(SaturnFunctionImages *images, unsigned bank, uint32_t offset, size_t size,
                                  const uint8_t *ram, const uint8_t *input, const SaturnNativeWrite *write,
                                  const size_t executing[2])
{
    if (bank >= 2 || !size || offset >= SATURN_FUNCTION_WRAM_BYTES || size > SATURN_FUNCTION_WRAM_BYTES - offset)
        return false;
    bool rebuild = false, changed = false;
    for (uint32_t at = offset & ~1u; at < offset + size; at += 2) {
        if (!saturn_function_code_word(images, bank, at))
            continue;
        SaturnCodeWrite store = {.address = (bank ? 0x06000000u : 0x00200000u) + at, .before = word_of(ram + at),
                                 .after = word_after(ram, at, offset, size, input), .writer = write->writer,
                                 .pc_state = write->pc_state, .pc = write->pc, .first_field = write->first_field,
                                 .last_field = write->first_field, .hits = 1};
        if (store.before != store.after) {
            store.effect = SATURN_CODE_STORE_UNBOUND;
            for (size_t i = 0; i < images->count; ++i) {
                const Sh2FunctionCode *unit = images->code[i];
                const bool bound = images->binding[i] == IMMUTABLE;
                if ((!bound && !images->proofs[i].watched) || wram_bank(unit->base, unit->size) != bank)
                    continue;
                const SaturnCodeStore effect = word_effect(unit, at, store.after);
                if (effect == SATURN_CODE_STORE_SAME)
                    continue;
                if (!bound)
                    rebuild |= !--images->proofs[i].watched;
                else if (effect == SATURN_CODE_STORE_BREAK)
                    store.effect = effect;
                else {
                    ++images->writes[i].live;
                    if (store.effect != SATURN_CODE_STORE_BREAK)
                        store.effect = effect;
                }
            }
        }
        saturn_code_writes_add(images->stores, &store);
    }
    for (size_t i = 0; i < images->count; ++i) {
        if (images->binding[i] != IMMUTABLE || !saturn_function_images_breaks(images, i, bank, offset, size, ram, input))
            continue;
        SaturnNativeWrite row = images->writes[i].hits ? images->writes[i] : *write;
        row.hits = images->writes[i].hits + 1;
        row.restored = images->writes[i].restored;
        row.dropped = images->writes[i].dropped;
        row.spared = images->writes[i].spared;
        row.live = images->writes[i].live;
        for (unsigned j = 0; j < 2; ++j)
            row.spared += executing[j] != SATURN_NO_FUNCTION_MODULE && executing[j] != i;
        images->writes[i] = row;
        images->binding[i] = UNBOUND;
        images->proofs[i].written = true;
        images->proofs[i].watched = SATURN_FUNCTION_WATCHED_STORES;
        changed = true;
    }
    if (rebuild)
        rebuild_code_guard(images);
    return changed;
}

static void release_reload_range(SaturnFunctionImages *images, const SaturnFunctionHandoff *handoff)
{
    const uint32_t end = handoff->reload_base + handoff->reload_size;
    for (size_t i = 0; i < images->count; ++i) {
        const Sh2FunctionCode *unit = images->code[i];
        if (unit->base < end && handoff->reload_base < unit->base + unit->size) {
            images->binding[i] = UNBOUND;
            images->proofs[i].watched = 0;
        }
    }
    rebuild_code_guard(images);
}

void saturn_function_images_tail(SaturnFunctionImages *images, const Sh2FunctionCode *from,
                                  uint32_t source, uint32_t destination)
{
    for (size_t i = 0; i < images->handoff_count; ++i) {
        const SaturnFunctionHandoff *handoff = &images->handoffs[i];
        if (handoff->restart || handoff->from != from ||
            handoff->source != source || handoff->destination != destination)
            continue;
        if (handoff->reload_size) {
            release_reload_range(images, handoff);
            return;
        }
        /* The loader has handed control to the next immutable image. Its
           former code space can become data, and retired code cannot rebind. */
        for (size_t j = 0; j < images->count; ++j)
            if (images->code[j] == from) {
                images->binding[j] = RETIRED;
                images->proofs[j].watched = 0;
            }
        rebuild_code_guard(images);
        return;
    }
}

bool saturn_function_images_restart(SaturnFunctionImages *images, const Sh2FunctionCode *from,
                                     uint32_t source, uint32_t destination, const Sh2FunctionContext *slave)
{
    for (size_t i = 0; i < images->handoff_count; ++i) {
        const SaturnFunctionHandoff *handoff = &images->handoffs[i];
        if (handoff->from != from || handoff->source != source || handoff->destination != destination)
            continue;
        if (handoff->restart && !slave) {
            saturn_function_images_reset(images);
            return true;
        }
        if (handoff->reload_size) {
            if (slave && (((slave->pc & UINT32_C(0x07ffffff)) - handoff->reload_base < handoff->reload_size) ||
                          ((slave->registers.pr & UINT32_C(0x07ffffff)) - handoff->reload_base < handoff->reload_size)))
                return false;
            release_reload_range(images, handoff);
            return false;
        }
    }
    return false;
}

/* Exact: equal bytes keep the verdict their hash gave, and any other bytes differ from
   the ones that matched. Only bytes never judged before need the hash. Live bytes have no
   part in it, but a value the module cannot execute keeps it out. */
static bool code_matches(const Sh2FunctionCode *unit, SaturnFunctionProof *proof, const uint8_t *bytes)
{
    if (!sh2_function_live_valid(unit, bytes))
        return false;
    if (proof->judged) {
        size_t left = proof->fixed_count;
        while (left) {
            const Sh2FunctionCodeRange range = proof->fixed[proof->range];
            if (memcmp(proof->bytes + range.offset, bytes + range.offset, range.size))
                break;
            proof->range = (proof->range + 1) % proof->fixed_count;
            --left;
        }
        if (!left || proof->matched)
            return !left && proof->matched;
    }
    proof->judged = true;
    proof->matched = sh2_function_code_hash(unit, bytes) == unit->code_hash;
    for (size_t i = 0; i < proof->fixed_count; ++i)
        memcpy(proof->bytes + proof->fixed[i].offset, bytes + proof->fixed[i].offset, proof->fixed[i].size);
    return proof->matched;
}

static bool bind_module(SaturnFunctionImages *images, size_t module,
                        const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram)
{
    if (images->binding[module] != UNBOUND)
        return images->binding[module] == IMMUTABLE;
    const Sh2FunctionCode *unit = images->code[module];
    const unsigned bank = wram_bank(unit->base, unit->size);
    if (bank == 2) {
        if (sh2_function_hash_bytes(SH2_FUNCTION_HASH_SEED, rom, unit->size) != unit->hash)
            return false;
    } else {
        const uint8_t *bytes = (bank == 0 ? low_ram : high_ram) + (unit->base & (SATURN_FUNCTION_WRAM_BYTES - 1));
        if (!code_matches(unit, &images->proofs[module], bytes))
            return false;
        mark_code(images, bank, unit);
    }
    images->binding[module] = IMMUTABLE;
    images->writes[module].restored += images->proofs[module].written;
    images->proofs[module].written = false;
    images->proofs[module].watched = 0;
    return true;
}

bool saturn_function_images_current(SaturnFunctionImages *images, size_t module,
                                    const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram)
{
    return module == SATURN_NO_FUNCTION_MODULE || bind_module(images, module, rom, low_ram, high_ram);
}

Sh2Function saturn_function_images_bind(SaturnFunctionImages *images, uint32_t pc,
                                         const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram,
                                         size_t *module, bool *mismatch)
{
    *module = SATURN_NO_FUNCTION_MODULE;
    *mismatch = false;
    /* Overlays share their addresses. A bound module has proved its code already, so
       compare the others with memory only when no bound one starts here. */
    for (unsigned unbound = 0; unbound < 2; ++unbound) {
        for (size_t i = 0; i < images->count; ++i) {
            const Sh2Function target = sh2_function_lookup(images->code[i], pc);
            if (!target || images->binding[i] != (unbound ? UNBOUND : IMMUTABLE))
                continue;
            if (!bind_module(images, i, rom, low_ram, high_ram)) {
                *mismatch = true;
                continue;
            }
            *module = i;
            *mismatch = false;
            return target;
        }
    }
    return NULL;
}
