#include "scsp.h"
#include "perf.h"
#include "memory.h"

#include <math.h>

enum {
    PHASE_UNIT = 4096, ENV_UNIT = 65536, ENV_MAX = 1023 * ENV_UNIT, GAIN_UNIT = 32768,
    SLOT_KEY_ON = 0x0800, SLOT_KEY_EXECUTE = 0x1000, HOLD = 0x20,
    MEM4MB = 0x0200, DIRECT = 0x0100, STACK_WRITE_INHIBIT = 0x0200,
    LFO_RESET = 0x8000, LFO_PITCH = 0, LFO_AMPLITUDE = 1,
    SOURCE_RAM = 0, SOURCE_NOISE = 1, SOURCE_PROHIBITED = 3
};
#define SOURCE(control) ((control) >> 7 & 3) /* SSCTL. The one value left, 2, is a constant 0. */

/* SCSP envelope timing data from MAME's src/devices/sound/scsp.cpp.
 * See THIRD_PARTY_NOTICES.md. The two fastest attacks rise immediately. */
static const double attack_ms[64] = {
    0, 0, 8100, 6900, 6000, 4800, 4000, 3400, 3000, 2400, 2000, 1700, 1500, 1200, 1000, 860,
    760, 600, 500, 430, 380, 300, 250, 220, 190, 150, 130, 110, 95, 76, 63, 55,
    47, 38, 31, 27, 24, 19, 15, 13, 12, 9.4, 7.9, 6.8, 6.0, 4.7, 3.8, 3.4,
    3.0, 2.4, 2.0, 1.8, 1.6, 1.3, 1.1, 0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, 0, 0
};

static const double decay_ms[64] = {
    0, 0, 118200, 101300, 88600, 70900, 59100, 50700, 44300, 35500, 29600, 25300, 22200, 17700, 14800, 12700,
    11100, 8900, 7400, 6300, 5500, 4400, 3700, 3200, 2800, 2200, 1800, 1600, 1400, 1100, 920, 790,
    690, 550, 460, 390, 340, 270, 230, 200, 170, 140, 110, 98, 85, 68, 57, 49,
    43, 34, 28, 25, 22, 18, 14, 12, 11, 8.5, 7.1, 6.1, 5.4, 4.3, 3.6, 3.1
};

void saturn_scsp_init_voices(SaturnScsp *sound)
{
    sound->noise = 1;
    for (unsigned i = 2; i < 64; ++i) {
        const double scale = ENV_MAX * 1000.0 / 44100.0;
        sound->envelope_step[0][i] = attack_ms[i] ? (int32_t)(scale / attack_ms[i]) : ENV_MAX;
        sound->envelope_step[1][i] = (int32_t)(scale / decay_ms[i]);
    }
    double level = 1.0;
    for (int i = 1023; i >= 0; --i) {
        sound->envelope_gain[i] = (uint16_t)(level * GAIN_UNIT);
        level *= 0.9892646718; /* 3/32 dB per step. */
    }
    static const double attenuation[8] = {
        0.9549925860, 0.9120108394, 0.8413951416, 0.7079457844,
        0.5011872336, 0.2511886432, 0.0630957344, 0.0039810717
    };
    for (unsigned i = 0; i < 256; ++i) {
        level = 1.0;
        for (unsigned bit = 0; bit < 8; ++bit)
            if (i & (1u << bit))
                level *= attenuation[bit];
        sound->total_gain[i] = (uint16_t)(level * GAIN_UNIT);
    }
    /* SCSP manual tables 4.21 and 4.24 define the LFO frequencies and depths. */
    static const double pitch_cents[8] = {0, 7, 13.5, 27, 55, 112, 230, 494};
    static const double amplitude_db[8] = {0, 0.4, 0.8, 1.5, 3, 6, 12, 24};
    for (unsigned depth = 1; depth < 8; ++depth) {
        const double pitch_step = pow(2.0, pitch_cents[depth] / (1200.0 * 128));
        const double amplitude_step = pow(10.0, -amplitude_db[depth] / (20.0 * 256));
        double pitch = pow(2.0, -pitch_cents[depth] / 1200.0);
        double amplitude = 1.0;
        for (unsigned i = 0; i < 256; ++i) {
            sound->lfo_gain[LFO_PITCH][depth][i] = (uint16_t)(pitch * GAIN_UNIT + 0.5);
            sound->lfo_gain[LFO_AMPLITUDE][depth][i] = (uint16_t)(amplitude * GAIN_UNIT + 0.5);
            pitch *= pitch_step;
            amplitude *= amplitude_step;
        }
    }
}

