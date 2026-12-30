/*
 * Prospero register-store PCI function.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * EXPERIMENTAL: a PCI function with the identity the kernel probes for,
 * memory BARs that only store what is written (first accesses logged,
 * bounded), an optional MSI capability and an optional PCIe capability.
 * It stands in for SoC functions whose registers are not known yet, so
 * that their drivers attach and the accesses they make become visible.
 * Nothing behind the registers is modelled, except optionally a mirror
 * of the SoC timestamp (socts-bar/socts-offset: high word, then low word
 * latched by the high read), the counter the CPU reads as MSR C001_10AD
 * (patch 0014): 100 MHz of QEMU's virtual clock, rate not known.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "hw/pci/pcie.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/ide/ahci.h"
#include "hw/i386/prospero.h"
#include "../../ide/ahci-internal.h"
#include "ajm_acp.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoRegFn, PROSPERO_REGFN)

#define REGFN_BARS      6
#define REGFN_LOG_MAX   256
/* Writes are rarer and carry the device protocol; log more of them, with
 * the virtual time, so late driver activity is not hidden by early polls. */
#define REGFN_LOG_WRITES_MAX 4096
#define REGFN_ACKS      8
#define REGFN_COUNTERS  4

/* A 32-bit free-running counter register. */
typedef struct RegFnCounter {
    int bar;
    uint32_t offset;
    uint64_t hz;
    uint32_t base;
} RegFnCounter;

/* A status register that follows bits of a control register. */
typedef struct RegFnAck {
    int bar;
    uint32_t ctl, ctl_mask, sts, sts_set, sts_clear;
} RegFnAck;

typedef struct RegFnBar {
    struct ProsperoRegFn *s;
    int index;
    MemoryRegion container;
    MemoryRegion mr;
    uint64_t offset;                /* into the shared store */
} RegFnBar;

struct ProsperoRegFn {
    PCIDevice parent_obj;
    char *label;
    uint16_t vendor_id, device_id;
    uint32_t class_code;
    uint8_t revision;
    uint32_t bar_size[REGFN_BARS];
    uint32_t msi_vectors;
    bool pcie;
    bool pasid;
    int32_t socts_bar;
    uint32_t socts_offset;
    uint32_t socts_lo;
    RegFnBar bar[REGFN_BARS];
    uint8_t *store;
    uint32_t store_size;
    uint32_t logged;
    uint32_t logged_writes;     /* not migrated: diagnostics only */
    RegFnAck acks[REGFN_ACKS];
    unsigned nacks;
    ProsperoRegFnHook hook[4];
    void *hook_opaque[4];
    unsigned nhooks;
    bool lockless_hooks;
    ProsperoRegFnResetHook reset_hook[4];
    void *reset_opaque[4];
    unsigned nreset_hooks;
    RegFnCounter counters[REGFN_COUNTERS];
    unsigned ncounters;
    AjmAcp *ajm;
    Mp4FwState *mp4;
    AHCIState *ahci;
};

static uint64_t regfn_read(void *o, hwaddr a, unsigned size)
{
    RegFnBar *b = o;
    ProsperoRegFn *s = b->s;
    uint8_t *p = s->store + b->offset + a;
    uint64_t v = (size == 4 && (a & 3) == 0)
                 ? (uint64_t)le32_to_cpu(qatomic_read((uint32_t *)p))
                 : ldn_le_p(p, size);

    for (unsigned i = 0; i < s->ncounters; i++) {
        RegFnCounter *c = &s->counters[i];

        if (c->bar == b->index && a == c->offset && size == 4) {
            return c->base + (uint32_t)muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
                                                 c->hz, NANOSECONDS_PER_SECOND);
        }
    }
    if (b->index == s->socts_bar && size == 4) {
        if (a == s->socts_offset) {
            uint64_t t = muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), 1, 10);

            qatomic_set(&s->socts_lo, (uint32_t)t);
            return t >> 32;
        }
        if (a == s->socts_offset + 4) {
            return qatomic_read(&s->socts_lo);
        }
    }

    if (qatomic_read(&s->logged) < REGFN_LOG_MAX &&
        qatomic_fetch_inc(&s->logged) < REGFN_LOG_MAX) {
        qemu_log_mask(LOG_UNIMP, "%s: BAR%d read  +0x%06" HWADDR_PRIx
                      " (%u) = 0x%" PRIx64 "\n", s->label, b->index, a, size, v);
    }
    return v;
}

