#include "saturnllr/machine.h"
#include "saturnllr/mods.h"
#include "function_fallback_code.h"
#include "function_images.h"
#include "native_misses.h"
#include "boot_direct.h"
#ifdef SATURNLLR_GPU_VIDEO
#include "video_gpu.h"
#endif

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

/* A store that changes every byte of a span, before it lands. */
static bool change(SaturnFunctionImages *images, const uint8_t *ram, uint32_t offset, size_t size,
                   const SaturnNativeWrite *write, const size_t executing[2])
{
    uint8_t input[4];
    for (size_t i = 0; i < size; ++i)
        input[i] = (uint8_t)~ram[offset + i];
    return saturn_function_images_store(images, 1, offset, size, ram, input, write, executing);
}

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
    static const size_t idle[2] = {SATURN_NO_FUNCTION_MODULE, SATURN_NO_FUNCTION_MODULE};
    size_t module;
    bool mismatch;
    CHECK(saturn_function_images_bind(&images, SELF_WRITER, NULL, ram, ram, &module, &mismatch) && module == 0);
    CHECK(saturn_function_images_bind(&images, SELF_WRITER + 2, NULL, ram, ram, &module, &mismatch) && module == 1);

    // Only the second module guards the middle words.
    SaturnNativeWrite write = {.address = SELF_WRITER + 2, .bytes = 4, .writer = SATURN_WRITER_SCU_DMA, .first_field = 7};
    CHECK(change(&images, ram, 0x10002, 4, &write, idle));
    CHECK(images.writes[0].hits == 0 && images.writes[1].hits == 1);
    // The invalidated module has nothing left to lose until it binds again. Its writers are still recorded.
    CHECK(!change(&images, ram, 0x10002, 4, &write, idle) && images.writes[1].hits == 1);
    CHECK(images.stores->count == 4 && images.stores->rows[1].effect == SATURN_CODE_STORE_BREAK &&
          images.stores->rows[2].effect == SATURN_CODE_STORE_UNBOUND && images.stores->rows[2].address == SELF_WRITER + 2);
    CHECK(saturn_function_images_bind(&images, SELF_WRITER + 2, NULL, ram, ram, &module, &mismatch));
    CHECK(images.writes[0].restored == 0 && images.writes[1].restored == 1);

    // One store can hit both. The first write stays on the row and a reset keeps it.
    write = (SaturnNativeWrite){.address = SELF_WRITER + 6, .bytes = 2, .writer = SATURN_WRITER_SLAVE,
                                .pc = 0x06001234, .pc_state = SATURN_WRITER_PC_KNOWN, .first_field = 9};
    CHECK(change(&images, ram, 0x10006, 2, &write, (const size_t[]){1, 0}));
    CHECK(images.writes[0].spared == 1 && images.writes[1].spared == 1);
    saturn_function_images_reset(&images);
    CHECK(images.writes[0].hits == 1 && images.writes[0].address == SELF_WRITER + 6 &&
          images.writes[0].writer == SATURN_WRITER_SLAVE && images.writes[0].pc == 0x06001234 &&
          images.writes[0].first_field == 9);
    CHECK(images.writes[1].hits == 2 && images.writes[1].address == SELF_WRITER + 2 &&
          images.writes[1].writer == SATURN_WRITER_SCU_DMA && images.writes[1].pc_state == SATURN_WRITER_PC_NONE &&
          images.writes[1].first_field == 7);
    saturn_function_images_free(&images);
    return 0;
}

/* The remembered verdict must be exactly the hash's, wherever the difference is. */
static int module_proofs(void)
{
    static uint8_t ram[SATURN_FUNCTION_WRAM_BYTES];
    static const Sh2FunctionCodeRange split[] = {{0, 2}, {4, 4}};
    uint8_t *const bytes = ram + 0x10000;
    static const size_t idle[2] = {SATURN_NO_FUNCTION_MODULE, SATURN_NO_FUNCTION_MODULE};
    const SaturnNativeWrite write = {.address = SELF_WRITER, .bytes = 2};
    Sh2FunctionCode unit = self_writer_module;
    unit.code = split;
    unit.code_count = 2;
    for (unsigned i = 0; i < 8; ++i)
        bytes[i] = (uint8_t)(i + 1);
    unit.code_hash = sh2_function_code_hash(&unit, bytes);
    const Sh2FunctionCode *const units[] = {&unit};
    static SaturnFunctionImages images;
    size_t module;
    bool mismatch;
#define BINDS() (saturn_function_images_bind(&images, SELF_WRITER, NULL, ram, ram, &module, &mismatch) != NULL)
    CHECK(saturn_function_images_set(&images, units, 1));
    // Bytes that never matched: the same ones, other wrong ones, then the image.
    bytes[5] = 0x50;
    CHECK(!BINDS() && mismatch && !BINDS() && mismatch);
    bytes[5] = 0x51;
    CHECK(!BINDS() && !saturn_function_code_word(&images, 1, 0x10000));
    bytes[5] = 6;
    CHECK(BINDS() && !mismatch && module == 0 && saturn_function_code_word(&images, 1, 0x10004));

    // A module that was written stays watched, so that whoever writes next is on record too.
    // A loader changes more than a patch does, and gets its fast stores back.
    CHECK(change(&images, ram, 0x10006, 2, &write, idle));
    for (unsigned i = 0; i < SATURN_FUNCTION_WATCHED_STORES; ++i) {
        CHECK(saturn_function_code_word(&images, 1, 0x10004));
        CHECK(!change(&images, ram, 0x10006, 2, &write, idle));
    }
    CHECK(!saturn_function_code_word(&images, 1, 0x10004) && images.writes[0].hits == 1);
    CHECK(images.stores->count == 2 && images.stores->rows[1].hits == SATURN_FUNCTION_WATCHED_STORES);
    CHECK(BINDS() && images.writes[0].restored == 1 && saturn_function_code_word(&images, 1, 0x10004));

    // Each range alone keeps a matched module out, also after the other one was blamed.
    CHECK(change(&images, ram, 0x10006, 2, &write, idle));
    bytes[7] = 0x70;
    CHECK(!BINDS() && mismatch && !saturn_function_images_current(&images, 0, NULL, ram, ram));
    bytes[7] = 8;
    bytes[0] = 0x10;
    CHECK(!BINDS() && mismatch);
    bytes[7] = 0x70;
    CHECK(!BINDS() && mismatch);
    bytes[0] = 1;
    CHECK(!BINDS() && mismatch && images.writes[0].restored == 1);
    // Data between the code ranges belongs to nobody.
    bytes[7] = 8;
    bytes[3] = 0x30;
    CHECK(saturn_function_images_current(&images, 0, NULL, ram, ram) && images.writes[0].restored == 2);
    CHECK(saturn_function_code_word(&images, 1, 0x10000) && !saturn_function_code_word(&images, 1, 0x10002));
    CHECK(saturn_function_images_owns(&images, 0, 1, 0x10002, 4) && !saturn_function_images_owns(&images, 0, 1, 0x10002, 2) &&
          !saturn_function_images_owns(&images, 0, 0, 0x10000, 2));

    // A reset forgets the binding, not what the image looks like.
    saturn_function_images_reset(&images);
    bytes[0] = 0x10;
    CHECK(!BINDS() && mismatch);
    bytes[0] = 1;
    CHECK(BINDS() && images.writes[0].restored == 2);
#undef BINDS
    saturn_function_images_free(&images);
    return 0;
}

