/*
 * Salina gigabit Ethernet controller (40:00.2, 104d:9104, BAR0 + 0).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Evidence: the 13.20 kernel's "mtsc"/"mts" driver (raw 0x2ab900..0x2b1700),
 * read only; docs/PROSPERO_SALINA_GBE.md has the full register list. The block
 * is a MediaTek "Star" MAC with an integrated gigabit PHY. The register names
 * follow the Linux mtk_star_emac driver where offset and use agree.
 *
 *  - PHY access: register 0x00, clause 22 (0x2000 write, 0x4000 read) and
 *    clause 45 (0x20 set address, 0x60 write, 0xe0 read); 0x8000 = done.
 *  - Two rings of 256 16-byte descriptors, 32-bit bus addresses that go through
 *    the function's IOMMU mapping. Bit 31 set = owned by the CPU.
 *  - Interrupts: status 0x50 (write one to clear), mask 0x54 (1 = masked), one
 *    MSI. The driver moderates them with the timer at 0x204.
 *  - Transmit checksums and TCP segmentation are done here, as the driver
 *    leaves both to the hardware.
 *
 * Assumptions, not taken from the driver: the 0x204 timer counts at 25 MHz
 * (the reference the driver programs in 0x7c), autonegotiation takes 100 ms,
 * and the link partner is always gigabit full duplex. The link is up only if a
 * network backend is connected (-net nic,model=prospero-gbe,netdev=...; the PC
 * code takes a NIC without a model). Without one the PHY reports no cable, as
 * the former stub did. Received frames are reported without a checksum result,
 * so the guest checks them itself.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/pci/pci_device.h"
#include "migration/vmstate.h"
#include "net/checksum.h"
#include "net/eth.h"
#include "net/net.h"
#include "hw/i386/prospero.h"

#define GBE_SIZE            0x1000
#define GBE_RING            256
#define GBE_DESC            16
#define GBE_FRAME_MAX       0x10100     /* TSO: 64 KiB of IP plus headers */
#define GBE_RX_MAX          0x600
#define GBE_LOG_MAX         64

#define R_PHY_CTRL0         0x000
#define   PHY0_C45_OP       0x00e0
#define   PHY0_WRITE        0x2000
#define   PHY0_READ         0x4000
#define   PHY0_DONE         0x8000
#define R_PHY_CTRL1         0x004
#define   PHY1_LINK         0x0001
#define   PHY1_1000         0x0008
#define   PHY1_FULL         0x0010
#define   PHY1_STATUS       0x007f
#define   PHY1_AN_EN        0x0100
#define R_ARL_CFG           0x010
#define   ARL_PROMISC       0x0010
#define R_MAC_H             0x014
#define R_MAC_L             0x018
#define R_HASH_CTRL         0x01c
#define   HASH_DATA         0x00001000
#define   HASH_WRITE        0x00002000
#define   HASH_START        0x00004000
#define   HASH_BIST_OK      0x00010000
#define   HASH_BIST_DONE    0x00020000
#define   HASH_BIST_EN      0x80000000
#define R_TX_CTRL           0x034
#define R_RX_CTRL           0x038
#define   DMA_START         0x1
#define   DMA_STOP          0x2
#define   DMA_RESUME        0x4
#define R_TX_PTR            0x03c
#define R_RX_PTR            0x040
#define R_TX_BASE           0x044
#define R_RX_BASE           0x048
#define R_INT_STS           0x050
#define R_INT_MASK          0x054
#define   INT_LINK          0x00000004
#define   INT_RX_FULL       0x00000020
#define   INT_RX            0x00000040
#define   INT_TX            0x00000080
#define   INT_TIMER         0x00040000
#define R_WOL_STS           0x1d0
#define R_TIMER             0x204
#define   TIMER_EN          0x10000000
#define   TIMER_HZ          25000000

#define DESC_CPU            0x80000000
#define DESC_EOR            0x40000000
#define DESC_FS             0x20000000
#define DESC_LS             0x10000000
#define TXD_VLAN            0x04000000
#define TXD_IP_CSUM         0x02000000
#define TXD_UDP_CSUM        0x01000000
#define TXD_TCP_CSUM        0x00800000
#define TXD_TSO             0x00040000
#define RXD_TYPE_NONE       0x000c0000  /* no checksum result */

