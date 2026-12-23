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
    }
    uint8_t *binding = calloc(count, sizeof(*binding));
    SaturnNativeWrite *writes = calloc(count, sizeof(*writes));
    if (!binding || !writes) {
        free(binding);
        free(writes);
        return false;
    }
    free(images->binding);
    free(images->writes);
    images->binding = binding;
    images->writes = writes;
    images->code = code;
    images->count = count;
    images->handoffs = NULL;
    images->handoff_count = 0;
    saturn_function_images_reset(images);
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
    if (images->binding)
        memset(images->binding, UNBOUND, images->count);
    memset(images->wram, 0, sizeof(images->wram));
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
        if (bank < 2 && images->binding[i] == IMMUTABLE)
            mark_code(images, bank, unit);
    }
}

bool saturn_function_images_invalidate(SaturnFunctionImages *images, unsigned bank,
                                       uint32_t offset, size_t size, const SaturnNativeWrite *write)
{
    if (bank >= 2 || !size || offset >= SATURN_FUNCTION_WRAM_BYTES ||
        size > SATURN_FUNCTION_WRAM_BYTES - offset)
        return false;
    bool changed = false;
    for (size_t i = 0; i < images->count; ++i) {
        const Sh2FunctionCode *unit = images->code[i];
        if (images->binding[i] != IMMUTABLE || wram_bank(unit->base, unit->size) != bank)
            continue;
        const uint32_t base = unit->base & (SATURN_FUNCTION_WRAM_BYTES - 1);
        for (size_t j = 0; j < unit->code_count; ++j) {
            const Sh2FunctionCodeRange range = unit->code[j];
            if (base + range.offset < offset + size && offset < base + range.offset + range.size) {
                SaturnNativeWrite *row = &images->writes[i];
                const uint64_t hits = row->hits + 1;
                if (hits == 1)
                    *row = *write;
                row->hits = hits;
                images->binding[i] = UNBOUND;
                changed = true;
                break;
            }
        }
    }
    if (changed)
        rebuild_code_guard(images);
    return changed;
}

static void release_reload_range(SaturnFunctionImages *images, const SaturnFunctionHandoff *handoff)
{
    const uint32_t end = handoff->reload_base + handoff->reload_size;
    for (size_t i = 0; i < images->count; ++i) {
        const Sh2FunctionCode *unit = images->code[i];
        if (unit->base < end && handoff->reload_base < unit->base + unit->size)
            images->binding[i] = UNBOUND;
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
            if (images->code[j] == from)
                images->binding[j] = RETIRED;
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

Sh2Function saturn_function_images_bind(SaturnFunctionImages *images, uint32_t pc,
                                         const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram, bool *mismatch)
{
    *mismatch = false;
    for (size_t i = 0; i < images->count; ++i) {
        const Sh2FunctionCode *unit = images->code[i];
        const Sh2Function target = sh2_function_lookup(unit, pc);
        if (!target || images->binding[i] == RETIRED)
            continue;
        if (images->binding[i] == UNBOUND) {
            const unsigned bank = wram_bank(unit->base, unit->size);
            const uint8_t *bytes = bank == 0 ? low_ram : bank == 1 ? high_ram : rom;
            bytes += unit->base & (SATURN_FUNCTION_WRAM_BYTES - 1);
            const uint64_t hash = bank == 2 ? sh2_function_hash_bytes(SH2_FUNCTION_HASH_SEED, bytes, unit->size) :
                                              sh2_function_code_hash(unit, bytes);
            if (hash != (bank == 2 ? unit->hash : unit->code_hash)) {
                *mismatch = true;
                continue;
            }
            if (bank < 2)
                mark_code(images, bank, unit);
            images->binding[i] = IMMUTABLE;
        }
        *mismatch = false;
        return target;
    }
    return NULL;
}
