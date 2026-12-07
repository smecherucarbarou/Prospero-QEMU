/* SPDX-License-Identifier: MIT */
#ifndef OPEN_GNM_DRIVER_SYS_H
#define OPEN_GNM_DRIVER_SYS_H
#include <stdint.h>

/* Independent API. A span describes caller-owned GPU virtual memory;
 * it does not allocate memory or confer GPU/kernel access permission. */
typedef struct { uint64_t address, bytes; } ogds_span;
typedef struct {
    uint32_t *words;
    uint32_t capacity, used;
} ogds_commands;
enum { OGDS_OK = 0, OGDS_INVALID = -1, OGDS_NO_SPACE = -2 };

/* Append a bounded SDMA linear copy followed by a 32-bit fence write.
 * Transactional: every failure leaves the command buffer and used intact.
 * The current subset allows 1..65536 bytes and 48-bit GPU addresses.
 * No completion or submission is performed by this command encoder. */
int ogds_sdma_copy_signal(ogds_commands *commands,
                         ogds_span source, uint64_t source_offset,
                         ogds_span destination, uint64_t destination_offset,
                         uint32_t bytes, ogds_span fence, uint64_t fence_offset,
                         uint32_t sequence);

/* Selected 07.00 Gnm command-builder calling contracts. Size is in dwords,
 * including the trailing NOP reservation, not bytes or writable word count.
 * These CPU-only functions emit PM4; they do not submit or complete work.
 * The caller must own/initialize the entire reservation. Like the inspected
 * original builders, unused NOP payload words retain their previous contents.
 * Every rejected call leaves the buffer intact. No Sony exports are staged.
 * These are Gnm compatibility builders, not a verified native Agc ABI. */
int ogds_gnm_dispatch_direct(uint32_t *commands, uint32_t size_dw,
                             uint32_t x, uint32_t y, uint32_t z, uint32_t flags);
int ogds_gnm_dispatch_indirect(uint32_t *commands, uint32_t size_dw,
                               uint32_t argument_offset, uint32_t flags);
int ogds_gnm_dispatch_indirect_mec(uint32_t *commands, uint32_t size_dw,
                                   uint64_t argument_address, uint32_t flags);
int ogds_gnm_draw_index_auto(uint32_t *commands, uint32_t size_dw,
                             uint32_t count, uint32_t flags);
int ogds_gnm_draw_index(uint32_t *commands, uint32_t size_dw,
                        uint32_t count, uint64_t index_address, uint32_t flags);

/* Seven raw COMPUTE registers: PGM_LO, PGM_HI, RSRC1, RSRC2,
 * NUM_THREAD_X/Y/Z. The inspected contract requires PGM_HI == 0.
 * Modifier may replace RSRC1 bits 6..9; zero preserves the original RSRC1.
 * Requires at least 25 dwords and reserves exactly 25. */
int ogds_gnm_set_cs_shader(uint32_t *commands, uint32_t size_dw,
                           const uint32_t registers[7], uint32_t modifier);

/* This is a queued GPU dependency, not a CPU wait or a completion claim.
 * The original builder treats addresses below 64 KiB as register indices;
 * otherwise it encodes a memory poll. Comparison is masked to three bits.
 * Address truncation/alignment follows the inspected builder exactly. */
int ogds_gnm_compute_wait_on_address(uint32_t *commands, uint32_t size_dw,
                                     uint64_t address, uint32_t mask,
                                     uint32_t comparison, uint32_t reference);
#endif
