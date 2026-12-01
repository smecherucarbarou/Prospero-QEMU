/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Read-only diagnostic. Does not write XCR0 or alter instruction semantics. */
static void ps5_xcr0_get(Object *obj, Visitor *v, const char *name,
                          void *opaque, Error **errp)
{
    uint64_t value = X86_CPU(obj)->env.xcr0;
    visit_type_uint64(v, name, &value, errp);
}

static void ps5_xcr0_property(ObjectClass *oc)
{
    object_class_property_add(oc, "x-ps5lab-xcr0", "uint64", ps5_xcr0_get, NULL, NULL, NULL);
}

static void ps5_tsc_aux_get(Object *obj, Visitor *v, const char *name,
                            void *opaque, Error **errp)
{
    uint64_t value = X86_CPU(obj)->env.tsc_aux;
    visit_type_uint64(v, name, &value, errp);
}

static void ps5_tsc_aux_property(ObjectClass *oc)
{
    object_class_property_add(oc, "x-ps5lab-tsc-aux", "uint64", ps5_tsc_aux_get, NULL, NULL, NULL);
}

static char *ps5_fpu_control_get(Object *obj, Error **errp)
{
    CPUX86State *e = &X86_CPU(obj)->env;
    GString *s = g_string_new(NULL);
    int n, q;
    g_string_append_printf(s, "{\"fcw\":%u,\"fsw\":%u,\"top\":%u,\"fop\":%u,"
                           "\"fip\":%" PRIu64 ",\"fdp\":%" PRIu64 ",\"fcs\":%u,\"fds\":%u,\"mxcsr\":%u,\"tags\":[",
                           e->fpuc, e->fpus, e->fpstt, e->fpop, e->fpip, e->fpdp, e->fpcs, e->fpds, e->mxcsr);
    for (n = 0; n < 8; n++) {
        g_string_append_printf(s, "%s%u", n ? "," : "", e->fptags[n]);
    }
    g_string_append(s, "],\"fpr\":[");
    for (n = 0; n < 8; n++) {
        CPU_LDoubleU u;
        u.d = e->fpregs[n].d;
        g_string_append_printf(s, "%s\"%04x%016" PRIx64 "\"", n ? "," : "", u.l.upper, u.l.lower);
    }
    g_string_append(s, "],\"vectors\":[");
    for (n = 0; n < 16; n++) {
        for (q = 0; q < 8; q++) {
            g_string_append_printf(s, "%s\"%016" PRIx64 "\"", n || q ? "," : "", e->xmm_regs[n].ZMM_Q(q));
        }
    }
    g_string_append(s, "]}");
    return g_string_free(s, false);
}

static void ps5_fpu_control_property(ObjectClass *oc)
{
    object_class_property_add_str(oc, "x-ps5lab-fpu-control", ps5_fpu_control_get, NULL);
}