static void regfn_write_locked(RegFnBar *b, ProsperoRegFn *s, hwaddr a,
                               uint64_t v, unsigned size)
{
    uint8_t *p = s->store + b->offset + a;

    if (qatomic_read(&s->logged_writes) < REGFN_LOG_WRITES_MAX &&
        qatomic_fetch_inc(&s->logged_writes) < REGFN_LOG_WRITES_MAX) {
        qemu_log_mask(LOG_UNIMP, "%s: BAR%d write +0x%06" HWADDR_PRIx
                      " (%u) = 0x%" PRIx64 " t=%" PRId64 "ms\n", s->label,
                      b->index, a, size, v,
                      qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }
    if (size == 4 && (a & 3) == 0) {
        qatomic_set((uint32_t *)p, cpu_to_le32((uint32_t)v));
    } else {
        stn_le_p(p, size, v);
    }
    for (unsigned i = 0; i < s->nhooks; i++) {
        s->hook[i](s->hook_opaque[i], b->index, a, v, size,
                   s->store + b->offset);
    }
    for (unsigned i = 0; i < s->nacks; i++) {
        RegFnAck *k = &s->acks[i];

        if (k->bar == b->index && a == k->ctl && size == 4) {
            uint32_t sv = (v & k->ctl_mask) ? k->sts_set : k->sts_clear;

            qatomic_set((uint32_t *)(s->store + b->offset + k->sts),
                        cpu_to_le32(sv));
        }
    }
}

static void regfn_write(void *o, hwaddr a, uint64_t v, unsigned size)
{
    RegFnBar *b = o;
    ProsperoRegFn *s = b->s;

    if (!s->lockless_hooks) {
        BQL_LOCK_GUARD();
        regfn_write_locked(b, s, a, v, size);
        return;
    }
    regfn_write_locked(b, s, a, v, size);
}

static const MemoryRegionOps regfn_ops = {
    .read = regfn_read,
    .write = regfn_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void regfn_realize(PCIDevice *pd, Error **errp)
{
    ProsperoRegFn *s = PROSPERO_REGFN(pd);
    uint64_t total = 0;

    if (!s->label) {
        s->label = g_strdup("prospero-regfn");
    }
    pci_config_set_vendor_id(pd->config, s->vendor_id);
    pci_config_set_device_id(pd->config, s->device_id);
    pci_config_set_revision(pd->config, s->revision);
    pci_config_set_class(pd->config, s->class_code >> 8);
    pd->config[PCI_CLASS_PROG] = s->class_code & 0xff;
    for (int i = 0; i < REGFN_BARS; i++) {
        if (s->bar_size[i]) {
            if (!is_power_of_2(s->bar_size[i]) || s->bar_size[i] < 4096) {
                error_setg(errp, "%s: BAR%d size must be a power of two "
                           ">= 4 KiB", s->label, i);
                return;
            }
            total += s->bar_size[i];
        }
    }
    if (total > 256 * MiB) {
        error_setg(errp, "%s: BARs too large for a register store", s->label);
        return;
    }
    s->store_size = total;
    s->store = g_malloc0(MAX(total, 1));
    total = 0;
    for (int i = 0; i < REGFN_BARS; i++) {
        RegFnBar *b = &s->bar[i];

        if (!s->bar_size[i]) {
            continue;
        }
        b->s = s;
        b->index = i;
        b->offset = total;
        total += s->bar_size[i];
        memory_region_init(&b->container, OBJECT(s), s->label, s->bar_size[i]);
        memory_region_init_io(&b->mr, OBJECT(s), &regfn_ops, b, s->label,
                              s->bar_size[i]);
        memory_region_enable_lockless_io(&b->mr);
        memory_region_add_subregion(&b->container, 0, &b->mr);
        pci_register_bar(pd, i, PCI_BASE_ADDRESS_SPACE_MEMORY, &b->container);
    }
    pci_config_set_interrupt_pin(pd->config, 1);
    if (s->msi_vectors && msi_init(pd, 0x50, s->msi_vectors, true, true,
                                   errp) < 0) {
        return;
    }
    if (s->pcie && pcie_endpoint_cap_init(pd, 0x80) < 0) {
        error_setg(errp, "%s: PCIe capability", s->label);
        return;
    }
    if (s->pcie && s->pasid) {
        pcie_add_capability(pd, PCI_EXT_CAP_ID_PASID, 1, 0x100, 8);
        /* +0x04: PASID Capability (Max PASID Width = 5 bits in [12:8]). */
        pci_set_word(pd->config + 0x100 + 4, 0x0500);
        pci_set_word(pd->wmask + 0x100 + 6, 0x0007);
    }
}

static void regfn_exit(PCIDevice *pd)
{
    ProsperoRegFn *s = PROSPERO_REGFN(pd);

    if (s->ajm) {
        prospero_ajm_acp_exit(s->ajm);
        s->ajm = NULL;
    }
    g_free(s->store);
}

static const Property regfn_props[] = {
    DEFINE_PROP_STRING("label", ProsperoRegFn, label),
    DEFINE_PROP_UINT16("vendor-id", ProsperoRegFn, vendor_id, 0),
    DEFINE_PROP_UINT16("device-id", ProsperoRegFn, device_id, 0),
    DEFINE_PROP_UINT32("class-code", ProsperoRegFn, class_code, 0),
    DEFINE_PROP_UINT8("revision", ProsperoRegFn, revision, 0),
    DEFINE_PROP_UINT32("bar0", ProsperoRegFn, bar_size[0], 0),
    DEFINE_PROP_UINT32("bar1", ProsperoRegFn, bar_size[1], 0),
    DEFINE_PROP_UINT32("bar2", ProsperoRegFn, bar_size[2], 0),
    DEFINE_PROP_UINT32("bar3", ProsperoRegFn, bar_size[3], 0),
    DEFINE_PROP_UINT32("bar4", ProsperoRegFn, bar_size[4], 0),
    DEFINE_PROP_UINT32("bar5", ProsperoRegFn, bar_size[5], 0),
    DEFINE_PROP_UINT32("msi-vectors", ProsperoRegFn, msi_vectors, 0),
    DEFINE_PROP_BOOL("pcie", ProsperoRegFn, pcie, false),
    DEFINE_PROP_BOOL("pasid", ProsperoRegFn, pasid, false),
    DEFINE_PROP_INT32("socts-bar", ProsperoRegFn, socts_bar, -1),
    DEFINE_PROP_UINT32("socts-offset", ProsperoRegFn, socts_offset, 0),
};

void prospero_regfn_set_ajm(PCIDevice *dev, AjmAcp *ajm)
{
    PROSPERO_REGFN(dev)->ajm = ajm;
}

static bool regfn_has_ajm(void *opaque, int version_id)
{
    return ((ProsperoRegFn *)opaque)->ajm != NULL;
}

void prospero_regfn_set_mp4(PCIDevice *dev, Mp4FwState *mp4)
{
    PROSPERO_REGFN(dev)->mp4 = mp4;
}

static bool regfn_has_mp4(void *opaque, int version_id)
{
    return ((ProsperoRegFn *)opaque)->mp4 != NULL;
}

void prospero_regfn_set_ahci(PCIDevice *dev, AHCIState *ahci)
{
    PROSPERO_REGFN(dev)->ahci = ahci;
}

static bool regfn_has_ahci(void *opaque, int version_id)
{
    return ((ProsperoRegFn *)opaque)->ahci != NULL;
}

static const VMStateDescription vmstate_regfn = {
    .name = TYPE_PROSPERO_REGFN,
    .version_id = 3,
    .minimum_version_id = 3,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoRegFn),
        VMSTATE_UINT32(logged, ProsperoRegFn),
        VMSTATE_UINT32(socts_lo, ProsperoRegFn),
        VMSTATE_VBUFFER_UINT32(store, ProsperoRegFn, 1, NULL, store_size),
        VMSTATE_STRUCT_POINTER_TEST(ajm, ProsperoRegFn, regfn_has_ajm,
                                    vmstate_prospero_ajm, AjmAcp),
        VMSTATE_STRUCT_POINTER_TEST(mp4, ProsperoRegFn, regfn_has_mp4,
                                    vmstate_prospero_mp4_fw, Mp4FwState),
        /* AHCI post-load maps command and FIS buffers through the IOMMU. */
        VMSTATE_STRUCT_POINTER_TEST(ahci, ProsperoRegFn, regfn_has_ahci,
                                    vmstate_ahci, AHCIState),
        VMSTATE_END_OF_LIST()
    },
};

