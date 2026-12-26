#include "saturnllr/added_drawing.h"
#include "saturnllr/machine.h"
#include "saturnllr/mods.h"
#include "saturn_wide_title.h"
#include "wide_code.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "video_gpu.h"
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "%d: " #test "\n", __LINE__); return 1; } } while (0)

enum { STACK = 0x06002000, ARGUMENTS = 0x06000100, OBJECT = 0x06000600, SCENE = 0x06000700 };
extern const Sh2FunctionCode wide_code_image;

static void put_word(uint8_t *bytes, uint16_t word)
{
    bytes[0] = (uint8_t)(word >> 8);
    bytes[1] = (uint8_t)word;
}

static bool poke(SaturnMachine *machine, uint32_t address, uint32_t value, unsigned size)
{
    uint8_t bytes[4] = {(uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8), (uint8_t)value};
    return saturn_machine_mod_write(machine, address, bytes + 4 - size, size);
}

#ifdef SATURNLLR_GPU_VIDEO
static void reset_screen(void *user)
{
    (void)user;
}

static bool erase_screen(void *user, const SaturnVdp1 *video, unsigned buffer, const SaturnVdp1Erase *area)
{
    (void)user;(void)video;(void)buffer;(void)area;
    return true;
}
#endif

/* Calls the entry for ever with r1, r2, r3, r5 and r7 from ARGUMENTS. */
static SaturnMachine *create(bool compiled, uint32_t entry)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const uint16_t start[] = {
        0xde07,                                         // mov.l ARGUMENTS,r14
        0x61e2, 0x52e1, 0x53e2, 0x55e3, 0x57e4,         // mov.l @(n,r14) to r1, r2, r3, r5 and r7
        0xd005, 0x400b, 0x0009, 0xaff5, 0x0009, 0x0009  // mov.l entry,r0; jsr @r0; nop; bra start; nop
    };
    memset(bios, 0, sizeof(bios));
    put_word(bios, 0x2000);
    put_word(bios + 2, 0x0010);
    put_word(bios + 4, STACK >> 16);
    put_word(bios + 6, STACK & 0xffff);
    for (unsigned i = 0; i < sizeof(start) / sizeof(*start); ++i)
        put_word(bios + 0x10 + 2 * i, start[i]);
    put_word(bios + 0x30, ARGUMENTS >> 16);
    put_word(bios + 0x32, ARGUMENTS & 0xffff);
    put_word(bios + 0x34, (uint16_t)(entry >> 16));
    put_word(bios + 0x36, (uint16_t)entry);
    static const Sh2FunctionCode *const code[] = {&wide_code_image};
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), NULL, NULL, 0);
#ifdef SATURNLLR_GPU_VIDEO
    static const SaturnGpuVideoOps screen = {.reset = reset_screen, .erase = erase_screen};
    if (machine)
        saturn_machine_set_gpu_video(machine, &screen, NULL);
#endif
    if (!machine || (compiled && !saturn_machine_set_function_code(machine, code, 1)) ||
        saturn_machine_power_on(machine) != SH2_STEP_OK || !saturn_machine_mod_begin(machine))
        return NULL;
    bool ok = true;
    for (unsigned i = 0; i < sizeof(wide_code) / sizeof(*wide_code); ++i)
        ok &= poke(machine, WIDE_CODE + 2 * i, wide_code[i], 2);
    saturn_machine_mod_finish(machine, true);
    return ok ? machine : NULL;
}

/* Let the next vertical blank choose the scene and the code run with these arguments. Its results stay in the registers. */
static bool run(SaturnMachine *machine, unsigned scene, int x, int right, int object, int position)
{
    if (!saturn_machine_mod_begin(machine))
        return false;
    const uint32_t arguments[] = {(uint32_t)x, (uint32_t)right, (uint32_t)right, OBJECT, (uint32_t)position};
    bool ok = poke(machine, SCENE, scene, 1) && poke(machine, SCENE + 2, 0x8123, 2) &&
              poke(machine, OBJECT + 4, 0x06020000u + object, 4);
    for (unsigned i = 0; i < 5; ++i)
        ok &= poke(machine, ARGUMENTS + 4 * i, arguments[i], 4);
    saturn_machine_mod_finish(machine, true);
    for (unsigned i = 0; ok && i < 2; ++i)
        ok = saturn_machine_run_frame(machine) == SH2_STEP_OK;
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    for (unsigned i = 0; ok && i < 1000; ++i) // Leave the code, but not so far that the next call has taken r0.
        if (master->pc - 0x20000010 < 14 || master->pc - 0x20000022 < 4)
            return true;
        else
            ok = saturn_machine_step(machine) == SH2_STEP_OK;
    return false;
}

