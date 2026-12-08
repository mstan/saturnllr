#include "scsp.h"
#include "memory.h"

#include <stdlib.h>
#include <string.h>

static const M68kStepModule *module_at(const SaturnScsp *sound, size_t index)
{
    return index ? sound->additional_programs[index - 1] : sound->program;
}

static uint32_t image_crc(const uint8_t *data, size_t bytes)
{
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
    }
    return ~crc;
}

static bool words_match(const SaturnScsp *sound, const M68kStepEntry *entry)
{
    const unsigned end = entry->pc + entry->word_count * 2u;
    if (end > sound->bound_ram_bytes)
        return false;
    for (unsigned w = 0; w < entry->word_count; ++w) {
        if (saturn_read_be(sound->ram + entry->pc + w * 2u, 2) != entry->words[w])
            return false;
    }
    return true;
}

bool saturn_scsp_bind_code(SaturnScsp *sound)
{
    const size_t ram_bytes = saturn_scsp_ram_capacity(sound);
    size_t bytes = 0;
    for (size_t i = 0; i <= sound->additional_program_count; ++i) {
        const M68kStepModule *module = module_at(sound, i);
        if (!module || module->image_base >= ram_bytes)
            continue;
        size_t end = module->image_base + (size_t)module->image_size;
        if (end > ram_bytes)
            end = ram_bytes;
        if (end > bytes)
            bytes = end;
    }

    const size_t words = bytes / 2;
    if (words != sound->bound_words) {
        const M68kStepEntry **index = words ? calloc(words, sizeof(*index)) : NULL;
        if (words && !index)
            return false;
        free(sound->bound_code);
        sound->bound_code = index;
        sound->bound_words = words;
    } else if (words) {
        memset(sound->bound_code, 0, words * sizeof(*sound->bound_code));
    }
    sound->bound_ram_bytes = ram_bytes;

    for (size_t i = 0; i <= sound->additional_program_count; ++i) {
        const M68kStepModule *module = module_at(sound, i);
        if (!module || module->image_base >= ram_bytes)
            continue;
        /* Sound uploads can overlay a known driver image or initialize data in
           its address range. Prove the surviving descriptors once at binding. */
        const bool intact = module->image_size <= ram_bytes - module->image_base &&
            image_crc(sound->ram + module->image_base, module->image_size) == module->image_crc32;
        for (size_t j = 0; j < module->count; ++j) {
            const M68kStepEntry *entry = &module->entries[j];
            const unsigned slot = entry->pc / 2;
            if (slot >= words)
                break;
            if (!sound->bound_code[slot] && (intact || words_match(sound, entry)))
                sound->bound_code[slot] = entry;
        }
    }
    return true;
}

const M68kStepEntry *saturn_scsp_bound_entry(const SaturnScsp *sound, uint32_t pc)
{
    if (pc >= SATURN_SCSP_RAM_WINDOW || (pc & 1))
        return NULL;
    const unsigned slot = (pc & (saturn_scsp_ram_capacity(sound) - 1)) / 2;
    return slot < sound->bound_words ? sound->bound_code[slot] : NULL;
}

void saturn_scsp_release_code(SaturnScsp *sound)
{
    free(sound->bound_code);
    sound->bound_code = NULL;
    sound->bound_words = sound->bound_ram_bytes = 0;
}

void saturn_scsp_store_ram(SaturnScsp *sound, unsigned offset, unsigned bytes, uint32_t value)
{
    uint8_t *const dest = sound->ram + offset;
    if (offset / 2 >= sound->bound_words) {
        saturn_write_be(dest, bytes, value);
        return;
    }
    if (saturn_read_be(dest, bytes) == (value & (UINT32_MAX >> (32 - 8 * bytes))))
        return;
    saturn_write_be(dest, bytes, value);
    const unsigned end = offset + bytes;
    const unsigned last = (end - 1) / 2;
    /* An entry can start before the store and consume it as an extension. */
    const unsigned reach = sizeof(((M68kStepEntry *)0)->words) / sizeof(uint16_t) - 1;
    const unsigned first = offset / 2 > reach ? offset / 2 - reach : 0;
    for (unsigned slot = first; slot <= last && slot < sound->bound_words; ++slot) {
        const M68kStepEntry *entry = sound->bound_code[slot];
        if (entry && entry->pc + 2u * entry->word_count > offset)
            sound->bound_code[slot] = NULL;
    }
}

static const M68kStepEntry *find_entry(const M68kStepModule *module, uint32_t pc)
{
    if (!module || pc < module->image_base || pc - module->image_base >= module->image_size)
        return NULL;
    size_t first = 0, last = module->count;
    while (first < last) {
        const size_t mid = first + (last - first) / 2;
        const M68kStepEntry *entry = &module->entries[mid];
        if (entry->pc == pc)
            return entry;
        if (entry->pc < pc)
            first = mid + 1;
        else
            last = mid;
    }
    return NULL;
}

M68kStepResult saturn_scsp_run_bound_code(SaturnScsp *sound, uint64_t until_cycle)
{
    if (sound->bound_ram_bytes != saturn_scsp_ram_capacity(sound) && !saturn_scsp_bind_code(sound))
        return M68K_STEP_UNSUPPORTED;
    const uint64_t before = sound->cpu.state.instructions;
    const M68kStepResult result = m68k_step_execute_bound_block(&sound->cpu, sound->bound_code,
                                                               sound->bound_words, until_cycle);
    sound->cpu_native_steps += sound->cpu.state.instructions - before;
    if (sound->result != M68K_STEP_OK)
        return sound->result;
    if (result != M68K_STEP_MISS)
        return result;

    const uint32_t pc = sound->cpu.state.regs.PC;
    /* Rebind only if the indexed address was invalidated or uploaded since
       the program started. A different byte sequence has no native binding. */
    for (size_t i = 0; i <= sound->additional_program_count; ++i) {
        const M68kStepEntry *entry = find_entry(module_at(sound, i), pc);
        if (!(pc & 1) && pc / 2 < sound->bound_words && entry && words_match(sound, entry)) {
            sound->bound_code[pc / 2] = entry;
            return M68K_STEP_OK;
        }
    }
    /* No matching live code: execute one instruction and retry native
       dispatch on the next sound CPU turn. Never cache an unguarded binding. */
#ifndef SATURNLLR_STOP_ON_MISS
    const uint64_t fallback_before = sound->cpu.state.instructions;
    const M68kStepResult fallback = saturn_m68k_interpret(&sound->cpu);
    sound->cpu_interpreted_steps += sound->cpu.state.instructions - fallback_before;
    return fallback;
#else
    return M68K_STEP_MISS;
#endif
}
