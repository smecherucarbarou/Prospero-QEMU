# Shader instruction coverage

What the decoder (`rdna_ir.c`), the CPU interpreter (`gpu_shader.c`) and the
Vulkan translator (`rdna_spirv.c`) do not handle, over the whole GFX10.3
instruction set. It drives the tasks that close the gaps (roadmap item P1-3).

The tables between the two `generated` comments are written by the unit test
`/prospero/shader/coverage_document` from what the code does; the test fails when
they are out of date. To rewrite them:

    PROSPERO_WRITE_COVERAGE=1 python scripts/run-unit-tests.py test-prospero-shader

Opcode names and numbers are those of the AMD "RDNA 2" Instruction Set
Architecture manual (November 2020), listed at the end of this file. The table
lists only opcodes the manual names; `s_code_end`, which pads a program, is left out.

## How to read it

* **decoded** — `rdna_decode_insn` knows the opcode. "as a no-op": it is
  deliberately ignored (waits, hints, cache controls, messages).
* **CPU** — the interpreter runs one such instruction on valid registers.
* **Vulkan** — the translator accepts it in a compute, pixel or vertex shader.
  The reason given is the translator's own.
* A row appears when any of the three says no, or the instruction is a no-op.
  Opcodes absent from the tables are handled by all three.
* **yes means accepted, not verified.** This checks that a path exists, with one
  operand form (plain registers, 2D images, 32-bit data). Correct results are the
  business of the other unit and device tests. Modifiers, dimensions and formats
  that change the answer are listed under "Forms".

## Compute dispatch coverage

The compute probe uses an 8×8 group with one guest wave64 and a 512-byte
LDS allocation. A successful single-instruction probe does not establish
support for a divergent barrier or a different wave size.
`test_gpu_lds.py` exercises cross-wave
communication in a 128-invocation group with allocated LDS. The Vulkan
translator accepts byte, aligned halfword and dword transfers, paired
and wide transfers, and selected integer atomics including compare-store.
The packed-byte test checks that adjacent lanes preserve one another's
writes. Unsupported access forms and wave branches retain fallback.
`test_gpu_f16.py` covers the packed round-toward-zero conversion.

The texture format comes from the live descriptor. A translation capture
alone cannot predict every fallback. R32_UINT fetches and non-comparison
gathers use a separate compute variant selected after resolving descriptors.
Unsampled R32_UINT 3D loads also support integer coordinates and Z bounds.
The offset gather test checks all four returned words including bit patterns
that would be NaNs in a floating-point view. Storage views can select a
full 2D mip level. Stores to packed tails still require fallback. Read-only
SW27 layered views support the first three packed levels of the tested
256² and 512² chains. See
`test_gpu_cs_image_store.py` for the descriptor-switch and neighboring-level
checks. Run these tests with `PROSPERO_GPU_BACKEND=vulkan` to check fallback
diagnostics as well as output bytes.

## Coverage

<!-- generated: begin -->
### Per family

| family | opcodes | missing in the decoder | refused by the CPU | refused by Vulkan |
|---|---|---|---|---|
| SOP2 | 51 | 0 | 0 | 0 |
| SOPK | 27 | 0 | 0 | 0 |
| SOP1 | 65 | 1 | 1 | 1 |
| SOPC | 18 | 0 | 0 | 0 |
| SOPP | 35 | 0 | 2 | 0 |
| SMEM | 16 | 0 | 0 | 0 |
| VOP2 | 47 | 0 | 0 | 0 |
| VOP1 | 81 | 0 | 0 | 0 |
| VOPC | 190 | 0 | 0 | 0 |
| VOP3 | 117 | 2 | 2 | 7 |
| VOP3P | 29 | 0 | 0 | 0 |
| VINTERP | 3 | 0 | 0 | 1 |
| DS | 123 | 70 | 70 | 70 |
| MUBUF | 75 | 2 | 2 | 26 |
| MTBUF | 16 | 8 | 8 | 8 |
| MIMG | 96 | 8 | 8 | 27 |
| EXP | 47 | 0 | 0 | 0 |
| FLAT | 54 | 0 | 0 | 46 |
| SCRATCH | 22 | 0 | 22 | 14 |
| GLOBAL | 57 | 0 | 0 | 18 |

### Forms

| form | CPU | Vulkan |
|---|---|---|
| v_mov_b32 with SDWA | yes | yes |
| v_add_f32 with SDWA | yes | yes |
| v_cmp_eq_u32 with SDWA | yes | yes |
| v_mov_b32 DPP16 quad permute (derivatives) | yes | yes |
| v_mov_b32 DPP16 row rotate | yes | yes |
| v_mov_b32 DPP16 row mirror | yes | yes |
| v_mov_b32 DPP8 | yes | **no**: SPIR-V: unsupported wave DPP modifiers |
| v_interp_mov_f32 p10 of a smooth attribute | yes | **no**: SPIR-V: v_interp_mov of a smooth attribute |
| global_load_dword through a 64-bit VGPR address | yes | yes |
| global_load_dword_addtid (the lane number is the offset) | yes | **no**: SPIR-V: thread-indexed global access (lane id) |
| v_readlane_b32 in a compute shader | yes | yes |
| buffer_load_format_x with offen | yes | **no**: SPIR-V: formatted buffer (op=0 offen=1 idxen=0 soff=128 fmt=0 cnt=1) |
| buffer_load_format_d16_x | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| buffer_load_dword, scratch-style offen | yes | yes |
| s_load_dword with an SGPR offset | yes | yes |
| image_load 1D (a 2D view of height 1) | yes | yes |
| image_sample 3D | yes | **no**: SPIR-V: 3D, cube, array or MSAA image: the host creates no such view (RdnaSpirvOptions.host_views) |
| image_sample cube | yes | **no**: SPIR-V: 3D, cube, array or MSAA image: the host creates no such view (RdnaSpirvOptions.host_views) |
| image_sample 2D array | yes | **no**: SPIR-V: 3D, cube, array or MSAA image: the host creates no such view (RdnaSpirvOptions.host_views) |
| image_load 3D | yes | **no**: SPIR-V: 3D, cube, array or MSAA image: the host creates no such view (RdnaSpirvOptions.host_views) |
| image_load 2D MSAA | yes | **no**: SPIR-V: 3D, cube, array or MSAA image: the host creates no such view (RdnaSpirvOptions.host_views) |
| image_load 2D MSAA array | **no**: multisampled array slice unsupported | **no**: SPIR-V: 3D, cube, array or MSAA image: the host creates no such view (RdnaSpirvOptions.host_views) |
| image_sample 2D MSAA | **no**: MSAA image sample/store unsupported | **no**: SPIR-V: MSAA image sample |
| image_store 2D D16 | yes | yes |
| image_store 2D array | yes | yes |
| image_store_mip 2D | yes | **no**: SPIR-V: image store other than 2D or layered from a vertex or compute shader |
| image_atomic_add 64-bit (dmask 0x3) | **no**: 64-bit image atomic unsupported | **no**: SPIR-V: image atomic: textures are bound read-only |

### SOPK

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x01 | S_VERSION | as a no-op | yes | yes |
| 0x13 | S_SETREG_B32 | as a no-op | yes | yes |
| 0x15 | S_SETREG_IMM32_B32 | as a no-op | yes | yes |
| 0x17 | S_WAITCNT_VSCNT | as a no-op | yes | yes |
| 0x18 | S_WAITCNT_VMCNT | as a no-op | yes | yes |
| 0x19 | S_WAITCNT_EXPCNT | as a no-op | yes | yes |
| 0x1a | S_WAITCNT_LGKMCNT | as a no-op | yes | yes |

### SOP1

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x22 | S_RFE_B64 | **no** | **no** | **no** |

### SOPP

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x00 | S_NOP | as a no-op | yes | yes |
| 0x03 | S_WAKEUP | as a no-op | yes | yes |
| 0x0b | S_SETKILL | as a no-op | yes | yes |
| 0x0c | S_WAITCNT | as a no-op | yes | yes |
| 0x0d | S_SETHALT | as a no-op | yes | yes |
| 0x0e | S_SLEEP | as a no-op | yes | yes |
| 0x0f | S_SETPRIO | as a no-op | yes | yes |
| 0x10 | S_SENDMSG | as a no-op | yes | yes |
| 0x11 | S_SENDMSGHALT | yes | **no**: shader halted by SOPP op 0x11 | yes |
| 0x12 | S_TRAP | yes | **no**: shader halted by SOPP op 0x12 | yes |
| 0x13 | S_ICACHE_INV | as a no-op | yes | yes |
| 0x14 | S_INCPERFLEVEL | as a no-op | yes | yes |
| 0x15 | S_DECPERFLEVEL | as a no-op | yes | yes |
| 0x16 | S_TTRACEDATA | as a no-op | yes | yes |
| 0x17 | S_CBRANCH_CDBGSYS | as a no-op | yes | yes |
| 0x18 | S_CBRANCH_CDBGUSER | as a no-op | yes | yes |
| 0x19 | S_CBRANCH_CDBGSYS_OR_USER | as a no-op | yes | yes |
| 0x1a | S_CBRANCH_CDBGSYS_AND_USER | as a no-op | yes | yes |
| 0x20 | S_INST_PREFETCH | as a no-op | yes | yes |
| 0x21 | S_CLAUSE | as a no-op | yes | yes |
| 0x23 | S_WAITCNT_DEPCTR | as a no-op | yes | yes |
| 0x24 | S_ROUND_MODE | as a no-op | yes | yes |
| 0x25 | S_DENORM_MODE | as a no-op | yes | yes |
| 0x28 | S_TTRACEDATA_IMM | as a no-op | yes | yes |

### SMEM

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x1f | S_GL1_INV | as a no-op | yes | yes |
| 0x20 | S_DCACHE_INV | as a no-op | yes | yes |
| 0x26 | S_ATC_PROBE | as a no-op | yes | yes |
| 0x27 | S_ATC_PROBE_BUFFER | as a no-op | yes | yes |

### VOP1

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x00 | V_NOP | as a no-op | yes | yes |
| 0x1b | V_PIPEFLUSH | as a no-op | yes | yes |
| 0x41 | V_CLREXCP | as a no-op | yes | yes |

