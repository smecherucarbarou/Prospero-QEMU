/*
 * RDNA/GFX10 to SPIR-V 1.3 binary translator.
 *
 * Execution model: one host invocation per guest lane. Eligible compute
 * groups of complete wave64s use workgroup memory for cross-lane values
 * and both halves of EXEC and VCC. Otherwise masks use bit 0 only. An NGG
 * primitive shader runs as a host vertex shader with a merged wave of one
 * vertex and no primitives, so its primitive export path is masked off and
 * primitives come from the draw's index order.
 *
 * Only shaders that translate faithfully under that model are accepted; every
 * other shader makes rdna_spirv_compile() fail so the caller can run it on the
 * software backend. Compute supports bounded dword LDS, paired and B128
 * accesses, selected atomics and ordered workgroup barriers. Rejected:
 * unproven barrier paths, GDS, scratch, unsupported lane operations
 * and permutations in compute, thread-indexed global accesses (all of these
 * need the lane model), FLAT and GLOBAL through a VGPR address, 64-bit memory
 * atomics, loops and computed jumps outside compute, and memory writes outside
 * compute and vertex shaders.
 *
 * 64-bit floats are computed on two words with integer operations, to the bits
 * the interpreter produces: the host needs no shaderFloat64.
 *
 * Images. Every sample, gather4, get_lod, get_resinfo, load and load_mip form
 * is translated, A16, G16 and D16 included, for 1D and 2D images (a 1D image
 * is read as a 2D one of height 1). Compare, offset, LOD clamp, gather and
 * cube forms filter in the shader with texel fetches and the live S#, as
 * gpu_shader.c does. Still left to the software backend:
 *  - 3D, cube, array and MSAA images, unless the host says it can create the
 *    view (RdnaSpirvOptions.host_views). The host checks T# layout at bind.
 *  - image atomics: the host binds textures read-only. It would have to give
 *    them a storage buffer preloaded with the texels, as the records of a
 *    stored image are, and store the marked ones back (gpu_vulkan.c).
 *  - image_store other than to level 0 of a 2D image from a vertex or compute
 *    shader (the only stored-image path of the host), and with D16, whose
 *    conversion depends on the format.
 *
 * Descriptors. Every V#, T# and S# must be resolvable before the draw: each
 * dword comes from a user SGPR, or from a scalar load with a constant offset
 * through a pointer that is itself resolvable. Those dwords are the "nodes".
 * The host evaluates the nodes, places them in the uniform block and builds the
 * host resources from them.
 *
 * Resource interface (descriptor set RdnaSpirvOptions.set):
 *   binding 0        uniform block, RDNA_SPIRV_UBO_DWORDS dwords
 *   BIND_BUFFER..    storage buffers (RdnaSpirvBuffer)
 *   BIND_IMAGE..     combined image samplers (RdnaSpirvImage)
 *   BIND_STATUS      status storage buffer; word 0 is set to 1 when the host
 *                    must not trust a compute dispatch: a loop exceeds the
 *                    iteration budget, a computed jump has no known target or
 *                    leaves its delay sled, a global access leaves its pointer
 *                    window, or the program traps or halts.  has_loop says the
 *                    buffer is bound.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_RDNA_SPIRV_H
#define PROSPERO_RDNA_SPIRV_H

#include "rdna_ir.h"
#include "gpu_backend.h"

#define RDNA_SPIRV_MAX_BUFFERS  32u
#define RDNA_SPIRV_MAX_IMAGES   48u
#define RDNA_SPIRV_MAX_NODES    1024u
#define RDNA_SPIRV_MAX_USER     32u

#define RDNA_SPIRV_BIND_UBO     0u
#define RDNA_SPIRV_BIND_BUFFER  1u
#define RDNA_SPIRV_BIND_IMAGE   (RDNA_SPIRV_BIND_BUFFER + RDNA_SPIRV_MAX_BUFFERS)
#define RDNA_SPIRV_BIND_STATUS  (RDNA_SPIRV_BIND_IMAGE + RDNA_SPIRV_MAX_IMAGES)

/* Uniform block layout, in dwords. */
#define RDNA_SPIRV_UBO_USER     0u      /* [32] user data */
#define RDNA_SPIRV_UBO_BUFSIZE  32u     /* [MAX_BUFFERS] bytes, or records if typed */
#define RDNA_SPIRV_UBO_TIME     (RDNA_SPIRV_UBO_BUFSIZE + RDNA_SPIRV_MAX_BUFFERS) /* [2] */
#define RDNA_SPIRV_UBO_PC       (RDNA_SPIRV_UBO_TIME + 2u) /* [2] the program's guest address */
#define RDNA_SPIRV_UBO_NODES    (RDNA_SPIRV_UBO_PC + 2u) /* [RDNA_SPIRV_MAX_NODES] */
#define RDNA_SPIRV_UBO_DWORDS   (RDNA_SPIRV_UBO_NODES + RDNA_SPIRV_MAX_NODES)

