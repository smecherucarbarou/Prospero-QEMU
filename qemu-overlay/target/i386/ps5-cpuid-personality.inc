/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Experimental measured-QEMU identity mediation, not Sony CPUID masks.
 * Included only by the separate compatibility CPU build. No CPU ABI changes.
 */
#include "migration/vmstate.h"
#include "system/runstate.h"

typedef struct Ps5CpuidPersonality {
    bool allowed;
    bool active;
    uint64_t queries;
    uint32_t identity[6][4];
} Ps5CpuidPersonality;

static int ps5_cpuid_post_load(void *opaque, int version_id)
{
    Ps5CpuidPersonality *p = opaque;
    return p->active && !p->allowed ? -EINVAL : 0;
}

static const VMStateDescription vmstate_ps5_cpuid_personality = {
    .name = "ps5lab/measured-cpuid-personality",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ps5_cpuid_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(allowed, Ps5CpuidPersonality),
        VMSTATE_BOOL(active, Ps5CpuidPersonality),
        VMSTATE_UINT64(queries, Ps5CpuidPersonality),
        VMSTATE_UINT32_2DARRAY(identity, Ps5CpuidPersonality, 6, 4),
        VMSTATE_END_OF_LIST()
    },
};

static GHashTable *ps5_cpuid_personalities;
static const uint32_t ps5_identity_leaves[6] = {
    0, 1, 0x80000000, 0x80000002, 0x80000003, 0x80000004,
};

static Ps5CpuidPersonality *ps5_cpuid_state(Object *obj, bool create)
{
    Ps5CpuidPersonality *p;
    if (!ps5_cpuid_personalities) {
        if (!create) {
            return NULL;
        }
        ps5_cpuid_personalities = g_hash_table_new_full(g_direct_hash,
                                                       g_direct_equal, NULL, g_free);
    }
    p = g_hash_table_lookup(ps5_cpuid_personalities, obj);
    if (!p && create) {
        p = g_new0(Ps5CpuidPersonality, 1);
        vmstate_register_any(NULL, &vmstate_ps5_cpuid_personality, p);
        g_hash_table_insert(ps5_cpuid_personalities, obj, p);
    }
    return p;
}

static void ps5_cpuid_reset(Object *obj)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
    if (p) {
        p->active = false;
        p->queries = 0;
        memset(p->identity, 0, sizeof(p->identity));
    }
}

static void ps5_cpuid_finalize(Object *obj)
{
    ps5_cpuid_reset(obj);
    if (ps5_cpuid_personalities) {
        Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
        if (p) {
            vmstate_unregister(NULL, &vmstate_ps5_cpuid_personality, p);
        }
        g_hash_table_remove(ps5_cpuid_personalities, obj);
    }
}

static bool ps5_cpuid_allowed_get(Object *obj, Error **errp)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
    return p && p->allowed;
}

static void ps5_cpuid_allowed_set(Object *obj, bool value, Error **errp)
{
    if (DEVICE(obj)->realized) {
        error_setg(errp, "CPUID personality opt-in is immutable after realize");
        return;
    }
    ps5_cpuid_state(obj, true)->allowed = value;
}

static bool ps5_cpuid_active_get(Object *obj, Error **errp)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
    return p && p->active;
}

static void ps5_cpuid_active_set(Object *obj, bool value, Error **errp)
{
    X86CPU *cpu = X86_CPU(obj);
    Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
    int n;
    if (!p || !p->allowed || !DEVICE(obj)->realized || runstate_is_running() ||
        !tcg_enabled() || !cpu->ps5lab_sony_msr || !cpu->ps5lab_strict_msr ||
        !IS_AMD_CPU(&cpu->env) || x86_cpu_family(cpu->env.cpuid_version) != 0x17) {
        error_setg(errp, "CPUID personality activation requires paused opt-in AMD17 TCG CPU");
        return;
    }
    if (!value) {
        ps5_cpuid_reset(obj);
        return;
    }
    if (p->active) {
        return;
    }
    /* Capture native QEMU identity before enabling the mediation path. */
    for (n = 0; n < 6; n++) {
        cpu_x86_cpuid(&cpu->env, ps5_identity_leaves[n], 0,
                      &p->identity[n][0], &p->identity[n][1],
                      &p->identity[n][2], &p->identity[n][3]);
    }
    p->queries = 0;
    p->active = true;
}

static char *ps5_cpuid_policy_get(Object *obj, Error **errp)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
    GString *s = g_string_new("{\"policy\":\"measured-qemu-identity-v1\",\"rows\":[");
    int n;
    if (p && p->active) {
        for (n = 0; n < 6; n++) {
            g_string_append_printf(s, "%s[%u,%u,%u,%u,%u]", n ? "," : "",
                                   ps5_identity_leaves[n], p->identity[n][0],
                                   p->identity[n][1], p->identity[n][2], p->identity[n][3]);
        }
    }
    g_string_append(s, "]}");
    return g_string_free(s, false);
}

static void ps5_cpuid_queries_get(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(obj, false);
    uint64_t value = p ? qatomic_read(&p->queries) : 0;
    visit_type_uint64(v, name, &value, errp);
}

static bool ps5_cpuid_enter(X86CPU *cpu, uint32_t leaf, uint32_t *a,
                            uint32_t *b, uint32_t *c, uint32_t *d)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(OBJECT(cpu), false);
    int n;
    if (!p || !p->active) {
        return false;
    }
    qatomic_inc(&p->queries);
    for (n = 0; n < 6; n++) {
        if (ps5_identity_leaves[n] == leaf && leaf != 1) {
            *a = p->identity[n][0]; *b = p->identity[n][1];
            *c = p->identity[n][2]; *d = p->identity[n][3];
            return true;
        }
    }
    return false;
}

static void ps5_cpuid_leave(X86CPU *cpu, uint32_t leaf, uint32_t *a)
{
    Ps5CpuidPersonality *p = ps5_cpuid_state(OBJECT(cpu), false);
    if (p && p->active && leaf == 1) {
        /* Keep native topology/features and CR4.OSXSAVE-dependent reporting. */
        *a = p->identity[1][0];
    }
}

static void ps5_cpuid_properties(ObjectClass *oc)
{
    object_class_property_add_bool(oc, "x-ps5lab-cpuid-masquerade", ps5_cpuid_allowed_get, ps5_cpuid_allowed_set);
    object_class_property_add_bool(oc, "x-ps5lab-cpuid-masquerade-active", ps5_cpuid_active_get, ps5_cpuid_active_set);
    object_class_property_add_str(oc, "x-ps5lab-cpuid-personality", ps5_cpuid_policy_get, NULL);
    object_class_property_add(oc, "x-ps5lab-cpuid-queries", "uint64", ps5_cpuid_queries_get, NULL, NULL, NULL);
}
