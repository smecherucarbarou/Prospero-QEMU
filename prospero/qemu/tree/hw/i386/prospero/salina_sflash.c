/*
 * Salina serial-flash interface (Salina glue 40:00.5, BAR0).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * EXPERIMENTAL.  Evidence (07.00 kernel, driver "sflash", attach 809a6870,
 * command routine 809a6f30, wait 809a7090), register offsets in BAR0:
 *   +0x34  SPI opcode
 *   +0x28/+0x2c/+0x30  further transmit words (0 for register commands)
 *   +0x04  transfer length in bits, opcode included (8 * n + 8)
 *   +0x00  control: the host writes 4 to start and polls bit 2 until it
 *          clears (or sleeps for the interrupt), then writes 0
 *   +0x38, +0x3c, ...  one received byte per word, last byte first: for an
 *          n-byte answer the k-th byte received is at +0x38 + 4 * (n-1-k)
 *          (inferred from the JEDEC id read, whose manufacturer byte the
 *          driver takes from the third word)
 * The driver identifies the part by command 0x9f (manufacturers 0x85 Puya,
 * 0xef Winbond, 0x1f Adesto, 0xbf Microchip; anything else panics).
 * Modelled: completion of every transfer, the JEDEC id of a 64 MiB Winbond
 * part (EF 40 20, an assumption matching the size of the local flash
 * image), status registers 0x05/0x35/0x15 reading 0 (idle), and reads
 * 0x03/0x0b at the 24/32-bit address in the transmit words from the
 * read-only drive "salina-sflash" if one is given (0xff otherwise).  The
 * position of the address in the transmit words is not known; transfers
 * are logged (bounded) so it can be established.  Nothing is ever written
 * to the flash image.
 *
 * DMA reads (sflash DMA setup 809a7c00, segment loop in the bus_dma
 * callback 809a8010): setup +0x80c = 0/2/0 (reset), +0x800 = 0, +0x804 = 3
 * (interrupt enable), +0x818 = 0x30001; per segment +0x81c flash address,
 * +0x820 32-bit bus address, +0x824 length, +0x808 = 1 starts it and the
 * driver sleeps ("sfldma") until the interrupt.  Interrupt status (filter
 * 809a6cb0): +0xa8 SPI command done (write 1 to clear), +0x800 DMA done
 * (the host writes 0).  The interrupt is MSI vector 14 (sflash is child
 * 0xe of the Salina glue).  Modelled: the transfer from the read-only
 * drive through the function's DMA address space (so through the HV
 * IOMMU), +0x800 = 1 and the MSI; command completion sets +0xa8 bit 0 and
 * raises the MSI too.
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/bswap.h"
#include "hw/pci/pci_device.h"
#include "system/block-backend.h"
#include "hw/pci/pci.h"
#include "hw/i386/prospero.h"
#include "dma.h"

#define SF_CTL      0x00
#define SF_BITS     0x04
#define SF_TX0      0x28
#define SF_TX1      0x2c
#define SF_TX2      0x30
#define SF_OPCODE   0x34
#define SF_RX       0x38
#define SF_RX_MAX   16
#define SF_LOG_MAX  64

static unsigned sf_logged;

static void sf_transfer(uint8_t *st)
{
    uint8_t op = ldl_le_p(st + SF_OPCODE);
    uint32_t bits = ldl_le_p(st + SF_BITS);
    uint32_t tx0 = ldl_le_p(st + SF_TX0), tx1 = ldl_le_p(st + SF_TX1);
    uint32_t tx2 = ldl_le_p(st + SF_TX2);
    unsigned n = bits >= 8 ? (bits - 8) / 8 : 0;
    uint8_t rx[SF_RX_MAX];
    BlockBackend *blk = blk_by_name("salina-sflash");

    n = MIN(n, SF_RX_MAX);
    memset(rx, 0, sizeof(rx));
    switch (op) {
    case 0x9f:                              /* JEDEC id */
        rx[0] = 0xef;
        rx[1] = 0x40;
        rx[2] = 0x20;
        break;
    case 0x05: case 0x35: case 0x15:        /* status: idle */
        break;
    case 0x03: case 0x0b: {
        uint32_t addr = tx0 & 0xffffff;     /* placement not verified */

        memset(rx, 0xff, sizeof(rx));
        if (blk && n) {
            int ret = blk_pread(blk, addr, n, rx, 0);

            if (ret < 0) {
                /* Discard any partial data. No SPI error bit is known. */
                memset(rx, 0xff, n);
                qemu_log_mask(LOG_GUEST_ERROR, "prospero-sflash: command read "
                              "failed op=0x%02x flash=0x%08x bytes=%u err=%d\n",
                              op, addr, n, ret);
            }
        }
        break;
    }
    default:
        break;
    }
    for (unsigned k = 0; k < n; k++) {
        stl_le_p(st + SF_RX + 4 * (n - 1 - k), rx[k]);
    }
    if (sf_logged < SF_LOG_MAX) {
        sf_logged++;
        qemu_log_mask(LOG_UNIMP, "prospero-sflash: op 0x%02x bits %u tx "
                      "%08x %08x %08x -> %u bytes\n", op, bits, tx0, tx1,
                      tx2, n);
    }
}