### VOP3

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x150 | V_MULLIT_F32 | **no** | **no** | **no** |
| 0x202 | V_INTERP_MOV_F32 | yes | yes | **no**: SPIR-V: v_interp_mov of a smooth attribute |
| 0x342 | V_INTERP_P1LL_F16 | yes | yes | **no**: SPIR-V: 16-bit interpolation |
| 0x343 | V_INTERP_P1LV_F16 | **no** | **no** | **no** |
| 0x35a | V_INTERP_P2_F16 | yes | yes | **no**: SPIR-V: 16-bit interpolation |
| 0x360 | V_READLANE_B32 | yes | yes | **no**: SPIR-V: non-scalar lane selector |
| 0x361 | V_WRITELANE_B32 | yes | yes | **no**: SPIR-V: non-scalar WRITELANE operand |

### VINTERP

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x02 | V_INTERP_MOV_F32 | yes | yes | **no**: SPIR-V: v_interp_mov of a smooth attribute |

### DS

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x0c | DS_MSKOR_B32 | **no** | **no** | **no** |
| 0x11 | DS_CMPST_F32 | **no** | **no** | **no** |
| 0x14 | DS_NOP | **no** | **no** | **no** |
| 0x15 | DS_ADD_F32 | **no** | **no** | **no** |
| 0x18 | DS_GWS_SEMA_RELEASE_ALL | **no** | **no** | **no** |
| 0x19 | DS_GWS_INIT | **no** | **no** | **no** |
| 0x1a | DS_GWS_SEMA_V | **no** | **no** | **no** |
| 0x1b | DS_GWS_SEMA_BR | **no** | **no** | **no** |
| 0x1c | DS_GWS_SEMA_P | **no** | **no** | **no** |
| 0x1d | DS_GWS_BARRIER | **no** | **no** | **no** |
| 0x2c | DS_MSKOR_RTN_B32 | **no** | **no** | **no** |
| 0x2e | DS_WRXCHG2_RTN_B32 | **no** | **no** | **no** |
| 0x2f | DS_WRXCHG2ST64_RTN_B32 | **no** | **no** | **no** |
| 0x31 | DS_CMPST_RTN_F32 | **no** | **no** | **no** |
| 0x32 | DS_MIN_RTN_F32 | **no** | **no** | **no** |
| 0x33 | DS_MAX_RTN_F32 | **no** | **no** | **no** |
| 0x34 | DS_WRAP_RTN_B32 | **no** | **no** | **no** |
| 0x35 | DS_SWIZZLE_B32 | **no** | **no** | **no** |
| 0x3d | DS_CONSUME | **no** | **no** | **no** |
| 0x3e | DS_APPEND | **no** | **no** | **no** |
| 0x3f | DS_ORDERED_COUNT | **no** | **no** | **no** |
| 0x40 | DS_ADD_U64 | **no** | **no** | **no** |
| 0x41 | DS_SUB_U64 | **no** | **no** | **no** |
| 0x42 | DS_RSUB_U64 | **no** | **no** | **no** |
| 0x43 | DS_INC_U64 | **no** | **no** | **no** |
| 0x44 | DS_DEC_U64 | **no** | **no** | **no** |
| 0x45 | DS_MIN_I64 | **no** | **no** | **no** |
| 0x46 | DS_MAX_I64 | **no** | **no** | **no** |
| 0x47 | DS_MIN_U64 | **no** | **no** | **no** |
| 0x48 | DS_MAX_U64 | **no** | **no** | **no** |
| 0x49 | DS_AND_B64 | **no** | **no** | **no** |
| 0x4a | DS_OR_B64 | **no** | **no** | **no** |
| 0x4b | DS_XOR_B64 | **no** | **no** | **no** |
| 0x4c | DS_MSKOR_B64 | **no** | **no** | **no** |
| 0x50 | DS_CMPST_B64 | **no** | **no** | **no** |
| 0x51 | DS_CMPST_F64 | **no** | **no** | **no** |
| 0x52 | DS_MIN_F64 | **no** | **no** | **no** |
| 0x53 | DS_MAX_F64 | **no** | **no** | **no** |
| 0x55 | DS_ADD_RTN_F32 | **no** | **no** | **no** |
| 0x60 | DS_ADD_RTN_U64 | **no** | **no** | **no** |
| 0x61 | DS_SUB_RTN_U64 | **no** | **no** | **no** |
| 0x62 | DS_RSUB_RTN_U64 | **no** | **no** | **no** |
| 0x63 | DS_INC_RTN_U64 | **no** | **no** | **no** |
| 0x64 | DS_DEC_RTN_U64 | **no** | **no** | **no** |
| 0x65 | DS_MIN_RTN_I64 | **no** | **no** | **no** |
| 0x66 | DS_MAX_RTN_I64 | **no** | **no** | **no** |
| 0x67 | DS_MIN_RTN_U64 | **no** | **no** | **no** |
| 0x68 | DS_MAX_RTN_U64 | **no** | **no** | **no** |
| 0x69 | DS_AND_RTN_B64 | **no** | **no** | **no** |
| 0x6a | DS_OR_RTN_B64 | **no** | **no** | **no** |
| 0x6b | DS_XOR_RTN_B64 | **no** | **no** | **no** |
| 0x6c | DS_MSKOR_RTN_B64 | **no** | **no** | **no** |
| 0x6d | DS_WRXCHG_RTN_B64 | **no** | **no** | **no** |
| 0x6e | DS_WRXCHG2_RTN_B64 | **no** | **no** | **no** |
| 0x6f | DS_WRXCHG2ST64_RTN_B64 | **no** | **no** | **no** |
| 0x70 | DS_CMPST_RTN_B64 | **no** | **no** | **no** |
| 0x71 | DS_CMPST_RTN_F64 | **no** | **no** | **no** |
| 0x72 | DS_MIN_RTN_F64 | **no** | **no** | **no** |
| 0x73 | DS_MAX_RTN_F64 | **no** | **no** | **no** |
| 0x7e | DS_CONDXCHG32_RTN_B64 | **no** | **no** | **no** |
| 0xa0 | DS_WRITE_B8_D16_HI | **no** | **no** | **no** |
| 0xa1 | DS_WRITE_B16_D16_HI | **no** | **no** | **no** |
| 0xa2 | DS_READ_U8_D16 | **no** | **no** | **no** |
| 0xa3 | DS_READ_U8_D16_HI | **no** | **no** | **no** |
| 0xa4 | DS_READ_I8_D16 | **no** | **no** | **no** |
| 0xa5 | DS_READ_I8_D16_HI | **no** | **no** | **no** |
| 0xa6 | DS_READ_U16_D16 | **no** | **no** | **no** |
| 0xa7 | DS_READ_U16_D16_HI | **no** | **no** | **no** |
| 0xb2 | DS_PERMUTE_B32 | **no** | **no** | **no** |
| 0xb3 | DS_BPERMUTE_B32 | **no** | **no** | **no** |

### MUBUF

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x26 | BUFFER_LOAD_FORMAT_D16_HI_X | **no** | **no** | **no** |
| 0x27 | BUFFER_STORE_FORMAT_D16_HI_X | **no** | **no** | **no** |
| 0x50 | BUFFER_ATOMIC_SWAP_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x51 | BUFFER_ATOMIC_CMPSWAP_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x52 | BUFFER_ATOMIC_ADD_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x53 | BUFFER_ATOMIC_SUB_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x55 | BUFFER_ATOMIC_SMIN_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x56 | BUFFER_ATOMIC_UMIN_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x57 | BUFFER_ATOMIC_SMAX_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x58 | BUFFER_ATOMIC_UMAX_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x59 | BUFFER_ATOMIC_AND_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5a | BUFFER_ATOMIC_OR_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5b | BUFFER_ATOMIC_XOR_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5c | BUFFER_ATOMIC_INC_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5d | BUFFER_ATOMIC_DEC_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5e | BUFFER_ATOMIC_FCMPSWAP_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5f | BUFFER_ATOMIC_FMIN_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x60 | BUFFER_ATOMIC_FMAX_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x71 | BUFFER_GL0_INV | as a no-op | yes | yes |
| 0x72 | BUFFER_GL1_INV | as a no-op | yes | yes |
| 0x80 | BUFFER_LOAD_FORMAT_D16_X | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x81 | BUFFER_LOAD_FORMAT_D16_XY | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x82 | BUFFER_LOAD_FORMAT_D16_XYZ | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x83 | BUFFER_LOAD_FORMAT_D16_XYZW | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x84 | BUFFER_STORE_FORMAT_D16_X | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x85 | BUFFER_STORE_FORMAT_D16_XY | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x86 | BUFFER_STORE_FORMAT_D16_XYZ | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |
| 0x87 | BUFFER_STORE_FORMAT_D16_XYZW | yes | yes | **no**: SPIR-V: 16-bit (D16) buffer format |

### MTBUF

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x08 | TBUFFER_LOAD_FORMAT_D16_X | **no** | **no** | **no** |
| 0x09 | TBUFFER_LOAD_FORMAT_D16_XY | **no** | **no** | **no** |
| 0x0a | TBUFFER_LOAD_FORMAT_D16_XYZ | **no** | **no** | **no** |
| 0x0b | TBUFFER_LOAD_FORMAT_D16_XYZW | **no** | **no** | **no** |
| 0x0c | TBUFFER_STORE_FORMAT_D16_X | **no** | **no** | **no** |
| 0x0d | TBUFFER_STORE_FORMAT_D16_XY | **no** | **no** | **no** |
| 0x0e | TBUFFER_STORE_FORMAT_D16_XYZ | **no** | **no** | **no** |
| 0x0f | TBUFFER_STORE_FORMAT_D16_XYZW | **no** | **no** | **no** |

