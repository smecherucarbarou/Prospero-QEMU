/*
 * Prospero (PS5) laboratory machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The 07.00 kernel's early boot has so far been exercised on QEMU's
 * i440FX PC: its ACPI tables, BIOS data area, HPET, IOAPIC and LAPIC are
 * what the kernel discovered.  This machine therefore reuses the
 * pc-i440fx-11.0 board unchanged and adds, at fixed physical addresses
 * taken from the kernel, the Prospero devices it accesses: the Titania
 * console UART, the MP4 assist parameters, the PSP mailbox and the
 * hypervisor-call model.  It is not a model of the PS5 chipset.
 *
 * Properties:
 *   titania=<chardev-id>   console UART backend (default: discarded)
 *   hv-unsupported=stop|ud action for unknown hypervisor calls
 */
#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/qtest.h"
#include "qemu/rcu.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "chardev/char.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "hw/i386/pc.h"
#include "hw/pci/pci.h"
#include "system/tcg.h"
#include "system/whpx.h"
#include "hw/i386/prospero.h"
#include "cpu.h"
#include "gpu_dirty.h"

typedef struct ProsperoMachineState {
    PCMachineState parent_obj;
    char *titania;
    char *hv_unsupported;
} ProsperoMachineState;

#define PROSPERO_MACHINE(obj) \
    OBJECT_CHECK(ProsperoMachineState, (obj), TYPE_PROSPERO_MACHINE)


/*
 * CPU defaults.  All four properties are default-off in ordinary
 * configurations and require TCG on an AMD family 17h model.
 */
static void (*pc_i440fx_parent_init)(MachineState *machine);

static GlobalProperty prospero_cpu_defaults[] = {
    { TYPE_X86_CPU, "x-ps5lab-strict-msr", "on" },
    { TYPE_X86_CPU, "x-ps5lab-tsc-msr", "on" },
    { TYPE_X86_CPU, "x-ps5lab-amd-lbr", "on" },
    { TYPE_X86_CPU, "x-ps5lab-sony-msr-experiment", "on" },
    /*
     * CPUID signature of the console's CPU: family 17h model 47h stepping
     * 0 (0x00840f10).  The kernel compares the signature against
     * 0x840f00-0x840f1f (MP3 enable, 80bd4f90; DIP-switch helpers 80c870d0)
     * to select Oberon code paths.
     */
    { TYPE_X86_CPU, "model", "71" },
    /*
     * Time base.  The kernel assumes a 1.6 GHz TSC (boot banner "1600
     * MHz"; DELAY scales by 1,600,000,000) and a 25 MHz local APIC timer
     * input (calibration constant 25,000,000 at 8078e841).  Both run on
     * QEMU's virtual clock so they stay consistent under TCG scheduling.
     */
    { TYPE_X86_CPU, "x-ps5lab-tsc-khz", "1600000" },
    { "apic-common", "x-timer-tick-ns", "40" },
    /*
     * Titania's HPET (titania_glue.c) interrupts through MSI of the glue
     * function (hpet_pci attach: pci_alloc_msi, PCIB_MAP_MSI); QEMU's HPET
     * sends such messages only as FSB interrupts.
     */
    { "hpet", "msi", "on" },
    /*
     * pci_alloc_msi requires a power-of-two count and hpet_pci asks for one
     * vector per timer; the real timer count is not known (QEMU default 3).
     */
    { "hpet", "timers", "8" },
    /*
     * On this platform hpet_pci ignores the capability period and fixes it
     * at 80,000,000 fs (80def5df): "HPET" frequency 12500000 Hz.  A 10 ns
     * counter made guest uptime and HPET events run 8x fast.
     */
    { "hpet", "x-clk-period-ns", "80" },
    { TYPE_X86_CPU, "stepping", "0" },
    /* 82441 function to 00:07.0 (00:00.0 is the root complex, rc.c). */
    { "i440FX-pcihost", "x-pci-devfn", "0x38" },
};