#define RDNA_SPIRV_NO_NODE      0xffffu

typedef enum RdnaSpirvNodeKind {
    RDNA_NODE_USER = 0,         /* user data dword `value` */
    RDNA_NODE_LOAD,             /* dword at {node hi, node lo} + `value` */
    RDNA_NODE_CONST,            /* constant dword `value` */
    RDNA_NODE_ADD,              /* node lo + `value` */
    RDNA_NODE_ADDC,             /* node hi + carry(node lo + `value`) */
    RDNA_NODE_BUFLOAD,          /* dword at buffer `lo` + `value` */
    RDNA_NODE_PC,               /* dword `value` of the program's address */
    /*
     * perf-max: descriptors a shader computes with scalar code, as the 4K
     * player's vertex shader does. Operands that do not exist are NO_NODE.
     */
    RDNA_NODE_LOADX,            /* as LOAD, + node x; 0 if it is unmapped */
    RDNA_NODE_BUFLOADX,         /* as BUFLOAD, + node x; 0 if it is unmapped */
    RDNA_NODE_ALU,              /* RDNA_A_* `value` of lo, hi, x */
    RDNA_NODE_ALU64,            /* `value` of {x, lo} and hi, low half */
    RDNA_NODE_ALU64_HI,         /* the same, high half */
    RDNA_NODE_CMP,              /* predicate `value` & 0xff, type >> 8 */
    RDNA_NODE_SELECT,           /* node x ? node lo : node hi */
    RDNA_NODE_PICK,             /* see RDNA_SPIRV_PICK_* */
} RdnaSpirvNodeKind;

typedef struct RdnaSpirvNode {
    uint8_t kind;
    uint8_t guard;              /* LOAD*, BUFLOAD*: see RdnaSpirvGuard, or 0 */
    uint16_t lo, hi;            /* LOAD: nodes holding the base pointer */
    uint16_t x;
    uint8_t smem;               /* LOAD: bit n - 1 in data_loads, or 0 */
    uint32_t value;
} RdnaSpirvNode;

/*
 * The program loads a dword only where the CMP node `node` is `want` and the
 * guard `parent` (0: none) holds as well. Elsewhere nothing uses the value, so
 * the host does not read it: the memory may be what the host GPU has yet to
 * write, and reading it would wait for that.
 */
#define RDNA_SPIRV_MAX_GUARDS   64u

typedef struct RdnaSpirvGuard {
    uint16_t node;
    uint8_t parent;             /* always less than this guard's own index */
    bool want;
} RdnaSpirvGuard;