### MIMG

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x02 | IMAGE_LOAD_PCK | **no** | **no** | **no** |
| 0x03 | IMAGE_LOAD_PCK_SGN | **no** | **no** | **no** |
| 0x04 | IMAGE_LOAD_MIP_PCK | **no** | **no** | **no** |
| 0x05 | IMAGE_LOAD_MIP_PCK_SGN | **no** | **no** | **no** |
| 0x09 | IMAGE_STORE_MIP | yes | yes | **no**: SPIR-V: image store other than 2D or layered from a vertex or compute shader |
| 0x0a | IMAGE_STORE_PCK | **no** | **no** | **no** |
| 0x0b | IMAGE_STORE_MIP_PCK | **no** | **no** | **no** |
| 0x0f | IMAGE_ATOMIC_SWAP | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x10 | IMAGE_ATOMIC_CMPSWAP | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x11 | IMAGE_ATOMIC_ADD | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x12 | IMAGE_ATOMIC_SUB | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x14 | IMAGE_ATOMIC_SMIN | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x15 | IMAGE_ATOMIC_UMIN | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x16 | IMAGE_ATOMIC_SMAX | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x17 | IMAGE_ATOMIC_UMAX | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x18 | IMAGE_ATOMIC_AND | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x19 | IMAGE_ATOMIC_OR | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x1a | IMAGE_ATOMIC_XOR | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x1b | IMAGE_ATOMIC_INC | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x1c | IMAGE_ATOMIC_DEC | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x1d | IMAGE_ATOMIC_FCMPSWAP | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x1e | IMAGE_ATOMIC_FMIN | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x1f | IMAGE_ATOMIC_FMAX | yes | yes | **no**: SPIR-V: image atomic: textures are bound read-only |
| 0x61 | IMAGE_GATHER4H | **no** | **no** | **no** |
| 0x80 | IMAGE_MSAA_LOAD | **no** | **no** | **no** |
| 0xe6 | IMAGE_BVH_INTERSECT_RAY | yes | yes | **no**: SPIR-V: ray intersection needs a compute shader and doubles |
| 0xe7 | IMAGE_BVH64_INTERSECT_RAY | yes | yes | **no**: SPIR-V: ray intersection needs a compute shader and doubles |

### FLAT

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x08 | FLAT_LOAD_UBYTE | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x09 | FLAT_LOAD_SBYTE | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x0a | FLAT_LOAD_USHORT | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x0b | FLAT_LOAD_SSHORT | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x18 | FLAT_STORE_BYTE | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x19 | FLAT_STORE_BYTE_D16_HI | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x1a | FLAT_STORE_SHORT | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x1b | FLAT_STORE_SHORT_D16_HI | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x20 | FLAT_LOAD_UBYTE_D16 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x21 | FLAT_LOAD_UBYTE_D16_HI | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x22 | FLAT_LOAD_SBYTE_D16 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x23 | FLAT_LOAD_SBYTE_D16_HI | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x24 | FLAT_LOAD_SHORT_D16 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x25 | FLAT_LOAD_SHORT_D16_HI | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x30 | FLAT_ATOMIC_SWAP | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x31 | FLAT_ATOMIC_CMPSWAP | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x32 | FLAT_ATOMIC_ADD | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x33 | FLAT_ATOMIC_SUB | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x35 | FLAT_ATOMIC_SMIN | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x36 | FLAT_ATOMIC_UMIN | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x37 | FLAT_ATOMIC_SMAX | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x38 | FLAT_ATOMIC_UMAX | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x39 | FLAT_ATOMIC_AND | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x3a | FLAT_ATOMIC_OR | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x3b | FLAT_ATOMIC_XOR | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x3c | FLAT_ATOMIC_INC | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x3d | FLAT_ATOMIC_DEC | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x3e | FLAT_ATOMIC_FCMPSWAP | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x3f | FLAT_ATOMIC_FMIN | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x40 | FLAT_ATOMIC_FMAX | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x50 | FLAT_ATOMIC_SWAP_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x51 | FLAT_ATOMIC_CMPSWAP_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x52 | FLAT_ATOMIC_ADD_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x53 | FLAT_ATOMIC_SUB_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x55 | FLAT_ATOMIC_SMIN_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x56 | FLAT_ATOMIC_UMIN_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x57 | FLAT_ATOMIC_SMAX_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x58 | FLAT_ATOMIC_UMAX_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x59 | FLAT_ATOMIC_AND_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x5a | FLAT_ATOMIC_OR_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x5b | FLAT_ATOMIC_XOR_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x5c | FLAT_ATOMIC_INC_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x5d | FLAT_ATOMIC_DEC_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x5e | FLAT_ATOMIC_FCMPSWAP_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x5f | FLAT_ATOMIC_FMIN_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x60 | FLAT_ATOMIC_FMAX_X2 | yes | yes | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |

### SCRATCH

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x08 | SCRATCH_LOAD_UBYTE | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x09 | SCRATCH_LOAD_SBYTE | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x0a | SCRATCH_LOAD_USHORT | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x0b | SCRATCH_LOAD_SSHORT | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x0c | SCRATCH_LOAD_DWORD | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x0d | SCRATCH_LOAD_DWORDX2 | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x0e | SCRATCH_LOAD_DWORDX4 | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x0f | SCRATCH_LOAD_DWORDX3 | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x18 | SCRATCH_STORE_BYTE | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x19 | SCRATCH_STORE_BYTE_D16_HI | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x1a | SCRATCH_STORE_SHORT | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x1b | SCRATCH_STORE_SHORT_D16_HI | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x1c | SCRATCH_STORE_DWORD | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x1d | SCRATCH_STORE_DWORDX2 | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x1e | SCRATCH_STORE_DWORDX4 | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x1f | SCRATCH_STORE_DWORDX3 | yes | **no**: unsupported scratch access 0x10000 through FLAT | yes |
| 0x20 | SCRATCH_LOAD_UBYTE_D16 | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x21 | SCRATCH_LOAD_UBYTE_D16_HI | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x22 | SCRATCH_LOAD_SBYTE_D16 | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x23 | SCRATCH_LOAD_SBYTE_D16_HI | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x24 | SCRATCH_LOAD_SHORT_D16 | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |
| 0x25 | SCRATCH_LOAD_SHORT_D16_HI | yes | **no**: unsupported scratch access 0x10000 through FLAT | **no**: SPIR-V: FLAT atomic or byte access through a VGPR address |

### GLOBAL

| op | name | decoded | CPU | Vulkan |
|---|---|---|---|---|
| 0x16 | GLOBAL_LOAD_DWORD_ADDTID | yes | yes | **no**: SPIR-V: thread-indexed global access (lane id) |
| 0x17 | GLOBAL_STORE_DWORD_ADDTID | yes | yes | **no**: SPIR-V: thread-indexed global access (lane id) |
| 0x50 | GLOBAL_ATOMIC_SWAP_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x51 | GLOBAL_ATOMIC_CMPSWAP_ | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x52 | GLOBAL_ATOMIC_ADD_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x53 | GLOBAL_ATOMIC_SUB_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x55 | GLOBAL_ATOMIC_SMIN_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x56 | GLOBAL_ATOMIC_UMIN_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x57 | GLOBAL_ATOMIC_SMAX_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x58 | GLOBAL_ATOMIC_UMAX_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x59 | GLOBAL_ATOMIC_AND_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5a | GLOBAL_ATOMIC_OR_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5b | GLOBAL_ATOMIC_XOR_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5c | GLOBAL_ATOMIC_INC_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5d | GLOBAL_ATOMIC_DEC_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5e | GLOBAL_ATOMIC_FCMPSWAP_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x5f | GLOBAL_ATOMIC_FMIN_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
| 0x60 | GLOBAL_ATOMIC_FMAX_X2 | yes | yes | **no**: SPIR-V: 64-bit memory atomic |
<!-- generated: end -->

## What the translator alone does not show

Read from the code; not computed by the test.

**Typed buffer views (MUBUF `*_format_*` and MTBUF / tbuffer)**

* CPU (`exec_buffer`): loads and stores of 1 to 4 components in every unified
  format `rdna_format_from_unified` knows; the MTBUF format overrides the V#'s.
  D16 for MUBUF; MTBUF D16 (opcodes 8-15) is not decoded.
* Vulkan (`lower_typed`, `lower_typed_rw`): loads in any stage, stores in compute
  only; no `offen`; `soffset` only null or 0 in compute, or a user SGPR in a
  graphics stage. D16 is refused. The host converts the records in
  `gpu_vulkan.c`.

**Block-compressed formats (sampled images)**

* CPU: BC1 to BC5 are decoded texel by texel (`gpu_surface.c`, `bc_decode`).
  BC6H and BC7 are not: a load or sample of one faults the draw or dispatch.
* Vulkan (`gpu_vulkan.c`): BC1 to BC7 are uploaded natively when the host has
  `textureCompressionBC`; a view with a base level above 0 is refused.
* The GFX10 format numbers for BC (169-182) have not been checked against a
  guest descriptor (comment in `gpu_surface.c`).

**Vulkan image views** (`gpu_vulkan.c`)

* The host uploads single-level 3D textures and 2D array views including
  cube faces. The volume size limit is 256 per axis. The array limit is
  256 visible layers. BC, DCC metadata, null descriptors and mip chains
  on these layered paths still fall back. The cache distinguishes a 2D
  singleton from a 3D singleton and rechecks every slice after invalidation.
* R32_UINT fetches and supported gathers use integer image slots in compute.
  Other integer textures, unnormalised coordinates, mirror-once, half-border
  and register border colours still have restrictions.

**Not modelled by the CPU**: anisotropic filtering, `Z_FILTER`, filtering across
cube faces.

**64-bit floats, control flow and global memory on Vulkan**

* f64 arithmetic, rounding, conversion, square root and division are computed
  with integer instructions, to the interpreter's bits; the host needs no
  `shaderFloat64`. A shader full of them is slow.
* `s_setpc_b64`, `s_swappc_b64` and `s_call_b64` are computed jumps, in compute
  shaders only. The target must be the start of a block the translator knows (a
  branch or call target, or the instruction after a jump); any other one sets the
  status word and the dispatch runs in software.
* A global access must name a pointer the translator can follow (the SADDR
  form), and stays within 64 KiB of it: beyond that the dispatch runs in
  software. The host's message for any status is "loop exceeded".

**Where the results can differ from the console's**

* `v_div_scale_f32/f64` never rescales and leaves VCC clear, on both backends. A
  division whose divisor's reciprocal overflows (a denormal divisor) gives NaN.
