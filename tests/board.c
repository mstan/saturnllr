#include "memory.h"
#include "sh2_recomp/operations.h"
#include "cd_block.h"
#include "execution_map.h"
#include "scsp.h"
#include "scsp_dsp_ops.h"
#include "scu.h"
#include "smpc.h"
#include "vdp1.h"
#include "vdp2.h"
#include "saturnllr/added_drawing.h"
#include "saturnllr/machine.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

static int test_wide_projected_quad(void)
{
    static SaturnVdp1 video;
    static uint8_t wide_frame[2 * SATURN_VDP1_WIDE_FRAME_SIZE];
    static const uint32_t commands[][8] = {
        {[0] = 0x00090000, [5] = 0x015f00df}, /* System clip, 352 by 224. */
        {0x00020000, 0x00e80000, 0x00200101,
         0x01600004, 0x11600004, 0x11600006, 0x01600006}, /* X = 352 to 4448, past 13 bits. */
        {[0] = 0x80000000}
    };
    for (unsigned extended = 0; extended < 2; ++extended) {
        saturn_vdp1_power_on(&video);
        memset(wide_frame, 0, sizeof(wide_frame));
        video.wide_frames = wide_frame;
        video.wide_native_width = 352;
        video.wide_timing = true;
        video.wide_projected_x = extended != 0;
        for (unsigned command = 0; command < sizeof(commands) / sizeof(*commands); ++command)
            for (unsigned word = 0; word < 8; ++word)
                CHECK(saturn_vdp1_write(&video, 0x05c00000 + command * 32 + word * 4, 4,
                                       commands[command][word], 0));
        for (unsigned word = 0; word < 4; ++word)
            CHECK(saturn_vdp1_write(&video, 0x05c00100 + word * 4, 4, 0x83e083e0, 0));
        CHECK(saturn_vdp1_write(&video, 0x05d00004, 2, 1, 0));
        CHECK(saturn_vdp1_advance(&video, 16384, false) == SATURN_VDP1_DRAW_END);
        uint32_t center;
        CHECK(saturn_vdp1_read(&video, 0x05c80000 + (5 * 512 + 176) * 2, 2, &center));
        CHECK(center == (extended ? 0 : 0x83e0));
        if (extended) {
            const unsigned edge = (5 * SATURN_VDP1_WIDE_WIDTH + SATURN_WIDE_MAX_MARGIN + 368) * 2;
            CHECK(wide_frame[edge] == 0x83 && wide_frame[edge + 1] == 0xe0);
        }
    }
    return 0;
}

#if SATURNLLR_DEBUG_RINGS
static uint8_t code_ram[2][SATURN_EXEC_RAM_BYTES];

static void code_store_by(SaturnExecutionMap *map, uint32_t address, unsigned size, uint32_t value, SaturnCodeWriter writer, uint32_t pc)
{
    const unsigned bank = address >= 0x06000000;
    const uint32_t offset = address & (SATURN_EXEC_RAM_BYTES - 1);
    const SaturnCodeWrite by = {.writer = writer, .pc = pc, .pc_state = pc ? SATURN_WRITER_PC_KNOWN : SATURN_WRITER_PC_NONE};
    saturn_code_images_store(&map->code, bank, offset, size, value, &by);
    for (unsigned i = 0; i < size; ++i)
        code_ram[bank][offset + i] = (uint8_t)(value >> 8 * (size - i - 1));
}

static void code_store(SaturnExecutionMap *map, uint32_t address, uint16_t value)
{
    code_store_by(map, address, 2, value, SATURN_WRITER_SCU_DMA, 0);
}

/* A program of count words, all alike apart from their address, and its execution. */
static void code_load(SaturnExecutionMap *map, uint32_t base, unsigned count, uint16_t program)
{
    for (unsigned i = 0; i < count; ++i)
        code_store(map, base + 2 * i, (uint16_t)(program + i));
}

static void code_run(SaturnExecutionMap *map, uint32_t base, unsigned first, unsigned count)
{
    const uint8_t *ram = code_ram[base >= 0x06000000] + (base & (SATURN_EXEC_RAM_BYTES - 1));
    for (unsigned i = first; i < first + count; ++i)
        saturn_execution_mark(map, base + 2 * i, (uint16_t)(ram[2 * i] << 8 | ram[2 * i + 1]), code_ram[0], code_ram[1]);
}

/* Every program a window runs becomes one image with its own evidence, without a schedule. */
static int test_code_images(void)
{
    enum { WINDOW = 0x060b0000, SIZE = 0x1000, LOW = 0x00200000, MAIN = 0x06004000 };
    static SaturnExecutionMap map;
    SaturnCodeImages *code = &map.code;
    CHECK(!saturn_code_images_window(code, WINDOW, 0, code_ram[0], code_ram[1]));
    CHECK(!saturn_code_images_window(code, 0x060ff000, 0x1002, code_ram[0], code_ram[1]));
    CHECK(!saturn_code_images_window(code, 0x00100000, SIZE, code_ram[0], code_ram[1]));
    CHECK(saturn_code_images_window(code, WINDOW, SIZE, code_ram[0], code_ram[1]));
    CHECK(saturn_code_images_window(code, LOW, SIZE, code_ram[0], code_ram[1]));

    // The first program enters from resident code, runs for three fields and changes its data.
    code_load(&map, WINDOW, 400, 0x1000);
    code_run(&map, MAIN, 0, 4);
    CHECK(code->image_count == 0);
    saturn_execution_target(&map, MAIN + 2, WINDOW, SATURN_EXEC_INDIRECT_CALL, 0x400b);
    code_run(&map, WINDOW, 0, 300);
    saturn_execution_target(&map, WINDOW + 20, WINDOW + 40, SATURN_EXEC_CALL, 0xb006);
    for (unsigned field = 1; field <= 5; ++field) {
        saturn_code_images_field(code, field);
        code_store(&map, WINDOW + 0x800, (uint16_t)field);
        code_run(&map, WINDOW, 0, 1);
    }
    CHECK(code->image_count == 1 && code->images[0]->executed_words == 300 && code->images[0]->samples == 6);

    // Self-modification keeps the program. The word it had longest stays in the image.
    code_store(&map, WINDOW + 60, 0x000b);
    code_run(&map, WINDOW, 0, 31);
    CHECK(code->image_count == 1 && code->images[0]->patched_words == 1);
    code_store(&map, WINDOW + 60, 0x1000 + 30);
    code_run(&map, WINDOW, 0, 31);
    CHECK(code->image_count == 1 && code->images[0]->words[30].value == 0x1000 + 30);

    // Writing the same bytes, or half of a program nobody runs, says nothing yet.
    code_load(&map, WINDOW, 30, 0x1000);
    CHECK(!code->windows[0].changed);
    code_load(&map, WINDOW, 200, 0x2000);
    saturn_code_images_field(code, 6);
    CHECK(code->image_count == 1 && code->windows[0].changed && code->images[0]->last_field == 5);

    // The second program begins with a transfer, which belongs to it and not to the first.
    code_load(&map, WINDOW, 350, 0x2000);
    saturn_execution_target(&map, MAIN + 2, WINDOW + 10, SATURN_EXEC_INDIRECT_CALL, 0x400b);
    code_run(&map, WINDOW, 5, 100);
    CHECK(code->image_count == 2 && code->images[1]->executed_words == 100 && code->images[1]->first_field == 6);
    CHECK(code->images[0]->target_count == 2 && code->images[1]->target_count == 1);
    CHECK(code->images[0]->executed_words == 300 && code->images[0]->words[5].value == 0x1005);

    // A cached instruction of the first program is no evidence for the second.
    saturn_execution_mark(&map, WINDOW + 2 * 200, 0x1000 + 200, code_ram[0], code_ram[1]);
    CHECK(code->stale_fetches == 1 && code->images[1]->executed_words == 100);

    // The other bank is a window of its own, also through its mirror.
    code_load(&map, LOW, 40, 0x3000);
    saturn_execution_mark(&map, LOW + 0x100000 + 4, 0x3002, code_ram[0], code_ram[1]);
    CHECK(code->image_count == 3 && code->images[2]->window == 1 && code->images[2]->words[2].value == 0x3002);

    // The first program again: its image goes on, whatever its data was left at.
    code_load(&map, WINDOW, 400, 0x1000);
    code_store(&map, WINDOW + 0x800, 0x7777);
    code_run(&map, WINDOW, 299, 2);
    CHECK(code->image_count == 3 && code->windows[0].current == code->images[0] && code->images[0]->executed_words == 301);

    // Written out, an image is its own bytes, addresses and transfers.
    FILE *bytes = tmpfile(), *text = tmpfile();
    CHECK(bytes && text && saturn_code_image_write(code, 0, bytes, text));
    static uint8_t image[SIZE + 1];
    rewind(bytes);
    CHECK(fread(image, 1, sizeof(image), bytes) == SIZE);
    CHECK(image[0] == 0x10 && image[1] == 0 && image[60] == 0x10 && image[61] == 30 && image[2 * 399] == 0x11);
    static char json[1 << 16];
    rewind(text);
    json[fread(json, 1, sizeof(json) - 1, text)] = 0;
    CHECK(strstr(json, "\"base\":\"060b0000\",\"size\":4096") && strstr(json, "\"patched\":[\"060b003c\"]"));
    CHECK(strstr(json, "\"unsettled_ranges_end_exclusive\":[[\"060b0800\",\"060b0802\"]]"));
    CHECK(strstr(json, "\"high_wram\":[[\"060b0000\",\"060b025a\"]]") && strstr(json, "[\"060b0258\",\"112c\"]"));
    CHECK(strstr(json, "{\"pc\":\"06004002\",\"target\":\"060b0000\",\"kind\":\"indirect_call\",\"word\":\"400b\"}"));
    CHECK(!strstr(json, "060b000a\",\"kind"));
    fclose(bytes);
    fclose(text);

    // More programs than there is room for are an incomplete record, never a silent one.
    for (unsigned i = 0; i <= SATURN_CODE_IMAGES && !code->failed; ++i) {
        code_load(&map, WINDOW, 64, (uint16_t)(0x4000 + 0x40 * i));
        code_run(&map, WINDOW, 0, 64);
    }
    CHECK(code->failed && code->image_count == SATURN_CODE_IMAGES);
    saturn_execution_reset(&map);
    CHECK(!code->failed && !code->window_count && !code->image_count);
    return 0;
}

/* The evidence of one image, as text. */
static const char *code_json(const SaturnCodeImages *code, unsigned index)
{
    static char json[1 << 16];
    FILE *bytes = tmpfile(), *text = tmpfile();
    json[0] = 0;
    if (bytes && text && saturn_code_image_write(code, index, bytes, text)) {
        rewind(text);
        json[fread(json, 1, sizeof(json) - 1, text)] = 0;
    }
    if (bytes)
        fclose(bytes);
    if (text)
        fclose(text);
    return json;
}