/* The title's own function at the load by GBR. */
uint32_t wide_test_call(SaturnMachine *machine, unsigned margin, uint32_t held, uint32_t value)
{
    const uint8_t *first = saturn_machine_work_ram(machine, SCENE, 1);
    return first && !saturn_machine_work_ram(machine, SCENE, 1 << 20) && held == ARGUMENTS ? value + *first * 0x10000u + margin : 0;
}

static bool called(SaturnMachine *machine, uint32_t value)
{
    const uint8_t *at = saturn_machine_work_ram(machine, ARGUMENTS + 36, 4);
    return at && ((uint32_t)at[0] << 24 | at[1] << 16 | at[2] << 8 | at[3]) == value;
}

/* What the code stores behind its arguments: the high word of x, what it wakes as minus right and as right, and right
 * as a slope that grows by 40 percent more. */
static bool stored(const SaturnMachine *machine, uint32_t high, int32_t below, int32_t above, uint32_t slope)
{
    size_t size;
    const uint8_t *at = saturn_machine_high_ram(machine, &size) + (ARGUMENTS & 0xfffff) + 20;
    const uint32_t wanted[] = {high, (uint32_t)below, (uint32_t)above, slope};
    bool same = true;
    for (unsigned i = 0; i < 16; ++i)
        same &= at[i] == (uint8_t)(wanted[i / 4] >> (24 - 8 * (i % 4)));
    return same;
}

static bool patch(SaturnMachine *machine, uint32_t word)
{
    if (!saturn_machine_mod_begin(machine))
        return false;
    const bool ok = poke(machine, WIDE_PATCHED, word, 2);
    saturn_machine_mod_finish(machine, true);
    return ok;
}

static uint64_t instructions(const SaturnMachine *machine)
{
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    return stats.native_steps + stats.interpreted_steps;
}

/* Those of three pictures. */
static uint64_t work(SaturnMachine *machine)
{
    const uint64_t before = instructions(machine);
    for (unsigned i = 0; i < 3; ++i)
        if (saturn_machine_run_frame(machine) != SH2_STEP_OK)
            return 0;
    return instructions(machine) - before;
}