* The host GPU may flush f32 denormals in float instructions; the interpreter
  keeps them. f16 and f64 are exact on both.

**Wave operations on Vulkan** (task 34221b75)

* Eligible compute programs with complete wave64s maintain both halves of
  EXEC and VCC. Forward-only multi-wave groups can use `v_readlane`,
  PERMLANE16, PERMLANEX16 and DPP16 MOV controls b1, 4e, 128 and 164.
  Workgroup barriers sit outside the program-counter checks so all waves
  rendezvous even when branches differ. Compare and carry ballots have
  separate scratch words per guest wave and instruction.
* The general graphics path still models individual lanes. DPP8,
  `v_writelane`, `v_readfirstlane` in compute and `global_*_addtid` need more
  work. The compute path refuses unsupported lane forms, including MBCNT.

**Left out: needs the host** (`gpu_vulkan.c`, `gpu_vk_*.c`)

* FLAT and GLOBAL through a 64-bit VGPR address; 64-bit memory atomics;
  `v_interp_mov` p10/p20 and `v_interp_p1ll/p2_f16` of a smooth attribute;
  image atomics and the other image forms under "Forms".

**Left out: not confirmed against the ISA manual**, so still refused

* `v_mul_lit_f32`, `v_interp_p1lv_f16`, `s_rfe_b64`, and VOP3P dot products
  with other than the default modifiers.
* The carry `v_mad_i64_i32` writes is 0 on both backends; the carry of
  `v_mad_u64_u32` is that of the unsigned 64-bit addition.

## Opcodes in the manual

SOP2: 0=S_ADD_U32, 1=S_SUB_U32, 2=S_ADD_I32, 3=S_SUB_I32, 4=S_ADDC_U32, 5=S_SUBB_U32, 6=S_MIN_I32,
7=S_MIN_U32, 8=S_MAX_I32, 9=S_MAX_U32, 10=S_CSELECT_B32, 11=S_CSELECT_B64, 14=S_AND_B32,
15=S_AND_B64, 16=S_OR_B32, 17=S_OR_B64, 18=S_XOR_B32, 19=S_XOR_B64, 20=S_ANDN2_B32, 21=S_ANDN2_B64,
22=S_ORN2_B32, 23=S_ORN2_B64, 24=S_NAND_B32, 25=S_NAND_B64, 26=S_NOR_B32, 27=S_NOR_B64,
28=S_XNOR_B32, 29=S_XNOR_B64, 30=S_LSHL_B32, 31=S_LSHL_B64, 32=S_LSHR_B32, 33=S_LSHR_B64,
34=S_ASHR_I32, 35=S_ASHR_I64, 36=S_BFM_B32, 37=S_BFM_B64, 38=S_MUL_I32, 39=S_BFE_U32, 40=S_BFE_I32,
41=S_BFE_U64, 42=S_BFE_I64, 44=S_ABSDIFF_I32, 46=S_LSHL1_ADD_U32, 47=S_LSHL2_ADD_U32,
48=S_LSHL3_ADD_U32, 49=S_LSHL4_ADD_U32, 50=S_PACK_LL_B32_B16, 51=S_PACK_LH_B32_B16,
52=S_PACK_HH_B32_B16, 53=S_MUL_HI_U32, 54=S_MUL_HI_I32

SOPK: 0=S_MOVK_I32, 1=S_VERSION, 2=S_CMOVK_I32, 3=S_CMPK_EQ_I32, 4=S_CMPK_LG_I32, 5=S_CMPK_GT_I32,
6=S_CMPK_GE_I32, 7=S_CMPK_LT_I32, 8=S_CMPK_LE_I32, 9=S_CMPK_EQ_U32, 10=S_CMPK_LG_U32,
11=S_CMPK_GT_U32, 12=S_CMPK_GE_U32, 13=S_CMPK_LT_U32, 14=S_CMPK_LE_U32, 15=S_ADDK_I32,
16=S_MULK_I32, 18=S_GETREG_B32, 19=S_SETREG_B32, 21=S_SETREG_IMM32_B32, 22=S_CALL_B64,
23=S_WAITCNT_VSCNT, 24=S_WAITCNT_VMCNT, 25=S_WAITCNT_EXPCNT, 26=S_WAITCNT_LGKMCNT,
27=S_SUBVECTOR_LOOP_BEGIN, 28=S_SUBVECTOR_LOOP_END

SOP1: 3=S_MOV_B32, 4=S_MOV_B64, 5=S_CMOV_B32, 6=S_CMOV_B64, 7=S_NOT_B32, 8=S_NOT_B64, 9=S_WQM_B32,
10=S_WQM_B64, 11=S_BREV_B32, 12=S_BREV_B64, 13=S_BCNT0_I32_B32, 14=S_BCNT0_I32_B64,
15=S_BCNT1_I32_B32, 16=S_BCNT1_I32_B64, 17=S_FF0_I32_B32, 18=S_FF0_I32_B64, 19=S_FF1_I32_B32,
20=S_FF1_I32_B64, 21=S_FLBIT_I32_B32, 22=S_FLBIT_I32_B64, 23=S_FLBIT_I32, 24=S_FLBIT_I32_I64,
25=S_SEXT_I32_I8, 26=S_SEXT_I32_I16, 27=S_BITSET0_B32, 28=S_BITSET0_B64, 29=S_BITSET1_B32,
30=S_BITSET1_B64, 31=S_GETPC_B64, 32=S_SETPC_B64, 33=S_SWAPPC_B64, 34=S_RFE_B64,
36=S_AND_SAVEEXEC_B64, 37=S_OR_SAVEEXEC_B64, 38=S_XOR_SAVEEXEC_B64, 39=S_ANDN2_SAVEEXEC_B64,
40=S_ORN2_SAVEEXEC_B64, 41=S_NAND_SAVEEXEC_B64, 42=S_NOR_SAVEEXEC_B64, 43=S_XNOR_SAVEEXEC_B64,
44=S_QUADMASK_B32, 45=S_QUADMASK_B64, 46=S_MOVRELS_B32, 47=S_MOVRELS_B64, 48=S_MOVRELD_B32,
49=S_MOVRELD_B64, 52=S_ABS_I32, 55=S_ANDN1_SAVEEXEC_B64, 56=S_ORN1_SAVEEXEC_B64,
57=S_ANDN1_WREXEC_B64, 58=S_ANDN2_WREXEC_B64, 59=S_BITREPLICATE_B64_B32, 60=S_AND_SAVEEXEC_B32,
61=S_OR_SAVEEXEC_B32, 62=S_XOR_SAVEEXEC_B32, 63=S_ANDN2_SAVEEXEC_B32, 64=S_ORN2_SAVEEXEC_B32,
65=S_NAND_SAVEEXEC_B32, 66=S_NOR_SAVEEXEC_B32, 67=S_XNOR_SAVEEXEC_B32, 68=S_ANDN1_SAVEEXEC_B32,
69=S_ORN1_SAVEEXEC_B32, 70=S_ANDN1_WREXEC_B32, 71=S_ANDN2_WREXEC_B32, 73=S_MOVRELSD_2_B32

SOPC: 0=S_CMP_EQ_I32, 1=S_CMP_LG_I32, 2=S_CMP_GT_I32, 3=S_CMP_GE_I32, 4=S_CMP_LT_I32,
5=S_CMP_LE_I32, 6=S_CMP_EQ_U32, 7=S_CMP_LG_U32, 8=S_CMP_GT_U32, 9=S_CMP_GE_U32, 10=S_CMP_LT_U32,
11=S_CMP_LE_U32, 12=S_BITCMP0_B32, 13=S_BITCMP1_B32, 14=S_BITCMP0_B64, 15=S_BITCMP1_B64,
18=S_CMP_EQ_U64, 19=S_CMP_LG_U64

SOPP: 0=S_NOP, 1=S_ENDPGM, 2=S_BRANCH, 3=S_WAKEUP, 4=S_CBRANCH_SCC0, 5=S_CBRANCH_SCC1,
6=S_CBRANCH_VCCZ, 7=S_CBRANCH_VCCNZ, 8=S_CBRANCH_EXECZ, 9=S_CBRANCH_EXECNZ, 10=S_BARRIER,
11=S_SETKILL, 12=S_WAITCNT, 13=S_SETHALT, 14=S_SLEEP, 15=S_SETPRIO, 16=S_SENDMSG, 17=S_SENDMSGHALT,
18=S_TRAP, 19=S_ICACHE_INV, 20=S_INCPERFLEVEL, 21=S_DECPERFLEVEL, 22=S_TTRACEDATA,
23=S_CBRANCH_CDBGSYS, 24=S_CBRANCH_CDBGUSER, 25=S_CBRANCH_CDBGSYS_OR_USER,
26=S_CBRANCH_CDBGSYS_AND_USER, 27=S_ENDPGM_SAVED, 30=S_ENDPGM_ORDERED_PS_DONE, 31=S_CODE_END,
32=S_INST_PREFETCH, 33=S_CLAUSE, 35=S_WAITCNT_DEPCTR, 36=S_ROUND_MODE, 37=S_DENORM_MODE,
40=S_TTRACEDATA_IMM

SMEM: 0=S_LOAD_DWORD, 1=S_LOAD_DWORDX2, 2=S_LOAD_DWORDX4, 3=S_LOAD_DWORDX8, 4=S_LOAD_DWORDX16,
8=S_BUFFER_LOAD_DWORD, 9=S_BUFFER_LOAD_DWORDX2, 10=S_BUFFER_LOAD_DWORDX4, 11=S_BUFFER_LOAD_DWORDX8,
12=S_BUFFER_LOAD_DWORDX16, 31=S_GL1_INV, 32=S_DCACHE_INV, 36=S_MEMTIME, 37=S_MEMREALTIME,
38=S_ATC_PROBE, 39=S_ATC_PROBE_BUFFER