typedef struct RdnaSpirvBuffer {
    uint16_t node[4];           /* V#, or raw_ptr: [0]=lo, [1]=hi */
    bool written;
    /*
     * Typed buffers carry formatted loads. The host supplies four converted
     * dwords per record, read from base + record * stride + offset with
     * `format` (0 means the V#'s own format) and the V#'s DST_SEL applied.
     */
    bool typed;
    /*
     * Untyped and written: every store lies in bytes [store_lo, store_hi) of
     * record 0, or of the record in a VGPR if `store_index`. store_hi 0: it
     * is not known where they are.
     */
    bool store_any, store_index;
    uint32_t store_lo, store_hi;
    /*
     * Compute shaders use one read/write typed slot per V#: eight dwords per
     * record holding the unpacked components in format order (0..3), a
     * written marker (4) and the format's "one" (5). DST_SEL is applied in
     * the shader from the live V#; the host unpacks on upload and packs
     * marked records on write-back, matching the interpreter.
     */
    bool typed_store;
    bool loaded;                /* typed_store: some instruction reads it */
    /*
     * typed_store: the records are the texels of a 2D image that is only
     * stored to, row by row, holding the shader's channels as written. The
     * T# is node[0..3] and image_node[0..3]. When the host sets
     * RDNA_SPIRV_IMAGE_PACKED in the slot's size, the format is 10_11_11_FLOAT
     * and a record is two dwords: the packed texel and the marker. With
     * IMAGE_RED also set, these hold raw red and the marker for R8_UNORM.
     * IMAGE_SNORM8 selects four packed signed normalized bytes.
     * image_sliced: of an array, cube or 3D image, slice by slice.
     */
    bool image, image_sliced;
    /*
     * CS: every texel within [0, full_w) x [0, full_h) is unconditionally
     * overwritten by image_store with channels `full_dmask`, so the host may
     * skip loading the previous contents from guest memory when the dispatch
     * and UBO bounds cover the surface.
     */
    bool image_full_write;
    bool full_w_float, full_h_float;
    uint8_t full_dmask;
    uint16_t full_w_node, full_h_node;
    uint16_t image_node[4];
    uint64_t image_reload;      /* bit n: image n may be loaded after a store */
    bool raw_ptr;               /* scalar 64-bit pointer window (read-only) */
    /* raw_ptr: an access past the window reads 0 and is not reported. */
    bool quiet;
    /* Not 0: so many bytes from the pointer in node[0..1] on, no V#. */
    uint32_t ptr_bytes;
    uint8_t ptr_guard;          /* as RdnaSpirvNode.guard, for ptr_bytes */
    bool pages;                 /* CS: guest pages, see RDNA_SPIRV_PAGES_* */
    /*
     * Typed: node of the SOFFSET register, added to the V#'s base address and
     * not part of the range check; RDNA_SPIRV_NO_NODE when it is zero.
     */
    uint16_t soffset;
    uint32_t offset;
    uint32_t format;
} RdnaSpirvBuffer;

#define RDNA_SPIRV_STORE_RECORD_DWORDS 8u

/*
 * The kind of view a slot's OpTypeImage is. To wire the ones beyond 2D, the
 * host (gpu_vulkan.c resolve_image and the texture upload, gpu_vk_draw.c)
 * must create them with every layer from BASE_ARRAY on (3D: every slice) and
 * every level of the T#, accept T# types 8, 10-15 for them, and then set the
 * bit (1u << view) in host_views (normalize_spirv_opt must copy it):
 *  - 2D_ARRAY: 2D arrays, 1D arrays (height 1) and cubes, as 6 * N layers;
 *  - 3D;
 *  - 2DMS, 2DMS_ARRAY: the sample planes of prospero_surf_image_sample_plane().
 * A 1D image (type 8) also needs a 2D view of height 1.
 */
typedef enum RdnaSpirvView {
    RDNA_VIEW_2D = 0,
    RDNA_VIEW_2D_ARRAY,
    RDNA_VIEW_3D,
    RDNA_VIEW_2DMS,
    RDNA_VIEW_2DMS_ARRAY,
    RDNA_VIEW_COUNT,
} RdnaSpirvView;

/*
 * A compute program that loads through pointers of its own making reads copies
 * of guest pages. The buffer starts with a hash table of PAGES_SLOTS pairs
 * (page number, index of its copy), a page being at rdna_spirv_page_hash() of
 * its number, first or second; the copies follow. A page that is not there is
 * noted in the status buffer, dword PAGES_LOG + (first hash % PAGES_LOGGED), as
 * its number + 1, and bit 0 of dword 0 is set if a live lane wanted it. The
 * host then adds the page and runs the dispatch again from the start.
 */
#define RDNA_SPIRV_PAGES_BITS   12u
#define RDNA_SPIRV_PAGES_SLOTS  (1u << RDNA_SPIRV_PAGES_BITS)
#define RDNA_SPIRV_PAGES_LOG    4u
#define RDNA_SPIRV_PAGES_LOGGED 1024u

/*
 * A compute program that takes its texture from a table while it runs has a
 * pool of image slots per kind of view, with and without a sampler. A slot's
 * T# and S# are PICK nodes: 12 dwords the host chose. The program compares
 * its own with them and notes one that is in no slot, behind the pages, in
 * entry (hash of T# % PICK_LOGGED) of PICK_WORDS dwords: PICK_SEEN | pool,
 * then the 12. The host puts it into a slot and starts again.
 */
#define RDNA_SPIRV_PICK_NODE(pool, slot, dword) \
    ((pool) << 16 | (slot) << 8 | (dword))
