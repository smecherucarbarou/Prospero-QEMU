/*
 * Prospero (PS5) laboratory platform for QEMU.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Only behaviour observed in the original kernel or documented by public
 * hardware references is modelled.  Unknown contracts stop the VM with a
 * recorded reason instead of returning a fabricated result.
 */
#ifndef HW_I386_PROSPERO_H
#define HW_I386_PROSPERO_H

#include "qemu/thread.h"
#include "qom/object.h"

#define TYPE_PROSPERO_MACHINE   MACHINE_TYPE_NAME("prospero")
#define TYPE_PROSPERO_HV        "prospero-hv"
#define TYPE_PROSPERO_PSP       "prospero-psp"
#define TYPE_PROSPERO_TITANIA   "prospero-titania"
#define TYPE_PROSPERO_MP4       "prospero-mp4-assist"
#define TYPE_PROSPERO_GPU       "prospero-gpu"
#define TYPE_PROSPERO_HOSTB     "prospero-hostb"
#define TYPE_PROSPERO_GPP_SOC   "prospero-gpp-soc"
#define TYPE_PROSPERO_GPP_GFX   "prospero-gpp-gfx"
#define TYPE_PROSPERO_TITANIA_F0 "prospero-titania-f0"
#define TYPE_PROSPERO_SWITCHTEC  "prospero-switchtec"
#define TYPE_PROSPERO_TITANIA_GLUE "prospero-titania-glue"
#define TYPE_PROSPERO_REGFN     "prospero-regfn"
#define TYPE_PROSPERO_PSP_PCI   "prospero-psp-pci"
#define TYPE_PROSPERO_AZALIA    "prospero-azalia"
void prospero_audio_thread_priority(void);
/* PROSPERO_AUDIO_TRACE (azalia.c): one event of a block of sound */
void prospero_audio_trace(char ev, uint32_t value);
bool prospero_audio_tracing(void);
#define TYPE_PROSPERO_PCIFN     "prospero-pci-function"
#define PROSPERO_SOC_BUS        0x40
#define TYPE_PROSPERO_ECAM      "prospero-ecam"
#define PROSPERO_ECAM_BASE      0xd0000000ULL
#define TYPE_PROSPERO_PCIE_FN   "prospero-pcie-function"
#define TYPE_PROSPERO_RC        "prospero-root-complex"
#define PROSPERO_GPU_BUS        0x20

/* DCN scanout model inside the GPU register file (dcn.c) */
#define PROSPERO_DCN_N_OTG      4
#define PROSPERO_DCN_FIRST      0xd300u     /* DMU segment 2 base, bytes */
#define PROSPERO_DCN_END        0x16000u
typedef struct ProsperoDcn ProsperoDcn;
typedef struct ProsperoGpuCp ProsperoGpuCp;
typedef struct ProsperoGpuSdma ProsperoGpuSdma;
typedef struct ProsperoGpuEngine {
    QemuMutex ih_lock;              /* interrupt ring: any thread may post */
    PCIDevice *gpu;
    uint32_t *r;
    bool enabled;
    uint64_t packets, bytes, interrupts;
    char blocker[160];
    bool ib_active, poll_active;
    uint64_t ib_base, ib_parent, ib_ring;
    uint32_t ib_pos, ib_bytes, poll_left;
    QEMUTimer *poll_timer;
    ProsperoGpuCp *cp;
    ProsperoGpuSdma *sdma;
} ProsperoGpuEngine;
ProsperoGpuCp *prospero_gpu_cp_create(ProsperoGpuEngine *eng);
void prospero_gpu_cp_reset(ProsperoGpuCp *cp);
void prospero_gpu_cp_write(ProsperoGpuCp *cp, uint32_t off, uint32_t old);
void prospero_gpu_cp_doorbell(ProsperoGpuCp *cp, uint32_t off,
                              uint64_t value, unsigned size);
char *prospero_gpu_cp_state(ProsperoGpuCp *cp);
void prospero_gpu_shader_invalidate(void);
extern const struct VMStateDescription vmstate_prospero_gpu_engine;
ProsperoGpuEngine *prospero_gpu_engine_create(PCIDevice *gpu, uint32_t *regs,
                                              bool enabled);