VOP2: 1=V_CNDMASK_B32, 2=V_DOT2C_F32_F16, 3=V_ADD_F32, 4=V_SUB_F32, 5=V_SUBREV_F32,
6=V_FMAC_LEGACY_F32, 7=V_MUL_LEGACY_F32, 8=V_MUL_F32, 9=V_MUL_I32_I24, 10=V_MUL_HI_I32_I24,
11=V_MUL_U32_U24, 12=V_MUL_HI_U32_U24, 13=V_DOT4C_I32_I8, 15=V_MIN_F32, 16=V_MAX_F32, 17=V_MIN_I32,
18=V_MAX_I32, 19=V_MIN_U32, 20=V_MAX_U32, 22=V_LSHRREV_B32, 24=V_ASHRREV_I32, 26=V_LSHLREV_B32,
27=V_AND_B32, 28=V_OR_B32, 29=V_XOR_B32, 30=V_XNOR_B32, 37=V_ADD_NC_U32, 38=V_SUB_NC_U32,
39=V_SUBREV_NC_U32, 40=V_ADD_CO_CI_U32, 41=V_SUB_CO_CI_U32, 42=V_SUBREV_CO_CI_U32, 43=V_FMAC_F32,
44=V_FMAMK_F32, 45=V_FMAAK_F32, 47=V_CVT_PKRTZ_F16_F32, 50=V_ADD_F16, 51=V_SUB_F16, 52=V_SUBREV_F16,
53=V_MUL_F16, 54=V_FMAC_F16, 55=V_FMAMK_F16, 56=V_FMAAK_F16, 57=V_MAX_F16, 58=V_MIN_F16,
59=V_LDEXP_F16, 60=V_PK_FMAC_F16

VOP1: 0=V_NOP, 1=V_MOV_B32, 2=V_READFIRSTLANE_B32, 3=V_CVT_I32_F64, 4=V_CVT_F64_I32,
5=V_CVT_F32_I32, 6=V_CVT_F32_U32, 7=V_CVT_U32_F32, 8=V_CVT_I32_F32, 10=V_CVT_F16_F32,
11=V_CVT_F32_F16, 12=V_CVT_RPI_I32_F32, 13=V_CVT_FLR_I32_F32, 14=V_CVT_OFF_F32_I4, 15=V_CVT_F32_F64,
16=V_CVT_F64_F32, 17=V_CVT_F32_UBYTE0, 18=V_CVT_F32_UBYTE1, 19=V_CVT_F32_UBYTE2,
20=V_CVT_F32_UBYTE3, 21=V_CVT_U32_F64, 22=V_CVT_F64_U32, 23=V_TRUNC_F64, 24=V_CEIL_F64,
25=V_RNDNE_F64, 26=V_FLOOR_F64, 27=V_PIPEFLUSH, 32=V_FRACT_F32, 33=V_TRUNC_F32, 34=V_CEIL_F32,
35=V_RNDNE_F32, 36=V_FLOOR_F32, 37=V_EXP_F32, 39=V_LOG_F32, 42=V_RCP_F32, 43=V_RCP_IFLAG_F32,
46=V_RSQ_F32, 47=V_RCP_F64, 49=V_RSQ_F64, 51=V_SQRT_F32, 52=V_SQRT_F64, 53=V_SIN_F32, 54=V_COS_F32,
55=V_NOT_B32, 56=V_BFREV_B32, 57=V_FFBH_U32, 58=V_FFBL_B32, 59=V_FFBH_I32, 60=V_FREXP_EXP_I32_F64,
61=V_FREXP_MANT_F64, 62=V_FRACT_F64, 63=V_FREXP_EXP_I32_F32, 64=V_FREXP_MANT_F32, 65=V_CLREXCP,
66=V_MOVRELD_B32, 67=V_MOVRELS_B32, 68=V_MOVRELSD_B32, 72=V_MOVRELSD_2_B32, 80=V_CVT_F16_U16,
81=V_CVT_F16_I16, 82=V_CVT_U16_F16, 83=V_CVT_I16_F16, 84=V_RCP_F16, 85=V_SQRT_F16, 86=V_RSQ_F16,
87=V_LOG_F16, 88=V_EXP_F16, 89=V_FREXP_MANT_F16, 90=V_FREXP_EXP_I16_F16, 91=V_FLOOR_F16,
92=V_CEIL_F16, 93=V_TRUNC_F16, 94=V_RNDNE_F16, 95=V_FRACT_F16, 96=V_SIN_F16, 97=V_COS_F16,
98=V_SAT_PK_U8_I16, 99=V_CVT_NORM_I16_F16, 100=V_CVT_NORM_U16_F16, 101=V_SWAP_B32, 104=V_SWAPREL_B32

VOPC: 0=V_CMP_F_F32, 1=V_CMP_LT_F32, 2=V_CMP_EQ_F32, 3=V_CMP_LE_F32, 4=V_CMP_GT_F32, 5=V_CMP_LG_F32,
6=V_CMP_GE_F32, 7=V_CMP_O_F32, 8=V_CMP_U_F32, 9=V_CMP_NGE_F32, 10=V_CMP_NLG_F32, 11=V_CMP_NGT_F32,
12=V_CMP_NLE_F32, 13=V_CMP_NEQ_F32, 14=V_CMP_NLT_F32, 15=V_CMP_TRU_F32, 16=V_CMPX_F_F32,
17=V_CMPX_LT_F32, 18=V_CMPX_EQ_F32, 19=V_CMPX_LE_F32, 20=V_CMPX_GT_F32, 21=V_CMPX_LG_F32,
22=V_CMPX_GE_F32, 23=V_CMPX_O_F32, 24=V_CMPX_U_F32, 25=V_CMPX_NGE_F32, 26=V_CMPX_NLG_F32,
27=V_CMPX_NGT_F32, 28=V_CMPX_NLE_F32, 29=V_CMPX_NEQ_F32, 30=V_CMPX_NLT_F32, 31=V_CMPX_TRU_F32,
32=V_CMP_F_F64, 33=V_CMP_LT_F64, 34=V_CMP_EQ_F64, 35=V_CMP_LE_F64, 36=V_CMP_GT_F64, 37=V_CMP_LG_F64,
38=V_CMP_GE_F64, 39=V_CMP_O_F64, 40=V_CMP_U_F64, 41=V_CMP_NGE_F64, 42=V_CMP_NLG_F64,
43=V_CMP_NGT_F64, 44=V_CMP_NLE_F64, 45=V_CMP_NEQ_F64, 46=V_CMP_NLT_F64, 47=V_CMP_TRU_F64,
48=V_CMPX_F_F64, 49=V_CMPX_LT_F64, 50=V_CMPX_EQ_F64, 51=V_CMPX_LE_F64, 52=V_CMPX_GT_F64,
53=V_CMPX_LG_F64, 54=V_CMPX_GE_F64, 55=V_CMPX_O_F64, 56=V_CMPX_U_F64, 57=V_CMPX_NGE_F64,
58=V_CMPX_NLG_F64, 59=V_CMPX_NGT_F64, 60=V_CMPX_NLE_F64, 61=V_CMPX_NEQ_F64, 62=V_CMPX_NLT_F64,
63=V_CMPX_TRU_F64, 128=V_CMP_F_I32, 129=V_CMP_LT_I32, 130=V_CMP_EQ_I32, 131=V_CMP_LE_I32,
132=V_CMP_GT_I32, 133=V_CMP_NE_I32, 134=V_CMP_GE_I32, 135=V_CMP_T_I32, 136=V_CMP_CLASS_F32,
137=V_CMP_LT_I16, 138=V_CMP_EQ_I16, 139=V_CMP_LE_I16, 140=V_CMP_GT_I16, 141=V_CMP_NE_I16,
142=V_CMP_GE_I16, 143=V_CMP_CLASS_F16, 144=V_CMPX_F_I32, 145=V_CMPX_LT_I32, 146=V_CMPX_EQ_I32,
147=V_CMPX_LE_I32, 148=V_CMPX_GT_I32, 149=V_CMPX_NE_I32, 150=V_CMPX_GE_I32, 151=V_CMPX_T_I32,
152=V_CMPX_CLASS_F32, 153=V_CMPX_LT_I16, 154=V_CMPX_EQ_I16, 155=V_CMPX_LE_I16, 156=V_CMPX_GT_I16,
157=V_CMPX_NE_I16, 158=V_CMPX_GE_I16, 159=V_CMPX_CLASS_F16, 160=V_CMP_F_I64, 161=V_CMP_LT_I64,
162=V_CMP_EQ_I64, 163=V_CMP_LE_I64, 164=V_CMP_GT_I64, 165=V_CMP_NE_I64, 166=V_CMP_GE_I64,
167=V_CMP_T_I64, 168=V_CMP_CLASS_F64, 169=V_CMP_LT_U16, 170=V_CMP_EQ_U16, 171=V_CMP_LE_U16,
172=V_CMP_GT_U16, 173=V_CMP_NE_U16, 174=V_CMP_GE_U16, 176=V_CMPX_F_I64, 177=V_CMPX_LT_I64,
178=V_CMPX_EQ_I64, 179=V_CMPX_LE_I64, 180=V_CMPX_GT_I64, 181=V_CMPX_NE_I64, 182=V_CMPX_GE_I64,
183=V_CMPX_T_I64, 184=V_CMPX_CLASS_F64, 185=V_CMPX_LT_U16, 186=V_CMPX_EQ_U16, 187=V_CMPX_LE_U16,
188=V_CMPX_GT_U16, 189=V_CMPX_NE_U16, 190=V_CMPX_GE_U16, 192=V_CMP_F_U32, 193=V_CMP_LT_U32,
194=V_CMP_EQ_U32, 195=V_CMP_LE_U32, 196=V_CMP_GT_U32, 197=V_CMP_NE_U32, 198=V_CMP_GE_U32,
199=V_CMP_T_U32, 200=V_CMP_F_F16, 201=V_CMP_LT_F16, 202=V_CMP_EQ_F16, 203=V_CMP_LE_F16,
204=V_CMP_GT_F16, 205=V_CMP_LG_F16, 206=V_CMP_GE_F16, 207=V_CMP_O_F16, 208=V_CMPX_F_U32,
209=V_CMPX_LT_U32, 210=V_CMPX_EQ_U32, 211=V_CMPX_LE_U32, 212=V_CMPX_GT_U32, 213=V_CMPX_NE_U32,
214=V_CMPX_GE_U32, 215=V_CMPX_T_U32, 216=V_CMPX_F_F16, 217=V_CMPX_LT_F16, 218=V_CMPX_EQ_F16,
219=V_CMPX_LE_F16, 220=V_CMPX_GT_F16, 221=V_CMPX_LG_F16, 222=V_CMPX_GE_F16, 223=V_CMPX_O_F16,
224=V_CMP_F_U64, 225=V_CMP_LT_U64, 226=V_CMP_EQ_U64, 227=V_CMP_LE_U64, 228=V_CMP_GT_U64,
229=V_CMP_NE_U64, 230=V_CMP_GE_U64, 231=V_CMP_T_U64, 232=V_CMP_U_F16, 233=V_CMP_NGE_F16,
234=V_CMP_NLG_F16, 235=V_CMP_NGT_F16, 236=V_CMP_NLE_F16, 237=V_CMP_NEQ_F16, 238=V_CMP_NLT_F16,
239=V_CMP_TRU_F16, 240=V_CMPX_F_U64, 241=V_CMPX_LT_U64, 242=V_CMPX_EQ_U64, 243=V_CMPX_LE_U64,
244=V_CMPX_GT_U64, 245=V_CMPX_NE_U64, 246=V_CMPX_GE_U64, 247=V_CMPX_T_U64, 248=V_CMPX_U_F16,
249=V_CMPX_NGE_F16, 250=V_CMPX_NLG_F16, 251=V_CMPX_NGT_F16, 252=V_CMPX_NLE_F16, 253=V_CMPX_NEQ_F16,
254=V_CMPX_NLT_F16, 255=V_CMPX_TRU_F16

