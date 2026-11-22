#ifndef SATURNLLR_SCSP_DSP_OPS_H
#define SATURNLLR_SCSP_DSP_OPS_H

#include "scsp.h"
#include "memory.h"

static inline int32_t dsp_signed(uint32_t bits, unsigned width)
{
    const uint32_t sign = UINT32_C(1) << (width - 1);
    return (int32_t)((bits & (sign * 2 - 1)) ^ sign) - (int32_t)sign;
}

static inline int32_t dsp_shift_right(int64_t value, unsigned amount)
{
    if (value >= 0)
        return (int32_t)(value >> amount);
    return -(int32_t)((-value + (INT64_C(1) << amount) - 1) >> amount);
}

static inline unsigned dsp_field(uint64_t word, unsigned bit, unsigned mask)
{
    return (unsigned)(word >> bit) & mask;
}

static inline uint32_t dsp_read_data(const SaturnScsp *sound, unsigned offset, unsigned index)
{
    const uint16_t *pair = sound->dsp_data + offset + index * 2;
    return (uint32_t)pair[0] << 16 | pair[1];
}

static inline void dsp_write_data(SaturnScsp *sound, unsigned offset, unsigned index, uint32_t value)
{
    uint16_t *pair = sound->dsp_data + offset + index * 2;
    pair[0] = (uint16_t)(value >> 16);
    pair[1] = (uint16_t)value;
}

static inline unsigned dsp_ring_words(const SaturnScsp *sound)
{
    return 8192u << ((sound->dsp_ring >> 7) & 3);
}

static inline uint16_t dsp_pack(int32_t value)
{
    const uint32_t sample = (uint32_t)value & 0xffffff;
    const uint32_t sign = sample >> 23;
    uint32_t transitions = (sample ^ (sample << 1)) & 0xffffff;
    unsigned exponent = 0;
    while (exponent < 12 && !(transitions & 0x800000)) {
        transitions <<= 1;
        ++exponent;
    }
    const unsigned shift = exponent < 12 ? exponent : 11;
    const unsigned mantissa = ((sample << shift) >> 11) & 0x7ff;
    return (uint16_t)((sign << 15) | (exponent << 11) | mantissa);
}

static inline int32_t dsp_unpack(uint16_t value)
{
    const unsigned exponent = (value >> 11) & 15;
    const unsigned sign = value >> 15;
    const unsigned lead = exponent < 12 ? sign ^ 1 : sign;
    const uint32_t sample = ((uint32_t)(value & 0x7ff) << 11) | (sign << 23) | (lead << 22);
    return dsp_shift_right(dsp_signed(sample, 24), exponent < 12 ? exponent : 11);
}

static inline void dsp_finish_bus_transfer(SaturnScsp *sound)
{
    SaturnScspDspState *dsp = &sound->dsp;
    const bool mapped = dsp->transfer_address < SATURN_SCSP_RAM_SIZE / 2;
    if (dsp->read_pending) {
        const uint16_t sample = mapped ? (uint16_t)saturn_read_be(sound->ram + dsp->transfer_address * 2, 2) : 0;
        const int32_t value = dsp->read_pending == 2 ? dsp_signed(sample, 16) * 256 : dsp_unpack(sample);
        dsp->read_value = (uint32_t)value & 0xffffff;
    } else if (dsp->write_pending && mapped) {
#ifdef SATURNLLR_BLOCK_AUDIO
        saturn_scsp_store_ram(sound, dsp->transfer_address * 2, 2, dsp->write_value);
#else
        saturn_write_be(sound->ram + dsp->transfer_address * 2, 2, dsp->write_value);
#endif
    }
    dsp->read_pending = 0;
    dsp->write_pending = false;
}

/* SCSP DSP register fields and transfer latency follow the Saturn hardware
 * observations documented in Mednafen's SCSP DSP notes. Each call advances
 * one microinstruction. Constant words also serve compiled catalog entries. */
