#include "function_fallback_code.h"
#include "sh2_recomp/function.h"

#include <stdio.h>

#define COUNT(array) (sizeof(array) / sizeof(*(array)))

static bool generate(const char *path, const char *name, uint32_t base, const uint16_t *code, size_t words,
                     const uint32_t *entries, size_t entry_count, const Sh2ObservedTarget *targets, size_t target_count,
                     const Sh2LiveWord *live, size_t live_count)
{
    uint8_t bytes[512];
    if (2 * words > sizeof(bytes))
        return false;
    for (size_t i = 0; i < words; ++i) {
        bytes[2 * i] = (uint8_t)(code[i] >> 8);
        bytes[2 * i + 1] = (uint8_t)code[i];
    }
    const Sh2FunctionImage image = {.base = base, .bytes = bytes, .size = 2 * words, .entries = entries,
        .entry_count = entry_count, .targets = targets, .target_count = target_count, .alias_mask = 0x20000000,
        .live = live, .live_count = live_count};
    FILE *out = fopen(path, "w");
    if (!out)
        return false;
    const bool emitted = sh2_emit_functions(out, stderr, name, &image);
    return fclose(out) == 0 && emitted;
}

int main(int argc, char **argv)
{
    static const Sh2ObservedTarget targets_a[] = {{A_PING + 8, B_PONG}, {A_JUMP, B_SELF}};
    static const Sh2ObservedTarget targets_b[] = {{B_JUMP, A_PATCH}, {B_PONG, A_PING}};
    static const uint16_t entry[] = {0x0009, 0x000b, 0x4a21}, next[] = {0xea01, 0xea02}, sense[] = {0x8b01, 0x8901};
    static const Sh2LiveWord live[] = {
        {L_ENTRY, 0xffff, entry, COUNT(entry)}, {L_SELF_NEXT, 0x00ff, next, COUNT(next)}, {L_BYTE_NEXT, 0xff00, sense, COUNT(sense)},
        {L_WAIT_NEXT, 0xffff, next, COUNT(next)}, {L_DMA_NEXT, 0xffff, next, COUNT(next)}, {L_DMAC_NEXT, 0xffff, next, COUNT(next)},
        {L_CALL_NEXT, 0xffff, next, COUNT(next)}, {L_SLOT_NEXT, 0xffff, next, COUNT(next)}
    };
    return argc == 8 &&
           generate(argv[1], "fallback_a", CODE_A, code_a, COUNT(code_a), entries_a, COUNT(entries_a), targets_a, COUNT(targets_a), NULL, 0) &&
           generate(argv[2], "fallback_b", CODE_B, code_b, COUNT(code_b), entries_b, COUNT(entries_b), targets_b, COUNT(targets_b), NULL, 0) &&
           generate(argv[3], "fallback_x", OVERLAY, code_x, COUNT(code_x), entries_x, COUNT(entries_x), NULL, 0, NULL, 0) &&
           generate(argv[4], "fallback_y", OVERLAY, code_y, COUNT(code_y), entries_y, COUNT(entries_y), NULL, 0, NULL, 0) &&
           generate(argv[5], "fallback_l", CODE_L, code_l, COUNT(code_l), entries_l, COUNT(entries_l), NULL, 0, live, COUNT(live)) &&
           generate(argv[6], "fallback_m", CODE_M, code_m, COUNT(code_m), entries_m, COUNT(entries_m), NULL, 0, NULL, 0) &&
           generate(argv[7], "fallback_n", CODE_M, code_m, COUNT(code_m), entries_n, COUNT(entries_n), NULL, 0, NULL, 0) ? 0 : 1;
}