#define SF_ISTS     0xa8
#define SF_DSTS     0x800
#define SF_DMA_GO   0x808
#define SF_DMA_FADDR 0x81c
#define SF_DMA_BUS  0x820
#define SF_DMA_LEN  0x824
#define SF_VECTOR   14
#define SF_DMA_MAX  (16 * 1024 * 1024)

static unsigned sf_dma_logged;

static void sf_dma(PCIDevice *d, uint8_t *st)
{
    uint32_t faddr = ldl_le_p(st + SF_DMA_FADDR);
    uint32_t bus = ldl_le_p(st + SF_DMA_BUS);
    uint32_t len = ldl_le_p(st + SF_DMA_LEN);
    BlockBackend *blk = blk_by_name("salina-sflash");
    g_autofree uint8_t *buf = NULL;

    stl_le_p(st + SF_DMA_GO, 0);
    stl_le_p(st + SF_DSTS, 0);
    if (!len || len > SF_DMA_MAX ||
        !prospero_dma_ram_ok(d, bus, len, true, UINT64_MAX)) {
        goto failed;
    }
    buf = g_try_malloc(len);
    if (!buf) {
        goto failed;
    }
    if (!blk) {
        memset(buf, 0xff, len);
    } else if (blk_pread(blk, faddr, len, buf, 0) < 0) {
        goto failed;
    }
    if (pci_dma_write(d, bus, buf, len) != MEMTX_OK) {
        goto failed;
    }
    if (sf_dma_logged++ < SF_LOG_MAX) {
        qemu_log_mask(LOG_UNIMP, "prospero-sflash: DMA flash 0x%08x -> bus "
                      "0x%08x, %u bytes%s\n", faddr, bus, len,
                      blk ? "" : " (no image: 0xff)");
    }
    stl_le_p(st + SF_DSTS, 1);
    prospero_regfn_msi(d, SF_VECTOR);
    return;

failed:
    qemu_log_mask(LOG_GUEST_ERROR, "prospero-sflash: DMA failed flash=0x%08x "
                  "bus=0x%08x bytes=%u\n", faddr, bus, len);
}

static void sf_hook(void *opaque, int bar, uint64_t offset, uint64_t value,
                    unsigned size, uint8_t *st)
{
    PCIDevice *d = opaque;
    if (bar != 0) {
        return;
    }
    if (offset == SF_ISTS) {                /* write 1 to clear */
        stl_le_p(st + SF_ISTS, 0);
        return;
    }
    if (offset == SF_DMA_GO && (value & 1)) {
        sf_dma(d, st);
        return;
    }
    if (offset != SF_CTL || !(value & 4)) {
        return;
    }
    sf_transfer(st);
    stl_le_p(st + SF_CTL, value & ~4u);     /* done */
    stl_le_p(st + SF_ISTS, 1);
    prospero_regfn_msi(d, SF_VECTOR);
}

void prospero_salina_sflash_attach(PCIDevice *glue)
{
    prospero_regfn_add_hook(glue, sf_hook, glue);
}

/*
 * Salina USB 2.0 PHY calibration (40:00.6, 104d:9108, BAR0 + 0x120000 per
 * port; xhci PHY init 80779cb0..): the driver sets bit 24 of port +0x100,
 * polls port +0x10c until non-zero (up to 1000 x 1 us), clears the bit and
 * programs the slew code (0xb9000 / count) / 1000 into bits 12-14 of port
 * +0x814; a zero count panics ("usb2 tx slew rate calibration failed").
 * EXPERIMENTAL: the count 216 (code 3, mid-range of 0-7) is chosen, not
 * measured; no analog PHY behaviour exists here.
 */
static void usbphy_hook(void *opaque, int bar, uint64_t offset, uint64_t value,
                        unsigned size, uint8_t *st)
{
    if (bar != 0 || offset < 0x120000 || (offset & 0xfff) != 0x100 ||
        size != 4) {
        return;
    }
    stl_le_p(st + offset + 0xc, (value & (1u << 24)) ? 216 : 0);
}

void prospero_salina_usbphy_attach(PCIDevice *fn)
{
    prospero_regfn_add_hook(fn, usbphy_hook, NULL);
}