#define RDNA_SPIRV_PICK_POOLS   10u     /* RDNA_VIEW_COUNT * 2 */
#define RDNA_SPIRV_PICK_SLOTS   16u     /* of 2D with a sampler */
#define RDNA_SPIRV_PICK_FEW     6u      /* of the other pools */
#define RDNA_SPIRV_PICK_SEEN    0x80000000u
#define RDNA_SPIRV_PICK_WORDS   16u
#define RDNA_SPIRV_PICK_LOGGED  64u
#define RDNA_SPIRV_PICK_LOG     (RDNA_SPIRV_PAGES_LOG + RDNA_SPIRV_PAGES_LOGGED)
#define RDNA_SPIRV_STATUS_WORDS \
    (RDNA_SPIRV_PICK_LOG + RDNA_SPIRV_PICK_LOGGED * RDNA_SPIRV_PICK_WORDS)

static inline uint32_t rdna_spirv_pick_slots(uint32_t pool)
{
    return pool == RDNA_VIEW_2D * 2u + 1u ? RDNA_SPIRV_PICK_SLOTS
                                          : RDNA_SPIRV_PICK_FEW;
}

static inline uint32_t rdna_spirv_page_hash(uint32_t page, bool second)
{
    return page * (second ? 0x85ebca77u : 0x9e3779b1u) >>
           (32u - RDNA_SPIRV_PAGES_BITS);
}

#define RDNA_SPIRV_IMAGE_PACKED        0x80000000u
#define RDNA_SPIRV_IMAGE_RED           0x40000000u
#define RDNA_SPIRV_IMAGE_SNORM8        0x20000000u
/* Integer texels: what the halves of a 16-bit image_store hold. */
#define RDNA_SPIRV_IMAGE_UINT          0x10000000u
#define RDNA_SPIRV_IMAGE_SINT          0x08000000u
/*
 * A record is the 32-bit texel itself, without a marker: the slot is bound to
 * the texels in memory order. For PACKED ones but RED, and for one 32-bit
 * channel that DST_SEL takes from X.
 */
#define RDNA_SPIRV_IMAGE_DIRECT        0x04000000u
/*
 * Two 32-bit dwords per texel directly in memory order (with DIRECT set):
 * PACKED|SNORM8 = RGBA16_SNORM, PACKED = RGBA16_UNORM, else RGBA16_FLOAT.
 */
#define RDNA_SPIRV_IMAGE_DIRECT2       0x02000000u
#define RDNA_SPIRV_IMAGE_FLAGS         0xfe000000u
#define RDNA_SPIRV_IMAGE_PACKED_DWORDS 2u

typedef struct RdnaSpirvImage {
    uint16_t tnode[8];          /* T# */
    uint16_t snode[4];          /* S#, valid when has_sampler */
    bool has_sampler;
    bool uint_fetch;            /* unsigned 2D/3D fetch or 2D gather */
    uint8_t view;               /* RdnaSpirvView */
} RdnaSpirvImage;

typedef struct RdnaSpirvOptions {
    ProsperoShaderStage stage;
    uint32_t local[3];          /* CS */
    uint32_t rsrc2;             /* the stage's PGM_RSRC2 */
    uint32_t set;               /* descriptor set */
    bool ngg;                   /* VS: NGG primitive shader ABI */
    uint8_t uint_images;        /* bit per image slot, after resolving T# */
    uint8_t wave64_count;       /* wave64s per CS group, all complete unless 1; or 0 */
    uint8_t uint_images_hi;     /* slots 8..15, preserve old capture layout */
    uint32_t nparams;           /* parameters the vertex stage exports */
    uint32_t mrt_mask;          /* PS: render targets with a host attachment;
                                 * CS: of data_loads, those the shader does */
    uint32_t col_format;        /* PS: SPI_SHADER_COL_FORMAT */
    uint32_t ps_input_addr;     /* PS: VGPR input layout */
    uint32_t ps_input_cntl[32];
    uint32_t host_views;        /* bit n: the host creates RdnaSpirvView n */
} RdnaSpirvOptions;

/*
 * The image slots with integer texels: 0..7 and 8..15 in their two fields, the
 * rest in one that the stage has no use for, so that captures stay readable.
 */
QEMU_BUILD_BUG_ON(RDNA_SPIRV_MAX_IMAGES > 48u);

static inline uint64_t rdna_spirv_uint_images(const RdnaSpirvOptions *o)
{
    uint32_t rest = o->stage == PROSPERO_STAGE_PS ? o->local[0]
                                                  : o->ps_input_cntl[0];

    return o->uint_images | (uint64_t)o->uint_images_hi << 8 |
           (uint64_t)rest << 16;
}