static uint32_t lfo_phase(const SaturnScsp *sound, unsigned slot)
{
    static const uint32_t frequency_centihz[32] = {
        17, 19, 23, 27, 34, 39, 45, 55, 68, 78, 92, 110, 139, 160, 187, 227,
        287, 331, 392, 479, 615, 718, 860, 1080, 1440, 1720, 2150, 2870, 4310, 5740, 8610, 17230
    };
    const uint16_t control = sound->slots[slot][9];
    const SaturnScspLfo *lfo = &sound->lfos[slot];
    if (control & LFO_RESET)
        return 0;
    const uint32_t step = (uint32_t)(((uint64_t)frequency_centihz[control >> 10 & 31] << 32) / 4410000);
    return lfo->phase + (uint32_t)(sound->samples - lfo->sample) * step;
}

void saturn_scsp_set_lfo(SaturnScsp *sound, unsigned slot, uint16_t control)
{
    sound->lfos[slot] = (SaturnScspLfo){
        .sample = sound->samples,
        .phase = control & LFO_RESET ? 0 : lfo_phase(sound, slot)
    };
}

/* The LFO's fourth waveform is white noise from one oscillator that all slots use. The reset bit and the frequency
 * do not reach it, and its top bit is inverted between pitch and amplitude (SCSP manual, pages 36, 37 and 76).
 * The manual does not describe the oscillator. Three emulators agree on this one: 17 bits, clocked once per slot. */
static void clock_noise(SaturnScsp *sound)
{
    const uint32_t feedback = (sound->noise ^ sound->noise >> 5) & 1;
    sound->noise = sound->noise >> 1 | feedback << 16;
}

/* Saw, square and triangle use the oscillator phase as an 8-bit index.
 * Pitch uses a signed value, while amplitude uses unsigned attenuation. */
static unsigned pitch_wave(unsigned shape, unsigned phase, unsigned noise)
{
    const unsigned half = phase & 127;
    switch (shape) {
    case 3: return noise;
    case 0: return phase ^ 128;
    case 1: return phase < 128 ? 255 : 0;
    default: {
        const unsigned triangle = half < 64 ? 2 * half : 255 - 2 * half;
        return phase < 128 ? 128 + triangle : 128 - triangle;
    }
    }
}

static unsigned amplitude_wave(unsigned shape, unsigned phase, unsigned noise)
{
    switch (shape) {
    case 3: return noise;
    case 0: return 255 - phase;
    case 1: return phase < 128 ? 255 : 0;
    default: return phase < 128 ? 255 - 2 * phase : 2 * phase - 256;
    }
}

/* The manual guarantees no operation for a loop whose end is not after its start (page 52). A voice does not start
 * with one here. One that sounds already gets past it word by word while a driver programs its slot anew. */
static bool voice_supported(uint16_t control, const uint16_t registers[12], bool starts)
{
    const unsigned loop = (control >> 5) & 3;
    return SOURCE(control) != SOURCE_PROHIBITED && (!starts || !loop || registers[3] > registers[2]);
}

bool saturn_scsp_voice_miss(const SaturnScsp *sound, unsigned *slot)
{
    for (unsigned i = 0; i < 32; ++i) {
        const bool sounds = sound->voices[i].stage != SATURN_VOICE_OFF;
        if (((sound->slots[i][0] & SLOT_KEY_ON) || sounds) && !voice_supported(sound->slots[i][0], sound->slots[i], !sounds)) {
            *slot = i;
            return true;
        }
    }
    return false;
}

static bool starts(const SaturnScsp *sound, unsigned slot)
{
    return sound->voices[slot].stage == SATURN_VOICE_OFF || sound->voices[slot].stage == SATURN_VOICE_RELEASE;
}

