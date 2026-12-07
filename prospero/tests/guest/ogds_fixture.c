/* SPDX-License-Identifier: MIT
 * Authored freestanding fixture. Executes the real encoder on the guest CPU.
 * Raw PCI access is exclusively this synthetic guest's test harness. */
#include "opengnmdriversys.h"

#define WORDS ((uint32_t *)0x220000)
#define RESULT ((volatile uint32_t *)0x210000)
#define SOURCE ((volatile uint8_t *)0x300000)
#define DESTINATION ((volatile uint8_t *)0x310000)
#define FENCE ((volatile uint32_t *)0x320000)
#define REGISTER(dw) (*(volatile uint32_t *)(0xf0000000u + (dw) * 4))

static void cfg(uint32_t address, uint32_t value)
{
    __asm__ volatile("outl %0, %w1" : : "a"(address), "d"(0xcf8));
    __asm__ volatile("outl %0, %w1" : : "a"(value), "d"(0xcfc));
}

int ogds_fixture(void)
{
    ogds_span source = {0x300000, 65536}, destination = {0x310000, 65536};
    ogds_span fence = {0x320000, 4};
    ogds_commands commands = {WORDS, 11, 0};
    int status;
    for (unsigned i = 0; i < 16; i++) WORDS[i] = 0x71717171;
    for (unsigned i = 0; i < 9; i++) {
        ogds_span src = source, dst = destination, signal = fence;
        uint64_t src_offset = 0, dst_offset = 0;
        uint32_t size = 256;
        commands.capacity = 11;
        commands.used = 0;
        if (i == 0) commands.capacity = 10;
        if (i == 1) size = 0;
        if (i == 2) size = 65537;
        if (i == 3) src_offset = 65536;
        if (i == 4) dst_offset = UINT64_MAX;
        if (i == 5) signal.address++;
        if (i == 6) signal.bytes = 3;
        if (i == 7) src.address = UINT64_MAX;
        if (i == 8) commands.used = 12;
        status = ogds_sdma_copy_signal(&commands, src, src_offset, dst,
                                       dst_offset, size, signal, 0, 0x12345678);
        if (status != (i == 0 ? OGDS_NO_SPACE : OGDS_INVALID)) return 10 + i;
        if (commands.used != (i == 8 ? 12u : 0u)) return 30 + i;
        for (unsigned j = 0; j < 16; j++) if (WORDS[j] != 0x71717171) return 50 + i;
    }
    RESULT[1] = 9;
    commands.capacity = 11;
    commands.used = 0;
    if (ogds_sdma_copy_signal(&commands, source, 3, destination, 7,
                              256, fence, 0, 0x12345678)) return 70;
    if (commands.used != 11 || WORDS[11] != 0x71717171) return 71;
    RESULT[2] = commands.used;
    for (unsigned i = 0; i < 65536; i++) {
        SOURCE[i] = (uint8_t)(i * 17 + 3);
        DESTINATION[i] = 0;
    }
    *FENCE = 0;
    cfg(0x80004118, 0x00202000); /* Root port -> GPU bus 0x20 */
    cfg(0x80004120, 0xf1f0f000);
    cfg(0x80004104, 7);
    cfg(0x80200024, 0xf0000000); /* GPU BAR5 */
    cfg(0x80200004, 6);
    REGISTER(0x2081) = 0x220000 >> 8;
    REGISTER(0x2082) = 0;
    REGISTER(0x2088) = 0;
    REGISTER(0x2089) = 0x330000;
    REGISTER(0x208a) = 1;
    REGISTER(0x2080) = 1 | (10 << 1) | (1 << 12);
    __asm__ volatile("" : : : "memory");
    REGISTER(0x2085) = commands.used * 4;
    for (unsigned i = 0; i < 100000; i++) {
        if (*FENCE == 0x12345678) break;
        __asm__ volatile("pause");
    }
    RESULT[3] = *FENCE;
#if OGDS_EXPECT_ENGINE
    if (*FENCE != 0x12345678 || REGISTER(0x2083) != 44) return 72;
    for (unsigned i = 0; i < 256; i++) if (DESTINATION[i + 7] != SOURCE[i + 3]) return 73;
    if (DESTINATION[6] || DESTINATION[263]) return 74;
#else
    if (*FENCE) return 75;
    for (unsigned i = 0; i < 65536; i++) if (DESTINATION[i]) return 76;
#endif
    return 0;
}