#define BMCR_RESTART_AN     0x0200
#define BMSR_LINK           0x0004
#define BMSR_AN_DONE        0x0020

#define C45_REGS            0x400

typedef struct SalinaGbe {
    PCIDevice *pci;
    MemoryRegion mr;
    NICState *nic;
    NICConf conf;
    QEMUTimer *an_timer;
    QEMUTimer *int_timer;
    uint32_t regs[GBE_SIZE / 4];
    uint16_t phy[32];
    uint16_t c45[3 * C45_REGS];         /* devices 0x07, 0x1e and 0x1f */
    uint32_t c45_addr;
    uint8_t hash[32];
    bool irq;
    bool rx_stalled;
    /* A frame in assembly never outlives one gbe_tx() call. */
    uint8_t *frame;
    uint32_t logged;
} SalinaGbe;

#define REG(g, r)   ((g)->regs[(r) / 4])

static bool gbe_cable(SalinaGbe *g)
{
    NetClientState *nc = g->nic ? qemu_get_queue(g->nic) : NULL;

    return nc && nc->peer && !nc->link_down;
}

static void gbe_irq_update(SalinaGbe *g)
{
    bool level = REG(g, R_INT_STS) & ~REG(g, R_INT_MASK);

    if (level && !g->irq) {
        prospero_regfn_msi(g->pci, 0);
    }
    g->irq = level;
}

static void gbe_irq(SalinaGbe *g, uint32_t bits)
{
    REG(g, R_INT_STS) |= bits;
    gbe_irq_update(g);
}

/* -- PHY ----------------------------------------------------------------- */

static void gbe_set_link(SalinaGbe *g, bool up)
{
    uint32_t old = REG(g, R_PHY_CTRL1);
    uint32_t v = old & ~PHY1_STATUS;

    if (up) {
        v |= PHY1_LINK | PHY1_1000 | PHY1_FULL;
    }
    REG(g, R_PHY_CTRL1) = v;
    if ((v ^ old) & PHY1_LINK) {
        gbe_irq(g, INT_LINK);
    }
}

