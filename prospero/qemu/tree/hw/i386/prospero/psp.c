/*
 * Prospero PSP C2P mailbox.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register layout follows the AMD PSP CPU-to-PSP mailbox used by Linux
 * drivers/crypto/ccp (CMDRESP, CMDBUFF_ADDR_LO, CMDBUFF_ADDR_HI):
 *   CMDRESP bit 31  ready / response
 *           bit 30  recovery requested
 *           23:16   command (cleared by the PSP on completion)
 *           15:0    status
 * The 07.00 kernel's helper at 8050b6f0 waits for bit 31 with an idle
 * command field, writes the descriptor physical address as a qword at +4,
 * writes cmd<<16 and polls until the command field clears.  808c4580
 * returns the register's physical address, 0xfdc10570.
 *
 * Command 0x79 is a synchronous SysMail (see prospero_sbl_sysmail_sync):
 * completed at once, with the message's own status reporting success or
 * an explicit "not emulated" failure.
 * Implemented command: 0x75, a TMR set-up whose 32-byte descriptor
 * (size=32, 0, id, -, base:u64, length:u64) must match a reservation the
 * guest already made through hypervisor call 0x14.  Matching commits the
 * reservation and completes with status 0.  Any other command, or a
 * descriptor that does not match, is left pending: the kernel's own
 * timeout path then runs and the reason is recorded as a blocker.
 * Trusted-memory enforcement itself is not modelled.
 *
 * SBL replies.  There is a single reply-address register pair (+0x55c/+0x560)
 * and the host acknowledges each reply by writing +0x558: the ISR (80671240)
 * acks at once, except for message slot 15 whose handler acks after
 * processing (80671a95).  The guest may have several requests outstanding
 * (33 slots of 0x800 bytes), so a new reply must not replace one that has not
 * been acknowledged, or that request's waiter never wakes while holding
 * whatever locks it took (for example "auth sm sx").  Replies are therefore
 * queued and presented one at a time.
 *
 * Every other register of the page is a store (0 after reset): those are
 * message registers the PSP firmware would write (for example the SBL
 * status block at +0xa40, read by the "sbl" driver at attach, which
 * panics unless its status word is 0).  No PSP firmware runs here, so
 * nothing is posted; each distinct offset is reported once.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qemu/bswap.h"
#include "hw/i386/prospero.h"

OBJECT_DECLARE_SIMPLE_TYPE(ProsperoPsp, PROSPERO_PSP)

#define PSP_READY    (1u << 31)
#define PSP_RECOVERY (1u << 30)
#define PSP_CMD(v)   (((v) >> 16) & 0xff)

#define SBL_REPLY_ACK   0x558
#define SBL_REPLY_LO    0x55c
#define SBL_REPLY_HI    0x560
/* More than the kernel's 33 message slots. */
#define SBL_REPLY_DEPTH 64

struct ProsperoPsp {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t cmdresp;
    uint32_t buf_lo;
    uint32_t buf_hi;
    uint32_t completed;
    uint32_t pending_cmd;
    uint32_t regs[0x1000 / 4];
    uint32_t seen[0x1000 / 4 / 32];
    uint64_t reply[SBL_REPLY_DEPTH];    /* ring; [reply_head] is presented */
    uint32_t reply_head;
    uint32_t reply_count;
    ProsperoSblMigration *sbl;
};

static void psp_note(ProsperoPsp *s, hwaddr addr, bool write, uint64_t v)
{
    uint32_t i = addr >> 2;

    if (!(s->seen[i / 32] & (1u << (i % 32)))) {
        s->seen[i / 32] |= 1u << (i % 32);
        qemu_log_mask(LOG_UNIMP, "prospero-psp: first %s of offset 0x%"
                      HWADDR_PRIx " (store, no PSP firmware) 0x%" PRIx64 "\n",
                      write ? "write" : "read", addr, v);
    }
}

