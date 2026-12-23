#include "saturnllr/machine.h"
#include "function_images.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { fputs(#test "\n", stderr); return 1; } } while (0)

enum { SELF_WRITER = 0x06010000, LEAF = 0x06010100, JUMPER = 0x06010200, FIRST_CALL = 0x30, CALLS = 40, LITERALS = 0x100 };

static void put_word(uint8_t *bytes, uint16_t word)
{
    bytes[0] = (uint8_t)(word >> 8);
    bytes[1] = (uint8_t)word;
}

static void put_long(uint8_t *bytes, uint32_t value)
{
    put_word(bytes, (uint16_t)(value >> 16));
    put_word(bytes + 2, (uint16_t)value);
}

/* mov.w r2,@r3; rts; nop. The store reaches the module's own guarded word, so
   the machine must defer it and hand the unretired instruction over. */
static Sh2FunctionResult self_writer(Sh2FunctionContext *context)
{
    uint32_t value = context->registers.r[2] & 0xffff;
    context->pc = SELF_WRITER;
    if (!context->memory(context->user, context->registers.r[3], 2, true, &value))
        return SH2_FUNCTION_FAULT;
    context->pending_instructions += 3;
    context->pc = context->registers.pr;
    return SH2_FUNCTION_RETURNED;
}

/* rts; nop. */
static Sh2FunctionResult leaf(Sh2FunctionContext *context)
{
    context->pending_instructions += 2;
    context->pending_cost += 3;
    context->pc = context->registers.pr;
    return SH2_FUNCTION_RETURNED;
}

/* jmp @r7; nop, to code no module provides. */
static Sh2FunctionResult jumper(Sh2FunctionContext *context)
{
    context->pending_instructions += 2;
    context->pc = JUMPER;
    context->unbound_target = context->registers.r[7];
    context->has_unbound_target = true;
    return SH2_FUNCTION_FAULT;
}

static const Sh2Function self_writer_index[] = {self_writer}, leaf_index[] = {leaf}, jumper_index[] = {jumper};
static const Sh2FunctionCodeRange self_writer_code = {0, 8}, short_code = {0, 4};
static Sh2FunctionCode self_writer_module = {
    .base = SELF_WRITER, .size = 8, .alias_mask = 0x20000000, .first_entry = SELF_WRITER,
    .index_words = 1, .index = self_writer_index, .code = &self_writer_code, .code_count = 1
};
static Sh2FunctionCode leaf_module = {
    .base = LEAF, .size = 4, .alias_mask = 0x20000000, .first_entry = LEAF,
    .index_words = 1, .index = leaf_index, .code = &short_code, .code_count = 1
};
static Sh2FunctionCode jumper_module = {
    .base = JUMPER, .size = 4, .alias_mask = 0x20000000, .first_entry = JUMPER,
    .index_words = 1, .index = jumper_index, .code = &short_code, .code_count = 1
};
static const Sh2FunctionCode *const modules[] = {&self_writer_module, &leaf_module, &jumper_module};