VOP3: 320=V_FMA_LEGACY_F32, 322=V_MAD_I32_I24, 323=V_MAD_U32_U24, 324=V_CUBEID_F32,
325=V_CUBESC_F32, 326=V_CUBETC_F32, 327=V_CUBEMA_F32, 328=V_BFE_U32, 329=V_BFE_I32, 330=V_BFI_B32,
331=V_FMA_F32, 332=V_FMA_F64, 333=V_LERP_U8, 334=V_ALIGNBIT_B32, 335=V_ALIGNBYTE_B32,
336=V_MULLIT_F32, 337=V_MIN3_F32, 338=V_MIN3_I32, 339=V_MIN3_U32, 340=V_MAX3_F32, 341=V_MAX3_I32,
342=V_MAX3_U32, 343=V_MED3_F32, 344=V_MED3_I32, 345=V_MED3_U32, 346=V_SAD_U8, 347=V_SAD_HI_U8,
348=V_SAD_U16, 349=V_SAD_U32, 350=V_CVT_PK_U8_F32, 351=V_DIV_FIXUP_F32, 352=V_DIV_FIXUP_F64,
356=V_ADD_F64, 357=V_MUL_F64, 358=V_MIN_F64, 359=V_MAX_F64, 360=V_LDEXP_F64, 361=V_MUL_LO_U32,
362=V_MUL_HI_U32, 364=V_MUL_HI_I32, 365=V_DIV_SCALE_F32, 366=V_DIV_SCALE_F64, 367=V_DIV_FMAS_F32,
368=V_DIV_FMAS_F64, 369=V_MSAD_U8, 370=V_QSAD_PK_U16_U8, 371=V_MQSAD_PK_U16_U8,
372=V_TRIG_PREOP_F64, 373=V_MQSAD_U32_U8, 374=V_MAD_U64_U32, 375=V_MAD_I64_I32, 376=V_XOR3_B32,
512=V_INTERP_P1_F32, 513=V_INTERP_P2_F32, 514=V_INTERP_MOV_F32, 767=V_LSHLREV_B64,
768=V_LSHRREV_B64, 769=V_ASHRREV_I64, 771=V_ADD_NC_U16, 772=V_SUB_NC_U16, 773=V_MUL_LO_U16,
775=V_LSHRREV_B16, 776=V_ASHRREV_I16, 777=V_MAX_U16, 778=V_MAX_I16, 779=V_MIN_U16, 780=V_MIN_I16,
781=V_ADD_NC_I16, 782=V_SUB_NC_I16, 783=V_ADD_CO_U32, 784=V_SUB_CO_U32, 785=V_PACK_B32_F16,
786=V_CVT_PKNORM_I16_F16, 787=V_CVT_PKNORM_U16_F16, 788=V_LSHLREV_B16, 793=V_SUBREV_CO_U32,
832=V_MAD_U16, 834=V_INTERP_P1LL_F16, 835=V_INTERP_P1LV_F16, 836=V_PERM_B32, 837=V_XAD_U32,
838=V_LSHL_ADD_U32, 839=V_ADD_LSHL_U32, 843=V_FMA_F16, 849=V_MIN3_F16, 850=V_MIN3_I16,
851=V_MIN3_U16, 852=V_MAX3_F16, 853=V_MAX3_I16, 854=V_MAX3_U16, 855=V_MED3_F16, 856=V_MED3_I16,
857=V_MED3_U16, 858=V_INTERP_P2_F16, 862=V_MAD_I16, 863=V_DIV_FIXUP_F16, 864=V_READLANE_B32,
865=V_WRITELANE_B32, 866=V_LDEXP_F32, 867=V_BFM_B32, 868=V_BCNT_U32_B32, 869=V_MBCNT_LO_U32_B32,
870=V_MBCNT_HI_U32_B32, 872=V_CVT_PKNORM_I16_F32, 873=V_CVT_PKNORM_U16_F32, 874=V_CVT_PK_U16_U32,
875=V_CVT_PK_I16_I32, 877=V_ADD3_U32, 879=V_LSHL_OR_B32, 881=V_AND_OR_B32, 882=V_OR3_B32,
883=V_MAD_U32_U16, 885=V_MAD_I32_I16, 886=V_SUB_NC_I32, 887=V_PERMLANE16_B32, 888=V_PERMLANEX16_B32,
895=V_ADD_NC_I32

VOP3P: 0=V_PK_MAD_I16, 1=V_PK_MUL_LO_U16, 2=V_PK_ADD_I16, 3=V_PK_SUB_I16, 4=V_PK_LSHLREV_B16,
5=V_PK_LSHRREV_B16, 6=V_PK_ASHRREV_I16, 7=V_PK_MAX_I16, 8=V_PK_MIN_I16, 9=V_PK_MAD_U16,
10=V_PK_ADD_U16, 11=V_PK_SUB_U16, 12=V_PK_MAX_U16, 13=V_PK_MIN_U16, 14=V_PK_FMA_F16,
15=V_PK_ADD_F16, 16=V_PK_MUL_F16, 17=V_PK_MIN_F16, 18=V_PK_MAX_F16, 19=V_DOT2_F32_F16,
20=V_DOT2_I32_I16, 21=V_DOT2_U32_U16, 22=V_DOT4_I32_I8, 23=V_DOT4_U32_U8, 24=V_DOT8_I32_I4,
25=V_DOT8_U32_U4, 32=V_FMA_MIX_F32, 33=V_FMA_MIXLO_F16, 34=V_FMA_MIXHI_F16

VINTERP: 0=V_INTERP_P1_F32, 1=V_INTERP_P2_F32, 2=V_INTERP_MOV_F32

DS: 0=DS_ADD_U32, 1=DS_SUB_U32, 2=DS_RSUB_U32, 3=DS_INC_U32, 4=DS_DEC_U32, 5=DS_MIN_I32,
6=DS_MAX_I32, 7=DS_MIN_U32, 8=DS_MAX_U32, 9=DS_AND_B32, 10=DS_OR_B32, 11=DS_XOR_B32,
12=DS_MSKOR_B32, 13=DS_WRITE_B32, 14=DS_WRITE2_B32, 15=DS_WRITE2ST64_B32, 16=DS_CMPST_B32,
17=DS_CMPST_F32, 18=DS_MIN_F32, 19=DS_MAX_F32, 20=DS_NOP, 21=DS_ADD_F32, 24=DS_GWS_SEMA_RELEASE_ALL,
25=DS_GWS_INIT, 26=DS_GWS_SEMA_V, 27=DS_GWS_SEMA_BR, 28=DS_GWS_SEMA_P, 29=DS_GWS_BARRIER,
30=DS_WRITE_B8, 31=DS_WRITE_B16, 32=DS_ADD_RTN_U32, 33=DS_SUB_RTN_U32, 34=DS_RSUB_RTN_U32,
35=DS_INC_RTN_U32, 36=DS_DEC_RTN_U32, 37=DS_MIN_RTN_I32, 38=DS_MAX_RTN_I32, 39=DS_MIN_RTN_U32,
40=DS_MAX_RTN_U32, 41=DS_AND_RTN_B32, 42=DS_OR_RTN_B32, 43=DS_XOR_RTN_B32, 44=DS_MSKOR_RTN_B32,
45=DS_WRXCHG_RTN_B32, 46=DS_WRXCHG2_RTN_B32, 47=DS_WRXCHG2ST64_RTN_B32, 48=DS_CMPST_RTN_B32,
49=DS_CMPST_RTN_F32, 50=DS_MIN_RTN_F32, 51=DS_MAX_RTN_F32, 52=DS_WRAP_RTN_B32, 53=DS_SWIZZLE_B32,
54=DS_READ_B32, 55=DS_READ2_B32, 56=DS_READ2ST64_B32, 57=DS_READ_I8, 58=DS_READ_U8, 59=DS_READ_I16,
60=DS_READ_U16, 61=DS_CONSUME, 62=DS_APPEND, 63=DS_ORDERED_COUNT, 64=DS_ADD_U64, 65=DS_SUB_U64,
66=DS_RSUB_U64, 67=DS_INC_U64, 68=DS_DEC_U64, 69=DS_MIN_I64, 70=DS_MAX_I64, 71=DS_MIN_U64,
72=DS_MAX_U64, 73=DS_AND_B64, 74=DS_OR_B64, 75=DS_XOR_B64, 76=DS_MSKOR_B64, 77=DS_WRITE_B64,
78=DS_WRITE2_B64, 79=DS_WRITE2ST64_B64, 80=DS_CMPST_B64, 81=DS_CMPST_F64, 82=DS_MIN_F64,
83=DS_MAX_F64, 85=DS_ADD_RTN_F32, 96=DS_ADD_RTN_U64, 97=DS_SUB_RTN_U64, 98=DS_RSUB_RTN_U64,
99=DS_INC_RTN_U64, 100=DS_DEC_RTN_U64, 101=DS_MIN_RTN_I64, 102=DS_MAX_RTN_I64, 103=DS_MIN_RTN_U64,
104=DS_MAX_RTN_U64, 105=DS_AND_RTN_B64, 106=DS_OR_RTN_B64, 107=DS_XOR_RTN_B64, 108=DS_MSKOR_RTN_B64,
109=DS_WRXCHG_RTN_B64, 110=DS_WRXCHG2_RTN_B64, 111=DS_WRXCHG2ST64_RTN_B64, 112=DS_CMPST_RTN_B64,
113=DS_CMPST_RTN_F64, 114=DS_MIN_RTN_F64, 115=DS_MAX_RTN_F64, 118=DS_READ_B64, 119=DS_READ2_B64,
120=DS_READ2ST64_B64, 126=DS_CONDXCHG32_RTN_B64, 160=DS_WRITE_B8_D16_HI, 161=DS_WRITE_B16_D16_HI,
162=DS_READ_U8_D16, 163=DS_READ_U8_D16_HI, 164=DS_READ_I8_D16, 165=DS_READ_I8_D16_HI,
166=DS_READ_U16_D16, 167=DS_READ_U16_D16_HI, 176=DS_WRITE_ADDTID_B32, 177=DS_READ_ADDTID_B32,
178=DS_PERMUTE_B32, 179=DS_BPERMUTE_B32, 222=DS_WRITE_B96, 223=DS_WRITE_B128, 254=DS_READ_B96,
255=DS_READ_B128