/* A program that is written while it runs keeps every value and every writer. */
static int test_code_stores(void)
{
    enum { WINDOW = 0x060b0000, SIZE = 0x1000, RTS = 0x000b, NOP = 0x0009, MASTER = 0x06004010, SLAVE = 0x06004020 };
    static SaturnExecutionMap map;
    SaturnCodeImages *code = &map.code;
    CHECK(saturn_code_images_window(code, WINDOW, SIZE, code_ram[0], code_ram[1]));
    code_load(&map, WINDOW, 400, 0x1000);
    code_run(&map, WINDOW, 0, 300);
    const SaturnCodeImage *image = code->images[0];
    CHECK(code->image_count == 1 && !image->writes);

    // Patched and undone twice in one field, with the program running in between.
    for (unsigned i = 0; i < 2; ++i) {
        code_store_by(&map, WINDOW + 60, 2, RTS, SATURN_WRITER_MASTER, MASTER);
        code_run(&map, WINDOW, 30, 1);
        code_store_by(&map, WINDOW + 60, 2, 0x1000 + 30, SATURN_WRITER_MASTER, MASTER + 2);
        code_run(&map, WINDOW, 30, 1);
    }
    // One byte, by the other CPU. Two words at once, by a transfer, where only one changes.
    code_store_by(&map, WINDOW + 80, 1, 0x89, SATURN_WRITER_SLAVE, SLAVE);
    code_store_by(&map, WINDOW + 90, 4, 0x102d7777, SATURN_WRITER_SCU_DMA, 0);
    code_run(&map, WINDOW, 0, 1);
    // What is there already, three times. A word that is back before anyone runs it. Neither is a held value.
    for (unsigned i = 0; i < 3; ++i)
        code_store_by(&map, WINDOW + 100, 2, 0x1000 + 50, SATURN_WRITER_SLAVE, SLAVE + 2);
    code_store_by(&map, WINDOW + 110, 2, NOP, SATURN_WRITER_MASTER, MASTER + 4);
    code_store_by(&map, WINDOW + 110, 2, 0x1000 + 55, SATURN_WRITER_MASTER, MASTER + 6);
    // Two that nobody executed yet. Only the first changes.
    code_store_by(&map, WINDOW + 700, 2, NOP, SATURN_WRITER_MASTER, MASTER);
    code_store_by(&map, WINDOW + 702, 2, 0x1000 + 351, SATURN_WRITER_MASTER, MASTER);
    code_run(&map, WINDOW, 0, 1);
    CHECK(code->image_count == 1 && image->patched_words == 3);
    const char *json = code_json(code, 0);
    CHECK(strstr(json, "\"written\":[\n    {\"address\":\"060b003c\",\"values\":[\"101e\",\"000b\"]},\n"
                       "    {\"address\":\"060b0050\",\"values\":[\"1028\",\"8928\"]},\n"
                       "    {\"address\":\"060b005c\",\"values\":[\"102e\",\"7777\"]}],"));
    CHECK(strstr(json, "\"written_truncated\":false") && strstr(json, "\"writes_lost\":0") && strstr(json, "\"same_value_writes_lost\":0"));
    CHECK(strstr(json, "{\"address\":\"060b003c\",\"before\":\"101e\",\"after\":\"000b\",\"writer\":\"master-sh2\",\"pc\":\"06004010\","
                       "\"first_field\":0,\"last_field\":0,\"hits\":2}"));
    CHECK(strstr(json, "\"after\":\"101e\",\"writer\":\"master-sh2\",\"pc\":\"06004012\""));
    CHECK(strstr(json, "\"before\":\"1028\",\"after\":\"8928\",\"writer\":\"slave-sh2\",\"pc\":\"06004020\""));
    CHECK(strstr(json, "\"before\":\"102e\",\"after\":\"7777\",\"writer\":\"scu-dma\",\"pc\":null"));
    CHECK(strstr(json, "\"before\":\"1032\",\"after\":\"1032\",\"writer\":\"slave-sh2\",\"pc\":\"06004022\",\"first_field\":0,\"last_field\":0,\"hits\":3}"));
    CHECK(strstr(json, "\"before\":\"1037\",\"after\":\"0009\"") && strstr(json, "\"before\":\"0009\",\"after\":\"1037\""));
    CHECK(strstr(json, "\"changed_ranges_end_exclusive\":[[\"060b02bc\",\"060b02be\"]]"));

    // The program loaded over itself, through zeros, is no patch. Its patched words are what they were.
    const size_t rows = image->writes->count;
    for (unsigned i = 0; i < 300; ++i)
        code_store(&map, WINDOW + 2 * i, 0);
    code_load(&map, WINDOW, 300, 0x1000);
    code_run(&map, WINDOW, 0, 1);
    CHECK(code->image_count == 1 && image->patched_words == 3 && image->writes->count - rows <= 2 * 3);
    CHECK(!strstr(code_json(code, 0), "\"before\":\"1005\""));

    // Another program's load is not a store to this one, nor the other way around.
    const size_t kept = image->writes->count;
    code_load(&map, WINDOW, 300, 0x2000);
    code_run(&map, WINDOW, 0, 64);
    CHECK(code->image_count == 2 && image->writes->count == kept && !code->images[1]->writes);
    CHECK(strstr(code_json(code, 1), "\"written\":[],"));
    code_store_by(&map, WINDOW + 20, 2, RTS, SATURN_WRITER_MASTER, MASTER);
    code_run(&map, WINDOW, 0, 11);
    CHECK(code->image_count == 2 && code->images[1]->patched_words == 1 && code->images[1]->writes->count == 1);

    // A patch counts also when its store found no room, and the store is counted as lost.
    for (unsigned i = 0; i < SATURN_CODE_PENDING_STORES; ++i)
        code_store_by(&map, WINDOW + 24, 2, 0x4000 + i, SATURN_WRITER_MASTER, MASTER);
    code_store_by(&map, WINDOW + 28, 2, RTS, SATURN_WRITER_MASTER, MASTER);
    code_run(&map, WINDOW, 0, 15);
    CHECK(code->image_count == 2 && code->images[1]->patched_words == 3 && code->images[1]->writes->lost == 1);
    CHECK(strstr(code_json(code, 1), "{\"address\":\"060b001c\",\"values\":[\"200e\",\"000b\"]}"));

    // One word that takes more values than there is room for says so.
    for (unsigned i = 0; i <= SATURN_CODE_HELD_VALUES; ++i) {
        code_store_by(&map, WINDOW + 20, 2, 0x3000 + i, SATURN_WRITER_MASTER, MASTER);
        code_run(&map, WINDOW, 10, 1);
    }
    CHECK(strstr(code_json(code, 1), "\"written_truncated\":true"));
    saturn_execution_reset(&map);
    return 0;
}

/* The same through the machine: an overlay copied in by the CPU, replaced and copied in again. */
static int test_code_window(void)
{
    enum { OVERLAY = 0x06010000, WORDS = 40 };
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const uint16_t copy[] = {
        0x6516, 0x6616, 0x6716, 0x2558, 0x8908, // next: mov.l @r1+,r5; r6; r7; tst r5,r5; bt end
        0x6055, 0x2701, 0x7702, 0x4610, 0x8bfa, // mov.w @r5+,r0; mov.w r0,@r7; add #2,r7; dt r6; bf copy
        0x420b, 0x0009, 0xaff2, 0x0009,         // jsr @r2; nop; bra next; nop
        0xaffe, 0x0009                          // end: bra end; nop
    };
    static const uint32_t loads[] = {0x400, WORDS, OVERLAY, 0x500, WORDS, OVERLAY, 0x400, WORDS, OVERLAY, 0};
    saturn_write_be(bios, 4, 0x20000010);
    saturn_write_be(bios + 4, 4, 0x06002000);
    saturn_write_be(bios + 0x10, 4, 0xd103d204); // mov.l @(0x20),r1; mov.l @(0x24),r2
    saturn_write_be(bios + 0x14, 4, 0xa0080009); // bra to the copy
    saturn_write_be(bios + 0x20, 4, 0x20000300);
    saturn_write_be(bios + 0x24, 4, OVERLAY);
    for (unsigned i = 0; i < sizeof(copy) / sizeof(*copy); ++i)
        saturn_write_be(bios + 0x28 + 2 * i, 2, copy[i]);
    for (unsigned i = 0; i < sizeof(loads) / sizeof(*loads); ++i)
        saturn_write_be(bios + 0x300 + 4 * i, 4, loads[i]);
    for (unsigned i = 0; i < WORDS; ++i) {
        saturn_write_be(bios + 0x400 + 2 * i, 2, i < WORDS - 2 ? 0x7301 : i < WORDS - 1 ? 0x000b : 0x0009); // add #1,r3
        saturn_write_be(bios + 0x500 + 2 * i, 2, i < WORDS - 2 ? 0x7401 : i < WORDS - 1 ? 0x000b : 0x0009); // add #1,r4
    }
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), NULL, NULL, 0);
    CHECK(machine && saturn_machine_power_on(machine) == SH2_STEP_OK);
    CHECK(!saturn_machine_record_code_window(machine, 0x05c00000, 0x1000));
    CHECK(saturn_machine_record_code_window(machine, OVERLAY, 0x1000));
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    for (unsigned i = 0; i < 10000 && master->pc != 0x20000044; ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000044 && master->r[3] == 2 * (WORDS - 2) && master->r[4] == WORDS - 2);
    SaturnRecordedCode code;
    uint64_t stale;
    for (unsigned i = 0; i < 2; ++i)
        CHECK(saturn_machine_recorded_code(machine, i, &code) && code.executed_words == WORDS && !code.patched_words);
    CHECK(!saturn_machine_recorded_code(machine, 2, &code) && saturn_machine_code_record_complete(machine, &stale) && !stale);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK && !saturn_machine_recorded_code(machine, 0, &code));
    saturn_machine_destroy(machine);
    return 0;
}
#endif

/* RAM that a title adds on the empty cartridge bus: nothing answers there before, and it is zero after power-on. */
static int test_title_ram(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const uint16_t code[] = {
        0xd103, 0x6312, 0x6016, 0x2102, // mov.l @(0x20),r1; mov.l @r1,r3; mov.l @r1+,r0; mov.l r0,@r1
        0x8511, 0x6403, 0xaffe, 0x0009  // mov.w @(2,r1),r0; mov r0,r4; end: bra end; nop
    };
    saturn_write_be(bios, 4, 0x20000010);
    saturn_write_be(bios + 4, 4, 0x06002000);
    for (unsigned i = 0; i < sizeof(code) / sizeof(*code); ++i)
        saturn_write_be(bios + 0x10 + 2 * i, 2, code[i]);
    saturn_write_be(bios + 0x20, 4, UINT32_C(0x20000000) | SATURN_TITLE_RAM);
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), NULL, NULL, 0);
    CHECK(machine);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    uint8_t *ram = NULL;
    for (unsigned pass = 0; pass < 3; ++pass) {
        if (pass == 1) {
            ram = saturn_machine_title_ram(machine);
            CHECK(ram && saturn_machine_title_ram(machine) == ram);
        }
        CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
        if (pass == 1)
            saturn_write_be(ram, 4, 0x1234abcd);
        for (unsigned i = 0; i < 100 && master->pc != 0x2000001c; ++i)
            CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
        CHECK(master->pc == 0x2000001c && master->r[3] == (pass == 0 ? UINT32_MAX : pass == 1 ? 0x1234abcd : 0));
        CHECK(master->r[4] == (pass == 0 ? UINT32_MAX : pass == 1 ? 0xffffabcd : 0));
        CHECK(!pass || saturn_read_be(ram + 4, 4) == master->r[3]);
    }
    saturn_machine_destroy(machine);
    return 0;
}

static void sound_store(M68kStepContext *cpu)
{
    m68k_step_write16(cpu, 0x700, 0xcafe);
}

typedef struct { int16_t left, right; } AudioSample;

static void sound_sample(void *user, int16_t left, int16_t right)
{
    AudioSample *sample = user;
    *sample = (AudioSample){left, right};
}

enum { NOISE_SAMPLES = 8192 };
typedef struct { int16_t sample[NOISE_SAMPLES]; unsigned count; } Recording;

static void record_sample(void *user, int16_t left, int16_t right)
{
    Recording *recording = user;
    (void)right;
    if (recording->count < NOISE_SAMPLES)
        recording->sample[recording->count++] = left;
}

/* One looped voice from power-on: a rising ramp at its unchanged level, or a constant with an envelope. */
static bool record_voice(uint16_t control, uint16_t level, uint16_t lfo, bool ramp, Recording *out)
{
    static SaturnScsp sound;
    saturn_scsp_power_on(&sound, NULL);
    *out = (Recording){0};
    sound.audio_sink = record_sample;
    sound.audio_user = out;
    bool ok = saturn_scsp_write(&sound, 0x05b00400, 2, 0x020f);
    for (unsigned i = 0; i < 512; ++i)
        ok &= saturn_scsp_write(&sound, 0x05a02000 + 2 * i, 2, ramp ? 64 * i : 0x4000);
    ok &= saturn_scsp_write(&sound, 0x05b00002, 2, 0x2000);
    ok &= saturn_scsp_write(&sound, 0x05b00006, 2, 511);
    ok &= saturn_scsp_write(&sound, 0x05b00008, 2, 0x001f); /* The fastest attack, and no decay. */
    ok &= saturn_scsp_write(&sound, 0x05b0000c, 2, level);
    ok &= saturn_scsp_write(&sound, 0x05b00012, 2, lfo);
    ok &= saturn_scsp_write(&sound, 0x05b00016, 2, 0xe000);
    ok = ok && saturn_scsp_write(&sound, 0x05b00000, 2, control);
    for (uint64_t clocks = 0; ok && out->count < NOISE_SAMPLES; clocks += 500)
        ok = saturn_scsp_advance(&sound, clocks) == M68K_STEP_OK;
    return ok;
}

static bool record_lfo(uint16_t lfo, bool ramp, Recording *out)
{
    return record_voice(0x1820, ramp ? 0x0100 : 0, lfo, ramp, out);
}

/* A voice whose sound is the noise oscillator or a constant 0 instead of sound RAM (SSCTL: SCSP manual, table 4.12). */
static int test_noise_source(void)
{
    enum { NOISE = 0x18a0, ZERO = 0x1920, PROHIBITED = 0x19a0, UNCHANGED_LEVEL = 0x0100, FLIP_SIGN = 0x0400, FLIP_REST = 0x0200 };
    static Recording noise, other;
    CHECK(record_voice(NOISE, UNCHANGED_LEVEL, 0, false, &noise));
    double sum = 0, square = 0, product = 0;
    bool seen[256] = {false};
    unsigned values = 0;
    for (unsigned i = 8; i < NOISE_SAMPLES; ++i) {
        const int sample = noise.sample[i];
        values += !seen[(sample >> 8) + 128];
        seen[(sample >> 8) + 128] = true;
        sum += sample;
        square += (double)sample * sample;
        product += (double)sample * noise.sample[i - 1];
    }
    const double count = NOISE_SAMPLES - 8, full = 65536;
    CHECK(values == 256 && fabs(sum / count) < 0.01 * full);
    CHECK(fabs(square / count / full / full - 1.0 / 12) < 0.005 && fabs(product / square) < 0.05);
    /* Neither the LFO's settings nor what sound RAM holds reaches it. The sign and the other bits still invert. */
    CHECK(record_voice(NOISE, UNCHANGED_LEVEL, 0x9f1f & ~0x00e7, true, &other) && memcmp(&noise, &other, sizeof(noise)) == 0);
    CHECK(record_voice(NOISE | FLIP_SIGN | FLIP_REST, UNCHANGED_LEVEL, 0, false, &other));
    for (unsigned i = 8; i < NOISE_SAMPLES; ++i)
        CHECK(other.sample[i] == ~noise.sample[i]);
    /* The total level follows the source: 6 dB for its bit 4. */
    CHECK(record_voice(NOISE, 0x0010, 0, false, &other));
    for (unsigned i = 64; i < NOISE_SAMPLES; ++i)
        CHECK(abs(noise.sample[i]) < 2048 || fabs((double)other.sample[i] / noise.sample[i] - 0.5012) < 0.002);
    CHECK(record_voice(ZERO, UNCHANGED_LEVEL, 0, false, &other));
    for (unsigned i = 0; i < NOISE_SAMPLES; ++i)
        CHECK(other.sample[i] == 0);
    CHECK(record_voice(ZERO | FLIP_REST, UNCHANGED_LEVEL, 0, false, &other) && other.sample[64] == 0x7fff);
    CHECK(!record_voice(PROHIBITED, UNCHANGED_LEVEL, 0, false, &other));
    return 0;
}