void prospero_gpu_ih_rptr_write(ProsperoGpuEngine *e, uint32_t v);
void prospero_gpu_engine_write(ProsperoGpuEngine *e, uint32_t off, uint32_t old);
void prospero_gpu_engine_doorbell(ProsperoGpuEngine *e, uint32_t off,
                                  uint64_t value, unsigned size);
char *prospero_gpu_engine_state(ProsperoGpuEngine *e);
void prospero_gpu_engine_reset(ProsperoGpuEngine *e);
bool prospero_gpu_ih_push_ex(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                             uint8_t ring_id, uint8_t vmid, uint32_t context);
bool prospero_gpu_ih_post(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                          uint8_t ring_id, uint8_t vmid, uint32_t context,
                          bool *msi);
void prospero_gpu_ih_notify(ProsperoGpuEngine *e);
bool prospero_gpu_ih_push(ProsperoGpuEngine *e, uint8_t client, uint8_t source,
                         uint32_t context);
ProsperoDcn *prospero_dcn_create(PCIDevice *gpu, uint32_t *regs,
                                 int64_t *otg_start_ns, int64_t *flip_due,
                                 uint64_t *flip_addr, QEMUTimer **irq_timers,
                                 ProsperoGpuEngine *engine);
void prospero_dcn_reset(ProsperoDcn *d);
int prospero_dcn_restore(ProsperoDcn *d, bool has_flip_vmids);
extern const struct VMStateDescription vmstate_prospero_dcn_flip_vmids;
uint32_t prospero_dcn_read(ProsperoDcn *d, uint32_t off, uint32_t v);
void prospero_dcn_write(ProsperoDcn *d, uint32_t off, uint32_t v,
                        uint32_t old);
const char *prospero_dcn_state(ProsperoDcn *d);

/* Physical addresses observed in the 07.00 kernel's own constants. */
#define PROSPERO_TITANIA_BASE   0xc1010100ULL  /* console UART, 16 bytes */
#define PROSPERO_MP4_BASE       0xe04f6000ULL  /* MP4 assist, 4 words    */
#define PROSPERO_PSP_PAGE       0xfdc10000ULL  /* PSP C2P mailbox page   */
#define PROSPERO_PSP_CMDRESP    0x570          /* returned by 808c4580   */

#define PROSPERO_TMR_SLOTS      64

typedef struct ProsperoTmr {
    bool reserved;      /* hypervisor reservation (VMMCALL 0x14) */
    bool committed;     /* PSP accepted matching descriptor (cmd 0x75) */
    uint64_t base;
    uint64_t length;
} ProsperoTmr;

/* Hypervisor model, consulted by the PSP mailbox for TMR commands. */
Object *prospero_hv_get(void);
ProsperoTmr *prospero_hv_tmr(Object *hv, uint32_t id);
void prospero_hv_note_blocker(Object *hv, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);

void prospero_fabric_create(Object *owner, PCIBus *root, PCIBus **soc_bus,
                            PCIBus **gpu_bus);
void prospero_ecam_create(Object *owner, PCIBus *root);
bool prospero_rc_smn(PCIDevice *d, uint32_t a, unsigned size);
PCIDevice *prospero_titania_f0_create(Object *owner, PCIBus *bus);
PCIDevice *prospero_switchtec_create(Object *owner, PCIBus *bus);
PCIDevice *prospero_titania_glue_create(Object *owner, PCIBus *bus);
/* hv_iommu.c: DMA translation the hypervisor's IOMMU calls configure. */
void prospero_hv_iommu_cover(Object *owner, PCIBus *bus);
bool prospero_hv_iommu_attach(uint16_t devid);
void prospero_hv_iommu_set_cmdbuf(uint64_t pa);
void prospero_regfn_preset(PCIDevice *d, int bar, uint32_t offset,
                           uint32_t value);
typedef void (*ProsperoRegFnHook)(void *opaque, int bar, uint64_t offset,
                                  uint64_t value, unsigned size,
                                  uint8_t *store);