/* Lookups in an overlay do not compare the ones it replaced, or never loaded, with memory. */
static int module_overlap(void)
{
    static uint8_t ram[SATURN_FUNCTION_WRAM_BYTES];
    uint8_t *const bytes = ram + 0x10000;
    static const Sh2FunctionCodeRange split[] = {{0, 2}, {4, 4}};
    static const size_t idle[2] = {SATURN_NO_FUNCTION_MODULE, SATURN_NO_FUNCTION_MODULE};
    const SaturnNativeWrite write = {.address = SELF_WRITER, .bytes = 2};
    Sh2FunctionCode absent = self_writer_module, loaded = self_writer_module;
    absent.code = split;
    absent.code_count = 2;
    loaded.code = &short_code;
    absent.code_hash = 0;
    loaded.code_hash = sh2_function_code_hash(&loaded, bytes);
    const Sh2FunctionCode *const units[] = {&absent, &loaded};
    static SaturnFunctionImages images;
    size_t module;
    bool mismatch;
    CHECK(saturn_function_images_set(&images, units, 2));
    CHECK(saturn_function_images_bind(&images, SELF_WRITER, NULL, ram, ram, &module, &mismatch) && module == 1 && !mismatch);
    CHECK(images.proofs[0].judged && !images.proofs[0].matched && images.proofs[0].bytes[6] == 0);
    bytes[6] = 9; // Data of the loaded one, code of the other.
    CHECK(saturn_function_images_bind(&images, SELF_WRITER, NULL, ram, ram, &module, &mismatch) && module == 1 && !mismatch);
    CHECK(images.proofs[0].bytes[6] == 0);
    // The absent one arrives over it and is found, although the other comes back to mind first.
    CHECK(change(&images, ram, 0x10000, 2, &write, idle));
    bytes[0] = 7;
    for (unsigned i = 0; i < SATURN_FUNCTION_WATCHED_STORES; ++i) // The rest of the load.
        change(&images, ram, 0x10000, 2, &write, idle);
    absent.code_hash = sh2_function_code_hash(&absent, bytes);
    CHECK(saturn_function_images_bind(&images, SELF_WRITER, NULL, ram, ram, &module, &mismatch) && module == 0 && !mismatch);
    CHECK(saturn_function_code_word(&images, 1, 0x10006) && !saturn_function_code_word(&images, 1, 0x10002));
    saturn_function_images_free(&images);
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
    enum { END = FIRST_CALL + 4 * CALLS, LOOP = END + 10, LANDING = END + 16 };
    static const uint16_t finish[] = {
        0xe501,         // mov #1,r5
        0xa000, 0x2452, // bra over its slot; mov.l r5,@r4: an interpreted store to bound code
        0x460b, 0x0009, // jsr @r6; nop
        0x001b, 0xaffd, 0x0009, // sleep; bra back to it; nop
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
    for (unsigned i = 0; i < 1000 && !master->sleeping; ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(master->pc - (0x20000000 + LOOP) <= 2 && master->r[5] == 1);

    /* The open episode counts too. Every leaf returns into interpreted code, so its own
       reason is no-entry while the self write is what made that caller interpreted. The
       interpreted store faults inside an open episode, which must not restart. The jumper
       leaves at its caller's stack level without returning, so it is its own origin. */
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    const uint64_t boot = sizeof(setup) / sizeof(*setup), self = 3 + 2, returns = 2 * (CALLS - 1) + 5, landing = 2 + 1;
    CHECK(stats.native_steps == 2 * CALLS + 2 && stats.interpreted_steps == boot + self + returns + landing);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == self);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_NO_ENTRY] == boot + returns);
    CHECK(stats.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == self + returns);
    CHECK(stats.interpreted_by_origin[SATURN_MISS_NO_ENTRY] == boot);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_UNBOUND_INDIRECT] == landing);
    CHECK(stats.interpreted_by_origin[SATURN_MISS_UNBOUND_INDIRECT] == landing);
    CHECK(stats.fallback_episodes == 3 + CALLS && stats.in_fallback);

    // Boot, the self write, every return and the landing have a row each, in that order.
    size_t rows;
    uint64_t lost, instructions = 0;
    const SaturnNativeMiss *miss = saturn_machine_native_misses(machine, &rows, &lost);
    CHECK(rows == 3 + CALLS && !lost);
    CHECK(miss[0].target_pc == 0x20000010 && miss[0].entry == SATURN_ENTRY_START && miss[0].instructions == boot);
    CHECK(miss[1].target_pc == SELF_WRITER && miss[1].reason == SATURN_MISS_CODE_WRITE && miss[1].entry == SATURN_ENTRY_RESUME &&
          miss[1].instructions == self && !memcmp(miss[1].code, bios + LITERALS + 4, 8));
    for (unsigned i = 0; i < CALLS; ++i)
        CHECK(miss[2 + i].target_pc == 0x20000000 + FIRST_CALL + 4 * (i + 1) && miss[2 + i].entry == SATURN_ENTRY_RETURN &&
              !miss[2 + i].compiled && !miss[2 + i].interpreted && miss[2 + i].reason == SATURN_MISS_NO_ENTRY);
    CHECK(miss[2 + CALLS].target_pc == 0x20000000 + LANDING && miss[2 + CALLS].source_pc == JUMPER &&
          miss[2 + CALLS].entry == SATURN_ENTRY_JUMP && miss[2 + CALLS].reason == SATURN_MISS_UNBOUND_INDIRECT);
    for (size_t i = 0; i < rows; ++i) {
        CHECK(miss[i].hits == 1 && miss[i].has_code && miss[i].cpu == SATURN_MASTER);
        instructions += miss[i].instructions;
    }
    CHECK(instructions == stats.interpreted_steps);

    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    CHECK(count == 3 && writes[2].hits == 0);
    CHECK(writes[0].dropped == 1 && writes[0].spared == 0 && writes[1].dropped == 0 && writes[1].spared == 0);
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

extern const Sh2FunctionCode fallback_a_image, fallback_b_image, fallback_x_image, fallback_y_image, fallback_l_image, fallback_m_image, fallback_n_image;
static const Sh2FunctionCode *const images[] = {&fallback_a_image, &fallback_b_image};
enum { A, B };
enum {
    ARGUMENTS = 0x06000000, FLAG_1 = 0x06000200, FLAG_2 = 0x06000204, DMA_WORD = 0x06000300, VECTORS = 0x06000400,
    STACK = 0x06002000, SPIN = 0x20000054, MOV_1 = 0xea01, MOV_2 = 0xea02,
    LOADS = 0x06000500, STORE_X = 0x06018000, STORE_Y = 0x06018100
};

typedef struct {
    uint32_t r[14], entry, stack;
} Arguments;

static bool poke(SaturnMachine *machine, uint32_t address, uint32_t value, unsigned size)
{
    uint8_t bytes[4];
    put_long(bytes, value);
    return saturn_machine_mod_write(machine, address, bytes + 4 - size, size);
}

static uint32_t peek(SaturnMachine *machine, uint32_t address, unsigned size)
{
    uint8_t bytes[4] = {0};
    saturn_machine_mod_read(machine, address, bytes + 4 - size, size);
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 8 | bytes[3];
}

/* Work RAM repeats every 128 MB of the cached and the cache-through area. */
static const uint32_t mirrors[] = {0, 0x10000000, 0x38000000};
enum { MIRRORS = sizeof(mirrors) / sizeof(*mirrors) };

static bool slave_called;

/* Power on, install both images and hand each SH-2 its registers. The master starts the
   slave. Each calls its entry, if it has one, and then sleeps at SPIN, which is one more interpreted instruction. */
static bool boot(SaturnMachine *machine, const Arguments *master, const Arguments *slave)
{
    slave_called = slave != NULL;
    if (saturn_machine_power_on(machine) != SH2_STEP_OK || !saturn_machine_mod_begin(machine))
        return false;
    bool ok = true;
    for (unsigned i = 0; i < sizeof(code_a) / sizeof(*code_a); ++i)
        ok &= poke(machine, CODE_A + 2 * i, code_a[i], 2);
    for (unsigned i = 0; i < sizeof(code_b) / sizeof(*code_b); ++i)
        ok &= poke(machine, CODE_B + 2 * i, code_b[i], 2);
    for (unsigned i = 0; i < sizeof(code_l) / sizeof(*code_l); ++i)
        ok &= poke(machine, CODE_L + 2 * i, code_l[i], 2);
    for (unsigned i = 0; i < sizeof(code_m) / sizeof(*code_m); ++i)
        ok &= poke(machine, CODE_M + 2 * i, code_m[i], 2);
    ok &= poke(machine, B_OUT_TARGET, 0x000b0009, 4); // rts; nop
    ok &= poke(machine, VECTORS + 4 * 0x43, A_HANDLER, 4);
    ok &= poke(machine, DMA_WORD, (uint32_t)MOV_2 << 16 | 0x000b, 4);     // B_DMA_NEXT, patched
    ok &= poke(machine, DMA_WORD + 4, (uint32_t)MOV_2 << 16 | 0x4f26, 4); // B_CALL_NEXT, patched
    const Arguments *const arguments[] = {master, slave};
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t at = ARGUMENTS + 0x40 * i;
        for (unsigned j = 0; arguments[i] && j < 14; ++j)
            ok &= poke(machine, at + 4 * j, arguments[i]->r[j], 4);
        ok &= poke(machine, at + 56, arguments[i] ? arguments[i]->entry : 0, 4);
        ok &= poke(machine, at + 60, STACK + 0x1000 * i, 4);
    }
    saturn_machine_mod_finish(machine, true);
    return ok;
}

#ifdef SATURNLLR_GPU_VIDEO
/* Cases can outlast a field, whose end changes and erases the VDP1 buffers. Nothing here draws. */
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