/* A driver programs the slot of a voice that still sounds, one word at a time. The loop end can be before the loop
   start in between, and the voice must live through it. No voice starts like that (SCSP manual, page 52). */
static int test_loop_programming(void)
{
    enum { SAMPLE = 500 };
    static SaturnScsp sound;
    for (unsigned loop = 1; loop < 4; ++loop) {
        const uint16_t mode = (uint16_t)(loop << 5);
        uint64_t clocks = 0;
        saturn_scsp_power_on(&sound, NULL);
        CHECK(saturn_scsp_write(&sound, 0x05b00400, 2, 0x020f) && saturn_scsp_write(&sound, 0x05b00004, 2, 100));
        CHECK(saturn_scsp_write(&sound, 0x05b00006, 2, 200) && saturn_scsp_write(&sound, 0x05b00008, 2, 0x001f));
        CHECK(saturn_scsp_write(&sound, 0x05b0000a, 2, 0x0005) && saturn_scsp_write(&sound, 0x05b00000, 2, 0x1800 | mode));
        for (unsigned i = 0; i < 300; ++i)
            CHECK(saturn_scsp_advance(&sound, clocks += SAMPLE) == M68K_STEP_OK);
        CHECK(saturn_scsp_write(&sound, 0x05b00000, 2, 0x1000 | mode)); /* It fades out. */
        for (unsigned end = 0; end <= 100; end += 50) {
            CHECK(saturn_scsp_write(&sound, 0x05b00006, 2, end));
            for (unsigned i = 0; i < 300; ++i)
                CHECK(saturn_scsp_advance(&sound, clocks += SAMPLE) == M68K_STEP_OK);
            CHECK(sound.voices[0].stage == SATURN_VOICE_RELEASE);
        }
        unsigned slot = 32;
        CHECK(!saturn_scsp_voice_miss(&sound, &slot));
        CHECK(!saturn_scsp_write(&sound, 0x05b00000, 2, 0x1800 | mode));
        CHECK(saturn_scsp_write(&sound, 0x05b00006, 2, 101) && saturn_scsp_write(&sound, 0x05b00000, 2, 0x1800 | mode));
        CHECK(saturn_scsp_advance(&sound, clocks += SAMPLE) == M68K_STEP_OK && sound.voices[0].stage != SATURN_VOICE_RELEASE);
    }
    return 0;
}

/* The LFO's noise waveform (SCSP manual, pages 36, 37 and 76, and table 4.24). */
static int test_lfo_noise(void)
{
    static const double decibels[8] = {0, 0.4, 0.8, 1.5, 3, 6, 12, 24}, cents[8] = {0, 7, 13.5, 27, 55, 112, 230, 494};
    static Recording plain, ramp, noise, other;
    CHECK(record_lfo(0, false, &plain) && record_lfo(0, true, &ramp));
    CHECK(plain.sample[8] > 0x3f00 && plain.sample[NOISE_SAMPLES - 1] == plain.sample[8]);
    CHECK(record_lfo(0x0318, false, &noise) && memcmp(&noise, &plain, sizeof(noise)) == 0); /* Both depths are 0. */
    CHECK(record_lfo(0x0318, true, &noise) && memcmp(&noise, &ramp, sizeof(noise)) == 0);
    for (unsigned depth = 1; depth < 8; ++depth) {
        /* The attenuation covers its whole range evenly, and one sample says nothing about the next. */
        CHECK(record_lfo((uint16_t)(0x18 | depth), false, &noise));
        double low = 1e9, high = -1e9, sum = 0, square = 0, product = 0, before = 0;
        for (unsigned i = 8; i < NOISE_SAMPLES; ++i) {
            const double level = -20 * log10((double)noise.sample[i] / plain.sample[i]) / decibels[depth];
            low = level < low ? level : low;
            high = level > high ? level : high;
            sum += level;
            square += (level - 0.5) * (level - 0.5);
            product += i > 8 ? (level - 0.5) * (before - 0.5) : 0;
            before = level;
        }
        const double count = NOISE_SAMPLES - 8;
        CHECK(low > -0.01 && low < 0.02 && high > 0.98 && high < 1.01);
        CHECK(fabs(sum / count - 0.5) < 0.02 && fabs(square / count - 1.0 / 12) < 0.005);
        CHECK(fabs(product / square) < 0.05);

        /* The ramp's slope shows the pitch: 64 for each sample at the unchanged one. */
        CHECK(record_lfo((uint16_t)(0x0300 | depth << 5), true, &noise));
        double slowest = 1e9, fastest = -1e9, total = 0;
        unsigned slopes = 0;
        for (unsigned i = 9; i < NOISE_SAMPLES; ++i) {
            const int slope = noise.sample[i] - noise.sample[i - 1];
            if (noise.sample[i] < 512 || noise.sample[i] > 32000 || noise.sample[i - 1] > 32000 || slope < 0)
                continue; /* Around the loop's end. */
            slowest = slope < slowest ? slope : slowest;
            fastest = slope > fastest ? slope : fastest;
            total += slope;
            ++slopes;
        }
        const double range = pow(2, cents[depth] / 1200);
        CHECK(fabs(slowest - 64 / range) < 1.5 && fabs(fastest - 64 * range) < 1.5);
        CHECK(fabs(total / slopes - 64) < 0.02 * 64);
    }

    /* The two instruments of NiGHTS that need it, then the same with another LFO frequency and with the reset bit.
       Only the noise waveform ignores both. */
    static const struct { uint16_t lfo; bool ramp; } instruments[] = {{0x2bd0, true}, {0x0219, false}};
    for (unsigned i = 0; i < 2; ++i) {
        const uint16_t lfo = instruments[i].lfo;
        const bool pitch = instruments[i].ramp;
        CHECK(record_lfo(lfo, pitch, &noise) && memcmp(&noise, pitch ? &ramp : &plain, sizeof(noise)) != 0);
        CHECK(record_lfo(lfo, pitch, &other) && memcmp(&noise, &other, sizeof(noise)) == 0);
        CHECK(record_lfo(lfo ^ 0x7c00, pitch, &other) && memcmp(&noise, &other, sizeof(noise)) == 0);
        CHECK(record_lfo(lfo | 0x8000, pitch, &other) && memcmp(&noise, &other, sizeof(noise)) == 0);
    }

    /* A triangle at 172.3 Hz: from full attenuation down to none and back in 256 samples. */
    CHECK(record_lfo(0x7c17, false, &noise));
    unsigned loudest = 0;
    for (unsigned i = 1; i < 256; ++i)
        loudest = noise.sample[i] > noise.sample[loudest] ? i : loudest;
    CHECK(loudest > 120 && loudest < 136);
    for (unsigned i = 9; i < 256; ++i)
        CHECK(i < loudest ? noise.sample[i] >= noise.sample[i - 1] : i == loudest || noise.sample[i] <= noise.sample[i - 1]);

    return 0;
}

static void dsp_multiply(SaturnScsp *sound)
{
    saturn_scsp_dsp_execute(sound, UINT64_C(0x0000a00000020000));
}

static void dsp_output(SaturnScsp *sound)
{
    saturn_scsp_dsp_execute(sound, UINT64_C(0x0000000010000000));
}

static bool cd_fixture_read(void *user, uint32_t fad, uint8_t sector[SATURN_CD_RAW_BYTES])
{
    unsigned *reads = user;
    ++*reads;
    memset(sector, 0, SATURN_CD_RAW_BYTES);
    if (fad == 150) {
        sector[15] = 1;
        memcpy(sector + 16, "SEGA SEGASATURN ", 16);
    } else if (fad == 151) {
        sector[15] = 1;
        sector[16] = 0x12;
        sector[17] = 0x34;
        sector[18] = 0xab;
        sector[19] = 0xcd;
    } else if (fad == 7195) {
        sector[0] = 0x34;
        sector[1] = 0x12;
        sector[2] = 0xcd;
        sector[3] = 0xab;
    } else {
        return false;
    }
    return true;
}

static bool cd_command(SaturnCdBlock *cd, uint64_t clocks,
                        uint16_t cr1, uint16_t cr2, uint16_t cr3, uint16_t cr4)
{
    const uint16_t words[] = {cr1, cr2, cr3, cr4};
    for (unsigned index = 0; index < sizeof(words) / sizeof(*words); ++index) {
        if (!saturn_cd_write(cd, 0x05890018 + 4 * index, 2, words[index], clocks))
            return false;
    }
    saturn_cd_advance(cd, clocks + 512);
    return true;
}

typedef struct { uint32_t writes[2]; } DmaFixture;

static bool dma_fixture_read(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    (void)user;
    if (size != 4 || address < 0x06000000 || address > 0x06000004)
        return false;
    *value = UINT32_C(0x12345678) + address - 0x06000000;
    return true;
}

static bool dma_fixture_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    DmaFixture *fixture = user;
    if (size != 4 || address < 0x06000010 || address > 0x06000014)
        return false;
    fixture->writes[(address - 0x06000010) / 4] = value;
    return true;
}

typedef struct { uint32_t written, last; } IndirectFixture;

static bool indirect_fixture_read(void *user, uint32_t address, unsigned size, uint32_t *value)
{
    static const uint32_t table[] = {0x1008, 0x06100000, 0x86010000}; /* Count above 12 bits, destination, last source. */
    (void)user;
    if (size != 4)
        return false;
    if (address >= 0x06000100 && address < 0x0600010c) {
        *value = table[(address - 0x06000100) / 4];
        return true;
    }
    if (address < 0x06010000 || address >= 0x06012000)
        return false;
    *value = address;
    return true;
}

static bool indirect_fixture_write(void *user, uint32_t address, unsigned size, uint32_t value)
{
    IndirectFixture *fixture = user;
    if (address < 0x06100000 || address >= 0x06102000 || value != address - 0x06100000 + 0x06010000)
        return false;
    fixture->written += size;
    fixture->last = address;
    return true;
}

static int test_indirect_count(void)
{
    /* A level-1 indirect transfer: the 12-bit limit is the count register's, a table entry counts 20 bits. */
    static SaturnScu scu;
    saturn_scu_power_on(&scu);
    CHECK(saturn_scu_write(&scu, 0x05fe0034, 4, 0x01000007)); /* Indirect, started by a write. */
    CHECK(saturn_scu_write(&scu, 0x05fe0024, 4, 0x06000100)); /* The table. */
    CHECK(saturn_scu_write(&scu, 0x05fe002c, 4, 0x102));
    CHECK(saturn_scu_write(&scu, 0x05fe0030, 4, 0x101));
    IndirectFixture dma = {0};
    saturn_scu_advance_dma(&scu, 1, 0x80, indirect_fixture_read, indirect_fixture_write, &dma);
    saturn_scu_advance_dma(&scu, 1 << 20, 0, indirect_fixture_read, indirect_fixture_write, &dma);
    CHECK(dma.written == 0x1008 && dma.last == 0x06101004);
    CHECK((scu.irq_pending & (SCU_IRQ_DMA0 >> 1)) && !(scu.irq_pending & SCU_IRQ_DMA_ILLEGAL));
    return 0;
}

static int test_manual_dma_starts_one_level(void)
{
    /* Two levels set for a manual start: a start written to level 1 does not run level 0 again (Sega Rally starts its copies in turn). */
    static SaturnScu scu;
    saturn_scu_power_on(&scu);
    CHECK(saturn_scu_write(&scu, 0x05fe0014, 4, 7) && saturn_scu_write(&scu, 0x05fe0034, 4, 7));
    CHECK(saturn_scu_write(&scu, 0x05fe0010, 4, 0x100)); /* Level 0: enabled, not started. */
    CHECK(saturn_scu_write(&scu, 0x05fe0000, 4, 0x06000000) && saturn_scu_write(&scu, 0x05fe0004, 4, 0x06000010));
    CHECK(saturn_scu_write(&scu, 0x05fe0008, 4, 8) && saturn_scu_write(&scu, 0x05fe000c, 4, 0x102));
    CHECK(saturn_scu_write(&scu, 0x05fe0020, 4, 0x06000000) && saturn_scu_write(&scu, 0x05fe0024, 4, 0x06000014));
    CHECK(saturn_scu_write(&scu, 0x05fe0028, 4, 4) && saturn_scu_write(&scu, 0x05fe002c, 4, 0x102));
    CHECK(saturn_scu_write(&scu, 0x05fe0030, 4, 0x101));
    DmaFixture dma = {0};
    saturn_scu_advance_dma(&scu, 1, 0x80, dma_fixture_read, dma_fixture_write, &dma);
    saturn_scu_advance_dma(&scu, 64, 0x80, dma_fixture_read, dma_fixture_write, &dma);
    CHECK(dma.writes[0] == 0 && dma.writes[1] == 0x12345678);
    CHECK(!(scu.irq_pending & SCU_IRQ_DMA0) && (scu.irq_pending & (SCU_IRQ_DMA0 >> 1)));
    return 0;
}