/* The sites do the same in compiled code and in code that the interpreter runs. */
static int widen(bool compiled)
{
    SaturnMachine *machine = create(compiled, WIDE_CODE);
    CHECK(machine);
    const Sh2State *cpu = saturn_machine_cpu_state(machine, SATURN_MASTER);
    saturn_machine_set_video_target(machine, 1920, 1080);
    unsigned native;

    /* Without scenes nothing is wide while RBG0 is off. */
    CHECK(run(machine, 1, 330, 320, 1, 24) && saturn_machine_wide_margin(machine, &native) == 0 && native == 320);
    CHECK(cpu->r[8] == 1 && cpu->r[9] == 0 && cpu->r[10] == 1 && cpu->r[0] == 1);
    CHECK(cpu->r[11] == 0x16000 && cpu->r[12] == 0x11e39 && cpu->r[13] == 0x15f && cpu->r[6] == 24);
    CHECK(run(machine, 1, -5, 320, 1, 24) && stored(machine, 0xffff, -320, 320, 320));
    CHECK(called(machine, STACK));

    saturn_machine_set_wide_title(machine, &saturn_wide_title);
    CHECK(run(machine, 1, 330, 320, 1, 24) && !strcmp(saturn_machine_wide_scene(machine), "stage"));
    const int margin = (int)saturn_machine_wide_margin(machine, &native);
    CHECK(margin == 53 && saturn_machine_wide_side_layers(machine, 0x1f) == 0x1040217);
    CHECK(cpu->r[8] == 0 && cpu->r[9] == 1 && cpu->r[10] == 1 && cpu->r[0] == 1);
    const double wider = (320 + 2 * margin) / 320.0;
    CHECK(cpu->r[11] == (uint32_t)(0x16000 * wider));
    CHECK(fabs(cpu->r[12] - 0x11e39 * sqrt((1 + 0.5625 * wider * wider) / 1.5625)) <= 1);
    CHECK(cpu->r[13] == 0x15fu + (unsigned)margin && cpu->r[6] == (uint32_t)(24 - margin));
    CHECK(called(machine, STACK + 0x10000 + (unsigned)margin));

    /* A sign for the high word of a position left of the picture. Whatever is near wakes further off: 468 with its
     * 10 percent, or as far as the title allows. A distance that is there already stays. */
    CHECK(run(machine, 1, -5, 320, 1, 24) && stored(machine, UINT32_MAX, -468, 400, 468));
    CHECK(run(machine, 1, 0x7fff0000, 500, 1, 24) && stored(machine, 0x7fff, -731, 500, 731));

    /* Exactly at each side: the right one is the first dot outside, the left one the last inside. */
    CHECK(run(machine, 3, 320 + margin, 320, 2, 300) && cpu->r[8] == 1 && cpu->r[9] == 0 && cpu->r[6] == (uint32_t)(300 + margin));
    CHECK(run(machine, 1, 319 + margin, 320, 3, 160) && cpu->r[8] == 0 && cpu->r[9] == 1 && cpu->r[6] == 160);
    CHECK(run(machine, 1, -margin, 320, 9, 160) && cpu->r[10] == 1 && cpu->r[0] == 0 && cpu->r[6] == 160);
    CHECK(run(machine, 1, -margin - 1, 320, 9, 160) && cpu->r[10] == 0 && cpu->r[0] == 0);

    /* The game's own patch of an instruction is respected, however often it comes and goes. */
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(run(machine, 1, 100, 320, 1, 24) && cpu->r[4] == 24u + (unsigned)margin);
        CHECK(patch(machine, WIDE_PATCH) && run(machine, 1, 100, 320, 1, 24) && cpu->r[4] == 100);
        CHECK(patch(machine, 0x6473));
    }

    /* A faster SH-2 does more in the same time, and only while the picture is wide. */
    uint64_t once = work(machine);
    saturn_machine_set_speed(machine, 4);
    CHECK(once && run(machine, 1, 100, 320, 1, 24) && llabs((long long)(work(machine) - 4 * once)) < (long long)once / 50);
    CHECK(run(machine, 2, 100, 320, 1, 24) && llabs((long long)(work(machine) - once)) < (long long)once / 50);
    saturn_machine_set_speed(machine, 1);

    /* One instruction is not the one the title expects, and one object has no side. */
    SaturnWideReport report;
    saturn_machine_wide_report(machine, &report);
    CHECK((compiled ? report.sites_reached : report.sites_interpreted) == 15 && report.sites_refused == 1);
    CHECK((compiled ? report.sites_interpreted : report.sites_reached) == 0);
    CHECK(report.unknown_keys == 1 && report.keys[0] == 0x06020009);

    /* The game's lists are watched at any width: one counts its free entries, the other fills up to an address. */
    CHECK(report.rooms == 2 && report.room[0].pc == WIDE_CODE + 0x1c && report.room[0].lowest == 319 && !report.room[0].dropped);
    CHECK(report.room[1].pc == WIDE_CODE + 0x1e && report.room[1].lowest == 2 && !report.room[1].dropped);
    CHECK(run(machine, 2, 0, 1, 1, 24));
    saturn_machine_wide_report(machine, &report);
    CHECK(report.rooms == 2 && report.room[0].lowest == 0 && report.room[0].dropped && report.room[0].field);

    /* A scene that is not wide, a scene that is none, and a window of the console's own shape. */
    CHECK(run(machine, 2, 330, 320, 1, 24) && !strcmp(saturn_machine_wide_scene(machine), "menu"));
    CHECK(saturn_machine_wide_margin(machine, &native) == 0 && cpu->r[8] == 1 && cpu->r[11] == 0x16000 && cpu->r[6] == 24);
    CHECK(called(machine, STACK + 0x20000));
    CHECK(run(machine, 4, 330, 320, 1, 24) && !saturn_machine_wide_scene(machine) && cpu->r[8] == 1);
    CHECK(run(machine, 4, -5, 320, 1, 24) && stored(machine, 0xffff, -468, 400, 320)); /* The list grows in every scene. */
    CHECK(saturn_machine_wide_side_layers(machine, 0x1f) == 0x1f);
    saturn_machine_set_video_target(machine, 640, 480);
    CHECK(run(machine, 1, 330, 320, 1, 24) && cpu->r[8] == 1 && cpu->r[12] == 0x11e39 && cpu->r[13] == 0x15f && cpu->r[6] == 24);
    CHECK(run(machine, 1, -5, 320, 1, 24) && stored(machine, 0xffff, -320, 320, 320));
    saturn_machine_destroy(machine);
    return 0;
}