bool saturn_scsp_execute_keys(SaturnScsp *sound, unsigned slot, uint16_t control)
{
    for (unsigned i = 0; i < 32; ++i) {
        const uint16_t key = i == slot ? control : sound->slots[i][0];
        if ((key & SLOT_KEY_ON) && !voice_supported(key, sound->slots[i], starts(sound, i)))
            return false;
    }
    sound->slots[slot][0] = control & ~SLOT_KEY_EXECUTE;
#ifdef SATURNLLR_BLOCK_AUDIO
    sound->active_voices = 0;
#endif
    for (unsigned i = 0; i < 32; ++i) {
        SaturnScspVoice *voice = &sound->voices[i];
        if (sound->slots[i][0] & SLOT_KEY_ON) {
            if (starts(sound, i))
                *voice = (SaturnScspVoice){.envelope = 383 * ENV_UNIT, .stage = SATURN_VOICE_ATTACK};
        } else if (voice->stage != SATURN_VOICE_OFF) {
            voice->stage = SATURN_VOICE_RELEASE;
        }
#ifdef SATURNLLR_BLOCK_AUDIO
        if (voice->stage != SATURN_VOICE_OFF)
            sound->active_voices |= UINT32_C(1) << i;
#endif
    }
    return true;
}

static int octave(const uint16_t registers[12])
{
    return (int)(((registers[8] >> 11) & 15) ^ 8) - 8;
}

static unsigned rate_index(const uint16_t registers[12], unsigned rate)
{
    const int krs = (registers[5] >> 10) & 15;
    int index = (int)(2 * rate);
    if (krs != 15)
        index += octave(registers) + 2 * krs + ((registers[8] >> 9) & 1);
    return index < 0 ? 0 : index > 63 ? 63 : (unsigned)index;
}

static unsigned advance_envelope(const SaturnScsp *sound, SaturnScspVoice *voice, const uint16_t reg[12])
{
    if (voice->stage == SATURN_VOICE_ATTACK) {
        voice->envelope += sound->envelope_step[0][rate_index(reg, reg[4] & 31)];
        if (voice->envelope >= ENV_MAX) {
            voice->envelope = ENV_MAX;
            if (!(reg[5] & 0x4000))
                voice->stage = SATURN_VOICE_DECAY;
        }
        return (reg[4] & HOLD) ? GAIN_UNIT : (unsigned)(voice->envelope / (ENV_UNIT / 32));
    }
    const unsigned rate = voice->stage == SATURN_VOICE_DECAY ? (reg[4] >> 6) & 31 :
                          voice->stage == SATURN_VOICE_SUSTAIN ? reg[4] >> 11 : reg[5] & 31;
    voice->envelope -= sound->envelope_step[1][rate_index(reg, rate)];
    if (voice->envelope < 0)
        voice->envelope = 0;
    if (voice->stage == SATURN_VOICE_DECAY &&
        (unsigned)voice->envelope / (ENV_UNIT * 32) <= 31u - ((reg[5] >> 5) & 31))
        voice->stage = SATURN_VOICE_SUSTAIN;
    if (voice->stage == SATURN_VOICE_RELEASE && !voice->envelope)
        voice->stage = SATURN_VOICE_OFF;
    return sound->envelope_gain[voice->envelope / ENV_UNIT];
}

static int to_signed(uint16_t word)
{
    return (int)(word ^ 0x8000u) - 0x8000;
}

static int pcm(const SaturnScsp *sound, uint32_t address, unsigned size)
{
    const uint32_t mask = (sound->control & MEM4MB) ? SATURN_SCSP_RAM_SIZE - 1 : SATURN_SCSP_RAM_SIZE / 2 - 1;
    if (size == 1)
        return ((int)(sound->ram[address & mask] ^ 0x80u) - 0x80) * 256;
    return to_signed((uint16_t)saturn_read_be(sound->ram + (address & mask & ~1u), 2));
}

