#include "execution_map.h"

#include <inttypes.h>

void saturn_execution_write_targets(FILE *out, const SaturnExecutionTarget *targets, size_t slots)
{
    static const char *const kinds[] = {NULL, "call", "indirect_call", "indirect_jump", "return", "interrupt"};
    const char *comma = "";
    for (size_t i = 0; i < slots; ++i) {
        const SaturnExecutionTarget *entry = &targets[i];
        if (entry->kind) {
            fprintf(out, "%s\n    {\"pc\":\"%08" PRIx32 "\",\"target\":\"%08" PRIx32 "\",\"kind\":\"%s\",\"word\":\"%04x\"}",
                    comma, entry->source, entry->target, kinds[entry->kind], (unsigned)entry->word);
            comma = ",";
        }
    }
}

void saturn_execution_reset(SaturnExecutionMap *map)
{
#if SATURNLLR_DEBUG_RINGS
    saturn_code_images_free(&map->code);
#endif
    memset(map, 0, sizeof(*map));
}

#if SATURNLLR_DEBUG_RINGS

void saturn_execution_page(bool *seen, uint64_t *hash, unsigned offset, const uint8_t *ram)
{
    const unsigned page = offset / SATURN_EXEC_PAGE_BYTES;
    if (seen[page])
        return;
    const uint8_t *bytes = ram + page * SATURN_EXEC_PAGE_BYTES;
    uint64_t content = UINT64_C(14695981039346656037);
    for (unsigned i = 0; i < SATURN_EXEC_PAGE_BYTES; ++i) {
        content ^= bytes[i];
        content *= UINT64_C(1099511628211);
    }
    hash[page] = content;
    seen[page] = true;
}

void saturn_execution_target(SaturnExecutionMap *map, uint32_t source, uint32_t target, unsigned kind, uint16_t word)
{
    if (map->code.window_count)
        saturn_code_images_transfer(&map->code, (SaturnExecutionTarget){source, target, word, (uint8_t)kind},
                                    kind != SATURN_EXEC_INTERRUPT);
    if (map->targets_truncated)
        return;
    uint64_t key = (uint64_t)source << 32 | target;
    key ^= (uint64_t)kind * UINT64_C(0x9e3779b97f4a7c15);
    key ^= (uint64_t)word << 17;
    key ^= key >> 33;
    key *= UINT64_C(0xff51afd7ed558ccd);
    unsigned slot = (unsigned)(key >> (64 - SATURN_EXEC_TARGET_BITS));
    while (map->targets[slot].kind) {
        const SaturnExecutionTarget *entry = &map->targets[slot];
        if (entry->source == source && entry->target == target && entry->kind == kind && entry->word == word)
            return;
        slot = (slot + 1) & (SATURN_EXEC_TARGETS - 1);
    }
    if (map->target_count == SATURN_EXEC_TARGETS / 2) {
        map->targets_truncated = true;
        return;
    }
    map->targets[slot] = (SaturnExecutionTarget){source, target, word, (uint8_t)kind};
    ++map->target_count;
}

void saturn_execution_variant(SaturnExecutionMap *map, uint32_t canonical_pc, uint16_t word)
{
    if (map->variants_truncated)
        return;
    uint64_t key = (uint64_t)canonical_pc << 16 | word;
    key = (key ^ (key >> 19)) * UINT64_C(0x9e3779b97f4a7c15);
    unsigned slot = (unsigned)(key >> (64 - SATURN_EXEC_VARIANT_BITS));
    while (map->variants[slot].pc) {
        const SaturnExecutionVariant *existing = &map->variants[slot];
        if (existing->pc == canonical_pc && existing->word == word)
            return;
        slot = (slot + 1) & (SATURN_EXEC_VARIANTS - 1);
    }
    if (map->variant_count == SATURN_EXEC_VARIANTS / 2) {
        map->variants_truncated = true;
        return;
    }
    map->variants[slot] = (SaturnExecutionVariant){canonical_pc, word};
    ++map->variant_count;
}

