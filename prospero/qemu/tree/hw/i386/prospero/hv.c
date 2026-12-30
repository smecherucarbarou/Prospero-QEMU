/*
 * Prospero hypervisor-call model (VMMCALL from the guest kernel).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The 07.00 kernel runs as an SVM guest of a Sony hypervisor and issues
 * VMMCALL with a selector in RAX.  This device stands in for that
 * hypervisor.  Only selectors whose register contract is observed in the
 * original kernel wrappers are implemented:
 *
 *   0x14  TMR reservation    EBX=id RCX=base RDX=length        -> RAX=0
 *   0x15  hv_restore_pt_tmr  EBX=id                            -> RAX=0
 *         (name from the 07.00 kernel, 806718c0: after "connect SBL" it
 *         restores ids 0x14,0x16,0x17,0x19,0x1a; psp_mbox_map_tmr calls
 *         it after a failed PSP map).  The hypervisor puts the host page
 *         tables of that TMR back to normal.  This model enforces no TMR
 *         in nested paging, so page tables are always normal: any id in
 *         range succeeds, and an uncommitted reservation of that id is
 *         dropped.  EXPERIMENTAL approximation (protection not modelled).
 *   0x1F  CPUID identity     no arguments                      -> RAX=0
 *   0x0F  start CPU          EDX=APIC id RCX=entry RBX=CR3     -> RAX=0
 *         (callers 80a55462 and 805d22e9 pass a kernel entry and the
 *         current CR3; the entry, 803b4220, is 64-bit code using
 *         RIP-relative addressing that loads its own GDT, CS 8, stack,
 *         CR0/CR4/CR3.  The hypervisor therefore starts the AP directly in
 *         long mode with paging on.  EXPERIMENTAL: the exact initial AP
 *         state the Sony hypervisor provides is not known; this one is
 *         the minimum the entry code requires: CR0 PE|ET|NE|WP|PG, CR4
 *         PAE, EFER LME|LMA|NXE|SCE, CR3 as given, flat 64-bit CS 0x8 and
 *         data 0x10 caches, RFLAGS 2, all GPRs 0.)
 *   0x10  AP disable startup no arguments                      -> RAX=0
 *         (name from the kernel's panic text at 80a5541e, issued after
 *         all APs were started).  Recorded; the model does not lock out
 *         later 0x0F calls (the resume path 805d1ef0 starts APs and then
 *         issues 0x10 again).
 *   0x06-0x09, 0x0A-0x0C  IOMMU mediation (EXPERIMENTAL stubs)
 *         The kernel's iommu driver does not program the IOMMU itself; it
 *         hands guest buffers to the hypervisor (0x06, panic text
 *         "hv_iommu_set_guest_buffers", RBX/RCX/RDX physical addresses,
 *         results in RDX/ECX), submits work (0x07-0x09, 0x0C), polls
 *         completion with 0x0A (0 = done) and reads event-log state with
 *         0x0B (hv_iommu_check_evlog_regs: RBX/RCX/RDX in and out).  In
 *         this platform the IOMMU does no DMA remapping (QEMU AMD IOMMU,
 *         dma-remap off), so mediated operations have nothing to do: they
 *         complete at once, 0x06 returns RDX=0/ECX=0, 0x0B returns its
 *         inputs (no new events).  Recorded in the call log.
 *
 * 0x1F asks the hypervisor to present a fixed CPU identity.  Here the
 * identity is the configured QEMU CPU model; it never changes at runtime,
 * so no CPUID interception is installed.  This is a declared platform
 * choice, not a recovered Sony identity.
 *
 * Every other selector, any argument outside the observed contract and
 * any VMMCALL from CPL>0 is an unknown contract: by default the vCPU is
 * halted and the VM paused with the reason in the "blocker" property
 * ("unsupported=ud" raises #UD instead).  No other guest state is touched:
 * only RAX changes; RIP advances past the 3-byte instruction.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/qdev.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "hw/i386/prospero.h"
#include "cpu.h"
#include "hw/i386/apic.h"
#include "hw/core/cpu.h"
#include "system/hw_accel.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoHv, PROSPERO_HV)

#define HV_LOG_DEPTH 16

typedef struct HvLogEntry {
    uint64_t rip, rax, rbx, rcx, rdx, result;
} HvLogEntry;

struct ProsperoHv {
    DeviceState parent_obj;
    uint32_t restores;
    uint32_t ap_starts;
    uint32_t ap_startup_disabled;
    uint32_t iommu_ops;
    uint64_t iommu_buffers[3];
    char *unsupported;          /* "stop" or "ud" */
    bool stopped;
    bool identity_requested;
    uint64_t calls;
    uint64_t unsupported_calls;
    char *blocker;              /* first PROSPERO_BLOCKERS reasons, "; "-joined */
    uint32_t blockers;
    ProsperoTmr tmr[PROSPERO_TMR_SLOTS];
    HvLogEntry log[HV_LOG_DEPTH];
    uint32_t log_next;
};