static ResettablePhases regfn_parent_phases;

static void regfn_reset_hold(Object *obj, ResetType type)
{
    ProsperoRegFn *s = PROSPERO_REGFN(obj);

    if (regfn_parent_phases.hold) {
        regfn_parent_phases.hold(obj, type);
    }
    for (unsigned i = 0; i < s->nreset_hooks; i++) {
        s->reset_hook[i](s->reset_opaque[i]);
    }
}

static void regfn_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    k->realize = regfn_realize;
    k->exit = regfn_exit;
    resettable_class_set_parent_phases(rc, NULL, regfn_reset_hold, NULL,
                                       &regfn_parent_phases);
    dc->vmsd = &vmstate_regfn;
    dc->desc = "Prospero PCI function with register-store BARs (experimental)";
    dc->user_creatable = false;
    device_class_set_props(dc, regfn_props);
}

static const TypeInfo regfn_info = {
    .name = TYPE_PROSPERO_REGFN,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoRegFn),
    .class_init = regfn_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void regfn_register(void)
{
    type_register_static(&regfn_info);
}
type_init(regfn_register)

PCIDevice *prospero_regfn_create_pasid(Object *owner, const char *name,
                                       PCIBus *bus, int devfn, uint16_t vendor,
                                       uint16_t device, uint32_t class_code,
                                       const uint32_t *bars,
                                       uint32_t msi_vectors, int socts_bar,
                                       uint32_t socts_offset, uint8_t revision,
                                       bool pcie, bool pasid)
{
    PCIDevice *d = pci_new_multifunction(devfn, TYPE_PROSPERO_REGFN);
    static const char *const props[REGFN_BARS] = {
        "bar0", "bar1", "bar2", "bar3", "bar4", "bar5"
    };

    qdev_prop_set_string(DEVICE(d), "label", name);
    qdev_prop_set_uint16(DEVICE(d), "vendor-id", vendor);
    qdev_prop_set_uint16(DEVICE(d), "device-id", device);
    qdev_prop_set_uint32(DEVICE(d), "class-code", class_code);
    for (int i = 0; i < REGFN_BARS; i++) {
        qdev_prop_set_uint32(DEVICE(d), props[i], bars[i]);
    }
    qdev_prop_set_uint32(DEVICE(d), "msi-vectors", msi_vectors);
    qdev_prop_set_int32(DEVICE(d), "socts-bar", socts_bar);
    qdev_prop_set_uint32(DEVICE(d), "socts-offset", socts_offset);
    qdev_prop_set_uint8(DEVICE(d), "revision", revision);
    qdev_prop_set_bit(DEVICE(d), "pcie", pcie);
    qdev_prop_set_bit(DEVICE(d), "pasid", pasid);
    object_property_add_child(owner, name, OBJECT(d));
    pci_realize_and_unref(d, bus, &error_fatal);
    return d;
}

