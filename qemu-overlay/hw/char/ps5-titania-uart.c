/* SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental TX-only model of the protocol described in reference
 * ps5_wp3/wp3_2_console_chain.md section 2. Not a Titania specification.
 * ISA is a QEMU attachment convenience; no claim of a physical ISA device.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/resettable.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "trace/trace-hw_char.h"

#define TYPE_PS5_TITANIA_UART "ps5-titania-uart"
OBJECT_DECLARE_SIMPLE_TYPE(TitaniaState, PS5_TITANIA_UART)
#define TITANIA_BASE 0xc1010100ULL
#define TITANIA_BUSY 0x800

struct TitaniaState {
    ISADevice parent_obj;
    MemoryRegion mmio;
    CharFrontend chr;
    QEMUTimer *tx_timer;
    uint32_t tx_delay_ns;
    bool sony_init_compat;
    uint32_t config_reset;
    uint32_t config;
    uint8_t pending_byte;
    bool pending;
};

static void titania_tx(void *opaque)
{
    TitaniaState *s = opaque;
    int written = qemu_chr_fe_write(&s->chr, &s->pending_byte, 1);
    trace_ps5lab_titania_tx(s->pending_byte, written);
    if (written == 1) {
        s->pending = false;
    } else {
        /* Retain busy and retry: never acknowledge a dropped byte. */
        qemu_log_mask(LOG_GUEST_ERROR,
                      "titania: TX backend unavailable, byte retained\n");
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  MAX(s->tx_delay_ns, 1000000));
    }
}

static uint64_t titania_read(void *opaque, hwaddr offset, unsigned size)
{
    TitaniaState *s = opaque;
    /* Experimental Sony init latch; no authentic reset, baud or IRQ claim. */
    if (s->sony_init_compat && size == 4 && (offset == 8 || offset == 0)) {
        uint32_t value = offset == 8 ? s->config : 0;
        trace_ps5lab_titania_read(offset, value, size);
        return value;
    }
    if (offset == 0xc && size == 4) {
        uint64_t value = s->pending ? TITANIA_BUSY : 0;
        trace_ps5lab_titania_read(offset, value, size);
        return value;
    }
    qemu_log_mask(LOG_GUEST_ERROR,
                  "titania: unsupported read offset=0x%" HWADDR_PRIx
                  " size=%u\n", offset, size);
    trace_ps5lab_titania_read(offset, UINT32_MAX, size);
    return UINT32_MAX;
}

static void titania_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    TitaniaState *s = opaque;
    trace_ps5lab_titania_write(offset, value, size);
    if (s->sony_init_compat && offset == 8 && size == 4) {
        s->config = value;
        return;
    }
    if (offset != 4 || size != 4) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "titania: unsupported write offset=0x%" HWADDR_PRIx
                      " size=%u\n", offset, size);
        return;
    }
    if (s->pending) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "titania: TX overrun, new byte rejected\n");
        return;
    }
    s->pending_byte = value & 0xff;
    s->pending = true;
    timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->tx_delay_ns);
}

static const MemoryRegionOps titania_ops = {
    .read = titania_read,
    .write = titania_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4,
               .unaligned = false },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void titania_reset(Object *obj, ResetType type)
{
    TitaniaState *s = PS5_TITANIA_UART(obj);
    timer_del(s->tx_timer);
    s->pending = false;
    s->pending_byte = 0;
    s->config = s->config_reset;
}

static void titania_realize(DeviceState *dev, Error **errp)
{
    TitaniaState *s = PS5_TITANIA_UART(dev);
    MemoryRegionSection section;
    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "titania requires a connected chardev");
        return;
    }
    if (!s->tx_delay_ns || s->tx_delay_ns > 1000000000) {
        error_setg(errp, "titania tx-delay-ns must be in [1, 1000000000]");
        return;
    }
    section = memory_region_find(get_system_memory(), TITANIA_BASE, 0x10);
    if (section.mr) {
        memory_region_unref(section.mr);
        error_setg(errp, "titania MMIO conflicts with an existing mapping");
        return;
    }
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, titania_tx, s);
    memory_region_init_io(&s->mmio, OBJECT(dev), &titania_ops, s,
                          TYPE_PS5_TITANIA_UART, 0x10);
    memory_region_add_subregion(get_system_memory(), TITANIA_BASE, &s->mmio);
}

static void titania_unrealize(DeviceState *dev)
{
    TitaniaState *s = PS5_TITANIA_UART(dev);
    memory_region_del_subregion(get_system_memory(), &s->mmio);
    timer_free(s->tx_timer);
}

static int titania_post_load(void *opaque, int version_id)
{
    TitaniaState *s = opaque;
    if (!s->tx_delay_ns || s->tx_delay_ns > 1000000000 ||
        s->pending != timer_pending(s->tx_timer)) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_titania = {
    .name = TYPE_PS5_TITANIA_UART,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = titania_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(tx_delay_ns, TitaniaState),
        VMSTATE_BOOL(sony_init_compat, TitaniaState),
        VMSTATE_UINT32(config_reset, TitaniaState),
        VMSTATE_UINT32(config, TitaniaState),
        VMSTATE_UINT8(pending_byte, TitaniaState),
        VMSTATE_BOOL(pending, TitaniaState),
        VMSTATE_TIMER_PTR(tx_timer, TitaniaState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property titania_properties[] = {
    DEFINE_PROP_CHR("chardev", TitaniaState, chr),
    DEFINE_PROP_BOOL("x-sony-init-compat", TitaniaState, sony_init_compat, false),
    /* Experiment seed inherited from the old unsupported-read sentinel. */
    DEFINE_PROP_UINT32("x-config-reset", TitaniaState, config_reset, UINT32_MAX),
    /* Laboratory timing, not a measured PS5 baud rate. */
    DEFINE_PROP_UINT32("tx-delay-ns", TitaniaState, tx_delay_ns, 1000),
};

static void titania_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    dc->realize = titania_realize;
    dc->unrealize = titania_unrealize;
    dc->vmsd = &vmstate_titania;
    dc->hotpluggable = false;
    dc->desc = "Experimental PS5 Titania UART TX subset (research)";
    rc->phases.hold = titania_reset;
    device_class_set_props(dc, titania_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
}

static const TypeInfo titania_type = {
    .name = TYPE_PS5_TITANIA_UART,
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(TitaniaState),
    .class_init = titania_class_init,
};

static void titania_register_types(void)
{
    type_register_static(&titania_type);
}
type_init(titania_register_types)
