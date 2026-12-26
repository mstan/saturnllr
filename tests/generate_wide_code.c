#include "wide_code.h"
#include "sh2_recomp/function.h"

#include <stdio.h>

int main(int argc, char **argv)
{
    enum { WORDS = sizeof(wide_code) / sizeof(*wide_code) };
    static const uint32_t entries[] = {WIDE_CODE, WIDE_ASK};
    static const uint16_t patches[] = {0x6473, WIDE_PATCH};
    static const Sh2LiveWord live[] = {{WIDE_PATCHED, 0xffff, patches, 2}};
    uint8_t bytes[2 * WORDS];
    for (unsigned i = 0; i < WORDS; ++i) {
        bytes[2 * i] = (uint8_t)(wide_code[i] >> 8);
        bytes[2 * i + 1] = (uint8_t)wide_code[i];
    }
    const Sh2FunctionImage image = {.base = WIDE_CODE, .bytes = bytes, .size = sizeof(bytes), .entries = entries,
                                    .entry_count = 2, .alias_mask = 0x20000000,
                                    .live = live, .live_count = 1};
    FILE *out = argc == 2 ? fopen(argv[1], "w") : NULL;
    if (!out)
        return 1;
    const bool emitted = sh2_emit_functions(out, stderr, "wide_code", &image);
    return fclose(out) == 0 && emitted ? 0 : 1;
}
