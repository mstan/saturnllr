#ifndef SATURNLLR_MACHINE_H
#define SATURNLLR_MACHINE_H

#include "saturnllr/disc_layout.h"
#include "sh2_recomp/step.h"
#include <stdio.h>
#ifdef SATURNLLR_FUNCTION_CPU
#include "sh2_recomp/function.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif
#include "m68k_step.h"
#ifdef __cplusplus
}
#endif

enum { SATURN_BIOS_SIZE = 512 * 1024, SATURN_MASTER = 0, SATURN_SLAVE = 1 };
enum { SATURN_BACKUP_RAM_SIZE = 32 * 1024 };
enum { SATURN_SCSP_DSP_PROGRAM_STEPS = 128 };
enum { SATURN_SCU_DSP_PROGRAM_STEPS = 256 };
enum {
    SATURN_PAD_RIGHT = 1 << 15, SATURN_PAD_LEFT = 1 << 14, SATURN_PAD_DOWN = 1 << 13,
    SATURN_PAD_UP = 1 << 12, SATURN_PAD_START = 1 << 11, SATURN_PAD_A = 1 << 10,
    SATURN_PAD_C = 1 << 9, SATURN_PAD_B = 1 << 8, SATURN_PAD_R = 1 << 7, SATURN_PAD_X = 1 << 6,
    SATURN_PAD_Y = 1 << 5, SATURN_PAD_Z = 1 << 4, SATURN_PAD_L = 1 << 3
};

typedef struct SaturnMachine SaturnMachine;
struct SaturnScspDspCatalog;
struct SaturnScuDspCatalog;
typedef void (*SaturnAudioSink)(void *user, int16_t left, int16_t right);

typedef struct {
    uint16_t pressed;
    bool connected;
} SaturnDigitalPad;

/* One index per delivered SMPC peripheral packet, starting at zero after
   power-on. A poll can replace the live pad state for this packet only. */
typedef void (*SaturnPadPoll)(void *user, uint64_t index, unsigned ports, SaturnDigitalPad pads[2]);

typedef struct {
    uint32_t address, value;
    unsigned size;
    bool write, instruction;
} SaturnBusFault;

typedef enum {
    SATURN_MISS_NO_ENTRY, SATURN_MISS_UNBOUND_BRANCH, SATURN_MISS_UNBOUND_INDIRECT,
    SATURN_MISS_MODULE_MISMATCH, SATURN_MISS_UNIMPLEMENTED, SATURN_MISS_CODE_WRITE,
    SATURN_MISS_SOUND_CPU
} SaturnNativeMissReason;
enum { SATURN_NATIVE_MISS_REASONS = SATURN_MISS_SOUND_CPU + 1 };
/* How an SH-2 arrived at code without native code. Loop: a branch back, taken by the interpreter.
   Resume: anywhere else, such as after an interrupt, a thread switch or a store to the code. */
typedef enum {
    SATURN_ENTRY_RESUME, SATURN_ENTRY_START, SATURN_ENTRY_CALL, SATURN_ENTRY_JUMP, SATURN_ENTRY_RETURN,
    SATURN_ENTRY_INTERRUPT, SATURN_ENTRY_LOOP
} SaturnMissedEntry;
enum { SATURN_MISSED_ENTRIES = SATURN_ENTRY_LOOP + 1 };
/* One distinct arrival. Those with interpreted set happened inside an episode: the interpreter
   called, returned or looped there itself. The source is the transfer's own address where one is
   known, or else the target. The target lies in the native code of a module (compiled) when that
   module was compiled without an entry there: the native frame that should have taken control was
   gone. Instructions counts what was interpreted from here to the next arrival or native code. */
typedef struct {
    uint32_t target_pc, source_pc;
    SaturnNativeMissReason reason;
    SaturnMissedEntry entry;
    unsigned cpu;
    bool interpreted, compiled, has_code;
    uint8_t code[16]; /* The first words there, when first seen. */
    uint64_t first_field, last_field, hits, instructions;
} SaturnNativeMiss;

