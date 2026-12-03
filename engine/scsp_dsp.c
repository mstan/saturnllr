#include "scsp_dsp_ops.h"

#include <string.h>

uint64_t saturn_scsp_dsp_opcode(const SaturnScsp *sound, unsigned step)
{
    const uint16_t *words = sound->dsp_program + 4 * step;
    return (uint64_t)words[0] << 48 | (uint64_t)words[1] << 32 | (uint64_t)words[2] << 16 | words[3];
}

bool saturn_scsp_dsp_catalog_valid(const SaturnScspDspCatalog *catalog)
{
    if (!catalog)
        return true;
    if (catalog->count && !catalog->entries)
        return false;
    if (catalog->program_count && !catalog->programs)
        return false;
    for (size_t i = 0; i < catalog->program_count; ++i) {
        if (!catalog->programs[i].execute)
            return false;
    }
    uint64_t previous = 0;
    for (size_t i = 0; i < catalog->count; ++i) {
        const SaturnScspDspEntry *entry = &catalog->entries[i];
        if (entry->opcode <= previous || !entry->execute)
            return false;
        previous = entry->opcode;
    }
    return true;
}

#ifdef SATURNLLR_BLOCK_AUDIO
static void zero_program(SaturnScsp *sound)
{
    /* Zero words read the same inputs and assign the same accumulator.
       The first word also finishes any bus transfer from the previous sample. */
    saturn_scsp_dsp_execute(sound, 0);
}

static bool resolve_program(SaturnScsp *sound)
{
    uint64_t image[SATURN_SCSP_DSP_STEPS];
    uint64_t nonzero = 0;
    for (unsigned step = 0; step < SATURN_SCSP_DSP_STEPS; ++step) {
        image[step] = saturn_scsp_dsp_opcode(sound, step);
        nonzero |= image[step];
    }
    if (!nonzero) {
        sound->dsp_block = zero_program;
        sound->dsp_program_dirty = false;
        return true;
    }

    const SaturnScspDspCatalog *catalog = sound->dsp_catalog;
    size_t best_prefix = 0;
    if (catalog) {
        for (size_t i = 0; i < catalog->program_count; ++i) {
            const SaturnScspDspProgram *program = &catalog->programs[i];
            if (!memcmp(image, program->opcodes, sizeof(image))) {
                sound->dsp_block = program->execute;
                sound->dsp_program_dirty = false;
                return true;
            }
            unsigned prefix = 0;
            while (prefix < SATURN_SCSP_DSP_STEPS && image[prefix] == program->opcodes[prefix])
                ++prefix;
            if (prefix > best_prefix)
                best_prefix = prefix;
        }
    }
    sound->dsp_miss = (unsigned)best_prefix + 1;
#ifndef SATURNLLR_STOP_ON_MISS
    sound->dsp_block = NULL;
    sound->dsp_program_dirty = false;
    return true;
#else
    return false;
#endif
}
#elif !defined(SATURNLLR_SH2_INTERPRETER)
static SaturnScspDspStep find_step(const SaturnScspDspCatalog *catalog, uint64_t opcode)
{
    if (!catalog)
        return NULL;
    size_t first = 0, limit = catalog->count;
    while (first < limit) {
        const size_t middle = first + (limit - first) / 2;
        const SaturnScspDspEntry *entry = &catalog->entries[middle];
        if (opcode == entry->opcode)
            return entry->execute;
        if (entry->opcode < opcode)
            first = middle + 1;
        else
            limit = middle;
    }
    return NULL;
}

static bool resolve_program(SaturnScsp *sound)
{
    for (unsigned i = 0; i < sizeof(sound->dsp_steps) / sizeof(sound->dsp_steps[0]); ++i) {
        const uint64_t opcode = saturn_scsp_dsp_opcode(sound, i);
        sound->dsp_steps[i] = opcode ? find_step(sound->dsp_catalog, opcode) : NULL;
        if (opcode && !sound->dsp_steps[i]) {
            sound->dsp_miss = i + 1;
#ifdef SATURNLLR_STOP_ON_MISS
            return false;
#endif
        }
    }
    sound->dsp_program_dirty = false;
    return true;
}
#endif

void saturn_scsp_dsp_input(SaturnScsp *sound, unsigned input, int32_t value)
{
    const uint32_t sum = dsp_read_data(sound, SATURN_DSP_MIXS, input) + (uint32_t)value;
    dsp_write_data(sound, SATURN_DSP_MIXS, input, sum & 0xfffff);
}

bool saturn_scsp_run_dsp(SaturnScsp *sound)
{
    if (sound->dsp_touched) {
#ifdef SATURNLLR_BLOCK_AUDIO
        if ((!sound->dsp_block || sound->dsp_program_dirty) && !resolve_program(sound))
            return false;
        if (sound->dsp_block) {
            sound->dsp_block(sound);
            sound->dsp_native_steps += SATURN_SCSP_DSP_STEPS;
        } else {
            for (unsigned i = 0; i < SATURN_SCSP_DSP_STEPS; ++i)
                saturn_scsp_dsp_execute(sound, saturn_scsp_dsp_opcode(sound, i));
            sound->dsp_interpreted_steps += SATURN_SCSP_DSP_STEPS;
        }
#elif defined(SATURNLLR_SH2_INTERPRETER)
        for (unsigned i = 0; i < sizeof(sound->dsp_program) / (4 * sizeof(uint16_t)); ++i)
            saturn_scsp_dsp_execute(sound, saturn_scsp_dsp_opcode(sound, i));
        sound->dsp_interpreted_steps += SATURN_SCSP_DSP_STEPS;
#else
        if (sound->dsp_program_dirty && !resolve_program(sound))
            return false;
        for (unsigned i = 0; i < sizeof(sound->dsp_steps) / sizeof(sound->dsp_steps[0]); ++i) {
            if (sound->dsp_steps[i]) {
                sound->dsp_steps[i](sound);
                ++sound->dsp_native_steps;
            } else {
                saturn_scsp_dsp_execute(sound, saturn_scsp_dsp_opcode(sound, i));
                ++sound->dsp_interpreted_steps;
            }
        }
#endif
        sound->dsp_retired_steps += sizeof(sound->dsp_program) / (4 * sizeof(uint16_t));
    }
    if (!sound->dsp.counter)
        sound->dsp.counter = dsp_ring_words(sound);
    --sound->dsp.counter;
    memset(sound->dsp_data + SATURN_DSP_MIXS, 0, (SATURN_DSP_EFFECT - SATURN_DSP_MIXS) * sizeof(uint16_t));
    return true;
}