static SaturnMachine *create_with(const Sh2FunctionCode *const *code, size_t code_count)
{
    static uint8_t bios[SATURN_BIOS_SIZE];
    static const uint16_t start[] = {
        0xdf13, 0xd014, 0x6002, 0xd114, 0x2018, // r15 = arguments; BCR1 bit 15 marks the slave
        0x8901, 0xa006, 0x7f40,                 // bt master; bra load; add #64,r15
        0xd212, 0xe101, 0x2210,                 // master: SMPC busy flag, then command 2, slave on
        0xd212, 0xe102, 0x2210,
        0x60f6, 0x61f6, 0x62f6, 0x63f6, 0x64f6, 0x65f6, 0x66f6, 0x67f6, // load: mov.l @r15+,r0...r14
        0x68f6, 0x69f6, 0x6af6, 0x6bf6, 0x6cf6, 0x6df6, 0x6ef6, 0x6ff2, // mov.l @r15,r15
        0x2ee8, 0x8901, 0x4e0b, 0x0009,         // call the entry unless it is zero
        0x001b, 0xaffd, 0x0009                  // SPIN: sleep; bra back to it; nop
    };
    static const uint32_t literals[] = {ARGUMENTS, 0xffffffe0, 0x8000, 0x20100063, 0x2010001f};
    put_long(bios, 0x20000010);
    put_long(bios + 4, STACK);
    for (unsigned i = 0; i < sizeof(start) / sizeof(*start); ++i)
        put_word(bios + 0x10 + 2 * i, start[i]);
    for (unsigned i = 0; i < sizeof(literals) / sizeof(*literals); ++i)
        put_long(bios + 0x60 + 4 * i, literals[i]);
    SaturnMachine *machine = saturn_machine_create(bios, sizeof(bios), NULL, NULL, 0);
#ifdef SATURNLLR_GPU_VIDEO
    static const SaturnGpuVideoOps screen = {.reset = reset_screen, .erase = erase_screen};
    if (machine)
        saturn_machine_set_gpu_video(machine, &screen, NULL);
#endif
    if (machine && saturn_machine_set_function_code(machine, code, code_count))
        return machine;
    saturn_machine_destroy(machine);
    return NULL;
}

static SaturnMachine *create(void)
{
    return create_with(images, 2);
}

static bool settle(SaturnMachine *machine)
{
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    const Sh2State *slave = saturn_machine_cpu_state(machine, SATURN_SLAVE);
    for (unsigned i = 0; i < 20000000; ++i) {
        if (master->sleeping && (!slave_called || slave->sleeping))
            return true;
        if (saturn_machine_step(machine) != SH2_STEP_OK)
            return false;
    }
    return false;
}

/* Every interpreted instruction has one reason and one origin, on either CPU. */
static bool accounted(const SaturnCpuStats *stats)
{
    uint64_t reasons = 0, origins = 0;
    for (unsigned i = 0; i < SATURN_NATIVE_MISS_REASONS; ++i) {
        reasons += stats->interpreted_by_reason[i];
        origins += stats->interpreted_by_origin[i];
    }
    return reasons == stats->interpreted_steps && origins == stats->interpreted_steps;
}

static bool counts(const SaturnNativeWrite *row, uint64_t hits, uint64_t spared, uint64_t dropped, uint64_t restored)
{
    if (row->hits == hits && row->spared == spared && row->dropped == dropped && row->restored == restored)
        return true;
    fprintf(stderr, "hits=%u spared=%u dropped=%u restored=%u\n", (unsigned)row->hits, (unsigned)row->spared,
            (unsigned)row->dropped, (unsigned)row->restored);
    return false;
}

/* The writer runs in A, the written module is B, and B has no frame on any stack. */
static int write_outside(void)
{
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);

    // The writer stays native up to its next call. B is mismatched by then, so the call runs the new code.
    SaturnCpuStats stats;
    for (unsigned i = 0; i < MIRRORS; ++i) {
        const uint32_t written = B_LEAF | mirrors[i];
        CHECK(boot(machine, &(Arguments){.r = {0xe902, 0, written, 0, B_LEAF}, .entry = A_CALLS}, NULL) && settle(machine));
        stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(master->r[8] == 1 && master->r[9] == 2 && peek(machine, B_LEAF, 2) == 0xe902 && peek(machine, written, 2) == 0xe902);
        CHECK(stats.native_steps == 10 && stats.interpreted_by_reason[SATURN_MISS_MODULE_MISMATCH] == 7);
        CHECK(stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == 0 && accounted(&stats));
        CHECK(count == 2 && counts(&writes[B], 1, 1, 0, 0) && counts(&writes[A], 0, 0, 0, 0));
        CHECK(writes[B].address == written && writes[B].bytes == 2 && writes[B].writer == SATURN_WRITER_MASTER &&
              writes[B].pc_state == SATURN_WRITER_PC_KNOWN && writes[B].pc == A_CALLS + 6);
    }

    // The original word back before the call: B binds again and nothing leaves native.
    CHECK(boot(machine, &(Arguments){.r = {0xe902, 0, B_LEAF, 0xe901, B_LEAF}, .entry = A_CALLS_UNDO}, NULL) && settle(machine));
    stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(master->r[9] == 1 && stats.native_steps == 16 && stats.fallback_episodes == 2 && accounted(&stats));
    CHECK(counts(&writes[B], 1, 1, 0, 1));

    // A tail jump ends B's frame, so the write behind it drops nobody.
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, B_CALL_NEXT, 0, A_PATCH}, .entry = B_JUMP}, NULL) && settle(machine));
    stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(stats.native_steps == 4 && stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == 0);
    CHECK(counts(&writes[B], 1, 1, 0, 0) && peek(machine, B_CALL_NEXT, 2) == MOV_2);

    // Modules that jump to each other forever need no native stack.
    enum { JUMPS = 200000 };
    CHECK(boot(machine, &(Arguments){.r = {0, 0, 0, 0, 0, B_PONG, A_PING, JUMPS}, .entry = A_PING}, NULL) && settle(machine));
    CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).native_steps == 6 * (JUMPS - 1) + 4);
    saturn_machine_destroy(machine);
    return 0;
}

/* B is on the writer's own native stack, executing or waiting for a return. */
static int write_beneath(void)
{
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    const struct {
        uint32_t entry, callee, next;
        uint64_t native, interpreted, spared;
    } cases[] = {
        {B_CALL, A_PATCH, B_CALL_NEXT, 5, 5, 1},           // the callee's slot patches its return address
        {B_TAIL_CALL, A_PATCH, B_TAIL_CALL_NEXT, 7, 5, 1}, // the callee was reached by a jump out of B
        {B_SLOT, A_LEAF, B_SLOT_NEXT, 4, 6, 0},            // B patches itself in a delay slot
        {B_SELF, 0, B_SELF_NEXT, 0, 5, 0}                  // B patches its next instruction
    };
    for (unsigned run = 0; run < MIRRORS * sizeof(cases) / sizeof(*cases); ++run) {
        const unsigned i = run / MIRRORS;
        CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, cases[i].next | mirrors[run % MIRRORS], 0, cases[i].callee},
                                         .entry = cases[i].entry}, NULL) && settle(machine));
        const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(master->r[10] == 2 && counts(&writes[B], 1, cases[i].spared, 1, 0) && accounted(&stats));
        CHECK(stats.native_steps == cases[i].native && stats.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == cases[i].interpreted);
        CHECK(writes[B].pc_state == SATURN_WRITER_PC_KNOWN);
    }
    CHECK(writes[B].pc == B_SELF);

    // Bytes that are back when control returns match the frame that waited.
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, B_CALL_NEXT, MOV_1, A_PATCH_UNDO}, .entry = B_CALL}, NULL) && settle(machine));
    SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(master->r[10] == 1 && stats.native_steps == 10 && stats.fallback_episodes == 2);
    CHECK(counts(&writes[B], 1, 1, 0, 1));

    // Control that goes elsewhere never needs the frame, so it ends without a drop.
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, B_CALL_NEXT, 0, A_ESCAPE, 0, 0, SPIN}, .entry = B_CALL}, NULL) && settle(machine));
    stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(stats.native_steps == 6 && stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == 0);
    CHECK(counts(&writes[B], 1, 1, 0, 0));

    // Power-on forgets the module, its rows and its binding; the bytes decide again.
    CHECK(boot(machine, &(Arguments){.r = {[4] = A_LEAF}, .entry = B_CALL}, NULL) && settle(machine));
    CHECK(master->r[10] == 1 && saturn_machine_cpu_stats(machine, SATURN_MASTER).native_steps == 9);
    CHECK(counts(&writes[B], 0, 0, 0, 0));
    CHECK(boot(machine, &(Arguments){.r = {[4] = A_LEAF}, .entry = B_CALL}, NULL));
    CHECK(saturn_machine_mod_begin(machine) && poke(machine, B_CALL_NEXT, MOV_2, 2));
    saturn_machine_mod_finish(machine, true);
    CHECK(settle(machine) && master->r[10] == 2 && counts(&writes[B], 0, 0, 0, 0));

    // A direct branch to code no module provides.
    CHECK(boot(machine, &(Arguments){.entry = B_OUT}, NULL) && settle(machine));
    stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(stats.interpreted_by_reason[SATURN_MISS_UNBOUND_BRANCH] == 3 && accounted(&stats));
    saturn_machine_destroy(machine);
    return 0;
}