typedef enum {
    SATURN_WRITER_MASTER, SATURN_WRITER_SLAVE, SATURN_WRITER_MASTER_DMAC, SATURN_WRITER_SLAVE_DMAC,
    SATURN_WRITER_SCU_DMA, SATURN_WRITER_MOD
} SaturnCodeWriter;
/* The first guarded write that invalidated a module, and how many have. A known PC is the
   store instruction's own address, also in a delay slot. A published one is the last address
   a native function made known, at or before the store. DMA, mods and an interrupt's register
   push have none.

   A write leaves alone every SH-2 that is not executing the module (spared), until control
   would return to one of its frames. An SH-2 that needs changed code is dropped to the
   interpreter. A module whose original bytes come back binds again (restored). Stores of a
   declared value to a live code word are ordinary data and only counted (live). */
typedef enum { SATURN_WRITER_PC_NONE, SATURN_WRITER_PC_PUBLISHED, SATURN_WRITER_PC_KNOWN } SaturnWriterPc;
typedef struct {
    uint32_t address, bytes, pc;
    SaturnCodeWriter writer;
    SaturnWriterPc pc_state;
    uint64_t first_field, hits, spared, dropped, restored, live;
} SaturnNativeWrite;

/* What a store to a code word did: nothing new, a declared value of a live word, or a change
   that took the module away. Unbound: no module relied on the word, but one had until its
   code was written. */
typedef enum { SATURN_CODE_STORE_SAME, SATURN_CODE_STORE_LIVE, SATURN_CODE_STORE_BREAK, SATURN_CODE_STORE_UNBOUND } SaturnCodeStore;
typedef struct {
    uint32_t address, pc; /* The word's own address, without mirrors. */
    uint16_t before, after;
    SaturnCodeWriter writer;
    SaturnWriterPc pc_state;
    SaturnCodeStore effect;
    uint64_t first_field, last_field, hits;
} SaturnCodeWrite;

typedef struct {
    uint64_t fallback_episodes, native_rebounds;
    bool in_fallback;
    /* Interpreted instructions by the reason of their own episode, and by its origin. When
       a native function returns to an interpreted caller the return misses with no-entry,
       although an earlier fallback is why the caller was interpreted; that episode takes
       the origin of the code that last entered native execution. Origin follows control,
       not data: a computed jump made with RTS counts as a return, and a guest thread
       switch resumes under the last entry's origin. Every other miss is its own origin. */
    uint64_t interpreted_by_reason[SATURN_NATIVE_MISS_REASONS];
    uint64_t interpreted_by_origin[SATURN_NATIVE_MISS_REASONS];
    uint64_t native_steps, native_work_ram_steps, interpreted_steps, elapsed_clocks, interrupts;
    uint64_t hle_wait_steps;
} SaturnCpuStats;

typedef struct {
    uint64_t native_steps, interpreted_steps;
    uint32_t word;
    unsigned pc, status;
} SaturnScuDspStats;

typedef struct {
    uint32_t ram_base, rom_offset, size;
} SaturnFirmwareCopy;

typedef struct {
    uint8_t backup_ram[SATURN_BACKUP_RAM_SIZE], rtc[7], settings[4];
    bool rtc_set;
} SaturnBattery;