static void gbe_an_start(SalinaGbe *g)
{
    gbe_set_link(g, false);
    if (gbe_cable(g)) {
        timer_mod(g->an_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
    } else {
        timer_del(g->an_timer);
    }
}

static void gbe_an_done(void *opaque)
{
    SalinaGbe *g = opaque;

    gbe_set_link(g, gbe_cable(g));
}

static uint16_t gbe_phy_read(SalinaGbe *g, unsigned r)
{
    bool up = REG(g, R_PHY_CTRL1) & PHY1_LINK;

    /* Register 31 selects vendor pages; those are write-only here. */
    if (g->phy[31] && r != 31) {
        return 0;
    }
    switch (r) {
    case 1:     /* BMSR: 10/100/1000 capable, autonegotiation capable */
        return 0x7949 | (up ? BMSR_LINK | BMSR_AN_DONE : 0);
    case 5:     /* link partner: 10/100 half and full duplex */
        return up ? 0xc1e1 : 0;
    case 10:    /* link partner: 1000 half and full duplex, receivers good */
        return up ? 0x3c00 : 0;
    case 15:    /* 1000BASE-T full and half duplex */
        return 0x3000;
    default:
        return g->phy[r];
    }
}

static void gbe_phy_write(SalinaGbe *g, unsigned r, uint16_t v)
{
    if (r == 31) {
        g->phy[31] = v;
    } else if (!g->phy[31]) {
        g->phy[r] = v;
        if (r == 0 && (v & BMCR_RESTART_AN)) {
            g->phy[0] &= ~BMCR_RESTART_AN;
            gbe_an_start(g);
        }
    }
}

static uint16_t *gbe_c45(SalinaGbe *g, unsigned dev)
{
    unsigned a = g->c45_addr;

    if (a >= C45_REGS) {
        return NULL;
    }
    switch (dev) {
    case 0x07: return &g->c45[a];
    case 0x1e: return &g->c45[C45_REGS + a];
    case 0x1f: return &g->c45[2 * C45_REGS + a];
    default:   return NULL;
    }
}

static void gbe_mdio(SalinaGbe *g, uint32_t v)
{
    unsigned r = (v >> 8) & 0x1f;
    uint16_t data = v >> 16;
    uint16_t *p;

    if (v == PHY0_DONE) {       /* clears the done bit */
        REG(g, R_PHY_CTRL0) = 0;
        return;
    }
    switch (v & PHY0_C45_OP) {
    case 0x20:
        g->c45_addr = data;
        break;
    case 0x60:
        p = gbe_c45(g, r);
        if (p) {
            *p = data;
        }
        break;
    case 0xe0:
        p = gbe_c45(g, r);
        data = p ? *p : 0;
        if (r == 0x1e && g->c45_addr == 0xa2) {
            /* The driver waits for the link only while bit 15 is set. */
            data = gbe_cable(g) ? 0x8000 : 0;
        }
        break;
    default:
        if (v & PHY0_READ) {
            data = gbe_phy_read(g, r);
        } else if (v & PHY0_WRITE) {
            gbe_phy_write(g, r, data);
        }
        break;
    }
    REG(g, R_PHY_CTRL0) = (uint32_t)data << 16 | (v & 0x7fff) | PHY0_DONE;
}

/* -- Transmit ------------------------------------------------------------ */

typedef struct GbeHeaders {
    unsigned l3, l4;            /* offsets in the frame */
    unsigned end;               /* end of the IP packet */
    uint8_t proto;
    bool v6;
} GbeHeaders;

/* Locate the IP and TCP/UDP headers; false = leave the frame alone. */
static bool gbe_parse(const uint8_t *f, unsigned len, GbeHeaders *h)
{
    unsigned type, l3 = 14;

    if (len < 14) {
        return false;
    }
    type = lduw_be_p(f + 12);
    if (type == ETH_P_VLAN) {
        if (len < 18) {
            return false;
        }
        type = lduw_be_p(f + 16);
        l3 = 18;
    }
    h->l3 = l3;
    if (type == ETH_P_IP && len >= l3 + 20) {
        unsigned hl = (f[l3] & 0xf) * 4;

        if (f[l3] >> 4 != 4 || hl < 20 || l3 + hl > len) {
            return false;
        }
        h->v6 = false;
        h->proto = f[l3 + 9];
        h->l4 = l3 + hl;
        /* A TSO packet may leave the 16-bit total length at zero. */
        h->end = lduw_be_p(f + l3 + 2) ? l3 + lduw_be_p(f + l3 + 2) : len;
        h->end = MIN(len, h->end);
        /* The checksum of a fragmented packet spans several frames. */
        if (lduw_be_p(f + l3 + 6) & 0x3fff) {
            h->proto = 0;
        }
        return h->end >= h->l4;
    }
    if (type == ETH_P_IPV6 && len >= l3 + 40) {
        unsigned next = f[l3 + 6], at = l3 + 40;

        while ((next == 0 || next == 43 || next == 60) && at + 8 <= len) {
            next = f[at];
            at += (f[at + 1] + 1) * 8;
        }
        h->v6 = true;
        h->proto = next;
        h->l4 = at;
        h->end = lduw_be_p(f + l3 + 4) ? l3 + 40 + lduw_be_p(f + l3 + 4) : len;
        h->end = MIN(len, h->end);
        return h->end >= h->l4;
    }
    return false;
}

static void gbe_ip_csum(uint8_t *ip)
{
    stw_be_p(ip + 10, 0);
    stw_be_p(ip + 10, net_raw_checksum(ip, (ip[0] & 0xf) * 4));
}

static void gbe_l4_csum(uint8_t *f, const GbeHeaders *h)
{
    unsigned len = h->end - h->l4;
    unsigned at = h->proto == IP_PROTO_TCP ? 16 : 6;
    uint8_t *l4 = f + h->l4;
    uint32_t sum;

    if (len < at + 2) {
        return;
    }
    stw_be_p(l4 + at, 0);
    sum = net_checksum_add(len, l4);
    sum += h->v6 ? net_checksum_add(32, f + h->l3 + 8)
                 : net_checksum_add(8, f + h->l3 + 12);
    sum += h->proto + len;
    stw_be_p(l4 + at, h->proto == IP_PROTO_UDP
                      ? net_checksum_finish_nozero(sum)
                      : net_checksum_finish(sum));
}

static void gbe_send(SalinaGbe *g, uint8_t *f, unsigned len)
{
    if (REG(g, R_PHY_CTRL1) & PHY1_LINK) {
        qemu_send_packet(qemu_get_queue(g->nic), f, len);
    }
}

/* Split one TCP packet into segments of at most mss payload bytes. */
static void gbe_send_tso(SalinaGbe *g, uint8_t *f, const GbeHeaders *h,
                         unsigned mss)
{
    unsigned hdr = h->l4 + (f[h->l4 + 12] >> 4) * 4;
    unsigned left = h->end - hdr, off = 0;
    uint32_t seq = ldl_be_p(f + h->l4 + 4);
    uint16_t id = lduw_be_p(f + h->l3 + 4);
    uint8_t flags = f[h->l4 + 13];
    g_autofree uint8_t *seg = g_malloc(hdr + mss);

    do {
        unsigned n = MIN(left, mss);
        GbeHeaders sh = *h;

        memcpy(seg, f, hdr);
        memcpy(seg + hdr, f + hdr + off, n);
        sh.end = hdr + n;
        stl_be_p(seg + h->l4 + 4, seq + off);
        seg[h->l4 + 13] = flags;
        if (off) {
            seg[h->l4 + 13] &= ~0x80;           /* CWR: first segment only */
        }
        left -= n;
        off += n;
        if (left) {
            seg[h->l4 + 13] &= ~0x09;           /* FIN, PSH: last only */
        }
        if (h->v6) {
            stw_be_p(seg + h->l3 + 4, sh.end - h->l3 - 40);
        } else {
            stw_be_p(seg + h->l3 + 2, sh.end - h->l3);
            stw_be_p(seg + h->l3 + 4, id++);
            gbe_ip_csum(seg + h->l3);
        }
        gbe_l4_csum(seg, &sh);
        gbe_send(g, seg, sh.end);
    } while (left);
}

static void gbe_xmit(SalinaGbe *g, uint8_t *f, unsigned len,
                     const uint32_t first[4])
{
    uint32_t ctl = first[0];
    GbeHeaders h;

    if (len < 14) {
        return;
    }
    if (ctl & TXD_VLAN) {       /* the buffer has 4 spare bytes for this */
        memmove(f + 16, f + 12, len - 12);
        stl_be_p(f + 12, first[2]);
        len += 4;
    }
    if ((ctl & (TXD_TSO | TXD_IP_CSUM | TXD_UDP_CSUM | TXD_TCP_CSUM)) &&
        gbe_parse(f, len, &h)) {
        unsigned mss = first[3] >> 21;

        if ((ctl & TXD_TSO) && mss && h.proto == IP_PROTO_TCP &&
            h.end >= h.l4 + 20 && (f[h.l4 + 12] >> 4) >= 5 &&
            h.end >= h.l4 + (f[h.l4 + 12] >> 4) * 4) {
            gbe_send_tso(g, f, &h, mss);
            return;
        }
        if ((ctl & TXD_IP_CSUM) && !h.v6) {
            gbe_ip_csum(f + h.l3);
        }
        if (((ctl & TXD_TCP_CSUM) && h.proto == IP_PROTO_TCP) ||
            ((ctl & TXD_UDP_CSUM) && h.proto == IP_PROTO_UDP)) {
            gbe_l4_csum(f, &h);
        }
    }
    gbe_send(g, f, len);
}

static bool gbe_desc_read(SalinaGbe *g, uint32_t pa, uint32_t d[4])
{
    if (pci_dma_read(g->pci, pa, d, GBE_DESC) != MEMTX_OK) {
        if (g->logged < GBE_LOG_MAX) {
            g->logged++;
            qemu_log_mask(LOG_GUEST_ERROR, "prospero-gbe: descriptor 0x%08x "
                          "is not mapped\n", pa);
        }
        return false;
    }
    for (int i = 0; i < 4; i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    return true;
}

static void gbe_desc_done(SalinaGbe *g, uint32_t pa, uint32_t ctl)
{
    uint32_t v = cpu_to_le32(ctl);

    /* The guest owns the descriptor as soon as it sees this word. */
    smp_wmb();
    pci_dma_write(g->pci, pa, &v, 4);
}

static uint32_t gbe_next(uint32_t pa, uint32_t ctl, uint32_t base)
{
    return ctl & DESC_EOR ? base : pa + GBE_DESC;
}

static void gbe_tx(SalinaGbe *g)
{
    uint32_t pa = REG(g, R_TX_PTR), base = REG(g, R_TX_BASE);
    uint32_t chain[GBE_RING], ctls[GBE_RING], first[4], d[4];
    unsigned n = 0, len = 0;
    bool bad = false, sent = false;

    /* The guest queues packets under its own lock: one pass is enough. */
    for (int budget = 4 * GBE_RING; budget; budget--) {
        unsigned part;

        if (!gbe_desc_read(g, pa, d) || (d[0] & DESC_CPU)) {
            break;
        }
        if (!n) {
            len = 0;
            bad = !(d[0] & DESC_FS);
            memcpy(first, d, sizeof(first));
        }
        part = d[0] & 0xffff;
        if (len + part > GBE_FRAME_MAX) {
            bad = true;
        } else if (!bad && part) {
            if (pci_dma_read(g->pci, d[1], g->frame + len, part) != MEMTX_OK) {
                bad = true;
            }
            len += part;
        }
        chain[n] = pa;
        ctls[n++] = d[0];
        pa = gbe_next(pa, d[0], base);
        if ((d[0] & DESC_LS) || n == GBE_RING) {
            if (!bad) {
                gbe_xmit(g, g->frame, len, first);
            } else if (g->logged < GBE_LOG_MAX) {
                g->logged++;
                qemu_log_mask(LOG_GUEST_ERROR, "prospero-gbe: dropped a bad "
                              "transmit chain of %u descriptors\n", n);
            }
            /* Last to first: the driver frees from the first one on. */
            for (unsigned i = n; i--; ) {
                gbe_desc_done(g, chain[i], ctls[i] | DESC_CPU);
            }
            REG(g, R_TX_PTR) = pa;
            n = 0;
            sent = true;
        }
    }
    if (sent) {
        gbe_irq(g, INT_TX);
    }
}

/* -- Receive ------------------------------------------------------------- */

static bool gbe_accept(SalinaGbe *g, const uint8_t *f)
{
    uint8_t mac[6];

    if ((REG(g, R_ARL_CFG) & ARL_PROMISC) || is_broadcast_ether_addr(f)) {
        return true;
    }
    if (is_multicast_ether_addr(f)) {
        uint32_t crc = net_crc32(f, 6);
        unsigned i = (crc >> 27) << 3 | (crc & 7);

        return g->hash[i / 8] & (1 << (i % 8));
    }
    stw_be_p(mac, REG(g, R_MAC_H));
    stl_be_p(mac + 2, REG(g, R_MAC_L));
    return !memcmp(f, mac, 6);
}

static bool gbe_can_receive(NetClientState *nc)
{
    SalinaGbe *g = qemu_get_nic_opaque(nc);

    return !g->rx_stalled;
}

static ssize_t gbe_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    SalinaGbe *g = qemu_get_nic_opaque(nc);
    uint32_t pa = REG(g, R_RX_PTR), d[4];
    uint8_t pad[60];

    if (!(REG(g, R_RX_CTRL) & DMA_START) ||
        !(REG(g, R_PHY_CTRL1) & PHY1_LINK) ||
        size < 14 || size > GBE_RX_MAX || !gbe_accept(g, buf)) {
        return size;
    }
    if (!gbe_desc_read(g, pa, d)) {
        return size;
    }
    if (d[0] & DESC_CPU) {
        /* Ring full: keep the frame until the driver writes RESUME. */
        g->rx_stalled = true;
        gbe_irq(g, INT_RX_FULL);
        return 0;
    }
    if (size < sizeof(pad)) {
        memset(pad, 0, sizeof(pad));
        memcpy(pad, buf, size);
        pci_dma_write(g->pci, d[1], pad, sizeof(pad));
    } else {
        pci_dma_write(g->pci, d[1], buf, size);
    }
    gbe_desc_done(g, pa, DESC_CPU | (d[0] & DESC_EOR) | DESC_FS | DESC_LS |
                         RXD_TYPE_NONE | MAX(size, sizeof(pad)));
    REG(g, R_RX_PTR) = gbe_next(pa, d[0], REG(g, R_RX_BASE));
    gbe_irq(g, INT_RX);
    return size;
}

static void gbe_link_status(NetClientState *nc)
{
    gbe_an_start(qemu_get_nic_opaque(nc));
}

/* -- Registers ----------------------------------------------------------- */

static uint32_t gbe_dma_ctrl(uint32_t v)
{
    /* STOP and RESUME complete at once, so neither ever reads as set. */
    return v & ~(DMA_RESUME | DMA_STOP | (v & DMA_STOP ? DMA_START : 0));
}

static void gbe_hash_cmd(SalinaGbe *g, uint32_t v)
{
    unsigned i = v & 0xff;
    uint8_t bit = 1 << (i % 8);

    if (v & HASH_BIST_EN) {
        memset(g->hash, 0, sizeof(g->hash));
        REG(g, R_HASH_CTRL) = HASH_BIST_DONE | HASH_BIST_OK;
        return;
    }
    if (v & HASH_START) {
        if (!(v & HASH_WRITE)) {
            v &= ~HASH_DATA;
            if (g->hash[i / 8] & bit) {
                v |= HASH_DATA;
            }
        } else if (v & HASH_DATA) {
            g->hash[i / 8] |= bit;
        } else {
            g->hash[i / 8] &= ~bit;
        }
    }
    REG(g, R_HASH_CTRL) = (v & 0x3fff) | HASH_BIST_DONE | HASH_BIST_OK;
}

static void gbe_timer_arm(SalinaGbe *g)
{
    uint32_t v = REG(g, R_TIMER);

    if (v & TIMER_EN) {
        /* At least 1 us, so that a wrong value cannot stall the emulator. */
        uint32_t ticks = MAX(v & (TIMER_EN - 1), TIMER_HZ / 1000000);

        timer_mod(g->int_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  muldiv64(ticks, NANOSECONDS_PER_SECOND, TIMER_HZ));
    } else {
        timer_del(g->int_timer);
    }
}

static void gbe_int_timer(void *opaque)
{
    SalinaGbe *g = opaque;

    gbe_irq(g, INT_TIMER);
    gbe_timer_arm(g);
}

static uint64_t gbe_read(void *opaque, hwaddr off, unsigned size)
{
    SalinaGbe *g = opaque;

    return off == R_WOL_STS ? 1 : g->regs[off / 4];
}

static void gbe_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    SalinaGbe *g = opaque;
    uint32_t v = val;

    switch (off) {
    case R_PHY_CTRL0:
        gbe_mdio(g, v);
        break;
    case R_PHY_CTRL1:
        REG(g, off) = (v & ~PHY1_STATUS) | (REG(g, off) & PHY1_STATUS);
        break;
    case R_HASH_CTRL:
        gbe_hash_cmd(g, v);
        break;
    case R_TX_CTRL:
        REG(g, off) = gbe_dma_ctrl(v);
        if (REG(g, off) & DMA_START) {
            gbe_tx(g);
        }
        break;
    case R_RX_CTRL:
        REG(g, off) = gbe_dma_ctrl(v);
        g->rx_stalled = false;
        if (g->nic) {
            qemu_flush_queued_packets(qemu_get_queue(g->nic));
        }
        break;
    case R_INT_STS:
        REG(g, off) &= ~v;
        gbe_irq_update(g);
        break;
    case R_INT_MASK:
        REG(g, off) = v;
        gbe_irq_update(g);
        break;
    case R_TIMER:
        REG(g, off) = v;
        gbe_timer_arm(g);
        break;
    default:
        g->regs[off / 4] = v;
        break;
    }
}

