#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

static int compare_words(const void *left, const void *right)
{
    const uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static void emit_programs(FILE *out, const uint32_t (*programs)[256], size_t count)
{
    for (size_t image = 0; image < count; ++image) {
        fprintf(out, "static bool run_%zu(SaturnScuDsp *dsp, uint64_t through)\n{\nresume:\n"
                     "    switch (scu_dsp_program_pc(dsp)) {\n", image);
        for (unsigned pc = 0; pc < 256; ++pc)
            fprintf(out, "    case %u: goto word_%u;\n", pc, pc);
        fputs("    }\n", out);
        for (unsigned pc = 0; pc < 256; ++pc) {
            const uint32_t word = programs[image][pc];
            fprintf(out, "word_%u:\n"
                         "    if (!scu_dsp_program_ready(dsp, through, UINT32_C(0x%08" PRIx32 "))) return true;\n"
                         "    if (!scu_dsp_program_step(dsp, %u, UINT32_C(0x%08" PRIx32 "))) return false;\n",
                    pc, word, pc, word);
            if ((word >> 28) == 12)
                fputs("    if (dsp->dma_count) return true;\n", out);
            fputs("    if (!scu_dsp_executing(dsp)) return true;\n", out);
            if (pc < 255)
                fprintf(out, "    if (scu_dsp_program_pc(dsp) != %u) goto resume;\n", pc + 1);
        }
        fputs("    goto resume;\n}\n\n", out);
    }
    fputs("static const SaturnScuDspProgram programs[] = {\n", out);
    for (size_t image = 0; image < count; ++image) {
        fputs("    {.words = {\n", out);
        for (unsigned pc = 0; pc < 256; ++pc) {
            if (programs[image][pc])
                fprintf(out, "        [%u] = UINT32_C(0x%08" PRIx32 "),\n", pc, programs[image][pc]);
        }
        fprintf(out, "    }, .run = run_%zu},\n", image);
    }
    fputs("};\n\nconst SaturnScuDspCatalog saturn_scu_dsp_catalog = {\n"
          "    .programs = programs, .program_count = sizeof(programs) / sizeof(*programs)\n};\n", out);
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        fputs("usage: saturn_scu_dsp_aot <output.c> <program.bin> [...]\n", stderr);
        return 1;
    }
    const size_t inputs = (size_t)(argc - 2);
    if (inputs > SIZE_MAX / (256 * sizeof(uint32_t)))
        return 1;
    const size_t capacity = inputs * 256;
    uint32_t *words = calloc(capacity, sizeof(*words));
    uint32_t (*programs)[256] = calloc(inputs, sizeof(*programs));
    if (!words || !programs) {
        free(programs);
        free(words);
        return 1;
    }
    size_t count = 0;
    for (int i = 2; i < argc; ++i) {
        uint8_t data[1025];
        FILE *input = fopen(argv[i], "rb");
        if (!input) {
            perror(argv[i]);
            free(programs);
            free(words);
            return 1;
        }
        const size_t amount = fread(data, 1, sizeof(data), input);
        const int failed = ferror(input);
        fclose(input);
        if (failed || !amount || amount > 1024 || amount % 4) {
            fprintf(stderr, "%s must contain 1 to 256 big-endian DSP words\n", argv[i]);
            free(programs);
            free(words);
            return 1;
        }
        for (size_t offset = 0; offset < amount; offset += 4) {
            const uint32_t word = (uint32_t)data[offset] << 24 | (uint32_t)data[offset + 1] << 16 |
                                  (uint32_t)data[offset + 2] << 8 | data[offset + 3];
            words[count++] = word;
            programs[i - 2][offset / 4] = word;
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
        free(programs);
        free(words);
        return 1;
    }
    fputs("#include \"scu_dsp_ops.h\"\n\n", out);
    fputs("#ifdef SATURNLLR_FUNCTION_CPU\n", out);
    emit_programs(out, (const uint32_t (*)[256])programs, inputs);
    fputs("#else\n", out);
    for (size_t i = 0; i < unique; ++i)
        fprintf(out, "static bool op_%08" PRIx32 "(SaturnScuDsp *dsp)\n"
                     "{\n    return saturn_scu_dsp_execute(dsp, UINT32_C(0x%08" PRIx32 "));\n}\n\n",
                words[i], words[i]);
    fputs("static const SaturnScuDspEntry entries[] = {\n", out);
    for (size_t i = 0; i < unique; ++i)
        fprintf(out, "    {UINT32_C(0x%08" PRIx32 "), op_%08" PRIx32 "},\n", words[i], words[i]);
    fputs("};\n\nconst SaturnScuDspCatalog saturn_scu_dsp_catalog = {\n"
          "    .entries = entries, .count = sizeof(entries) / sizeof(*entries)\n};\n#endif\n", out);
    const int failed = ferror(out);
    const int closed = fclose(out);
    free(programs);
    free(words);
    return failed || closed != 0;
}
