/* SPDX-License-Identifier: MIT
 * Independent SDMA command encoder for the existing bounded laboratory
 * subset. Public packet contract: AMD navi10_sdma_pkt_open.h and Linux
 * sdma_v5_0.c. No Sony exports, authentication metadata or driver ABI. */
#include "opengnmdriversys.h"

#define OGDS_MAX_ADDRESS UINT64_C(0x0000ffffffffffff)
#define OGDS_COPY_SIGNAL_WORDS 11u

static int locate(ogds_span span, uint64_t offset, uint32_t bytes, uint64_t *address)
{
    if (!span.bytes || span.address > OGDS_MAX_ADDRESS ||
        span.bytes - 1 > OGDS_MAX_ADDRESS - span.address ||
        offset > span.bytes || bytes > span.bytes - offset) {
        return OGDS_INVALID;
    }
    *address = span.address + offset;
    return OGDS_OK;
}

int ogds_sdma_copy_signal(ogds_commands *commands,
                         ogds_span source, uint64_t source_offset,
                         ogds_span destination, uint64_t destination_offset,
                         uint32_t bytes, ogds_span fence, uint64_t fence_offset,
                         uint32_t sequence)
{
    uint64_t src, dst, signal;
    uint32_t *p;
    if (!commands || !commands->words || !bytes || bytes > 65536 ||
        commands->used > commands->capacity ||
        locate(source, source_offset, bytes, &src) ||
        locate(destination, destination_offset, bytes, &dst) ||
        locate(fence, fence_offset, 4, &signal) || (signal & 3)) {
        return OGDS_INVALID;
    }
    if (commands->capacity - commands->used < OGDS_COPY_SIGNAL_WORDS) {
        return OGDS_NO_SPACE;
    }
    p = commands->words + commands->used;
    p[0] = 1;              /* COPY_LINEAR, no flags */
    p[1] = bytes - 1;
    p[2] = 0;
    p[3] = (uint32_t)src;
    p[4] = (uint32_t)(src >> 32);
    p[5] = (uint32_t)dst;
    p[6] = (uint32_t)(dst >> 32);
    p[7] = 5;              /* FENCE, no interrupt or cache-policy overrides */
    p[8] = (uint32_t)signal;
    p[9] = (uint32_t)(signal >> 32);
    p[10] = sequence;
    commands->used += OGDS_COPY_SIGNAL_WORDS;
    return OGDS_OK;
}