static const MemoryRegionOps gbe_ops = {
    .read = gbe_read,
    .write = gbe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void gbe_reset(void *opaque)
{
    SalinaGbe *g = opaque;

    timer_del(g->int_timer);
    memset(g->regs, 0, sizeof(g->regs));
    memset(g->phy, 0, sizeof(g->phy));
    memset(g->c45, 0, sizeof(g->c45));
    memset(g->hash, 0, sizeof(g->hash));
    g->c45_addr = 0;
    g->irq = g->rx_stalled = false;
    REG(g, R_PHY_CTRL0) = PHY0_DONE;
    REG(g, R_PHY_CTRL1) = PHY1_AN_EN;
    REG(g, R_INT_MASK) = 0xffffffff;
    g->phy[0] = 0x1140;     /* autonegotiation, 1000 full */
    g->phy[4] = 0x01e1;     /* 10/100 half and full duplex */
    g->phy[9] = 0x0300;     /* 1000 half and full duplex */
    gbe_an_start(g);
}

static int gbe_post_load(void *opaque, int version_id)
{
    SalinaGbe *g = opaque;
    bool link = REG(g, R_PHY_CTRL1) & PHY1_LINK;

    /* The destination may have another cable than the source. */
    if (link != gbe_cable(g) && !timer_pending(g->an_timer)) {
        gbe_an_start(g);
    }
    return 0;
}

static const VMStateDescription vmstate_gbe = {
    .name = "prospero-gbe",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = gbe_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, SalinaGbe, GBE_SIZE / 4),
        VMSTATE_UINT16_ARRAY(phy, SalinaGbe, 32),
        VMSTATE_UINT16_ARRAY(c45, SalinaGbe, 3 * C45_REGS),
        VMSTATE_UINT32(c45_addr, SalinaGbe),
        VMSTATE_UINT8_ARRAY(hash, SalinaGbe, 32),
        VMSTATE_BOOL(irq, SalinaGbe),
        VMSTATE_BOOL(rx_stalled, SalinaGbe),
        VMSTATE_TIMER_PTR(an_timer, SalinaGbe),
        VMSTATE_TIMER_PTR(int_timer, SalinaGbe),
        VMSTATE_END_OF_LIST()
    },
};