/* The guest below steps a small program through the machine bus: a nonzero word written to the serial control
   register pair at 0xFFFFFE02 lands as two byte lanes (control, then TX), and the word the register layer refuses
   (transmit with serial interrupt support unavailable) faults the whole write with the CPU left at the store. */
static Sh2StepResult lane_mov_l_r4(Sh2Context *cpu)
{
    return sh2_op_mov_l_pc(cpu, 4, 16);
}

static Sh2StepResult lane_mov_l_r5(Sh2Context *cpu)
{
    return sh2_op_mov_l_pc(cpu, 5, 20);
}

static Sh2StepResult lane_mov_w_r7(Sh2Context *cpu)
{
    return sh2_op_mov_w_pc(cpu, 7, 20);
}

static Sh2StepResult lane_mov_w_store(Sh2Context *cpu)
{
    return sh2_op_store(cpu, cpu->state.r[4], cpu->state.r[7], 2);
}

static Sh2StepResult lane_mov_b_load_control(Sh2Context *cpu)
{
    return sh2_op_load(cpu, 6, cpu->state.r[4], 1);
}

static Sh2StepResult lane_mov_b_load_tx(Sh2Context *cpu)
{
    return sh2_op_load(cpu, 7, cpu->state.r[5], 1);
}

static Sh2StepResult lane_mov_w_r6(Sh2Context *cpu)
{
    return sh2_op_mov_w_pc(cpu, 6, 16);
}

static Sh2StepResult lane_mov_w_refused_store(Sh2Context *cpu)
{
    return sh2_op_store(cpu, cpu->state.r[4], cpu->state.r[6], 2);
}

static int test_machine_word_lanes(void)
{
    static const uint8_t bios[SATURN_BIOS_SIZE] = {
        [0] = 0x20, [3] = 0x10, [4] = 0x06, [6] = 0x20,
        [0x10] = 0xd4, [0x11] = 0x04, /* mov.l @(4,pc), r4 */
        [0x12] = 0xd5, [0x13] = 0x05, /* mov.l @(5,pc), r5 */
        [0x14] = 0x97, [0x15] = 0x0a, /* mov.w @(10,pc), r7 */
        [0x16] = 0x24, [0x17] = 0x71, /* mov.w r7, @r4 */
        [0x18] = 0x66, [0x19] = 0x40, /* mov.b @r4, r6 */
        [0x1a] = 0x67, [0x1b] = 0x50, /* mov.b @r5, r7 */
        [0x1c] = 0x96, [0x1d] = 0x08, /* mov.w @(8,pc), r6 */
        [0x1e] = 0x26, [0x1f] = 0x41, /* mov.w r6, @r4 */
        [0x24] = 0xff, [0x25] = 0xff, [0x26] = 0xfe, [0x27] = 0x02, /* 0xfffffe02 */
        [0x28] = 0xff, [0x29] = 0xff, [0x2a] = 0xfe, [0x2b] = 0x03, /* 0xfffffe03 */
        [0x2c] = 0x12, [0x2d] = 0x34,                               /* 0x1234 */
        [0x30] = 0xa0, [0x31] = 0x00                                /* 0xa000 */
    };
    static const Sh2NativeEntry entries[] = {
        {0x10, 0xd404, lane_mov_l_r4}, {0x12, 0xd505, lane_mov_l_r5},
        {0x14, 0x970a, lane_mov_w_r7}, {0x16, 0x2471, lane_mov_w_store},
        {0x18, 0x6640, lane_mov_b_load_control}, {0x1a, 0x6750, lane_mov_b_load_tx},
        {0x1c, 0x9608, lane_mov_w_r6}, {0x1e, 0x2641, lane_mov_w_refused_store}
    };
    static const Sh2Catalog catalog = {entries, sizeof(entries) / sizeof(*entries)};
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
    CHECK(machine);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x20000012);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x20000014);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x20000016);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x20000018);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x2000001a);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x2000001c);
    CHECK(master->r[6] == 0x12 && master->r[7] == 0x34);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK && master->pc == 0x2000001e &&
          master->r[6] == 0xffffa000u);
    CHECK(saturn_machine_step(machine) == SH2_STEP_BUS_FAULT && master->pc == 0x2000001e);
    const SaturnBusFault *fault = saturn_machine_bus_fault(machine);
    CHECK(fault && fault->address == 0xfffffe02 && fault->value == 0xa000 && fault->size == 2 &&
          fault->write && !fault->instruction);
    saturn_machine_destroy(machine);
    return 0;
}

static void put_word(uint8_t *bios, uint32_t address, uint16_t word)
{
    bios[address] = (uint8_t)(word >> 8);
    bios[address + 1] = (uint8_t)word;
}

static void put_long(uint8_t *bios, uint32_t address, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
        bios[address + i] = (uint8_t)(value >> (8 * (3 - i)));
}

/* Guest programs for the machine's SH-2 DMA controller. The assembler that
   produced them lives out of tree; PC-relative displacements reach the literal
   pool at 0xa0 and the one word literal at 0xcc. */

/* r1 = channel base 0xffffff80. SAR, DAR, TCR and CHCR follow at +0/+4/+8/+12. */
static const uint16_t dmac_completion_program[] = {
    0xd123, /* 0x10 mov.l @(pool,PC),r1 */
    0xd424, /* 0x12 mov.l @(pool+4,PC),r4: 0x06000000 */
    0xd524, /* 0x14 mov.l @(pool+8,PC),r5: 0x12345678 */
    0x2452, /* 0x16 mov.l r5,@r4: seed the source word */
    0x2142, /* 0x18 mov.l r4,@r1: SAR0 */
    0xd224, /* 0x1a mov.l @(pool+12,PC),r2: 0x06000100 */
    0x1121, /* 0x1c mov.l r2,@(4,r1): DAR0 */
    0xd224, /* 0x1e mov.l @(pool+16,PC),r2: 2 */
    0x1122, /* 0x20 mov.l r2,@(8,r1): TCR0 */
    0xd224, /* 0x22 mov.l @(pool+20,PC),r2: 0xffffffa0 */
    0xd324, /* 0x24 mov.l @(pool+24,PC),r3: 0x5a */
    0x2232, /* 0x26 mov.l r3,@r2: VCRDMA0 */
    0xd224, /* 0x28 mov.l @(pool+28,PC),r2: 0xfffffee2 */
    0x934f, /* 0x2a mov.w @(0xcc,PC),r3: 0x0500 */
    0x2231, /* 0x2c mov.w r3,@r2: IPRA, DMAC priority 5 */
    0xd224, /* 0x2e mov.l @(pool+32,PC),r2: 0x5605 */
    0x1123, /* 0x30 mov.l r2,@(12,r1): CHCR0, DE | IE | auto request | word */
    0xe000, /* 0x32 mov #0,r0 */
    0x400e, /* 0x34 ldc r0,sr: lower the interrupt mask */
    0xd223, /* 0x36 mov.l @(pool+36,PC),r2: 1 */
    0xd323, /* 0x38 mov.l @(pool+40,PC),r3: 0xffffffb0 */
    0x2322, /* 0x3a mov.l r2,@r3: DMAOR, DME */
    0xaffe, /* 0x3c bra self: idle until the completion interrupt */
    0x0009, /* 0x3e its delay slot, a real nop since zero decodes as illegal */
};
static const uint32_t dmac_completion_pool[] = {
    UINT32_C(0xffffff80), UINT32_C(0x06000000), UINT32_C(0x12345678),
    UINT32_C(0x06000100), UINT32_C(2), UINT32_C(0xffffffa0), UINT32_C(0x5a),
    UINT32_C(0xfffffee2), UINT32_C(0x5605), UINT32_C(1), UINT32_C(0xffffffb0)
};

static const uint16_t dmac_bus_error_program[] = {
    0xd123, /* 0x10 mov.l @(pool,PC),r1 */
    0xd424, /* 0x12 mov.l @(pool+4,PC),r4: 0x06000000 */
    0xd524, /* 0x14 mov.l @(pool+8,PC),r5: 0x12345678 */
    0x2452, /* 0x16 mov.l r5,@r4: seed the source word */
    0x2142, /* 0x18 mov.l r4,@r1: SAR0 */
    0xd224, /* 0x1a mov.l @(pool+12,PC),r2: 0x01000004, where no device answers */
    0x1121, /* 0x1c mov.l r2,@(4,r1): DAR0 */
    0xd224, /* 0x1e mov.l @(pool+16,PC),r2: 1 */
    0x1122, /* 0x20 mov.l r2,@(8,r1): TCR0 */
    0xd224, /* 0x22 mov.l @(pool+20,PC),r2: 0x5605 */
    0x1123, /* 0x24 mov.l r2,@(12,r1): CHCR0, DE | IE | auto request | word */
    0xe000, /* 0x26 mov #0,r0 */
    0x400e, /* 0x28 ldc r0,sr */
    0xd223, /* 0x2a mov.l @(pool+24,PC),r2: 1 */
    0xd323, /* 0x2c mov.l @(pool+28,PC),r3: 0xffffffb0 */
    0x2322, /* 0x2e mov.l r2,@r3: DMAOR, DME */
    0x6232, /* 0x30 mov.l @r3,r2: read DMAOR back */
    0xd323, /* 0x32 mov.l @(pool+32,PC),r3: 0x06000200 */
    0x2322, /* 0x34 mov.l r2,@r3: publish DMAOR to work RAM */
    0xaffe, /* 0x36 bra self */
    0x0009, /* 0x38 its delay slot */
};
static const uint32_t dmac_bus_error_pool[] = {
    UINT32_C(0xffffff80), UINT32_C(0x06000000), UINT32_C(0x12345678),
    UINT32_C(0x01000004), UINT32_C(1), UINT32_C(0x5605), UINT32_C(1),
    UINT32_C(0xffffffb0), UINT32_C(0x06000200)
};

static void boot_dmac_guest(uint8_t *bios, const uint16_t *program, unsigned words,
                            const uint32_t *pool, unsigned literals, uint16_t immediate)
{
    memset(bios, 0, SATURN_BIOS_SIZE);
    put_long(bios, 0, 0x20000010); /* Reset PC, and the stack the interrupt pushes to. */
    put_long(bios, 4, 0x06002000);
    for (unsigned i = 0; i < words; ++i)
        put_word(bios, 0x10 + 2 * i, program[i]);
    for (unsigned i = 0; i < literals; ++i)
        put_long(bios, 0xa0 + 4 * i, pool[i]);
    put_word(bios, 0xcc, immediate);
    /* Autovectors idle in their own loop so only the programmed DMA vector can
       reach the completion handler at 0x20000200. */
    for (unsigned vector = 0x40; vector <= 0x47; ++vector)
        put_long(bios, 4 * vector, 0x20000300);
    put_long(bios, 4 * 0x5a, 0x20000200);
    put_word(bios, 0x200, 0xaffe); /* bra self, at the handler and the autovectors... */
    put_word(bios, 0x300, 0xaffe);
    put_word(bios, 0x202, 0x0009); /* ...with a real nop in each delay slot. */
    put_word(bios, 0x302, 0x0009);
}

static int test_dmac_completion(uint32_t source_mirror, uint32_t destination_mirror)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const Sh2Catalog catalog = {NULL, 0}; /* Everything runs on the interpreter. */
    uint32_t pool[sizeof(dmac_completion_pool) / sizeof(*dmac_completion_pool)];
    memcpy(pool, dmac_completion_pool, sizeof(pool));
    pool[1] += source_mirror;
    pool[3] += destination_mirror;
    boot_dmac_guest(bios, dmac_completion_program,
                    sizeof(dmac_completion_program) / sizeof(*dmac_completion_program),
                    pool, sizeof(pool) / sizeof(*pool), 0x0500);
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
    CHECK(machine);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    size_t ram_size;
    const uint8_t *ram = saturn_machine_high_ram(machine, &ram_size);
    for (unsigned steps = 0; master->pc != 0x2000003c && steps < 64; ++steps)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x2000003c); /* The idle loop after the enabling DMAOR write. */
    /* The write itself starts nothing: the transfer stays pending for the next advance. */
    CHECK(ram[0x100] == 0 && ram[0x104] == 0);
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).interrupts == 1);
    CHECK(master->sr == 0x50); /* Delivered at the IPRA DMAC level. */
    CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000200); /* Taken through VCRDMA0. */
    CHECK(ram[0x100] == 0x12 && ram[0x101] == 0x34 && ram[0x102] == 0x56 && ram[0x103] == 0x78);
    CHECK(ram[0x104] == 0 && ram[0x105] == 0 && ram[0x106] == 0 && ram[0x107] == 0);
    saturn_machine_destroy(machine);
    return 0;
}

