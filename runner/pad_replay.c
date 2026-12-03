#include "pad_replay.h"
#include "recomp_persistence/atomic_file.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static const char header[] = "poll,field,ports,pad1_connected,pad1_buttons,pad2_connected,pad2_buttons\n";

bool saturn_pad_replay_close(SaturnPadReplay *replay)
{
    if (replay->input && fclose(replay->input) != 0)
        replay->failed = true;
    if (replay->output && fclose(replay->output) != 0) {
        fputs("Could not finish the Saturn pad recording\n", stderr);
        replay->failed |= !replay->optional_output;
    }
    replay->input = replay->output = NULL;
    return !replay->failed;
}

bool saturn_pad_replay_open(SaturnPadReplay *replay, const SaturnMachine *machine,
                            const char *input_path, const char *output_path)
{
    *replay = (SaturnPadReplay){.machine = machine, .last = {{.connected = true}}};
    if (input_path) {
        char line[128];
        replay->input = fopen(input_path, "r");
        if (!replay->input || !fgets(line, sizeof(line), replay->input) || strcmp(line, header) != 0) {
            fprintf(stderr, "Invalid Saturn pad replay header in %s\n", input_path);
            saturn_pad_replay_close(replay);
            return false;
        }
    }
    if (output_path) {
        replay->output = recomp_file_open_exclusive(output_path,1);
        if (!replay->output || fputs(header, replay->output) < 0) {
            fprintf(stderr, "Could not open Saturn pad recording %s\n", output_path);
            saturn_pad_replay_close(replay);
            return false;
        }
    }
    return true;
}

static bool read_poll(FILE *file, uint64_t index, uint64_t field, unsigned ports,
                      bool strict, SaturnDigitalPad pads[2])
{
    char line[128];
    if (!fgets(line, sizeof(line), file)) {
        if (strict || ferror(file))
            return false;
        /* A recording may end before the replay's frame limit. Release
           held buttons at EOF, retaining the recorded pad connections. */
        pads[0].pressed = pads[1].pressed = 0;
        return true;
    }
    const char *position = line;
    uint64_t columns[7];
    for (unsigned i = 0; i < 7; ++i) {
        if (!(*position >= '0' && *position <= '9') &&
            !((i == 4 || i == 6) && ((*position >= 'a' && *position <= 'f') ||
                                     (*position >= 'A' && *position <= 'F'))))
            return false;
        char *end;
        errno = 0;
        columns[i] = strtoull(position, &end, i == 4 || i == 6 ? 16 : 10);
        if (errno || end == position || *end != (i == 6 ? '\n' : ','))
            return false;
        position = end + 1;
    }
    if (*position || columns[0] != index || (strict && columns[1] != field) ||
        columns[2] != ports || columns[3] > 1 || columns[5] > 1 ||
        columns[4] > 0xfff8 || columns[6] > 0xfff8 || ((columns[4] | columns[6]) & 7))
        return false;
    pads[0] = (SaturnDigitalPad){(uint16_t)columns[4], columns[3] != 0};
    pads[1] = (SaturnDigitalPad){(uint16_t)columns[6], columns[5] != 0};
    return true;
}

void saturn_pad_replay_poll(void *user, uint64_t index, unsigned ports, SaturnDigitalPad pads[2])
{
    SaturnPadReplay *replay = user;
    if (replay->failed)
        return;
    const uint64_t field = saturn_machine_frame_count(replay->machine);
    if (replay->input) {
        if (!read_poll(replay->input, index, field, ports, replay->strict, replay->last)) {
            fprintf(stderr, "Invalid Saturn pad replay at poll %" PRIu64 " (ports %u)\n", index, ports);
            replay->failed = true;
            return;
        }
        pads[0] = replay->last[0];
        pads[1] = replay->last[1];
    }
    if (replay->output && fprintf(replay->output, "%" PRIu64 ",%" PRIu64 ",%u,%u,%04x,%u,%04x\n",
                                  index, field, ports,
                                  (unsigned)pads[0].connected, (unsigned)pads[0].pressed,
                                  (unsigned)pads[1].connected, (unsigned)pads[1].pressed) < 0) {
        fputs("Could not write Saturn pad recording\n", stderr);
        if (replay->optional_output) {
            fclose(replay->output);
            replay->output = NULL;
        } else {
            replay->failed = true;
        }
    }
}