/* The sample at the voice's position in sound RAM, moved by the frequency modulation and interpolated. */
static int wave_sample(const SaturnScsp *sound, const SaturnScspVoice *voice, const uint16_t reg[12])
{
    const unsigned size = reg[0] & 0x10 ? 1 : 2;
    const uint32_t base = ((uint32_t)(reg[0] & 15) << 16) | reg[1];
    const unsigned depth = reg[7] >> 12;
    const unsigned tap_x = (sound->fm_position + ((reg[7] >> 6) & 63)) & 63;
    const unsigned tap_y = (sound->fm_position + (reg[7] & 63)) & 63;
    const int modulation = (to_signed(sound->fm_stack[tap_x]) + to_signed(sound->fm_stack[tap_y])) / 2;
    const int divisor = 1 << (16 - depth);
    const int shift = depth ? (modulation >= 0 ? modulation / divisor :
                                -((-modulation + divisor - 1) / divisor)) : 0;
    const unsigned position = voice->phase / PHASE_UNIT;
    const unsigned loop = (reg[0] >> 5) & 3;
    unsigned next = position + 1;
    if (loop == 1 && next >= reg[3])
        next = reg[2];
    if (loop >= 2 && next > reg[3])
        next = reg[3];
    const int first = pcm(sound, base + (uint32_t)((int)position + shift) * size, size);
    const int second = pcm(sound, base + (uint32_t)((int)next + shift) * size, size);
    const int fraction = (int)(voice->phase & (PHASE_UNIT - 1));
    return (first * (PHASE_UNIT - fraction) + second * fraction) / PHASE_UNIT;
}

/* A slot takes its sound from sound RAM, from the noise oscillator of the LFO or from a constant 0, and everything
 * after that point is the same: Table 4.12 and figure 4.9, pages 36 and 37 of the SCSP manual. The LFO's own settings
 * do not reach the noise. How the oscillator fills a sample is not documented. Two emulators agree on this one: its
 * low 8 bits are the sample's high byte. */
static int source_sample(const SaturnScsp *sound, const SaturnScspVoice *voice, const uint16_t reg[12])
{
    switch (SOURCE(reg[0])) {
    case SOURCE_RAM: return wave_sample(sound, voice, reg);
    case SOURCE_NOISE: return to_signed((uint16_t)(sound->noise << 8));
    default: return 0;
    }
}

static int slot_sample(SaturnScsp *sound, unsigned slot, const uint16_t reg[12])
{
    SaturnScspVoice *voice = &sound->voices[slot];
    const unsigned loop = (reg[0] >> 5) & 3;
    int sample = source_sample(sound, voice, reg);
    const unsigned bit_flip = (reg[0] >> 9) & 3;
    sample = to_signed((uint16_t)sample ^ (uint16_t)((bit_flip & 1 ? 0x7fff : 0) | (bit_flip & 2 ? 0x8000 : 0)));
    const unsigned envelope = advance_envelope(sound, voice, reg);
    if (!(reg[6] & DIRECT))
        sample = sample * (int)envelope / GAIN_UNIT;

    const int oct = octave(reg);
    const unsigned pitch = PHASE_UNIT + 4 * (reg[8] & 0x3ff);
    unsigned increment = oct < 0 ? pitch >> -oct : pitch << oct;
    if (reg[9] & 0x00e7) {
        const unsigned phase = lfo_phase(sound, slot) >> 24, noise = sound->noise & 255;
        const unsigned pitch_depth = reg[9] >> 5 & 7;
        const unsigned amplitude_depth = reg[9] & 7;
        if (pitch_depth) {
            const unsigned wave = pitch_wave(reg[9] >> 8 & 3, phase, noise);
            increment = (unsigned)((uint64_t)increment * sound->lfo_gain[LFO_PITCH][pitch_depth][wave] / GAIN_UNIT);
        }
        if (amplitude_depth && !(reg[6] & DIRECT)) {
            const unsigned wave = amplitude_wave(reg[9] >> 3 & 3, phase, noise);
            sample = sample * (int)sound->lfo_gain[LFO_AMPLITUDE][amplitude_depth][wave] / GAIN_UNIT;
        }
    }
    const int32_t start = reg[2] * PHASE_UNIT;
    const int32_t end = reg[3] * PHASE_UNIT;
    const int32_t span = end > start ? end - start : 1; /* An empty loop stays at its start. */
    int32_t phase = (int32_t)voice->phase + (voice->backwards ? -(int32_t)increment : (int32_t)increment);
    if ((reg[5] & 0x4000) && voice->stage == SATURN_VOICE_ATTACK && !voice->backwards && phase >= start)
        voice->stage = SATURN_VOICE_DECAY;
    switch (loop) {
    case 0:
        voice->backwards = false;
        if (phase >= end) {
            voice->stage = SATURN_VOICE_OFF;
            sound->slots[slot][0] &= (uint16_t)~SLOT_KEY_ON;
        }
        break;
    case 1:
        voice->backwards = false;
        if (phase >= end)
            phase = start + (phase - end) % span;
        break;
    case 2:
        if (!voice->backwards && phase >= start) {
            phase = end - (phase - start) % span;
            voice->backwards = true;
        } else if (voice->backwards && phase < start) {
            phase = end - (start - phase) % span;
        }
        break;
    case 3:
        if ((!voice->backwards && phase >= end) || (voice->backwards && phase < start)) {
            const int32_t distance = voice->backwards ? start - phase : phase - start;
            const int32_t travel = distance % (2 * span);
            voice->backwards = travel >= span;
            phase = start + (voice->backwards ? 2 * span - travel : travel);
        }
        break;
    }
    voice->phase = phase < 0 ? 0 : (uint32_t)phase;
    return reg[6] & DIRECT ? sample : sample * (int)sound->total_gain[reg[6] & 0xff] / GAIN_UNIT;
}

