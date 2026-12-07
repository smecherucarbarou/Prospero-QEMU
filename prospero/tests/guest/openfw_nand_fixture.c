/* SPDX-License-Identifier: MIT
 * Authored bare-metal OpenFW NAND driver/fixture. No native firmware calls.
 * A tiny read-only archive exercises layout and data, not a Sony filesystem.
 */
#include <stdint.h>
#define R(off) (*(volatile uint32_t *)(0xf2000000u + (off)))
#define SQ ((volatile uint32_t *)0x1000000)
#define CQ ((volatile uint16_t *)0x1010000)
#define INFO ((volatile uint32_t *)0x1020000)
#define BUF ((volatile uint8_t *)0x1050000)
#define EVENTS ((volatile uint32_t *)0x1700000)
#define RESULT ((volatile uint32_t *)0x210000)
#define CHECK(x) do { if (!(x)) return __LINE__; } while (0)
static unsigned tail, produced;

static void cfg(uint32_t address, uint32_t value)
{
    __asm__ volatile("outl %0, %w1" : : "a"(address), "d"(0xcf8));
    __asm__ volatile("outl %0, %w1" : : "a"(value), "d"(0xcfc));
}

static unsigned command(unsigned op, uint32_t index, unsigned count, uint32_t dma)
{
    unsigned slot = tail & 15, phase = 1 ^ ((tail >> 4) & 1);
    volatile uint32_t *c = SQ + slot * 16;
    for (unsigned i = 0; i < 16; i++) c[i] = 0;
    c[0] = 0xc0 | ((tail + 1) << 16);
    c[6] = dma;
    c[10] = 0x444e464f;
    c[11] = 1;
    c[12] = op;
    c[13] = index;
    c[15] = count;
    __asm__ volatile("" : : : "memory");
    R(0x1000) = (slot + 1) & 15;
    for (unsigned tries = 0; tries < 2000000; tries++) {
        unsigned status = CQ[slot * 8 + 7];
        if ((status & 1) == phase) {
            if (CQ[slot * 8 + 6] != tail + 1 ||
                CQ[slot * 8 + 4] != ((slot + 1) & 15) || CQ[slot * 8 + 5]) return 0xffff;
            R(0x1004) = (slot + 1) & 15;
            tail++;
            return status >> 1;
        }
        __asm__ volatile("pause");
    }
    return 0xfffe;
}

static unsigned operation(unsigned op, unsigned index, unsigned count, uint32_t dma,
                          unsigned expected)
{
    unsigned status = command(op, index, count, dma);
    if (status != expected) return 1;
    unsigned slot = produced & 7;
    volatile uint32_t *e = EVENTS + slot * 8;
    produced++;
    if (e[0] != produced || e[1] || e[2] != op ||
        (e[3] & 0xffff) != expected || e[4] != index || e[5] ||
        e[6] != count || e[7]) return 2;
    if (command(8, produced, 0, 0)) return 3;
    return 0;
}

static uint8_t page_byte(unsigned page, unsigned i)
{
    /* OFPTv1: one erase-aligned partition at page 64, 448 pages.
     * OFARv1: read-only hello.txt at page 65, 28 bytes. */
    static const char pt[] = "OFPTv1";
    static const char ar[] = "OFARv1";
    static const char name[] = "hello.txt";
    static const char body[] = "OpenFW raw NAND persistence\n";
    if (page == 0) {
        if (i < sizeof(pt)) return pt[i];
        if (i >= 16 && i < 20) return (64u >> ((i - 16) * 8)) & 255;
        if (i >= 20 && i < 24) return (448u >> ((i - 20) * 8)) & 255;
    } else if (page == 64) {
        if (i < sizeof(ar)) return ar[i];
        if (i >= 16 && i < 16 + sizeof(name)) return name[i - 16];
        if (i >= 32 && i < 36) return (65u >> ((i - 32) * 8)) & 255;
        if (i >= 36 && i < 40) return ((sizeof(body) - 1) >> ((i - 36) * 8)) & 255;
    } else if (i < sizeof(body) - 1) return body[i];
    return 255;
}

static uint32_t buffer_u32(unsigned offset)
{
    return BUF[offset] | (uint32_t)BUF[offset + 1] << 8 |
           (uint32_t)BUF[offset + 2] << 16 | (uint32_t)BUF[offset + 3] << 24;
}