#ifdef __cplusplus
extern "C" {
#endif

/* Firmware, catalog and copy descriptions are borrowed and must outlive the machine. */
SaturnMachine *saturn_machine_create(const uint8_t *bios, size_t size,
                                     const Sh2Catalog *firmware,
                                     const SaturnFirmwareCopy *copies, size_t copy_count);
void saturn_machine_destroy(SaturnMachine *machine);
#ifdef SATURNLLR_FUNCTION_CPU
typedef struct {
    const Sh2FunctionCode *from;
    uint32_t source, destination;
    bool restart;
    uint32_t reload_base, reload_size;
} SaturnFunctionHandoff;

bool saturn_machine_set_function_code(SaturnMachine *machine, const Sh2FunctionCode *const *code, size_t count);
bool saturn_machine_set_function_handoffs(SaturnMachine *machine, const SaturnFunctionHandoff *handoffs, size_t count);
/* One row per module, in the order given to set_function_code. */
const SaturnNativeWrite *saturn_machine_native_writes(const SaturnMachine *machine, size_t *count);
/* Every distinct store to compiled code since power-on, in order of its first occurrence.
   lost counts changes, and quiet_lost stores of the same value, that found no room. */
const SaturnCodeWrite *saturn_machine_code_writes(const SaturnMachine *machine, size_t *count, uint64_t *lost, uint64_t *quiet_lost);
#endif
/* Provision an optional immutable disc table before power-on. */
bool saturn_machine_set_disc_layout(SaturnMachine *machine, const SaturnDiscLayout *layout);
/* Mount a disc before power-on. The sector reader's user must outlive the machine. */
bool saturn_machine_set_disc(SaturnMachine *machine, const SaturnDiscSource *source);
void saturn_machine_set_cd_command_sink(SaturnMachine *machine, SaturnCdCommandSink sink, void *user);
/* Controller ports are numbered 1 and 2. Pressed buttons are active high here. */
bool saturn_machine_set_digital_pad(SaturnMachine *machine, unsigned port, bool connected,
                                    uint16_t pressed);
void saturn_machine_set_pad_poll(SaturnMachine *machine, SaturnPadPoll poll, void *user);
uint64_t saturn_machine_pad_polls(const SaturnMachine *machine);
/* Supply an optional 44.1 kHz signed stereo output sink. The caller owns user. */
void saturn_machine_set_audio_sink(SaturnMachine *machine, SaturnAudioSink sink, void *user);
#ifdef SATURNLLR_SH2_DIAGNOSTIC_FALLBACK
typedef void (*SaturnSh2MissSink)(void *user, unsigned cpu, uint64_t frame, uint32_t pc, uint16_t word);
void saturn_machine_set_sh2_miss_sink(SaturnMachine *machine, SaturnSh2MissSink sink, void *user);
#endif
/* Borrow catalogs for code the guest installs into work RAM. Their addresses are physical. */
bool saturn_machine_set_ram_catalogs(SaturnMachine *machine, const Sh2Catalog *const *catalogs,
                                     size_t count);
/* Set the borrowed native sound program before power-on. */
bool saturn_machine_set_sound_program(SaturnMachine *machine, const M68kStepModule *program);
bool saturn_machine_set_additional_sound_programs(SaturnMachine *machine, const M68kStepModule *const *programs,
                                                 size_t count);
/* Borrow a catalog of compiled DSP words until the machine is destroyed. */
bool saturn_machine_set_dsp_catalog(SaturnMachine *machine, const struct SaturnScspDspCatalog *catalog);
bool saturn_machine_set_scu_dsp_catalog(SaturnMachine *machine, const struct SaturnScuDspCatalog *catalog);
Sh2StepResult saturn_machine_power_on(SaturnMachine *machine);
/* Explanation of an invalid or unsupported direct boot input, if any. */
const char *saturn_machine_boot_error(const SaturnMachine *machine);
/* Apply persistent data immediately after power-on, before executing guest code. */
bool saturn_machine_load_battery(SaturnMachine *machine, const SaturnBattery *battery);
void saturn_machine_get_battery(SaturnMachine *machine, SaturnBattery *battery);
/* Advance the next eligible SH-2 and any due machine events. */
Sh2StepResult saturn_machine_step(SaturnMachine *machine);
Sh2StepResult saturn_machine_run_frame(SaturnMachine *machine);
uint64_t saturn_machine_frame_count(const SaturnMachine *machine);
unsigned saturn_machine_last_cpu(const SaturnMachine *machine);
/* Function builds: every distinct arrival at code without native code since power-on, on both
   SH-2s. Lost counts those the table had no room for. */
const SaturnNativeMiss *saturn_machine_native_misses(SaturnMachine *machine, size_t *count, uint64_t *lost);
/* The application ended itself: it started the console's CD player, a service of the boot ROM
   that does not return (System Library User's Guide, SYS_EXECDMP). Direct boot only. */
bool saturn_machine_application_ended(const SaturnMachine *machine);
/* Bytes stored to the internal backup RAM since power-on. */
uint64_t saturn_machine_backup_writes(const SaturnMachine *machine);
const Sh2State *saturn_machine_cpu_state(const SaturnMachine *machine, unsigned cpu);
SaturnCpuStats saturn_machine_cpu_stats(const SaturnMachine *machine, unsigned cpu);
SaturnScuDspStats saturn_machine_scu_dsp_stats(const SaturnMachine *machine);
void saturn_machine_scu_dsp_program(const SaturnMachine *machine, uint8_t program[4 * SATURN_SCU_DSP_PROGRAM_STEPS]);
const SaturnBusFault *saturn_machine_bus_fault(const SaturnMachine *machine);
void saturn_machine_cd_registers(const SaturnMachine *machine, uint16_t command[4], uint16_t response[4],
                                 uint16_t *irq, uint16_t *mask);
bool saturn_machine_fetch_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word);
const M68kStepState *saturn_machine_sound_state(const SaturnMachine *machine);
M68kStepResult saturn_machine_sound_status(const SaturnMachine *machine);
void saturn_machine_sound_cpu_coverage(const SaturnMachine *machine, uint64_t *native, uint64_t *interpreted);
void saturn_machine_sound_dsp_coverage(const SaturnMachine *machine, uint64_t *native, uint64_t *interpreted);
uint64_t saturn_machine_audio_samples(const SaturnMachine *machine, uint64_t *audible);
bool saturn_machine_sound_word(const SaturnMachine *machine, uint32_t pc, uint16_t *word);
const uint8_t *saturn_machine_sound_ram(const SaturnMachine *machine, size_t *bytes);
bool saturn_machine_peek_sound_slot(const SaturnMachine *machine, unsigned slot, unsigned word,
                                    uint16_t *value);
