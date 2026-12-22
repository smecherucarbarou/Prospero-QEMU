/*
 * Offline census of dumped GPU shader programs (PROSPERO_SHADER_DUMP_DIR):
 * reports every instruction the GPU shader interpreter would reject when
 * loading the program (same checks as gpu_shader.c get_program) and every
 * scalar/vector ALU operation rdna_eval_alu cannot evaluate.
 *
 * Build next to test-prospero-rdna (rdna_ir.c + GLib); run with dump files.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "../../hw/i386/prospero/rdna_ir.h"

static bool verbose;

static unsigned scan(const char *path)
{
    g_autofree char *buf = NULL;
    g_autofree RdnaInsn *insns = NULL;
    char err[160] = { 0 };
    gsize len = 0;
    unsigned bad = 0;
    int n, i;

    if (!g_file_get_contents(path, &buf, &len, NULL) || len < 4) {
        printf("%s: unreadable\n", path);
        return 1;
    }
    insns = g_new0(RdnaInsn, len / 4);
    n = rdna_decode_program((const uint32_t *)buf, (uint32_t)(len / 4), insns,
                            (uint32_t)(len / 4), err, sizeof(err));
    if (n <= 0) {
        printf("%s: decode failed: %s\n", path, err);
        return 1;
    }
    for (i = 0; i < n; i++) {
        const RdnaInsn *in = &insns[i];
        const char *why = NULL;
        uint64_t v;
        int flag;

        if (in->kind == RDNA_K_INVALID) {
            why = "not decoded";
        } else if (in->dpp && in->kind != RDNA_K_VALU &&
                   in->kind != RDNA_K_VCMP) {
            why = "DPP on non-VALU";
        } else if (in->dpp && (in->src_wide & 1u)) {
            why = "DPP with 64-bit src0";
        } else if ((in->kind == RDNA_K_SALU || in->kind == RDNA_K_VALU) &&
                   !rdna_eval_alu(in->alu, in->dst_wide, 1, 2, 3, 0, &v,
                                  &flag)) {
            why = "alu not evaluated";
        }
        if (verbose) {
            printf("  +0x%04x: %08x %08x len %u enc %2u op %3u kind %2u alu %3u simm %d%s\n",
                   in->pc * 4u, in->w[0], in->len > 1 ? in->w[1] : 0, in->len,
                   (unsigned)in->enc, in->op, (unsigned)in->kind, in->alu,
                   (int)in->simm, in->dpp ? " dpp" : "");
        }
        if (why) {
            printf("%s +0x%04x: 0x%08x 0x%08x enc %u op %u kind %u alu %u: "
                   "%s\n", path, in->pc * 4u, in->w[0], in->w[1],
                   (unsigned)in->enc, in->op, (unsigned)in->kind, in->alu,
                   why);
            bad++;
        }
    }
    printf("%s: %d insns, %u flagged\n", path, n, bad);
    return bad;
}

int main(int argc, char **argv)
{
    unsigned bad = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) {
            verbose = true;
            continue;
        }
        bad += scan(argv[i]);
    }
    return bad ? 1 : 0;
}