static inline void rdna_spirv_set_uint_images(RdnaSpirvOptions *o,
                                              uint64_t slots)
{
    o->uint_images = (uint8_t)slots;
    o->uint_images_hi = (uint8_t)(slots >> 8);
    *(o->stage == PROSPERO_STAGE_PS ? &o->local[0] : &o->ps_input_cntl[0]) =
        (uint32_t)(slots >> 16);
}

/* host_views, PS: barycentrics and per vertex values can be read */
#define RDNA_HOST_BARYCENTRIC   (1u << 31)
/* host_views, CS: shaderFloat64, for the triangles of image_bvh_* */
#define RDNA_HOST_DOUBLES       (1u << 30)
/* host_views, CS: subgroups of exactly 32 can be asked for, with ballots and
 * shuffles */
#define RDNA_HOST_SUBGROUP32    (1u << 29)
/* Host device enables shaderImageGatherExtended (dynamic OpImageGather Offset). */
#define RDNA_HOST_GATHER_EXT    (1u << 28)
/*
 * VS: host device enables shaderDrawParameters (BaseVertex, BaseInstance,
 * DrawIndex). Subtracts BaseVertex/BaseInstance from VertexIndex/InstanceIndex
 * so v0/v3 match RDNA2 hardware, and feeds 1-based user SGPR slots packed in
 * opt->ps_input_addr: [7:0] = vtx_loc, [15:8] = inst_loc, [23:16] = draw_loc.
 */
#define RDNA_HOST_DRAW_PARAMS   (1u << 27)
/* Host device enables shaderResourceMinLod (SPIR-V MinLod image operand). */
#define RDNA_HOST_MIN_LOD       (1u << 26)
/* Host device enables storageBuffer8BitAccess (direct R8_UNORM image_store). */
#define RDNA_HOST_8BIT_STORAGE  (1u << 25)

typedef struct RdnaSpirvModule {
    uint32_t *words;
    uint32_t count;
    uint32_t capacity;
    uint32_t nnodes;
    RdnaSpirvNode nodes[RDNA_SPIRV_MAX_NODES];
    uint32_t nguards;           /* guard[0] is not used */
    RdnaSpirvGuard guard[RDNA_SPIRV_MAX_GUARDS];
    uint32_t nbuffers;
    RdnaSpirvBuffer buffers[RDNA_SPIRV_MAX_BUFFERS];
    uint32_t nimages;
    RdnaSpirvImage images[RDNA_SPIRV_MAX_IMAGES];
    uint32_t mrt_written;       /* PS: outputs the shader exports */
    uint32_t flat_mask;         /* PS: input locations decorated Flat */
    uint32_t mrt_all;           /* PS: outputs written for every pixel */
    bool covers;                /* VS: vertices 0 to 2 cover the viewport */
    bool depth_export;
    bool has_loop;
    bool uses_lds;
    bool can_fail;              /* CS: may set the status word, which is checked
                                 * before the writes are published */
    bool early_tests;           /* PS: stores, so depth is tested before it */
    bool guard_nonpositive;     /* require a fresh nonpositive R32F upload in slot 0 */
    bool split_waves;           /* CS: four host groups per guest group along X */
    bool full_subgroups;        /* CS: needs full subgroups of 32 */
    bool uses_time;             /* s_memtime: not a function of memory alone */
    bool uses_pages;            /* CS: has a `pages` buffer or PICK nodes */
    /*
     * CS: apart from a delay without other effects, each thread of a 16x1x1
     * group stores (x >> 31) + s4 over dword x of buffer 0. s5 is the number
     * of rounds of the delay.
     */
    bool delay_shift;
    /*
     * CS: not 0 if all it does is store the value of node `fill_node` into so
     * many dwords of buffer 0 for each group, group after group.
     */
    uint32_t fill_dwords;
    uint16_t fill_node;
    /*
     * CS: not 0 if all it does is copy so many dwords per group from buffer 0
     * to buffer 1, group after group.
     */
    uint32_t copy_dwords;
    /*
     * CS: the loads through a pointer, in program order, the values of which
     * the host has no use for: the shader may do them (options.mrt_mask).
     */
    uint32_t data_loads;
} RdnaSpirvModule;

bool rdna_spirv_compile(const uint32_t *code, uint32_t nwords,
                        const RdnaSpirvOptions *opt,
                        RdnaSpirvModule *out, char *err, size_t err_len);

/* A PS variant whose caller must enforce guard_nonpositive at every bind. */
bool rdna_spirv_guarded_ps(const uint32_t *code, uint32_t nwords,
                           const RdnaSpirvOptions *opt, RdnaSpirvModule *out);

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