#if defined(_MSC_VER)
static __forceinline
#elif defined(__GNUC__) || defined(__clang__)
static inline __attribute__((always_inline))
#else
static inline
#endif
void saturn_scsp_dsp_execute(SaturnScsp *sound, uint64_t word)
{
    SaturnScspDspState *dsp = &sound->dsp;
    const unsigned input = dsp_field(word, 38, 63);
    if (input < 32)
        dsp->input = dsp_read_data(sound, SATURN_DSP_MEMS, input);
    else if (input < 48)
        dsp->input = dsp_read_data(sound, SATURN_DSP_MIXS, input - 32) << 4;
    else if (input < 50)
        dsp->input = (uint32_t)(uint16_t)sound->external_audio[input - 48] << 8;

    const unsigned y_select = dsp_field(word, 45, 3);
    uint32_t y;
    switch (y_select) {
    case 0: y = dsp->fraction; break;
    case 1: y = sound->dsp_coefficients[dsp_field(word, 9, 63)] >> 3; break;
    case 2: y = dsp->previous_input >> 11; break;
    default: y = (dsp->previous_input >> 4) & 0xfff; break;
    }
    if (dsp_field(word, 19, 1))
        dsp->previous_input = dsp->input & 0xffffff;

    const unsigned shift_mode = dsp_field(word, 20, 3);
    const int32_t accumulator = dsp_signed(dsp->accumulator, 26);
    int32_t shifted = accumulator * (shift_mode == 1 || shift_mode == 2 ? 2 : 1);
    if (shift_mode < 2)
        shifted = shifted > 0x7fffff ? 0x7fffff : shifted < -0x800000 ? -0x800000 : shifted;
    else
        shifted = dsp_signed((uint32_t)shifted, 24);
    const uint32_t output = (uint32_t)shifted & 0xffffff;
    if (dsp_field(word, 22, 1))
        dsp->fraction = shift_mode == 3 ? output & 0xfff : output >> 11;

    const unsigned temp_index = (dsp_field(word, 56, 127) + dsp->counter) & 127;
    const int32_t temporary = dsp_signed(dsp_read_data(sound, 0, temp_index), 24);
    const int32_t x = dsp_field(word, 47, 1) ? dsp_signed(dsp->input, 24) : temporary;
    int32_t addend = dsp_field(word, 16, 1) ? accumulator : temporary;
    if (dsp_field(word, 17, 1))
        addend = 0;
    else if (dsp_field(word, 18, 1))
        addend = -addend;
    const int32_t product = dsp_shift_right((int64_t)x * dsp_signed(y, 13), 12);
    dsp->accumulator = (uint32_t)(product + addend) & 0x3ffffff;

    if (dsp_field(word, 28, 1))
        sound->dsp_data[SATURN_DSP_EFFECT + dsp_field(word, 24, 15)] = (uint16_t)(output >> 8);
    if (dsp_field(word, 55, 1))
        dsp_write_data(sound, 0, (dsp_field(word, 48, 127) + dsp->counter) & 127, output);
    if (dsp_field(word, 37, 1))
        dsp_write_data(sound, SATURN_DSP_MEMS, dsp_field(word, 32, 31), dsp->read_value);

    if (dsp->read_pending || dsp->write_pending)
        dsp_finish_bus_transfer(sound);
    if (dsp_field(word, 29, 3)) {
        const bool linear = dsp_field(word, 8, 1) != 0;
        uint32_t address = sound->dsp_addresses[dsp_field(word, 2, 31)] + dsp_field(word, 0, 1);
        if (dsp_field(word, 1, 1))
            address += (uint32_t)dsp_signed(dsp->address_offset, 12);
        if (dsp_field(word, 31, 1))
            address &= 0xffff;
        else
            address = (address + dsp->counter) & (dsp_ring_words(sound) - 1);
        dsp->transfer_address = (address + (sound->dsp_ring & 127u) * 4096) & 0x7ffff;
        if (dsp_field(word, 29, 1))
            dsp->read_pending = linear ? 2 : 1;
        else {
            dsp->write_pending = true;
            dsp->write_value = linear ? (uint16_t)(output >> 8) : dsp_pack(shifted);
        }
    }
    if (dsp_field(word, 23, 1))
        dsp->address_offset = ((shift_mode == 3 ? output >> 12 : dsp->input >> 16) & 0xfff);
}

#endif