static ProsperoHv *the_hv;

Object *prospero_hv_get(void)
{
    return the_hv ? OBJECT(the_hv) : NULL;
}

ProsperoTmr *prospero_hv_tmr(Object *obj, uint32_t id)
{
    ProsperoHv *s = PROSPERO_HV(obj);
    return id < PROSPERO_TMR_SLOTS ? &s->tmr[id] : NULL;
}

void prospero_hv_note_blocker(Object *obj, const char *fmt, ...)
{
    ProsperoHv *s = PROSPERO_HV(obj);
    va_list ap;

    g_autofree char *reason = NULL;
    char *joined;

    if (s->blockers >= 8) {
        return;                 /* bounded: the earliest reasons matter most */
    }
    va_start(ap, fmt);
    reason = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    qemu_log_mask(LOG_UNIMP, "prospero: blocker: %s\n", reason);
    joined = s->blocker ? g_strconcat(s->blocker, "; ", reason, NULL) : g_strdup(reason);
    g_free(s->blocker);
    s->blocker = joined;
    s->blockers++;
}

static bool hv_range_is_ram(uint64_t base, uint64_t len)
{
    MemoryRegionSection sec = memory_region_find(get_system_memory(), base, len);
    bool ok = sec.mr && memory_region_is_ram(sec.mr) &&
              int128_get64(sec.size) == len;

    if (sec.mr) {
        memory_region_unref(sec.mr);
    }
    return ok;
}

static void hv_record(ProsperoHv *s, CPUX86State *env, uint64_t result)
{
    HvLogEntry *e = &s->log[s->log_next++ % HV_LOG_DEPTH];

    e->rip = env->eip;
    e->rax = env->regs[R_EAX];
    e->rbx = env->regs[R_EBX];
    e->rcx = env->regs[R_ECX];
    e->rdx = env->regs[R_EDX];
    e->result = result;
}

static X86HypercallResult hv_unknown(ProsperoHv *s, CPUX86State *env,
                                     const char *why)
{
    s->unsupported_calls++;
    if (!s->stopped) {
        qemu_log_mask(LOG_UNIMP,
            "prospero-hv: unknown hypervisor contract: %s (rip=0x%016" PRIx64
            " rax=0x%" PRIx64 " rbx=0x%" PRIx64 " rcx=0x%" PRIx64
            " rdx=0x%" PRIx64 ")\n", why, (uint64_t)env->eip,
            (uint64_t)env->regs[R_EAX], (uint64_t)env->regs[R_EBX],
            (uint64_t)env->regs[R_ECX], (uint64_t)env->regs[R_EDX]);
        prospero_hv_note_blocker(OBJECT(s),
            "unknown hypervisor contract: %s (rip=0x%016" PRIx64
            " rax=0x%" PRIx64 " rbx=0x%" PRIx64 " rcx=0x%" PRIx64
            " rdx=0x%" PRIx64 ")", why, (uint64_t)env->eip,
            (uint64_t)env->regs[R_EAX], (uint64_t)env->regs[R_EBX],
            (uint64_t)env->regs[R_ECX], (uint64_t)env->regs[R_EDX]);
    }
    if (!g_strcmp0(s->unsupported, "ud")) {
        return X86_HYPERCALL_UNHANDLED;
    }
    if (!s->stopped) {
        s->stopped = true;
        qemu_system_vmstop_request_prepare();
        qemu_system_vmstop_request(RUN_STATE_PAUSED);
    }
    return X86_HYPERCALL_STOP;
}

typedef struct HvApStart {
    uint64_t rip, cr3;
} HvApStart;

