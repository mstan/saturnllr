/* Run one missing instruction on the existing board bus and hand control
 * straight back to the native dispatcher. Musashi owns execution only
 * during this call. The board continues to own interrupt delivery and time. */
#include "m68k_step.h"
#include "m68kcpu.h"
#include <stdbool.h>
#include <stdatomic.h>

static atomic_flag core_busy = ATOMIC_FLAG_INIT;

static M68kStepContext *active;
static uint16_t entry_sr;
static bool first_fetch;

unsigned int m68k_read_memory_8(unsigned int address)
{ return m68k_step_read8(active, address); }

unsigned int m68k_read_memory_16(unsigned int address)
{ return m68k_step_read16(active, address); }

unsigned int m68k_read_memory_32(unsigned int address)
{ return m68k_step_read32(active, address); }

unsigned int m68k_read_immediate_16(unsigned int address)
{
    if (first_fetch && address == active->state.instruction_pc) {
        first_fetch = false;
        return active->state.fault_opcode;
    }
    return m68k_step_fetch16(active, address);
}

unsigned int m68k_read_immediate_32(unsigned int address)
{
    const unsigned hi = m68k_step_fetch16(active, address);
    return hi << 16 | m68k_step_fetch16(active, address + 2u);
}

unsigned int m68k_read_pcrelative_8(unsigned int address)
{ return m68k_step_read8(active, address); }

unsigned int m68k_read_pcrelative_16(unsigned int address)
{ return m68k_step_read16(active, address); }

unsigned int m68k_read_pcrelative_32(unsigned int address)
{ return m68k_step_read32(active, address); }

void m68k_write_memory_8(unsigned int address, unsigned int value)
{ m68k_step_write8(active, address, (uint8_t)value); }

void m68k_write_memory_16(unsigned int address, unsigned int value)
{ m68k_step_write16(active, address, (uint16_t)value); }

void m68k_write_memory_32(unsigned int address, unsigned int value)
{ m68k_step_write32(active, address, value); }

void m68k_write_memory_32_pd(unsigned int address, unsigned int value)
{
    m68k_step_write16(active, address + 2u, (uint16_t)value);
    m68k_step_write16(active, address, (uint16_t)(value >> 16));
}

static void reset_devices(void)
{ m68k_step_reset_devices(active); }

static void interpret(M68kStepContext *context)
{
    static m68ki_cpu_core initial;
    static bool initialized;
    if (!initialized) {
        m68k_init();
        m68k_set_cpu_type(M68K_CPU_TYPE_68000);
        m68k_set_reset_instr_callback(reset_devices);
        m68k_get_context(&initial);
        initialized = true;
    }
    m68k_set_context(&initial);
    M68kStepRegisters *r = &context->state.regs;
    m68k_set_reg(M68K_REG_SR, entry_sr);
    m68k_set_reg(M68K_REG_USP, r->USP);
    m68k_set_reg(M68K_REG_ISP, context->state.ssp);
    m68k_set_reg(M68K_REG_PC, context->state.instruction_pc);
    for (unsigned i = 0; i < 8; ++i) {
        m68k_set_reg((m68k_register_t)(M68K_REG_D0 + i), r->D[i]);
        m68k_set_reg((m68k_register_t)(M68K_REG_A0 + i), r->A[i]);
    }
    const int cycles = m68k_execute(1);
    if (cycles <= 0) {
        m68k_step_unimplemented(context);
        return;
    }
    for (unsigned i = 0; i < 8; ++i) {
        r->D[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_D0 + i));
        r->A[i] = m68k_get_reg(NULL, (m68k_register_t)(M68K_REG_A0 + i));
    }
    r->SR = (uint16_t)m68k_get_reg(NULL, M68K_REG_SR);
    r->PC = m68k_get_reg(NULL, M68K_REG_PC) & 0xffffffu;
    r->USP = m68k_get_reg(NULL, M68K_REG_USP);
    context->state.ssp = m68k_get_reg(NULL, M68K_REG_ISP);
    context->state.stopped = !!(m68ki_cpu.stopped & STOP_LEVEL_STOP);
    context->charge = (unsigned)cycles;
}

M68kStepResult saturn_m68k_interpret(M68kStepContext *context)
{
    /* Musashi has one global register file even when machines use different threads. */
    while (atomic_flag_test_and_set_explicit(&core_busy, memory_order_acquire)) {}
    active = context;
    first_fetch = true;
    entry_sr = context->state.regs.SR;
    /* The interpreter handles trace and synchronous exceptions together. */
    context->state.regs.SR &= (uint16_t)~0x8000u;
    const M68kStepResult result = m68k_step_execute_live(context, interpret);
    if (result != M68K_STEP_OK)
        context->state.regs.SR = entry_sr;
    active = NULL;
    atomic_flag_clear_explicit(&core_busy, memory_order_release);
    return result;
}
