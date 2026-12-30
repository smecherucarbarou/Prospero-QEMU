/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef PROSPERO_ACV_WAVE_H
#define PROSPERO_ACV_WAVE_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Interpreter for one ACV wave (wave32 RDNA/GFX10 encoding). It implements
 * the instructions the 07.00 kernel's embedded ACV program (817abbe0)
 * executes plus their obvious scalar siblings; anything else stops the
 * wave with a recorded reason. Sony's ACV scalar-memory extension opcodes
 * 0xe0..0xe6 are only implemented where the kernel driver fixes their
 * meaning (0xe6: host interrupt, see acv.c); the others stop the wave.
 */
#define ACV_LANES  32u
#define ACV_VGPRS  1024u
#define ACV_SGPRS  128u     /* operand encodings 0..127 (vcc, m0, exec ...) */

#define ACV_SRC_VCC_LO  106u
#define ACV_SRC_VCC_HI  107u
#define ACV_SRC_M0      124u
#define ACV_SRC_NULL    125u
#define ACV_SRC_EXEC_LO 126u
#define ACV_SRC_EXEC_HI 127u

typedef enum AcvWaveState {
    ACV_WAVE_IDLE = 0,      /* not launched / ended */
    ACV_WAVE_RUNNING,
    ACV_WAVE_HALTED,        /* s_sethalt or host halt command */
    ACV_WAVE_SPINNING,      /* provably side-effect-free loop: waits for host */
    ACV_WAVE_STOPPED,       /* unimplemented instruction or fault */
} AcvWaveState;

typedef struct AcvCore {
    uint32_t s[ACV_SGPRS];
    bool scc;
    uint32_t pc, insn_pc;
    uint32_t v[ACV_VGPRS][ACV_LANES];
    uint8_t *imem;
    uint32_t imem_size, inst_lo, inst_hi;
    uint32_t code_gen;      /* change it after every write to imem */
    uint8_t *lds;
    uint32_t lds_size;
    uint8_t state;          /* AcvWaveState, encoded as a byte in VMState */
    bool host_halt;
    uint64_t retired, interrupts;
    uint32_t trace_left;    /* diagnostics: instructions still to log */
    char reason[128];
    char detail[96];        /* why the last DMA go failed (diagnostics) */
    /* Spin detection: scalar state at the last backward-branch target. */
    bool side_effect;
    uint32_t spin_pc;
    uint64_t spin_hash;
    void *opaque;
    void (*host_interrupt)(void *opaque, uint32_t payload);
    uint64_t (*realtime)(void *opaque);
    /* GPU-VA (ACV_VMID) access for the ACV block-DMA extension ops. */
    bool (*mem_rw)(void *opaque, uint64_t va, void *buf, uint32_t len, bool wr);
    uint64_t dma_addr[2];       /* [0] inbound (0xe0), [1] outbound (0xe1) */
    uint32_t dma_len[2];        /* 0xe2 / 0xe3 */
    uint64_t dma_bytes;
} AcvCore;

void acv_core_launch(AcvCore *c, uint32_t pc, const uint32_t init[8]);
/* Run at most budget instructions; returns the resulting state. */
AcvWaveState acv_core_run(AcvCore *c, uint64_t budget);
/* An external event (SGPR write, resume) may end a spin. */
void acv_core_wake(AcvCore *c);
const char *acv_core_state_name(AcvWaveState s);
/* Vector instruction at pc (acv_vec.c); *len = dwords consumed. */
bool acv_exec_vector(AcvCore *c, uint32_t pc, uint32_t *len, char *err, size_t errlen);

#endif