static int write_across_cpus(void)
{
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    const Arguments release = {.r = {MOV_2, 0, B_WAIT_NEXT, 0, 0, FLAG_1, FLAG_2}, .entry = A_RELEASE};
    const Arguments wait_b = {.r = {[5] = FLAG_1, [6] = FLAG_2}, .entry = B_WAIT};
    for (unsigned writer = 0; writer < 2; ++writer) {
        // One SH-2 patches the loop the other is parked in, then lets it go.
        const unsigned waiter = 1 - writer;
        CHECK(writer == SATURN_MASTER ? boot(machine, &release, &wait_b) : boot(machine, &wait_b, &release));
        CHECK(settle(machine));
        const SaturnCpuStats wrote = saturn_machine_cpu_stats(machine, writer), waited = saturn_machine_cpu_stats(machine, waiter);
        CHECK(saturn_machine_cpu_state(machine, waiter)->r[10] == 2);
        CHECK(counts(&writes[B], 1, 1, 1, 0) && writes[B].writer == (writer ? SATURN_WRITER_SLAVE : SATURN_WRITER_MASTER));
        CHECK(writes[B].pc_state == SATURN_WRITER_PC_KNOWN && writes[B].pc == A_RELEASE + 6);
        CHECK(wrote.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == 0 && accounted(&wrote));
        CHECK(waited.interpreted_by_reason[SATURN_MISS_CODE_WRITE] >= 3 && accounted(&waited));
        CHECK(waited.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == waited.interpreted_by_reason[SATURN_MISS_CODE_WRITE]);
    }

    // B waits beneath the master's writer, while the slave loops in A and never notices.
    const Arguments wait_a = {.r = {[5] = FLAG_1, [6] = FLAG_2}, .entry = A_WAIT};
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, B_CALL_NEXT, 0, A_RELEASE, FLAG_1, FLAG_2}, .entry = B_CALL}, &wait_a));
    CHECK(settle(machine));
    const SaturnCpuStats slave = saturn_machine_cpu_stats(machine, SATURN_SLAVE);
    CHECK(saturn_machine_cpu_state(machine, SATURN_MASTER)->r[10] == 2 && saturn_machine_cpu_state(machine, SATURN_SLAVE)->r[10] == 1);
    CHECK(slave.interpreted_by_reason[SATURN_MISS_CODE_WRITE] == 0 && slave.fallback_episodes == 2 && accounted(&slave));
    CHECK(counts(&writes[B], 1, 2, 1, 0));

    // The handler of a field interrupt, in A, patches the B loop it interrupted.
    CHECK(boot(machine, NULL, &(Arguments){.r = {MOV_2, 0, B_IRQ_WAIT_NEXT, 0, 0, FLAG_1, FLAG_2, 0x20, VECTORS, 0xf0}, .entry = B_IRQ_WAIT}));
    CHECK(settle(machine) && saturn_machine_cpu_state(machine, SATURN_SLAVE)->r[10] == 2);
    CHECK(saturn_machine_cpu_stats(machine, SATURN_SLAVE).interrupts == 1 && counts(&writes[B], 1, 1, 1, 0));
    saturn_machine_destroy(machine);
    return 0;
}

/* Writers without an instruction of their own. */
static int write_by_transfer(void)
{
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    // SCU level 0: source, target, bytes, both strides, a software start.
    const Arguments scu = {.r = {0, DMA_WORD, B_DMA_NEXT, 4, 0, 0x101, 0x101, 7, 0x25fe0000}, .entry = B_DMA};
    for (unsigned i = 0; i < MIRRORS; ++i) {
        Arguments mirrored = scu;
        mirrored.r[1] |= mirrors[i];
        mirrored.r[2] |= mirrors[i];
        mirrored.r[8] |= mirrors[i];
        CHECK(boot(machine, &mirrored, NULL) && settle(machine));
        CHECK(master->r[10] == 2 && counts(&writes[B], 1, 0, 1, 0));
        CHECK(writes[B].writer == SATURN_WRITER_SCU_DMA && writes[B].pc_state == SATURN_WRITER_PC_NONE);
        CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).native_steps == 6);
    }

    // The same transfer started in A finishes there, and drops the SH-2 on its return to B.
    Arguments outside = scu;
    outside.r[1] = DMA_WORD + 4;
    outside.r[2] = B_CALL_NEXT;
    outside.r[4] = A_DMA;
    outside.entry = B_CALL;
    CHECK(boot(machine, &outside, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && counts(&writes[B], 1, 1, 1, 0) && writes[B].writer == SATURN_WRITER_SCU_DMA);
    CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).native_steps == 11);

    // Mods write between turns. Rolled back, the parked loop is still its image.
    CHECK(boot(machine, NULL, &(Arguments){.r = {[5] = FLAG_1, [6] = FLAG_2}, .entry = B_WAIT}));
    for (unsigned i = 0; i < 1000000 && !peek(machine, FLAG_1, 4); ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(peek(machine, FLAG_1, 4));
    CHECK(saturn_machine_mod_begin(machine) && poke(machine, B_WAIT_NEXT, MOV_2, 2) && poke(machine, B_WAIT_NEXT, MOV_1, 2));
    saturn_machine_mod_finish(machine, false);
    for (unsigned i = 0; i < 1000; ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(counts(&writes[B], 1, 0, 0, 1) && writes[B].writer == SATURN_WRITER_MOD);
    CHECK(saturn_machine_mod_begin(machine) && poke(machine, B_WAIT_NEXT | 0x10000000, MOV_2, 2) && poke(machine, FLAG_2, 1, 4));
    saturn_machine_mod_finish(machine, true);
    CHECK(settle(machine) && saturn_machine_cpu_state(machine, SATURN_SLAVE)->r[10] == 2 && counts(&writes[B], 2, 0, 1, 1));

    // A load can write too: reading the SCU DSP's status runs its program up to now.
    CHECK(boot(machine, &(Arguments){.r = {0, 0x9c000000 | (B_DSP_NEXT >> 2 & 0x01ffffff), 0xc0001001, 0xf0000000, 0,
                                           (uint32_t)MOV_2 << 16 | 0x000b, 0x18000, 0x8000, 0x25fe0080}, .entry = B_DSP}, NULL) &&
          settle(machine));
    CHECK(master->r[10] == 2 && counts(&writes[B], 1, 0, 1, 0) && writes[B].writer == SATURN_WRITER_SCU_DMA);
    CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).native_steps == 24);

    // The SH-2's own controller runs while the loop is parked, and ends the loop with its write.
    for (unsigned i = 0; i < MIRRORS; ++i) {
        CHECK(boot(machine, &(Arguments){.r = {0, DMA_WORD | mirrors[i], B_DMAC_NEXT | mirrors[i], 1, 0, 0x601, 0xffffffb0, 1,
                                               0xffffff80, 0xffffea02}, .entry = B_DMAC}, NULL) && settle(machine));
        CHECK(master->r[10] == 2 && counts(&writes[B], 1, 0, 1, 0) && writes[B].writer == SATURN_WRITER_MASTER_DMAC);
    }
    saturn_machine_destroy(machine);
    return 0;
}

/* The SH-2's own transfer patches the B loop and raises the interrupt that is taken before the loop
   resumes. The handler belongs to the interpreter from its first instruction. */
static int write_before_interrupt(void)
{
    enum { SOUND_VECTORS = 0x25a00400 }; // Not RAM that native code maps, so the vector read checks B too.
    static const struct {
        uint32_t vectors, handler, word, result;
    } cases[] = {
        {VECTORS, A_DMAC_HANDLER, MOV_1, 1},       // the handler puts B's word back
        {SOUND_VECTORS, A_DMAC_HANDLER, MOV_1, 1},
        {SOUND_VECTORS, A_DMAC_HANDLER, MOV_2, 2}, // or leaves it
        {VECTORS, B_DMAC_HANDLER, 0, 2}            // the handler's own module changed
    };
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        CHECK(boot(machine, &(Arguments){.r = {0, DMA_WORD, B_DMAC_IRQ_NEXT, 1, FLAG_1, 0x605, 0xffffffb0, 1, 0xffffff80,
                                               0x0f00, cases[i].vectors, 0x70, cases[i].word}, .entry = B_DMAC_IRQ}, NULL));
        CHECK(saturn_machine_mod_begin(machine) && poke(machine, cases[i].vectors + 4 * 0x43, cases[i].handler, 4));
        saturn_machine_mod_finish(machine, true);
        CHECK(settle(machine) && master->r[10] == cases[i].result && master->r[15] == STACK);
        CHECK(peek(machine, FLAG_1, 4) == B_DMAC_IRQ_NEXT && counts(&writes[B], 1, 0, 1, 0));
        const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(stats.interrupts == 1 && stats.native_rebounds == 0 && accounted(&stats));
        size_t rows;
        uint64_t lost;
        const SaturnNativeMiss *first = saturn_machine_native_misses(machine, &rows, &lost), *miss = first;
        while (miss < first + rows && miss->reason != SATURN_MISS_CODE_WRITE)
            ++miss;
        CHECK(miss < first + rows && miss->target_pc == cases[i].handler && miss->hits == 1);
    }
    saturn_machine_destroy(machine);
    return 0;
}