static uint32_t looks_so_far(SaturnMachine *machine)
{
    const uint8_t *at = saturn_machine_work_ram(machine, ARGUMENTS + 20, 4);
    return at ? (uint32_t)at[0] << 24 | (uint32_t)at[1] << 16 | (uint32_t)at[2] << 8 | at[3] : 0;
}

/* A game that asks a device and waits for it is told when the answer is there, not when its slice would have ended,
 * which is some twenty times as long. Whatever its speed: a faster SH-2 only asks more often meanwhile. And it waits in one
 * turn: the slice goes on until the answer, not until the SH-2 has done as many clocks of its own. */
static int wait_for_answers(bool compiled)
{
    enum { QUESTIONS = 100, SMPC_ENABLE_RESET = 0x19, SMPC_CLOCKS = 807, CLOCKS = 4, FEW = 1000, MOST = 100000 }; /* CLOCKS: the least for one look. */
    unsigned turns[4] = {0};
    for (unsigned speed = 1; speed < 4; ++speed) {
        SaturnMachine *machine = create(compiled, WIDE_ASK);
        CHECK(machine);
        saturn_machine_set_video_target(machine, 1920, 1080);
        saturn_machine_set_wide_title(machine, &saturn_wide_title);
        saturn_machine_set_speed(machine, speed);
        static const uint32_t arguments[] = {0x20100063, 0x2010001f, 0, 0, SMPC_ENABLE_RESET};
        CHECK(saturn_machine_mod_begin(machine));
        bool ok = poke(machine, SCENE, 1, 1) && poke(machine, SCENE + 2, 0x8123, 2) && poke(machine, ARGUMENTS + 20, 0, 4);
        for (unsigned i = 0; i < 5; ++i)
            ok &= poke(machine, ARGUMENTS + 4 * i, i == 2 ? 1 : arguments[i], 4);
        saturn_machine_mod_finish(machine, true);
        CHECK(ok);
        for (unsigned i = 0; i < 3; ++i) /* The scene, and its speed. */
            CHECK(saturn_machine_run_frame(machine) == SH2_STEP_OK);
        CHECK(saturn_machine_mod_begin(machine) && poke(machine, ARGUMENTS + 8, QUESTIONS, 4) && poke(machine, ARGUMENTS + 20, 0, 4));
        saturn_machine_mod_finish(machine, true);
        while (looks_so_far(machine) <= FEW * speed && turns[speed] < MOST) {
            CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
            ++turns[speed];
        }
        const uint32_t looks = looks_so_far(machine);
        printf("%s, speed %u: %u looks and %u turns for %u answers\n", compiled ? "compiled" : "interpreted", speed, (unsigned)looks,
               turns[speed], QUESTIONS);
        CHECK(looks > FEW * speed && looks <= QUESTIONS * speed * SMPC_CLOCKS / CLOCKS);
        CHECK(turns[speed] <= turns[1] + turns[1] / 10);
        saturn_machine_destroy(machine);
    }
    return 0;
}

int main(void)
{
    return wait_for_answers(true) || wait_for_answers(false) || widen(true) || widen(false);
}