static void hv_ap_start_work(CPUState *cs, run_on_cpu_data data)
{
    X86CPU *cpu = X86_CPU(cs);
    CPUX86State *env = &cpu->env;
    HvApStart *a = data.host_ptr;
    const uint32_t code = DESC_P_MASK | DESC_S_MASK | DESC_CS_MASK |
                          DESC_R_MASK | DESC_A_MASK | DESC_L_MASK | DESC_G_MASK;
    const uint32_t dat = DESC_P_MASK | DESC_S_MASK | DESC_W_MASK |
                         DESC_A_MASK | DESC_G_MASK | DESC_B_MASK;

    /* Hardware accelerators: fetch the AP's registers and mark them dirty
     * so the state set below is loaded on its next entry (no-op on TCG). */
    cpu_synchronize_state(cs);
    if (cpu->apic_state) {
        apic_sipi(cpu->apic_state);         /* leave wait-for-SIPI */
    }
    memset(env->regs, 0, sizeof(env->regs));
    cpu_load_efer(env, MSR_EFER_LME | MSR_EFER_LMA | MSR_EFER_NXE | MSR_EFER_SCE);
    cpu_x86_update_cr4(env, CR4_PAE_MASK);
    cpu_x86_update_cr3(env, a->cr3);
    cpu_x86_update_cr0(env, CR0_PE_MASK | CR0_ET_MASK | CR0_NE_MASK |
                       CR0_WP_MASK | CR0_PG_MASK);
    cpu_x86_load_seg_cache(env, R_CS, 0x8, 0, 0xffffffff, code);
    cpu_x86_load_seg_cache(env, R_SS, 0x10, 0, 0xffffffff, dat);
    cpu_x86_load_seg_cache(env, R_DS, 0x10, 0, 0xffffffff, dat);
    cpu_x86_load_seg_cache(env, R_ES, 0x10, 0, 0xffffffff, dat);
    env->eflags = 2;
    env->eip = a->rip;
    cs->halted = 0;
    g_free(a);
}

