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
    SaturnFunctionImages next = {.code = code, .count = count, .binding = calloc(count, sizeof(*next.binding)),
                                 .writes = calloc(count, sizeof(*next.writes)),
                                 .proofs = calloc(count, sizeof(*next.proofs))};
    bool allocated = next.binding && next.writes && next.proofs;
    for (size_t i = 0; allocated && i < count; ++i)
        allocated = wram_bank(code[i]->base, code[i]->size) == 2 || (next.proofs[i].bytes = malloc(code[i]->size));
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
    }
    memset(images->wram, 0, sizeof(images->wram));
}

void saturn_function_images_free(SaturnFunctionImages *images)
{
    for (size_t i = 0; images->proofs && i < images->count; ++i)
        free(images->proofs[i].bytes);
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
        if (bank < 2 && images->binding[i] == IMMUTABLE)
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
    for (size_t i = 0; i < unit->code_count; ++i) {
        const Sh2FunctionCodeRange range = unit->code[i];
        if (base + range.offset < offset + size && offset < base + range.offset + range.size)
            return true;
    }
    return false;
}

bool saturn_function_images_contains(const SaturnFunctionImages *images, size_t module, uint32_t pc)
{
    if (module == SATURN_NO_FUNCTION_MODULE)
        return false;
    const Sh2FunctionCode *unit = images->code[module];
    return (pc & ~unit->alias_mask) - unit->base < unit->size;
}

bool saturn_function_images_invalidate(SaturnFunctionImages *images, unsigned bank,
                                       uint32_t offset, size_t size, const SaturnNativeWrite *write,
                                       const size_t executing[2])
{
    if (bank >= 2 || !size || offset >= SATURN_FUNCTION_WRAM_BYTES ||
        size > SATURN_FUNCTION_WRAM_BYTES - offset)
        return false;
    bool changed = false;
    for (size_t i = 0; i < images->count; ++i) {
        if (images->binding[i] != IMMUTABLE || !saturn_function_images_owns(images, i, bank, offset, size))
            continue;
        SaturnNativeWrite row = images->writes[i].hits ? images->writes[i] : *write;
        row.hits = images->writes[i].hits + 1;
        row.restored = images->writes[i].restored;
        row.dropped = images->writes[i].dropped;
        row.spared = images->writes[i].spared;
        for (unsigned j = 0; j < 2; ++j)
            row.spared += executing[j] != SATURN_NO_FUNCTION_MODULE && executing[j] != i;
        images->writes[i] = row;
        images->binding[i] = UNBOUND;
        images->proofs[i].written = true;
        changed = true;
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

/* Exact: equal bytes keep the verdict their hash gave, and any other bytes differ from
   the ones that matched. Only bytes never judged before need the hash. */
static bool code_matches(const Sh2FunctionCode *unit, SaturnFunctionProof *proof, const uint8_t *bytes)
{
    if (proof->judged) {
        size_t left = unit->code_count;
        while (left) {
            const Sh2FunctionCodeRange range = unit->code[proof->range];
            if (memcmp(proof->bytes + range.offset, bytes + range.offset, range.size))
                break;
            proof->range = (proof->range + 1) % unit->code_count;
            --left;
        }
        if (!left || proof->matched)
            return !left && proof->matched;
    }
    proof->judged = true;
    proof->matched = sh2_function_code_hash(unit, bytes) == unit->code_hash;
    for (size_t i = 0; i < unit->code_count; ++i)
        memcpy(proof->bytes + unit->code[i].offset, bytes + unit->code[i].offset, unit->code[i].size);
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