PCIDevice *prospero_regfn_create(Object *owner, const char *name, PCIBus *bus,
                                 int devfn, uint16_t vendor, uint16_t device,
                                 uint32_t class_code, const uint32_t *bars,
                                 uint32_t msi_vectors, int socts_bar,
                                 uint32_t socts_offset, uint8_t revision,
                                 bool pcie)
{
    return prospero_regfn_create_pasid(owner, name, bus, devfn, vendor, device,
                                       class_code, bars, msi_vectors,
                                       socts_bar, socts_offset, revision, pcie,
                                       false);
}

/* Initial content of a register (the store is not cleared on reset). */
void prospero_regfn_preset(PCIDevice *d, int bar, uint32_t offset,
                           uint32_t value)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(bar < REGFN_BARS && offset + 4 <= s->bar_size[bar]);
    stl_le_p(s->store + s->bar[bar].offset + offset, value);
}

/*
 * Make status register sts (same BAR) read sts_set while the control
 * register ctl has any of ctl_mask set, sts_clear otherwise (request /
 * acknowledge handshakes the drivers poll).
 */
void prospero_regfn_add_ack(PCIDevice *d, int bar, uint32_t ctl,
                            uint32_t ctl_mask, uint32_t sts,
                            uint32_t sts_set, uint32_t sts_clear)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(s->nacks < REGFN_ACKS);
    s->acks[s->nacks++] = (RegFnAck) { bar, ctl, ctl_mask, sts, sts_set,
                                       sts_clear };
    prospero_regfn_preset(d, bar, sts, sts_clear);
}