int openfw_nand_fixture(void)
{
    tail = produced = 0;
    cfg(0x80000918, 0x00404000); /* 00:01.1 -> Titania bus 40 */
    cfg(0x80000920, 0xf4f0f200);
    cfg(0x80000904, 7);
    cfg(0x80400010, 0xf2000000);
    cfg(0x80400014, 0);
    cfg(0x80400004, 6);
    for (unsigned i = 0; i < 1024; i++) SQ[i] = 0;
    for (unsigned i = 0; i < 2048; i++) CQ[i] = 0;
    R(0x24) = 0x000f000f;
    R(0x28) = 0x1000000; R(0x2c) = 0;
    R(0x30) = 0x1010000; R(0x34) = 0;
    R(0x14) = 0x00460001;
    for (unsigned i = 0; i < 1000000 && !(R(0x1c) & 1); i++) __asm__ volatile("pause");
    CHECK(R(0x1c) & 1);
    CHECK(command(0, 0, 0, 0x1020000) == 0);
    CHECK(INFO[0] == 0x444e464f && INFO[1] == 1 && INFO[2] == 2048 && INFO[3] == 64);
    CHECK(INFO[6] == 0);
    RESULT[1] = 1;
    CHECK(command(7, 0, 8, 0x1700000) == 0);
    CHECK(operation(1, 0, 0, 0, 0) == 0);
    CHECK(command(0, 0, 0, 0x1020000) == 0);
    CHECK(INFO[4] == 1048576 && INFO[5] == 0 && INFO[6] == 1);
    RESULT[2] = INFO[4];
#if !OFND_VERIFY_ONLY
    /* Scratch block is outside the three fixture pages. */
    for (unsigned i = 0; i < 2048; i++) BUF[i] = 0;
    CHECK(operation(3, 448, 1, 0x1050000, 0) == 0);
    CHECK(operation(4, 7, 0, 0, 0) == 0);
    CHECK(operation(2, 448, 1, 0x1050000, 0) == 0);
    for (unsigned i = 0; i < 2048; i++) CHECK(BUF[i] == 255);
#endif
    const unsigned pages[] = {0, 64, 65};
    for (unsigned p = 0; p < 3; p++) {
        unsigned page = pages[p];
#if !OFND_VERIFY_ONLY
        for (unsigned i = 0; i < 2048; i++) BUF[i] = page_byte(page, i);
        CHECK(operation(3, page, 1, 0x1050000, 0) == 0);
#endif
        for (unsigned i = 0; i < 2048; i++) BUF[i] = 0xa5;
        CHECK(operation(2, page, 1, 0x1050000, 0) == 0);
        for (unsigned i = 0; i < 2048; i++) CHECK(BUF[i] == page_byte(page, i));
    }
    RESULT[3] = 3;
    /* Consume layout/archive metadata to find the file, rather than treating
     * the fixture's fixed page addresses as a filesystem implementation. */
    CHECK(operation(2, 0, 1, 0x1050000, 0) == 0);
    unsigned start = buffer_u32(16), pages_in_partition = buffer_u32(20);
    CHECK(start && !(start & 63) && start < 512 && pages_in_partition <= 512 - start);
    CHECK(operation(2, start, 1, 0x1050000, 0) == 0);
    unsigned file_page = buffer_u32(32), file_bytes = buffer_u32(36);
    CHECK(file_page > start && file_page - start < pages_in_partition && file_bytes <= 2048);
    CHECK(operation(2, file_page, 1, 0x1050000, 0) == 0);
    CHECK(file_bytes == 28);
    for (unsigned i = 0; i < file_bytes; i++) CHECK(BUF[i] == page_byte(65, i));
    RESULT[6] = start;
    RESULT[7] = pages_in_partition;
    RESULT[8] = file_page;
    RESULT[9] = file_bytes;
    /* Prove program constraints and range validation on the guest CPU. */
    for (unsigned i = 0; i < 2048; i++) BUF[i] = 255;
    CHECK(operation(3, 0, 1, 0x1050000, 0x4280) == 0);
    CHECK(operation(2, 512, 1, 0x1050000, 0x4080) == 0);
    CHECK(operation(5, 0, 0, 0, 0) == 0);
    CHECK(operation(6, 0, 0, 0, 0) == 0);
    CHECK(command(0, 0, 0, 0x1020000) == 0);
    CHECK(INFO[6] == 0 && INFO[8] == produced && INFO[10] == produced);
    RESULT[4] = produced;
    RESULT[5] = tail;
    return 0;
}
