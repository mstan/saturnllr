#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "saturnllr/added_drawing.h"
#include "saturnllr/machine.h"

#ifdef SATURNLLR_DIRECT_DISC
#define SATURNLLR_DISC_PROVIDER "direct"
#else
#define SATURNLLR_DISC_PROVIDER "drive"
#endif
#ifdef SATURNLLR_BLOCK_AUDIO
#define SATURNLLR_AUDIO_PROVIDER "block"
#else
#define SATURNLLR_AUDIO_PROVIDER "sample"
#endif
#ifdef SATURNLLR_DIRECT_BOOT
#define SATURNLLR_BOOT_PROVIDER "direct"
#else
#define SATURNLLR_BOOT_PROVIDER "firmware"
#endif
#ifdef SATURNLLR_GPU_VIDEO
#define SATURNLLR_VIDEO_PROVIDER "gpu"
#include "gpu_video.h"
#else
#define SATURNLLR_VIDEO_PROVIDER "software"
#endif
#include "battery.h"
#include "retro_presentation/png.h"
#include "pad_replay.h"
#include "perf_report.h"
#include "replay_session.h"
#ifdef SATURNLLR_DESKTOP
#include "perf_query.h"
#include "present_scale.h"
#endif
#include "video.h"
#ifdef SATURNLLR_TITLE_WIDE_SCENES
#include "saturn_wide_title.h"
#endif
#ifdef SATURNLLR_TITLE_WIDE_HUD
const SaturnWideHudLayout *SATURNLLR_TITLE_WIDE_HUD(const SaturnMachine *machine);
#endif
#ifdef SATURNLLR_DESKTOP
#include "desktop.h"
#ifndef SATURNLLR_TITLE_NAME
#define SATURNLLR_TITLE_NAME "Sega Saturn"
#endif
#endif
#ifdef SATURNLLR_NATIVE_SOUND
#include "saturn_sound.h"
#endif
#ifdef SATURNLLR_NATIVE_EXTRA_SOUND
#include "saturn_bios_extra_sound.h"
#endif
#ifdef SATURNLLR_NATIVE_DSP
extern const struct SaturnScspDspCatalog saturn_sound_dsp_catalog;
#endif
#ifdef SATURNLLR_NATIVE_SCU_DSP
extern const struct SaturnScuDspCatalog saturn_scu_dsp_catalog;
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recomp_persistence/atomic_file.h"
#ifdef SATURNLLR_TITLE_BUILD_INFO
#include "saturn_title_build.h"
#endif

#define SATURN_STRINGIFY_INNER(value) #value
#define SATURN_STRINGIFY(value) SATURN_STRINGIFY_INNER(value)
#if defined(__OPTIMIZE__) && __OPTIMIZE__
#define SATURN_OPTIMIZED "1"
#else
#define SATURN_OPTIMIZED "0"
#endif
#ifdef NDEBUG
#define SATURN_NDEBUG "1"
#else
#define SATURN_NDEBUG "0"
#endif
#ifdef SATURNLLR_STOP_ON_MISS
#define SATURN_QA_STOP "1"
#else
#define SATURN_QA_STOP "0"
#endif
#ifdef SATURNLLR_SH2_INTERPRETER
#define SATURN_LLE "1"
#else
#define SATURN_LLE "0"
#endif
static const char saturn_build_quality[] = "SATURNLLR_BUILD_V1|profile=" SATURNLLR_BUILD_PROFILE_NAME
    "|rings=" SATURN_STRINGIFY(SATURNLLR_DEBUG_RINGS) "|optimized=" SATURN_OPTIMIZED
    "|ndebug=" SATURN_NDEBUG "|qa_stop=" SATURN_QA_STOP "|lle=" SATURN_LLE "|END";
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#ifdef SATURNLLR_FUNCTION_CPU
#include "saturn_bios_function_modules.h"
#elif !defined(SATURNLLR_SH2_INTERPRETER)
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
#ifdef SATURNLLR_TITLE_NATIVE_CATALOG
extern const Sh2Catalog SATURNLLR_TITLE_NATIVE_CATALOG;
#endif

typedef struct {
    uint64_t start, end;
    uint16_t buttons;
} PadPulse;

typedef struct {
    uint8_t *rgb;
    size_t capacity;
    unsigned width, height;
    unsigned output_width, output_height; /* Zero: the picture itself. Otherwise the window that shows it. */
    bool hard_scaling;
#if defined(SATURNLLR_GPU_VIDEO)
    SaturnGpuVideo *gpu;
#elif defined(SATURNLLR_DESKTOP)
    uint8_t *picture;
    SaturnPresentScale scale;
#endif
} FrameImage;

#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
enum { SH2_MISS_KEYS = 1 << 17 };
typedef struct {
    uint64_t seen[SH2_MISS_KEYS];
    FILE *file;
    unsigned used;
    bool truncated;
} Sh2MissLog;

static void record_sh2_miss(void *user, unsigned cpu, uint64_t frame, uint32_t pc, uint16_t word)
{
    Sh2MissLog *log = user;
    if (log->truncated)
        return;
    const uint64_t key = (((uint64_t)pc << 17) | (cpu << 16) | word) + 1;
    unsigned slot = (unsigned)(key * UINT64_C(0x9e3779b97f4a7c15) >> (64 - 17));
    while (log->seen[slot] && log->seen[slot] != key)
        slot = (slot + 1) & (SH2_MISS_KEYS - 1);
    if (log->seen[slot])
        return;
    if (log->used == SH2_MISS_KEYS / 2) {
        fputs("SH-2 miss log reached its distinct-word capacity\n", stderr);
        log->truncated = true;
        return;
    }
    log->seen[slot] = key;
    ++log->used;
    fprintf(log->file, "%" PRIu64 ",%u,%08" PRIx32 ",%04x\n", frame, cpu, pc, (unsigned)word);
}
#endif

static double monotonic_seconds(void)
{
#ifdef _WIN32
    LARGE_INTEGER frequency, counter;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart / (double)frequency.QuadPart;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1000000000.0;
#endif
}

static void trace_cd_command(void *user, uint64_t clocks, const uint16_t command[4],
                             const uint16_t response[4], uint16_t interrupt)
{
    fprintf(user, "CD clock=%" PRIu64 " command=%04x %04x %04x %04x response=%04x %04x %04x %04x irq=%04x\n",
            clocks, (unsigned)command[0], (unsigned)command[1], (unsigned)command[2], (unsigned)command[3],
            (unsigned)response[0], (unsigned)response[1], (unsigned)response[2], (unsigned)response[3],
            (unsigned)interrupt);
}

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
    FILE *output = recomp_file_open_exclusive(path,1);
    if (!output) {
        perror(path);
        return false;
    }
    const bool written = fwrite(data, 1, size, output) == size;
    return fclose(output) == 0 && written;
}

static const char *const miss_reasons[SATURN_NATIVE_MISS_REASONS] = {"no-entry", "unbound-branch", "unbound-indirect",
    "module-mismatch", "unimplemented", "code-write", "sound-cpu"};
#ifdef SATURNLLR_FUNCTION_CPU
static const char *const miss_entries[SATURN_MISSED_ENTRIES] = {"resume", "start", "call", "jump", "return", "interrupt", "loop"};

/* The arrivals at code without native code, for the preparation of the next build. */
static bool write_native_misses(FILE *file, SaturnMachine *machine)
{
    size_t count;
    uint64_t lost;
    const SaturnNativeMiss *rows = saturn_machine_native_misses(machine, &count, &lost);
    fprintf(file, "{\"format\":\"saturn-native-misses-1\",\"fields\":%" PRIu64 ",\"lost\":%" PRIu64 ",\"rows\":[",
            saturn_machine_frame_count(machine), lost);
    for (size_t i = 0; i < count; ++i) {
        const SaturnNativeMiss *row = &rows[i];
        fprintf(file, "%s\n{\"cpu\":\"%s\",\"target\":\"%08" PRIx32 "\",\"source\":\"%08" PRIx32 "\",\"entry\":\"%s\",\"reason\":\"%s\","
                "\"interpreted\":%s,\"compiled\":%s,\"code\":\"", i ? "," : "", row->cpu ? "slave" : "master",
                row->target_pc, row->source_pc, miss_entries[row->entry], miss_reasons[row->reason],
                row->interpreted ? "true" : "false", row->compiled ? "true" : "false");
        for (size_t j = 0; row->has_code && j < sizeof(row->code); ++j)
            fprintf(file, "%02x", row->code[j]);
        fprintf(file, "\",\"first_field\":%" PRIu64 ",\"last_field\":%" PRIu64 ",\"hits\":%" PRIu64 ",\"instructions\":%" PRIu64 "}",
                row->first_field, row->last_field, row->hits, row->instructions);
    }
    return fputs("\n]}\n", file) >= 0 && !ferror(file);
}

static bool save_native_misses(const char *path, SaturnMachine *machine)
{
    FILE *file = recomp_file_open_exclusive(path, 0);
    if (!file) {
        perror(path);
        return false;
    }
    const bool written = write_native_misses(file, machine);
    return fclose(file) == 0 && written;
}

/* A trailing + marks the last published address, at or before the store. */
static void code_writer_pc(char text[10], SaturnWriterPc state, uint32_t pc)
{
    if (state == SATURN_WRITER_PC_NONE)
        snprintf(text, 10, "none");
    else
        snprintf(text, 10, "%08" PRIx32 "%s", pc, state == SATURN_WRITER_PC_PUBLISHED ? "+" : "");
}
#endif

