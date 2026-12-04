#include "scu_dsp.h"
#include "scu_dsp_ops.h"

#include <string.h>

enum { SCU_DSP_ADDRESS_MASK = 0x07ffffff };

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
#ifdef SATURNLLR_FUNCTION_CPU
    if (!catalog || !catalog->programs || !catalog->program_count)
        return false;
    for (size_t i = 0; i < catalog->program_count; ++i)
        if (!catalog->programs[i].run)
            return false;
#else
    if (!catalog || !catalog->entries || !catalog->count)
        return false;
    for (size_t i = 0; i < catalog->count; ++i) {
        if (!catalog->entries[i].execute || (i && catalog->entries[i - 1].word >= catalog->entries[i].word))
            return false;
    }
#endif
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
        if (bank == 4) {
            dsp->program[dsp->dma_program_index++] = value;
#ifdef SATURNLLR_FUNCTION_CPU
            dsp->bound = NULL;
#endif
        } else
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
        if (dsp->dma_count && scu_dsp_needs_dma_bank(dsp, word)) {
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
        if (!execute) {
#ifdef SATURNLLR_STOP_ON_MISS
            return SATURN_SCU_DSP_MISS;
#else
            if (!saturn_scu_dsp_execute(dsp, word))
                return SATURN_SCU_DSP_UNSUPPORTED;
            ++dsp->interpreted_steps;
#endif
        } else {
            if (!execute(dsp))
                return SATURN_SCU_DSP_UNSUPPORTED;
            ++dsp->native_steps;
        }
#endif
        dsp->single_step = false;
        executing = (dsp->flags & SCU_DSP_EXEC) && !dsp->paused;
        dsp->deadline = executing ? dsp->deadline + SCU_DSP_CLOCKS : 0;
    }
}

#ifdef SATURNLLR_FUNCTION_CPU
static bool bind_program(SaturnScuDsp *dsp)
{
    if (dsp->bound)
        return true;
    if (dsp->catalog) {
        for (size_t i = 0; i < dsp->catalog->program_count; ++i) {
            const SaturnScuDspProgram *program = &dsp->catalog->programs[i];
            if (memcmp(program->words, dsp->program, sizeof(dsp->program)) == 0) {
                dsp->bound = program;
                return true;
            }
        }
    }
    dsp->executed_pc = scu_dsp_program_pc(dsp);
    return false;
}

static SaturnScuDspResult run_due(SaturnScuDsp *dsp, uint64_t clocks,
                                    SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user)
{
    for (;;) {
        const bool run = scu_dsp_executing(dsp) && dsp->deadline <= clocks;
        const bool transfer = dsp->dma_count && dsp->dma_deadline <= clocks;
        if (transfer && (!run || dsp->dma_deadline <= dsp->deadline)) {
            if (!dma_word(dsp, read, write, user))
                return SATURN_SCU_DSP_UNSUPPORTED;
            continue;
        }
        if (!run)
            return SATURN_SCU_DSP_OK;
        if (!bind_program(dsp)) {
#ifdef SATURNLLR_STOP_ON_MISS
            return SATURN_SCU_DSP_MISS;
#else
            return saturn_scu_dsp_advance(dsp, clocks, read, write, user);
#endif
        }
        const uint64_t through = transfer ? dsp->dma_deadline - 1 : clocks;
        if (!dsp->bound->run(dsp, through))
            return SATURN_SCU_DSP_UNSUPPORTED;
    }
}

uint64_t saturn_scu_dsp_next_event(const SaturnScuDsp *dsp, const SaturnScuDspEvent *event, uint64_t clocks)
{
    if (event->publish_at)
        return event->publish_at;
    if (dsp->dma_count)
        return dsp->dma_deadline;
    return scu_dsp_executing(dsp) ? clocks : UINT64_MAX;
}

SaturnScuDspResult saturn_scu_dsp_run_events(SaturnScuDsp *dsp, SaturnScuDspEvent *event, uint64_t clocks,
                                            bool observe, SaturnScuDmaRead read, SaturnScuDmaWrite write, void *user)
{
    if (event->publish_at && event->publish_at <= clocks) {
        *dsp = event->next;
        event->publish_at = 0;
    }
    if (event->publish_at && !observe)
        return SATURN_SCU_DSP_OK;
    if (scu_dsp_executing(dsp) && !dsp->deadline)
        dsp->deadline = clocks + SCU_DSP_CLOCKS;
    const SaturnScuDspResult status = run_due(dsp, clocks, read, write, user);
    if (status != SATURN_SCU_DSP_OK || observe || !scu_dsp_executing(dsp) || !dsp->bound)
        return status;
    if (!bind_program(dsp))
        return SATURN_SCU_DSP_MISS;

    /* Private state can run ahead. Publish it at the DMA instruction, the
       completion interrupt, or the end of a bounded slice of a long loop. */
    uint64_t last = dsp->deadline + 4095 * SCU_DSP_CLOCKS;
    if (dsp->dma_count && dsp->dma_deadline <= last)
        last = dsp->dma_deadline - 1;
    if (last < dsp->deadline)
        return SATURN_SCU_DSP_OK;
    event->next = *dsp;
    if (!dsp->bound->run(&event->next, last)) {
        dsp->executed_pc = event->next.executed_pc;
        return SATURN_SCU_DSP_UNSUPPORTED;
    }
    const uint64_t retired = event->next.native_steps - dsp->native_steps;
    if (retired)
        event->publish_at = dsp->deadline + (retired - 1) * SCU_DSP_CLOCKS;
    return SATURN_SCU_DSP_OK;
}
#endif
