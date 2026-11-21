#include "native_dispatch.h"

#include <stdlib.h>

enum { SLOTS_PER_PAGE = 1u << (SATURN_DISPATCH_PAGE_BITS - 1) };

static bool add_entry(SaturnNativeDispatch *dispatch, uint32_t physical, const Sh2NativeEntry *entry)
{
    if (!entry->execute || (physical & 1))
        return true;
    SaturnDispatchSlot **page = &dispatch->pages[physical >> SATURN_DISPATCH_PAGE_BITS];
    if (!*page && !(*page = calloc(SLOTS_PER_PAGE, sizeof(**page))))
        return false;
    SaturnDispatchSlot *slot = &(*page)[(physical >> 1) & (SLOTS_PER_PAGE - 1)];
    const SaturnDispatchSlot incoming = {.execute = entry->execute, .word = entry->word};
    if (!slot->execute) {
        *slot = incoming;
        return true;
    }
    if (saturn_native_dispatch_lookup(dispatch, physical, entry->word))
        return true; /* Firmware copies and earlier overlays have priority for the same live word. */
    if (dispatch->alternate_count == dispatch->alternate_capacity) {
        const size_t current = dispatch->alternate_capacity;
        if (current >= UINT32_MAX / 2 || current >= SIZE_MAX / sizeof(*slot) / 2)
            return false;
        const size_t capacity = current ? 2 * current : 64;
        SaturnDispatchSlot *const grown = realloc(dispatch->alternates, capacity * sizeof(*grown));
        if (!grown)
            return false;
        dispatch->alternates = grown;
        dispatch->alternate_capacity = capacity;
    }
    dispatch->alternates[dispatch->alternate_count] = incoming;
    dispatch->alternates[dispatch->alternate_count].alternate = slot->alternate;
    slot->alternate = (uint32_t)++dispatch->alternate_count;
    return true;
}

static bool add_firmware(SaturnNativeDispatch *dispatch, const Sh2Catalog *firmware,
                         const SaturnFirmwareCopy *copies, size_t copy_count)
{
    if (!firmware)
        return true;
    if (firmware->count && !firmware->entries)
        return false;
    for (size_t i = 0; i < firmware->count; ++i) {
        const Sh2NativeEntry *entry = &firmware->entries[i];
        if (entry->pc < SATURN_BIOS_SIZE && !add_entry(dispatch, entry->pc, entry))
            return false;
    }
    for (size_t i = 0; i < copy_count; ++i) {
        const SaturnFirmwareCopy *copy = &copies[i];
        for (size_t j = 0; j < firmware->count; ++j) {
            const Sh2NativeEntry *entry = &firmware->entries[j];
            const uint32_t offset = entry->pc - copy->rom_offset;
            if (offset < copy->size && !add_entry(dispatch, copy->ram_base + offset, entry))
                return false;
        }
    }
    return true;
}

static bool add_overlays(SaturnNativeDispatch *dispatch, const Sh2Catalog *const *overlays, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        const Sh2Catalog *catalog = overlays[i];
        for (size_t j = 0; j < catalog->count; ++j) {
            const Sh2NativeEntry *entry = &catalog->entries[j];
            const uint32_t pc = entry->pc;
            const bool work_ram = (pc >= 0x00200000 && pc < 0x00400000) ||
                                  (pc >= 0x06000000 && pc < (1u << SATURN_DISPATCH_ADDRESS_BITS));
            if (work_ram && !add_entry(dispatch, pc, entry))
                return false;
        }
    }
    return true;
}

SaturnNativeDispatch *saturn_native_dispatch_create(const Sh2Catalog *firmware,
                                                    const SaturnFirmwareCopy *copies, size_t copy_count,
                                                    const Sh2Catalog *const *overlays, size_t overlay_count)
{
    SaturnNativeDispatch *const dispatch = calloc(1, sizeof(*dispatch));
    if (dispatch && (!add_firmware(dispatch, firmware, copies, copy_count) ||
                     !add_overlays(dispatch, overlays, overlay_count))) {
        saturn_native_dispatch_destroy(dispatch);
        return NULL;
    }
    return dispatch;
}

void saturn_native_dispatch_destroy(SaturnNativeDispatch *dispatch)
{
    if (!dispatch)
        return;
    for (size_t i = 0; i < sizeof(dispatch->pages) / sizeof(*dispatch->pages); ++i)
        free(dispatch->pages[i]);
    free(dispatch->alternates);
    free(dispatch);
}