static int16_t output_sample(int sample, unsigned volume)
{
    const int scaled = sample * (int)volume / 15;
    return scaled > 32767 ? 32767 : scaled < -32768 ? -32768 : (int16_t)scaled;
}

static void mix_stereo(const SaturnScsp *sound, int mix[2], int sample, unsigned level, unsigned pan)
{
    static const unsigned gain[8] = {0, 520, 1036, 2068, 4125, 8231, 16423, GAIN_UNIT};
    const int signal = sample * (int)gain[level] / GAIN_UNIT;
    const unsigned quiet = (pan & 16) ? 1 : 0;
    const unsigned pan_gain = (pan & 15) == 15 ? 0 : sound->total_gain[(pan & 15) << 3];
    mix[quiet ^ 1] += signal;
    mix[quiet] += signal * (int)pan_gain / GAIN_UNIT;
}

bool saturn_scsp_mix_voices(SaturnScsp *sound)
{
    int mix[2] = {0};
    unsigned active = 0;
    for (unsigned i = 0; i < 32; ++i) {
        const uint16_t *reg = sound->slots[i];
        int sample = 0;
        if (sound->voices[i].stage != SATURN_VOICE_OFF) {
            ++active;
            if (!voice_supported(reg[0], reg, false))
                return false;
            sample = slot_sample(sound, i, reg);
#ifdef SATURNLLR_BLOCK_AUDIO
            if (sound->voices[i].stage == SATURN_VOICE_OFF)
                sound->active_voices &= ~(UINT32_C(1) << i);
#endif
        }
        clock_noise(sound);
        if (!(reg[6] & STACK_WRITE_INHIBIT))
            sound->fm_stack[sound->fm_position] = (uint16_t)sample;
        sound->fm_position = (sound->fm_position + 1) & 63;

        const unsigned effect_input = reg[10] & 7;
        if (effect_input && sample)
            saturn_scsp_dsp_input(sound, (reg[10] >> 3) & 15, sample * 16 / (1 << (7 - effect_input)));
#ifdef SATURNLLR_BLOCK_AUDIO
        if (sample)
#endif
            mix_stereo(sound, mix, sample, reg[11] >> 13, (reg[11] >> 8) & 31);
        const unsigned effect_level = (reg[11] >> 5) & 7;
        if (i < 18 && effect_level) {
            const int effect = i < 16 ? to_signed(sound->dsp_data[SATURN_DSP_EFFECT + i]) :
                               sound->external_audio[i - 16];
            mix_stereo(sound, mix, effect, effect_level, reg[11] & 31);
        }
    }
    const int16_t left = output_sample(mix[0], sound->control & 15);
    const int16_t right = output_sample(mix[1], sound->control & 15);
    ++sound->samples;
    if (sound->profile) {
        ++sound->profile->live.sound_samples;
        sound->profile->live.active_slots += active;
    }
    sound->audible_samples += left || right;
    if (sound->audio_sink)
        sound->audio_sink(sound->audio_user, left, right);
    return true;
}