static int module_writes(void)
{
    static uint8_t ram[SATURN_FUNCTION_WRAM_BYTES];
    static const Sh2FunctionCodeRange split[] = {{0, 2}, {6, 2}};
    Sh2FunctionCode first = self_writer_module, second = self_writer_module;
    first.code = split;
    first.code_count = 2;
    second.first_entry = SELF_WRITER + 2;
    first.code_hash = sh2_function_code_hash(&first, ram + 0x10000);
    second.code_hash = sh2_function_code_hash(&second, ram + 0x10000);
    const Sh2FunctionCode *const overlapping[] = {&first, &second};
    static SaturnFunctionImages images;
    CHECK(saturn_function_images_set(&images, overlapping, 2));
    bool mismatch;
    CHECK(saturn_function_images_bind(&images, SELF_WRITER, NULL, ram, ram, &mismatch));
    CHECK(saturn_function_images_bind(&images, SELF_WRITER + 2, NULL, ram, ram, &mismatch));

    // Only the second module guards the middle words.
    SaturnNativeWrite write = {.address = SELF_WRITER + 2, .bytes = 4, .writer = SATURN_WRITER_SCU_DMA, .first_field = 7};
    CHECK(saturn_function_images_invalidate(&images, 1, 0x10002, 4, &write));
    CHECK(images.writes[0].hits == 0 && images.writes[1].hits == 1);
    // The invalidated module owns nothing until it binds again.
    CHECK(!saturn_function_images_invalidate(&images, 1, 0x10002, 4, &write));
    CHECK(saturn_function_images_bind(&images, SELF_WRITER + 2, NULL, ram, ram, &mismatch));

    // One store can hit both. The first write stays on the row and a reset keeps it.
    write = (SaturnNativeWrite){.address = SELF_WRITER + 6, .bytes = 2, .writer = SATURN_WRITER_SLAVE,
                                .pc = 0x06001234, .pc_state = SATURN_WRITER_PC_KNOWN, .first_field = 9};
    CHECK(saturn_function_images_invalidate(&images, 1, 0x10006, 2, &write));
    saturn_function_images_reset(&images);
    CHECK(images.writes[0].hits == 1 && images.writes[0].address == SELF_WRITER + 6 &&
          images.writes[0].writer == SATURN_WRITER_SLAVE && images.writes[0].pc == 0x06001234 &&
          images.writes[0].first_field == 9);
    CHECK(images.writes[1].hits == 2 && images.writes[1].address == SELF_WRITER + 2 &&
          images.writes[1].writer == SATURN_WRITER_SCU_DMA && images.writes[1].pc_state == SATURN_WRITER_PC_NONE &&
          images.writes[1].first_field == 7);
    free(images.binding);
    free(images.writes);
    return 0;
}

