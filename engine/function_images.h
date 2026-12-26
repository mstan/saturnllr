#ifndef SATURNLLR_FUNCTION_IMAGES_H
#define SATURNLLR_FUNCTION_IMAGES_H

#include "code_writes.h"

enum {
    SATURN_FUNCTION_WRAM_BYTES = 1024 * 1024,
    /* After a store took a module away, this many changes to its code are still recorded.
       A patch is within it. More is a loader, which gets its fast stores back. */
    SATURN_FUNCTION_WATCHED_STORES = 64
};

#define SATURN_NO_FUNCTION_MODULE SIZE_MAX

/* The guest code a module was last judged by, at its image offsets. Bytes that once
   matched stay for good, so later checks compare instead of hashing. */
typedef struct {
    uint8_t *bytes;
    Sh2FunctionCodeRange *fixed; /* The code's byte ranges without its live bytes. */
    size_t fixed_count;
    size_t range; /* The last difference: a standing one costs one comparison. */
    bool judged, matched, written;
    uint8_t watched; /* Changes still to record while unbound. */
} SaturnFunctionProof;

typedef struct {
    const Sh2FunctionCode *const *code;
    size_t count;
    uint8_t *binding;
    SaturnFunctionProof *proofs;
    SaturnNativeWrite *writes; /* One row per module; kept across resets until power-on. */
    SaturnCodeWrites *stores;  /* The same for every distinct store. */
    const SaturnFunctionHandoff *handoffs;
    size_t handoff_count;
    /* One bit per word of bound or watched code. Writes to data sharing a code page are still valid. */
    uint8_t wram[2][SATURN_FUNCTION_WRAM_BYTES / 16];
} SaturnFunctionImages;

bool saturn_function_images_set(SaturnFunctionImages *images, const Sh2FunctionCode *const *code, size_t count);
bool saturn_function_handoffs_set(SaturnFunctionImages *images, const SaturnFunctionHandoff *handoffs, size_t count);
void saturn_function_images_reset(SaturnFunctionImages *images);
void saturn_function_images_free(SaturnFunctionImages *images);
/* Before a store of size bytes from input over ram, one work-RAM bank: record it, and take
   away the modules whose code it changes, except for declared values of live words. The store
   is judged whole. executing holds the module each SH-2 is running natively, or none. Returns
   whether a module was taken away. */
bool saturn_function_images_store(SaturnFunctionImages *images, unsigned bank, uint32_t offset, size_t size,
                                  const uint8_t *ram, const uint8_t *input, const SaturnNativeWrite *write,
                                  const size_t executing[2]);
/* Whether that store would take this module away. */
bool saturn_function_images_breaks(const SaturnFunctionImages *images, size_t module, unsigned bank, uint32_t offset,
                                   size_t size, const uint8_t *ram, const uint8_t *input);
void saturn_function_images_power_on(SaturnFunctionImages *images);
bool saturn_function_images_owns(const SaturnFunctionImages *images, size_t module,
                                 unsigned bank, uint32_t offset, size_t size);
bool saturn_function_images_contains(const SaturnFunctionImages *images, size_t module, uint32_t pc);
/* Whether the instruction at pc is in the native code of a bound module, at an entry or not. */
bool saturn_function_images_compiled(const SaturnFunctionImages *images, uint32_t pc);
/* Whether a module's native code still equals guest memory. An unbound module binds
   again when its bytes are back. */
bool saturn_function_images_current(SaturnFunctionImages *images, size_t module,
                                    const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram);
void saturn_function_images_tail(SaturnFunctionImages *images, const Sh2FunctionCode *from,
                                  uint32_t source, uint32_t destination);
bool saturn_function_images_restart(SaturnFunctionImages *images, const Sh2FunctionCode *from,
                                     uint32_t source, uint32_t destination, const Sh2FunctionContext *slave);
Sh2Function saturn_function_images_bind(SaturnFunctionImages *images, uint32_t pc,
                                         const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram,
                                         size_t *module, bool *mismatch);

static inline bool saturn_function_code_word(const SaturnFunctionImages *images, unsigned bank, uint32_t offset)
{
    return (images->wram[bank][offset >> 4] >> ((offset >> 1) & 7)) & 1;
}

static inline bool saturn_function_code_span(const SaturnFunctionImages *images, unsigned bank, uint32_t offset, size_t size)
{
    for (uint32_t at = offset & ~1u; at < offset + size; at += 2)
        if (saturn_function_code_word(images, bank, at))
            return true;
    return false;
}

#endif