MUBUF: 0=BUFFER_LOAD_FORMAT_X, 1=BUFFER_LOAD_FORMAT_XY, 2=BUFFER_LOAD_FORMAT_XYZ,
3=BUFFER_LOAD_FORMAT_XYZW, 4=BUFFER_STORE_FORMAT_X, 5=BUFFER_STORE_FORMAT_XY,
6=BUFFER_STORE_FORMAT_XYZ, 7=BUFFER_STORE_FORMAT_XYZW, 8=BUFFER_LOAD_UBYTE, 9=BUFFER_LOAD_SBYTE,
10=BUFFER_LOAD_USHORT, 11=BUFFER_LOAD_SSHORT, 12=BUFFER_LOAD_DWORD, 13=BUFFER_LOAD_DWORDX2,
14=BUFFER_LOAD_DWORDX4, 15=BUFFER_LOAD_DWORDX3, 24=BUFFER_STORE_BYTE, 25=BUFFER_STORE_BYTE_D16_HI,
26=BUFFER_STORE_SHORT, 27=BUFFER_STORE_SHORT_D16_HI, 28=BUFFER_STORE_DWORD, 29=BUFFER_STORE_DWORDX2,
30=BUFFER_STORE_DWORDX4, 31=BUFFER_STORE_DWORDX3, 32=BUFFER_LOAD_UBYTE_D16,
33=BUFFER_LOAD_UBYTE_D16_HI, 34=BUFFER_LOAD_SBYTE_D16, 35=BUFFER_LOAD_SBYTE_D16_HI,
36=BUFFER_LOAD_SHORT_D16, 37=BUFFER_LOAD_SHORT_D16_HI, 38=BUFFER_LOAD_FORMAT_D16_HI_X,
39=BUFFER_STORE_FORMAT_D16_HI_X, 48=BUFFER_ATOMIC_SWAP, 49=BUFFER_ATOMIC_CMPSWAP,
50=BUFFER_ATOMIC_ADD, 51=BUFFER_ATOMIC_SUB, 52=BUFFER_ATOMIC_CSUB, 53=BUFFER_ATOMIC_SMIN,
54=BUFFER_ATOMIC_UMIN, 55=BUFFER_ATOMIC_SMAX, 56=BUFFER_ATOMIC_UMAX, 57=BUFFER_ATOMIC_AND,
58=BUFFER_ATOMIC_OR, 59=BUFFER_ATOMIC_XOR, 60=BUFFER_ATOMIC_INC, 61=BUFFER_ATOMIC_DEC,
62=BUFFER_ATOMIC_FCMPSWAP, 63=BUFFER_ATOMIC_FMIN, 64=BUFFER_ATOMIC_FMAX, 80=BUFFER_ATOMIC_SWAP_X2,
81=BUFFER_ATOMIC_CMPSWAP_X2, 82=BUFFER_ATOMIC_ADD_X2, 83=BUFFER_ATOMIC_SUB_X2,
85=BUFFER_ATOMIC_SMIN_X2, 86=BUFFER_ATOMIC_UMIN_X2, 87=BUFFER_ATOMIC_SMAX_X2,
88=BUFFER_ATOMIC_UMAX_X2, 89=BUFFER_ATOMIC_AND_X2, 90=BUFFER_ATOMIC_OR_X2, 91=BUFFER_ATOMIC_XOR_X2,
92=BUFFER_ATOMIC_INC_X2, 93=BUFFER_ATOMIC_DEC_X2, 94=BUFFER_ATOMIC_FCMPSWAP_X2,
95=BUFFER_ATOMIC_FMIN_X2, 96=BUFFER_ATOMIC_FMAX_X2, 113=BUFFER_GL0_INV, 114=BUFFER_GL1_INV,
128=BUFFER_LOAD_FORMAT_D16_X, 129=BUFFER_LOAD_FORMAT_D16_XY, 130=BUFFER_LOAD_FORMAT_D16_XYZ,
131=BUFFER_LOAD_FORMAT_D16_XYZW, 132=BUFFER_STORE_FORMAT_D16_X, 133=BUFFER_STORE_FORMAT_D16_XY,
134=BUFFER_STORE_FORMAT_D16_XYZ, 135=BUFFER_STORE_FORMAT_D16_XYZW

MTBUF: 0=TBUFFER_LOAD_FORMAT_X, 1=TBUFFER_LOAD_FORMAT_XY, 2=TBUFFER_LOAD_FORMAT_XYZ,
3=TBUFFER_LOAD_FORMAT_XYZW, 4=TBUFFER_STORE_FORMAT_X, 5=TBUFFER_STORE_FORMAT_XY,
6=TBUFFER_STORE_FORMAT_XYZ, 7=TBUFFER_STORE_FORMAT_XYZW, 8=TBUFFER_LOAD_FORMAT_D16_X,
9=TBUFFER_LOAD_FORMAT_D16_XY, 10=TBUFFER_LOAD_FORMAT_D16_XYZ, 11=TBUFFER_LOAD_FORMAT_D16_XYZW,
12=TBUFFER_STORE_FORMAT_D16_X, 13=TBUFFER_STORE_FORMAT_D16_XY, 14=TBUFFER_STORE_FORMAT_D16_XYZ,
15=TBUFFER_STORE_FORMAT_D16_XYZW

MIMG: 0=IMAGE_LOAD, 1=IMAGE_LOAD_MIP, 2=IMAGE_LOAD_PCK, 3=IMAGE_LOAD_PCK_SGN, 4=IMAGE_LOAD_MIP_PCK,
5=IMAGE_LOAD_MIP_PCK_SGN, 8=IMAGE_STORE, 9=IMAGE_STORE_MIP, 10=IMAGE_STORE_PCK,
11=IMAGE_STORE_MIP_PCK, 14=IMAGE_GET_RESINFO, 15=IMAGE_ATOMIC_SWAP, 16=IMAGE_ATOMIC_CMPSWAP,
17=IMAGE_ATOMIC_ADD, 18=IMAGE_ATOMIC_SUB, 20=IMAGE_ATOMIC_SMIN, 21=IMAGE_ATOMIC_UMIN,
22=IMAGE_ATOMIC_SMAX, 23=IMAGE_ATOMIC_UMAX, 24=IMAGE_ATOMIC_AND, 25=IMAGE_ATOMIC_OR,
26=IMAGE_ATOMIC_XOR, 27=IMAGE_ATOMIC_INC, 28=IMAGE_ATOMIC_DEC, 29=IMAGE_ATOMIC_FCMPSWAP,
30=IMAGE_ATOMIC_FMIN, 31=IMAGE_ATOMIC_FMAX, 32=IMAGE_SAMPLE, 33=IMAGE_SAMPLE_CL, 34=IMAGE_SAMPLE_D,
35=IMAGE_SAMPLE_D_CL, 36=IMAGE_SAMPLE_L, 37=IMAGE_SAMPLE_B, 38=IMAGE_SAMPLE_B_CL,
39=IMAGE_SAMPLE_LZ, 40=IMAGE_SAMPLE_C, 41=IMAGE_SAMPLE_C_CL, 42=IMAGE_SAMPLE_C_D,
43=IMAGE_SAMPLE_C_D_CL, 44=IMAGE_SAMPLE_C_L, 45=IMAGE_SAMPLE_C_B, 46=IMAGE_SAMPLE_C_B_CL,
47=IMAGE_SAMPLE_C_LZ, 48=IMAGE_SAMPLE_O, 49=IMAGE_SAMPLE_CL_O, 50=IMAGE_SAMPLE_D_O,
51=IMAGE_SAMPLE_D_CL_O, 52=IMAGE_SAMPLE_L_O, 53=IMAGE_SAMPLE_B_O, 54=IMAGE_SAMPLE_B_CL_O,
55=IMAGE_SAMPLE_LZ_O, 56=IMAGE_SAMPLE_C_O, 57=IMAGE_SAMPLE_C_CL_O, 58=IMAGE_SAMPLE_C_D_O,
59=IMAGE_SAMPLE_C_D_CL_O, 60=IMAGE_SAMPLE_C_L_O, 61=IMAGE_SAMPLE_C_B_O, 62=IMAGE_SAMPLE_C_B_CL_O,
63=IMAGE_SAMPLE_C_LZ_O, 64=IMAGE_GATHER4, 65=IMAGE_GATHER4_CL, 68=IMAGE_GATHER4_L,
69=IMAGE_GATHER4_B, 70=IMAGE_GATHER4_B_CL, 71=IMAGE_GATHER4_LZ, 72=IMAGE_GATHER4_C,
73=IMAGE_GATHER4_C_CL, 76=IMAGE_GATHER4_C_L, 77=IMAGE_GATHER4_C_B, 78=IMAGE_GATHER4_C_B_CL,
79=IMAGE_GATHER4_C_LZ, 80=IMAGE_GATHER4_O, 81=IMAGE_GATHER4_CL_O, 84=IMAGE_GATHER4_L_O,
85=IMAGE_GATHER4_B_O, 86=IMAGE_GATHER4_B_CL_O, 87=IMAGE_GATHER4_LZ_O, 88=IMAGE_GATHER4_C_O,
89=IMAGE_GATHER4_C_CL_O, 92=IMAGE_GATHER4_C_L_O, 93=IMAGE_GATHER4_C_B_O, 94=IMAGE_GATHER4_C_B_CL_O,
95=IMAGE_GATHER4_C_LZ_O, 96=IMAGE_GET_LOD, 97=IMAGE_GATHER4H, 128=IMAGE_MSAA_LOAD,
162=IMAGE_SAMPLE_D_G16, 163=IMAGE_SAMPLE_D_CL_G16, 170=IMAGE_SAMPLE_C_D_G16,
171=IMAGE_SAMPLE_C_D_CL_G16, 178=IMAGE_SAMPLE_D_O_G16, 179=IMAGE_SAMPLE_D_CL_O_G16,
186=IMAGE_SAMPLE_C_D_O_G16, 187=IMAGE_SAMPLE_C_D_CL_O_G16, 230=IMAGE_BVH_INTERSECT_RAY,
231=IMAGE_BVH64_INTERSECT_RAY

