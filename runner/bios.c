#include "saturnllr/machine.h"
#ifdef SATURNLLR_NATIVE_SOUND
#include "saturn_sound.h"
#endif
#ifdef SATURNLLR_NATIVE_DSP
extern const struct SaturnScspDspCatalog saturn_sound_dsp_catalog;
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SATURNLLR_SH2_INTERPRETER
extern const Sh2Catalog sh2_catalog_saturn_firmware;
#endif
#ifdef SATURNLLR_NATIVE_BIOS_RAM
extern const Sh2Catalog sh2_catalog_saturn_firmware_ram;
#endif
#ifdef SATURNLLR_NATIVE_BIOS_LATE
extern const Sh2Catalog sh2_catalog_saturn_firmware_late;
#endif
#ifdef SATURNLLR_NATIVE_BIOS_RESTART
extern const Sh2Catalog sh2_catalog_saturn_firmware_restart;
#endif
#ifdef SATURNLLR_NATIVE_BIOS_EXTRA_RAM
#include "saturn_bios_extra_ram.h"
#endif

typedef struct {
    uint64_t start, end;
    uint16_t buttons;
} PadPulse;

typedef struct {
    FILE *file;
    uint32_t bytes;
    bool failed;
} WaveOutput;

static void write_little(uint8_t *bytes, unsigned size, uint32_t value)
{
    for (unsigned i = 0; i < size; ++i) {
        bytes[i] = (uint8_t)value;
        value >>= 8;
    }
}

static void capture_audio(void *user, int16_t left, int16_t right)
{
    WaveOutput *wave = user;
    if (wave->failed)
        return;
    uint8_t sample[4];
    write_little(sample, 2, (uint16_t)left);
    write_little(sample + 2, 2, (uint16_t)right);
    if (wave->bytes > UINT32_MAX - 40 || fwrite(sample, 1, sizeof(sample), wave->file) != sizeof(sample))
        wave->failed = true;
    else
        wave->bytes += sizeof(sample);
}

static bool finish_wave(WaveOutput *wave)
{
    uint8_t header[44] = {0};
    memcpy(header, "RIFF", 4);
    memcpy(header + 8, "WAVEfmt ", 8);
    memcpy(header + 36, "data", 4);
    write_little(header + 4, 4, wave->bytes + 36);
    write_little(header + 16, 4, 16);
    write_little(header + 20, 2, 1); /* PCM */
    write_little(header + 22, 2, 2); /* Channels */
    write_little(header + 24, 4, 44100);
    write_little(header + 28, 4, 4 * 44100);
    write_little(header + 32, 2, 4);
    write_little(header + 34, 2, 16);
    write_little(header + 40, 4, wave->bytes);
    const bool written = !wave->failed && fseek(wave->file, 0, SEEK_SET) == 0 &&
                         fwrite(header, 1, sizeof(header), wave->file) == sizeof(header);
    return fclose(wave->file) == 0 && written;
}

static bool parse_pad_pulse(const char *text, PadPulse *pulse)
{
    char *next;
    errno = 0;
    if (*text < '0' || *text > '9')
        return false;
    const uint64_t start = strtoull(text, &next, 10);
    if (errno || *next != ':' || next[1] < '0' || next[1] > '9')
        return false;
    const uint64_t number = strtoull(next + 1, &next, 10);
    if (errno || *next != ':' || !number || start > UINT64_MAX - number)
        return false;
    const char *mask = next + 1;
    const unsigned long buttons = strtoul(mask, &next, 16);
    if (errno || next == mask || *next || buttons > 0xfff8 || (buttons & 7))
        return false;
    *pulse = (PadPulse){start, start + number, (uint16_t)buttons};
    return true;
}

static bool load_firmware(const char *path, uint8_t *bytes)
{
    FILE *input = fopen(path, "rb");
    if (!input) {
        perror(path);
        return false;
    }
    bool ok = fread(bytes, 1, SATURN_BIOS_SIZE, input) == SATURN_BIOS_SIZE &&
              fgetc(input) == EOF && !ferror(input);
    fclose(input);
    if (!ok)
        fprintf(stderr, "Expected exactly %d firmware bytes in %s\n", SATURN_BIOS_SIZE, path);
    return ok;
}

