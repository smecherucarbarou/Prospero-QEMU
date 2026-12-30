/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_GPU_VM_H
#define PROSPERO_GPU_VM_H

#include "qemu/bitops.h"
#include "system/address-spaces.h"

/* Original 7.00 gbase walker 80ba85f0..8721, 80ba911c..9158.
 * Local (SYSTEM=0) directory addresses are physical MC table addresses.
 * Only RAM may supply entries. SYSTEM leaves return a bus address; callers
 * MUST perform PCI/IOMMU validation and DMA. This is not a data-DMA path. */
#define PROSPERO_GPU_TABLE_ADDRESS 0x0000ffffffffffc0ULL
#define PROSPERO_GPU_PAGE_ADDRESS  0x000000fffffff000ULL

static inline bool prospero_gpuvm_entry(uint64_t address, uint64_t *entry)
{
    hwaddr translated, length = 8;
    MemoryRegion *mr;

    if (address > (1ULL << 48) - 8 || (address & 7)) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, address, &translated,
                                 &length, false, MEMTXATTRS_UNSPECIFIED);
    if (length < 8 || !memory_region_is_ram(mr)) {
        return false;
    }
    *entry = le64_to_cpu(qatomic_read(
        (uint64_t *)((uint8_t *)memory_region_get_ram_ptr(mr) + translated)));
    return *entry & 1;
}

/* Reads one entry of a table; false: not from RAM, or not valid. */
typedef bool ProsperoGpuvmEntry(uint64_t address, uint64_t *entry);

static inline QEMU_ALWAYS_INLINE bool
prospero_gpuvm_lookup_leaf_by(ProsperoGpuvmEntry *read, uint64_t root,
                              uint64_t address, bool write, uint64_t *bus,
                              uint64_t *leaf)
{
    uint64_t entry = root, table, size;
    unsigned bfs;

    if (address >> 48 || !(root & 1) ||
        (root & ~(PROSPERO_GPU_TABLE_ADDRESS | 5)) ||
        !(root & PROSPERO_GPU_TABLE_ADDRESS)) {
        return false;
    }
    for (int shift = 39; shift >= 21; shift -= 9) {
        /* Table pages in system/PCI space and upper-level large leaves
         * need another contract. Never silently treat them as local RAM. */
        if (entry & (BIT_ULL(1) | BIT_ULL(3) | BIT_ULL(51) | BIT_ULL(54))) {
            return false;
        }
        table = entry & PROSPERO_GPU_TABLE_ADDRESS;
        if (!read(table + ((address >> shift) & 511) * 8, &entry)) {
            return false;
        }
    }
    if (entry & BIT_ULL(54)) {
        size = 1 << 21;
    } else {
        if (entry & (BIT_ULL(1) | BIT_ULL(3) | BIT_ULL(51))) {
            return false;
        }
        bfs = entry >> 59;
        table = entry & PROSPERO_GPU_TABLE_ADDRESS;
        if (bfs == 1) {
            size = 1 << 13;
        } else if (bfs == 4) {
            size = 1 << 16;
        } else {
            return false;
        }
        if (!read(table + ((address & 0x1fffff) / size) * 8, &entry)) {
            return false;
        }
        if (bfs == 4 && (entry & BIT_ULL(56))) {
            if (entry & (BIT_ULL(1) | BIT_ULL(3) | BIT_ULL(51))) {
                return false;
            }
            table = entry & PROSPERO_GPU_TABLE_ADDRESS;
            size = 1 << 13;
            if (!read(table + ((address >> 13) & 7) * 8, &entry)) {
                return false;
            }
        }
    }
    /* Unsupported local data, protected/PRT memory, and missing requested
     * GPU permissions fail before the separate PCI/IOMMU transaction. */
    uint64_t allowed = PROSPERO_GPU_PAGE_ADDRESS | 0xfffULL | (7ULL << 48);
    if (size == (1 << 21)) {
        allowed |= BIT_ULL(54);
    }
    /* Reject unimplemented attributes and out-of-width physical bits rather
     * than truncating an unsupported entry into an accessible lower page. */
    if ((entry & ~allowed) || !(entry & 2) ||
        !(entry & (write ? BIT_ULL(6) : BIT_ULL(5))) ||
        (entry & (BIT_ULL(3) | BIT_ULL(51) | BIT_ULL(56)))) {
        return false;
    }
    *bus = (entry & PROSPERO_GPU_PAGE_ADDRESS & ~(size - 1)) |
           (address & (size - 1));
    *leaf = size;               /* bytes this entry maps contiguously */
    return true;
}

static inline bool prospero_gpuvm_system_lookup_leaf(uint64_t root,
                                                     uint64_t address,
                                                     bool write, uint64_t *bus,
                                                     uint64_t *leaf)
{
    return prospero_gpuvm_lookup_leaf_by(prospero_gpuvm_entry, root, address,
                                         write, bus, leaf);
}

static inline bool prospero_gpuvm_system_lookup(uint64_t root, uint64_t address,
                                                bool write, uint64_t *bus)
{
    uint64_t leaf;

    return prospero_gpuvm_system_lookup_leaf(root, address, write, bus, &leaf);
}

#endif