static SysBusDevice *prospero_map(MachineState *ms, const char *type,
                                  const char *name, hwaddr base,
                                  Chardev *chr)
{
    DeviceState *dev = qdev_new(type);

    if (chr) {
        qdev_prop_set_chr(dev, "chardev", chr);
    }
    object_property_add_child(OBJECT(ms), name, OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, base);
    return SYS_BUS_DEVICE(dev);
}

/*
 * Salina RTC status (+0x00cc): bits 8 (Battery OK) and 9 (Clock OK) are
 * read-only hardware status bits (0xffffffff806a5860); writes during attach
 * must not clear them.
 */
static void salina_rtc_hook(void *opaque, int bar, uint64_t offset,
                            uint64_t value, unsigned size, uint8_t *store)
{
    if (bar == 4 && offset == 0x00cc && size == 4) {
        stl_le_p(store + 0x00cc, ((uint32_t)value & ~0x300u) | 0x300u);
    }
}

static void salina_rtc_reset(void *opaque)
{
    PCIDevice *d = opaque;

    prospero_regfn_preset(d, 4, 0x00cc, 0x300);
}

static void prospero_init(MachineState *ms)
{
    ProsperoMachineState *pms = PROSPERO_MACHINE(ms);
    DeviceState *hv;
    PCIDevice *gpu, *rc;
    DeviceState *psp;
    PCIBus *gpu_bus, *soc_bus;
    Chardev *chr;

    /* qtest executes no CPU instructions; it needs the device topology
     * and a deterministic virtual clock for hardware regression tests.
     * WHPX takes VMMCALL as an #UD exit and the AMD/Sony MSRs as MSR exits
     * (target/i386/whpx, ps5lab-msr.c); see docs/ACCEL_MIGRATION.md.  KVM
     * has no hypercall exit to userspace yet, so it is refused. */
    if (!tcg_enabled() && !qtest_enabled() && !whpx_enabled()) {
        error_report("prospero: the Sony CPU extensions require TCG or WHPX");
        exit(1);
    }
    pc_i440fx_parent_init(ms);
    prospero_dirty_init(ms->ram);

    hv = qdev_new(TYPE_PROSPERO_HV);
    if (pms->hv_unsupported) {
        qdev_prop_set_string(hv, "unsupported", pms->hv_unsupported);
    }
    object_property_add_child(OBJECT(ms), "prospero-hv", OBJECT(hv));
    qdev_realize_and_unref(hv, NULL, &error_fatal);

    if (pms->titania) {
        chr = qemu_chr_find(pms->titania);
        if (!chr) {
            error_report("prospero: titania chardev '%s' not found", pms->titania);
            exit(1);
        }
    } else {
        chr = qemu_chr_new("prospero-titania-discard", "null", NULL);
    }
    prospero_map(ms, TYPE_PROSPERO_TITANIA, "prospero-titania", PROSPERO_TITANIA_BASE, chr);
    prospero_map(ms, TYPE_PROSPERO_MP4, "prospero-mp4", PROSPERO_MP4_BASE, NULL);
    /* The PSP mailbox lives in BAR2 of the PSP function (psp_pci.c). */
    psp = qdev_new(TYPE_PROSPERO_PSP);
    object_property_add_child(OBJECT(ms), "prospero-psp", OBJECT(psp));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(psp), &error_fatal);
    rc = pci_new_multifunction(PCI_DEVFN(0, 0), TYPE_PROSPERO_RC);
    object_property_add_child(OBJECT(ms), "prospero-rc", OBJECT(rc));
    pci_realize_and_unref(rc, PC_MACHINE(ms)->pcibus, &error_fatal);
    /*
     * 00:00.2 IOMMU.  The kernel's "iommu" driver (attach 80715550, probe
     * by class 0806) reads the AMD IOMMU capability base (config 0x44/0x48)
     * and initialises the global its later users lock (a NULL softc
     * otherwise: page fault at 80713800).  QEMU's AMD IOMMU model is used
     * (PCI function + MMIO at its fixed base, DMA remapping off, no
     * interrupt remapping).  The console's IOMMU revision is not known.
     */
    {
        PCIDevice *ivp = pci_new_multifunction(PCI_DEVFN(0, 2), "AMDVI-PCI");
        DeviceState *iommu;

        DEVICE(ivp)->id = g_strdup("prospero-iommu-pci");
        object_property_add_child(OBJECT(ms), "prospero-iommu-pci", OBJECT(ivp));
        pci_realize_and_unref(ivp, PC_MACHINE(ms)->pcibus, &error_fatal);
        iommu = qdev_new("amd-iommu");
        qdev_prop_set_string(iommu, "pci-id", "prospero-iommu-pci");
        object_property_add_child(OBJECT(ms), "prospero-iommu", OBJECT(iommu));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(iommu), &error_fatal);
    }
    prospero_ecam_create(OBJECT(ms), PC_MACHINE(ms)->pcibus);
    /* GPU at 20:00.0 behind the 00:08.1 bridge (see fabric.c). */
    prospero_fabric_create(OBJECT(ms), PC_MACHINE(ms)->pcibus, &soc_bus, &gpu_bus);
    /* DMA of the SoC buses goes through the HV-managed IOMMU (hv_iommu.c). */
    prospero_hv_iommu_cover(OBJECT(ms), soc_bus);
    prospero_hv_iommu_cover(OBJECT(ms), gpu_bus);
    /* Titania function 0 at 40:00.0 (titania_pcie.c). */
    prospero_titania_f0_create(OBJECT(ms), soc_bus);
    /* Titania function 1 (PCIe glue with the HPET) at 40:00.1. */
    prospero_titania_glue_create(OBJECT(ms), soc_bus);
    /*
     * 40:00.2-40:00.6: 104d:9104-9108, class 0880 (bus-0x40 table).  Like
     * the glue at 40:00.1 the kernel splits each into numbered children.
     * 9107 is the Salina southbridge glue: driver "spcie" (probe 8050a160,
     * child 0; attach 8050a2f0) takes BAR0, BAR2 and BAR4 ("Pervasive 0")
     * and reads the chip revision at BAR4 +0x4000 (top byte 0x11 Salina,
     * 0x12 Salina2; low half 0x100/0x101/0x200/0x201/0x300), the Salina
     * RTC is its child 8 (revision 1, probe 80b39470).  Register stores
     * only; BAR sizes are lower bounds; the chip revision 0x11000100
     * (Salina, 1.0) is an assumption.
     */
    {
        /* BAR2 >= 0x108028: the ICC doorbells are at +0x108000. */
        /* BAR0 > 0x120814: the 9108 USB PHY ports are at +0x120000. */
        static const uint32_t sfn_bars[6] = { 4 * MiB, 0, 2 * MiB, 0,
                                              2 * MiB, 0 };
        static const char *const names[5] = {
            "prospero-titania-f2", "prospero-titania-f3",
            "prospero-titania-f4", "prospero-salina-glue",
            "prospero-titania-f6",
        };

        PCIDevice *gbe = NULL;

        /*
         * One MSI for the Ethernet, SATA0 and USB functions: the kernel then
         * writes the vector itself. With 32 it writes only the start of the
         * block it shares with the glue (0xa0), whose first vector is unused:
         * "Fatal trap 30" on the first interrupt (run 304).
         */
        for (int f = 2; f <= 6; f++) {
            PCIDevice *d = prospero_regfn_create(OBJECT(ms), names[f - 2],
                                                 soc_bus, PCI_DEVFN(0, f),
                                                 0x104d, 0x9104 + f - 2,
                                                 0x088000, sfn_bars,
                                                 (f == 2 || f == 3 || f == 6) ? 1 : 32, -1,
                                                 0, 1, true);
            if (f == 2) {
                gbe = d;
            }
            if (f == 3) {
                prospero_salina_ahci_attach(d, "salina-sata0");
            }
            if (f == 4) {
                prospero_salina_ahci_attach(d, "salina-sata1");
            }
            if (f == 6) {
                prospero_salina_usbphy_attach(d);
                prospero_salina_xhci_attach(d, "salina-usb0");
            }
            if (f == 5) {
                prospero_regfn_preset(d, 4, 0x4000, 0x11000100);
                /*
                 * spcie attach (8050a630): writes 1 to BAR4 +0x22004 and
                 * polls +0x22000 & 7 == 4, later writes 0 and polls bit 2
                 * clear (request/acknowledge; the meaning is not known).
                 */
                prospero_regfn_add_ack(d, 4, 0x22004, 1, 0x22000, 4, 0);
                /* Serial flash interface in BAR0 (salina_sflash.c). */
                prospero_salina_sflash_attach(d);
                /* ICC doorbells + shared window, EMC HLE (salina_emc.c). */
                prospero_salina_emc_attach(d);
                /*
                 * Salina Timer/WDT ("mtktimer", 8086a9b0): counters i = 0, 1
                 * at BAR4 +0x20018 + 16 * i, polled until they advance.
                 * 25 MHz: TSC calibration (806bc8a0) counts 25,000,000 ticks
                 * and scales by 25,000,000 (806bca6d); at the former 13 MHz
                 * it measured 3,078,550,550 Hz = 1.6 GHz x 25/13.
                 */
                prospero_regfn_add_counter(d, 4, 0x20018, 25000000);
                prospero_regfn_add_counter(d, 4, 0x20028, 25000000);
                /*
                 * Salina RTC (0xffffffff806a5860 / 0xffffffff806a5950):
                 * BAR4 +0x00cc status (0x100 Battery OK | 0x200 Clock OK),
                 * BAR4 +0x00d0 1 Hz Unix epoch seconds counter.
                 */
                prospero_regfn_preset(d, 4, 0x00cc, 0x300);
                prospero_regfn_add_hook(d, salina_rtc_hook, d);
                prospero_regfn_add_reset_hook(d, salina_rtc_reset, d);
                prospero_regfn_add_counter_base(d, 4, 0x00d0, 1, 1700000000u);
                /* Gigabit Ethernet at 40:00.2 (salina_gbe.c). */
                prospero_salina_gbe_attach(gbe, d);
            }
        }
    }
    /*
     * 40:00.15 (devfn 0x15): Microchip Switchtec_x28 (11f8:4028, class 068000).
     * The kernel's nvme driver attaches it as nvme1 with BAR0 = Switchtec GAS
     * and BAR4 = NVMe registers.
     */
    prospero_switchtec_create(OBJECT(ms), soc_bus);
    gpu = pci_new_multifunction(PCI_DEVFN(0, 0), TYPE_PROSPERO_GPU);
    object_property_add_child(OBJECT(ms), "prospero-gpu", OBJECT(gpu));
    pci_realize_and_unref(gpu, gpu_bus, &error_fatal);
    /*
     * 20:00.1: HDMI audio (azalia.c). The driver matches the ID only; the
     * function number is the usual one of an AMD GPU's audio function.
     */
    {
        PCIDevice *az = pci_new_multifunction(PCI_DEVFN(0, 1),
                                              TYPE_PROSPERO_AZALIA);

        object_property_add_child(OBJECT(ms), "prospero-azalia", OBJECT(az));
        pci_realize_and_unref(az, gpu_bus, &error_fatal);
    }
    prospero_psp_pci_create(OBJECT(ms), gpu_bus, SYS_BUS_DEVICE(psp));
    /*
     * MP4 coprocessor, 1022:13ef (driver "mp4", probe 80dcea10; attach
     * allocates BAR2, rid 0x18, and later code reaches +0x10500 of it).
     * The a53io driver needs its softc (a53io_ariel_initialize_boot-
     * configuration 80b79ec0 fails ENXIO without it, leaving the SCF
     * buffer size 0 and faulting).  Function number not known: 20:00.5
     * (in the bus-0x20 whitelist); register store only (regfn.c).
     */
    {
        static const uint32_t mp4_bars[6] = { 0, 0, 1 * MiB, 0, 0, 0 };

        /* +0x10058/+0x1005c: MP4's copy of the SoC timestamp (80dca910).
         * mp4_attach (80dcf124..80dcf189) allocates 4 MSI vectors (rid 1..4):
         *   vec 0: firmware boot/status (80dd2150)
         *   vec 1: a53io callback (80dd21d0)
         *   vec 2: a53mm callback (80dd2240)
         *   vec 3: auxiliary vector
         */
        PCIDevice *mp4 = prospero_regfn_create(OBJECT(ms), "prospero-mp4-pci",
                              gpu_bus, PCI_DEVFN(0, 5), PCI_VENDOR_ID_AMD,
                              0x13ef, 0x108000, mp4_bars, 4, 2, 0x10058, 0,
                              false);

        /* MP4 firmware boot handshake HLE (mp4_fw.c). */
        prospero_mp4_fw_attach(mp4);
    }
    /*
     * AJM (Audio CoProcessor Job Manager), 1022:13eb (driver "ajm", probe
     * 80892a30, attach 80892b40).  Unconditionally registers
     * ajmMemoryExtendedMemoryHandler on process_exit_vmspace_exit_done, which
     * dereferences the global ajm softc (841aa2a8); exposing the PCI function
     * lets ajm attach and initialize its softc cleanly.
     */
    {
        static const uint32_t ajm_bars[6] = { 1 * MiB, 0, 0, 0, 0, 0 };

        PCIDevice *ajm = prospero_regfn_create_pasid(
            OBJECT(ms), "prospero-ajm-pci",
            gpu_bus, PCI_DEVFN(0, 4),
            PCI_VENDOR_ID_AMD, 0x13eb,
            0x048000, ajm_bars, 1, -1, 0, 0,
            true, true);
        /*
         * AJM / ACP bring-up handshakes (0xffffffff80636cf0..0xffffffff80636ea0):
         * - BAR0 +0xe04 bit 0 (power/clock enable) -> +0xe08 bit 0 ready
         * - BAR0 +0xe00 bit 8 (SoftResetAud) -> +0xe00 bit 24 (SoftResetAudDone)
         */
        prospero_regfn_add_ack(ajm, 0, 0xe04, 0x1, 0xe08, 0x1, 0x0);
        prospero_regfn_add_ack(ajm, 0, 0xe00, 0x100, 0xe00, 0x01000100, 0x0);
        prospero_regfn_add_ack(ajm, 0, 0xcbc, 0x1, 0xcbc, 0xffffffffu, 0x0);
        /* ACP DSP batch service HLE (ajm_acp.c, ajm_celt.c). */
        prospero_ajm_acp_attach(ajm);
    }
}


