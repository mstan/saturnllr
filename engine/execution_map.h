#ifndef SATURNLLR_EXECUTION_MAP_H
#define SATURNLLR_EXECUTION_MAP_H

#include "code_images.h"

#include <string.h>

enum { SATURN_EXEC_RAM_BYTES = 1024 * 1024, SATURN_EXEC_ROM_BYTES = 512 * 1024,
       SATURN_EXEC_PAGE_BYTES = 4096, SATURN_EXEC_TARGET_BITS = 18, SATURN_EXEC_TARGETS = 1 << SATURN_EXEC_TARGET_BITS,
       SATURN_EXEC_VARIANT_BITS = 18, SATURN_EXEC_VARIANTS = 1 << SATURN_EXEC_VARIANT_BITS };
enum { SATURN_EXEC_CALL = 1, SATURN_EXEC_INDIRECT_CALL, SATURN_EXEC_INDIRECT_JUMP, SATURN_EXEC_RETURN, SATURN_EXEC_INTERRUPT };

typedef struct {
    uint32_t pc;
    uint16_t word;
} SaturnExecutionVariant;

typedef struct {
#if SATURNLLR_DEBUG_RINGS
    struct {
        uint32_t entry, base;
        size_t size;
        uint8_t *bytes;
        bool *captured;
    } images[16];
    unsigned image_count;
    uint8_t rom_bits[SATURN_EXEC_ROM_BYTES / 16];
    uint8_t low_bits[SATURN_EXEC_RAM_BYTES / 16], high_bits[SATURN_EXEC_RAM_BYTES / 16];
    bool low_seen[SATURN_EXEC_RAM_BYTES / SATURN_EXEC_PAGE_BYTES];
    bool high_seen[SATURN_EXEC_RAM_BYTES / SATURN_EXEC_PAGE_BYTES];
    uint16_t low_words[SATURN_EXEC_RAM_BYTES / 2], high_words[SATURN_EXEC_RAM_BYTES / 2];
    uint64_t low_hash[SATURN_EXEC_RAM_BYTES / SATURN_EXEC_PAGE_BYTES];
    uint64_t high_hash[SATURN_EXEC_RAM_BYTES / SATURN_EXEC_PAGE_BYTES];
    SaturnExecutionTarget targets[SATURN_EXEC_TARGETS];
    SaturnExecutionVariant variants[SATURN_EXEC_VARIANTS];
    unsigned target_count, variant_count;
    bool targets_truncated, variants_truncated;
    SaturnCodeImages code;
#else
    unsigned unavailable;
#endif
} SaturnExecutionMap;

void saturn_execution_reset(SaturnExecutionMap *map);
void saturn_execution_page(bool *seen, uint64_t *hash, unsigned offset, const uint8_t *ram);
void saturn_execution_target(SaturnExecutionMap *map, uint32_t source, uint32_t target, unsigned kind, uint16_t word);
void saturn_execution_variant(SaturnExecutionMap *map, uint32_t canonical_pc, uint16_t word);
void saturn_execution_write_targets(FILE *out, const SaturnExecutionTarget *targets, size_t slots);
bool saturn_execution_write(const SaturnExecutionMap *map, FILE *out);

static inline void saturn_execution_mark(SaturnExecutionMap *map, uint32_t physical, uint16_t word,
                                         const uint8_t *low_ram, const uint8_t *high_ram)
{
#if SATURNLLR_DEBUG_RINGS
    for (unsigned i=0;i<map->image_count;++i) {
        if (physical==map->images[i].entry && !*map->images[i].captured) {
            const uint32_t base=map->images[i].base;
            const uint8_t *bank=base>=0x06000000 ? high_ram : low_ram;
            memcpy(map->images[i].bytes,bank+(base & (SATURN_EXEC_RAM_BYTES-1)),map->images[i].size);
            *map->images[i].captured=true;
        }
    }
    if (physical < 0x00100000) {
        const unsigned offset = physical & (SATURN_EXEC_ROM_BYTES - 1);
        const uint8_t mask = (uint8_t)(1u << (offset >> 1 & 7));
        if (!(map->rom_bits[offset >> 4] & mask))
            map->rom_bits[offset >> 4] |= mask;
        return;
    }
    const unsigned offset = physical & (SATURN_EXEC_RAM_BYTES - 1);
    const uint8_t mask = (uint8_t)(1u << (offset >> 1 & 7));
    const bool high = physical >= 0x06000000;
    if (!high && (physical < 0x00200000 || physical >= 0x00400000))
        return;
    if (map->code.window_count)
        saturn_code_images_execute(&map->code, high, offset, word);
    uint8_t *byte = (high ? map->high_bits : map->low_bits) + (offset >> 4);
    uint16_t *last_word = (high ? map->high_words : map->low_words) + (offset >> 1);
    if (!(*byte & mask)) {
        *byte |= mask;
        *last_word = word;
        if (high)
            saturn_execution_page(map->high_seen, map->high_hash, offset, high_ram);
        else
            saturn_execution_page(map->low_seen, map->low_hash, offset, low_ram);
    } else if (*last_word != word) {
        saturn_execution_variant(map, (high ? 0x06000000 : 0x00200000) + offset, *last_word);
        *last_word = word;
    }
#else
    (void)map;(void)physical;(void)word;(void)low_ram;(void)high_ram;
#endif
}

#endif
