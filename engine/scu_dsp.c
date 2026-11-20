#include "scu_dsp.h"
#include "scu_dsp_ops.h"

enum { SCU_DSP_CLOCKS = 2, SCU_DSP_ADDRESS_MASK = 0x07ffffff };

uint32_t saturn_scu_dsp_read_control(SaturnScuDsp *dsp)
{
    const uint32_t value = dsp->flags | dsp->pc;
    dsp->flags &= ~(uint32_t)SCU_DSP_END;
    return value;
}

void saturn_scu_dsp_write_control(SaturnScuDsp *dsp, uint32_t value)
{
    const bool was_running = (dsp->flags & SCU_DSP_EXEC) != 0;
    const bool execute = (value & SCU_DSP_EXEC) != 0;
    dsp->flags = (dsp->flags & ~(uint32_t)(SCU_DSP_EXEC | SCU_DSP_END)) |
                 (value & (SCU_DSP_EXEC | SCU_DSP_END));
    if (value & SCU_DSP_LOAD_PC) {
        dsp->pc = (uint8_t)value;
        dsp->delayed = false;
    }
    if (!was_running || !execute || (value & SCU_DSP_RESUME))
        dsp->paused = false;
    if (execute && (value & SCU_DSP_PAUSE))
        dsp->paused = true;
    dsp->single_step = !execute && (value & SCU_DSP_STEP) != 0;
    if (!execute || !was_running || dsp->paused)
        dsp->deadline = 0;
}

bool saturn_scu_dsp_catalog_valid(const SaturnScuDspCatalog *catalog)
{
    if (!catalog || !catalog->entries || !catalog->count)
        return false;
    for (size_t i = 0; i < catalog->count; ++i) {
        if (!catalog->entries[i].execute || (i && catalog->entries[i - 1].word >= catalog->entries[i].word))
            return false;
    }
    return true;
}

#ifndef SATURNLLR_SH2_INTERPRETER
static SaturnScuDspStep find_native(const SaturnScuDspCatalog *catalog, uint32_t word)
{
    if (!catalog)
        return NULL;
    size_t first = 0, end = catalog->count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2;
        const SaturnScuDspEntry *entry = &catalog->entries[middle];
        if (entry->word == word)
            return entry->execute;
        if (entry->word < word)
            first = middle + 1;
        else
            end = middle;
    }
    return NULL;
}
#endif

static bool dma_word(SaturnScuDsp *dsp, SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user)
{
    const unsigned bank = dsp->dma_bank;
    unsigned add = dsp->dma_add;
    const uint32_t address = dsp->dma_address;
    const unsigned offset = bank < 4 ? bank * 64 + dsp->counters[bank] : 0;
    if (dsp->dma_write) {
        const uint32_t value = dsp->data[offset];
        if (address >= 0x05a00000 && address < 0x05fe0000) {
            if (!write(user, address, 2, value >> 16) || !write(user, address + add, 2, value & 0xffff))
                return false;
            add *= 2;
        } else if (!write(user, address, 4, value)) {
            return false;
        }
    } else {
        uint32_t value;
        if (!read(user, address, 4, &value))
            return false;
        if (bank == 4)
            dsp->program[dsp->dma_program_index++] = value;
        else
            dsp->data[offset] = value;
    }
    if (bank < 4)
        dsp->counters[bank] = (dsp->counters[bank] + 1) & 63;
    dsp->dma_address = (address + add) & SCU_DSP_ADDRESS_MASK;
    if (--dsp->dma_count) {
        dsp->dma_deadline += SCU_DSP_CLOCKS;
    } else {
        dsp->dma_deadline = 0;
        if (!dsp->dma_hold) {
            uint32_t *address_reg = dsp->dma_write ? &dsp->write_address : &dsp->read_address;
            const uint32_t mask = SCU_DSP_ADDRESS_MASK >> 2;
            *address_reg = (*address_reg & ~mask) | (dsp->dma_address >> 2);
        }
        dsp->flags &= ~(uint32_t)SCU_DSP_TRANSFER;
    }
    return true;
}

static bool instruction_needs_dma_bank(const SaturnScuDsp *dsp, uint32_t word)
{
    if ((word >> 28) == 12)
        return true;
    const unsigned bank = dsp->dma_bank;
    if (bank >= 4)
        return false;
    if ((word >> 30) == 2) {
        const unsigned destination = (word >> 26) & 15;
        return destination == bank && (!(word & 0x02000000) || scu_dsp_condition(dsp, (word >> 19) & 63));
    }
    if ((word >> 30) != 0)
        return false;
    const bool read_x = (word & (1u << 25)) || ((word >> 23) & 3) == 3;
    const bool read_y = (word & (1u << 19)) || ((word >> 17) & 3) == 3;
    if ((read_x && ((word >> 20) & 3) == bank) || (read_y && ((word >> 14) & 3) == bank))
        return true;
    const unsigned mode = (word >> 12) & 3, destination = (word >> 8) & 15, source = word & 15;
    return ((mode == 1 || mode == 3) && (destination == bank || destination == 12 + bank)) ||
           (mode == 3 && source < 8 && (source & 3) == bank);
}

SaturnScuDspResult saturn_scu_dsp_advance(SaturnScuDsp *dsp, uint64_t clocks,
                                         SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user)
{
    bool executing = ((dsp->flags & SCU_DSP_EXEC) && !dsp->paused) || dsp->single_step;
    if (executing && !dsp->deadline)
        dsp->deadline = clocks + SCU_DSP_CLOCKS;
    for (;;) {
        const bool run = executing && dsp->deadline <= clocks;
        if (dsp->dma_count && dsp->dma_deadline <= clocks && (!run || dsp->dma_deadline <= dsp->deadline)) {
            if (!dma_word(dsp, read, write, user))
                return SATURN_SCU_DSP_UNSUPPORTED;
            continue;
        }
        if (!run)
            return SATURN_SCU_DSP_OK;
        const uint8_t pc = dsp->delayed ? dsp->delay_pc : dsp->pc;
        const uint32_t word = dsp->program[pc];
        if (dsp->dma_count && instruction_needs_dma_bank(dsp, word)) {
            /* The transfer engine owns its address and counters until the last word. */
            dsp->deadline = dsp->dma_deadline;
            continue;
        }
        dsp->executed_pc = pc;
        if (!dsp->delayed)
            ++dsp->pc;
        dsp->delayed = false;
#ifdef SATURNLLR_SH2_INTERPRETER
        if (!saturn_scu_dsp_execute(dsp, word))
            return SATURN_SCU_DSP_UNSUPPORTED;
        ++dsp->interpreted_steps;
#else
        const SaturnScuDspStep execute = find_native(dsp->catalog, word);
        if (!execute)
            return SATURN_SCU_DSP_MISS;
        if (!execute(dsp))
            return SATURN_SCU_DSP_UNSUPPORTED;
        ++dsp->native_steps;
#endif
        dsp->single_step = false;
        executing = (dsp->flags & SCU_DSP_EXEC) && !dsp->paused;
        dsp->deadline = executing ? dsp->deadline + SCU_DSP_CLOCKS : 0;
    }
}