void prospero_regfn_add_hook(PCIDevice *d, ProsperoRegFnHook hook,
                             void *opaque);
typedef void (*ProsperoRegFnResetHook)(void *opaque);
void prospero_regfn_add_reset_hook(PCIDevice *d, ProsperoRegFnResetHook hook,
                                   void *opaque);
void prospero_regfn_set_lockless_hooks(PCIDevice *d, bool on);
uint8_t *prospero_regfn_store(PCIDevice *d, int bar);
MemoryRegion *prospero_regfn_bar_mr(PCIDevice *d, int bar);
void prospero_regfn_msi(PCIDevice *d, unsigned vector);
void prospero_salina_emc_attach(PCIDevice *glue);
void prospero_ajm_acp_attach(PCIDevice *ajm);
typedef struct Mp4FwState Mp4FwState;
extern const VMStateDescription vmstate_prospero_mp4_fw;
void prospero_regfn_set_mp4(PCIDevice *dev, Mp4FwState *mp4);
void prospero_salina_gbe_attach(PCIDevice *fn, PCIDevice *glue);
void prospero_mp4_fw_attach(PCIDevice *mp4);
void prospero_salina_usbphy_attach(PCIDevice *fn);
void prospero_salina_sflash_attach(PCIDevice *glue);
void prospero_salina_ahci_attach(PCIDevice *fn, const char *drive_id);
typedef struct AHCIState AHCIState;
void prospero_regfn_set_ahci(PCIDevice *dev, AHCIState *ahci);
void prospero_salina_xhci_attach(PCIDevice *fn, const char *drive_id);
void prospero_regfn_add_counter(PCIDevice *d, int bar, uint32_t offset,
                                uint64_t hz);
void prospero_regfn_add_counter_base(PCIDevice *d, int bar, uint32_t offset,
                                     uint64_t hz, uint32_t base);
void prospero_regfn_add_ack(PCIDevice *d, int bar, uint32_t ctl,
                            uint32_t ctl_mask, uint32_t sts,
                            uint32_t sts_set, uint32_t sts_clear);
bool prospero_hv_iommu_set_root(uint16_t devid, uint32_t pasid, uint64_t root);
PCIDevice *prospero_regfn_create(Object *owner, const char *name, PCIBus *bus,
                                 int devfn, uint16_t vendor, uint16_t device,
                                 uint32_t class_code, const uint32_t *bars,
                                 uint32_t msi_vectors, int socts_bar,
                                 uint32_t socts_offset, uint8_t revision,
                                 bool pcie);
PCIDevice *prospero_regfn_create_pasid(Object *owner, const char *name,
                                       PCIBus *bus, int devfn, uint16_t vendor,
                                       uint16_t device, uint32_t class_code,
                                       const uint32_t *bars,
                                       uint32_t msi_vectors, int socts_bar,
                                       uint32_t socts_offset, uint8_t revision,
                                       bool pcie, bool pasid);
/* prospero_sbl_doorbell result bit: a reply was written at pa; post it. */
#define PROSPERO_SBL_REPLY  (1u << 31)
typedef struct ProsperoSblMigration ProsperoSblMigration;
extern const VMStateDescription vmstate_prospero_sbl;
ProsperoSblMigration *prospero_sbl_migration(void);
uint32_t prospero_sbl_doorbell(unsigned channel, uint32_t cmd, uint64_t pa);
void prospero_sbl_reset(void);
/* C2P command 0x79 (synchronous SysMail); false = failed with -5 */
bool prospero_sbl_sysmail_sync(uint64_t pa);
void prospero_psp_pci_notify(void);
bool prospero_sbl_scanout_region(unsigned index, uint64_t *base,
                                 uint64_t *size);
typedef struct SysBusDevice SysBusDevice;
void prospero_psp_pci_create(Object *owner, PCIBus *bus, SysBusDevice *mbox);
PCIDevice *prospero_pcifn_create(Object *owner, const char *name, PCIBus *bus,
                                 int devfn, uint16_t vendor, uint16_t device,
                                 uint32_t class_code, bool pcie);

#endif
