/*
 * Prospero root-complex function (00:00.0) with its SMN window.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel):
 *  - driver "pcirc" (driver_t 834f3828, bus "pci") probes vendor 0x1022
 *    device 0x13e0 ("PCI Root Complex", 80e28cc0) and stores its softc in
 *    a global (attach 80e28e30);
 *  - 80e28b40 writes an address to config 0x60 and data to 0x64 under a
 *    mutex; the companion read path reads data from 0x64.  This is the
 *    AMD System Management Network index/data pair of the root complex.
 *  - 00:00.0 is in the kernel's PCI whitelist (817021e0).
 * Without this function no driver attaches at 00:00.0 and the first SMN
 * access dereferences the missing softc.
 *
 * The board stays QEMU's i440FX: its 82441 function, which SeaBIOS needs
 * for PAM/SMRAM, is moved to 00:07.0 (not in the kernel's whitelist, so
 * the kernel never probes it).  SMN targets are not modelled: the window is a sparse
 * store (written values read back, others read 0) with every distinct
 * address reported once (bounded), so the original consumers can be
 * modelled from evidence.  At most PROSPERO_SMN_SLOTS addresses are kept;
 * further new addresses are reported and dropped.
 *
 * MP1 (SMU) message interface: EXPERIMENTAL compatibility stub.
 * The kernel's mp1fw driver uses MP1_C2PMSG_66 (message, SMN 0x03b10a08),
 * _82 (argument, 0x03b10a48) and _90 (response, 0x03b10a68), the layout
 * and protocol of Linux amdgpu smu_cmn (wait 90 != 0, clear 90, write
 * 82, write 66, wait 90 != 0; 1 = OK) with PPSMC message numbers (the
 * kernel names 0x0F PPSMC_MSG_QueryGfxclk).  No SMU firmware runs; power
 * management messages are acknowledged at once (response 1) so the
 * kernel does not spend its timeouts.  Query results are approximations,
 * not measurements: QueryGfxclk returns 2230 (MHz, the published PS5 GPU
 * peak); other messages leave the argument register unchanged.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

#define PROSPERO_SMN_SLOTS  256
#define SMN_INDEX           0x60
#define SMN_DATA            0x64
#define SMN_INDEX2          0xf8    /* a second pair, only stored here */
#define SMN_DATA2           0xfc
#define MP1_MSG             0x03b10a08  /* MP1_C2PMSG_66 (PPSMC) */
#define MP1_ARG             0x03b10a48  /* MP1_C2PMSG_82 */
#define MP1_RESP            0x03b10a68  /* MP1_C2PMSG_90 */
#define MP1_TEST_MSG        0x03b10a20  /* MP1_C2PMSG_72 (TESTSMC) */
#define MP1_TEST_ARG        0x03b10a88  /* MP1_C2PMSG_98 */
#define MP1_TEST_RESP       0x03b10a80  /* MP1_C2PMSG_96 */
#define MP1_CH1_MSG         0x03b10a0c  /* MP1_C2PMSG_67 */
#define MP1_CH1_RESP        0x03b10a6c  /* MP1_C2PMSG_91 */
#define MP1_CH2_MSG         0x03b10a10  /* MP1_C2PMSG_68 */
#define MP1_CH2_ARG         0x03b10a50  /* MP1_C2PMSG_84 */
#define MP1_CH2_RESP        0x03b10a70  /* MP1_C2PMSG_92 */
/* Model-private slot (not a hardware register): last requested DF P-state. */
#define MP1_DF_PSTATE       0xfffffff0
/*
 * mp3 "TEE" coprocessor C2P command block (SMN 0x5210xxx), used by the
 * 07.00 kernel's mp3 sysinit (80bd4120).  The version/alive handshake
 * (80bd4b10) writes a command word to MP3_CMD and polls it until bit 31
 * ("command done") is set, then reads MP3_STATUS for firmware version 7
 * (field 0x00ff0000 == 0x00070000).  This is the same command-completion
 * model already used for MP1 above: the command is acknowledged at once so
 * the kernel does not spend its timeouts.  No mp3 firmware runs and no
 * command result data is produced -- only the completion bit and the
 * version field are modelled.
 */