uint64_t saturn_machine_sound_dsp_word(const SaturnMachine *machine, unsigned step);
bool saturn_machine_sound_dsp_miss(const SaturnMachine *machine, unsigned *step);
/* The first voice with settings the sound chip prohibits or this one lacks, which stops the sound. */
bool saturn_machine_sound_voice_miss(const SaturnMachine *machine, unsigned *slot);
const uint8_t *saturn_machine_high_ram(const SaturnMachine *machine, size_t *bytes);
const uint8_t *saturn_machine_low_ram(const SaturnMachine *machine, size_t *bytes);
/* Development preparation: snapshot a RAM program before its first instruction.
   Caller owns the output buffer and captured flag until the machine stops. */
bool saturn_machine_capture_code_image(SaturnMachine *, uint32_t entry, uint32_t base,
                                      size_t size, uint8_t *bytes, bool *captured);
/* Development preparation, after power-on: record every program that runs in this span of
   work RAM, told apart by the code it executed, each with its own bytes and execution map.
   Needs a debug-ring build of the catalog or interpreter provider. */
bool saturn_machine_record_code_window(SaturnMachine *, uint32_t base, size_t size);
typedef struct {
    unsigned window, samples; /* Windows count from zero in the order recorded. */
    uint64_t first_field, last_field;
    size_t executed_words, patched_words;
} SaturnRecordedCode;
/* Images are numbered by first execution. False past the last one. */
bool saturn_machine_recorded_code(const SaturnMachine *, unsigned image, SaturnRecordedCode *out);
/* False when a program could not be recorded for want of space. */
bool saturn_machine_code_record_complete(const SaturnMachine *, uint64_t *stale_fetches);
bool saturn_machine_write_recorded_code(const SaturnMachine *, unsigned image, FILE *bytes, FILE *map);
const uint8_t *saturn_machine_vdp1_ram(const SaturnMachine *machine, size_t *bytes,
                                      uint32_t *command_offset);
