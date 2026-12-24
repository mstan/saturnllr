#include "function_fallback_code.h"
#include "sh2_recomp/function.h"

#include <stdio.h>

#define COUNT(array) (sizeof(array) / sizeof(*(array)))

static bool generate(const char *path, const char *name, uint32_t base, const uint16_t *code, size_t words,
                     const uint32_t *entries, size_t entry_count, const Sh2ObservedTarget *targets, size_t target_count)
{
    uint8_t bytes[512];
    if (2 * words > sizeof(bytes))
        return false;
    for (size_t i = 0; i < words; ++i) {
        bytes[2 * i] = (uint8_t)(code[i] >> 8);
        bytes[2 * i + 1] = (uint8_t)code[i];
    }
    const Sh2FunctionImage image = {.base = base, .bytes = bytes, .size = 2 * words, .entries = entries,
        .entry_count = entry_count, .targets = targets, .target_count = target_count, .alias_mask = 0x20000000};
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
    return argc == 5 &&
           generate(argv[1], "fallback_a", CODE_A, code_a, COUNT(code_a), entries_a, COUNT(entries_a), targets_a, COUNT(targets_a)) &&
           generate(argv[2], "fallback_b", CODE_B, code_b, COUNT(code_b), entries_b, COUNT(entries_b), targets_b, COUNT(targets_b)) &&
           generate(argv[3], "fallback_x", OVERLAY, code_x, COUNT(code_x), entries_x, COUNT(entries_x), NULL, 0) &&
           generate(argv[4], "fallback_y", OVERLAY, code_y, COUNT(code_y), entries_y, COUNT(entries_y), NULL, 0) ? 0 : 1;
}