static void psp_pending(ProsperoPsp *s, uint32_t cmd, const char *why)
{
    Object *hv = prospero_hv_get();

    s->pending_cmd = cmd;
    qemu_log_mask(LOG_UNIMP, "prospero-psp: command 0x%02x left pending: %s\n",
                  cmd, why);
    if (hv) {
        prospero_hv_note_blocker(hv, "PSP mailbox command 0x%02x left pending: %s"
                                 " (buffer 0x%08x%08x)", cmd, why,
                                 s->buf_hi, s->buf_lo);
    }
}

static void psp_tmr_setup(ProsperoPsp *s)
{
    uint64_t pa = s->buf_lo | (uint64_t)s->buf_hi << 32;
    Object *hv = prospero_hv_get();
    uint8_t d[32];
    uint32_t id;
    ProsperoTmr *t;

    if (address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           d, sizeof(d)) != MEMTX_OK) {
        psp_pending(s, 0x75, "descriptor not readable");
        return;
    }
    id = ldl_le_p(d + 8);
    t = hv ? prospero_hv_tmr(hv, id) : NULL;
    if (ldl_le_p(d) != 32 || ldl_le_p(d + 4) != 0) {
        psp_pending(s, 0x75, "descriptor header outside observed contract");
        return;
    }
    if (!t || !t->reserved || t->committed ||
        t->base != ldq_le_p(d + 0x10) || t->length != ldq_le_p(d + 0x18)) {
        psp_pending(s, 0x75, "no matching uncommitted hypervisor reservation");
        return;
    }
    t->committed = true;
    s->completed++;
    s->pending_cmd = 0;
    memset(s->regs, 0, sizeof(s->regs));
    s->cmdresp = PSP_READY;            /* command field cleared, status 0 */
}

static void psp_reply_present(ProsperoPsp *s)
{
    uint64_t pa = s->reply[s->reply_head];

    s->regs[SBL_REPLY_LO >> 2] = pa;
    s->regs[SBL_REPLY_HI >> 2] = pa >> 32;
    prospero_psp_pci_notify();
}

static void psp_reply_post(ProsperoPsp *s, uint64_t pa)
{
    if (s->reply_count == SBL_REPLY_DEPTH) {
        qemu_log_mask(LOG_GUEST_ERROR, "prospero-psp: SBL reply queue full, "
                      "reply 0x%" PRIx64 " dropped\n", pa);
        return;
    }
    s->reply[(s->reply_head + s->reply_count) % SBL_REPLY_DEPTH] = pa;
    if (!s->reply_count++) {
        psp_reply_present(s);
    }
}

static void psp_reply_ack(ProsperoPsp *s)
{
    /* The driver also writes 1 at attach, with nothing outstanding. */
    if (!s->reply_count) {
        return;
    }
    s->reply_head = (s->reply_head + 1) % SBL_REPLY_DEPTH;
    if (--s->reply_count) {
        psp_reply_present(s);
    }
}

static uint64_t psp_read(void *opaque, hwaddr addr, unsigned size)
{
    ProsperoPsp *s = opaque;

    switch (addr) {
    case PROSPERO_PSP_CMDRESP:
        return s->cmdresp;
    case PROSPERO_PSP_CMDRESP + 4:
        return s->buf_lo;
    case PROSPERO_PSP_CMDRESP + 8:
        return s->buf_hi;
    }
    psp_note(s, addr, false, s->regs[addr >> 2]);
    return s->regs[addr >> 2];
}