static int write_after_handoff(void)
{
    // The handoff releases B after the jump resolved it. B must be guarded again before it runs.
    static const SaturnFunctionHandoff reload[] = {
        {.from = &fallback_a_image, .source = A_JUMP, .destination = B_SELF, .reload_base = CODE_B, .reload_size = sizeof(code_b)}
    };
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    CHECK(saturn_machine_set_function_handoffs(machine, reload, 1));
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, B_SELF_NEXT, 0, B_SELF}, .entry = A_JUMP}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && counts(&writes[B], 1, 0, 1, 0));
    saturn_machine_destroy(machine);

    // The jump retires B, whose earlier frame may not resume: its space can be data now.
    static const SaturnFunctionHandoff retire[] = {{.from = &fallback_b_image, .source = B_JUMP, .destination = A_PATCH}};
    machine = create();
    CHECK(machine);
    writes = saturn_machine_native_writes(machine, &count);
    master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    CHECK(saturn_machine_set_function_handoffs(machine, retire, 1));
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, B_TAIL_CALL_NEXT, 0, A_PATCH}, .entry = B_TAIL_CALL}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && counts(&writes[B], 0, 0, 1, 0));
    saturn_machine_destroy(machine);
    return 0;
}

static const SaturnNativeMiss *arrival(SaturnMachine *machine, uint32_t target, SaturnMissedEntry entry)
{
    size_t rows;
    uint64_t lost;
    const SaturnNativeMiss *miss = saturn_machine_native_misses(machine, &rows, &lost);
    for (size_t i = 0; i < rows; ++i)
        if (miss[i].target_pc == target && miss[i].entry == entry)
            return &miss[i];
    return NULL;
}

/* How each arrival at code without native code is recorded, by native code and by the interpreter. */
static int arrivals(void)
{
    enum { PLAIN_HANDLER = 0x06003000 };
    SaturnMachine *machine = create();
    CHECK(machine);
    size_t rows;
    uint64_t lost;

    // The interpreter calls code no module has, and it returns to the interpreter.
    CHECK(boot(machine, &(Arguments){.entry = B_OUT_TARGET}, &(Arguments){0}) && settle(machine));
    const SaturnNativeMiss *miss = arrival(machine, B_OUT_TARGET, SATURN_ENTRY_CALL);
    CHECK(miss && miss->interpreted && !miss->compiled && miss->hits == 1 && miss->source_pc < SPIN + 0x20000000);
    CHECK(miss->code[0] == 0x00 && miss->code[1] == 0x0b && miss->code[3] == 0x09);
    /* Besides both CPUs' starts there is nothing else: the callee's return went back to interpreted code. */
    miss = saturn_machine_native_misses(machine, &rows, &lost);
    unsigned starts = 0;
    for (size_t i = 0; i < rows; ++i)
        starts += miss[i].entry == SATURN_ENTRY_START;
    CHECK(rows == 3 && !lost && starts == 2); /* The slave's comes when the SMPC has carried out its command. */

    // Native code jumps there.
    CHECK(boot(machine, &(Arguments){.r = {[4] = B_OUT_TARGET}, .entry = A_JUMP}, NULL) && settle(machine));
    miss = arrival(machine, B_OUT_TARGET, SATURN_ENTRY_JUMP);
    CHECK(miss && !miss->interpreted && miss->reason == SATURN_MISS_UNBOUND_INDIRECT && miss->source_pc == A_JUMP);

    // A callee returns past the instruction its caller expects: the caller's frame is lost inside compiled code.
    CHECK(boot(machine, &(Arguments){.r = {[4] = A_ESCAPE, [7] = B_CALL_NEXT + 2, [2] = FLAG_1}, .entry = B_CALL}, NULL) && settle(machine));
    miss = arrival(machine, B_CALL_NEXT + 2, SATURN_ENTRY_RETURN);
    CHECK(miss && miss->compiled && !miss->interpreted && miss->reason == SATURN_MISS_NO_ENTRY);

    // A handler without native code interrupts a compiled loop. Where it returns to says nothing about entries.
    CHECK(boot(machine, NULL, &(Arguments){.r = {MOV_1, 0, B_IRQ_WAIT_NEXT, 0, 0, FLAG_1, FLAG_2, 0x20, VECTORS, 0xf0}, .entry = B_IRQ_WAIT}));
    CHECK(saturn_machine_mod_begin(machine));
    for (unsigned i = 0; i < 5; ++i)
        CHECK(poke(machine, PLAIN_HANDLER + 2 * i, code_a[(A_HANDLER - CODE_A) / 2 + i], 2));
    CHECK(poke(machine, VECTORS + 4 * 0x43, PLAIN_HANDLER, 4));
    saturn_machine_mod_finish(machine, true);
    CHECK(settle(machine));
    miss = arrival(machine, PLAIN_HANDLER, SATURN_ENTRY_INTERRUPT);
    CHECK(miss && miss->cpu == SATURN_SLAVE && miss->hits == 1);
    miss = saturn_machine_native_misses(machine, &rows, &lost);
    for (size_t i = 0; i < rows; ++i)
        CHECK(miss[i].entry != SATURN_ENTRY_RETURN || !miss[i].compiled);

#ifdef SATURNLLR_DIRECT_BOOT
    // The CD player never returns, whoever starts it.
    for (unsigned native = 0; native < 2; ++native) {
        const uint32_t player = SATURN_CD_PLAYER_ENTRY;
        CHECK(boot(machine, &(Arguments){.r = {[4] = player}, .entry = native ? A_JUMP : player}, NULL));
        for (unsigned i = 0; i < 1000 && !saturn_machine_application_ended(machine); ++i)
            CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
        CHECK(saturn_machine_application_ended(machine));
        CHECK(!arrival(machine, player, SATURN_ENTRY_CALL) && !arrival(machine, player, SATURN_ENTRY_JUMP));
        const uint64_t steps = saturn_machine_cpu_stats(machine, SATURN_MASTER).interpreted_steps;
        CHECK(saturn_machine_run_frame(machine) == SH2_STEP_OK);
        CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).interpreted_steps == steps);
    }
    CHECK(saturn_machine_power_on(machine) == SH2_STEP_OK && !saturn_machine_application_ended(machine));
#endif

    // The backup RAM has the odd bytes.
    CHECK(boot(machine, &(Arguments){.r = {0x1234, 0, 0x20180010}, .entry = A_PATCH}, NULL) && settle(machine));
    CHECK(saturn_machine_backup_writes(machine) == 1);
    saturn_machine_destroy(machine);
    return 0;
}

static int arrival_table(void)
{
    static SaturnNativeMisses misses;
    static const uint8_t code[16] = {1, 2, 3};
    for (unsigned round = 0; round < 2; ++round) {
        for (unsigned pass = 0; pass < 2; ++pass)
            for (unsigned i = 0; i < SATURN_NATIVE_MISS_ROWS + 100; ++i) {
                const SaturnNativeMiss miss = {.target_pc = 0x06004000 + 2 * i, .entry = SATURN_ENTRY_CALL, .first_field = pass, .last_field = pass};
                CHECK(saturn_native_misses_add(&misses, &miss, code) == (i < SATURN_NATIVE_MISS_ROWS ? i : SIZE_MAX));
            }
        CHECK(misses.count == SATURN_NATIVE_MISS_ROWS && misses.lost == 200);
        CHECK(misses.rows[7].hits == 2 && misses.rows[7].first_field == 0 && misses.rows[7].last_field == 1 &&
              misses.rows[SATURN_NATIVE_MISS_ROWS - 1].target_pc == 0x06004000 + 2 * (SATURN_NATIVE_MISS_ROWS - 1) &&
              misses.rows[300].code[2] == 3);
        saturn_native_misses_clear(&misses);
        CHECK(!misses.count && !misses.lost);
    }
    saturn_native_misses_free(&misses);
    return 0;
}

/* One distinct store of the record. */
static bool recorded(const SaturnMachine *machine, uint32_t address, uint16_t before, uint16_t after, SaturnCodeStore effect,
                     SaturnCodeWriter writer, uint32_t pc, uint64_t hits)
{
    size_t count;
    uint64_t lost, quiet_lost;
    const SaturnCodeWrite *rows = saturn_machine_code_writes(machine, &count, &lost, &quiet_lost);
    for (size_t i = 0; i < count; ++i)
        if (rows[i].address == address && rows[i].before == before && rows[i].after == after && rows[i].effect == effect &&
            rows[i].writer == writer && rows[i].pc == pc && (rows[i].pc_state == SATURN_WRITER_PC_KNOWN) == (pc != 0))
            return rows[i].hits == hits && !lost;
    for (size_t i = 0; i < count; ++i)
        fprintf(stderr, "%08x %04x->%04x effect=%u writer=%u pc=%08x/%u hits=%u\n", (unsigned)rows[i].address, rows[i].before,
                rows[i].after, rows[i].effect, rows[i].writer, (unsigned)rows[i].pc, rows[i].pc_state, (unsigned)rows[i].hits);
    return false;
}