static X86HypercallResult hv_dispatch(X86CPU *cpu)
{
    ProsperoHv *s = the_hv;
    CPUX86State *env = &cpu->env;
    uint64_t selector = env->regs[R_EAX];
    uint32_t id = env->regs[R_EBX];
    uint64_t base = env->regs[R_ECX], len = env->regs[R_EDX];
    ProsperoTmr *t;

    s->calls++;
    if ((env->hflags & HF_CPL_MASK) != 0) {
        return hv_unknown(s, env, "VMMCALL from CPL>0");
    }
    switch (selector) {
    case 0x14:
        t = id < PROSPERO_TMR_SLOTS ? &s->tmr[id] : NULL;
        if (!t) {
            return hv_unknown(s, env, "TMR id outside observed range");
        }
        /* 13.20 bigapp DMEM TMRs (ids 0x1d..0x20) live above 4 GiB in 16 GiB
         * guest RAM; hv_range_is_ram() below bounds the range to real RAM. */
        if (!len || ((base | len) & 0xffff) || base + len < base) {
            return hv_unknown(s, env, "TMR range outside observed contract");
        }
        if (!hv_range_is_ram(base, len)) {
            return hv_unknown(s, env, "TMR range is not guest RAM");
        }
        if (t->reserved) {
            return hv_unknown(s, env, "TMR id already reserved");
        }
        *t = (ProsperoTmr) { .reserved = true, .base = base, .length = len };
        break;
    case 0x15:
        t = id < PROSPERO_TMR_SLOTS ? &s->tmr[id] : NULL;
        if (!t) {
            return hv_unknown(s, env, "TMR id outside observed range");
        }
        if (t->reserved && !t->committed) {
            memset(t, 0, sizeof(*t));
        }
        s->restores++;
        break;
    case 0x20:
        /*
         * 13.20 tmrMap (0xca8f0b -> smp_rendezvous_cpus -> 0x263618 ->
         * 0xc0a380): argumentless VMMCALL 0x20 on every other CPU to flush
         * nested/TMR TLBs after TMR map/unmap. This model enforces no TMR in
         * nested paging, so it is a no-op returning 0.
         */
        break;
    case 0x1f:
        s->identity_requested = true;
        break;
    case 0x04:
    case 0x05:
        /*
         * 13.20 kernel 0xc09e40 (VMMCALL 0x4) and 0xc09e60 (VMMCALL 0x5):
         * argumentless hypercall pair invoked around game-process scheduling
         * (e.g., 0x6e262f before updating MSR_TSC_AUX and gs:0x878).  No
         * hypervisor-enforced CPU mode switch is modelled here; return 0.
         */
        break;
    case 0x10:
        s->ap_startup_disabled++;
        qemu_log_mask(LOG_UNIMP, "prospero-hv: AP startup disabled (0x10)\n");
        break;
    case 0x06:
        s->iommu_buffers[0] = env->regs[R_EBX];
        s->iommu_buffers[1] = base;
        s->iommu_buffers[2] = len;
        prospero_hv_iommu_set_cmdbuf(s->iommu_buffers[1]);  /* RCX: softc+0x80 */
        qemu_log_mask(LOG_UNIMP, "prospero-hv: iommu guest buffers 0x%" PRIx64
                      " 0x%" PRIx64 " 0x%" PRIx64 "\n", s->iommu_buffers[0],
                      s->iommu_buffers[1], s->iommu_buffers[2]);
        env->regs[R_EDX] = 0;
        env->regs[R_ECX] = 0;
        break;
    case 0x07:                          /* attach device RBX */
        if (!prospero_hv_iommu_attach(id)) {
            return hv_unknown(s, env, "IOMMU attach: no free slot");
        }
        s->iommu_ops++;
        break;
    case 0x08:                          /* device RBX, PASID RCX, table RDX */
        if (!prospero_hv_iommu_set_root(id, base, len)) {
            return hv_unknown(s, env, "IOMMU page table outside observed contract");
        }
        s->iommu_ops++;
        break;
    case 0x13: {
        /*
         * lapic_ipi_raw (8078c520): an IPI whose delivery mode is NMI
         * (ICR & 0x700 == 0x400) is not written to the ICR but requested
         * with VMMCALL 0x13, RBX = destination APIC id.  The HV delivers
         * an NMI to that CPU.
         */
        CPUState *tc = cpu_by_arch_id(id);

        if (!tc) {
            return hv_unknown(s, env, "NMI IPI: no CPU with that APIC id");
        }
        {
            BQL_LOCK_GUARD();           /* hypercalls run without the BQL */
            cpu_interrupt(tc, CPU_INTERRUPT_NMI);
        }
        break;
    }
    case 0x12:
        /*
         * Issued by the "hpsleep" thread of kern_hv.c (80dc26fb), bound in
         * turn to CPU 0 and 1; the result is not checked.  Its meaning is
         * not known: accepted as a no-op.
         */
        if (s->iommu_ops++ < 96) {
            qemu_log_mask(LOG_UNIMP, "prospero-hv: VMMCALL 0x12 (no-op) on "
                          "CPU %d\n", CPU(cpu)->cpu_index);
        }
        break;
    case 0x09: case 0x0a: case 0x0c:
        if (s->iommu_ops++ < 96) {
            qemu_log_mask(LOG_UNIMP, "prospero-hv: iommu op 0x%02x rbx 0x%"
                          PRIx64 " rcx 0x%" PRIx64 " rdx 0x%" PRIx64 " rsi 0x%"
                          PRIx64 " rdi 0x%" PRIx64 "\n", (unsigned)selector,
                          (uint64_t)env->regs[R_EBX], base, len,
                          (uint64_t)env->regs[R_ESI], (uint64_t)env->regs[R_EDI]);
        }
        break;
    case 0x0b:                          /* RBX/RCX/RDX returned unchanged */
        break;
    case 0x0d:
        /*
         * hv_get_tmr_violation_error (80dc2440, used by tmr_violation_worker
         * 80e3fd80): RBX = TMR index 0..15, returns RBX/RDX/RDI/RSI, a
         * 32-byte violation record per TMR.  This model enforces no TMR
         * access rules, so no violation is ever recorded: all zero.
         */
        if (id >= 16) {
            return hv_unknown(s, env, "TMR violation query: index outside 0..15");
        }
        env->regs[R_EBX] = 0;
        env->regs[R_EDX] = 0;
        env->regs[R_EDI] = 0;
        env->regs[R_ESI] = 0;
        break;
    case 0xf: {
        CPUState *ap = cpu_by_arch_id((uint32_t)len & 0xff);
        uint64_t rip = base, cr3 = env->regs[R_EBX];
        HvApStart *a;

        if (!ap || ap == CPU(cpu)) {
            return hv_unknown(s, env, "start CPU: no such application processor");
        }
        if ((cr3 & 0xfff) || rip < 0xffffffff80000000ULL) {
            return hv_unknown(s, env, "start CPU: entry/CR3 outside observed contract");
        }
        a = g_new(HvApStart, 1);
        a->rip = rip;
        a->cr3 = cr3;
        async_run_on_cpu(ap, hv_ap_start_work, RUN_ON_CPU_HOST_PTR(a));
        s->ap_starts++;
        qemu_log_mask(LOG_UNIMP, "prospero-hv: start CPU apic %u rip 0x%" PRIx64
                      " cr3 0x%" PRIx64 "\n", (uint32_t)len & 0xff, rip, cr3);
        break;
    }
    default:
        return hv_unknown(s, env, "unimplemented hypercall selector");
    }
    env->regs[R_EAX] = 0;
    hv_record(s, env, 0);
    return X86_HYPERCALL_HANDLED;
}

