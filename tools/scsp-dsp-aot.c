#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

enum { DSP_STEPS = 128, BYTES_PER_STEP = 8, VARIANTS_PER_STEP = 10 };

static bool collect_program(const char *path, uint64_t *program, uint64_t *opcodes, size_t *count)
{
    uint8_t image[DSP_STEPS * BYTES_PER_STEP];
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        return false;
    }
    const bool valid = fread(image, 1, sizeof(image), file) == sizeof(image) &&
                       fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!valid) {
        fprintf(stderr, "Expected a 1024-byte SCSP program from %s\n", path);
        return false;
    }

    for (unsigned step = 0; step < DSP_STEPS; ++step) {
        uint64_t word = 0;
        for (unsigned i = 0; i < BYTES_PER_STEP; ++i)
            word = word << 8 | image[step * BYTES_PER_STEP + i];
        program[step] = word;

        /* Program RAM is written one 16-bit lane at a time. Include partial
         * words that can appear while copying from or clearing to zero. */
        for (unsigned first = 0; first < 4; ++first) {
            for (unsigned last = first; last < 4; ++last) {
                const uint64_t lanes = (UINT64_MAX >> (16 * first)) & (UINT64_MAX << (16 * (3 - last)));
                if (word & lanes)
                    opcodes[(*count)++] = word & lanes;
            }
        }
    }
    return true;
}

static int compare_opcode(const void *left, const void *right)
{
    const uint64_t a = *(const uint64_t *)left;
    const uint64_t b = *(const uint64_t *)right;
    return a < b ? -1 : a > b;
}

static void emit_programs(FILE *file, const uint64_t *programs, size_t inputs)
{
    for (size_t i = 0; i < inputs; ++i) {
        const uint64_t *program = programs + i * DSP_STEPS;
        fprintf(file, "static void dsp_program_%zu(SaturnScsp *sound)\n{\n", i);
        for (unsigned step = 0; step < DSP_STEPS; ++step) {
            /* After the first all-zero instruction, further zero words
               have no effect until another instruction changes the inputs. */
            if (step && !program[step - 1] && !program[step])
                continue;
            fprintf(file, "    saturn_scsp_dsp_execute(sound, UINT64_C(0x%016" PRIx64 "));\n", program[step]);
        }
        fputs("}\n\n", file);
    }
    fputs("static const SaturnScspDspProgram programs[] = {\n", file);
    for (size_t i = 0; i < inputs; ++i) {
        const uint64_t *program = programs + i * DSP_STEPS;
        fputs("    {.opcodes = {\n", file);
        for (unsigned step = 0; step < DSP_STEPS; ++step)
            fprintf(file, "        UINT64_C(0x%016" PRIx64 "),\n", program[step]);
        fprintf(file, "    }, .execute = dsp_program_%zu},\n", i);
    }
    fputs("};\n\nconst SaturnScspDspCatalog saturn_sound_dsp_catalog = {\n"
          "    .programs = programs, .program_count = sizeof(programs) / sizeof(programs[0])\n};\n", file);
}

static bool emit_catalog(const char *path, const uint64_t *opcodes, size_t count,
                         const uint64_t *programs, size_t inputs)
{
    FILE *file = fopen(path, "wb");
    if (!file) {
        perror(path);
        return false;
    }
    fputs("#include \"scsp_dsp_ops.h\"\n\n#ifdef SATURNLLR_BLOCK_AUDIO\n", file);
    emit_programs(file, programs, inputs);
    fputs("#else\n", file);
    for (size_t i = 0; i < count; ++i) {
        fprintf(file, "static void dsp_step_%zu(SaturnScsp *sound)\n"
                      "{\n    saturn_scsp_dsp_execute(sound, UINT64_C(0x%016" PRIx64 "));\n}\n", i, opcodes[i]);
    }
    if (count) {
        fputs("\nstatic const SaturnScspDspEntry entries[] = {\n", file);
        for (size_t i = 0; i < count; ++i)
            fprintf(file, "    {UINT64_C(0x%016" PRIx64 "), dsp_step_%zu},\n", opcodes[i], i);
        fputs("};\n\nconst SaturnScspDspCatalog saturn_sound_dsp_catalog = "
              "{.entries = entries, .count = sizeof(entries) / sizeof(entries[0])};\n", file);
    } else {
        fputs("const SaturnScspDspCatalog saturn_sound_dsp_catalog = {0};\n", file);
    }
    fputs("#endif\n", file);
    const bool good = !ferror(file);
    return fclose(file) == 0 && good;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fputs("usage: saturn-scsp-dsp-aot <output.c> <program.bin> [...]\n", stderr);
        return 2;
    }
    const size_t inputs = (size_t)(argc - 2);
    if (inputs > SIZE_MAX / (DSP_STEPS * VARIANTS_PER_STEP * sizeof(uint64_t)))
        return 2;
    uint64_t *opcodes = malloc(inputs * DSP_STEPS * VARIANTS_PER_STEP * sizeof(*opcodes));
    uint64_t *programs = malloc(inputs * DSP_STEPS * sizeof(*programs));
    if (!opcodes || !programs) {
        free(opcodes);
        free(programs);
        return 1;
    }
    size_t count = 0;
    for (int i = 2; i < argc; ++i) {
        if (!collect_program(argv[i], programs + (size_t)(i - 2) * DSP_STEPS, opcodes, &count)) {
            free(opcodes);
            free(programs);
            return 1;
        }
    }
    qsort(opcodes, count, sizeof(*opcodes), compare_opcode);
    size_t unique = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!unique || opcodes[i] != opcodes[unique - 1])
            opcodes[unique++] = opcodes[i];
    }
    const bool emitted = emit_catalog(argv[1], opcodes, unique, programs, inputs);
    free(opcodes);
    free(programs);
    return emitted ? 0 : 1;
}