static int fallback_accounting(void)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const uint16_t setup[] = {
        0xd13b,         // mov.l literal 0,r1: self writer
        0xd03c,         // mov.l literal 1,r0
        0x2102,         // mov.l r0,@r1
        0xd03c,         // mov.l literal 2,r0
        0x1101,         // mov.l r0,@(4,r1)
        0xd43d,         // mov.l literal 4,r4: leaf
        0xd03d,         // mov.l literal 5,r0
        0x2402,         // mov.l r0,@r4
        0xd63d,         // mov.l literal 6,r6: jumper
        0xd03e,         // mov.l literal 7,r0
        0x2602,         // mov.l r0,@r6
        0xd73e,         // mov.l literal 8,r7: its target
        0xd338,         // mov.l literal 3,r3: the self writer's last word
        0xe234,         // mov #0x34,r2
        0x410b, 0x0009  // jsr @r1; nop
    };
    enum { END = FIRST_CALL + 4 * CALLS, LOOP = END + 10, LANDING = END + 14 };
    static const uint16_t finish[] = {
        0xe501,         // mov #1,r5
        0xa000, 0x2452, // bra over its slot; mov.l r5,@r4: an interpreted store to bound code
        0x460b, 0x0009, // jsr @r6; nop
        0xaffe, 0x0009, // bra to itself; nop
        0x000b, 0x0009  // rts; nop: the jumper's target
    };
    static const uint32_t literals[] = {SELF_WRITER, 0x2321000b, 0x00090000, SELF_WRITER + 6, LEAF, 0x000b0009,
                                       JUMPER, 0x472b0009, 0x20000000 + LANDING};
    put_long(bios, 0x20000010);
    put_long(bios + 4, 0x06002000);
    for (unsigned i = 0; i < sizeof(setup) / sizeof(*setup); ++i)
        put_word(bios + 0x10 + 2 * i, setup[i]);
    for (unsigned i = 0; i < CALLS; ++i) {
        put_word(bios + FIRST_CALL + 4 * i, 0x440b); // jsr @r4
        put_word(bios + FIRST_CALL + 4 * i + 2, 0x0009);
    }
    for (unsigned i = 0; i < sizeof(finish) / sizeof(*finish); ++i)
        put_word(bios + END + 2 * i, finish[i]);
    for (unsigned i = 0; i < sizeof(literals) / sizeof(*literals); ++i)
        put_long(bios + LITERALS + 4 * i, literals[i]);
    self_writer_module.code_hash = sh2_function_hash_bytes(SH2_FUNCTION_HASH_SEED, bios + LITERALS + 4, 8);
    leaf_module.code_hash = sh2_function_hash_bytes(SH2_FUNCTION_HASH_SEED, bios + LITERALS + 20, 4);
    jumper_module.code_hash = sh2_function_hash_bytes(SH2_FUNCTION_HASH_SEED, bios + LITERALS + 28, 4);

    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), NULL, NULL, 0);
    CHECK(machine);
    CHECK(saturn_machine_set_function_code(machine, modules, 3));
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    for (unsigned i = 0; i < 1000 && master->pc != 0x20000000 + LOOP; ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc == 0x20000000 + LOOP && master->r[5] == 1);

    /* The open episode counts too. Every leaf returns into interpreted code, so its own
       reason is no-entry while the self write is what made that caller interpreted. The
       interpreted store faults inside an open episode, which must not restart. The jumper
       leaves at its caller's stack level without returning, so it is its own origin. */
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    const uint64_t boot = sizeof(setup) / sizeof(*setup), self = 3 + 2, returns = 2 * (CALLS - 1) + 5, landing = 2;
    CHECK(stats.native_steps == 2 * CALLS + 2 && stats.interpreted_steps == boot + self + returns + landing);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == self);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_NO_ENTRY] == boot + returns);
    CHECK(stats.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == self + returns);
    CHECK(stats.interpreted_by_origin[SATURN_MISS_NO_ENTRY] == boot);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_UNBOUND_INDIRECT] == landing);
    CHECK(stats.interpreted_by_origin[SATURN_MISS_UNBOUND_INDIRECT] == landing);
    CHECK(stats.fallback_episodes == 3 + CALLS && stats.in_fallback);

    // Boot, the self write and the first 30 returns fill the table; the rest stay bounded.
    const SaturnNativeOverflow *lost = &stats.overflow[SATURN_MISS_NO_ENTRY];
    const unsigned kept = SATURN_NATIVE_MISS_ROWS - 2;
    CHECK(stats.miss_count == SATURN_NATIVE_MISS_ROWS && stats.miss_overflow == CALLS - kept + 1);
    CHECK(lost->hits == CALLS - kept && lost->first_field == 0);
    CHECK(lost->min_target == 0x20000000 + FIRST_CALL + 4 * (kept + 1) && lost->max_target == 0x20000000 + END);
    CHECK(stats.overflow[SATURN_MISS_UNBOUND_INDIRECT].hits == 1 &&
          stats.overflow[SATURN_MISS_UNBOUND_INDIRECT].min_target == 0x20000000 + LANDING);
    CHECK(stats.overflow[SATURN_MISS_CODE_WRITE].hits == 0);

    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    CHECK(count == 3 && writes[2].hits == 0);
    CHECK(writes[0].hits == 1 && writes[0].address == SELF_WRITER + 6 && writes[0].bytes == 2 &&
          writes[0].writer == SATURN_WRITER_MASTER && writes[0].pc_state == SATURN_WRITER_PC_KNOWN && writes[0].pc == SELF_WRITER);
    CHECK(writes[1].hits == 1 && writes[1].address == LEAF && writes[1].bytes == 4 &&
          writes[1].writer == SATURN_WRITER_MASTER && writes[1].pc_state == SATURN_WRITER_PC_KNOWN &&
          writes[1].pc == 0x20000000 + END + 4);
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK);
    CHECK(writes[0].hits == 0 && writes[1].hits == 0);
    saturn_machine_destroy(machine);
    return 0;
}

int main(void)
{
    return module_writes() || fallback_accounting();
}