EXP: 0=MRT0, 1=MRT1, 2=MRT2, 3=MRT3, 4=MRT4, 5=MRT5, 6=MRT6, 7=MRT7, 8=MRTZ, 9=NULL, 12=POS0,
13=POS1, 14=POS2, 15=POS3, 20=PRIM, 32=PARAM0, 33=PARAM1, 34=PARAM2, 35=PARAM3, 36=PARAM4,
37=PARAM5, 38=PARAM6, 39=PARAM7, 40=PARAM8, 41=PARAM9, 42=PARAM10, 43=PARAM11, 44=PARAM12,
45=PARAM13, 46=PARAM14, 47=PARAM15, 48=PARAM16, 49=PARAM17, 50=PARAM18, 51=PARAM19, 52=PARAM20,
53=PARAM21, 54=PARAM22, 55=PARAM23, 56=PARAM24, 57=PARAM25, 58=PARAM26, 59=PARAM27, 60=PARAM28,
61=PARAM29, 62=PARAM30, 63=PARAM31

FLAT: 8=FLAT_LOAD_UBYTE, 9=FLAT_LOAD_SBYTE, 10=FLAT_LOAD_USHORT, 11=FLAT_LOAD_SSHORT,
12=FLAT_LOAD_DWORD, 13=FLAT_LOAD_DWORDX2, 14=FLAT_LOAD_DWORDX4, 15=FLAT_LOAD_DWORDX3,
24=FLAT_STORE_BYTE, 25=FLAT_STORE_BYTE_D16_HI, 26=FLAT_STORE_SHORT, 27=FLAT_STORE_SHORT_D16_HI,
28=FLAT_STORE_DWORD, 29=FLAT_STORE_DWORDX2, 30=FLAT_STORE_DWORDX4, 31=FLAT_STORE_DWORDX3,
32=FLAT_LOAD_UBYTE_D16, 33=FLAT_LOAD_UBYTE_D16_HI, 34=FLAT_LOAD_SBYTE_D16,
35=FLAT_LOAD_SBYTE_D16_HI, 36=FLAT_LOAD_SHORT_D16, 37=FLAT_LOAD_SHORT_D16_HI, 48=FLAT_ATOMIC_SWAP,
49=FLAT_ATOMIC_CMPSWAP, 50=FLAT_ATOMIC_ADD, 51=FLAT_ATOMIC_SUB, 53=FLAT_ATOMIC_SMIN,
54=FLAT_ATOMIC_UMIN, 55=FLAT_ATOMIC_SMAX, 56=FLAT_ATOMIC_UMAX, 57=FLAT_ATOMIC_AND,
58=FLAT_ATOMIC_OR, 59=FLAT_ATOMIC_XOR, 60=FLAT_ATOMIC_INC, 61=FLAT_ATOMIC_DEC,
62=FLAT_ATOMIC_FCMPSWAP, 63=FLAT_ATOMIC_FMIN, 64=FLAT_ATOMIC_FMAX, 80=FLAT_ATOMIC_SWAP_X2,
81=FLAT_ATOMIC_CMPSWAP_X2, 82=FLAT_ATOMIC_ADD_X2, 83=FLAT_ATOMIC_SUB_X2, 85=FLAT_ATOMIC_SMIN_X2,
86=FLAT_ATOMIC_UMIN_X2, 87=FLAT_ATOMIC_SMAX_X2, 88=FLAT_ATOMIC_UMAX_X2, 89=FLAT_ATOMIC_AND_X2,
90=FLAT_ATOMIC_OR_X2, 91=FLAT_ATOMIC_XOR_X2, 92=FLAT_ATOMIC_INC_X2, 93=FLAT_ATOMIC_DEC_X2,
94=FLAT_ATOMIC_FCMPSWAP_X2, 95=FLAT_ATOMIC_FMIN_X2, 96=FLAT_ATOMIC_FMAX_X2

SCRATCH: 8=SCRATCH_LOAD_UBYTE, 9=SCRATCH_LOAD_SBYTE, 10=SCRATCH_LOAD_USHORT, 11=SCRATCH_LOAD_SSHORT,
12=SCRATCH_LOAD_DWORD, 13=SCRATCH_LOAD_DWORDX2, 14=SCRATCH_LOAD_DWORDX4, 15=SCRATCH_LOAD_DWORDX3,
24=SCRATCH_STORE_BYTE, 25=SCRATCH_STORE_BYTE_D16_HI, 26=SCRATCH_STORE_SHORT,
27=SCRATCH_STORE_SHORT_D16_HI, 28=SCRATCH_STORE_DWORD, 29=SCRATCH_STORE_DWORDX2,
30=SCRATCH_STORE_DWORDX4, 31=SCRATCH_STORE_DWORDX3, 32=SCRATCH_LOAD_UBYTE_D16,
33=SCRATCH_LOAD_UBYTE_D16_HI, 34=SCRATCH_LOAD_SBYTE_D16, 35=SCRATCH_LOAD_SBYTE_D16_HI,
36=SCRATCH_LOAD_SHORT_D16, 37=SCRATCH_LOAD_SHORT_D16_HI

GLOBAL: 8=GLOBAL_LOAD_UBYTE, 9=GLOBAL_LOAD_SBYTE, 10=GLOBAL_LOAD_USHORT, 11=GLOBAL_LOAD_SSHORT,
12=GLOBAL_LOAD_DWORD, 13=GLOBAL_LOAD_DWORDX2, 14=GLOBAL_LOAD_DWORDX4, 15=GLOBAL_LOAD_DWORDX3,
22=GLOBAL_LOAD_DWORD_ADDTID, 23=GLOBAL_STORE_DWORD_ADDTID, 24=GLOBAL_STORE_BYTE,
25=GLOBAL_STORE_BYTE_D16_HI, 26=GLOBAL_STORE_SHORT, 27=GLOBAL_STORE_SHORT_D16_HI,
28=GLOBAL_STORE_DWORD, 29=GLOBAL_STORE_DWORDX2, 30=GLOBAL_STORE_DWORDX4, 31=GLOBAL_STORE_DWORDX3,
32=GLOBAL_LOAD_UBYTE_D16, 33=GLOBAL_LOAD_UBYTE_D16_HI, 34=GLOBAL_LOAD_SBYTE_D16,
35=GLOBAL_LOAD_SBYTE_D16_HI, 36=GLOBAL_LOAD_SHORT_D16, 37=GLOBAL_LOAD_SHORT_D16_HI,
48=GLOBAL_ATOMIC_SWAP, 49=GLOBAL_ATOMIC_CMPSWAP, 50=GLOBAL_ATOMIC_ADD, 51=GLOBAL_ATOMIC_SUB,
52=GLOBAL_ATOMIC_CSUB, 53=GLOBAL_ATOMIC_SMIN, 54=GLOBAL_ATOMIC_UMIN, 55=GLOBAL_ATOMIC_SMAX,
56=GLOBAL_ATOMIC_UMAX, 57=GLOBAL_ATOMIC_AND, 58=GLOBAL_ATOMIC_OR, 59=GLOBAL_ATOMIC_XOR,
60=GLOBAL_ATOMIC_INC, 61=GLOBAL_ATOMIC_DEC, 62=GLOBAL_ATOMIC_FCMPSWAP, 63=GLOBAL_ATOMIC_FMIN,
64=GLOBAL_ATOMIC_FMAX, 80=GLOBAL_ATOMIC_SWAP_X2, 81=GLOBAL_ATOMIC_CMPSWAP_, 82=GLOBAL_ATOMIC_ADD_X2,
83=GLOBAL_ATOMIC_SUB_X2, 85=GLOBAL_ATOMIC_SMIN_X2, 86=GLOBAL_ATOMIC_UMIN_X2,
87=GLOBAL_ATOMIC_SMAX_X2, 88=GLOBAL_ATOMIC_UMAX_X2, 89=GLOBAL_ATOMIC_AND_X2, 90=GLOBAL_ATOMIC_OR_X2,
91=GLOBAL_ATOMIC_XOR_X2, 92=GLOBAL_ATOMIC_INC_X2, 93=GLOBAL_ATOMIC_DEC_X2,
94=GLOBAL_ATOMIC_FCMPSWAP_X2, 95=GLOBAL_ATOMIC_FMIN_X2, 96=GLOBAL_ATOMIC_FMAX_X2