/* Called after each register write, with the BAR's store. */
void prospero_regfn_add_hook(PCIDevice *d, ProsperoRegFnHook hook,
                             void *opaque)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(s->nhooks < ARRAY_SIZE(s->hook));
    s->hook[s->nhooks] = hook;
    s->hook_opaque[s->nhooks++] = opaque;
}

void prospero_regfn_add_reset_hook(PCIDevice *d, ProsperoRegFnResetHook hook,
                                   void *opaque)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(s->nreset_hooks < ARRAY_SIZE(s->reset_hook));
    s->reset_hook[s->nreset_hooks] = hook;
    s->reset_opaque[s->nreset_hooks++] = opaque;
}

void prospero_regfn_set_lockless_hooks(PCIDevice *d, bool on)
{
    PROSPERO_REGFN(d)->lockless_hooks = on;
}

/* The register store behind a BAR (models backing registers with state). */
uint8_t *prospero_regfn_store(PCIDevice *d, int bar)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(bar < REGFN_BARS && s->bar_size[bar]);
    return s->store + s->bar[bar].offset;
}

/* Raise MSI vector v of the function (no-op while MSI is disabled). */
void prospero_regfn_msi(PCIDevice *d, unsigned v)
{
    if (msi_enabled(d) && v < msi_nr_vectors_allocated(d)) {
        msi_notify(d, v);
    }
}

/* Container MemoryRegion for a BAR (allows overlaying real sub-controllers). */
MemoryRegion *prospero_regfn_bar_mr(PCIDevice *d, int bar)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(bar >= 0 && bar < REGFN_BARS && s->bar_size[bar]);
    return &s->bar[bar].container;
}

/* A read-only 32-bit counter at bar/offset, counting at hz from base. */
void prospero_regfn_add_counter_base(PCIDevice *d, int bar, uint32_t offset,
                                     uint64_t hz, uint32_t base)
{
    ProsperoRegFn *s = PROSPERO_REGFN(d);

    assert(s->ncounters < REGFN_COUNTERS);
    s->counters[s->ncounters++] = (RegFnCounter) { bar, offset, hz, base };
}

void prospero_regfn_add_counter(PCIDevice *d, int bar, uint32_t offset,
                                uint64_t hz)
{
    prospero_regfn_add_counter_base(d, bar, offset, hz, 0);
}