/* One recorded program as <prefix><index>.bin, with its execution map beside it. */
static bool dump_code(const SaturnMachine *machine, unsigned image, const SaturnRecordedCode *code,
                      const char *prefix, unsigned index)
{
    char path[4096];
    FILE *files[2] = {NULL, NULL};
    bool ok = true;
    for (unsigned i = 0; i < 2 && ok; ++i) {
        snprintf(path, sizeof(path), "%s%u.%s", prefix, index, i ? "json" : "bin");
        files[i] = recomp_file_open_exclusive(path, !i);
        ok = files[i] != NULL;
        if (!ok)
            perror(path);
    }
    ok = ok && saturn_machine_write_recorded_code(machine, image, files[0], files[1]);
    for (unsigned i = 0; i < 2; ++i)
        ok = (!files[i] || fclose(files[i]) == 0) && ok;
    printf("code_image window=%u index=%u first_field=%" PRIu64 " last_field=%" PRIu64
           " samples=%u executed_words=%zu patched_words=%zu written=%u\n", code->window, index, code->first_field,
           code->last_field, code->samples, code->executed_words, code->patched_words, (unsigned)ok);
    return ok;
}

static bool render_frame(const SaturnMachine *machine, FrameImage *image)
{
    if (!image->rgb) {
        const size_t window = (size_t)image->output_width * image->output_height * 3;
        image->rgb = malloc(window > image->capacity ? window : image->capacity);
        if (!image->rgb) {
            fputs("Could not allocate space for a Saturn frame capture\n", stderr);
            return false;
        }
    }
    unsigned native_width;
    bool ok;
#ifdef SATURNLLR_GPU_VIDEO
    if (image->output_width) {
        image->width = image->output_width;
        image->height = image->output_height;
        ok = saturn_gpu_video_capture_window(image->gpu, machine, image->rgb, image->width, image->height);
    } else
#endif
    ok = saturn_runner_video(machine, image->rgb, image->capacity, &image->width, &image->height, &native_width);
#if defined(SATURNLLR_DESKTOP) && !defined(SATURNLLR_GPU_VIDEO)
    if (ok && image->output_width) {
        const size_t bytes = (size_t)image->width * image->height * 3;
        if (!image->picture)
            image->picture = malloc(image->capacity);
        if (!image->picture)
            return false;
        memcpy(image->picture, image->rgb, bytes);
        ok = saturn_present_window(&image->scale, image->picture, image->width, image->height, native_width,
                                   image->hard_scaling, image->rgb, image->output_width, image->output_height);
        image->width = image->output_width;
        image->height = image->output_height;
    }
#endif
    if (!ok) {
        static const unsigned registers[] = {0x000, 0x00e, 0x010, 0x012, 0x014, 0x016, 0x018, 0x01a, 0x01c, 0x01e,
                                             0x020, 0x022, 0x028, 0x02a, 0x03a, 0x070, 0x078, 0x07a, 0x080, 0x088, 0x08a,
                                             0x098, 0x09a, 0x09c, 0x09e, 0x0a0, 0x0a2, 0x0a4, 0x0a6, 0x0b0, 0x0b4,
                                             0x0d0, 0x0d2, 0x0d4, 0x0d6, 0x0d8, 0x0dc,
                                             0x0e0, 0x0e2, 0x0e8, 0x0ea, 0x0ec, 0x0ee, 0x0f8, 0x0fa, 0x0fc};
        fputs("Cannot render the current VDP2 configuration", stderr);
        for (unsigned i = 0; i < sizeof(registers) / sizeof(*registers); ++i) {
            uint16_t value;
            if (saturn_machine_peek_vdp2_register(machine, registers[i], &value) && value)
                fprintf(stderr, " %03x=%04x", registers[i], (unsigned)value);
        }
        fputc('\n', stderr);
        return false;
    }
    return true;
}

/* One line for each field: the CRC-32 of its RGB rows, and that of all rows so far. A whole route compares without a picture on disk. */
typedef struct {
    FILE *file;
    uint32_t table[256], running;
} FrameHashes;

static bool open_frame_hashes(FrameHashes *hashes, const char *path)
{
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t value = i;
        for (unsigned bit = 0; bit < 8; ++bit)
            value = value >> 1 ^ (value & 1 ? UINT32_C(0xedb88320) : 0);
        hashes->table[i] = value;
    }
    hashes->file = recomp_file_open_exclusive(path, 0);
    return hashes->file && fputs("field,width,height,crc32,running\n", hashes->file) >= 0;
}

static uint32_t extend_crc(const FrameHashes *hashes, uint32_t crc, const uint8_t *bytes, size_t size)
{
    crc = ~crc;
    for (size_t i = 0; i < size; ++i)
        crc = crc >> 8 ^ hashes->table[(crc ^ bytes[i]) & 255];
    return ~crc;
}

static bool hash_frame(FrameHashes *hashes, const FrameImage *image, uint64_t field)
{
    const size_t size = (size_t)image->width * image->height * 3;
    hashes->running = extend_crc(hashes, hashes->running, image->rgb, size);
    return fprintf(hashes->file, "%06" PRIu64 ",%u,%u,%08" PRIx32 ",%08" PRIx32 "\n", field, image->width, image->height,
                   extend_crc(hashes, 0, image->rgb, size), hashes->running) > 0;
}

/* PNG captures use recomp-presentation-core's deterministic encoder. */
static bool dump_frame(const FrameImage *image, const char *path)
{
    const size_t count = (size_t)image->width * image->height;
    uint32_t *pixels = malloc(count * sizeof(*pixels));
    if (!pixels) {
        fputs("Could not allocate space for a Saturn PNG capture\n", stderr);
        return false;
    }
    for (size_t i = 0; i < count; ++i)
        pixels[i] = (uint32_t)image->rgb[i * 3] << 16 | (uint32_t)image->rgb[i * 3 + 1] << 8 | image->rgb[i * 3 + 2];
    FILE *output = recomp_file_open_exclusive(path,1);
    if (!output) {
        perror(path);
        free(pixels);
        return false;
    }
    const bool written = rp_png_write_argb_sink(rp_png_file_sink, output, pixels, (int)image->width,
                                                (int)image->height, (int)image->width) == 0;
    free(pixels);
    return fclose(output) == 0 && written;
}

#ifdef SATURNLLR_DESKTOP
typedef struct {
    FrameImage *image;
    SaturnPadReplay *replay;
} ReviewContext;

static bool review_capture(void *user, const SaturnMachine *machine, const char *path)
{
    FrameImage *image = ((ReviewContext *)user)->image;
    return render_frame(machine, image) && dump_frame(image, path);
}

static void review_input_live(void *user)
{
    SaturnPadReplay *replay = ((ReviewContext *)user)->replay;
    if (replay->input) {
        fclose(replay->input);
        replay->input = NULL;
    }
    /* Leave the existing poll hook installed so visible diagnostics continue
     * recording the actual live pad samples after scenario preparation. */
}
#endif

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

#ifndef SATURNLLR_RUNNER_ENTRY
#define SATURNLLR_RUNNER_ENTRY main
#endif

#ifdef SATURNLLR_TITLE_QA
bool saturn_title_qa_finished(SaturnMachine *machine, const char *scenario);
#endif

static bool parse_display_number(const char *text, unsigned minimum, unsigned maximum, unsigned *out)
{
    char *end;
    const unsigned long number = strtoul(text, &end, 10);
    if (*text < '0' || *text > '9' || *end || number < minimum || number > maximum)
        return false;
    *out = (unsigned)number;
    return true;
}