/* Nothing left native code but the start and the end of the program. */
static bool stayed_native(const SaturnMachine *machine, unsigned cpu)
{
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, cpu);
    return stats.fallback_episodes == 2 && accounted(&stats) && !stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE] &&
           !stats.interpreted_by_reason[SATURN_MISS_MODULE_MISMATCH] && !stats.interpreted_by_reason[SATURN_MISS_UNIMPLEMENTED];
}

/* Declared words are data to the module that holds them, whoever stores a declared value. */
static int live_words(void)
{
    enum { NOP = 0x0009, RTS = 0x000b, SHAR = 0x4a21, OTHER = 0xea03, L = 2 };
    static const Sh2FunctionCode *const all[] = {&fallback_a_image, &fallback_b_image, &fallback_l_image};
    SaturnMachine *machine = create_with(all, 3);
    CHECK(machine);
    size_t count;
    const SaturnNativeWrite *row = saturn_machine_native_writes(machine, &count) + L;
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER), *slave = saturn_machine_cpu_state(machine, SATURN_SLAVE);
    CHECK(count == 3);

    // Another module patches an entry between two calls: the second one returns at once.
    CHECK(boot(machine, &(Arguments){.r = {RTS, 0, L_ENTRY, 0, L_ENTRY}, .entry = A_CALLS}, NULL) && settle(machine));
    CHECK(master->r[10] == 1 && master->r[8] == 1 && stayed_native(machine, SATURN_MASTER));
    CHECK(counts(row, 0, 0, 0, 0) && row->live == 1 && peek(machine, L_ENTRY, 2) == RTS);
    CHECK(recorded(machine, L_ENTRY, NOP, RTS, SATURN_CODE_STORE_LIVE, SATURN_WRITER_MASTER, A_CALLS + 6, 1));
    CHECK(boot(machine, &(Arguments){.r = {RTS, 0, L_ENTRY, NOP, L_ENTRY}, .entry = A_CALLS_UNDO}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && counts(row, 0, 0, 0, 0) && row->live == 2);
    // The same value again is recorded, and is no change.
    CHECK(boot(machine, &(Arguments){.r = {NOP, 0, L_ENTRY, NOP, L_ENTRY}, .entry = A_CALLS_UNDO}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && row->live == 0);
    CHECK(recorded(machine, L_ENTRY, NOP, NOP, SATURN_CODE_STORE_SAME, SATURN_WRITER_MASTER, A_CALLS_UNDO + 8, 1));

    // The module's own store, right before the word it changes.
    for (unsigned i = 0; i < MIRRORS; ++i) {
        CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, L_SELF_NEXT | mirrors[i]}, .entry = L_SELF}, NULL) && settle(machine));
        CHECK(master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && counts(row, 0, 0, 0, 0) && row->live == 1);
        CHECK(recorded(machine, L_SELF_NEXT, MOV_1, MOV_2, SATURN_CODE_STORE_LIVE, SATURN_WRITER_MASTER, L_SELF, 1));
    }
    // Only the opcode byte of a branch.
    for (unsigned on_true = 0; on_true < 2; ++on_true) {
        CHECK(boot(machine, &(Arguments){.r = {on_true ? 0x89 : 0x8b, 0, L_BYTE_NEXT}, .entry = L_BYTE}, NULL) && settle(machine));
        CHECK(master->r[10] == 1 + on_true && stayed_native(machine, SATURN_MASTER) && row->live == on_true);
    }
    // In the slot of RTS.
    CHECK(boot(machine, &(Arguments){.r = {MOV_2, 0, L_SLOT_NEXT, 0, L_SLOT}, .entry = A_CALLS}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && counts(row, 0, 0, 0, 0) && row->live == 1);

    // Any other value takes the module away like every code write. Its own store waits for the interpreter.
    CHECK(boot(machine, &(Arguments){.r = {OTHER, 0, L_SELF_NEXT}, .entry = L_SELF}, NULL) && settle(machine));
    SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(master->r[10] == 3 && counts(row, 1, 0, 1, 0) && row->live == 0 && accounted(&stats));
    CHECK(stats.native_steps == 0 && stats.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == 5);
    CHECK(recorded(machine, L_SELF_NEXT, MOV_1, OTHER, SATURN_CODE_STORE_BREAK, SATURN_WRITER_MASTER, L_SELF, 1));
    // So does the other byte of a word with one live byte.
    CHECK(boot(machine, &(Arguments){.r = {0, 0, L_BYTE_NEXT + 1}, .entry = L_BYTE}, NULL) && settle(machine));
    CHECK(master->r[10] == 1 && counts(row, 1, 0, 1, 0));
    // A declared value brings the module back, also when it is not the one it held before.
    CHECK(boot(machine, &(Arguments){.r = {OTHER, 0, L_CALL_NEXT, MOV_2, A_PATCH_UNDO}, .entry = L_CALL}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && counts(row, 1, 1, 0, 1));
    // Every writer is on record, also while the module is away.
    CHECK(recorded(machine, L_CALL_NEXT, MOV_1, OTHER, SATURN_CODE_STORE_BREAK, SATURN_WRITER_MASTER, A_PATCH_UNDO, 1));
    CHECK(recorded(machine, L_CALL_NEXT, OTHER, MOV_2, SATURN_CODE_STORE_UNBOUND, SATURN_WRITER_MASTER, A_PATCH_UNDO + 4, 1));

    // One SH-2 patches the loop the other is parked in.
    const Arguments release = {.r = {MOV_2, 0, L_WAIT_NEXT, 0, 0, FLAG_1, FLAG_2}, .entry = A_RELEASE};
    const Arguments wait = {.r = {[5] = FLAG_1, [6] = FLAG_2}, .entry = L_WAIT};
    for (unsigned writer = 0; writer < 2; ++writer) {
        CHECK(writer == SATURN_MASTER ? boot(machine, &release, &wait) : boot(machine, &wait, &release));
        CHECK(settle(machine) && (writer ? master : slave)->r[10] == 2);
        CHECK(stayed_native(machine, SATURN_MASTER) && stayed_native(machine, SATURN_SLAVE));
        CHECK(counts(row, 0, 0, 0, 0) && row->live == 1);
        CHECK(recorded(machine, L_WAIT_NEXT, MOV_1, MOV_2, SATURN_CODE_STORE_LIVE, writer ? SATURN_WRITER_SLAVE : SATURN_WRITER_MASTER,
                       A_RELEASE + 6, 1));
    }

    // The SCU's transfer and the SH-2's own.
    CHECK(boot(machine, &(Arguments){.r = {0, DMA_WORD, L_DMA_NEXT, 4, 0, 0x101, 0x101, 7, 0x25fe0000}, .entry = L_DMA}, NULL));
    CHECK(settle(machine) && master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && counts(row, 0, 0, 0, 0) && row->live == 1);
    CHECK(recorded(machine, L_DMA_NEXT, MOV_1, MOV_2, SATURN_CODE_STORE_LIVE, SATURN_WRITER_SCU_DMA, 0, 1));
    CHECK(boot(machine, &(Arguments){.r = {0, DMA_WORD, L_DMAC_NEXT, 1, 0, 0x601, 0xffffffb0, 1, 0xffffff80, 0xffffea02},
                                     .entry = L_DMAC}, NULL) && settle(machine));
    CHECK(master->r[10] == 2 && stayed_native(machine, SATURN_MASTER) && counts(row, 0, 0, 0, 0) && row->live == 1);
    CHECK(recorded(machine, L_DMAC_NEXT, MOV_1, MOV_2, SATURN_CODE_STORE_LIVE, SATURN_WRITER_MASTER_DMAC, 0, 1));

    // Mods. A store is judged whole: neither byte of SHAR over NOP makes a declared word alone.
    CHECK(boot(machine, NULL, &wait));
    for (unsigned i = 0; i < 1000000 && !peek(machine, FLAG_1, 4); ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(saturn_machine_mod_begin(machine) && poke(machine, L_ENTRY, SHAR, 2) && poke(machine, L_WAIT_NEXT, MOV_2, 2));
    // A whole image with other declared values is the same module.
    uint8_t image[sizeof(code_l)];
    CHECK(saturn_machine_mod_read(machine, CODE_L, image, sizeof(image)));
    put_word(image, RTS);
    put_word(image + L_SLOT_NEXT - CODE_L, MOV_2);
    CHECK(saturn_machine_mod_write(machine, CODE_L, image, sizeof(image)) && poke(machine, FLAG_2, 1, 4));
    saturn_machine_mod_finish(machine, true);
    CHECK(settle(machine) && slave->r[10] == 2 && stayed_native(machine, SATURN_SLAVE) && counts(row, 0, 0, 0, 0) && row->live == 4);
    CHECK(recorded(machine, L_ENTRY, NOP, SHAR, SATURN_CODE_STORE_LIVE, SATURN_WRITER_MOD, 0, 1));
    CHECK(boot(machine, NULL, &wait));
    for (unsigned i = 0; i < 1000000 && !peek(machine, FLAG_1, 4); ++i)
        CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
    CHECK(saturn_machine_mod_begin(machine) && poke(machine, L_WAIT_NEXT, OTHER, 2) && poke(machine, FLAG_2, 1, 4));
    saturn_machine_mod_finish(machine, true);
    CHECK(settle(machine) && slave->r[10] == 3 && counts(row, 1, 0, 1, 0));

    // Loaded with other declared values, it is the module from the start. With any other word it is not.
    const struct { uint32_t address; uint16_t word; bool native; uint32_t r10; } loads[] = {
        {L_ENTRY, RTS, true, 0}, {L_BYTE_NEXT, 0x8901, true, 1}, {L_ENTRY, OTHER, false, 4}, {L_BYTE_NEXT, 0x8b03, false, 1},
        {L_SLOT, NOP, false, 1}
    };
    for (unsigned i = 0; i < sizeof(loads) / sizeof(*loads); ++i) {
        CHECK(boot(machine, &(Arguments){.entry = L_ENTRY}, NULL));
        CHECK(saturn_machine_mod_begin(machine) && poke(machine, loads[i].address, loads[i].word, 2));
        saturn_machine_mod_finish(machine, true);
        CHECK(settle(machine) && master->r[10] == loads[i].r10);
        stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(accounted(&stats) && (loads[i].native ? stayed_native(machine, SATURN_MASTER) :
                                    stats.native_steps == 0 && stats.fallback_episodes == 1));
    }
    saturn_machine_destroy(machine);

    // What a module may declare.
    static SaturnFunctionImages units;
    static const uint16_t values[] = {NOP, RTS}, apart[] = {NOP, 0x010b};
    static const Sh2FunctionLiveWord bad[] = {
        {1, 0xffff, 2, values}, {8, 0xffff, 2, values}, {2, 0xffff, 2, values}, {0, 0x0ff0, 2, values}, {0, 0xffff, 0, values},
        {0, 0xffff, 2, NULL}, {0, 0x00ff, 2, apart}
    };
    static const Sh2FunctionCodeRange split[] = {{0, 2}, {4, 4}};
    Sh2FunctionCode unit = self_writer_module;
    const Sh2FunctionCode *const single[] = {&unit};
    unit.code = split;
    unit.code_count = 2;
    unit.live_count = 1;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        unit.live = &bad[i];
        CHECK(!saturn_function_images_set(&units, single, 1));
    }
    static const Sh2FunctionLiveWord twice[] = {{4, 0xffff, 2, values}, {4, 0xffff, 2, values}}, good = {4, 0xffff, 2, values};
    unit.live = twice;
    unit.live_count = 2;
    CHECK(!saturn_function_images_set(&units, single, 1));
    unit.live = &good;
    unit.live_count = 1;
    CHECK(saturn_function_images_set(&units, single, 1));
    unit.base = 0;
    unit.size = SATURN_BIOS_SIZE;
    unit.first_entry = 0;
    CHECK(!saturn_function_images_set(&units, single, 1)); // The firmware ROM.
    unit.live_count = 0;
    CHECK(saturn_function_images_set(&units, single, 1));
    saturn_function_images_free(&units);
    return 0;
}

/* The record is bounded, and says so. */
static int store_record(void)
{
    static SaturnCodeWrites writes;
    SaturnCodeWrite store = {.address = CODE_A, .before = 1, .after = 1, .pc = A_PATCH, .pc_state = SATURN_WRITER_PC_KNOWN, .hits = 1};
    for (unsigned i = 0; i < 2 * SATURN_CODE_QUIET_WORDS; ++i, store.address += 2)
        saturn_code_writes_add(&writes, &store);
    CHECK(writes.count == SATURN_CODE_QUIET_WORDS && writes.quiet_lost == SATURN_CODE_QUIET_WORDS && !writes.lost);
    // A writer that has used up its share does not take another's.
    store.pc += 2;
    saturn_code_writes_add(&writes, &store);
    CHECK(writes.count == SATURN_CODE_QUIET_WORDS + 1 && writes.rows[SATURN_CODE_QUIET_WORDS].pc == A_PATCH + 2);
    store.after = 2;
    for (unsigned i = 0; i < SATURN_CODE_WRITE_ROWS; ++i, store.address += 2)
        saturn_code_writes_add(&writes, &store);
    CHECK(writes.count == SATURN_CODE_WRITE_ROWS && writes.lost == SATURN_CODE_QUIET_WORDS + 1);
    // Rows that exist go on counting.
    store.address -= 2 * SATURN_CODE_WRITE_ROWS;
    store.last_field = 9;
    saturn_code_writes_add(&writes, &store);
    CHECK(writes.lost == SATURN_CODE_QUIET_WORDS + 1 && writes.rows[SATURN_CODE_QUIET_WORDS + 1].hits == 2 &&
          writes.rows[SATURN_CODE_QUIET_WORDS + 1].last_field == 9);
    return 0;
}

static bool copied;

/* A lifted copy loop, which returns without copying when the machine leaves the loop to the guest. */
static Sh2FunctionResult copier(Sh2FunctionContext *context)
{
    Sh2FunctionResult result;
    copied = saturn_function_linear_copy(context, &result);
    if (copied)
        return result;
    context->pending_instructions += 2;
    context->pc = context->registers.pr;
    return SH2_FUNCTION_RETURNED;
}

/* What native code reads and runs through a repeat of its addresses. */
static int native_mirrors(void)
{
    enum { COPIER = 0x06010300, VALUE = (uint32_t)MOV_2 << 16 | 0x000b };
    static const Sh2Function copier_index[] = {copier};
    static Sh2FunctionCode copier_module = {
        .base = COPIER, .size = 4, .alias_mask = 0x20000000, .first_entry = COPIER,
        .index_words = 1, .index = copier_index, .code = &short_code, .code_count = 1
    };
    static const uint8_t code[] = {0x00, 0x0b, 0x00, 0x09};
    copier_module.code_hash = sh2_function_hash_bytes(SH2_FUNCTION_HASH_SEED, code, sizeof(code));
    const Sh2FunctionCode *const all[] = {&fallback_a_image, &fallback_b_image, &copier_module};
    SaturnMachine *machine = create();
    CHECK(machine && saturn_machine_set_function_code(machine, all, 3));
    const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
    static const struct { uint32_t destination, source; bool lifted; } copies[] = {
        {0, 0, true}, {0x10000000, 0x38000000, true}, {0, 0xc0000000, false}, {0xc0000000, 0, false}, {0x80000000, 0, false}
    };
    for (unsigned i = 0; i < sizeof(copies) / sizeof(*copies); ++i) {
        copied = !copies[i].lifted;
        CHECK(boot(machine, &(Arguments){.r = {[4] = FLAG_1 | copies[i].destination, DMA_WORD | copies[i].source, 4},
                                         .entry = COPIER}, NULL));
        CHECK(saturn_machine_mod_begin(machine) && poke(machine, COPIER, 0x000b0009, 4));
        saturn_machine_mod_finish(machine, true);
        CHECK(settle(machine) && copied == copies[i].lifted);
        CHECK(peek(machine, FLAG_1, 4) == (copied ? VALUE : 0));
    }

    // The wait loop's own loads and stores are native. It ends because its two flags are one word.
    for (unsigned i = 0; i < MIRRORS; ++i) {
        CHECK(boot(machine, &(Arguments){.r = {[5] = FLAG_1, FLAG_1 | mirrors[i]}, .entry = B_WAIT}, NULL) && settle(machine));
        const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(master->r[1] == (FLAG_1 | mirrors[i]) && master->r[10] == 1 && stats.native_steps == 7 && accounted(&stats));
    }

    // Images know their two canonical addresses only, so code in a repeat runs on the interpreter.
    CHECK(boot(machine, &(Arguments){.r = {[4] = B_LEAF | 0x10000000}, .entry = A_JUMP}, NULL) && settle(machine));
    const SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
    CHECK(master->r[9] == 1 && stats.native_steps == 2 && accounted(&stats));
    CHECK(stats.interpreted_by_reason[SATURN_MISS_UNBOUND_INDIRECT] >= 3);
    saturn_machine_destroy(machine);
    return 0;
}

/* Boot with both overlays in storage, one of them loaded or none, and A_LOAD's list. */
static bool boot_overlays(SaturnMachine *machine, const uint16_t *loaded, const uint32_t (*loads)[4], unsigned load_count,
                          const Arguments *master, const Arguments *slave)
{
    if (!boot(machine, master, slave) || !saturn_machine_mod_begin(machine))
        return false;
    bool ok = true;
    for (unsigned i = 0; i < sizeof(code_x) / sizeof(*code_x); ++i)
        ok &= poke(machine, STORE_X + 2 * i, code_x[i], 2) && poke(machine, STORE_Y + 2 * i, code_y[i], 2) &&
              (!loaded || poke(machine, OVERLAY + 2 * i, loaded[i], 2));
    for (unsigned i = 0; i < load_count; ++i)
        for (unsigned j = 0; j < 4; ++j)
            ok &= poke(machine, LOADS + 16 * i + 4 * j, loads[i][j], 4);
    ok &= poke(machine, LOADS + 16 * load_count, 0, 4);
    saturn_machine_mod_finish(machine, true);
    return ok;
}

/* Two modules for one span, each native exactly while its own bytes are there. */
static int overlays(void)
{
    enum { SIZE = sizeof(code_x), DELAY = 0x400 };
    static const uint32_t swaps[][4] = {
        {STORE_X, OVERLAY, SIZE, OVERLAY}, {STORE_Y, OVERLAY, SIZE, OVERLAY}, {STORE_Y, OVERLAY, SIZE, OVERLAY},
        {STORE_X, OVERLAY, SIZE, OVERLAY}, {STORE_Y, OVERLAY, SIZE, Y_ONLY}
    };
    static const uint32_t away_and_back[][4] = {{STORE_Y, OVERLAY, SIZE, OVERLAY}, {STORE_X, OVERLAY, SIZE, OVERLAY}};
    static const uint32_t late[][4] = {{STORE_X, STORE_X, DELAY, A_LEAF}, {STORE_Y, OVERLAY, SIZE, OVERLAY}};
    _Static_assert(sizeof(code_x) == sizeof(code_y), "the overlays replace each other");
    for (unsigned order = 0; order < 2; ++order) {
        const Sh2FunctionCode *const code[] = {&fallback_a_image, &fallback_b_image,
                                               order ? &fallback_y_image : &fallback_x_image,
                                               order ? &fallback_x_image : &fallback_y_image};
        SaturnMachine *machine = create_with(code, 4);
        CHECK(machine && !saturn_machine_record_code_window(machine, OVERLAY, 0x100)); // Preparation only.
        size_t count;
        const SaturnNativeWrite *writes = saturn_machine_native_writes(machine, &count);
        const SaturnNativeWrite *x = &writes[2 + order], *y = &writes[3 - order];
        const Sh2State *master = saturn_machine_cpu_state(machine, SATURN_MASTER);
        const Sh2State *slave = saturn_machine_cpu_state(machine, SATURN_SLAVE);

        // Loaded byte by byte, X, Y, Y again, X and Y each run natively at the shared entry and their own.
        CHECK(boot_overlays(machine, NULL, swaps, 5, &(Arguments){.r = {[13] = LOADS}, .entry = A_LOAD}, NULL) && settle(machine));
        CHECK(master->r[8] == (1 << 8 | 2 << 6 | 2 << 4 | 1 << 2 | 3) && master->r[10] == 2);
        SaturnCpuStats stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(stats.fallback_episodes == 2 && stats.interpreted_by_reason[SATURN_MISS_MODULE_MISMATCH] == 0 && accounted(&stats));
        CHECK(stats.native_steps == 1 + 5 * (6 + 5 * SIZE + 2 + 3 + 4) + 3 + 3);
        CHECK(counts(x, 2, 2, 0, 1) && counts(y, 1, 1, 0, 1));

        // Y replaces X beneath X's own frame: the return runs Y's code, and none of X's.
        CHECK(boot_overlays(machine, code_x, swaps + 1, 1, &(Arguments){.r = {[4] = A_LOAD, [13] = LOADS}, .entry = X_CALL}, NULL) &&
              settle(machine));
        stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(master->r[9] == 2 && master->r[10] == 2 && counts(x, 1, 1, 1, 0) && counts(y, 0, 0, 0, 0));
        CHECK(stats.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == 5 && accounted(&stats));

        // X is back before the return, so its frame goes on. Y ran natively in between.
        CHECK(boot_overlays(machine, code_x, away_and_back, 2, &(Arguments){.r = {[4] = A_LOAD, [13] = LOADS}, .entry = X_CALL}, NULL) &&
              settle(machine));
        stats = saturn_machine_cpu_stats(machine, SATURN_MASTER);
        CHECK(master->r[8] == (2 << 2 | 1) && master->r[10] == 1 && stats.fallback_episodes == 2);
        CHECK(counts(x, 1, 1, 0, 1) && counts(y, 1, 1, 0, 0));

        // One transfer replaces the whole overlay.
        CHECK(boot_overlays(machine, code_x, NULL, 0, &(Arguments){.r = {0, STORE_Y, OVERLAY, SIZE, A_DMA, 0x102, 0x101, 7, 0x25fe0000},
                                                                  .entry = X_CALL}, NULL) && settle(machine));
        CHECK(master->r[10] == 2 && counts(x, 1, 1, 1, 0) && x->writer == SATURN_WRITER_SCU_DMA);

        // The other SH-2 loops in X while it is replaced.
        CHECK(boot_overlays(machine, code_x, late, 2, &(Arguments){.r = {[13] = LOADS}, .entry = A_LOAD},
                            &(Arguments){.r = {[5] = FLAG_1, [6] = FLAG_2}, .entry = X_WAIT}) && settle(machine));
        stats = saturn_machine_cpu_stats(machine, SATURN_SLAVE);
        CHECK(slave->r[10] == 2 && master->r[9] == 2 && counts(x, 1, 1, 1, 0) && accounted(&stats));
        CHECK(stats.interpreted_by_origin[SATURN_MISS_CODE_WRITE] == stats.interpreted_by_reason[SATURN_MISS_CODE_WRITE]);
        CHECK(saturn_machine_cpu_stats(machine, SATURN_MASTER).fallback_episodes == 2);
        saturn_machine_destroy(machine);
    }
    return 0;
}

/* The two SH-2s take turns at the same clocks, whether their program is interpreted, compiled, or compiled with an entry at every turn. */
static int same_turns(void)
{
    enum { TURNS = 6000, ROUNDS = 60 };
    static const Sh2FunctionCode *const none[] = {&fallback_a_image}, *const compiled[] = {&fallback_a_image, &fallback_m_image},
                                       *const divided[] = {&fallback_a_image, &fallback_n_image};
    static const struct { const Sh2FunctionCode *const *code; size_t count; } runs[] = {{none, 1}, {compiled, 2}, {divided, 2}};
    static uint64_t turns[TURNS][2];
    uint32_t counted = 0;
    for (unsigned run = 0; run < sizeof(runs) / sizeof(*runs); ++run) {
        SaturnMachine *machine = create_with(runs[run].code, runs[run].count);
        CHECK(machine);
        const Arguments master = {.r = {[7] = ROUNDS, 0x06003000, DMA_WORD, 0, FLAG_1, 0x2010001f, 0x20100063}, .entry = CODE_M};
        const Arguments slave = {.r = {[7] = ROUNDS + 7, 0x06003100, DMA_WORD, 0, FLAG_1, 0x2010001f, 0x20100063}, .entry = CODE_M};
        CHECK(boot(machine, &master, &slave));
        const Sh2State *cpu[] = {saturn_machine_cpu_state(machine, SATURN_MASTER), saturn_machine_cpu_state(machine, SATURN_SLAVE)};
        for (unsigned i = 0; i < TURNS; ++i) {
            CHECK(saturn_machine_step(machine) == SH2_STEP_OK);
            for (unsigned j = 0; j < 2; ++j) {
                const uint64_t clocks = saturn_machine_cpu_stats(machine, j).elapsed_clocks;
                if (run && turns[i][j] != clocks) {
                    fprintf(stderr, "run %u, turn %u: %s at clock %llu, interpreted at %llu, near %08x\n", run, i, j ? "slave" : "master",
                            (unsigned long long)clocks, (unsigned long long)turns[i][j], (unsigned)cpu[j]->pc);
                    return 1;
                }
                turns[i][j] = clocks;
            }
        }
        CHECK(cpu[0]->sleeping && cpu[1]->sleeping);
        CHECK(cpu[0]->r[10] == ROUNDS + 3 * (ROUNDS / 2) && cpu[1]->r[10] == ROUNDS + 7 + 3 * ((ROUNDS + 7 + 1) / 2));
        CHECK(!run || saturn_machine_cpu_stats(machine, SATURN_MASTER).native_steps > 40 * ROUNDS);
        CHECK(!run || peek(machine, FLAG_1, 4) == counted);
        counted = peek(machine, FLAG_1, 4);
        saturn_machine_destroy(machine);
    }
    return 0;
}

int main(void)
{
    return same_turns() || module_writes() || module_proofs() || module_overlap() || store_record() || overlays() || live_words() || arrival_table() || arrivals() || fallback_accounting() || write_outside() || write_beneath() ||
           write_across_cpus() || write_by_transfer() || write_before_interrupt() ||
           write_after_handoff() || native_mirrors();
}