#define MP3_CMD             0x05210544
#define MP3_STATUS          0x0521005c
#define MP3_CMD_DONE        0x80000000u
#define MP3_FW_VERSION      0x00070000u

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoRc, PROSPERO_RC)

struct ProsperoRc {
    PCIDevice parent_obj;
    uint32_t index;
    uint32_t used;
    uint32_t addr[PROSPERO_SMN_SLOTS];
    uint32_t val[PROSPERO_SMN_SLOTS];
    uint32_t dropped;
    uint32_t mp1_logged;
    QemuMutex lock;             /* the SMN fields: ECAM comes without the BQL */
};


static int smn_slot(ProsperoRc *s, uint32_t addr, bool create, bool write,
                    uint32_t v)
{
    for (uint32_t i = 0; i < s->used; i++) {
        if (s->addr[i] == addr) {
            return i;
        }
    }
    qemu_log_mask(LOG_UNIMP, "prospero-rc: first SMN %s 0x%08x = 0x%08x\n",
                  write ? "write" : "read", addr, write ? v : 0);
    if (!create) {
        return -1;
    }
    if (s->used == PROSPERO_SMN_SLOTS) {
        s->dropped++;
        return -1;
    }
    s->addr[s->used] = addr;
    s->val[s->used] = 0;
    return s->used++;
}

static void smn_set(ProsperoRc *s, uint32_t addr, uint32_t v)
{
    int i = smn_slot(s, addr, true, true, v);

    if (i >= 0) {
        s->val[i] = v;
    }
}

static void mp1_message(ProsperoRc *s, uint32_t msg_reg, uint32_t msg)
{
    if (s->mp1_logged++ < 64) {
        qemu_log_mask(LOG_UNIMP, "prospero-rc: MP1 message reg=0x%08x msg=0x%02x (stub ack)\n",
                      msg_reg, msg);
    }
    if (msg_reg == MP1_MSG) {
        if (msg == 0x0f) {                  /* PPSMC_MSG_QueryGfxclk */
            smn_set(s, MP1_ARG, 2230);
        } else if (msg == 0x12) {           /* request DF (memory) P-state */
            int i = smn_slot(s, MP1_ARG, true, false, 0);

            smn_set(s, MP1_DF_PSTATE, i < 0 ? 0 : s->val[i]);
        } else if (msg == 0x13) {
            /*
             * mp1_request_df_pstate (808561e0) polls this until it returns
             * the requested state, and raises a fatal exception if not.
             */
            int i = smn_slot(s, MP1_DF_PSTATE, true, false, 0);

            smn_set(s, MP1_ARG, i < 0 ? 0 : s->val[i]);
        }
        smn_set(s, MP1_RESP, 1);
    } else if (msg_reg == MP1_TEST_MSG) {
        if (msg == 0x38 || msg == 0x39) {   /* TESTSMC QueryFclk/QueryUclk */
            smn_set(s, MP1_TEST_ARG, 1600);
        }
        smn_set(s, MP1_TEST_RESP, 1);
    } else if (msg_reg == MP1_CH1_MSG) {
        smn_set(s, MP1_CH1_RESP, 1);
    } else if (msg_reg == MP1_CH2_MSG) {
        smn_set(s, MP1_CH2_RESP, 1);
    }
}

static uint32_t rc_config_read(PCIDevice *d, uint32_t a, int len)
{
    ProsperoRc *s = PROSPERO_RC(d);
    QEMU_LOCK_GUARD(&s->lock);

    if (a == SMN_INDEX && len == 4) {
        return s->index;
    }
    if (a == SMN_DATA && len == 4) {
        int i = smn_slot(s, s->index, true, false, 0);
        return i < 0 ? 0 : s->val[i];
    }
    if ((a == SMN_INDEX2 || a == SMN_DATA2) && len == 4) {
        return pci_get_long(d->config + a);
    }
    return pci_default_read_config(d, a, len);
}