#ifdef SATURNLLR_DESKTOP
int saturn_runner_with_input(int argc, char **argv, const SaturnDesktopInput input[2])
#else
int SATURNLLR_RUNNER_ENTRY(int argc, char **argv)
#endif
{
    bool window_mode = argc >= 3 && strcmp(argv[2], "--window") == 0;
    const bool frame_mode = window_mode || (argc >= 3 && strcmp(argv[2], "--frames") == 0);
    const int limit_index = frame_mode && !window_mode ? 3 : 2;
    char *end;
    errno = 0;
    const uint64_t count = window_mode ? UINT64_MAX :
                           argc > limit_index ? strtoull(argv[limit_index], &end, 10) : 0;
    if (!window_mode && (!count || errno || argv[limit_index][0] < '0' || argv[limit_index][0] > '9' || *end)) {
        fputs("usage: saturn-bios <bios.bin> {<step-count>|--frames <frame-count>|--window} [--trace] [--trace-cd]"
              " [--disc <disc.cue>] [--battery <file>] [--pad <start:duration:hex-mask>] [--pad2 <start:duration:hex-mask>]"
              " [--capture-every <frames> <directory>] [--pad-replay <csv>] [--record-pad-reads <new-csv>]"
              " [--capture-from <first-field>]"
              " [--record-diagnostic <directory>] [--replay-diagnostic <directory>]"
              " [--dump-sound-ram <new-file>] [--dump-high-ram <new-file>] [--dump-low-ram <new-file>]"
              " [--dump-scu-dsp <new-file>] [--dump-vdp1-ram <new-file>] [--dump-vdp1-frames <new-file>]"
              " [--dump-vdp2 <new-vram-file> <new-cram-file>]"
              " [--frame <new-png-file>] [--frame-times <new-csv-file>] [--frame-hash <new-csv-file>] [--perf <new-json>] [--native-misses <new-json>] [--perf-window <first:count>]"
              " [--execution-map <new-json>] [--code-window <base:size:new-prefix>]"
              " [--audio <new-wav-file>] [--video-status] [--sound-status]"
              " [--fit-to-screen] [--fit-viewport <width> <height>] [--fit-size <width> <height>]"
              " [--window-scale <1-8>] [--fullscreen <0-2>] [--volume <0-100>] [--host-clock]"
              " [--supersampling <1|2|4|8|16>] [--interpolation-fps <61-360>]"
              " [--internal-resolution <1-8|display>] [--hard-scaling] [--output-size <width> <height>]"
              " [--hidden-window (with --frames)] [--perf-port <port>] [--start-paused]\n", stderr);
        return 2;
    }
    bool trace = false;
    bool trace_cd = false;
    bool video_status = false;
    bool sound_slots = false;
    bool host_clock = false;
    const char *cue = NULL;
    const char *battery_path = NULL;
    const char *sound_dump = NULL;
    const char *high_ram_dump = NULL;
    const char *low_ram_dump = NULL;
    const char *scu_dsp_dump = NULL;
    const char *vdp1_dump = NULL;
    const char *frames_dump = NULL;
    const char *vdp2_vram_dump = NULL;
    const char *vdp2_cram_dump = NULL;
    const char *frame_path = NULL;
    const char *times_path = NULL;
    const char *hash_path = NULL;
    const char *perf_path = NULL;
#ifdef SATURNLLR_FUNCTION_CPU
    const char *native_misses_path = NULL;
#endif
    const char *execution_path = NULL;
    struct {
        uint32_t entry, base;
        size_t size;
        const char *path;
        uint8_t *bytes;
        bool captured;
    } code_images[16] = {0};
    unsigned code_image_count=0;
    struct {
        uint32_t base, size;
        const char *prefix;
    } code_windows[64] = {0};
    unsigned code_window_count = 0;
    SaturnPerfWindow perf_window = {0};
    const char *audio_path = NULL;
    const char *capture_dir = NULL;
    const char *pad_replay_path = NULL, *pad_record_path = NULL;
    const char *diagnostic_path = NULL;
    bool diagnostic_playback = false;
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    const char *miss_path = NULL;
#endif
    uint64_t capture_period = 0, capture_first = 0;
    PadPulse pads[2][32];
    unsigned pad_count[2] = {0};
    bool fit_to_screen = false;
    bool hidden_window = false, start_paused = false;
    unsigned fit_width = 0, fit_height = 0, viewport_width = 0, viewport_height = 0;
    unsigned window_scale = 3, fullscreen = 0, volume = 100, perf_port = 0;
    unsigned samples = 1, interpolation_fps = 0, output_width = 0, output_height = 0;
    unsigned internal_resolution = 0; /* Zero: whatever the window scale and supersampling give. */
    bool match_display = false, hard_scaling = false;
#ifdef SATURNLLR_GPU_VIDEO
    unsigned capture_scale = 1;
#endif
#ifdef SATURNLLR_TITLE_QA
    const char *qa_scenario = NULL;
#endif
    for (int i = limit_index + 1; i < argc; ++i) {
        if (strcmp(argv[i], "--window") == 0 && frame_mode && !window_mode)
            window_mode = true;
        else if (strcmp(argv[i], "--hidden-window") == 0 && frame_mode && !window_mode && limit_index == 3)
            window_mode = hidden_window = true;
        else if (strcmp(argv[i], "--trace") == 0 && !trace)
            trace = true;
        else if (strcmp(argv[i], "--trace-cd") == 0 && !trace_cd)
            trace_cd = true;
        else if (strcmp(argv[i], "--video-status") == 0 && !video_status)
            video_status = true;
        else if (strcmp(argv[i], "--sound-status") == 0 && !sound_slots)
            sound_slots = true;
        else if (strcmp(argv[i], "--host-clock") == 0)
            host_clock = true;
        else if (strcmp(argv[i], "--fit-to-screen") == 0)
            fit_to_screen = true;
        else if (strcmp(argv[i], "--fit-viewport") == 0 && i + 2 < argc) {
            if (!parse_display_number(argv[++i], 1, 16384, &viewport_width) ||
                !parse_display_number(argv[++i], 1, 16384, &viewport_height)) {
                fputs("Picture shape needs a positive width and height up to 16384\n", stderr);
                return 2;
            }
            fit_to_screen = true;
        }
        else if (strcmp(argv[i], "--fit-size") == 0 && i + 2 < argc) {
            if (!parse_display_number(argv[++i], 1, 16384, &fit_width) ||
                !parse_display_number(argv[++i], 1, 16384, &fit_height)) {
                fputs("Fit size needs a positive width and height up to 16384\n", stderr);
                return 2;
            }
        }
        else if (strcmp(argv[i], "--window-scale") == 0 && i + 1 < argc) {
            if (!parse_display_number(argv[++i], 1, 8, &window_scale))
                return 2;
#ifdef SATURNLLR_GPU_VIDEO
            capture_scale = window_scale;
#endif
        }
        else if (strcmp(argv[i], "--supersampling") == 0 && i + 1 < argc) {
            if (!parse_display_number(argv[++i], 1, 16, &samples) || (samples & (samples - 1)))
                return 2;
        }
        else if (strcmp(argv[i], "--internal-resolution") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "display") == 0)
                match_display = true;
            else if (!parse_display_number(argv[i], 1, SATURN_RUNNER_MAX_SCALE, &internal_resolution))
                return 2;
        }
        else if (strcmp(argv[i], "--hard-scaling") == 0)
            hard_scaling = true;
        else if (strcmp(argv[i], "--output-size") == 0 && i + 2 < argc) {
            if (!parse_display_number(argv[++i], 1, 16384, &output_width) ||
                !parse_display_number(argv[++i], 1, 16384, &output_height)) {
                fputs("Output size needs a positive width and height up to 16384\n", stderr);
                return 2;
            }
        }
        else if (strcmp(argv[i], "--interpolation-fps") == 0 && i + 1 < argc) {
            if (!parse_display_number(argv[++i], 61, 360, &interpolation_fps))
                return 2;
        }
        else if (strcmp(argv[i], "--fullscreen") == 0 && i + 1 < argc) {
            if (!parse_display_number(argv[++i], 0, 2, &fullscreen))
                return 2;
        }
        else if (strcmp(argv[i], "--volume") == 0 && i + 1 < argc) {
            if (!parse_display_number(argv[++i], 0, 100, &volume))
                return 2;
        }
        else if (strcmp(argv[i], "--perf-port") == 0 && !perf_port && i + 1 < argc) {
            if (!parse_display_number(argv[++i], 1, 65535, &perf_port))
                return 2;
        }
        else if (strcmp(argv[i], "--start-paused") == 0)
            start_paused = true;
        else if (strcmp(argv[i], "--disc") == 0 && !cue && i + 1 < argc)
            cue = argv[++i];
        else if (strcmp(argv[i], "--battery") == 0 && !battery_path && i + 1 < argc)
            battery_path = argv[++i];
        else if (strcmp(argv[i], "--dump-sound-ram") == 0 && !sound_dump && i + 1 < argc)
            sound_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-high-ram") == 0 && !high_ram_dump && i + 1 < argc)
            high_ram_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-low-ram") == 0 && !low_ram_dump && i + 1 < argc)
            low_ram_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-scu-dsp") == 0 && !scu_dsp_dump && i + 1 < argc)
            scu_dsp_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-vdp1-ram") == 0 && !vdp1_dump && i + 1 < argc)
            vdp1_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-vdp1-frames") == 0 && !frames_dump && i + 1 < argc)
            frames_dump = argv[++i];
        else if (strcmp(argv[i], "--dump-vdp2") == 0 && !vdp2_vram_dump && i + 2 < argc) {
            vdp2_vram_dump = argv[++i];
            vdp2_cram_dump = argv[++i];
        }
        else if (strcmp(argv[i], "--frame") == 0 && !frame_path && i + 1 < argc)
            frame_path = argv[++i];
        else if (strcmp(argv[i], "--frame-times") == 0 && !times_path && i + 1 < argc)
            times_path = argv[++i];
        else if (strcmp(argv[i], "--frame-hash") == 0 && !hash_path && i + 1 < argc)
            hash_path = argv[++i];
        else if (strcmp(argv[i], "--perf") == 0 && !perf_path && i + 1 < argc)
            perf_path = argv[++i];
#ifdef SATURNLLR_FUNCTION_CPU
        else if (strcmp(argv[i], "--native-misses") == 0 && !native_misses_path && i + 1 < argc)
            native_misses_path = argv[++i];
#endif
        else if (strcmp(argv[i], "--capture-code-image") == 0 && code_image_count<16 && i+1<argc) {
            const char *part=argv[++i];
            uint32_t values[3];
            for (unsigned v=0;v<3;++v) {
                char *end;
                errno=0;
                const unsigned long long value=strtoull(part,&end,0);
                if (errno || end==part || *end!=':' || value>UINT32_MAX) {
                    fputs("Expected entry:base:size:new-file for code image preparation\n",stderr);
                    return 2;
                }
                values[v]=(uint32_t)value;part=end+1;
            }
            if (!*part || !values[2] || values[2]>1024*1024) return 2;
            code_images[code_image_count].entry=values[0];
            code_images[code_image_count].base=values[1];
            code_images[code_image_count].size=values[2];
            code_images[code_image_count++].path=part;
        }
        else if (strcmp(argv[i], "--code-window") == 0 && code_window_count < 64 && i + 1 < argc) {
            const char *part = argv[++i];
            uint32_t values[2];
            for (unsigned v = 0; v < 2; ++v) {
                errno = 0;
                const unsigned long long value = strtoull(part, &end, 0);
                if (errno || end == part || *end != ':' || value > UINT32_MAX) {
                    fputs("Expected base:size:new-prefix for a code window\n", stderr);
                    return 2;
                }
                values[v] = (uint32_t)value;
                part = end + 1;
            }
            if (!*part || strlen(part) > 3900)
                return 2;
            code_windows[code_window_count].base = values[0];
            code_windows[code_window_count].size = values[1];
            code_windows[code_window_count++].prefix = part;
        }
        else if (strcmp(argv[i], "--execution-map") == 0 && !execution_path && i + 1 < argc)
            execution_path = argv[++i];
        else if (strcmp(argv[i], "--perf-window") == 0 && !perf_window.count && i + 1 < argc) {
            if (!saturn_perf_parse_window(argv[++i], &perf_window)) {
                fputs("Provide a positive first field and count for --perf-window\n", stderr);
                return 2;
            }
        }
        else if (strcmp(argv[i], "--pad-replay") == 0 && !pad_replay_path && i + 1 < argc)
            pad_replay_path = argv[++i];
        else if (strcmp(argv[i], "--record-pad-reads") == 0 && !pad_record_path && i + 1 < argc)
            pad_record_path = argv[++i];
        else if (!diagnostic_path && i + 1 < argc &&
                 (!strcmp(argv[i], "--record-diagnostic") || !strcmp(argv[i], "--replay-diagnostic"))) {
            diagnostic_playback = !strcmp(argv[i], "--replay-diagnostic");
            diagnostic_path = argv[++i];
        }
        else if (strcmp(argv[i], "--audio") == 0 && !audio_path && i + 1 < argc)
            audio_path = argv[++i];
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
        else if (strcmp(argv[i], "--record-sh2-misses") == 0 && !miss_path && i + 1 < argc)
            miss_path = argv[++i];