static bool dump_ram(const char *path, const uint8_t *data, size_t size)
{
    FILE *output = fopen(path, "wbx");
    if (!output) {
        perror(path);
        return false;
    }
    const bool written = fwrite(data, 1, size, output) == size;
    return fclose(output) == 0 && written;
}

static bool dump_frame(const SaturnMachine *machine, const char *path)
{
    const size_t capacity = 352 * 240 * 3;
    uint8_t *rgb = malloc(capacity);
    unsigned width, height;
    if (!rgb || !saturn_machine_render_frame(machine, rgb, capacity, &width, &height)) {
        fputs("Cannot render the current video configuration\n", stderr);
        free(rgb);
        return false;
    }
    FILE *output = fopen(path, "wbx");
    if (!output) {
        perror(path);
        free(rgb);
        return false;
    }
    const size_t size = (size_t)width * height * 3;
    const bool written = fprintf(output, "P6\n%u %u\n255\n", width, height) > 0 &&
                         fwrite(rgb, 1, size, output) == size;
    free(rgb);
    return fclose(output) == 0 && written;
}

static const char *result_name(Sh2StepResult result)
{
    switch (result) {
    case SH2_STEP_OK: return "ok";
    case SH2_STEP_WAIT: return "wait";
    case SH2_STEP_BUS_FAULT: return "unhandled bus access";
    case SH2_STEP_ADDRESS_ERROR: return "address error";
    case SH2_STEP_SLOT_ILLEGAL: return "illegal delay slot";
    case SH2_STEP_UNSUPPORTED: return "unsupported instruction";
    case SH2_STEP_NATIVE_MISS: return "native catalog miss";
    }
    return "unknown";
}

int main(int argc, char **argv)
{
    char *end;
    errno = 0;
    const uint64_t count = argc >= 3 ? strtoull(argv[2], &end, 10) : 0;
    if (argc < 3 || errno ||
        argv[2][0] < '0' || argv[2][0] > '9' || *end || count == 0) {
        fputs("usage: saturn-bios <bios.bin> <instruction-count> [--trace] [--disc <disc.cue>]"
              " [--pad <step:steps:hex-mask>]"
              " [--dump-sound-ram <new-file>] [--dump-high-ram <new-file>]"
              " [--dump-vdp1-ram <new-file>] [--dump-vdp1-frames <new-file>]"
              " [--frame <new-ppm-file>] [--audio <new-wav-file>] [--video-status] [--sound-status]\n", stderr);
        return 2;
    }
    bool trace = false;
    bool video_status = false;
    bool sound_slots = false;
    const char *cue = NULL;
    const char *sound_dump = NULL;
    const char *high_ram_dump = NULL;
    const char *vdp1_dump = NULL;
    const char *frames_dump = NULL;
    const char *frame_path = NULL;
    const char *audio_path = NULL;
    PadPulse pads[32];
    unsigned pad_count = 0;
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0 && !trace)
            trace = true;
        else if (strcmp(argv[i], "--video-status") == 0 && !video_status)
            video_status = true;
        else if (strcmp(argv[i], "--sound-status") == 0 && !sound_slots)
            sound_slots = true;
        else if (strcmp(argv[i], "--disc") == 0 && !cue && i + 1 < argc)
            cue = argv[++i];
        else if (strcmp(argv[i], "--dump-sound-ram") == 0 && !sound_dump && i + 1 < argc)
            sound_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-high-ram") == 0 && !high_ram_dump && i + 1 < argc)
            high_ram_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-vdp1-ram") == 0 && !vdp1_dump && i + 1 < argc)
            vdp1_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-vdp1-frames") == 0 && !frames_dump && i + 1 < argc)
            frames_dump = argv[++i];
        else if (strcmp(argv[i], "--frame") == 0 && !frame_path && i + 1 < argc)
            frame_path = argv[++i];
        else if (strcmp(argv[i], "--audio") == 0 && !audio_path && i + 1 < argc)
            audio_path = argv[++i];
        else if (strcmp(argv[i], "--pad") == 0 && i + 1 < argc) {
            if (pad_count == sizeof(pads) / sizeof(*pads) ||
                !parse_pad_pulse(argv[++i], &pads[pad_count]) ||
                (pad_count && pads[pad_count].start < pads[pad_count - 1].end)) {
                fputs("Provide up to 32 non-overlapping pad pulses in step order\n", stderr);
                return 2;
            }
            ++pad_count;
        }
        else {
            fprintf(stderr, "Unknown or incomplete option %s\n", argv[i]);
            return 2;
        }
    }

    uint8_t *bytes = malloc(SATURN_BIOS_SIZE);
    if (!bytes || !load_firmware(argv[1], bytes)) {
        free(bytes);
        return 2;
    }
