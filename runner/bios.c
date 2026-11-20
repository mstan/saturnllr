#include "saturnllr/machine.h"
#ifdef SATURNLLR_NATIVE_SOUND
#include "saturn_sound.h"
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
              " [--dump-sound-ram <new-file>] [--dump-high-ram <new-file>]"
              " [--dump-vdp1-ram <new-file>] [--dump-vdp1-frames <new-file>]\n", stderr);
        return 2;
    }
    bool trace = false;
    const char *cue = NULL;
    const char *sound_dump = NULL;
    const char *high_ram_dump = NULL;
    const char *vdp1_dump = NULL;
    const char *frames_dump = NULL;
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0 && !trace)
            trace = true;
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
#ifdef SATURNLLR_NATIVE_SOUND
    if (!saturn_machine_set_sound_program(machine, &saturn_sound_module)) {
        fputs("Invalid native sound program catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
#if defined(SATURNLLR_NATIVE_BIOS_RAM) || defined(SATURNLLR_NATIVE_BIOS_LATE)
    static const Sh2Catalog *const ram_catalogs[] = {
#ifdef SATURNLLR_NATIVE_BIOS_RAM
        &sh2_catalog_saturn_firmware_ram,
#endif
#ifdef SATURNLLR_NATIVE_BIOS_LATE
        &sh2_catalog_saturn_firmware_late,
#endif
    };
    if (!saturn_machine_set_ram_catalogs(machine, ram_catalogs, sizeof(ram_catalogs) / sizeof(*ram_catalogs))) {
        fputs("Invalid native BIOS work RAM catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
    if (cue) {
        SaturnDiscLayout layout;
        if (!saturn_disc_cue_layout(cue, &layout) || !saturn_machine_set_disc_layout(machine, &layout)) {
            fprintf(stderr, "Could not read the disc table from %s\n", cue);
            saturn_machine_destroy(machine);
            free(bytes);
            return 2;
        }
        printf("disc tracks=%u leadout_fad=%" PRIu32 "\n", layout.track_count, layout.leadout_fad);
    }
    const Sh2State *state = saturn_machine_cpu_state(machine, SATURN_MASTER);
    Sh2StepResult result = saturn_machine_power_on(machine);
    printf("reset pc=%08" PRIx32 " sp=%08" PRIx32 " sr=%08" PRIx32 "\n",
           state->pc, state->r[15], state->sr);
    for (uint64_t i = 0; i < count && result == SH2_STEP_OK; ++i) {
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
    if (sound_status == M68K_STEP_MISS) {
        uint16_t word;
        if (saturn_machine_sound_word(machine, sound->regs.PC, &word))
            printf("sound catalog miss word=%04x\n", (unsigned)word);
    } else if (sound_status != M68K_STEP_OK) {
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
    saturn_machine_destroy(machine);
    free(bytes);
    return !dumped ? 2 : result == SH2_STEP_OK ? 0 : 1;
}