#endif
        else if (strcmp(argv[i], "--capture-every") == 0 && frame_mode && !capture_dir && i + 2 < argc) {
            const char *period = argv[++i];
            errno = 0;
            capture_period = strtoull(period, &end, 10);
            if (!capture_period || errno || period[0] < '0' || period[0] > '9' || *end) {
                fputs("Provide a positive capture interval in frames\n", stderr);
                return 2;
            }
            capture_dir = argv[++i];
        }
        else if (strcmp(argv[i], "--capture-from") == 0 && !capture_first && i + 1 < argc) {
            const char *first = argv[++i];
            errno = 0;
            capture_first = strtoull(first, &end, 10);
            if (!capture_first || errno || first[0] < '0' || first[0] > '9' || *end) {
                fputs("Provide a positive first capture field\n", stderr);
                return 2;
            }
        }
        else if ((strcmp(argv[i], "--pad") == 0 || strcmp(argv[i], "--pad2") == 0) && i + 1 < argc) {
            const unsigned port = strcmp(argv[i], "--pad2") == 0;
            const unsigned index = pad_count[port];
            if (index == sizeof(pads[port]) / sizeof(*pads[port]) ||
                !parse_pad_pulse(argv[++i], &pads[port][index]) ||
                (index && pads[port][index].start < pads[port][index - 1].end)) {
                fputs("Provide up to 32 non-overlapping pulses per pad in chronological order\n", stderr);
                return 2;
            }
            ++pad_count[port];
        }
#ifdef SATURNLLR_TITLE_QA
        else if (strcmp(argv[i], "--qa-assisted-finish") == 0 && !qa_scenario)
            qa_scenario = "finish";
        else if (strcmp(argv[i], "--qa-assisted-tag") == 0 && !qa_scenario)
            qa_scenario = "tag";
        else if (strcmp(argv[i], "--qa-assisted-rival") == 0 && !qa_scenario)
            qa_scenario = "rival";
        else if (strcmp(argv[i], "--qa-assisted-ending") == 0 && !qa_scenario)
            qa_scenario = "ending";
        else if (strcmp(argv[i], "--qa-assisted-super-sonic") == 0 && !qa_scenario)
            qa_scenario = "super-sonic";
#endif
        else {
            fprintf(stderr, "Unknown or incomplete option %s\n", argv[i]);
            return 2;
        }
    }

    if ((fit_to_screen && !window_mode) || (fit_width && !frame_mode)) {
        fputs("Use --fit-to-screen with a window or --fit-size with a headless frame run\n", stderr);
        return 2;
    }
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    if (miss_path && window_mode) {
        fputs("Native miss tracing requires a headless run\n", stderr);
        return 2;
    }
#endif
#ifdef SATURNLLR_TITLE_QA
    if (qa_scenario && (!frame_mode || window_mode || !battery_path)) {
        fputs("Assisted QA requires headless frame mode and an isolated --battery file\n", stderr);
        return 2;
    }
    if (qa_scenario && diagnostic_path) {
        fputs("Diagnostic replay does not support assisted QA state changes\n", stderr);
        return 2;
    }
#endif
#ifdef SATURNLLR_REQUIRE_DISC
    if (!cue) {
        fputs("This title requires its original disc image. Supply --disc <disc.cue>.\n", stderr);
        return 2;
    }
#endif
#ifdef SATURNLLR_DESKTOP
    if (window_mode && (audio_path || pad_count[0] || pad_count[1])) {
        fputs("Use headless mode for WAV recording and scripted pad input\n", stderr);
        return 2;
    }
    if (hidden_window && fullscreen) {
        fputs("Use a windowed display mode for --hidden-window\n", stderr);
        return 2;
    }
#else
    if (window_mode) {
        fputs("Build with SATURNLLR_DESKTOP to open the Saturn window\n", stderr);
        return 2;
    }
#endif
    if ((times_path || hash_path) && (!frame_mode || window_mode)) {
        fputs("Frame timings and hashes require headless --frames mode\n", stderr);
        return 2;
    }
    if (pad_replay_path && (pad_count[0] || pad_count[1])) {
        fputs("Choose replay input or frame-based pad pulses\n", stderr);
        return 2;
    }
    if (diagnostic_path && (!frame_mode || pad_record_path ||
        (diagnostic_playback && (window_mode || battery_path || host_clock || fit_width ||
                                 pad_replay_path || pad_count[0] || pad_count[1])))) {
        fputs("Diagnostic playback requires headless --frames and uses its own battery, input and viewport\n", stderr);
        return 2;
    }
    if (interpolation_fps && !window_mode && (!output_width || !capture_dir || times_path || hash_path)) {
        fputs("Frame interpolation requires a window, or --output-size with --capture-every alone, which then shows the middle of a field\n", stderr);
        return 2;
    }
#ifndef SATURNLLR_GPU_VIDEO
    if (samples > 1 || interpolation_fps || internal_resolution || match_display) {
        fputs("Internal resolution, supersampling and frame interpolation require the GPU video provider\n", stderr);
        return 2;
    }
#endif
#if !defined(SATURNLLR_GPU_VIDEO) && !defined(SATURNLLR_DESKTOP)
    if (output_width || hard_scaling) {
        fputs("--output-size and --hard-scaling require a window or GPU video build\n", stderr);
        return 2;
    }
#endif
    if (output_width && (!frame_mode || window_mode)) {
        fputs("--output-size captures what a window would show from a headless frame run\n", stderr);
        return 2;
    }
    if (perf_window.count && !perf_path) {
        fputs("--perf-window requires --perf\n", stderr);
        return 2;
    }
    if (capture_first && !capture_dir) {
        fputs("--capture-from requires --capture-every\n", stderr);
        return 2;
    }
    if (!capture_first)
        capture_first = capture_period;
    if (!SATURNLLR_DEBUG_RINGS && (perf_port || perf_path || execution_path || code_image_count || code_window_count)) {
        fputs("Debug capture and listeners require a development build\n", stderr);
        return 2;
    }
    if (perf_port && !window_mode) {
        fputs("--perf-port requires a desktop run\n", stderr);
        return 2;
    }
    if (start_paused && !perf_port) {
        fputs("--start-paused requires --perf-port\n", stderr);
        return 2;
    }

    puts(saturn_build_quality);
#ifdef SATURNLLR_TITLE_BUILD_INFO
    puts("saturn_sources title=" SATURN_TITLE_SOURCE_COMMIT " engine=" SATURN_TITLE_ENGINE_COMMIT
         " ui=" SATURN_TITLE_UI_COMMIT);
#endif
    const double started = times_path ? monotonic_seconds() : 0.0;
    uint8_t *bytes = malloc(SATURN_BIOS_SIZE);
    if (!bytes || !load_firmware(argv[1], bytes)) {
        free(bytes);
        return 2;
    }
