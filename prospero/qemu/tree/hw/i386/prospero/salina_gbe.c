/*
 * Salina2 GBE MDIO (clause-45 PHY management) — minimal HLE.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence (07.00 kernel, GBE driver "mts" / SceGbeMtsCtrl; see
 * docs/PROSPERO_GBE_MDIO_FRONTIER.md):
 *   smi_cl45_read (ffffffff804feef0) and the sibling data accessor
 *   (ffffffff804fedf0) drive one 32-bit MDIO command/status register at
 *   guest-physical 0xc2800000 (pinned: gva2gpa of the mapped handle in rdx at
 *   the poll read ffffffff804fef92, runs/gbe-probe-02). Per transaction:
 *     1. write 0x8000                                 ; arm / clear status
 *     2. write (addr & 0xffff0000) | (phy<<8) | op    ; op 0x20 = cl45 set-address,
 *                                                       0x4000 = data read; phy in [12:8]
 *     3. poll: read reg until (val & 0x8000) set = done; returned data = val >> 16
 *   On a 10000 x 1us timeout the driver logs "smi_cl45_read set addr timeout"
 *   and SceSysCore's eventMonitorInit retries forever (observed soft hang after
 *   the swapon/budget frontier was cleared).
 *
 * The Prospero model instantiates no GBE MAC, so 0xc2800000 fell through to the
 * flat guest RAM mapping and the done bit was never set. This overlays just the
 * one MDIO register and reports every transaction complete with a benign PHY
 * read of 0 — a PHY that answers but reports no link and no capabilities. No
 * link-up, traffic, PHY identity or MAC behaviour is emulated or fabricated;
 * this only unblocks the management poll. Per-register PHY semantics are not
 * reconstructed: unknown offsets in the page read 0 and are logged (bounded) so
 * that a real dependency becomes visible.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "migration/vmstate.h"
#include "hw/i386/prospero.h"

#define GBE_MDIO_BASE   0xc2800000ULL
#define GBE_MDIO_SIZE   0x1000
#define GBE_MDIO_REG    0x0         /* command / status */
#define GBE_MDIO_DONE   0x00008000  /* bit 15 = transaction complete */
#define GBE_LOG_MAX     64

typedef struct SalinaGbe {
    uint32_t mdio;      /* command/status value returned to the guest */
    uint32_t logged;
} SalinaGbe;

static SalinaGbe the_gbe;
static MemoryRegion gbe_mdio_mr;

static uint64_t gbe_mdio_read(void *opaque, hwaddr off, unsigned size)
{
    SalinaGbe *g = opaque;

    if (off == GBE_MDIO_REG) {
        return g->mdio;
    }
    if (g->logged < GBE_LOG_MAX) {
        g->logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-gbe: read unmodelled reg "
                      "+0x%" HWADDR_PRIx "\n", off);
    }
    return 0;
}

static void gbe_mdio_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    SalinaGbe *g = opaque;

    if (off == GBE_MDIO_REG) {
        /*
         * Complete any command immediately. The opcode is not decoded: both the
         * cl45 set-address (0x20) and data (0x4000) phases only need the done
         * bit to appear. Returned PHY data is 0 (bits 31:16) = no link / no
         * capability. A link-up state or PHY identity is never fabricated.
         */
        if (val != 0x8000 && g->logged < GBE_LOG_MAX) {
            g->logged++;
            qemu_log_mask(LOG_UNIMP, "prospero-gbe: MDIO cmd 0x%08x phy=%u "
                          "-> complete, data=0\n",
                          (uint32_t)val, (unsigned)((val >> 8) & 0x1f));
        }
        g->mdio = GBE_MDIO_DONE;
        return;
    }
    if (g->logged < GBE_LOG_MAX) {
        g->logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-gbe: write unmodelled reg "
                      "+0x%" HWADDR_PRIx " = 0x%08x\n", off, (uint32_t)val);
    }
}

static const MemoryRegionOps gbe_mdio_ops = {
    .read = gbe_mdio_read,
    .write = gbe_mdio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription vmstate_gbe = {
    .name = "prospero-gbe-mdio",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mdio, SalinaGbe),
        VMSTATE_UINT32(logged, SalinaGbe),
        VMSTATE_END_OF_LIST()
    },
};

void prospero_salina_gbe_create(Object *owner)
{
    the_gbe.mdio = GBE_MDIO_DONE;
    the_gbe.logged = 0;
    memory_region_init_io(&gbe_mdio_mr, owner, &gbe_mdio_ops, &the_gbe,
                          "prospero-gbe-mdio", GBE_MDIO_SIZE);
    memory_region_add_subregion_overlap(get_system_memory(), GBE_MDIO_BASE,
                                        &gbe_mdio_mr, 1);
    vmstate_register(NULL, 0, &vmstate_gbe, &the_gbe);
}