const uint8_t *saturn_machine_vdp1_framebuffers(const SaturnMachine *machine, size_t *bytes,
                                                unsigned *draw_buffer);
const uint8_t *saturn_machine_vdp2_vram(const SaturnMachine *machine, size_t *bytes);
const uint8_t *saturn_machine_vdp2_cram(const SaturnMachine *machine, size_t *bytes);
bool saturn_machine_peek_vdp2_register(const SaturnMachine *machine, unsigned offset, uint16_t *value);
bool saturn_machine_render_frame(const SaturnMachine *machine, uint8_t *rgb, size_t capacity,
                                  unsigned *width, unsigned *height);
enum { SATURN_WIDE_MAX_MARGIN = 296 }; /* 32:9 needs 293 dots beside a 352-dot picture. */
/* Allocate presentation pixels outside the VDP1 hardware clipping rectangle. Guest reads and
 * timings keep using the hardware framebuffer. Call once for a widescreen session. */
bool saturn_machine_enable_wide_video(SaturnMachine *machine);
/* The title submits signed word X positions for projected quads in the widened margins. */
void saturn_machine_enable_wide_quad_x(SaturnMachine *machine);
void saturn_machine_set_video_target(SaturnMachine *machine, unsigned width, unsigned height);
/* The native width and margins count normal-resolution dots, as VDP1 coordinates do in this engine.
 * High resolution shows two VDP2 dots in each. */
unsigned saturn_machine_wide_margin(const SaturnMachine *machine, unsigned *native_width);
/* What a title knows about its own wide picture, generated from title.json by tools/title_widescreen.py.
 * The first scene whose conditions all hold at the start of a vertical blank is in force until the next one;
 * without one the picture keeps its original width. */
enum { SATURN_WIDE_CONDITIONS = 4, SATURN_WIDE_VALUES = 32 };
typedef struct {
    uint32_t address; /* Work RAM, or a VDP2 register at 25F80000 and up. */
    uint32_t mask, values[SATURN_WIDE_VALUES];
    unsigned bytes, count;
} SaturnWideCondition;
enum { SATURN_WIDE_HUD_REGIONS = 8 };
/* Native screen coordinates, with exclusive right and bottom edges. */
typedef struct {
    unsigned left, top, right, bottom;
    int anchor; /* -1: left edge, +1: right edge */
} SaturnWideHudRegion;
/* Parts of one background layer that move out with a side of the picture. Where the layer's map repeats beside the picture, they do not. */
typedef struct {
    unsigned layer, count;
    SaturnWideHudRegion regions[SATURN_WIDE_HUD_REGIONS];
} SaturnWideHudLayout;
typedef struct {
    const char *name;
    bool wide, sprite_edges; /* sprite_edges: of the sprites, only those that span the picture go on beside it. */
    unsigned side_layers, condition_count;
    SaturnWideCondition conditions[SATURN_WIDE_CONDITIONS];
    SaturnWideHudLayout hud;
} SaturnWideScene;
typedef struct {
    uint32_t key; /* The value that names a kind of 2D object in the game. */
    int side;     /* -1 moves out with the left side, +1 with the right, 0 stays in the middle. */
} SaturnWideAnchor;
struct SaturnWideSite; /* saturnllr/wide_sites.h */
/* Gets an instruction's result and gives the one to go on with: saturnllr/added_drawing.h. held is the value of the
 * register that the site names, or of R0. */
