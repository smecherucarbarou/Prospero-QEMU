/* SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental retention of four words written by Globe's
 * mp4_set_param_for_assist_mode. No MP4 commands/completion or DMA modeled.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/isa/isa.h"
#include "hw/core/resettable.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "qom/object.h"

#define TYPE_PS5_MP4_ASSIST "ps5-mp4-assist"
OBJECT_DECLARE_SIMPLE_TYPE(Mp4Assist, PS5_MP4_ASSIST)
struct Mp4Assist {
    ISADevice parent_obj;
    MemoryRegion mmio;
    uint32_t words[4];
    uint32_t valid;
};

static int mp4_index(hwaddr addr, unsigned size)
{
    return size == 4 && addr <= 0x3000 && !(addr & 0xfff) ? addr >> 12 : -1;
}

static MemTxResult mp4_read(void *opaque, hwaddr addr, uint64_t *value,
                            unsigned size, MemTxAttrs attrs)
{
    Mp4Assist *s = opaque;
    int n = mp4_index(addr, size);
    if (n < 0 || !(s->valid & (1u << n))) {
        return MEMTX_ERROR;
    }
    *value = s->words[n];
    qemu_log_mask(LOG_GUEST_ERROR, "PS5LAB_MP4_READ offset=%04" HWADDR_PRIx
                  " value=%08x size=4\n", addr, s->words[n]);
    return MEMTX_OK;
}

static MemTxResult mp4_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    Mp4Assist *s = opaque;
    int n = mp4_index(addr, size);
    if (n < 0) {
        return MEMTX_ERROR;
    }
    s->words[n] = value;
    s->valid |= 1u << n;
    qemu_log_mask(LOG_GUEST_ERROR, "PS5LAB_MP4_WRITE offset=%04" HWADDR_PRIx
                  " value=%08x size=4\n", addr, s->words[n]);
    return MEMTX_OK;
}

static const MemoryRegionOps mp4_ops = {
    .read_with_attrs = mp4_read, .write_with_attrs = mp4_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4, .unaligned = false },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void mp4_reset(Object *obj, ResetType type)
{
    Mp4Assist *s = PS5_MP4_ASSIST(obj);
    memset(s->words, 0, sizeof(s->words));
    s->valid = 0; /* No readable reset value is asserted. */
}

static void mp4_realize(DeviceState *dev, Error **errp)
{
    Mp4Assist *s = PS5_MP4_ASSIST(dev);
    memory_region_init_io(&s->mmio, OBJECT(dev), &mp4_ops, s, TYPE_PS5_MP4_ASSIST, 0x4000);
    memory_region_add_subregion(get_system_memory(), 0xe04f6000, &s->mmio);
}

static void mp4_unrealize(DeviceState *dev)
{
    Mp4Assist *s = PS5_MP4_ASSIST(dev);
    memory_region_del_subregion(get_system_memory(), &s->mmio);
}

static int mp4_post_load(void *opaque, int version_id)
{
    Mp4Assist *s = opaque;
    return s->valid & ~0xfu ? -EINVAL : 0;
}

static const VMStateDescription vmstate_mp4 = {
    .name = TYPE_PS5_MP4_ASSIST,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = mp4_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(words, Mp4Assist, 4),
        VMSTATE_UINT32(valid, Mp4Assist),
        VMSTATE_END_OF_LIST()
    },
};

static void mp4_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    dc->realize = mp4_realize; dc->unrealize = mp4_unrealize;
    dc->vmsd = &vmstate_mp4;
    dc->hotpluggable = false;
    dc->desc = "Experimental MP4 assist configuration retention only";
    rc->phases.hold = mp4_reset;
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo mp4_type = {
    .name = TYPE_PS5_MP4_ASSIST, .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(Mp4Assist), .class_init = mp4_class_init,
};
static void mp4_register_types(void) { type_register_static(&mp4_type); }
type_init(mp4_register_types)