static void rc_config_write(PCIDevice *d, uint32_t a, uint32_t v, int len)
{
    ProsperoRc *s = PROSPERO_RC(d);
    QEMU_LOCK_GUARD(&s->lock);

    if (a == SMN_INDEX && len == 4) {
        s->index = v;
        return;
    }
    if (a == SMN_DATA && len == 4) {
        smn_set(s, s->index, v);
        if (s->index == MP1_MSG || s->index == MP1_TEST_MSG ||
            s->index == MP1_CH1_MSG || s->index == MP1_CH2_MSG) {
            mp1_message(s, s->index, v);
        } else if (s->index == MP3_CMD) {
            /* acknowledge the mp3 command: set the "done" bit for the poll */
            smn_set(s, MP3_CMD, v | MP3_CMD_DONE);
        }
        return;
    }
    if ((a == SMN_INDEX2 || a == SMN_DATA2) && len == 4) {
        pci_set_long(d->config + a, v);
        return;
    }
    pci_default_write_config(d, a, v, len);
}

/*
 * The SMN index and data registers, which need no BQL: the memory controller
 * thread of the 13.20 kernel uses the second pair 6000 times per second.
 */
bool prospero_rc_smn(PCIDevice *d, uint32_t a, unsigned size)
{
    return (a == SMN_INDEX || a == SMN_DATA || a == SMN_INDEX2 ||
            a == SMN_DATA2) && size == 4 &&
           object_dynamic_cast(OBJECT(d), TYPE_PROSPERO_RC);
}

static char *rc_get_log(Object *obj, Error **errp)
{
    ProsperoRc *s = PROSPERO_RC(obj);
    GString *g = g_string_new(NULL);

    g_string_append_printf(g, "{\"dropped\":%u,\"smn\":{", s->dropped);
    for (uint32_t i = 0; i < s->used; i++) {
        g_string_append_printf(g, "%s\"0x%08x\":%u", i ? "," : "",
                               s->addr[i], s->val[i]);
    }
    g_string_append(g, "}}");
    return g_string_free(g, false);
}

static void rc_reset(DeviceState *dev)
{
    ProsperoRc *s = PROSPERO_RC(dev);

    s->index = 0;
    s->used = 0;
    s->dropped = 0;
    smn_set(s, MP1_RESP, 1);            /* SMU idle: previous message done */
    smn_set(s, MP1_TEST_RESP, 1);       /* TESTSMC idle (MP1_C2PMSG_96) */
    smn_set(s, MP1_CH1_RESP, 1);        /* channel 1 idle (MP1_C2PMSG_91) */
    smn_set(s, MP1_CH2_RESP, 1);        /* channel 2 idle (MP1_C2PMSG_92) */
    smn_set(s, MP3_STATUS, MP3_FW_VERSION); /* mp3 fw version 7, ready */
}

static const VMStateDescription vmstate_rc = {
    .name = TYPE_PROSPERO_RC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, ProsperoRc),
        VMSTATE_UINT32(index, ProsperoRc),
        VMSTATE_UINT32(used, ProsperoRc),
        VMSTATE_UINT32_ARRAY(addr, ProsperoRc, PROSPERO_SMN_SLOTS),
        VMSTATE_UINT32_ARRAY(val, ProsperoRc, PROSPERO_SMN_SLOTS),
        VMSTATE_END_OF_LIST()
    },
};

static void rc_instance_init(Object *obj)
{
    qemu_mutex_init(&PROSPERO_RC(obj)->lock);
    object_property_add_str(obj, "smn-log", rc_get_log, NULL);
}


static void rc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(oc);

    k->config_write = rc_config_write;
    k->config_read = rc_config_read;
    k->vendor_id = PCI_VENDOR_ID_AMD;
    k->device_id = 0x13e0;
    k->revision = 0;
    k->class_id = PCI_CLASS_BRIDGE_HOST;
    dc->vmsd = &vmstate_rc;
    dc->user_creatable = false;
    device_class_set_legacy_reset(dc, rc_reset);
    dc->desc = "Prospero root complex function (SMN window as a store)";
}

static const TypeInfo rc_info = {
    .name = TYPE_PROSPERO_RC,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(ProsperoRc),
    .instance_init = rc_instance_init,
    .class_init = rc_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { }
    },
};

static void rc_register(void)
{
    type_register_static(&rc_info);
}
type_init(rc_register)
