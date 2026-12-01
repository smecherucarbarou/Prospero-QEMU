/*
 * Prospero Titania console UART, transmit subset.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Ported from the earlier ps5-titania-uart research device.  Protocol per
 * the reference console-chain notes (wp3_2 section 2) and the 07.00
 * kernel's own accesses: TX byte at +4, busy flag 0x800 at +0xc, and an
 * initialisation read-modify-write of a configuration word at +8 (read of
 * +0 returns 0).  It is not a Titania specification: receive, baud rate
 * and interrupts are not modelled.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "chardev/char-fe.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "qapi/visitor.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoTitania, PROSPERO_TITANIA)
#define TITANIA_REG_SIZE       0x48
#define TITANIA_TX_FIFO_SIZE   256
#define TITANIA_TX_FIFO_LIMIT  128
#define TITANIA_CTRL_TXIDLE_IE 0x0040
#define TITANIA_STAT_TXIDLE    0x0020
#define TITANIA_STAT_TXFULL    0x0800
#define TITANIA_STAT_RXEMPTY   0x1000
#define TITANIA_STAT_TXEMPTY   0x2000

struct ProsperoTitania {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    CharFrontend chr;
    qemu_irq irq;
    QEMUTimer *tx_timer;
    uint32_t tx_delay_ns;
    bool sony_init_compat;
    uint32_t config_reset;
    uint32_t config;
    uint8_t tx_fifo[TITANIA_TX_FIFO_SIZE];
    uint16_t tx_head;
    uint16_t tx_count;
    bool pending;
    uint64_t tx_bytes;
};

static void titania_update_irq(ProsperoTitania *s)
{
    bool level = (s->tx_count == 0) &&
                 ((s->config & TITANIA_CTRL_TXIDLE_IE) != 0);
    qemu_set_irq(s->irq, level ? 1 : 0);
}

static void titania_tx(void *opaque)
{
    ProsperoTitania *s = opaque;

    while (s->tx_count > 0) {
        uint8_t b = s->tx_fifo[s->tx_head];
        int written = qemu_chr_fe_write(&s->chr, &b, 1);

        if (written == 1) {
            s->tx_head = (s->tx_head + 1) % TITANIA_TX_FIFO_SIZE;
            s->tx_count--;
            s->tx_bytes++;
        } else {
            /* Retain busy and retry: never acknowledge a dropped byte. */
            timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      MAX(s->tx_delay_ns, 1000000));
            return;
        }
    }
    s->pending = false;
    titania_update_irq(s);
}

static uint64_t titania_read(void *opaque, hwaddr offset, unsigned size)
{
    ProsperoTitania *s = opaque;

    if (s->sony_init_compat && (offset == 8 || offset == 0)) {
        return offset == 8 ? s->config : 0;
    }
    if (offset == 0xc) {
        uint32_t st = TITANIA_STAT_RXEMPTY;
        if (s->tx_count == 0) {
            st |= TITANIA_STAT_TXIDLE | TITANIA_STAT_TXEMPTY;
        }
        if (s->tx_count >= TITANIA_TX_FIFO_LIMIT) {
            st |= TITANIA_STAT_TXFULL;
        }
        return st;
    }
    if (offset < TITANIA_REG_SIZE) {
        return 0;
    }
    qemu_log_mask(LOG_UNIMP, "prospero-titania: read of offset 0x%"
                  HWADDR_PRIx "\n", offset);
    return UINT32_MAX;
}

static void titania_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    ProsperoTitania *s = opaque;

    if (s->sony_init_compat && offset == 8) {
        s->config = value;
        titania_update_irq(s);
        return;
    }
    if (offset != 4) {
        qemu_log_mask(LOG_UNIMP, "prospero-titania: write of offset 0x%"
                      HWADDR_PRIx "\n", offset);
        return;
    }
    if (s->tx_count >= TITANIA_TX_FIFO_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-titania: TX overrun\n");
        return;
    }
    uint16_t tail = (s->tx_head + s->tx_count) % TITANIA_TX_FIFO_SIZE;
    s->tx_fifo[tail] = value & 0xff;
    s->tx_count++;
    s->pending = true;
    titania_update_irq(s);
    if (!timer_pending(s->tx_timer)) {
        timer_mod(s->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  s->tx_delay_ns);
    }
}