static NetClientInfo gbe_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = gbe_can_receive,
    .receive = gbe_receive,
    .link_status_changed = gbe_link_status,
};

/*
 * Attach the controller to its PCI function. glue is the Salina glue function:
 * the kernel reads the MAC address byte by byte from the scratch pad in its
 * BAR4 (+0x3000, raw 0x636a8f). Without -net nic it stays zero.
 */
void prospero_salina_gbe_attach(PCIDevice *fn, PCIDevice *glue)
{
    SalinaGbe *g = g_new0(SalinaGbe, 1);
    NICInfo *nd = qemu_find_nic_info("prospero-gbe", false, "gbe");

    g->pci = fn;
    g->frame = g_malloc(GBE_FRAME_MAX + 4);
    g->an_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, gbe_an_done, g);
    g->int_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gbe_int_timer, g);
    if (nd) {
        nd->instantiated = 1;
        g->conf.macaddr = nd->macaddr;
        g->conf.peers.ncs[0] = nd->netdev;
        g->conf.peers.queues = nd->netdev ? 1 : 0;
        prospero_regfn_preset(glue, 4, 0x3000, ldl_le_p(nd->macaddr.a));
        prospero_regfn_preset(glue, 4, 0x3004, lduw_le_p(nd->macaddr.a + 4));
        g->nic = qemu_new_nic(&gbe_net_info, &g->conf, "prospero-gbe", "gbe",
                              &DEVICE(fn)->mem_reentrancy_guard, g);
        qemu_format_nic_info_str(qemu_get_queue(g->nic), g->conf.macaddr.a);
    }
    memory_region_init_io(&g->mr, OBJECT(fn), &gbe_ops, g, "prospero-gbe",
                          GBE_SIZE);
    memory_region_add_subregion_overlap(prospero_regfn_bar_mr(fn, 0), 0,
                                        &g->mr, 1);
    prospero_regfn_add_reset_hook(fn, gbe_reset, g);
    vmstate_register(NULL, 0, &vmstate_gbe, g);
}
