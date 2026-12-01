/* SPDX-License-Identifier: GPL-2.0-or-later
 * Synthetic interrupt test peripheral. This is NOT a PS5 device/register map.
 * Exercises standard PC ISA->IOAPIC->LAPIC delivery without inventing Titania IRQs.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/irq.h"
#include "hw/isa/isa.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "migration/blocker.h"
#include "system/address-spaces.h"
#include "qom/object.h"

#define TYPE_LAB_IRQ_TIMER "ps5lab-irq-timer"
#define LAB_BASE 0xfedc0000ULL
#define LAB_ID 0x4c414249
OBJECT_DECLARE_SIMPLE_TYPE(LabIRQTimer, LAB_IRQ_TIMER)

struct LabIRQTimer {
    ISADevice parent_obj;
    MemoryRegion mmio;
    QEMUTimer *timer;
    qemu_irq irq;
    uint32_t irq_number;
    uint32_t delay_us;
    uint32_t fired_count;
    bool armed;
    bool irq_enabled;
    bool pending;
    Error *migration_blocker;
};

static void lab_update_irq(LabIRQTimer *s)
{
    qemu_set_irq(s->irq, s->pending && s->irq_enabled);
}

static void lab_expire(void *opaque)
{
    LabIRQTimer *s = opaque;
    s->armed = false;
    s->pending = true;
    s->fired_count++;
    lab_update_irq(s);
}

static uint64_t lab_read(void *opaque, hwaddr offset, unsigned size)
{
    LabIRQTimer *s = opaque;
    switch (offset) {
    case 0: return LAB_ID;
    case 4: return s->pending;
    case 8: return s->delay_us;
    case 12: return s->armed | (s->irq_enabled << 1);
    case 16: return s->fired_count;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "ps5lab-irq: unsupported read 0x%" HWADDR_PRIx "\n", offset);
        return UINT32_MAX;
    }
}

static void lab_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    LabIRQTimer *s = opaque;
    switch (offset) {
    case 4:
        if (value & ~1ULL) { break; }
        if (value & 1) { s->pending = false; }
        lab_update_irq(s);
        return;
    case 8:
        if (value < 1 || value > 1000000) { break; }
        s->delay_us = value;
        return;
    case 12:
        if (value & ~3ULL) { break; }
        timer_del(s->timer);
        s->armed = value & 1;
        s->irq_enabled = value & 2;
        if (s->armed) {
            s->pending = false;
            timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + (int64_t)s->delay_us * 1000);
        }
        lab_update_irq(s);
        return;
    }
    qemu_log_mask(LOG_GUEST_ERROR, "ps5lab-irq: unsupported write 0x%" HWADDR_PRIx " value=0x%" PRIx64 "\n", offset, value);
}

static const MemoryRegionOps lab_ops = {
    .read = lab_read, .write = lab_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4, .unaligned = false },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void lab_reset(Object *obj, ResetType type)
{
    LabIRQTimer *s = LAB_IRQ_TIMER(obj);
    timer_del(s->timer);
    s->armed = s->irq_enabled = s->pending = false;
    s->fired_count = 0;
    s->delay_us = 100;
    lab_update_irq(s);
}

static void lab_realize(DeviceState *dev, Error **errp)
{
    LabIRQTimer *s = LAB_IRQ_TIMER(dev);
    MemoryRegionSection section;
    if (s->irq_number > 15 || s->irq_number == 2) {
        error_setg(errp, "ps5lab-irq: choose ISA IRQ 0..15 excluding cascade IRQ 2");
        return;
    }
    section = memory_region_find(get_system_memory(), LAB_BASE, 0x20);
    if (section.mr) {
        memory_region_unref(section.mr);
        error_setg(errp, "ps5lab-irq: MMIO already mapped");
        return;
    }
    error_setg(&s->migration_blocker, "synthetic IRQ timer migration not implemented");
    if (migrate_add_blocker(&s->migration_blocker, errp)) { return; }
    s->irq = isa_get_irq(ISA_DEVICE(dev), s->irq_number);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lab_expire, s);
    memory_region_init_io(&s->mmio, OBJECT(dev), &lab_ops, s, TYPE_LAB_IRQ_TIMER, 0x20);
    memory_region_add_subregion(get_system_memory(), LAB_BASE, &s->mmio);
}

static void lab_unrealize(DeviceState *dev)
{
    LabIRQTimer *s = LAB_IRQ_TIMER(dev);
    qemu_set_irq(s->irq, 0);
    timer_free(s->timer);
    memory_region_del_subregion(get_system_memory(), &s->mmio);
    migrate_del_blocker(&s->migration_blocker);
}

static const Property lab_properties[] = {
    DEFINE_PROP_UINT32("irq", LabIRQTimer, irq_number, 10),
};

static void lab_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    dc->realize = lab_realize;
    dc->unrealize = lab_unrealize;
    dc->hotpluggable = false;
    dc->desc = "Synthetic PC interrupt-chain test peripheral; not PS5 hardware";
    rc->phases.hold = lab_reset;
    device_class_set_props(dc, lab_properties);
}

static const TypeInfo lab_type = {
    .name = TYPE_LAB_IRQ_TIMER, .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(LabIRQTimer), .class_init = lab_class_init,
};
static void lab_register_types(void) { type_register_static(&lab_type); }
type_init(lab_register_types)
