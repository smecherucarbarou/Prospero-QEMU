/* SPDX-License-Identifier: MIT
 * Independently authored from observed 07.00 plaintext command builders.
 * Packet vocabulary: AMD PAL's public PM4 definitions. These functions
 * construct commands only; kernel/GPU ownership and policy remain external.
 */
#include "opengnmdriversys.h"

int ogds_gnm_dispatch_direct(uint32_t *p, uint32_t size_dw,
                             uint32_t x, uint32_t y, uint32_t z, uint32_t flags)
{
    if (!p || size_dw != 9 || ((x | y | z) & 0x80000000u)) {
        return OGDS_INVALID;
    }
    p[0] = 0xc0031502u | (flags & 1);
    p[1] = x;
    p[2] = y;
    p[3] = z;
    p[4] = 1 | (flags & 0x18);
    p[5] = 0xc0021000u;
    p[6] = 0;
    return OGDS_OK;
}

int ogds_gnm_dispatch_indirect(uint32_t *p, uint32_t size_dw,
                               uint32_t argument_offset, uint32_t flags)
{
    if (!p || size_dw != 7) {
        return OGDS_INVALID;
    }
    p[0] = 0xc0011602u | (flags & 1);
    p[1] = argument_offset;
    p[2] = 1 | (flags & 0x18);
    p[3] = 0xc0021000u;
    p[4] = 0;
    return OGDS_OK;
}

int ogds_gnm_dispatch_indirect_mec(uint32_t *p, uint32_t size_dw,
                                   uint64_t argument_address, uint32_t flags)
{
    if (!p || size_dw != 8 || !argument_address || (argument_address & 3)) {
        return OGDS_INVALID;
    }
    p[0] = 0xc0021602u | (flags & 1);
    p[1] = (uint32_t)argument_address;
    p[2] = (uint32_t)(argument_address >> 32);
    p[3] = 1 | (flags & 0x18);
    p[4] = 0xc0021000u;
    p[5] = 0;
    return OGDS_OK;
}

int ogds_gnm_draw_index_auto(uint32_t *p, uint32_t size_dw,
                             uint32_t count, uint32_t flags)
{
    if (!p || size_dw != 7 || (flags & 0x1ffffffeu)) {
        return OGDS_INVALID;
    }
    p[0] = 0xc0012d00u | (flags & 1);
    p[1] = count;
    p[2] = 2;
    p[3] = 0xc0021000u;
    p[4] = 0;
    return OGDS_OK;
}

int ogds_gnm_draw_index(uint32_t *p, uint32_t size_dw,
                        uint32_t count, uint64_t index_address, uint32_t flags)
{
    if (!p || size_dw != 10 || !index_address || (index_address & 1) ||
        (flags & 0x1ffffffeu)) {
        return OGDS_INVALID;
    }
    p[0] = 0xc0042700u | (flags & 1);
    p[1] = count;
    p[2] = (uint32_t)index_address;
    p[3] = (uint32_t)(index_address >> 32);
    p[4] = count;
    p[5] = 0;
    p[6] = 0xc0021000u;
    p[7] = 0;
    return OGDS_OK;
}

int ogds_gnm_set_cs_shader(uint32_t *p, uint32_t size_dw,
                           const uint32_t registers[7], uint32_t modifier)
{
    uint32_t r[7];
    if (!p || size_dw < 25 || !registers || registers[1] ||
        (modifier & 0xfffffc3fu)) {
        return OGDS_INVALID;
    }
    /* Snapshot the descriptor before emission, including when it aliases p. */
    for (unsigned i = 0; i < 7; i++) r[i] = registers[i];
    p[0] = 0xc0027602u;
    p[1] = 0x20c;
    p[2] = r[0];
    p[3] = 0;
    p[4] = 0xc0027602u;
    p[5] = 0x212;
    p[6] = modifier ? (r[2] & 0xfffffc3fu) | modifier : r[2];
    p[7] = r[3];
    p[8] = 0xc0037602u;
    p[9] = 0x207;
    p[10] = r[4];
    p[11] = r[5];
    p[12] = r[6];
    p[13] = 0xc00a1000u;
    p[14] = 0;
    return OGDS_OK;
}

int ogds_gnm_compute_wait_on_address(uint32_t *p, uint32_t size_dw,
                                     uint64_t address, uint32_t mask,
                                     uint32_t comparison, uint32_t reference)
{
    if (!p || size_dw != 14) {
        return OGDS_INVALID;
    }
    p[0] = 0xc0021000u;
    p[1] = 0;
    p[4] = 0xc0053c00u;
    p[5] = (comparison & 7) | (address >= 0x10000 ? 0x10 : 0);
    p[6] = (uint32_t)address & (address >= 0x10000 ? 0xfffffffcu : 0xffffu);
    p[7] = (uint32_t)(address >> 32) & 0xffff;
    p[8] = reference;
    p[9] = mask;
    p[10] = 10;
    p[11] = 0xc0011000u;
    p[12] = 0;
    return OGDS_OK;
}