#if defined(SATURNLLR_SH2_INTERPRETER) || defined(SATURNLLR_FUNCTION_CPU)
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
#ifdef SATURNLLR_FUNCTION_CPU
    if (!saturn_machine_set_function_code(machine, function_modules, sizeof(function_modules) / sizeof(*function_modules)) ||
        !saturn_machine_set_function_handoffs(machine, function_handoffs, SATURN_FUNCTION_HANDOFF_COUNT)) {
        fputs("Invalid native SH-2 function images\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
    puts("saturn_profile cpu=function time=events disc=" SATURNLLR_DISC_PROVIDER
         " audio=" SATURNLLR_AUDIO_PROVIDER " boot=" SATURNLLR_BOOT_PROVIDER " video=" SATURNLLR_VIDEO_PROVIDER);
#elif defined(SATURNLLR_SH2_INTERPRETER)
    puts("saturn_profile cpu=interpreter time=lockstep disc=" SATURNLLR_DISC_PROVIDER
         " audio=" SATURNLLR_AUDIO_PROVIDER " boot=" SATURNLLR_BOOT_PROVIDER " video=" SATURNLLR_VIDEO_PROVIDER);
#else
    puts("saturn_profile cpu=catalog time=lockstep disc=" SATURNLLR_DISC_PROVIDER
         " audio=" SATURNLLR_AUDIO_PROVIDER " boot=" SATURNLLR_BOOT_PROVIDER " video=" SATURNLLR_VIDEO_PROVIDER);
#endif
#ifdef SATURNLLR_NATIVE_DSP
    if (!saturn_machine_set_dsp_catalog(machine, &saturn_sound_dsp_catalog)) {
        fputs("Invalid native sound DSP catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
#ifdef SATURNLLR_NATIVE_SCU_DSP
    if (!saturn_machine_set_scu_dsp_catalog(machine, &saturn_scu_dsp_catalog)) {
        fputs("Invalid native SCU DSP catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 1;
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
#ifdef SATURNLLR_NATIVE_EXTRA_SOUND
    static const M68kStepModule *const sound_catalogs[] = {SATURNLLR_EXTRA_SOUND_ENTRIES};
    if (!saturn_machine_set_additional_sound_programs(machine, sound_catalogs,
                                                      sizeof(sound_catalogs) / sizeof(*sound_catalogs))) {
        fputs("Invalid additional native sound catalog\n", stderr);
        saturn_machine_destroy(machine);
        free(bytes);
        return 2;
    }
#endif
    SaturnCue *disc = NULL;
    const SaturnDiscSource *source = NULL;
    if (cue) {
        disc = saturn_cue_open(cue);
        source = saturn_cue_source(disc);
        if (!source || !saturn_machine_set_disc(machine, source)) {
            fprintf(stderr, "Could not open disc image %s\n", cue);
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            free(bytes);
            return 2;
        }
        printf("disc tracks=%u leadout_fad=%" PRIu32 "\n", source->layout.track_count, source->layout.leadout_fad);
    }
    SaturnReplaySession diagnostic = {.driver = "software", .fit = fit_to_screen || fit_width};
    if (diagnostic_playback) {
        if (!saturn_replay_session_open(&diagnostic, diagnostic_path, true, argv[0], bytes, source)) {
            fprintf(stderr, "Could not open matching Saturn diagnostic playback in %s (check build, BIOS and disc)\n",
                    diagnostic_path);
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            free(bytes);
            return 2;
        }
        pad_replay_path = diagnostic.pads;
#ifdef SATURNLLR_GPU_VIDEO
        capture_scale = diagnostic.scale;
        samples = diagnostic.samples;
        internal_resolution = diagnostic.fine_lines ? diagnostic.scale : 0;
        match_display = false;
#endif
    }
#if !defined(SATURNLLR_FUNCTION_CPU) && (defined(SATURNLLR_NATIVE_BIOS_RAM) || defined(SATURNLLR_NATIVE_BIOS_LATE) || \
    defined(SATURNLLR_NATIVE_BIOS_RESTART) || defined(SATURNLLR_NATIVE_BIOS_EXTRA_RAM) || \
    defined(SATURNLLR_TITLE_NATIVE_CATALOG))
    static const Sh2Catalog *const ram_catalogs[] = {
#ifdef SATURNLLR_TITLE_NATIVE_CATALOG
        &SATURNLLR_TITLE_NATIVE_CATALOG,
#endif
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
    size_t first_catalog = 0;
#ifdef SATURNLLR_TITLE_NATIVE_CATALOG
    first_catalog = !diagnostic.fit;
#endif
    if (!saturn_machine_set_ram_catalogs(machine, ram_catalogs + first_catalog,
                                         sizeof(ram_catalogs) / sizeof(*ram_catalogs) - first_catalog)) {
        fputs("Invalid native BIOS work RAM catalog\n", stderr);
        saturn_machine_destroy(machine);
        saturn_cue_close(disc);
        saturn_replay_session_close(&diagnostic);
        free(bytes);
        return 2;
    }
#endif
    if (trace_cd)
        saturn_machine_set_cd_command_sink(machine, trace_cd_command, stdout);
    if (diagnostic.fit && !saturn_machine_enable_wide_video(machine)) {
        fputs("Could not allocate the widescreen raster\n", stderr);
        saturn_machine_destroy(machine);
        saturn_cue_close(disc);
        saturn_replay_session_close(&diagnostic);
        free(bytes);
        return 2;
    }
#ifdef SATURNLLR_TITLE_WIDE_SCENES
    if (diagnostic.fit)
        saturn_machine_set_wide_title(machine, &saturn_wide_title);
#endif
#ifdef SATURNLLR_TITLE_WIDE_QUAD_X
    if (diagnostic.fit)
        saturn_machine_enable_wide_quad_x(machine);
#endif
#if defined(SATURNLLR_GPU_VIDEO) || defined(SATURNLLR_DESKTOP)
    SaturnGpuVideo *gpu = NULL;
#endif
    unsigned pixel_scale = 1;
#ifdef SATURNLLR_GPU_VIDEO
    pixel_scale = window_mode ? window_scale : capture_scale;
    /* Window enlargement should not multiply the supersampled raster cost. */
    if (window_mode && samples > 1 && pixel_scale > 2)
        pixel_scale = 2;
    if (match_display) {
        internal_resolution = saturn_runner_scale_for(output_height ? output_height : saturn_gpu_video_display_height());
        printf("internal resolution=%u (to match the display)\n", internal_resolution);
    }
    if (internal_resolution)
        pixel_scale = internal_resolution;
    const unsigned max_scale = 16 / saturn_gpu_sample_grid(samples);
    if (pixel_scale > max_scale) {
        if (internal_resolution)
            printf("internal resolution=%u (%u asked for, the most with %u samples)\n", max_scale, pixel_scale, samples);
        pixel_scale = max_scale;
    }
    const SaturnGpuVideoOptions video_options = {
        .scale = pixel_scale, .samples = samples, .interpolation = interpolation_fps != 0,
        .fine_lines = internal_resolution != 0, .hard_scaling = hard_scaling,
        .driver = diagnostic_playback ? diagnostic.driver : NULL
    };
    gpu = saturn_gpu_video_open(machine, &video_options);
    if (!gpu) {
        saturn_machine_destroy(machine);
        saturn_cue_close(disc);
        saturn_replay_session_close(&diagnostic);
        free(bytes);
        return 2;
    }
    snprintf(diagnostic.driver, sizeof(diagnostic.driver), "%s", saturn_gpu_video_driver(gpu));
#endif
    diagnostic.scale = pixel_scale;
    diagnostic.samples = samples;
    diagnostic.fine_lines = internal_resolution != 0;
    Sh2StepResult result = saturn_machine_power_on(machine);
    const char *boot_error = saturn_machine_boot_error(machine);
    if (boot_error) {
        fprintf(stderr, "Saturn direct boot: %s\n", boot_error);
#ifdef SATURNLLR_GPU_VIDEO
        saturn_gpu_video_close(gpu);
#endif
        saturn_machine_destroy(machine);
        saturn_cue_close(disc);
        saturn_replay_session_close(&diagnostic);
        free(bytes);
        return 2;
    }
    saturn_machine_set_video_target(machine, fit_width, fit_height);
    for (unsigned c=0;c<code_image_count;++c) {
        code_images[c].bytes=malloc(code_images[c].size);
        if (!saturn_machine_capture_code_image(machine,code_images[c].entry,code_images[c].base,
                code_images[c].size,code_images[c].bytes,&code_images[c].captured)) {
            fputs("Invalid code image preparation span\n",stderr);
            for (unsigned image=0;image<=c;++image) free(code_images[image].bytes);
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            saturn_replay_session_close(&diagnostic);
            free(bytes);
            return 2;
        }
    }
    for (unsigned w = 0; w < code_window_count; ++w) {
        if (!saturn_machine_record_code_window(machine, code_windows[w].base, code_windows[w].size)) {
            fputs("Code windows need a span of one work RAM bank and the preparation build\n", stderr);
#ifdef SATURNLLR_GPU_VIDEO
            saturn_gpu_video_close(gpu);
#endif
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            saturn_replay_session_close(&diagnostic);
            free(bytes);
            return 2;
        }
    }
    if (result == SH2_STEP_OK && pad_count[1])
        saturn_machine_set_digital_pad(machine, 2, true, 0);
    if (result == SH2_STEP_OK && ((battery_path && !saturn_battery_read(battery_path, machine)) ||
        (diagnostic_playback && !saturn_battery_read_required(diagnostic.battery, machine)))) {
#ifdef SATURNLLR_GPU_VIDEO
        saturn_gpu_video_close(gpu);
#endif
        saturn_machine_destroy(machine);
        saturn_cue_close(disc);
        saturn_replay_session_close(&diagnostic);
        free(bytes);
        return 2;
    }
    if (result == SH2_STEP_OK && (window_mode || host_clock) && !saturn_battery_seed_host_clock(machine))
        fputs("Could not seed the Saturn setup clock from the host time\n", stderr);
    WaveOutput wave = {0};
    if (audio_path) {
        wave.file = recomp_file_open_exclusive(audio_path,1);
        if (!wave.file || fseek(wave.file, 44, SEEK_SET) != 0) {
            perror(audio_path);
            if (wave.file)
                fclose(wave.file);
#ifdef SATURNLLR_GPU_VIDEO
            saturn_gpu_video_close(gpu);
#endif
            saturn_machine_destroy(machine);
            saturn_cue_close(disc);
            saturn_replay_session_close(&diagnostic);
            free(bytes);
            return 2;
        }
        saturn_machine_set_audio_sink(machine, capture_audio, &wave);
    }
    const Sh2State *state = saturn_machine_cpu_state(machine, SATURN_MASTER);
#ifdef SATURNLLR_DESKTOP
    SaturnDesktop *desktop = window_mode ? saturn_desktop_open(SATURNLLR_TITLE_NAME, fit_to_screen, hard_scaling, window_scale,
                                                               fullscreen, hidden_window ? 0 : volume,
                                                               input, gpu, hidden_window, interpolation_fps) : NULL;
    if (window_mode && !desktop) {
        if (wave.file)
            fclose(wave.file);
#ifdef SATURNLLR_GPU_VIDEO
        saturn_gpu_video_close(gpu);
#endif
        saturn_machine_destroy(machine);
        saturn_cue_close(disc);
        free(bytes);
        return 2;
    }
    if (desktop)
        saturn_machine_set_audio_sink(machine, saturn_desktop_audio, desktop);
#endif
    FILE *times = times_path ? recomp_file_open_exclusive(times_path,0) : NULL;
    bool times_ok = !times_path || (times && fputs("frame,elapsed_seconds,frame_seconds\n", times) >= 0);
    if (!times_ok)
        perror(times_path);
    FrameHashes hashes = {0};
    if (hash_path && !open_frame_hashes(&hashes, hash_path)) {
        perror(hash_path);
        times_ok = false;
    }
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    Sh2MissLog *misses = miss_path ? calloc(1, sizeof(*misses)) : NULL;
    bool miss_log_ok = !miss_path || (misses && (misses->file = recomp_file_open_exclusive(miss_path,0)) &&
                                      fputs("frame,cpu,physical_pc,opcode\n", misses->file) >= 0);
    if (miss_path && !miss_log_ok)
        fprintf(stderr, "Could not open the native miss trace at %s\n", miss_path);
    if (miss_path && miss_log_ok)
        saturn_machine_set_sh2_miss_sink(machine, record_sh2_miss, misses);
#else
    const bool miss_log_ok = true;
#endif
    if (diagnostic_path && !diagnostic_playback && result == SH2_STEP_OK) {
        if (saturn_replay_session_open(&diagnostic, diagnostic_path, false, argv[0], bytes, source) &&
            saturn_battery_snapshot(diagnostic.battery, machine))
            pad_record_path = diagnostic.pads;
        else {
            fprintf(stderr, "Could not start Saturn diagnostics in %s\n", diagnostic_path);
            saturn_replay_session_close(&diagnostic);
        }
    }
    SaturnPadReplay pad_replay;
    bool pad_ok = saturn_pad_replay_open(&pad_replay, machine, pad_replay_path, pad_record_path);
    pad_replay.strict = diagnostic_playback;
    pad_replay.optional_output = diagnostic_path && !diagnostic_playback;
    if (!pad_ok && pad_replay.optional_output && !pad_replay_path) {
        pad_ok = true;
        pad_record_path = NULL;
        saturn_replay_session_close(&diagnostic);
    }
    if (pad_ok && (pad_replay_path || pad_record_path))
        saturn_machine_set_pad_poll(machine, saturn_pad_replay_poll, &pad_replay);
    printf("reset pc=%08" PRIx32 " sp=%08" PRIx32 " sr=%08" PRIx32 "\n",
           state->pc, state->r[15], state->sr);
    unsigned pulse[2] = {0};
    unsigned failed_frames = 0;
    bool presentation_ok = true;
    FrameImage image = {.capacity = saturn_runner_capture_bytes(pixel_scale), .output_width = output_width,
                        .output_height = output_height, .hard_scaling = hard_scaling};
#ifdef SATURNLLR_GPU_VIDEO
    image.gpu = gpu;
#endif
    SaturnHostSampler *sampler = SATURNLLR_DEBUG_RINGS ? saturn_host_sampler_start() : NULL;
#ifdef SATURNLLR_DESKTOP
    SaturnPerfQuery *query = perf_port ? saturn_perf_query_open(perf_port) : NULL;
    if (perf_port && !query) {
        fprintf(stderr, "Could not bind the Saturn performance query to loopback port %u\n", perf_port);
        presentation_ok = false;
    }
    ReviewContext review = {&image, &pad_replay};
    saturn_perf_query_review(query, start_paused, review_capture, review_input_live, &review);
#endif
    SaturnBatterySaver battery_saver = {0};
    for (uint64_t i = 0; i < count && result == SH2_STEP_OK && times_ok && miss_log_ok &&
                         pad_ok && !pad_replay.failed && presentation_ok; ++i) {
        unsigned field_width = fit_width, field_height = fit_height;
#ifdef SATURNLLR_DESKTOP
        /* Review commands execute on the owner thread at a field boundary.
         * Keep native events responsive while paused without advancing guest
         * frames, replay indices, audio production or performance windows. */
        if (query) {
            saturn_perf_query_poll(query, machine, sampler);
            while (saturn_perf_query_paused(query) && !saturn_perf_query_quit(query)) {
                uint16_t ignored[2];
                bool connected[2];
                if (desktop && !saturn_desktop_poll(desktop, ignored, connected))
                    goto review_finished;
                saturn_perf_query_poll(query, machine, sampler);
#ifdef _WIN32
                Sleep(5);
#else
                const struct timespec delay = {0, 5000000};
                nanosleep(&delay, NULL);
#endif
            }
            if (saturn_perf_query_quit(query))
                break;
        }
#endif
        const double frame_start = times ? monotonic_seconds() : 0.0;
        const uint64_t wall_start = frame_mode ? saturn_perf_now() : 0;
#ifdef SATURNLLR_DESKTOP
        if (desktop) {
            uint16_t pressed[2];
            bool connected[2];
            if (!saturn_desktop_poll(desktop, pressed, connected))
                break;
            if (!saturn_desktop_video_target(desktop, &field_width, &field_height)) {
                fprintf(stderr, "Could not read the Saturn render size\n");
                presentation_ok = false;
                break;
            }
            if (fit_width) { field_width=fit_width; field_height=fit_height; }
            if (viewport_width && field_width && field_height) {
                if ((uint64_t)field_width * viewport_height > (uint64_t)field_height * viewport_width)
                    field_width = (unsigned)((uint64_t)field_height * viewport_width / viewport_height);
                else
                    field_height = (unsigned)((uint64_t)field_width * viewport_height / viewport_width);
            }
            for (unsigned port = 0; port < 2; ++port)
                saturn_machine_set_digital_pad(machine, port + 1, connected[port], pressed[port]);
        }
#endif
        if (diagnostic_playback && !saturn_replay_read_viewport(&diagnostic, i + 1, &field_width, &field_height)) {
            presentation_ok = false;
            break;
        }
        if (fit_to_screen || diagnostic_playback)
            saturn_machine_set_video_target(machine, field_width, field_height);
        for (unsigned port = 0; port < 2; ++port) {
            unsigned *index = &pulse[port];
            const char *label = port ? "pad2" : "pad";
            if (*index < pad_count[port] && i == pads[port][*index].end) {
                saturn_machine_set_digital_pad(machine, port + 1, true, 0);
                printf("%s frame=%" PRIu64 " buttons=0000\n", label, saturn_machine_frame_count(machine));
                ++*index;
            }
            if (*index < pad_count[port] && i == pads[port][*index].start) {
                const unsigned buttons = pads[port][*index].buttons;
                saturn_machine_set_digital_pad(machine, port + 1, true, (uint16_t)buttons);
                printf("%s frame=%" PRIu64 " buttons=%04x\n", label, saturn_machine_frame_count(machine), buttons);
            }
        }
#ifdef SATURNLLR_TITLE_QA
        if (qa_scenario && saturn_title_qa_finished(machine, qa_scenario))
            break;
#endif
        if (trace) {
            uint16_t word;
            const char *unit = frame_mode ? "frame" : "step";
            if (saturn_machine_fetch_word(machine, state->pc, &word))
                printf("%s=%" PRIu64 " pc=%08" PRIx32 " word=%04x\n", unit, i, state->pc, (unsigned)word);
            else
                printf("%s=%" PRIu64 " pc=%08" PRIx32 "\n", unit, i, state->pc);
        }
        result = frame_mode ? saturn_machine_run_frame(machine) : saturn_machine_step(machine);
        if (saturn_machine_application_ended(machine)) {
            puts("application ended: it started the console's CD player");
            break;
        }
        if (battery_path && result == SH2_STEP_OK && !saturn_battery_autosave(&battery_saver, battery_path, machine))
            fputs("The game's save is not on disk yet. Trying again in ten seconds\n", stderr);
        if (code_image_count && !execution_path && result==SH2_STEP_OK) {
            bool complete=true;
            for (unsigned c=0;c<code_image_count;++c) complete &= code_images[c].captured;
            if (complete) break;
        }
#ifdef SATURNLLR_TITLE_WIDE_HUD
        if (result == SH2_STEP_OK && diagnostic.fit)
            saturn_machine_set_wide_hud(machine, SATURNLLR_TITLE_WIDE_HUD(machine));
#endif
        if (result == SH2_STEP_OK && diagnostic.viewports && !diagnostic_playback &&
            !saturn_replay_record_viewport(&diagnostic, i + 1, field_width, field_height, pad_replay.output)) {
            fputs("Could not continue the Saturn diagnostic recording\n", stderr);
            saturn_replay_session_close(&diagnostic);
        }
#ifdef SATURNLLR_DESKTOP
        if (desktop && result == SH2_STEP_OK && !saturn_desktop_present(desktop, machine)) {
            presentation_ok = false;
            break;
        }
#endif
        const bool capture = capture_dir && i + 1 >= capture_first && (i + 1 - capture_first) % capture_period == 0;
        if (result != SH2_STEP_OK)
            continue;
        bool rendered = true;
#ifdef SATURNLLR_GPU_VIDEO
        // What a field shows depends on the pictures before it.
        if (interpolation_fps && !window_mode && !saturn_gpu_video_prepare_motion(gpu, machine)) {
            fprintf(stderr, "Frame %" PRIu64 " motion failed\n", i + 1);
            ++failed_frames;
            break;
        }
        if (times && !capture && !hash_path)
            rendered = saturn_gpu_video_render(gpu, machine);
        else
#endif
        if (times || capture || hash_path)
            rendered = render_frame(machine, &image);
        if (!rendered) {
            fprintf(stderr, "Frame %" PRIu64 " render failed\n", i + 1);
            ++failed_frames;
            if (times)
                break;
            continue;
        }
        if (frame_mode)
            saturn_machine_perf_wall(machine, wall_start, saturn_perf_now());
        if (times) {
            const double now = monotonic_seconds();
            times_ok = fprintf(times, "%" PRIu64 ",%.9f,%.9f\n", i + 1, now - started, now - frame_start) > 0;
        }
        if (hash_path && !hash_frame(&hashes, &image, i + 1))
            times_ok = false;
        if (capture) {
            char path[4096];
            const int length = snprintf(path, sizeof(path), "%s/frame-%06" PRIu64 ".png", capture_dir, i + 1);
            if (length < 0 || (size_t)length >= sizeof(path) || !dump_frame(&image, path)) {
                fprintf(stderr, "Frame %" PRIu64 " capture failed\n", i + 1);
                ++failed_frames;
            }
        }
    }
#ifdef SATURNLLR_DESKTOP
review_finished:
    if (desktop) {
        const SaturnDesktopAudioStats audio = saturn_desktop_stop_audio(desktop);
        printf("desktop audio device_hz=%d fill_ms=%.1f pushed=%" PRIu64 " pulled=%" PRIu64 " underruns=%" PRIu64
               " overflow_drops=%" PRIu64 " concealed=%" PRIu64 " recoveries=%" PRIu64 "\n",
               audio.device_hz, audio.fill_ms, audio.pushed_frames, audio.pulled_frames, audio.underruns,
               audio.overflow_drops, audio.stretch_events, audio.recoveries);
#ifdef SATURNLLR_GPU_VIDEO
        if (interpolation_fps) {
            uint64_t frames, generated, pictures;
            saturn_gpu_video_motion_counts(gpu, &frames, &generated, &pictures);
            printf("desktop video target_fps=%u presented=%" PRIu64 " interpolated=%" PRIu64 " pictures=%" PRIu64 "\n",
                   interpolation_fps, frames, generated, pictures);
        }
#endif
    }
#endif
    saturn_host_sampler_stop(sampler);
    printf("frames=%" PRIu64 " failed_captures=%u\n", saturn_machine_frame_count(machine), failed_frames);
    printf("pad_polls=%" PRIu64 "\n", saturn_machine_pad_polls(machine));
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    printf("result=%s pc=%08" PRIx32 " native=%" PRIu64 " native_work_ram=%" PRIu64
           " interpreted=%" PRIu64 " clocks=%" PRIu64 " interrupts=%" PRIu64 "\n", result_name(result),
           state->pc, stats.native_steps, stats.native_work_ram_steps, stats.interpreted_steps,
           stats.elapsed_clocks, stats.interrupts);
    const unsigned last_cpu = saturn_machine_last_cpu(machine);
    const SaturnCpuStats slave_stats = saturn_machine_cpu_stats(machine, SATURN_SLAVE);
    const Sh2State *slave = saturn_machine_cpu_state(machine, SATURN_SLAVE);
    if (slave_stats.elapsed_clocks || last_cpu == SATURN_SLAVE)
        printf("slave pc=%08" PRIx32 " native=%" PRIu64 " interpreted=%" PRIu64
               " clocks=%" PRIu64 " interrupts=%" PRIu64 " last_cpu=%u hle_wait=%" PRIu64 "\n",
               slave->pc, slave_stats.native_steps, slave_stats.interpreted_steps,
               slave_stats.elapsed_clocks, slave_stats.interrupts, last_cpu, slave_stats.hle_wait_steps);
    const SaturnScuDspStats scu_dsp = saturn_machine_scu_dsp_stats(machine);
    if (scu_dsp.native_steps || scu_dsp.interpreted_steps || scu_dsp.status)
        printf("SCU DSP status=%u pc=%02x word=%08" PRIx32 " native=%" PRIu64 " interpreted=%" PRIu64 "\n",
               scu_dsp.status, scu_dsp.pc, scu_dsp.word, scu_dsp.native_steps, scu_dsp.interpreted_steps);
    for (unsigned i = 0; i < 16; ++i)
        printf("r%u=%08" PRIx32 "%c", i, state->r[i], i == 15 ? '\n' : ' ');
    printf("sr=%08" PRIx32 " pr=%08" PRIx32 " gbr=%08" PRIx32 " vbr=%08" PRIx32 "\n",
           state->sr, state->pr, state->gbr, state->vbr);
    const M68kStepState *sound = saturn_machine_sound_state(machine);
    const M68kStepResult sound_status = saturn_machine_sound_status(machine);
    uint64_t sound_native, sound_interpreted;
    saturn_machine_sound_cpu_coverage(machine, &sound_native, &sound_interpreted);
    printf("sound status=%d pc=%08" PRIx32 " sp=%08" PRIx32
           " instructions=%" PRIu64 " clocks=%" PRIu64 " native=%" PRIu64 " interpreted=%" PRIu64 "\n",
           (int)sound_status, sound->regs.PC, sound->regs.A[7], sound_native + sound_interpreted, sound->cycles,
           sound_native, sound_interpreted);
    uint64_t audible;
    const uint64_t sampled = saturn_machine_audio_samples(machine, &audible);
    printf("sound samples=%" PRIu64 " nonzero=%" PRIu64 "\n", sampled, audible);
    uint64_t dsp_native, dsp_interpreted;
    saturn_machine_sound_dsp_coverage(machine, &dsp_native, &dsp_interpreted);
    printf("SCSP DSP native=%" PRIu64 " interpreted=%" PRIu64 "\n", dsp_native, dsp_interpreted);
    /* Count retired guest instructions, never timing or host operations. An
       inactive processor has no share; print it so reports remain comparable. */
    const char *const processors[] = {"master-sh2", "slave-sh2", "sound-m68000", "scu-dsp", "scsp-dsp"};
    const uint64_t native_counts[] = {stats.native_steps, slave_stats.native_steps,
                                     sound_native, scu_dsp.native_steps, dsp_native};
    const uint64_t interpreted_counts[] = {stats.interpreted_steps, slave_stats.interpreted_steps,
                                          sound_interpreted, scu_dsp.interpreted_steps, dsp_interpreted};
    for (unsigned i = 0; i < sizeof(processors) / sizeof(*processors); ++i) {
        const double total = (double)native_counts[i] + (double)interpreted_counts[i];
        printf("native_share processor=%s native=%" PRIu64 " interpreted=%" PRIu64 " percent=%.6f active=%u\n",
               processors[i], native_counts[i], interpreted_counts[i],
               total ? 100.0 * (double)native_counts[i] / total : 0.0, total != 0.0);
    }
    const SaturnCpuStats *const sh2_stats[] = {&stats, &slave_stats};
    /* reason: what ended native execution. origin: the same instructions, with a return
       into an interpreted caller counted under the fallback that put the caller there.
       other: steps outside any episode, as in every catalog build. */
    for (unsigned i = 0; i < 2; ++i) {
        const SaturnCpuStats *s = sh2_stats[i];
        uint64_t unattributed = s->interpreted_steps;
        for (unsigned j = 0; j < SATURN_NATIVE_MISS_REASONS; ++j) {
            unattributed -= s->interpreted_by_reason[j];
            if (s->interpreted_by_reason[j] || s->interpreted_by_origin[j])
                printf("native_interpreted processor=%s reason=%s instructions=%" PRIu64 " origin=%" PRIu64 "\n",
                       processors[i], miss_reasons[j], s->interpreted_by_reason[j], s->interpreted_by_origin[j]);
        }
        if (unattributed)
            printf("native_interpreted processor=%s reason=other instructions=%" PRIu64 " origin=%" PRIu64 "\n",
                   processors[i], unattributed, unattributed);
    }
    for (unsigned i = 0; i < 2; ++i) {
        const SaturnCpuStats *s = sh2_stats[i];
        printf("native_episodes processor=%s episodes=%" PRIu64 " rebound=%" PRIu64 " in_fallback=%u\n",
               processors[i], s->fallback_episodes, s->native_rebounds, s->in_fallback);
    }
#ifdef SATURNLLR_TITLE_WIDE_SCENES
    {
        SaturnWideReport wide;
        saturn_machine_wide_report(machine, &wide);
        const char *scene = saturn_machine_wide_scene(machine);
        printf("widescreen scene=%s sites_reached=%u sites_interpreted=%u sites_refused=%u objects_without_a_side=%u", scene ? scene : "none",
               wide.sites_reached, wide.sites_interpreted, wide.sites_refused, wide.unknown_keys);
        for (unsigned i = 0; i < wide.unknown_keys; ++i)
            printf("%c%08" PRIx32, i ? ',' : ':', wide.keys[i]);
        putchar('\n');
        for (unsigned i = 0; i < wide.rooms; ++i)
            printf("game_list at=%08" PRIx32 " fewest_free=%" PRId32 " field=%" PRIu64 " left_out=%" PRIu64 "\n",
                   wide.room[i].pc, wide.room[i].lowest, wide.room[i].field, wide.room[i].dropped);
        SaturnAddedReport added;
        saturn_machine_added_report(machine, &added);
        if (added.lists)
            printf("added_drawing lists=%" PRIu64 " polygons=%" PRIu64 " most=%u of=%u left_out=%" PRIu64 " misplaced=%" PRIu64 " undrawn=%" PRIu64 "\n",
                   added.lists, added.polygons, added.most_polygons, SATURN_ADDED_POLYGONS, added.left_out, added.misplaced, added.undrawn);
    }
#endif
#ifdef SATURNLLR_FUNCTION_CPU
    size_t miss_count;
    uint64_t misses_lost;
    const SaturnNativeMiss *native_misses = saturn_machine_native_misses(machine, &miss_count, &misses_lost);
    for (size_t i = 0; i < miss_count; ++i) {
        const SaturnNativeMiss *m = &native_misses[i];
        printf("native_miss processor=%s target=%08" PRIx32 " source=%08" PRIx32 " reason=%s first_field=%" PRIu64 " hits=%" PRIu64
               " entry=%s interpreted=%u compiled=%u instructions=%" PRIu64 "\n", processors[m->cpu], m->target_pc, m->source_pc,
               miss_reasons[m->reason], m->first_field, m->hits, miss_entries[m->entry], m->interpreted, m->compiled, m->instructions);
    }
    printf("native_misses rows=%zu lost=%" PRIu64 "\n", miss_count, misses_lost);
    static const char *const writers[] = {"master-sh2", "slave-sh2", "master-dmac", "slave-dmac", "scu-dma", "mod"};
    size_t module_count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &module_count);
    for (size_t i = 0; i < module_count; ++i) {
        const SaturnNativeWrite *write = &writes[i];
        /* spared: SH-2s left native because they were not executing the module.
           dropped: SH-2s that needed its changed code. restored: rebinds after a write. */
        if (write->spared || write->dropped || write->restored || write->live || function_modules[i]->live_count)
            printf("native_module module=%s spared=%" PRIu64 " dropped=%" PRIu64 " restored=%" PRIu64 " live_words=%zu live_stores=%" PRIu64 "\n",
                   function_module_names[i], write->spared, write->dropped, write->restored, function_modules[i]->live_count, write->live);
        if (!write->hits)
            continue;
        char writer_pc[10];
        code_writer_pc(writer_pc, write->pc_state, write->pc);
        printf("native_write module=%s base=%08" PRIx32 " address=%08" PRIx32 " bytes=%" PRIu32
               " writer=%s pc=%s first_field=%" PRIu64 " hits=%" PRIu64 "\n",
               function_module_names[i], function_modules[i]->base, write->address, write->bytes,
               writers[write->writer], writer_pc, write->first_field, write->hits);
    }
    /* Every distinct store to compiled code. Break: it took a module away. Unbound: one was
       already away because its code was written. */
    static const char *const effects[] = {"same", "live", "break", "unbound"};
    size_t store_count;
    uint64_t lost, quiet_lost;
    const SaturnCodeWrite *stores = saturn_machine_code_writes(machine, &store_count, &lost, &quiet_lost);
    for (size_t i = 0; i < store_count; ++i) {
        const SaturnCodeWrite *store = &stores[i];
        char writer_pc[10];
        code_writer_pc(writer_pc, store->pc_state, store->pc);
        printf("code_write address=%08" PRIx32 " before=%04x after=%04x effect=%s writer=%s pc=%s first_field=%" PRIu64
               " last_field=%" PRIu64 " hits=%" PRIu64 "\n", store->address, (unsigned)store->before, (unsigned)store->after,
               effects[store->effect], writers[store->writer], writer_pc, store->first_field, store->last_field, store->hits);
    }
    printf("code_writes rows=%zu lost=%" PRIu64 " same_value_lost=%" PRIu64 "\n", store_count, lost, quiet_lost);
#endif
    if (sound_status == M68K_STEP_MISS) {
        uint16_t word;
        if (saturn_machine_sound_word(machine, sound->regs.PC, &word))
            printf("sound catalog miss word=%04x\n", (unsigned)word);
    } else if (sound_status != M68K_STEP_OK) {
        unsigned dsp_step;
        if (saturn_machine_sound_dsp_miss(machine, &dsp_step))
            printf("native DSP miss step=%u word=%016" PRIx64 "\n", dsp_step,
                   saturn_machine_sound_dsp_word(machine, dsp_step));
        unsigned voice;
        if (saturn_machine_sound_voice_miss(machine, &voice)) {
            printf("sound voice stop slot=%u registers=", voice);
            for (unsigned i = 0; i < 12; ++i) {
                uint16_t value = 0;
                saturn_machine_peek_sound_slot(machine, voice, i, &value);
                printf("%s%04x", i ? " " : "", (unsigned)value);
            }
            putchar('\n');
        }
        printf("sound stop instruction=%08" PRIx32 " word=%04x address=%08" PRIx32 "\n",
               sound->instruction_pc, (unsigned)sound->fault_opcode, sound->fault_address);
    } else if (result == SH2_STEP_NATIVE_MISS || result == SH2_STEP_UNSUPPORTED) {
        uint16_t word;
#ifdef SATURNLLR_FUNCTION_CPU
        const SaturnBusFault *fault = saturn_machine_bus_fault(machine);
        if (result == SH2_STEP_NATIVE_MISS && fault->instruction)
            printf("unbound native function target=%08" PRIx32 "\n", fault->address);
#endif
        if (saturn_machine_fetch_word(machine, last_cpu == SATURN_MASTER ? state->pc : slave->pc, &word))
            printf("%s stop word=%04x\n", last_cpu == SATURN_MASTER ? "master" : "slave", (unsigned)word);
    }
    if (result == SH2_STEP_BUS_FAULT) {
        const SaturnBusFault *fault = saturn_machine_bus_fault(machine);
#ifdef SATURNLLR_FUNCTION_CPU
        if (fault->write && fault->instruction)
            fputs("Write to immutable native code\n", stdout);
#endif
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
    bool dumped = failed_frames == 0 && presentation_ok && miss_log_ok;
    for (unsigned c=0;c<code_image_count;++c) {
        if (!code_images[c].captured) {
            fprintf(stderr,"Declared code entry %08x was not reached\n",code_images[c].entry);
            dumped=false;
        } else {
            dumped=dump_ram(code_images[c].path,code_images[c].bytes,code_images[c].size) && dumped;
        }
        free(code_images[c].bytes);
    }
    if (code_window_count) {
        unsigned found[64] = {0};
        SaturnRecordedCode code;
        for (unsigned c = 0; saturn_machine_recorded_code(machine, c, &code); ++c)
            if (code.executed_words)
                dumped = dump_code(machine, c, &code, code_windows[code.window].prefix, found[code.window]++) && dumped;
        uint64_t stale;
        const bool complete = saturn_machine_code_record_complete(machine, &stale);
        printf("code_record complete=%u stale_fetches=%" PRIu64 "\n", (unsigned)complete, stale);
        dumped = complete && dumped;
    }
#ifdef SATURNLLR_FUNCTION_CPU
    if (native_misses_path)
        dumped = save_native_misses(native_misses_path, machine) && dumped;
    if (diagnostic_path && !diagnostic_playback) {
        char path[4096];
        const int length = snprintf(path, sizeof(path), "%s/native-misses.json", diagnostic_path);
        if (length < 0 || (size_t)length >= sizeof(path) || !save_native_misses(path, machine))
            fputs("Could not save the native misses with the diagnostics\n", stderr);
    }
#endif
    const bool pads_saved = saturn_pad_replay_close(&pad_replay) && pad_ok;
    saturn_replay_session_close(&diagnostic);
    dumped = dumped && pads_saved;
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
    if (misses) {
        if (misses->file) {
            const bool written = !ferror(misses->file);
            dumped = fclose(misses->file) == 0 && written && !misses->truncated && dumped;
        }
        free(misses);
    }
#endif
    if (sound_dump) {
        size_t amount;
        const uint8_t *data = saturn_machine_sound_ram(machine, &amount);
        dumped = dump_ram(sound_dump, data, amount) && dumped;
    }
    if (high_ram_dump) {
        size_t amount;
        const uint8_t *data = saturn_machine_high_ram(machine, &amount);
        dumped = dump_ram(high_ram_dump, data, amount) && dumped;
    }
    if (low_ram_dump) {
        size_t amount;
        const uint8_t *data = saturn_machine_low_ram(machine, &amount);
        dumped = dump_ram(low_ram_dump, data, amount) && dumped;
    }
    if (scu_dsp_dump) {
        uint8_t data[4 * SATURN_SCU_DSP_PROGRAM_STEPS];
        saturn_machine_scu_dsp_program(machine, data);
        dumped = dump_ram(scu_dsp_dump, data, sizeof(data)) && dumped;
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
        dumped = data && dump_ram(frames_dump, data, amount) && dumped;
    }
    if (vdp2_vram_dump) {
        size_t amount;
        const uint8_t *data = saturn_machine_vdp2_vram(machine, &amount);
        dumped = dump_ram(vdp2_vram_dump, data, amount) && dumped;
        data = saturn_machine_vdp2_cram(machine, &amount);
        dumped = dump_ram(vdp2_cram_dump, data, amount) && dumped;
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
        dumped = render_frame(machine, &image) && dump_frame(&image, frame_path) && dumped;
    if (times)
        times_ok = fclose(times) == 0 && times_ok;
    if (hashes.file)
        times_ok = fclose(hashes.file) == 0 && times_ok;
    if (wave.file)
        dumped = finish_wave(&wave) && dumped;
    if (perf_path) {
        FILE *perf = recomp_file_open_exclusive(perf_path,0);
        if (!perf) {
            perror(perf_path);
            dumped = false;
        } else {
            const bool written = saturn_perf_report(perf, machine, sampler, perf_window);
            dumped = fclose(perf) == 0 && written && dumped;
        }
    }
    if (execution_path) {
        FILE *map = recomp_file_open_exclusive(execution_path,0);
        if (!map) {
            perror(execution_path);
            dumped = false;
        } else {
            const bool written = saturn_machine_write_execution_map(machine, map);
            dumped = fclose(map) == 0 && written && dumped;
        }
    }
    if (battery_path) {
        const bool stopped = result != SH2_STEP_OK || !presentation_ok || !times_ok || !miss_log_ok || !pads_saved;
        dumped = saturn_battery_finish(&battery_saver, battery_path, machine, stopped) && dumped;
    }
#ifdef SATURNLLR_DESKTOP
    saturn_perf_query_close(query);
    if (desktop)
        saturn_desktop_close(desktop);
#endif
#ifdef SATURNLLR_GPU_VIDEO
    saturn_gpu_video_close(gpu);
#endif
    saturn_machine_destroy(machine);
    saturn_host_sampler_destroy(sampler);
    saturn_cue_close(disc);
    free(image.rgb);
#if defined(SATURNLLR_DESKTOP) && !defined(SATURNLLR_GPU_VIDEO)
    free(image.picture);
    saturn_present_scale_free(&image.scale);
#endif
    free(bytes);
    return !dumped || !times_ok ? 2 : result == SH2_STEP_OK ? 0 : 1;
}

#ifdef SATURNLLR_DESKTOP
int SATURNLLR_RUNNER_ENTRY(int argc, char **argv)
{
    return saturn_runner_with_input(argc, argv, NULL);
}
#endif