static const MemoryRegionOps titania_ops = {
    .read = titania_read,
    .write = titania_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void titania_reset(DeviceState *dev)
{
    ProsperoTitania *s = PROSPERO_TITANIA(dev);

    timer_del(s->tx_timer);
    s->pending = false;
    s->tx_head = 0;
    s->tx_count = 0;
    memset(s->tx_fifo, 0, sizeof(s->tx_fifo));
    s->config = s->config_reset;
    qemu_set_irq(s->irq, 0);
}

static void titania_realize(DeviceState *dev, Error **errp)
{
    ProsperoTitania *s = PROSPERO_TITANIA(dev);

    if (!qemu_chr_fe_backend_connected(&s->chr)) {
        error_setg(errp, "prospero-titania requires a chardev");
        return;
    }
    if (!s->tx_delay_ns || s->tx_delay_ns > 1000000000) {
        error_setg(errp, "tx-delay-ns must be in [1, 1000000000]");
        return;
    }
    s->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, titania_tx, s);
}

static void titania_init(Object *obj)
{
    ProsperoTitania *s = PROSPERO_TITANIA(obj);

    memory_region_init_io(&s->mmio, obj, &titania_ops, s,
                          TYPE_PROSPERO_TITANIA, TITANIA_REG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static int titania_post_load(void *opaque, int version_id)
{
    ProsperoTitania *s = opaque;
    return s->pending != timer_pending(s->tx_timer) ? -EINVAL : 0;
}

static const VMStateDescription vmstate_titania = {
    .name = TYPE_PROSPERO_TITANIA,
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = titania_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(config, ProsperoTitania),
        VMSTATE_UINT8_ARRAY(tx_fifo, ProsperoTitania, TITANIA_TX_FIFO_SIZE),
        VMSTATE_UINT16(tx_head, ProsperoTitania),
        VMSTATE_UINT16(tx_count, ProsperoTitania),
        VMSTATE_BOOL(pending, ProsperoTitania),
        VMSTATE_UINT64(tx_bytes, ProsperoTitania),
        VMSTATE_TIMER_PTR(tx_timer, ProsperoTitania),
        VMSTATE_END_OF_LIST()
    },
};

static const Property titania_properties[] = {
    DEFINE_PROP_CHR("chardev", ProsperoTitania, chr),
    DEFINE_PROP_BOOL("sony-init-compat", ProsperoTitania, sony_init_compat, true),
    DEFINE_PROP_UINT32("config-reset", ProsperoTitania, config_reset, UINT32_MAX),
    /* Laboratory timing, not a measured PS5 baud rate. */
    DEFINE_PROP_UINT32("tx-delay-ns", ProsperoTitania, tx_delay_ns, 1000),
};

static void titania_get_tx(Object *obj, Visitor *v, const char *name,
                           void *opaque, Error **errp)
{
    uint64_t n = PROSPERO_TITANIA(obj)->tx_bytes;
    visit_type_uint64(v, name, &n, errp);
}

static void titania_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = titania_realize;
    device_class_set_legacy_reset(dc, titania_reset);
    dc->vmsd = &vmstate_titania;
    dc->user_creatable = false;
    dc->desc = "Prospero Titania console UART (TX subset)";
    device_class_set_props(dc, titania_properties);
    object_class_property_add(klass, "tx-bytes", "uint64", titania_get_tx,
                              NULL, NULL, NULL);
}

static const TypeInfo titania_type = {
    .name = TYPE_PROSPERO_TITANIA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ProsperoTitania),
    .instance_init = titania_init,
    .class_init = titania_class_init,
};

static void titania_register_types(void)
{
    type_register_static(&titania_type);
}
type_init(titania_register_types)