static void write_words(FILE *out, const uint8_t *bits, const uint16_t *words, uint32_t base, bool *comma)
{
    for (unsigned offset = 0; offset < SATURN_EXEC_RAM_BYTES; offset += 2) {
        if (!(bits[offset >> 4] & (1u << ((offset >> 1) & 7))))
            continue;
        fprintf(out, "%s[\"%08" PRIx32 "\",\"%04x\"]", *comma ? "," : "", base + offset, (unsigned)words[offset >> 1]);
        *comma = true;
    }
}

static void write_ranges(FILE *out, const char *name, const uint8_t *bits, unsigned size, uint32_t base)
{
    fprintf(out, "    \"%s\":[", name);
    unsigned start = size;
    bool comma = false;
    for (unsigned i = 0; i <= size; i += 2) {
        const bool executed = i < size && (bits[i >> 4] & (1u << (i >> 1 & 7)));
        if (executed && start == size)
            start = i;
        if (!executed && start != size) {
            fprintf(out, "%s[\"%08" PRIx32 "\",\"%08" PRIx32 "\"]", comma ? "," : "", base + start, base + i);
            comma = true;
            start = size;
        }
    }
    fputc(']', out);
}

static void write_pages(FILE *out, const bool *seen, const uint64_t *hash, uint32_t base, bool *comma)
{
    for (unsigned page = 0; page < SATURN_EXEC_RAM_BYTES / SATURN_EXEC_PAGE_BYTES; ++page) {
        if (seen[page]) {
            fprintf(out, "%s\n    {\"base\":\"%08" PRIx32 "\",\"fnv1a64\":\"%016" PRIx64 "\"}",
                    *comma ? "," : "", base + page * SATURN_EXEC_PAGE_BYTES, hash[page]);
            *comma = true;
        }
    }
}

bool saturn_execution_write(const SaturnExecutionMap *map, FILE *out)
{
    fputs("{\n  \"schema\":2,\n  \"executed_ranges_end_exclusive\":{\n", out);
    write_ranges(out, "bios", map->rom_bits, SATURN_EXEC_ROM_BYTES, 0);
    fputs(",\n", out);
    write_ranges(out, "low_wram", map->low_bits, SATURN_EXEC_RAM_BYTES, 0x00200000);
    fputs(",\n", out);
    write_ranges(out, "high_wram", map->high_bits, SATURN_EXEC_RAM_BYTES, 0x06000000);
    fprintf(out, "\n  },\n  \"ram_page_bytes\":%u,\n  \"first_execution\":[", SATURN_EXEC_PAGE_BYTES);
    bool comma = false;
    write_pages(out, map->low_seen, map->low_hash, 0x00200000, &comma);
    write_pages(out, map->high_seen, map->high_hash, 0x06000000, &comma);
    fprintf(out, "\n  ],\n  \"variants_truncated\":%s,\n  \"ram_words\":[", map->variants_truncated ? "true" : "false");
    comma = false;
    write_words(out, map->low_bits, map->low_words, 0x00200000, &comma);
    write_words(out, map->high_bits, map->high_words, 0x06000000, &comma);
    for (unsigned i = 0; i < SATURN_EXEC_VARIANTS; ++i) {
        const SaturnExecutionVariant *variant = &map->variants[i];
        if (variant->pc) {
            fprintf(out, ",[\"%08" PRIx32 "\",\"%04x\"]", variant->pc, (unsigned)variant->word);
        }
    }
    fprintf(out, "\n  ],\n  \"targets_truncated\":%s,\n  \"targets\":[", map->targets_truncated ? "true" : "false");
    saturn_execution_write_targets(out, map->targets, SATURN_EXEC_TARGETS);
    fputs("\n  ]\n}\n", out);
    return !ferror(out);
}
#else
void saturn_execution_page(bool *seen,uint64_t *hash,unsigned offset,const uint8_t *ram)
{ (void)seen;(void)hash;(void)offset;(void)ram; }
void saturn_execution_target(SaturnExecutionMap *map,uint32_t source,uint32_t target,unsigned kind,uint16_t word)
{ (void)map;(void)source;(void)target;(void)kind;(void)word; }
void saturn_execution_variant(SaturnExecutionMap *map,uint32_t pc,uint16_t word)
{ (void)map;(void)pc;(void)word; }
bool saturn_execution_write(const SaturnExecutionMap *map,FILE *out)
{ (void)map;(void)out;return false; }
#endif
