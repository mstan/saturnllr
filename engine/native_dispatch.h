#ifndef SATURNLLR_NATIVE_DISPATCH_H
#define SATURNLLR_NATIVE_DISPATCH_H

#include "saturnllr/machine.h"

enum { SATURN_DISPATCH_PAGE_BITS = 12, SATURN_DISPATCH_ADDRESS_BITS = 27 };

typedef struct {
    Sh2NativeOp execute;
    uint32_t alternate;
    uint16_t word;
} SaturnDispatchSlot;

typedef struct {
    SaturnDispatchSlot *pages[1u << (SATURN_DISPATCH_ADDRESS_BITS - SATURN_DISPATCH_PAGE_BITS)];
    SaturnDispatchSlot *alternates;
    size_t alternate_count, alternate_capacity;
} SaturnNativeDispatch;

SaturnNativeDispatch *saturn_native_dispatch_create(const Sh2Catalog *firmware,
                                                    const SaturnFirmwareCopy *copies, size_t copy_count,
                                                    const Sh2Catalog *const *overlays, size_t overlay_count);
void saturn_native_dispatch_destroy(SaturnNativeDispatch *dispatch);

static inline Sh2NativeOp saturn_native_dispatch_lookup(const SaturnNativeDispatch *dispatch,
                                                       uint32_t physical, uint16_t word)
{
    const unsigned byte_mask = (1u << SATURN_DISPATCH_PAGE_BITS) - 1;
    const SaturnDispatchSlot *page = dispatch->pages[physical >> SATURN_DISPATCH_PAGE_BITS];
    if (!page)
        return NULL;
    const SaturnDispatchSlot *slot = &page[(physical & byte_mask) >> 1];
    while (slot->execute) {
        if (slot->word == word)
            return slot->execute;
        if (!slot->alternate)
            break;
        slot = &dispatch->alternates[slot->alternate - 1];
    }
    return NULL;
}

#endif
