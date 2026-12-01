/*
 * Prospero MP4 assist parameter registers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The 07.00 kernel's mp4_set_param_for_assist_mode writes four 32-bit
 * parameters at 0x1000 strides.  Only that retention is modelled: no MP4
 * command, completion or DMA.  Reading a word that was never written is
 * an access error (no reset value is known).
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoMp4, PROSPERO_MP4)

struct ProsperoMp4 {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t words[4];
    uint32_t valid;
};

static int mp4_index(hwaddr addr)
{
    return addr <= 0x3000 && !(addr & 0xfff) ? addr >> 12 : -1;
}

static MemTxResult mp4_read(void *opaque, hwaddr addr, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    ProsperoMp4 *s = opaque;
    int n = mp4_index(addr);

    if (n < 0 || !(s->valid & (1u << n))) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: read of unwritten/unmodelled "
                      "offset 0x%" HWADDR_PRIx "\n", addr);
        return MEMTX_ERROR;
    }
    *value = s->words[n];
    return MEMTX_OK;
}

static MemTxResult mp4_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    ProsperoMp4 *s = opaque;
    int n = mp4_index(addr);

    if (n < 0) {
        qemu_log_mask(LOG_UNIMP, "prospero-mp4: write of unmodelled offset 0x%"
                      HWADDR_PRIx "\n", addr);
        return MEMTX_ERROR;
    }
    s->words[n] = value;
    s->valid |= 1u << n;
    return MEMTX_OK;
}

static const MemoryRegionOps mp4_ops = {
    .read_with_attrs = mp4_read,
    .write_with_attrs = mp4_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void mp4_reset(DeviceState *dev)
{
    ProsperoMp4 *s = PROSPERO_MP4(dev);

    memset(s->words, 0, sizeof(s->words));
    s->valid = 0;
}

static void mp4_init(Object *obj)
{
    ProsperoMp4 *s = PROSPERO_MP4(obj);

    memory_region_init_io(&s->mmio, obj, &mp4_ops, s, TYPE_PROSPERO_MP4, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const VMStateDescription vmstate_mp4 = {
    .name = TYPE_PROSPERO_MP4,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(words, ProsperoMp4, 4),
        VMSTATE_UINT32(valid, ProsperoMp4),
        VMSTATE_END_OF_LIST()
    },
};

static void mp4_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, mp4_reset);
    dc->vmsd = &vmstate_mp4;
    dc->user_creatable = false;
    dc->desc = "Prospero MP4 assist parameter retention";
}

static const TypeInfo mp4_type = {
    .name = TYPE_PROSPERO_MP4,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ProsperoMp4),
    .instance_init = mp4_init,
    .class_init = mp4_class_init,
};

static void mp4_register_types(void)
{
    type_register_static(&mp4_type);
}
type_init(mp4_register_types)
