/*
 * RDNA/GFX10 to SPIR-V 1.3 binary translator.
 *
 * Execution model: one host invocation is one GCN lane of a wave of size one.
 * EXEC, VCC and other lane masks are meaningful in bit 0 only. An NGG
 * primitive shader runs as a host vertex shader with a merged wave of one
 * vertex and no primitives, so its primitive export path is masked off and
 * primitives come from the draw's index order.
 *
 * Only shaders that translate faithfully under that model are accepted; every
 * other shader makes rdna_spirv_compile() fail so the caller can run it on the
 * software backend. Rejected: barriers, LDS/GDS, FLAT access, atomics,
 * SDWA/DPP, 64-bit vector ALU, loops outside compute, memory writes outside
 * compute, lane operations in compute, and image operations other than 2D
 * load and 2D sample without compare, offset or derivatives.
 *
 * Descriptors. Every V#, T# and S# must be resolvable before the draw: each
 * dword comes from a user SGPR, or from a scalar load with a constant offset
 * through a pointer that is itself resolvable. Those dwords are the "nodes".
 * The host evaluates the nodes, places them in the uniform block and builds the
 * host resources from them.
 *
 * Resource interface (descriptor set RdnaSpirvOptions.set):
 *   binding 0        uniform block, RDNA_SPIRV_UBO_DWORDS dwords
 *   binding 1..8     storage buffers (RdnaSpirvBuffer)
 *   binding 9..16    combined image samplers (RdnaSpirvImage)
 *   binding 17       status storage buffer; word 0 is set to 1 when a compute
 *                    loop exceeds the iteration budget
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_RDNA_SPIRV_H
#define PROSPERO_RDNA_SPIRV_H

#include "rdna_ir.h"
#include "gpu_backend.h"

#define RDNA_SPIRV_MAX_BUFFERS  8u
#define RDNA_SPIRV_MAX_IMAGES   8u
#define RDNA_SPIRV_MAX_NODES    160u
#define RDNA_SPIRV_MAX_USER     32u

#define RDNA_SPIRV_BIND_UBO     0u
#define RDNA_SPIRV_BIND_BUFFER  1u
#define RDNA_SPIRV_BIND_IMAGE   9u
#define RDNA_SPIRV_BIND_STATUS  17u

/* Uniform block layout, in dwords. */
#define RDNA_SPIRV_UBO_USER     0u      /* [32] user data */
#define RDNA_SPIRV_UBO_BUFSIZE  32u     /* [8] bytes, or records if typed */
#define RDNA_SPIRV_UBO_TIME     40u     /* [2] */
#define RDNA_SPIRV_UBO_NODES    48u     /* [RDNA_SPIRV_MAX_NODES] */
#define RDNA_SPIRV_UBO_DWORDS   (RDNA_SPIRV_UBO_NODES + RDNA_SPIRV_MAX_NODES)

typedef enum RdnaSpirvNodeKind {
    RDNA_NODE_USER = 0,         /* user data dword `value` */
    RDNA_NODE_LOAD,             /* dword at {node hi, node lo} + `value` */
    RDNA_NODE_CONST,            /* constant dword `value` */
    RDNA_NODE_ADD,              /* node lo + `value` */
    RDNA_NODE_ADDC,             /* node hi + carry(node lo + `value`) */
} RdnaSpirvNodeKind;

typedef struct RdnaSpirvNode {
    uint8_t kind;
    uint16_t lo, hi;            /* LOAD: nodes holding the base pointer */
    uint32_t value;
} RdnaSpirvNode;

typedef struct RdnaSpirvBuffer {
    uint16_t node[4];           /* V# */
    bool written;
    /*
     * Typed buffers carry formatted loads. The host supplies four converted
     * dwords per record, read from base + record * stride + offset with
     * `format` (0 means the V#'s own format) and the V#'s DST_SEL applied.
     */
    bool typed;
    uint32_t offset;
    uint32_t format;
} RdnaSpirvBuffer;

typedef struct RdnaSpirvImage {
    uint16_t tnode[8];          /* T# */
    uint16_t snode[4];          /* S#, valid when has_sampler */
    bool has_sampler;
} RdnaSpirvImage;

typedef struct RdnaSpirvOptions {
    ProsperoShaderStage stage;
    uint64_t pgm_addr;          /* guest shader VA (for s_getpc_b64) */
    uint32_t local[3];          /* CS */
    uint32_t rsrc2;             /* the stage's PGM_RSRC2 */
    uint32_t set;               /* descriptor set */
    bool ngg;                   /* VS: NGG primitive shader ABI */
    uint32_t nparams;           /* parameters the vertex stage exports */
    uint32_t mrt_mask;          /* PS: render targets with a host attachment */
    uint32_t col_format;        /* PS: SPI_SHADER_COL_FORMAT */
    uint32_t ps_input_addr;     /* PS: VGPR input layout */
    uint32_t ps_input_cntl[32];
} RdnaSpirvOptions;

typedef struct RdnaSpirvModule {
    uint32_t *words;
    uint32_t count;
    uint32_t capacity;
    uint32_t nnodes;
    RdnaSpirvNode nodes[RDNA_SPIRV_MAX_NODES];
    uint32_t nbuffers;
    RdnaSpirvBuffer buffers[RDNA_SPIRV_MAX_BUFFERS];
    uint32_t nimages;
    RdnaSpirvImage images[RDNA_SPIRV_MAX_IMAGES];
    uint32_t mrt_written;       /* PS: outputs the shader exports */
    uint32_t flat_mask;         /* PS: input locations decorated Flat */
    bool depth_export;
    bool has_loop;
} RdnaSpirvModule;

bool rdna_spirv_compile(const uint32_t *code, uint32_t nwords,
                        const RdnaSpirvOptions *opt,
                        RdnaSpirvModule *out, char *err, size_t err_len);

/*
 * Geometry shader that completes a rectangle list primitive: it finds the
 * right-angle vertex and emits the fourth corner. Parameters at locations
 * 0..nparams-1 are extrapolated, or copied from the first vertex when their
 * bit is set in flat_mask.
 */
bool rdna_spirv_rect_gs(uint32_t nparams, uint32_t flat_mask,
                        RdnaSpirvModule *out);

void rdna_spirv_free(RdnaSpirvModule *mod);

#endif
