#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static int compare_words(const void *left, const void *right)
{
    const uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fputs("usage: saturn_scu_dsp_aot <output.c> <program.bin> [...]\n", stderr);
        return 1;
    }
    const size_t capacity = (size_t)(argc - 2) * 256;
    uint32_t *words = calloc(capacity, sizeof(*words));
    if (!words)
        return 1;
    size_t count = 0;
    for (int i = 2; i < argc; ++i) {
        uint8_t data[1025];
        FILE *input = fopen(argv[i], "rb");
        if (!input) {
            perror(argv[i]);
            free(words);
            return 1;
        }
        const size_t amount = fread(data, 1, sizeof(data), input);
        const int failed = ferror(input);
        fclose(input);
        if (failed || !amount || amount > 1024 || amount % 4) {
            fprintf(stderr, "%s must contain 1 to 256 big-endian DSP words\n", argv[i]);
            free(words);
            return 1;
        }
        for (size_t offset = 0; offset < amount; offset += 4) {
            words[count++] = (uint32_t)data[offset] << 24 | (uint32_t)data[offset + 1] << 16 |
                             (uint32_t)data[offset + 2] << 8 | data[offset + 3];
        }
    }
    qsort(words, count, sizeof(*words), compare_words);
    size_t unique = 1;
    for (size_t i = 1; i < count; ++i)
        if (words[i] != words[unique - 1])
            words[unique++] = words[i];
    FILE *out = fopen(argv[1], "w");
    if (!out) {
        perror(argv[1]);
        free(words);
        return 1;
    }
    fputs("#include \"scu_dsp_ops.h\"\n\n", out);
    for (size_t i = 0; i < unique; ++i)
        fprintf(out, "static bool op_%08" PRIx32 "(SaturnScuDsp *dsp)\n"
                     "{\n    return saturn_scu_dsp_execute(dsp, UINT32_C(0x%08" PRIx32 "));\n}\n\n",
                words[i], words[i]);
    fputs("static const SaturnScuDspEntry entries[] = {\n", out);
    for (size_t i = 0; i < unique; ++i)
        fprintf(out, "    {UINT32_C(0x%08" PRIx32 "), op_%08" PRIx32 "},\n", words[i], words[i]);
    fputs("};\n\nconst SaturnScuDspCatalog saturn_scu_dsp_catalog = {entries, sizeof(entries) / sizeof(*entries)};\n", out);
    const int failed = ferror(out);
    const int closed = fclose(out);
    free(words);
    return failed || closed != 0;
}
