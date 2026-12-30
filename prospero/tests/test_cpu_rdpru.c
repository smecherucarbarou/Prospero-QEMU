/* Host fixture for test_cpu_rdpru.py. The virtual TSC advances only on demand. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { R_EAX, R_ECX, R_EDX, R_FS, R_GS };
enum { HF_CS64_MASK = 16, HF_CPL_MASK = 3, CR4_TSD_MASK = 4 };
typedef enum { X86_MSR_NOT_MINE, X86_MSR_OK, X86_MSR_GP } X86MsrResult;
typedef union { uint64_t q[8]; uint32_t l[16]; uint8_t b[64]; } ZMMReg;
#define ZMM_Q(i) q[i]
#define ZMM_L(i) l[i]
#define ZMM_B(i) b[i]

typedef struct {
    uint64_t regs[16], cr[5], hflags, eip, ticks, tsc_offset, ps5lab_tsc_offset;
    struct { uint64_t base; } segs[6];
    ZMMReg xmm_regs[16];
    uint64_t prospero_mperf_offset, prospero_aperf_offset, prospero_vm_cr;
    uint64_t ps5lab_sony_control, ps5lab_sony_bank[8], ps5lab_debugctl;
    uint64_t ps5lab_lastbranch_from, ps5lab_lastbranch_to;
    uint64_t ps5lab_lastint_from, ps5lab_lastint_to;
} CPUX86State;
typedef struct {
    CPUX86State env;
    bool vcpu_dirty, ps5lab_sony_msr, ps5lab_amd_lbr;
    uint32_t ps5lab_p0_mhz;
} X86CPU, CPUState;
#define X86_CPU(cpu) (cpu)
#define cpu_get_tsc(env) ((env)->ticks)
#define MIN(x, y) ((x) < (y) ? (x) : (y))
/* Only RDPRU and the two performance MSRs may execute in this fixture. */
#define muldiv64(...) (abort(), 0)
static int cpu_memory_rw_debug(CPUState *cpu, uint64_t addr, void *buf,
                               unsigned len, bool write)
{
    abort();
}
static void whpx_sha_compute(unsigned op, ...)
{
    abort();
}
#include "cpu.inc"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d failed: %s\n", __LINE__, #expr); return 1; \
} } while (0)

static int read_counter(X86CPU *cpu, uint64_t rcx, uint64_t expected, bool ud)
{
    const uint8_t insn[] = { 0x0f, 0x01, 0xfd };
    CPUX86State *env = &cpu->env;
    uint64_t rip = env->eip;
    const char *name;

    cpu->vcpu_dirty = false;
    env->regs[R_ECX] = rcx;
    env->regs[R_EAX] = env->regs[R_EDX] = UINT64_MAX;
    name = whpx_emulate_zen(cpu, env, insn, sizeof(insn));
    CHECK(env->regs[R_ECX] == rcx);
    if (ud) {
        CHECK(!name && !cpu->vcpu_dirty && env->eip == rip);
        CHECK(env->regs[R_EAX] == UINT64_MAX && env->regs[R_EDX] == UINT64_MAX);
    } else {
        CHECK(name && !strcmp(name, "rdpru") && cpu->vcpu_dirty);
        CHECK(env->eip == rip + sizeof(insn));
        CHECK(env->regs[R_EAX] == (uint32_t)expected);
        CHECK(env->regs[R_EDX] == expected >> 32);
    }
    return 0;
}

int main(void)
{
    X86CPU cpu = { .ps5lab_sony_msr = true };
    CPUX86State *env = &cpu.env;
    uint64_t m = UINT64_C(0x9abcdef012345678), a = UINT64_MAX - 2;
    int errors = 0;

    env->hflags = HF_CS64_MASK | 3;
    env->ticks = 100;
    env->tsc_offset = 7;
    env->ps5lab_tsc_offset = 13;
    CHECK(x86_ps5lab_wrmsr(&cpu, 0xe7, m) == X86_MSR_OK);
    CHECK(x86_ps5lab_wrmsr(&cpu, 0xe8, a) == X86_MSR_OK);
    errors += read_counter(&cpu, 0, m, false);
    errors += read_counter(&cpu, 1, a, false);
    env->ticks += 5;
    errors += read_counter(&cpu, UINT64_C(1) << 32, m + 5, false);
    errors += read_counter(&cpu, UINT64_MAX << 32 | 1, a + 5, false);
    errors += read_counter(&cpu, 2, 0, false);
    errors += read_counter(&cpu, UINT64_MAX, 0, false);
    env->cr[4] = CR4_TSD_MASK;
    errors += read_counter(&cpu, 0, 0, true);
    env->hflags = HF_CS64_MASK;
    errors += read_counter(&cpu, 1, a + 5, false);
    cpu.ps5lab_sony_msr = false;
    errors += read_counter(&cpu, 1, 125, false);
    fprintf(stderr, "RDPRU: %d/9 failed\n", errors);
    return errors != 0;
}
