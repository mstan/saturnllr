#include "saturnllr/machine.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SATURNLLR_SH2_INTERPRETER
extern const Sh2Catalog sh2_catalog_saturn_firmware;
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
        fputs("usage: saturn-bios <bios.bin> <instruction-count> [--trace] [--disc <disc.cue>]\n", stderr);
        return 2;
    }
    bool trace = false;
    const char *cue = NULL;
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--trace") == 0 && !trace)
            trace = true;
        else if (strcmp(argv[i], "--disc") == 0 && !cue && i + 1 < argc)
            cue = argv[++i];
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
           " interpreted=%" PRIu64 " clocks=%" PRIu64 "\n", result_name(result),
           state->pc, stats.native_steps, stats.native_work_ram_steps, stats.interpreted_steps,
           stats.elapsed_clocks);
    for (unsigned i = 0; i < 16; ++i)
        printf("r%u=%08" PRIx32 "%c", i, state->r[i], i == 15 ? '\n' : ' ');
    printf("sr=%08" PRIx32 " pr=%08" PRIx32 " gbr=%08" PRIx32 " vbr=%08" PRIx32 "\n",
           state->sr, state->pr, state->gbr, state->vbr);
    if (result == SH2_STEP_BUS_FAULT) {
        const SaturnBusFault *fault = saturn_machine_bus_fault(machine);
        printf("%s address=%08" PRIx32 " size=%u value=%08" PRIx32 "\n",
               fault->write ? "write" : fault->instruction ? "fetch" : "read",
               fault->address, fault->size, fault->value);
    }
    saturn_machine_destroy(machine);
    free(bytes);
    return result == SH2_STEP_OK ? 0 : 1;
}