static int test_dmac_bus_error(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const Sh2Catalog catalog = {NULL, 0};
    boot_dmac_guest(bios, dmac_bus_error_program,
                    sizeof(dmac_bus_error_program) / sizeof(*dmac_bus_error_program),
                    dmac_bus_error_pool,
                    sizeof(dmac_bus_error_pool) / sizeof(*dmac_bus_error_pool), 0);
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
    CHECK(machine);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    size_t ram_size;
    const uint8_t *ram = saturn_machine_high_ram(machine, &ram_size);
    for (unsigned steps = 0; master->pc != 0x20000036 && steps < 64; ++steps)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000036);
    /* The bus fault ends the channel with the controller's address error flag,
       which the guest reads back from DMAOR. No transfer-end interrupt arrives. */
    const uint32_t dmaor = (uint32_t)ram[0x200] << 24 | (uint32_t)ram[0x201] << 16 |
                           (uint32_t)ram[0x202] << 8 | ram[0x203];
    CHECK((dmaor & 4) != 0);
    CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).interrupts == 0);
    for (unsigned steps = 0; steps < 8; ++steps)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK); /* No channel retry storm. */
    CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).interrupts == 0);
    saturn_machine_destroy(machine);
    return 0;
}

/* mov.l literal,rn: boot_dmac_guest puts the pool at 0xa0. */
static uint16_t load(unsigned address, unsigned reg, unsigned literal)
{
    return (uint16_t)(0xd000 | reg << 8 | (0xa0 + 4 * literal - ((address & ~3u) + 4)) / 4);
}

/* Run up to steps instructions, or to an SH-2 that spins at the program's last branch. */
static Sh2StepResult run_guest(SaturnMachine *machine, unsigned steps)
{
    Sh2StepResult result = SH2_STEP_OK;
    while (steps-- && result == SH2_STEP_OK)
        result = saturn_machine_step(machine);
    return result;
}

/* A27 and A28 reach nothing outside the SH-2, so both external areas repeat every 128 MB. */
static int test_address_mirrors(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const Sh2Catalog catalog = {NULL, 0};
    static const uint32_t areas[] = {0, 0x08000000, 0x10000000, 0x18000000, 0x20000000, 0x28000000, 0x30000000, 0x38000000};
    static const uint32_t rams[] = {0x06000100, 0x00200100};
    for (unsigned i = 0; i < 2 * sizeof(areas) / sizeof(*areas); ++i) {
        const uint32_t area = areas[i / 2], ram = rams[i % 2], other = 0x20000000 | ram;
        const uint32_t pool[] = {area | ram, 0x12345678, other, 0x9abcdef0, area | (ram + 0x100), other + 0x100,
                                 0xea05affe, 0x00090009, area | 0x100000 | 0x63};
        uint16_t program[24];
        unsigned at = 0;
#define LOAD(reg, literal) (program[at] = load(0x10 + 2 * at, reg, literal), ++at)
        LOAD(1, 0), LOAD(2, 1), LOAD(3, 2);
        program[at++] = 0x2122; /* mov.l r2,@r1 */
        program[at++] = 0x6432; /* mov.l @r3,r4 */
        LOAD(5, 3);
        program[at++] = 0x2352; /* mov.l r5,@r3 */
        program[at++] = 0x6612; /* mov.l @r1,r6 */
        LOAD(9, 5), LOAD(0, 6);
        program[at++] = 0x2902; /* mov.l r0,@r9: mov #5,r10; bra to itself */
        LOAD(0, 7);
        program[at++] = 0x1901; /* mov.l r0,@(4,r9): its slot */
        LOAD(8, 8);
        program[at++] = 0x6b80; /* mov.b @r8,r11: the SMPC, idle */
        LOAD(7, 4);
        program[at++] = 0x472b; /* jmp @r7 */
        program[at++] = 0x0009;
        boot_dmac_guest(bios, program, at, pool, sizeof(pool) / sizeof(*pool), 0);
        SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
        CHECK(machine);
        CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK && run_guest(machine, at + 8) == SH2_STEP_OK);
        const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
        CHECK(master->r[4] == 0x12345678 && master->r[6] == 0x9abcdef0 && master->r[11] != 0xffffffff);
        CHECK(master->r[10] == 5 && master->pc >> 27 == area >> 27);
        uint16_t word;
        CHECK(saturn_machine_fetch_word(machine, area | (ram + 0x100), &word) && word == 0xea05);
        saturn_machine_destroy(machine);
    }
    return 0;
}

/* The cache's tag holds A28 to A10, so two repeats of one word have separate lines. */
static int test_mirror_cache(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const Sh2Catalog catalog = {NULL, 0};
    static const uint32_t pool[] = {0x06000100, 0x16000100, 0x26000100, 0x36000100, 0xfffffe92, 1, 2};
    uint16_t program[32];
    unsigned at = 0;
    LOAD(1, 0), LOAD(2, 1), LOAD(3, 2), LOAD(4, 3), LOAD(5, 4), LOAD(6, 5), LOAD(7, 6);
    program[at++] = 0x2362; /* mov.l r6,@r3: 1 */
    program[at++] = 0x2560; /* mov.b r6,@r5: cache on */
    program[at++] = 0x6012; /* mov.l @r1,r0 */
    program[at++] = 0x6022; /* mov.l @r2,r0: both lines hold 1 */
    program[at++] = 0x2272; /* mov.l r7,@r2: 2, into its own line and RAM */
    program[at++] = 0x6812; /* mov.l @r1,r8: stale */
    program[at++] = 0x6922; /* mov.l @r2,r9 */
    program[at++] = 0x6a32; /* mov.l @r3,r10 */
    program[at++] = 0x6b42; /* mov.l @r4,r11 */
    program[at++] = 0x2362; /* mov.l r6,@r3: 1, past the cache */
    program[at++] = 0x6c22; /* mov.l @r2,r12: stale */
    program[at++] = 0x6d42; /* mov.l @r4,r13 */
    program[at++] = 0xaffe;
    program[at++] = 0x0009;
    boot_dmac_guest(bios, program, at, pool, sizeof(pool) / sizeof(*pool), 0);
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
    CHECK(machine);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK && run_guest(machine, at + 8) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    CHECK(master->r[8] == 1 && master->r[9] == 2 && master->r[10] == 2 && master->r[11] == 2);
    CHECK(master->r[12] == 2 && master->r[13] == 1);
    saturn_machine_destroy(machine);
    return 0;
}

/* A guest on the interpreter: the program at 0x200, its literals at 0x300, an optional NMI handler at 0x400. */
static SaturnMachine *boot_guest(uint8_t *bios, const uint16_t *program, unsigned words, const uint32_t *pool,
                                 unsigned literals, const uint16_t *nmi, unsigned nmi_words)
{
    static const Sh2Catalog interpreted = {NULL, 0};
    memset(bios, 0, SATURN_BIOS_SIZE);
    saturn_write_be(bios, 4, 0x20000200);
    saturn_write_be(bios + 4, 4, 0x06002000);
    saturn_write_be(bios + 4 * 11, 4, 0x20000400);
    for (unsigned i = 0; i < words; ++i)
        saturn_write_be(bios + 0x200 + 2 * i, 2, program[i]);
    for (unsigned i = 0; i < literals; ++i)
        saturn_write_be(bios + 0x300 + 4 * i, 4, pool[i]);
    for (unsigned i = 0; i < nmi_words; ++i)
        saturn_write_be(bios + 0x400 + 2 * i, 2, nmi[i]);
    return saturn_machine_create(bios, SATURN_BIOS_SIZE, &interpreted, NULL, 0);
}

/* Start a 256-byte level-0 copy of cleared work RAM to VDP1 memory, write its last word at once, read it back much later. */
static const uint16_t scu_wait_program[] = {
    0xd13f, /* 0x200 mov.l @(pool+0,PC),r1: 0x25fe0000 */
    0xd240, /* 0x202 mov.l @(pool+4,PC),r2: 0x06000000 */
    0x2122, /* 0x204 mov.l r2,@r1 */
    0xd340, /* 0x206 mov.l @(pool+8,PC),r3: 0x05c00000 */
    0x1131, /* 0x208 mov.l r3,@(4,r1) */
    0xd440, /* 0x20a mov.l @(pool+12,PC),r4: 0x00000100 */
    0x1142, /* 0x20c mov.l r4,@(8,r1) */
    0xd440, /* 0x20e mov.l @(pool+16,PC),r4: 0x00000101 */
    0x1143, /* 0x210 mov.l r4,@(12,r1) */
    0xe607, /* 0x212 mov #7,r6 */
    0x1165, /* 0x214 mov.l r6,@(20,r1) */
    0xd53f, /* 0x216 mov.l @(pool+20,PC),r5: 0x25c000fc */
    0xd63f, /* 0x218 mov.l @(pool+24,PC),r6: 0x89abcdef */
    0x1144, /* 0x21a mov.l r4,@(16,r1) */
    0x2562, /* 0x21c mov.l r6,@r5 */
    0xd03f, /* 0x21e mov.l @(pool+28,PC),r0: 0x00001000 */
    0x4010, /* 0x220 dt r0 */
    0x8bfd, /* 0x222 bf wait */
    0x6752, /* 0x224 mov.l @r5,r7 */
    0xaffe, /* 0x226 bra idle */
    0x0009, /* 0x228 nop */
};
static const uint32_t scu_wait_pool[] = {
    UINT32_C(0x25fe0000), UINT32_C(0x06000000), UINT32_C(0x05c00000), UINT32_C(0x00000100), UINT32_C(0x00000101), UINT32_C(0x25c000fc), UINT32_C(0x89abcdef), UINT32_C(0x00001000)
};

static int test_scu_dma_holds_bus(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    SaturnMachine *machine = boot_guest(bios, scu_wait_program, sizeof(scu_wait_program) / sizeof(*scu_wait_program),
                                        scu_wait_pool, sizeof(scu_wait_pool) / sizeof(*scu_wait_pool), NULL, 0);
    CHECK(machine && saturn_machine_power_on(machine) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    for (unsigned steps = 0; master->pc != 0x20000226 && steps < 20000; ++steps)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000226);
    CHECK(master->r[7] == 0x89abcdef); /* The store waited for the copy, so the copy did not write over it. */
    saturn_machine_destroy(machine);
    return 0;
}

/* The other areas are inside the SH-2, and an unused external address has no repeats either. */
static int test_unmapped_areas(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const Sh2Catalog catalog = {NULL, 0};
    static const uint32_t addresses[] = {0x01000004, 0x09000004, 0x31000004, 0x46000100, 0x56000100, 0x86000100, 0x96000100,
                                         0xa6000100, 0xc6000100, 0xe6000100};
    for (unsigned i = 0; i < 3 * sizeof(addresses) / sizeof(*addresses); ++i) {
        const uint32_t address = addresses[i / 3];
        if (i % 3 == 1 && address == 0x46000100)
            continue; /* The associative purge. */
        uint16_t program[8];
        unsigned at = 0;
        LOAD(1, 0);
        program[at++] = i % 3 == 0 ? 0x6212 : i % 3 == 1 ? 0x2122 : 0x412b; /* mov.l @r1,r2; mov.l r2,@r1; jmp @r1 */
        program[at++] = 0x0009;
        program[at++] = 0xaffe;
        program[at++] = 0x0009;
        boot_dmac_guest(bios, program, at, &address, 1, 0);
        SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), &catalog, NULL, 0);
        CHECK(machine);
        CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK && run_guest(machine, 8) == SH2_STEP_BUS_FAULT);
        const SaturnBusFault *fault = saturn_machine_bus_fault(machine);
        CHECK(fault->address == address && fault->write == (i % 3 == 1));
        saturn_machine_destroy(machine);
    }
    return 0;
}
#undef LOAD

/* A copy asked for while the last one still runs: the registers take no write in between, so the second copy waits for the first. */
static const uint16_t scu_copies_program[] = {
    0xd13f, /* 0x200 mov.l @(pool+0,PC),r1: 0x25fe0000 */
    0xd440, /* 0x202 mov.l @(pool+4,PC),r4: 0x06000100 */
    0xd540, /* 0x204 mov.l @(pool+8,PC),r5: 0x12345678 */
    0x2452, /* 0x206 mov.l r5,@r4 */
    0xd240, /* 0x208 mov.l @(pool+12,PC),r2: 0x06000400 */
    0xd341, /* 0x20a mov.l @(pool+16,PC),r3: 0x00000100 */
    0xd641, /* 0x20c mov.l @(pool+20,PC),r6: 0x00000102 */
    0xe707, /* 0x20e mov #7,r7 */
    0xd841, /* 0x210 mov.l @(pool+24,PC),r8: 0x00000101 */
    0xd942, /* 0x212 mov.l @(pool+28,PC),r9: 0x06000800 */
    0x2142, /* 0x214 mov.l r4,@r1 */
    0x1121, /* 0x216 mov.l r2,@(4,r1) */
    0x1132, /* 0x218 mov.l r3,@(8,r1) */
    0x1163, /* 0x21a mov.l r6,@(12,r1) */
    0x1175, /* 0x21c mov.l r7,@(20,r1) */
    0x1184, /* 0x21e mov.l r8,@(16,r1) */
    0x1191, /* 0x220 mov.l r9,@(4,r1) */
    0x1184, /* 0x222 mov.l r8,@(16,r1) */
    0xaffe, /* 0x224 bra idle */
    0x0009, /* 0x226 nop */
};
static const uint32_t scu_copies_pool[] = {
    UINT32_C(0x25fe0000), UINT32_C(0x06000100), UINT32_C(0x12345678), UINT32_C(0x06000400), UINT32_C(0x00000100), UINT32_C(0x00000102), UINT32_C(0x00000101), UINT32_C(0x06000800)
};

