/* SPDX-License-Identifier: MIT
 * Compare the new builders against unchanged original 07.00 routines on a
 * guest x86-64 CPU. Whole-buffer comparison detects padding, truncation and
 * partial writes. Nothing is submitted to a GPU or a Sony kernel interface.
 */
#include "opengnmdriversys.h"

extern int ref_dispatch_direct(uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
extern int ref_dispatch_indirect(uint32_t *, uint32_t, uint32_t, uint32_t);
extern int ref_dispatch_indirect_mec(uint32_t *, uint32_t, uint64_t, uint32_t);
extern int ref_draw_index_auto(uint32_t *, uint32_t, uint32_t, uint32_t);
extern int ref_draw_index(uint32_t *, uint32_t, uint32_t, uint64_t, uint32_t);
extern int ref_set_cs_shader(uint32_t *, uint32_t, const uint32_t *, uint32_t);
extern int ref_compute_wait_on_address(uint32_t *, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t);

#define RESULT ((volatile uint32_t *)0x210000)
#define N 40u
static uint32_t a[N], b[N];

static void reset(uint32_t seed)
{
    for (unsigned i = 0; i < N; i++) a[i] = b[i] = 0xa57b0000u ^ seed ^ i;
}

static int equal(int actual, int expected)
{
    if (actual != expected) return 0;
    for (unsigned i = 0; i < N; i++) if (a[i] != b[i]) return 0;
    RESULT[1]++;
    return 1;
}

int ogds_gnm_fixture(void)
{
    static const uint32_t values[] = {0, 1, 2, 0x18, 0x19, 0x1ffffffe,
        0x20000000, 0x7fffffff, 0x80000000, 0xffffffff};
    static const uint64_t addresses[] = {0, 1, 2, 3, 0xfffc, 0xffff, 0x10000,
        0x10003, 0x123456780004, 0x1234000010000000, UINT64_MAX};
    uint32_t regs[7] = {0x00123456, 0, 0xdeadbeef, 0x01020304, 64, 2, 3};
    uint32_t serial = 0;
    for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        uint32_t v = values[i];
        for (unsigned bad_size = 0; bad_size < 3; bad_size++) {
            uint32_t s = 9 + bad_size - 1;
            reset(serial++);
            if (!equal(ogds_gnm_dispatch_direct(a, s, v, 2, 3, v),
                       ref_dispatch_direct(b, s, v, 2, 3, v))) return 10;
            reset(serial++);
            if (!equal(ogds_gnm_dispatch_direct(a, s, 2, v, 3, v),
                       ref_dispatch_direct(b, s, 2, v, 3, v))) return 11;
            reset(serial++);
            if (!equal(ogds_gnm_dispatch_direct(a, s, 2, 3, v, v),
                       ref_dispatch_direct(b, s, 2, 3, v, v))) return 12;
            s = 7 + bad_size - 1;
            reset(serial++);
            if (!equal(ogds_gnm_dispatch_indirect(a, s, v, v),
                       ref_dispatch_indirect(b, s, v, v))) return 13;
            reset(serial++);
            if (!equal(ogds_gnm_draw_index_auto(a, s, v, v),
                       ref_draw_index_auto(b, s, v, v))) return 14;
        }
        for (unsigned j = 0; j < sizeof(addresses) / sizeof(addresses[0]); j++) {
            for (unsigned bad_size = 0; bad_size < 3; bad_size++) {
                uint64_t address = addresses[j];
                uint32_t s = 8 + bad_size - 1;
                reset(serial++);
                if (!equal(ogds_gnm_dispatch_indirect_mec(a, s, address, v),
                           ref_dispatch_indirect_mec(b, s, address, v))) return 15;
                s = 10 + bad_size - 1;
                reset(serial++);
                if (!equal(ogds_gnm_draw_index(a, s, v, address, v),
                           ref_draw_index(b, s, v, address, v))) return 16;
                s = 14 + bad_size - 1;
                reset(serial++);
                if (!equal(ogds_gnm_compute_wait_on_address(a, s, address, v, v, ~v),
                           ref_compute_wait_on_address(b, s, address, v, v, ~v))) return 17;
            }
        }
    }
    for (uint32_t modifier = 0; modifier <= 0x3c0; modifier += 0x40) {
        for (uint32_t size = 24; size <= 26; size++) {
            reset(serial++);
            if (!equal(ogds_gnm_set_cs_shader(a, size, regs, modifier),
                       ref_set_cs_shader(b, size, regs, modifier))) return 18;
        }
    }
    reset(serial++);
    if (!equal(ogds_gnm_dispatch_direct(0, 9, 1, 1, 1, 0),
               ref_dispatch_direct(0, 9, 1, 1, 1, 0))) return 20;
    if (!equal(ogds_gnm_dispatch_indirect(0, 7, 0, 0),
               ref_dispatch_indirect(0, 7, 0, 0))) return 21;
    if (!equal(ogds_gnm_dispatch_indirect_mec(0, 8, 4, 0),
               ref_dispatch_indirect_mec(0, 8, 4, 0))) return 22;
    if (!equal(ogds_gnm_draw_index_auto(0, 7, 1, 0),
               ref_draw_index_auto(0, 7, 1, 0))) return 23;
    if (!equal(ogds_gnm_draw_index(0, 10, 1, 2, 0),
               ref_draw_index(0, 10, 1, 2, 0))) return 24;
    if (!equal(ogds_gnm_set_cs_shader(0, 25, regs, 0),
               ref_set_cs_shader(0, 25, regs, 0))) return 25;
    if (!equal(ogds_gnm_compute_wait_on_address(0, 14, 0x10000, 0, 0, 0),
               ref_compute_wait_on_address(0, 14, 0x10000, 0, 0, 0))) return 26;

    /* Original shader failures call an imported diagnostic function. Test
     * our corresponding fail-closed paths without executing its PLT. */
    reset(serial++);
    if (!equal(ogds_gnm_set_cs_shader(a, 25, 0, 0), OGDS_INVALID)) return 30;
    if (!equal(ogds_gnm_set_cs_shader(a, 25, regs, 1), OGDS_INVALID)) return 31;
    regs[1] = 1;
    if (!equal(ogds_gnm_set_cs_shader(a, 25, regs, 0), OGDS_INVALID)) return 32;
    regs[1] = 0;

    /* A real caller can compose setup + dispatch + dependency reservations.
     * Walk every PM4 packet to prove that size and NOP gaps stay in bounds. */
    uint32_t stream[48];
    for (unsigned i = 0; i < 48; i++) stream[i] = 0x100 + i;
    if (ogds_gnm_set_cs_shader(stream, 25, regs, 0) ||
        ogds_gnm_dispatch_direct(stream + 25, 9, 1, 2, 3, 0) ||
        ogds_gnm_compute_wait_on_address(stream + 34, 14, 0x12345000,
                                          0xffffffff, 3, 123)) return 33;
    uint32_t cursor = 0, packets = 0;
    while (cursor < 48) {
        uint32_t header = stream[cursor];
        uint32_t words = ((header >> 16) & 0x3fff) + 2;
        if (header >> 30 != 3 || words > 48 - cursor) return 34;
        cursor += words;
        packets++;
    }
    if (cursor != 48 || packets != 9) return 35;
    RESULT[2] = cursor;
    RESULT[3] = packets;
    return 0;
}