static char *prospero_get_titania(Object *obj, Error **errp)
{
    return g_strdup(PROSPERO_MACHINE(obj)->titania);
}

static void prospero_set_titania(Object *obj, const char *v, Error **errp)
{
    ProsperoMachineState *pms = PROSPERO_MACHINE(obj);
    g_free(pms->titania);
    pms->titania = g_strdup(v);
}

static char *prospero_get_hv(Object *obj, Error **errp)
{
    return g_strdup(PROSPERO_MACHINE(obj)->hv_unsupported);
}

static void prospero_set_hv(Object *obj, const char *v, Error **errp)
{
    ProsperoMachineState *pms = PROSPERO_MACHINE(obj);
    g_free(pms->hv_unsupported);
    pms->hv_unsupported = g_strdup(v);
}

static void prospero_get_virtual_clock_ns(Object *obj, Visitor *v,
                                         const char *name, void *opaque,
                                         Error **errp)
{
    int64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    visit_type_int64(v, name, &ns, errp);
}

typedef struct ProsperoRamLayout {
    MemoryRegion *ram;
    GString *ranges;
} ProsperoRamLayout;

/* Report only CPU-visible slices of the shared RAM block.  The FlatView
 * resolves the i440FX aliases and excludes any intervening MMIO overlays.
 * The backing offset identifies shared bytes without exposing host pointers.
 */
