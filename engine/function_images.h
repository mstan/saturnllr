#ifndef SATURNLLR_FUNCTION_IMAGES_H
#define SATURNLLR_FUNCTION_IMAGES_H

#include "saturnllr/machine.h"

enum { SATURN_FUNCTION_WRAM_BYTES = 1024 * 1024 };

typedef struct {
    const Sh2FunctionCode *const *code;
    size_t count;
    uint8_t *binding;
    SaturnNativeWrite *writes; /* One row per module; kept across resets until power-on. */
    const SaturnFunctionHandoff *handoffs;
    size_t handoff_count;
    /* One bit per word. Writes to data sharing a code page are still valid. */
    uint8_t wram[2][SATURN_FUNCTION_WRAM_BYTES / 16];
} SaturnFunctionImages;

bool saturn_function_images_set(SaturnFunctionImages *images, const Sh2FunctionCode *const *code, size_t count);
bool saturn_function_handoffs_set(SaturnFunctionImages *images, const SaturnFunctionHandoff *handoffs, size_t count);
void saturn_function_images_reset(SaturnFunctionImages *images);
/* Invalidate only bound modules owning guarded words touched by this write, and
   record the write against each of them. */
bool saturn_function_images_invalidate(SaturnFunctionImages *images, unsigned bank,
                                       uint32_t offset, size_t size, const SaturnNativeWrite *write);
void saturn_function_images_tail(SaturnFunctionImages *images, const Sh2FunctionCode *from,
                                  uint32_t source, uint32_t destination);
bool saturn_function_images_restart(SaturnFunctionImages *images, const Sh2FunctionCode *from,
                                     uint32_t source, uint32_t destination, const Sh2FunctionContext *slave);
Sh2Function saturn_function_images_bind(SaturnFunctionImages *images, uint32_t pc,
                                         const uint8_t *rom, const uint8_t *low_ram, const uint8_t *high_ram,
                                         bool *mismatch);

static inline bool saturn_function_code_word(const SaturnFunctionImages *images, unsigned bank, uint32_t offset)
{
    return (images->wram[bank][offset >> 4] >> ((offset >> 1) & 7)) & 1;
}

#endif