static int test_scu_copies_in_a_row(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    SaturnMachine *machine = boot_guest(bios, scu_copies_program, sizeof(scu_copies_program) / sizeof(*scu_copies_program),
                                        scu_copies_pool, sizeof(scu_copies_pool) / sizeof(*scu_copies_pool), NULL, 0);
    CHECK(machine && saturn_machine_power_on(machine) == SH2_STEP_OK);
    for (unsigned steps = 0; steps < 2000; ++steps)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    size_t ram_size;
    const uint8_t *ram = saturn_machine_high_ram(machine, &ram_size);
    CHECK(ram[0x400] == 0x12 && ram[0x403] == 0x78); /* The first copy reached its destination... */
    CHECK(ram[0x800] == 0x12 && ram[0x803] == 0x78); /* ...and so did the second. */
    saturn_machine_destroy(machine);
    return 0;
}

/* Setting up another level does not wait for the running one: the store retires long before the 4,096-byte copy ends. */
static int test_scu_other_level_does_not_wait(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    uint16_t program[sizeof(scu_copies_program) / sizeof(*scu_copies_program)];
    uint32_t pool[sizeof(scu_copies_pool) / sizeof(*scu_copies_pool)];
    memcpy(program, scu_copies_program, sizeof(program));
    memcpy(pool, scu_copies_pool, sizeof(pool));
    program[16] = 0x1198; /* mov.l r9,@(32,r1): level 1's source */
    program[17] = 0x0009;
    pool[4] = 0x1000;
    SaturnMachine *machine = boot_guest(bios, program, sizeof(program) / sizeof(*program), pool, sizeof(pool) / sizeof(*pool), NULL, 0);
    CHECK(machine && saturn_machine_power_on(machine) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    for (unsigned steps = 0; master->pc != 0x20000224 && steps < 64; ++steps)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000224 && saturn_machine_cpu_stats(machine, SATURN_MASTER).elapsed_clocks < 0x1000);
    saturn_machine_destroy(machine);
    return 0;
}