static bool prospero_ram_range(Int128 start, Int128 len, const MemoryRegion *mr,
                               hwaddr offset, void *opaque)
{
    ProsperoRamLayout *layout = opaque;
    GString *ranges = layout->ranges;

    if (mr == layout->ram) {
        g_string_append_printf(ranges, "%s[%" PRIu64 ",%" PRIu64 ",%"
                               PRIu64 "]", ranges->len ? "," : "",
                               int128_get64(start), int128_get64(len), offset);
    }
    return false;
}

static char *prospero_get_ram_layout(Object *obj, Error **errp)
{
    MachineState *ms = MACHINE(obj);
    g_autoptr(GString) ranges = g_string_new(NULL);
    ProsperoRamLayout layout = { .ram = ms->ram, .ranges = ranges };

    if (ms->ram) {
        RCU_READ_LOCK_GUARD();
        flatview_for_each_range(address_space_to_flatview(&address_space_memory),
                                prospero_ram_range, &layout);
    }
    return g_strdup_printf("{\"ram_bytes\":%" PRIu64 ",\"ranges\":[%s]}",
                           ms->ram_size, ranges->str);
}

static void prospero_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    /* PIIX to 00:06.x: 00:01.0/00:01.1 are AMD functions (fabric.c). */
    PC_MACHINE_CLASS(oc)->south_bridge_devfn = PCI_DEVFN(6, 0);
    pc_i440fx_parent_init = mc->init;
    mc->init = prospero_init;
    mc->desc = "Prospero (PS5) laboratory platform (i440FX base)";
    mc->is_default = false;
    mc->alias = NULL;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("EPYC");
    mc->default_ram_size = 16 * GiB;
    compat_props_add(mc->compat_props, prospero_cpu_defaults,
                     G_N_ELEMENTS(prospero_cpu_defaults));
    object_class_property_add_str(oc, "titania", prospero_get_titania,
                                  prospero_set_titania);
    object_class_property_set_description(oc, "titania",
        "Chardev id receiving Titania console UART output");
    object_class_property_add_str(oc, "hv-unsupported", prospero_get_hv,
                                  prospero_set_hv);
    object_class_property_set_description(oc, "hv-unsupported",
        "Action for unknown hypervisor calls: stop (default) or ud");
    object_class_property_add(oc, "virtual-clock-ns", "int64_t",
                              prospero_get_virtual_clock_ns, NULL, NULL, NULL);
    object_class_property_set_description(oc, "virtual-clock-ns",
        "Current QEMU virtual clock in nanoseconds");
    object_class_property_add_str(oc, "uma-ram-layout",
                                  prospero_get_ram_layout, NULL);
    object_class_property_set_description(oc, "uma-ram-layout",
        "Shared RAM size and visible [GPA, bytes, backing offset] ranges (JSON)");
}

static const TypeInfo prospero_machine_info = {
    .name = TYPE_PROSPERO_MACHINE,
    .parent = MACHINE_TYPE_NAME("pc-i440fx-11.0"),
    .instance_size = sizeof(ProsperoMachineState),
    .class_init = prospero_class_init,
};

static void prospero_machine_register(void)
{
    type_register_static(&prospero_machine_info);
}
type_init(prospero_machine_register)