/* Exit statistics of a hardware accelerator ("{}" under TCG). */
static char *hv_get_accel_stats(Object *obj, Error **errp)
{
    GString *g = g_string_new(NULL);

    if (x86_accel_stats) {
        x86_accel_stats(g);
    } else {
        g_string_append(g, "{}");
    }
    return g_string_free(g, false);
}

static char *hv_get_blocker(Object *obj, Error **errp)
{
    return g_strdup(PROSPERO_HV(obj)->blocker ?: "");
}

static char *hv_get_state(Object *obj, Error **errp)
{
    ProsperoHv *s = PROSPERO_HV(obj);
    GString *g = g_string_new(NULL);
    uint32_t i, n = MIN(s->log_next, HV_LOG_DEPTH);

    g_string_append_printf(g, "{\"calls\":%" PRIu64 ",\"unsupported\":%" PRIu64
                           ",\"identity_requested\":%s,\"tmr\":[",
                           s->calls, s->unsupported_calls,
                           s->identity_requested ? "true" : "false");
    for (i = 0; i < PROSPERO_TMR_SLOTS; i++) {
        ProsperoTmr *t = &s->tmr[i];
        if (t->reserved) {
            g_string_append_printf(g, "%s{\"id\":%u,\"base\":%" PRIu64
                ",\"length\":%" PRIu64 ",\"committed\":%s}",
                g->str[g->len - 1] == '[' ? "" : ",", i, t->base, t->length,
                t->committed ? "true" : "false");
        }
    }
    g_string_append(g, "],\"recent\":[");
    for (i = 0; i < n; i++) {
        HvLogEntry *e = &s->log[(s->log_next - n + i) % HV_LOG_DEPTH];
        g_string_append_printf(g, "%s[%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%"
                               PRIu64 ",%" PRIu64 "]", i ? "," : "", e->rip,
                               e->rax, e->rbx, e->rcx, e->rdx);
    }
    g_string_append(g, "]}");
    return g_string_free(g, false);
}

static void hv_realize(DeviceState *dev, Error **errp)
{
    ProsperoHv *s = PROSPERO_HV(dev);

    if (the_hv) {
        error_setg(errp, "only one %s may exist", TYPE_PROSPERO_HV);
        return;
    }
    if (g_strcmp0(s->unsupported, "stop") && g_strcmp0(s->unsupported, "ud")) {
        error_setg(errp, "unsupported must be 'stop' or 'ud'");
        return;
    }
    the_hv = s;
    x86_hypercall_handler = hv_dispatch;
}

static void hv_reset(DeviceState *dev)
{
    ProsperoHv *s = PROSPERO_HV(dev);

    memset(s->tmr, 0, sizeof(s->tmr));
    s->identity_requested = false;
    s->stopped = false;
}

static const VMStateDescription vmstate_tmr = {
    .name = "prospero-tmr",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(reserved, ProsperoTmr),
        VMSTATE_BOOL(committed, ProsperoTmr),
        VMSTATE_UINT64(base, ProsperoTmr),
        VMSTATE_UINT64(length, ProsperoTmr),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_hv = {
    .name = TYPE_PROSPERO_HV,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(identity_requested, ProsperoHv),
        VMSTATE_UINT64(calls, ProsperoHv),
        VMSTATE_STRUCT_ARRAY(tmr, ProsperoHv, PROSPERO_TMR_SLOTS, 1,
                             vmstate_tmr, ProsperoTmr),
        VMSTATE_END_OF_LIST()
    },
};

static const Property hv_props[] = {
    DEFINE_PROP_STRING("unsupported", ProsperoHv, unsupported),
};

static void hv_instance_init(Object *obj)
{
    PROSPERO_HV(obj)->unsupported = g_strdup("stop");
}

static void hv_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = hv_realize;
    device_class_set_legacy_reset(dc, hv_reset);
    dc->vmsd = &vmstate_hv;
    dc->user_creatable = false;
    dc->desc = "Prospero hypervisor-call model (observed VMMCALL contracts)";
    device_class_set_props(dc, hv_props);
    object_class_property_add_str(klass, "blocker", hv_get_blocker, NULL);
    object_class_property_add_str(klass, "state", hv_get_state, NULL);
    object_class_property_add_str(klass, "accel-stats", hv_get_accel_stats, NULL);
}

static const TypeInfo hv_info = {
    .name = TYPE_PROSPERO_HV,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(ProsperoHv),
    .instance_init = hv_instance_init,
    .class_init = hv_class_init,
};

static void hv_register(void)
{
    type_register_static(&hv_info);
}
type_init(hv_register)
