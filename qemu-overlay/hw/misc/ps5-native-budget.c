/* SPDX-License-Identifier: GPL-2.0-or-later
 * Default-off debugger instrumentation. No guest address space or CPU writes.
 * With icount shift=0, a virtual deadline bounds native execution events.
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/isa/isa.h"
#include "migration/vmstate.h"
#include "exec/icount.h"
#include "system/runstate.h"
#include "qom/object.h"

#define TYPE_PS5_NATIVE_BUDGET "ps5-native-budget"
OBJECT_DECLARE_SIMPLE_TYPE(NativeBudget, PS5_NATIVE_BUDGET)
struct NativeBudget {
    ISADevice parent_obj;
    QEMUTimer *timer;
    uint64_t events;
    bool expired;
};

static void budget_expire(void *opaque)
{
    NativeBudget *s = opaque;
    s->events = 0;
    s->expired = true;
    vm_stop(RUN_STATE_DEBUG);
}

static void budget_set(Object *obj, Visitor *v, const char *name,
                       void *opaque, Error **errp)
{
    NativeBudget *s = PS5_NATIVE_BUDGET(obj);
    uint64_t events;
    if (!visit_type_uint64(v, name, &events, errp)) {
        return;
    }
    if (runstate_is_running() || !icount_enabled() || events > 100000000) {
        error_setg(errp, "Native budget requires stopped icount VM and <=100M events");
        return;
    }
    timer_del(s->timer);
    s->events = events;
    s->expired = false;
    if (events) {
        timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + events);
    }
}

static bool budget_expired(Object *obj, Error **errp)
{
    return PS5_NATIVE_BUDGET(obj)->expired;
}

static void budget_realize(DeviceState *dev, Error **errp)
{
    NativeBudget *s = PS5_NATIVE_BUDGET(dev);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, budget_expire, s);
}

static void budget_unrealize(DeviceState *dev)
{
    timer_free(PS5_NATIVE_BUDGET(dev)->timer);
}

static const VMStateDescription vmstate_budget = {
    .name = TYPE_PS5_NATIVE_BUDGET, .version_id = 1, .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(events, NativeBudget),
        VMSTATE_BOOL(expired, NativeBudget),
        VMSTATE_TIMER_PTR(timer, NativeBudget),
        VMSTATE_END_OF_LIST()
    },
};

static void budget_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = budget_realize;
    dc->unrealize = budget_unrealize;
    dc->vmsd = &vmstate_budget;
    dc->hotpluggable = false;
    object_class_property_add(klass, "events", "uint64", NULL, budget_set, NULL, NULL);
    object_class_property_add_bool(klass, "expired", budget_expired, NULL);
}

static const TypeInfo budget_type = {
    .name = TYPE_PS5_NATIVE_BUDGET, .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(NativeBudget), .class_init = budget_class_init,
};
static void budget_register(void) { type_register_static(&budget_type); }
type_init(budget_register)