static void psp_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    ProsperoPsp *s = opaque;
    uint32_t cmd;

    switch (addr) {
    case PROSPERO_PSP_CMDRESP + 4:
        s->buf_lo = value;
        return;
    case PROSPERO_PSP_CMDRESP + 8:
        s->buf_hi = value;
        return;
    case PROSPERO_PSP_CMDRESP:
        cmd = PSP_CMD(value);
        if (!cmd) {
            return;
        }
        if (!(s->cmdresp & PSP_READY) || PSP_CMD(s->cmdresp)) {
            qemu_log_mask(LOG_GUEST_ERROR, "prospero-psp: command 0x%02x "
                          "written while busy\n", cmd);
            return;
        }
        s->cmdresp = value & ~PSP_READY;
        if (cmd == 0x75) {
            psp_tmr_setup(s);
        } else if (cmd == 0x79) {
            /*
             * Synchronous SysMail (sbl_hle.c): the reply status is in the
             * message; the mailbox itself completes (command field
             * cleared, CMDRESP status 0) either way.
             */
            uint64_t pa = s->buf_lo | (uint64_t)s->buf_hi << 32;

            if (prospero_sbl_sysmail_sync(pa)) {
                s->completed++;
            }
            s->cmdresp = PSP_READY;
        } else {
            psp_pending(s, cmd, "unimplemented command");
        }
        return;
    }
    psp_note(s, addr, true, value);
    s->regs[addr >> 2] = value;
    if (addr == SBL_REPLY_ACK && (value & 1)) {
        psp_reply_ack(s);
        return;
    }
    if ((addr == 0x564 || addr == 0x54c) && (value & 0xff00)) {
        bool b_chan = addr == 0x54c;
        hwaddr lo = b_chan ? 0x550 : 0x568;
        uint64_t pa = s->regs[lo >> 2] | (uint64_t)s->regs[(lo + 4) >> 2] << 32;

        uint32_t r = prospero_sbl_doorbell(b_chan, (value >> 8) & 0xff, pa);

        s->regs[addr >> 2] |= r & ~PROSPERO_SBL_REPLY;
        if (r & PROSPERO_SBL_REPLY) {
            /* PSP -> host reply: see the file header. */
            psp_reply_post(s, pa);
        }
    }
}

static const MemoryRegionOps psp_ops = {
    .read = psp_read,
    .write = psp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8, .unaligned = true },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void psp_reset(DeviceState *dev)
{
    ProsperoPsp *s = PROSPERO_PSP(dev);

    s->cmdresp = PSP_READY;
    s->buf_lo = s->buf_hi = 0;
    s->pending_cmd = 0;
    memset(s->regs, 0, sizeof(s->regs));
    s->reply_head = s->reply_count = 0;
    prospero_sbl_reset();
}

static void psp_init(Object *obj)
{
    ProsperoPsp *s = PROSPERO_PSP(obj);

    s->sbl = prospero_sbl_migration();
    memory_region_init_io(&s->mmio, obj, &psp_ops, s, TYPE_PROSPERO_PSP, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static int psp_post_load(void *opaque, int version_id)
{
    ProsperoPsp *s = opaque;

    return s->reply_head < SBL_REPLY_DEPTH && s->reply_count <= SBL_REPLY_DEPTH ? 0 : -EINVAL;
}

static const VMStateDescription vmstate_psp = {
    .name = TYPE_PROSPERO_PSP,
    .version_id = 4,
    .minimum_version_id = 4,
    .post_load = psp_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cmdresp, ProsperoPsp),
        VMSTATE_UINT32(buf_lo, ProsperoPsp),
        VMSTATE_UINT32(buf_hi, ProsperoPsp),
        VMSTATE_UINT32(completed, ProsperoPsp),
        VMSTATE_UINT32(pending_cmd, ProsperoPsp),
        VMSTATE_UINT32_ARRAY(regs, ProsperoPsp, 0x1000 / 4),
        VMSTATE_UINT64_ARRAY(reply, ProsperoPsp, SBL_REPLY_DEPTH),
        VMSTATE_UINT32(reply_head, ProsperoPsp),
        VMSTATE_UINT32(reply_count, ProsperoPsp),
        VMSTATE_STRUCT_POINTER(sbl, ProsperoPsp, vmstate_prospero_sbl,
                               ProsperoSblMigration),
        VMSTATE_END_OF_LIST()
    },
};

static void psp_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, psp_reset);
    dc->vmsd = &vmstate_psp;
    dc->user_creatable = false;
    dc->desc = "Prospero PSP CPU-to-PSP mailbox (TMR set-up only)";
}

static const TypeInfo psp_info = {
    .name = TYPE_PROSPERO_PSP,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(ProsperoPsp),
    .instance_init = psp_init,
    .class_init = psp_class_init,
};

static void psp_register(void)
{
    type_register_static(&psp_info);
}
type_init(psp_register)