int main(void)
{
    SaturnScu scu;
    saturn_scu_power_on(&scu);
    uint32_t value;
    CHECK(saturn_scu_read(&scu, 0x05fe00a0, 4, &value) && value == 0xbfff);
    CHECK(saturn_scu_write(&scu, 0x05fe00b8, 4, 0xff));
    CHECK(saturn_scu_read(&scu, 0x05fe00b8, 4, &value) && value == 0x1f);
    CHECK(!saturn_scu_write(&scu, 0x05fe00c0, 4, 0xff));
    CHECK(saturn_scu_write(&scu, 0x05fe0014, 4, 7));
    CHECK(saturn_scu_write(&scu, 0x05fe0010, 4, 0x101));
    CHECK(scu.dma_start_factors == 0x80);
    CHECK(saturn_scu_write(&scu, 0x05fe0000, 4, 0x06000000));
    CHECK(saturn_scu_write(&scu, 0x05fe0004, 4, 0x06000010));
    CHECK(saturn_scu_write(&scu, 0x05fe0008, 4, 8));
    CHECK(saturn_scu_write(&scu, 0x05fe000c, 4, 0x102));
    DmaFixture dma = {0};
    saturn_scu_advance_dma(&scu, 1, 0x80, dma_fixture_read, dma_fixture_write, &dma);
    CHECK(saturn_scu_read(&scu, 0x05fe007c, 4, &value) && value == 0x10);
    CHECK(dma.writes[0] == 0 && dma.writes[1] == 0);
    saturn_scu_advance_dma(&scu, 5, 0, dma_fixture_read, dma_fixture_write, &dma);
    CHECK(dma.writes[0] == 0x12345678 && dma.writes[1] == 0);
    saturn_scu_advance_dma(&scu, 9, 0, dma_fixture_read, dma_fixture_write, &dma);
    CHECK(dma.writes[1] == 0x1234567c && (scu.irq_pending & SCU_IRQ_DMA0));
    CHECK(saturn_scu_read(&scu, 0x05fe007c, 4, &value) && !value);
    scu.irq_pending = SCU_IRQ_SMPC | 1;
    CHECK(saturn_scu_write(&scu, 0x05fe00a4, 4, ~((uint32_t)SCU_IRQ_SMPC)));
    CHECK(saturn_scu_read(&scu, 0x05fe00a4, 4, &value) && value == 1);
    uint8_t vector;
    scu.irq_pending |= SCU_IRQ_VBLANK_OUT;
    CHECK(saturn_scu_interrupt(&scu, &vector) == 0);
    CHECK(saturn_scu_write(&scu, 0x05fe00a0, 4, 0xbffc));
    CHECK(saturn_scu_interrupt(&scu, &vector) == 15 && vector == 0x40);
    saturn_scu_ack_interrupt(&scu, vector);
    CHECK(saturn_scu_interrupt(&scu, &vector) == 14 && vector == 0x41);
    saturn_scu_ack_interrupt(&scu, vector);
    CHECK(saturn_scu_interrupt(&scu, &vector) == 0);

    static SaturnVdp2 video;
    saturn_vdp2_power_on(&video);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, &value) && value == 0xa);
    CHECK(saturn_vdp2_write(&video, 0x05f80000, 2, 0x8000));
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, &value) && value == 2);
    CHECK(saturn_vdp2_advance(&video, 320 * 4 - 1) == 0);
    CHECK(saturn_vdp2_advance(&video, 320 * 4) == SATURN_HBLANK_IN);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, &value) && value == 6);
    CHECK(saturn_vdp2_read(&video, 0x05f80002, 2, &value) && value == 0);
    CHECK(saturn_vdp2_write(&video, 0x05f80008, 4, 0));
    CHECK(saturn_vdp2_read(&video, 0x05f80008, 4, &value) && value == (640u << 16));
    CHECK(saturn_vdp2_write(&video, 0x05f80004, 2, 0));
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, &value) && value == 6);
    CHECK(saturn_vdp2_write(&video, 0x05e00001, 1, 0xa7));
    CHECK(saturn_vdp2_read(&video, 0x05e00000, 2, &value) && value == 0xa7);
    CHECK(!saturn_vdp2_write(&video, 0x05f00001, 1, 0xa7));
    CHECK(!(saturn_vdp2_advance(&video, 427 * 4 * 224 - 1) & SATURN_VBLANK_IN));
    CHECK(saturn_vdp2_advance(&video, 427 * 4 * 224) == SATURN_VBLANK_IN);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, &value) && value == 0xa);
    CHECK(!(saturn_vdp2_advance(&video, 427 * 4 * 263 - 1) & SATURN_VBLANK_OUT));
    CHECK(saturn_vdp2_advance(&video, 427 * 4 * 263) == SATURN_VBLANK_OUT);
    CHECK(saturn_vdp2_read(&video, 0x05f80004, 2, &value) && value == 2);
    CHECK(!saturn_vdp2_write(&video, 0x05f80000, 2, 0x80c0));

    static SaturnVdp1 sprites;
    saturn_vdp1_power_on(&sprites);
    CHECK(saturn_vdp1_write(&sprites, 0x05c00000, 2, 0x0009, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00014, 4, 0x013f00df, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00020, 2, 0x000a, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0002c, 4, 0x07fe0003, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00040, 2, 0x8000, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 0));
    CHECK(saturn_vdp1_advance(&sprites, 15, false) == SATURN_VDP1_IDLE && sprites.current_command == 0);
    CHECK(saturn_vdp1_advance(&sprites, 32, false) == SATURN_VDP1_IDLE);
    CHECK(sprites.system_right == 319 && sprites.system_bottom == 223);
    CHECK(sprites.local_x == -2 && sprites.local_y == 3);
    CHECK(saturn_vdp1_advance(&sprites, 48, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05d00010, 4, &value) && value == 0x00020000);
    CHECK(saturn_vdp1_write(&sprites, 0x05c80024, 2, 0xf3b9, 60));
    CHECK(saturn_vdp1_advance(&sprites, 128, true) == SATURN_VDP1_IDLE);
    CHECK(saturn_vdp1_read(&sprites, 0x05d00010, 4, &value) && value == 0x00010008);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80024, 2, &value) && value == 0);
    saturn_vdp1_power_on(&sprites);
    uint8_t *shown_dot = sprites.framebuffer[sprites.draw_buffer ^ 1];
    shown_dot[0] = 0x83;
    shown_dot[1] = 0xe0; /* A dot on the displayed buffer. */
    CHECK(saturn_vdp1_write(&sprites, 0x05d00002, 2, 2, 0)); /* Manual erase, no change. */
    CHECK(saturn_vdp1_advance(&sprites, 10, true) == SATURN_VDP1_IDLE);
    CHECK(sprites.framebuffer[sprites.draw_buffer ^ 1] == shown_dot);
    CHECK(shown_dot[0] == 0x83 && shown_dot[1] == 0xe0); /* The erase runs while this field is shown... */
    CHECK(saturn_vdp1_advance(&sprites, 20, true) == SATURN_VDP1_IDLE);
    CHECK(shown_dot[0] == 0 && shown_dot[1] == 0); /* ...so the dot is gone from the next field. */
    saturn_vdp1_power_on(&sprites);
    CHECK(saturn_vdp1_write(&sprites, 0x05c00000, 2, 0x0004, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00004, 4, 0x00c0a118, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0000c, 4, 0x00010001, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00010, 4, 0x00030001, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00014, 4, 0x00030002, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00018, 4, 0x00010002, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00020, 2, 0x8000, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 0));
    CHECK(saturn_vdp1_advance(&sprites, 38, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80402, 2, &value) && value == 0xa118);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80806, 2, &value) && value == 0xa118);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80808, 2, &value) && value == 0);

    CHECK(saturn_vdp1_write(&sprites, 0x05c00004, 4, 0x00c7801f, 40));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0001c, 2, 8, 40));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00040, 4, 0x42104210, 40));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00044, 4, 0x42104210, 40));
    CHECK(saturn_vdp1_write(&sprites, 0x05c80402, 2, 0xfc00, 40));
    CHECK(saturn_vdp1_write(&sprites, 0x05c80404, 2, 0x0000, 40));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 40));
    CHECK(saturn_vdp1_advance(&sprites, 78, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80402, 2, &value) && value == 0xbc0f);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80404, 2, &value) && value == 0x801f);

    CHECK(saturn_vdp1_write(&sprites, 0x05c00004, 4, 0x00c083e0, 80));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00010, 4, 0x00020002, 80));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00014, 4, 0x00020003, 80));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 80));
    CHECK(saturn_vdp1_advance(&sprites, 117, false) == SATURN_VDP1_IDLE);
    CHECK(saturn_vdp1_advance(&sprites, 118, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80404, 2, &value) && value == 0x83e0);

    saturn_vdp1_power_on(&sprites);
    CHECK(saturn_vdp1_write(&sprites, 0x05c00000, 2, 0x0010, 0)); /* Flip horizontally. */
    CHECK(saturn_vdp1_write(&sprites, 0x05c00004, 2, 0x0028, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00008, 4, 0x00200101, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00020, 2, 0x8000, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00100, 4, 0xa108a108, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00104, 4, 0x7fff0000, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00108, 4, 0x7ffff800, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0010c, 4, 0x0000bfff, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 0));
    CHECK(saturn_vdp1_advance(&sprites, 38, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80000, 4, &value) && value == 0xbfff0000);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80004, 4, &value) && value == 0xf8000000);
    CHECK(saturn_vdp1_read(&sprites, 0x05c8000c, 4, &value) && value == 0);

    saturn_vdp1_power_on(&sprites);
    CHECK(saturn_vdp1_write(&sprites, 0x05c00004, 4, 0x38cc0010, 0)); /* Gouraud shading with a 4-bit CLUT. */
    CHECK(saturn_vdp1_write(&sprites, 0x05c00008, 4, 0x00200101, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0001c, 2, 8, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00020, 2, 0x8000, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00040, 4, 0x42114211, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00044, 4, 0x42114211, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00082, 2, 0x3333, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00084, 2, 0x803e, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00100, 4, 0x12121212, 0));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 0));
    CHECK(saturn_vdp1_advance(&sprites, 40, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80000, 4, &value) && value == 0x3334803f);

    saturn_vdp2_power_on(&video);
    CHECK(saturn_vdp2_write(&video, 0x05f80000, 2, 0x8000));
    CHECK(saturn_vdp2_write(&video, 0x05f80020, 2, 1));
    CHECK(saturn_vdp2_write(&video, 0x05f80028, 2, 0x12));
    CHECK(saturn_vdp2_write(&video, 0x05f80078, 2, 1));
    CHECK(saturn_vdp2_write(&video, 0x05f8007c, 2, 1));
    CHECK(saturn_vdp2_write(&video, 0x05f800e0, 2, 0x20));
    CHECK(saturn_vdp2_write(&video, 0x05f800f0, 2, 5));
    CHECK(saturn_vdp2_write(&video, 0x05f800f8, 2, 6));
    CHECK(saturn_vdp2_write(&video, 0x05e00000, 2, 0x0100));
    CHECK(saturn_vdp2_write(&video, 0x05f00002, 2, 0x001f));
    CHECK(saturn_vdp1_write(&sprites, 0x05c80000, 4, 0xfc00fc00, 40));
    static uint8_t rgb[320 * 224 * 3];
    unsigned width, height;
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(width == 320 && height == 224);
    CHECK(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0); /* Opaque bitmap above the sprite. */
    CHECK(rgb[3] == 0 && rgb[4] == 0 && rgb[5] == 255); /* Transparent bitmap pen reveals the sprite. */
    CHECK(saturn_vdp2_write(&video, 0x05f800c4, 2, 1)); /* Window 0 covers dot (0, 0): half-dot positions 0-1. */
    CHECK(saturn_vdp2_write(&video, 0x05f800d0, 2, 0x02)); /* NBG0: window 0 on, its inside transparent. */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 255); /* The window hides the bitmap dot over the sprite. */
    CHECK(saturn_vdp2_write(&video, 0x05f800d0, 2, 0x03)); /* Its outside transparent instead. */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0);
    CHECK(saturn_vdp2_write(&video, 0x05f800d0, 2, 0));
    CHECK(saturn_vdp2_write(&video, 0x05f800f0, 2, 4));
    CHECK(saturn_vdp2_write(&video, 0x05f800f8, 2, 4)); /* Equal priority: the sprite wins the tie. */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 255);
    CHECK(saturn_vdp2_write(&video, 0x05f800ea, 2, 1)); /* NBG0 special priority per character... */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 255); /* ...with the bitmap bit clear keeps priority 4. */
    CHECK(saturn_vdp2_write(&video, 0x05f8002c, 2, 0x20)); /* Bitmap special priority bit: priority 5. */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0);
    CHECK(saturn_vdp2_write(&video, 0x05f800ea, 2, 0));
    CHECK(saturn_vdp2_write(&video, 0x05f8002c, 2, 0));
    CHECK(saturn_vdp2_write(&video, 0x05f800f0, 2, 5));
    CHECK(saturn_vdp2_write(&video, 0x05f800f8, 2, 6));
    CHECK(saturn_vdp2_write(&video, 0x05f800c4, 2, 0));
    CHECK(saturn_vdp2_write(&video, 0x05f80022, 2, 0x1101)); /* Each 2x2 area repeats its upper-left dot. */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    const unsigned mosaic_pixel = (width + 1) * 3;
    CHECK(rgb[3] == 255 && rgb[4] == 0 && rgb[5] == 0);
    CHECK(rgb[mosaic_pixel] == 255 && rgb[mosaic_pixel + 1] == 0 && rgb[mosaic_pixel + 2] == 0);

    static uint8_t offscreen[2 * SATURN_VDP1_WIDE_FRAME_SIZE];
    static uint8_t wide_rgb[324 * 224 * 3];
    sprites.wide_frames = offscreen;
    CHECK(saturn_vdp1_write(&sprites, 0x05c00000, 2, 6, 50));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00006, 2, 0x83e0, 50));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00004, 2, 0, 50));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0000c, 4, 0xffff0000, 50));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00010, 4, 0xffff0000, 50));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 50));
    CHECK(saturn_vdp1_advance(&sprites, 100, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80000, 4, &value) && value == 0xfc00fc00);
    /* A stale native-frame dot at the right edge must stay out of the wider
       picture. A new draw there must reach both the guest buffer and margin. */
    CHECK(saturn_vdp1_write(&sprites, 0x05c80280, 4, 0xfc00fc00, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0000c, 4, 0x01410000, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00010, 4, 0x01410000, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 100));
    CHECK(saturn_vdp1_advance(&sprites, 149, false) == SATURN_VDP1_DRAW_END);
    CHECK(saturn_vdp1_read(&sprites, 0x05c80280, 4, &value) && value == 0xfc0083e0);
    CHECK(saturn_vdp2_render_wide(&video, sprites.framebuffer[0], offscreen, 2, 0,
                                  wide_rgb, sizeof(wide_rgb), &width, &height));
    CHECK(width == 324 && height == 224);
    CHECK(wide_rgb[3] == 0 && wide_rgb[4] == 255 && wide_rgb[5] == 0);
    CHECK(memcmp(wide_rgb + (width - 2) * 3, wide_rgb, 3) == 0);
    CHECK(wide_rgb[969] == 0 && wide_rgb[970] == 255 && wide_rgb[971] == 0);
    for (unsigned y = 0; y < height; ++y)
        CHECK(memcmp(wide_rgb + (y * width + 2) * 3, rgb + y * 320 * 3, 320 * 3) == 0);

    memset(offscreen, 0, sizeof(offscreen));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00000, 2, 8, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c0000c, 4, 0, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00014, 4, 0x01ff0000, 100)); /* Full-width top view. */
    CHECK(saturn_vdp1_write(&sprites, 0x05c00020, 2, 6, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00024, 4, 0x0600fc00, 100)); /* Draw outside that view. */
    CHECK(saturn_vdp1_write(&sprites, 0x05c0002c, 4, 0xffff0000, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00030, 4, 0xffff0001, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05c00040, 2, 0x8000, 100));
    CHECK(saturn_vdp1_write(&sprites, 0x05d00004, 2, 1, 100));
    CHECK(saturn_vdp1_advance(&sprites, 150, false) == SATURN_VDP1_DRAW_END);
    const unsigned side = (SATURN_WIDE_MAX_MARGIN - 1) * 2;
    const unsigned below = side + SATURN_VDP1_WIDE_WIDTH * 2;
    CHECK(offscreen[side] == 0 && offscreen[side + 1] == 0);
    CHECK(offscreen[below] == 0xfc && offscreen[below + 1] == 0);
    CHECK(test_wide_projected_quad() == 0);
    CHECK(test_indirect_count() == 0);

    saturn_vdp2_power_on(&video);
    CHECK(saturn_vdp2_write(&video, 0x05f80000, 2, 0x8000));
    CHECK(saturn_vdp2_write(&video, 0x05f80020, 2, 4));
    CHECK(saturn_vdp2_write(&video, 0x05f80022, 2, 1)); /* Disabled layer's mosaic does not affect NBG2. */
    CHECK(saturn_vdp2_write(&video, 0x05f80048, 2, 1));
    CHECK(saturn_vdp2_write(&video, 0x05f800fa, 2, 3));
    CHECK(saturn_vdp2_write(&video, 0x05e04000, 4, 0xc0020004)); /* Flipped two-word name. */
    CHECK(saturn_vdp2_write(&video, 0x05e0009f, 1, 5));
    CHECK(saturn_vdp2_write(&video, 0x05f0004a, 2, 0x03e0));
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0 && rgb[1] == 255 && rgb[2] == 0 && rgb[4] == 0);
    CHECK(saturn_vdp2_write(&video, 0x05f800fa, 2, 0));
    CHECK(saturn_vdp2_write(&video, 0x05f800ea, 2, 0x10)); /* NBG2 special priority per character. */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[1] == 0); /* Priority 0 with the name's special bit clear: transparent. */
    CHECK(saturn_vdp2_write(&video, 0x05e04000, 4, 0xe0020004)); /* The same name with its special bit (13). */
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0 && rgb[1] == 255 && rgb[2] == 0); /* Priority 1. */

    saturn_vdp2_power_on(&video);
    CHECK(saturn_vdp2_write(&video, 0x05f80000, 2, 0x8000));
    CHECK(saturn_vdp2_write(&video, 0x05f8000e, 2, 0x2000));
    CHECK(saturn_vdp2_write(&video, 0x05f80020, 2, 0x10));
    CHECK(saturn_vdp2_write(&video, 0x05f8002a, 2, 0x1000));
    CHECK(saturn_vdp2_write(&video, 0x05f80050, 2, 1));
    CHECK(saturn_vdp2_write(&video, 0x05f800bc, 4, 0x00004000));
    CHECK(saturn_vdp2_write(&video, 0x05f800fc, 2, 1));
    CHECK(saturn_vdp2_write(&video, 0x05e08000, 4, 0x10000)); /* Screen starts one pixel into the tile. */
    CHECK(saturn_vdp2_write(&video, 0x05e08010, 4, 0x10000));
    CHECK(saturn_vdp2_write(&video, 0x05e08014, 4, 0x10000));
    CHECK(saturn_vdp2_write(&video, 0x05e0801c, 4, 0x10000));
    CHECK(saturn_vdp2_write(&video, 0x05e0802c, 4, 0x10000));
    CHECK(saturn_vdp2_write(&video, 0x05e0804c, 4, 0x10000));
    CHECK(saturn_vdp2_write(&video, 0x05e08050, 4, 0x10000));
    CHECK(saturn_vdp2_write(&video, 0x05e04000, 4, 0x00100008));
    CHECK(saturn_vdp2_write(&video, 0x05e00101, 1, 1));
    CHECK(saturn_vdp2_write(&video, 0x05f00404, 4, 0x00332211));
    CHECK(saturn_vdp2_read(&video, 0x05f00404, 4, &value) && value == 0x00332211);
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0x11 && rgb[1] == 0x22 && rgb[2] == 0x33 && rgb[3] == 0);
    CHECK(saturn_vdp2_write(&video, 0x05f800b4, 2, 3)); /* Enable single-word coefficients. */
    CHECK(saturn_vdp2_write(&video, 0x05e08054, 4, 0x02000000));
    CHECK(saturn_vdp2_write(&video, 0x05e0805c, 4, 0x00010000));
    CHECK(saturn_vdp2_write(&video, 0x05e00400, 4, 0x04008000));
    CHECK(saturn_vdp2_write(&video, 0x05e00102, 1, 1));
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0x11 && rgb[3] == 0x11); /* Without a coefficient bank, both dots use the line coefficient. */
    CHECK(saturn_vdp2_write(&video, 0x05f8000e, 2, 0x2001));
    CHECK(saturn_vdp2_render(&video, sprites.framebuffer[sprites.draw_buffer], rgb, sizeof(rgb), &width, &height));
    CHECK(rgb[0] == 0x11 && rgb[3] == 0); /* With a coefficient bank, the second coefficient hides its dot. */

    SaturnSmpc smpc;
    saturn_smpc_power_on(&smpc);
    const SaturnDigitalPad pads[2] = {
        {.pressed = SATURN_PAD_START | SATURN_PAD_L, .connected = true}, {0}
    };
    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 1, 0));
    CHECK(saturn_smpc_write(&smpc, 0x00100003, 1, 8, 0));
    CHECK(saturn_smpc_write(&smpc, 0x00100005, 1, 0xf0, 0));
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x10, 0));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 26873) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_advance(&smpc, pads, true, 26874) == SATURN_SMPC_INTERRUPT);
    CHECK(saturn_smpc_read(&smpc, 0x00100061, 1, &value) && value == 0x60);
    CHECK(saturn_smpc_read(&smpc, 0x00100063, 1, &value) && value == 1);
    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 0x80, 26875));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 53748) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_advance(&smpc, pads, true, 53749) == SATURN_SMPC_INTERRUPT);
    CHECK(saturn_smpc_read(&smpc, 0x00100061, 1, &value) && value == 0xc0);
    CHECK(saturn_smpc_read(&smpc, 0x00100063, 1, &value) && value == 0);
    CHECK(saturn_smpc_read(&smpc, 0x00100021, 1, &value) && value == 0xf1);
    CHECK(saturn_smpc_read(&smpc, 0x00100023, 1, &value) && value == 0x02);
    CHECK(saturn_smpc_read(&smpc, 0x00100025, 1, &value) && value == 0xf7);
    CHECK(saturn_smpc_read(&smpc, 0x00100027, 1, &value) && value == 0xf7);
    CHECK(saturn_smpc_read(&smpc, 0x00100029, 1, &value) && value == 0xf0);

    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 0xa5, 54000));
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x17, 54000));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 55074) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_read(&smpc, 0x00100063, 1, &value) && value == 1);
    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 0x5a, 55074));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 55075) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_read(&smpc, 0x0010005f, 1, &value) && value == 0x17);
    const uint8_t leap_day_eve[] = {0x20, 0x24, 0x32, 0x28, 0x23, 0x59, 0x59};
    for (unsigned i = 0; i < sizeof(leap_day_eve); ++i)
        CHECK(saturn_smpc_write(&smpc, 0x00100001 + 2 * i, 1, leap_day_eve[i], 56000));
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x16, 56000));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 57882) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_write(&smpc, 0x00100001, 1, 1, 27000000));
    CHECK(saturn_smpc_write(&smpc, 0x00100003, 1, 0, 27000000));
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x10, 27000000));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 27026874) == SATURN_SMPC_INTERRUPT);
    CHECK(saturn_smpc_read(&smpc, 0x00100021, 1, &value) && value == 0xc0);
    CHECK(saturn_smpc_read(&smpc, 0x00100027, 1, &value) && value == 0x42);
    CHECK(saturn_smpc_read(&smpc, 0x00100029, 1, &value) && value == 0x29);
    CHECK(saturn_smpc_read(&smpc, 0x0010002f, 1, &value) && value == 0);
    CHECK(saturn_smpc_read(&smpc, 0x00100039, 1, &value) && value == 0xa5);
    CHECK(saturn_smpc_write(&smpc, 0x00100003, 1, 8, 28000000));
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x10, 28000000));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 28026874) == SATURN_SMPC_INTERRUPT);
    CHECK(saturn_smpc_write(&smpc, 0x0010001f, 1, 0x19, 28028000));
    CHECK(saturn_smpc_advance(&smpc, pads, true, 28029000) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_read(&smpc, 0x0010005f, 1, &value) && value == 0x10);
    saturn_smpc_vblank_in(&smpc, 28030000);
    CHECK(saturn_smpc_read(&smpc, 0x00100061, 1, &value) && value == 0x40);
    CHECK(saturn_smpc_advance(&smpc, pads, true, 28030807) == SATURN_SMPC_NONE);
    CHECK(saturn_smpc_read(&smpc, 0x0010005f, 1, &value) && value == 0x19);
    CHECK(saturn_smpc_read(&smpc, 0x00100063, 1, &value) && value == 0);

    static SaturnCdBlock cd;
    saturn_cd_reset(&cd, NULL);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && value == 0x0043);
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 20));
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && !(value & 1));
    saturn_cd_advance(&cd, 531);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && value == 0x0043);
    saturn_cd_advance(&cd, 532);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && (value >> 8) == 7);
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && (value & 1));
    CHECK(saturn_cd_write(&cd, 0x05890008, 2, 0xfdff, 532));
    CHECK(saturn_cd_write(&cd, 0x05890018, 2, 0x7500, 532));
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 532));
    saturn_cd_advance(&cd, 1043);
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && !(value & 0x201));
    saturn_cd_advance(&cd, 1044);
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && (value & 0x201) == 0x201);

    unsigned disc_reads = 0;
    const SaturnDiscSource source = {
        .layout = {.track_count = 2, .start_fad = {150, 7195}, .leadout_fad = 10586, .data_track = {true, false}},
        .read_sector = cd_fixture_read, .user = &disc_reads
    };
    saturn_cd_reset(&cd, &source);
    CHECK(saturn_cd_write(&cd, 0x05890018, 2, 0x0200, 0));
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 0));
    saturn_cd_advance(&cd, 512);
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 204);
    CHECK(saturn_cd_read(&cd, 0x05898000, 2, &value) && value == 0x4100);
    CHECK(saturn_cd_read(&cd, 0x05818000, 2, &value) && value == 0x0096);
    CHECK(saturn_cd_read(&cd, 0x05818000, 4, &value) && value == (0x01000000 | 7195u));
    CHECK(saturn_cd_write(&cd, 0x05890018, 2, 0x0600, 600));
    CHECK(saturn_cd_write(&cd, 0x05890024, 2, 0, 600));
    saturn_cd_advance(&cd, 1112);
    CHECK(saturn_cd_read(&cd, 0x05890018, 2, &value) && value == 0x0100);
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 4);
    CHECK(saturn_cd_read(&cd, 0x05890020, 2, &value) && value == 0);
    CHECK(!saturn_cd_read(&cd, 0x05818000, 4, &value));
    CHECK(cd_command(&cd, 2000, 0x0300, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x05890020, 2, &value) && value == 0x0100);
    CHECK(saturn_cd_read(&cd, 0x05890024, 2, &value) && value == 10586);
    CHECK(cd_command(&cd, 3000, 0xe000, 0, 0, 0));
    CHECK(disc_reads == 0);
    saturn_cd_advance(&cd, 1854000);
    CHECK(disc_reads == 1);
    CHECK(cd_command(&cd, 1855000, 0xe100, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 4);
    CHECK(cd_command(&cd, 1856000, 0x48fc, 0, 0, 0));
    CHECK(cd_command(&cd, 1857000, 0x3000, 0, 0, 0));
    CHECK(cd_command(&cd, 1858000, 0x1080, 151, 0x0080, 1));
    CHECK(cd_command(&cd, 1859000, 0x5100, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x05890024, 2, &value) && value == 0);
    saturn_cd_advance(&cd, 2389000);
    CHECK(disc_reads == 2);
    CHECK(cd_command(&cd, 2390000, 0x5100, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x05890024, 2, &value) && value == 1);
    CHECK(saturn_cd_write(&cd, 0x05890008, 2, 0xffbf, 2390000));
    CHECK(cd_command(&cd, 2390600, 0x5200, 0xffff, 0, 0xffff));
    CHECK(saturn_cd_read(&cd, 0x05890008, 2, &value) && (value & 0x0040));
    CHECK(cd_command(&cd, 2391200, 0x5300, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 1024);
    CHECK(cd_command(&cd, 2391800, 0x6300, 0, 0, 1));
    CHECK(saturn_cd_read(&cd, 0x05818000, 4, &value) && value == 0x1234abcd);
    CHECK(cd_command(&cd, 2392000, 0x0600, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x0589001c, 2, &value) && value == 2);
    CHECK(cd_command(&cd, 2393000, 0x5100, 0, 0, 0));
    CHECK(saturn_cd_read(&cd, 0x05890024, 2, &value) && value == 0);
    CHECK(cd_command(&cd, 2394000, 0x1080, 7195, 0x0080, 1));
    saturn_cd_advance(&cd, 2925000);
    int16_t stereo[2];
    saturn_cd_audio_sample(&cd, stereo);
    CHECK(disc_reads == 3 && stereo[0] == 0x1234 && stereo[1] == -21555);

    static SaturnScsp sound;
    static const M68kStepEntry sound_entry[] = {
        {.pc = 0x1000, .words = {0x31fc, 0xcafe, 0x0700},
         .word_count = 3, .cycles = 16, .execute = sound_store}
    };
    static const M68kStepModule sound_program = {
        .name = "sound", .image_size = 0x1006, .entries = sound_entry, .count = 1
    };
    saturn_scsp_power_on(&sound, &sound_program);
    CHECK(saturn_scsp_write(&sound, 0x05b00401, 1, 0xf));
    CHECK(saturn_scsp_write(&sound, 0x05b00400, 1, 2));
    CHECK(saturn_scsp_read(&sound, 0x05b00400, 2, &value) && value == 0x020f);
    CHECK(saturn_scsp_write(&sound, 0x05b00700, 4, 0xc1231234));
    CHECK(saturn_scsp_read(&sound, 0x05b00700, 4, &value) && value == 0xc1201230);
    CHECK(saturn_scsp_write(&sound, 0x05b00780, 2, 0x1234));
    CHECK(saturn_scsp_write(&sound, 0x05b007c0, 2, 0x5678));
    CHECK(saturn_scsp_read(&sound, 0x05b007c0, 2, &value) && value == 0x1234);
    CHECK(saturn_scsp_write(&sound, 0x05b0042a, 2, 0x0040));
    CHECK(saturn_scsp_write(&sound, 0x05b00418, 2, 0x01fe)); /* Two samples to reach 0xff. */
    CHECK(saturn_scsp_advance(&sound, 610) == M68K_STEP_OK && !saturn_scsp_main_irq(&sound));
    CHECK(saturn_scsp_advance(&sound, 700) == M68K_STEP_OK && !saturn_scsp_main_irq(&sound));
    CHECK(saturn_scsp_read(&sound, 0x05b00420, 2, &value) && value == 0x0400);
    CHECK(saturn_scsp_advance(&sound, 1220) == M68K_STEP_OK && saturn_scsp_main_irq(&sound));
    CHECK(saturn_scsp_read(&sound, 0x05b00420, 2, &value) && value == 0x0440);
    CHECK(saturn_scsp_write(&sound, 0x05b0042f, 1, 0x40) && !saturn_scsp_main_irq(&sound));
    CHECK(saturn_scsp_read(&sound, 0x05b00420, 2, &value) && value == 0x0440);
    CHECK(saturn_scsp_write(&sound, 0x05a00000, 4, 0xa000));
    CHECK(saturn_scsp_write(&sound, 0x05a00004, 4, 0x1000));
    CHECK(saturn_scsp_write(&sound, 0x05a01000, 4, 0x31fccafe));
    CHECK(saturn_scsp_write(&sound, 0x05a01004, 2, 0x0700));
    CHECK(saturn_scsp_write(&sound, 0x05a01006, 2, 0x702a)); /* Uncataloged MOVEQ and STOP. */
    CHECK(saturn_scsp_write(&sound, 0x05a01008, 2, 0x4e72));
    CHECK(saturn_scsp_write(&sound, 0x05a0100a, 2, 0x2700));
    CHECK(saturn_scsp_advance(&sound, 1300) == M68K_STEP_OK && sound.cpu.state.instructions == 0);
    saturn_scsp_run_cpu(&sound, true, 1300);
    CHECK(sound.cpu.state.regs.PC == 0x1000 && sound.cpu.state.regs.A[7] == 0xa000);
    CHECK(saturn_scsp_advance(&sound, 1300) == M68K_STEP_OK && sound.cpu.state.instructions == 0);
#ifdef SATURNLLR_M68K_FALLBACK
    CHECK(saturn_scsp_advance(&sound, 1500) == M68K_STEP_OK && sound.cpu.state.stopped);
    CHECK(sound.cpu.state.regs.D[0] == 42 && sound.cpu_interpreted_steps == 2);
#else
    CHECK(saturn_scsp_advance(&sound, 1500) == M68K_STEP_MISS && sound.cpu.state.instructions == 1);
    CHECK(sound.cpu_interpreted_steps == 0);
#endif
    CHECK(sound.cpu_native_steps == 1);
    CHECK(saturn_scsp_read(&sound, 0x05a00700, 2, &value) && value == 0xcafe);
    saturn_scsp_run_cpu(&sound, false, 1500);
    CHECK(saturn_scsp_write(&sound, 0x05a01004, 2, 0x0702));
    saturn_scsp_run_cpu(&sound, true, 1700);
#ifdef SATURNLLR_M68K_FALLBACK
    CHECK(saturn_scsp_advance(&sound, 2000) == M68K_STEP_OK && sound.cpu.state.stopped);
    CHECK(sound.cpu_interpreted_steps == 5);
    CHECK(saturn_scsp_read(&sound, 0x05a00702, 2, &value) && value == 0xcafe);
#else
    CHECK(saturn_scsp_advance(&sound, 2000) == M68K_STEP_MISS && sound.cpu.state.instructions == 0);
    CHECK(saturn_scsp_read(&sound, 0x05a00702, 2, &value) && value == 0);
#endif
    CHECK(sound.cpu_native_steps == 1);

    saturn_scsp_power_on(&sound, NULL);
    AudioSample output = {0};
    sound.audio_sink = sound_sample;
    sound.audio_user = &output;
    CHECK(saturn_scsp_write(&sound, 0x05b00400, 2, 0x020f));
    CHECK(saturn_scsp_write(&sound, 0x05a02000, 4, 0x4000c000));
    CHECK(saturn_scsp_write(&sound, 0x05b00002, 2, 0x2000));
    CHECK(saturn_scsp_write(&sound, 0x05b00006, 2, 4));
    CHECK(saturn_scsp_write(&sound, 0x05b0000c, 2, 0x0100));
    CHECK(saturn_scsp_write(&sound, 0x05b00016, 2, 0xe000));
    CHECK(saturn_scsp_write(&sound, 0x05b00000, 2, 0x1810));
    CHECK(saturn_scsp_advance(&sound, 611) == M68K_STEP_OK);
    CHECK(output.left == 0x4000 && output.right == 0x4000);
    CHECK(saturn_scsp_advance(&sound, 1830) == M68K_STEP_OK);
    CHECK(output.left == -0x4000 && output.right == -0x4000 && sound.audible_samples == 2);
    CHECK(saturn_scsp_advance(&sound, 3050) == M68K_STEP_OK);
    CHECK(output.left == 0 && output.right == 0 && sound.voices[0].stage == SATURN_VOICE_OFF);

    saturn_scsp_power_on(&sound, NULL);
    static const SaturnScspDspEntry dsp_entries[] = {
        {UINT64_C(0x0000000010000000), dsp_output},
        {UINT64_C(0x0000a00000020000), dsp_multiply}
    };
    static const SaturnScspDspCatalog dsp_program = {dsp_entries, 2};
    CHECK(saturn_scsp_dsp_catalog_valid(&dsp_program));
    sound.dsp_catalog = &dsp_program;
    sound.audio_sink = sound_sample;
    sound.audio_user = &output;
    CHECK(saturn_scsp_write(&sound, 0x05b00400, 2, 0x020f));
    CHECK(saturn_scsp_write(&sound, 0x05b00016, 2, 0x00e0)); /* Only the effect output is enabled. */
    CHECK(saturn_scsp_write(&sound, 0x05b00700, 2, 0x4000));
    CHECK(saturn_scsp_write(&sound, 0x05b00e00, 4, 0x00120000));
    CHECK(saturn_scsp_write(&sound, 0x05b00800, 4, 0x0000a000));
    CHECK(saturn_scsp_write(&sound, 0x05b00804, 4, 0x00020000));
    CHECK(saturn_scsp_write(&sound, 0x05b0080c, 4, 0x10000000));
    CHECK(saturn_scsp_advance(&sound, 611) == M68K_STEP_OK);
    CHECK(saturn_scsp_read(&sound, 0x05b00ec0, 2, &value) && value == 0x0900);
    CHECK(output.left == 0x0900 && output.right == 0x0900);
    CHECK(test_lfo_noise() == 0);
    CHECK(test_noise_source() == 0);
    CHECK(test_loop_programming() == 0);
    CHECK(test_dmac_completion(0, 0) == 0);
    CHECK(test_dmac_completion(0x10000000, 0x38000000) == 0);
#if SATURNLLR_DEBUG_RINGS
    CHECK(test_code_images() == 0);
    CHECK(test_code_stores() == 0);
    CHECK(test_code_window() == 0);
#endif
    CHECK(test_dmac_bus_error() == 0);
    CHECK(test_address_mirrors() == 0);
    CHECK(test_mirror_cache() == 0);
    CHECK(test_unmapped_areas() == 0);
    CHECK(test_title_ram() == 0);
    CHECK(test_manual_dma_starts_one_level() == 0);
    CHECK(test_machine_word_lanes() == 0);
    CHECK(test_scu_dma_holds_bus() == 0);
    CHECK(test_scu_copies_in_a_row() == 0);
    CHECK(test_scu_other_level_does_not_wait() == 0);
    return 0;
}