#ifdef SATURNLLR_SH2_INTERPRETER
    const Sh2Catalog *catalog = NULL;
#else
    const Sh2Catalog *catalog = &sh2_catalog_saturn_firmware;
#endif
#ifdef SATURNLLR_BIOS_MPR17933
    /* MPR-17933 copies into high work RAM during the original reset code.
       The machine still fetches the live RAM word and guards every dispatch. */
    static const SaturnFirmwareCopy copies[] = {
        {0x06000000, 0x0600, 0x0b00},
        {0x06001100, 0x1100, 0x0700},
        {0x06020000, 0x40000, 0x1000},
    };
    const size_t copy_count = sizeof(copies) / sizeof(*copies);
#else
    const SaturnFirmwareCopy *copies = NULL;
    const size_t copy_count = 0;
#endif
    SaturnMachine *machine = saturn_machine_create(bytes, SATURN_BIOS_SIZE, catalog, copies, copy_count);
    if (!machine) {
        free(bytes);
        return 2;
    }
#ifdef SATURNLLR_NATIVE_DSP
    if (!saturn_machine_set_dsp_catalog(machine, &saturn_sound_dsp_catalog)) {
        fputs("Invalid native sound DSP catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
#ifdef SATURNLLR_NATIVE_SOUND
    if (!saturn_machine_set_sound_program(machine, &saturn_sound_module)) {
        fputs("Invalid native sound program catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
#if defined(SATURNLLR_NATIVE_BIOS_RAM) || defined(SATURNLLR_NATIVE_BIOS_LATE) || \
    defined(SATURNLLR_NATIVE_BIOS_RESTART) || defined(SATURNLLR_NATIVE_BIOS_EXTRA_RAM)
    static const Sh2Catalog *const ram_catalogs[] = {
#ifdef SATURNLLR_NATIVE_BIOS_RAM
        &sh2_catalog_saturn_firmware_ram,
#endif
#ifdef SATURNLLR_NATIVE_BIOS_LATE
        &sh2_catalog_saturn_firmware_late,
#endif
#ifdef SATURNLLR_NATIVE_BIOS_RESTART
        &sh2_catalog_saturn_firmware_restart,
#endif
#ifdef SATURNLLR_NATIVE_BIOS_EXTRA_RAM
        SATURNLLR_EXTRA_RAM_ENTRIES
#endif
    };
    if (!saturn_machine_set_ram_catalogs(machine, ram_catalogs, sizeof(ram_catalogs) / sizeof(*ram_catalogs))) {
        fputs("Invalid native BIOS work RAM catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
    SaturnCue *disc = NULL;
    if (cue) {
        disc = saturn_cue_open(cue);
        const SaturnDiscSource *source = saturn_cue_source(disc);
        if (!source || !saturn_machine_set_disc(machine, source)) {
            fprintf(stderr, "Could not open disc image %s\n", cue);
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            free(bytes);
            return 2;
        }
        printf("disc tracks=%u leadout_fad=%" PRIu32 "\n", source->layout.track_count, source->layout.leadout_fad);
    }
    WaveOutput wave = {0};
    if (audio_path) {
        wave.file = fopen(audio_path, "wbx");
        if (!wave.file || fseek(wave.file, 44, SEEK_SET) != 0) {
            perror(audio_path);
            if (wave.file)
                fclose(wave.file);
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            free(bytes);
            return 2;
        }
        saturn_machine_set_audio_sink(machine, capture_audio, &wave);
    }
    const Sh2State *state = saturn_machine_cpu_state(machine, SATURN_MASTER);
    Sh2StepResult result = saturn_machine_power_on(machine);
    printf("reset pc=%08" PRIx32 " sp=%08" PRIx32 " sr=%08" PRIx32 "\n",
           state->pc, state->r[15], state->sr);
    unsigned pulse = 0;
    for (uint64_t i = 0; i < count && result == SH2_STEP_OK; ++i) {
        if (pulse < pad_count && i == pads[pulse].end) {
            saturn_machine_set_digital_pad(machine, 1, true, 0);
            ++pulse;
        }
        if (pulse < pad_count && i == pads[pulse].start)
            saturn_machine_set_digital_pad(machine, 1, true, pads[pulse].buttons);
        if (trace) {
            uint16_t word;
            if (saturn_machine_fetch_word(machine, state->pc, &word))
                printf("step=%" PRIu64 " pc=%08" PRIx32 " word=%04x\n", i, state->pc, (unsigned)word);
            else
                printf("step=%" PRIu64 " pc=%08" PRIx32 "\n", i, state->pc);
        }
        result = saturn_machine_step(machine);
    }
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    printf("result=%s pc=%08" PRIx32 " native=%" PRIu64 " native_work_ram=%" PRIu64
           " interpreted=%" PRIu64 " clocks=%" PRIu64 " interrupts=%" PRIu64 "\n", result_name(result),
           state->pc, stats.native_steps, stats.native_work_ram_steps, stats.interpreted_steps,
           stats.elapsed_clocks, stats.interrupts);
    for (unsigned i = 0; i < 16; ++i)
        printf("r%u=%08" PRIx32 "%c", i, state->r[i], i == 15 ? '\n' : ' ');
    printf("sr=%08" PRIx32 " pr=%08" PRIx32 " gbr=%08" PRIx32 " vbr=%08" PRIx32 "\n",
           state->sr, state->pr, state->gbr, state->vbr);
    const M68kStepState *sound = saturn_machine_sound_state(machine);
    const M68kStepResult sound_status = saturn_machine_sound_status(machine);
    printf("sound status=%d pc=%08" PRIx32 " sp=%08" PRIx32
           " instructions=%" PRIu64 " clocks=%" PRIu64 "\n", (int)sound_status,
           sound->regs.PC, sound->regs.A[7], sound->instructions, sound->cycles);
    uint64_t audible;
    const uint64_t sampled = saturn_machine_audio_samples(machine, &audible);
    printf("sound samples=%" PRIu64 " nonzero=%" PRIu64 "\n", sampled, audible);
    if (sound_status == M68K_STEP_MISS) {
        uint16_t word;
        if (saturn_machine_sound_word(machine, sound->regs.PC, &word))
            printf("sound catalog miss word=%04x\n", (unsigned)word);
    } else if (sound_status != M68K_STEP_OK) {
        unsigned dsp_step;
        if (saturn_machine_sound_dsp_miss(machine, &dsp_step))
            printf("native DSP miss step=%u word=%016" PRIx64 "\n", dsp_step,
                   saturn_machine_sound_dsp_word(machine, dsp_step));
        printf("sound stop instruction=%08" PRIx32 " word=%04x address=%08" PRIx32 "\n",
               sound->instruction_pc, (unsigned)sound->fault_opcode, sound->fault_address);
    } else if (result == SH2_STEP_NATIVE_MISS || result == SH2_STEP_UNSUPPORTED) {
        uint16_t word;
        if (saturn_machine_fetch_word(machine, state->pc, &word))
            printf("master stop word=%04x\n", (unsigned)word);
    }
    if (result == SH2_STEP_BUS_FAULT) {
        const SaturnBusFault *fault = saturn_machine_bus_fault(machine);
        printf("%s address=%08" PRIx32 " size=%u value=%08" PRIx32 "\n",
               fault->write ? "write" : fault->instruction ? "fetch" : "read",
               fault->address, fault->size, fault->value);
        const uint32_t address = fault->address & 0x07ffffff;
        if (address >= 0x05800000 && address < 0x05900000) {
            uint16_t command[4], response[4], irq, mask;
            saturn_machine_cd_registers(machine, command, response, &irq, &mask);
            if (fault->write && address == 0x05890024)
                command[3] = (uint16_t)fault->value;
            printf("CD command %04x %04x %04x %04x response %04x %04x %04x %04x irq=%04x mask=%04x\n",
                   (unsigned)command[0], (unsigned)command[1], (unsigned)command[2], (unsigned)command[3],
                   (unsigned)response[0], (unsigned)response[1], (unsigned)response[2], (unsigned)response[3],
                   (unsigned)irq, (unsigned)mask);
        }
    }
    bool dumped = true;
    if (sound_dump) {
        size_t amount;
        const uint8_t *data = saturn_machine_sound_ram(machine, &amount);
        dumped = dump_ram(sound_dump, data, amount);
    }
    if (high_ram_dump) {
        size_t amount;
        const uint8_t *data = saturn_machine_high_ram(machine, &amount);
        dumped = dump_ram(high_ram_dump, data, amount) && dumped;
    }
    if (vdp1_dump) {
        size_t amount;
        uint32_t command_offset;
        const uint8_t *data = saturn_machine_vdp1_ram(machine, &amount, &command_offset);
        printf("VDP1 command offset=%05" PRIx32 " control=%02x%02x\n", command_offset,
               data[command_offset], data[command_offset + 1]);
        dumped = dump_ram(vdp1_dump, data, amount) && dumped;
    }
    if (frames_dump) {
        size_t amount;
        unsigned draw_buffer;
        const uint8_t *data = saturn_machine_vdp1_framebuffers(machine, &amount, &draw_buffer);
        printf("VDP1 draw buffer=%u display buffer=%u\n", draw_buffer, draw_buffer ^ 1u);
        dumped = dump_ram(frames_dump, data, amount) && dumped;
    }
    if (video_status) {
        uint16_t value;
        for (unsigned offset = 0; saturn_machine_peek_vdp2_register(machine, offset, &value); offset += 2)
            if (value)
                printf("VDP2 %03x=%04x\n", offset, (unsigned)value);
    }
    if (sound_slots) {
        for (unsigned slot = 0; slot < 32; ++slot) {
            uint16_t word = 0;
            saturn_machine_peek_sound_slot(machine, slot, 0, &word);
            if (word & 0x0800) {
                printf("SCSP slot %u", slot);
                for (unsigned i = 0; i < 12; ++i) {
                    saturn_machine_peek_sound_slot(machine, slot, i, &word);
                    printf(" %04x", (unsigned)word);
                }
                putchar('\n');
            }
        }
        printf("sound d0=%08" PRIx32 " a5=%08" PRIx32 "\n", sound->regs.D[0], sound->regs.A[5]);
        for (unsigned i = 0; i < SATURN_SCSP_DSP_PROGRAM_STEPS; ++i) {
            const uint64_t operation = saturn_machine_sound_dsp_word(machine, i);
            if (operation)
                printf("SCSP DSP %03x=%016" PRIx64 "\n", i, operation);
        }
    }
    if (frame_path)
        dumped = dump_frame(machine, frame_path) && dumped;
    if (wave.file)
        dumped = finish_wave(&wave) && dumped;
    saturn_machine_destroy(machine);
    saturn_cue_close(disc);
    free(bytes);
    return !dumped ? 2 : result == SH2_STEP_OK ? 0 : 1;
}