typedef uint32_t SaturnTitleCall(SaturnMachine *machine, unsigned margin, uint32_t held, uint32_t value);
typedef struct {
    const SaturnWideScene *scenes;
    unsigned scene_count;
    const SaturnWideAnchor *anchors;
    unsigned anchor_count;
    const struct SaturnWideSite *sites; /* Every program's, by address, for code that is not compiled. At most 255. */
    unsigned site_count;
    SaturnTitleCall *const *calls; /* The title's functions that call sites name. */
    unsigned call_count;
} SaturnWideTitle;
/* The data must remain available. A title without it is wide whenever RBG0 is on. */
void saturn_machine_set_wide_title(SaturnMachine *machine, const SaturnWideTitle *title);
/* The name of the scene in force, or NULL. */
const char *saturn_machine_wide_scene(const SaturnMachine *machine);
/* The background layers to extend: the scene's, or those given for a title without scenes. */
unsigned saturn_machine_wide_side_layers(const SaturnMachine *machine, unsigned original);
enum { SATURN_WIDE_UNKNOWN_KEYS = 32, SATURN_WIDE_ROOMS = 8 };
typedef struct {
    unsigned sites_reached; /* Compiled instructions that held the expected word when first run, */
    unsigned sites_interpreted; /* and those that the interpreter ran. */
    unsigned sites_refused; /* Instructions that did not, and so keep the original width. */
    unsigned unknown_keys;  /* Kinds of 2D object the title names no side for. They stay in the middle. */
    uint32_t keys[SATURN_WIDE_UNKNOWN_KEYS];
    unsigned rooms;         /* Lists of the game's that were watched, */
    struct {
        uint32_t pc;        /* the instruction that counts each, */
        int32_t lowest;     /* the fewest free entries */
        uint64_t field;     /* and when, */
        uint64_t dropped;   /* and how often there was none, so the game left something out. */
    } room[SATURN_WIDE_ROOMS];
} SaturnWideReport;
void saturn_machine_wide_report(const SaturnMachine *machine, SaturnWideReport *report);
/* Guest field length as master clocks at clock_hz; a host paces fields by it. */
void saturn_machine_field_period(const SaturnMachine *machine, uint32_t *clocks, uint32_t *clock_hz);
/* For a title without scenes. The layout must remain available until replaced or cleared. */
void saturn_machine_set_wide_hud(SaturnMachine *machine, const SaturnWideHudLayout *layout);
unsigned saturn_sh2_wide_margin(const Sh2Context *context);
#ifdef SATURNLLR_FUNCTION_CPU
unsigned saturn_function_wide_margin(const Sh2FunctionContext *context);
bool saturn_function_wide_frustum(const Sh2FunctionContext *context, int32_t depth, int32_t lateral);
bool saturn_function_linear_copy(Sh2FunctionContext *context, Sh2FunctionResult *result);
#endif
/* Match a title's positive-depth horizontal frustum test to the current viewport. */
bool saturn_sh2_wide_frustum(const Sh2Context *context, int32_t depth, int32_t lateral);
/* How a background layer goes on beside the picture, in side_layers: bit n shows layer n there (NBG0..3, RBG0) and its
 * map goes on. For art that ends with the picture, bit n + 8 reflects it at the side and bit n + 16 repeats its last column.
 * LINE_WINDOWS: the title fills its line windows out to the margins, as signed words, so none of them is stretched. */
enum { SATURN_WIDE_MIRROR = 8, SATURN_WIDE_EDGE = 16, SATURN_WIDE_LINE_WINDOWS = 1 << 24 };
/* Compose up to SATURN_WIDE_MAX_MARGIN extra normal-resolution dots at either side. */
bool saturn_machine_render_wide_frame(const SaturnMachine *machine, unsigned margin, unsigned side_layers,
                                       uint8_t *rgb, size_t capacity, unsigned *width, unsigned *height);

#ifdef __cplusplus
}
#endif
#endif
