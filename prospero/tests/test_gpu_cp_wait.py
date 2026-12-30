# SPDX-License-Identifier: MIT
"""Host-only CP regression using the existing C unit runner and GPUVM fixture.

Run with python -m unittest prospero.tests.test_gpu_cp_wait against an
existing QEMU build. No VM, firmware, graphics device or wall-clock race.
"""
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
TREE = ROOT / 'prospero/qemu/tree'

# Observe at the software backend boundary, after the retry but before
# RELEASE_MEM. Forward the actual dispatch to the reference interpreter.
CASE = r"""
#include "@TREE@/hw/i386/prospero/gpu_cp.c"
#pragma push_macro("main")
#undef main
#define main cp_unit_main
#include "@TREE@/tests/unit/test-prospero-gpu-cp.c"
#pragma pop_macro("main")

static void snapshot(ProsperoGpuCp *cp, const char *path)
{
    g_autofree char *state = prospero_gpu_cp_state(cp);
    g_assert_true(g_file_set_contents(path, state, -1, NULL));
}

static bool delayed_cs(ProsperoGpuCp *cp, uint8_t vmid, const CpPipelineState *st,
                       uint32_t x, uint32_t y, uint32_t z, char *err, size_t len)
{
    /* Publish the second ring only after the dispatch has begun. */
    q_set_reg(cp, &cp->gfx[1][0], REG_CP_GFX_HQD_ACTIVE, 1);
    g_usleep(5000);
    return prospero_gpu_sw_backend.exec_cs(cp, vmid, st, x, y, z, err, len);
}

/* Two pipes contend. A slow dispatch in a child IB must yield before
 * the following store, without replaying the dispatch on resumption. */
static void fair_case(ProsperoGpuCp *cp, uint8_t *ram)
{
    const uint32_t dst = LEAF_VA + 0x1000;
    const uint32_t ib[] = { 0xc0031500, 1, 1, 1, 1,
                            0xc0033700, 0x100200, dst, 0, 9 };
    const uint32_t ring[] = { 0xc0023f00, LEAF_VA + 0x4000, 0, ARRAY_SIZE(ib) };
    const uint32_t peer[] = { 0xc0033700, 0x100200, dst, 0, 3 };
    CpQueue *g = &cp->gfx[0][0], *p = &cp->gfx[1][0];
    uint64_t before = cp->dispatches;

    memcpy(ram + 0x2000, ring, sizeof(ring));
    memcpy(ram + 0x3000, peer, sizeof(peer));
    memcpy(ram + 0x4000, ib, sizeof(ib));
    g->st.cs_pgm_addr = LEAF_VA + 0x5000;
    q_set_reg(cp, g, REG_CP_GFX_HQD_CSMD_RPTR, 0);
    q_set_reg(cp, g, REG_CP_GFX_HQD_WPTR, ARRAY_SIZE(ring));
    q_set_reg(cp, p, REG_CP_GFX_HQD_ACTIVE, 1);
    q_set_reg(cp, p, REG_CP_GFX_HQD_VMID, LEAF_VMID);
    q_set_reg(cp, p, REG_CP_GFX_HQD_BASE, (LEAF_VA + 0x3000) >> 8);
    q_set_reg(cp, p, REG_CP_GFX_HQD_CNTL, 7);
    q_set_reg(cp, p, REG_CP_GFX_HQD_WPTR, ARRAY_SIZE(peer));
    cp->fair_gfx = true;
    cp->gfx_lock = g;
    g_assert_false(cp_other_gfx_pending(cp, g));
    cp->gfx_lock = NULL;
    p->blocked = true;
    g_assert_false(cp_other_gfx_pending(cp, g));
    p->blocked = false;
    g_assert_true(cp_other_gfx_pending(cp, g));
    q_set_reg(cp, p, REG_CP_GFX_HQD_ACTIVE, 0);
    cp_run_all(cp);
    g_assert_cmpuint(cp->dispatches, ==, before + 1);
    g_assert_cmpuint(g->ib[0].rp, ==, 5);
    g_assert_cmphex(ldl_le_p(ram + 0x1000), ==, 3);
    g_assert_cmpuint(g->ib_depth, ==, 1);
    g_assert_true(cp_any_busy(cp));
    g_assert_false(cp_other_gfx_pending(cp, g));
    cp_poll_tick(cp);
    g_assert_cmphex(ldl_le_p(ram + 0x1000), ==, 9);
    g_assert_cmpuint(cp->dispatches, ==, before + 1);
    g_assert_cmpuint(g->ib_depth, ==, 0);

    /* A ring-only remainder has no IB cursor to keep GRBM busy. */
    memcpy(ram + 0x2000, ib, sizeof(ib));
    q_set_reg(cp, g, REG_CP_GFX_HQD_CSMD_RPTR, 0);
    q_set_reg(cp, g, REG_CP_GFX_HQD_WPTR, ARRAY_SIZE(ib));
    q_set_reg(cp, p, REG_CP_GFX_HQD_CSMD_RPTR, 0);
    cp_run_queue(cp, g);
    g_assert_cmpuint(q_reg(g, REG_CP_GFX_HQD_CSMD_RPTR), ==, ARRAY_SIZE(ib));
    g_assert_cmpuint(cp->dispatches, ==, before + 2);
    cp_run_queue(cp, p);
    g_assert_cmphex(ldl_le_p(ram + 0x1000), ==, 3);
}

/* The guest may reuse a stream once its fence is there, although the queue
 * paused on the packets behind it. PFP_SYNC_ME asks for a fresh fetch. */
static void ahead_case(ProsperoGpuCp *cp, uint8_t *ram, bool sync)
{
    const uint32_t dst = LEAF_VA + 0x1000, fence = LEAF_VA + 0x1100;
    const uint32_t ib[] = { 0xc0064900, 0x528, 0x20000000, fence, 0, 0xfe, 0, 0,
                            0xc0004200, 0, 0xc0031500, 1, 1, 1, 1,
                            0xc0033700, 0x100200, dst, 0, 9 };
    const uint32_t ring[] = { 0xc0023f00, LEAF_VA + 0x4000, 0, ARRAY_SIZE(ib) };
    CpQueue *g = &cp->gfx[0][0], *p = &cp->gfx[1][0];

    memcpy(ram + 0x2000, ring, sizeof(ring));
    memcpy(ram + 0x4000, ib, sizeof(ib));
    if (!sync) {
        stl_le_p(ram + 0x4000 + 8 * 4, 0xc0001000);     /* NOP */
    }
    stl_le_p(ram + 0x1100, 0);
    q_set_reg(cp, g, REG_CP_GFX_HQD_CSMD_RPTR, 0);
    q_set_reg(cp, g, REG_CP_GFX_HQD_WPTR, ARRAY_SIZE(ring));
    q_set_reg(cp, p, REG_CP_GFX_HQD_CSMD_RPTR, 0);
    q_set_reg(cp, p, REG_CP_GFX_HQD_ACTIVE, 0);
    cp_run_queue(cp, g);
    g_assert_cmphex(ldl_le_p(ram + 0x1100), ==, 0xfe);
    g_assert_cmpuint(g->ib[0].rp, ==, 15);              /* paused */
    if (sync) {
        stl_le_p(ram + 0x4000 + 19 * 4, 5);
    } else {
        memset(ram + 0x4000, 0x11, sizeof(ib));         /* not PM4 */
    }
    cp_run_queue(cp, p);
    g_assert_cmphex(ldl_le_p(ram + 0x1000), ==, 3);
    cp_run_queue(cp, g);
    g_assert_false(g->blocked);
    g_assert_cmphex(ldl_le_p(ram + 0x1000), ==, sync ? 5 : 9);
    g_assert_cmpuint(g->ib_depth, ==, 0);

    /* The next stream at the same address is fetched anew. */
    memcpy(ram + 0x4000, ib + 15, 5 * 4);
    stl_le_p(ram + 0x4000 + 4 * 4, 6);
    stl_le_p(ram + 0x2000 + 3 * 4, 5);
    q_set_reg(cp, g, REG_CP_GFX_HQD_CSMD_RPTR, 0);
    cp_run_queue(cp, g);
    g_assert_cmphex(ldl_le_p(ram + 0x1000), ==, 6);
}

static bool observe_cs(ProsperoGpuCp *cp, uint8_t vmid, const CpPipelineState *st,
                       uint32_t x, uint32_t y, uint32_t z, char *err, size_t len)
{
    snapshot(cp, "dispatch.json");
    return prospero_gpu_sw_backend.exec_cs(cp, vmid, st, x, y, z, err, len);
}

int main(int argc, char **argv)
{
    const uint32_t label = LEAF_VA + 0x1000;
    const uint32_t gfx[] = {
        0xc0043700, 0x100200, label, 0, 0x63, 0,
        0xc0079300, 0x113, label, 0, 0xf111ed, 0, ~0u, ~0u, 1,
        0xc0033700, 0x100200, label + 8, 0, 7,
    };
    const uint32_t body[] = {
        0xc0079300, 0x13, label, 0, 0x63, 0, ~0u, ~0u, 1,
        0xc0031500, 2, 1, 1, 1,
        0xc0064900, 0x528, 0x40010000, label, 0, 0xf111ed, 0, 0,
    };
    const uint32_t mec[] = { 0xc0023f00, LEAF_VA + 0x4000, 0, ARRAY_SIZE(body) };
    ProsperoGpuBackend backend = prospero_gpu_sw_backend;
    ProsperoGpuEngine *e;
    ProsperoGpuCp *cp;
    CpQueue *g, *m;
    uint8_t *ram;

    qemu_init_cpu_loop();
    bql_lock();
    qemu_init_clocks(NULL);
    module_call_init(MODULE_INIT_QOM);
    object_property_add_new_container(
        object_property_add_new_container(object_get_root(), "machine"),
        "unattached");
    current_machine = g_new0(MachineState, 1);
    current_machine->dump_guest_core = true;
    cpu_exec_init_all();
    g_setenv("PROSPERO_GPU_BACKEND", "sw", true);
    g_setenv("PROSPERO_GPU_THREAD", "0", true);
    g_unsetenv("PROSPERO_TIMELINE");
    e = leaf_setup();
    cp = e->cp;
    backend.exec_cs = observe_cs;
    cp->backend = &backend;
    ram = leaf_ram + leaf_pa(0);
    stq_le_p(ram + 0x1000, 1);
    stl_le_p(ram + 0x1008, 0);
    memcpy(ram + 0x2000, gfx, sizeof(gfx));
    memcpy(ram + 0x3000, mec, sizeof(mec));
    memcpy(ram + 0x4000, body, sizeof(body));
    stl_le_p(ram + 0x5000, 0xbf810000); /* s_endpgm */

    m = &cp->mec[0][0];
    m->st.cs_pgm_addr = LEAF_VA + 0x5000;
    q_set_reg(cp, m, REG_CP_HQD_ACTIVE, 1);
    q_set_reg(cp, m, REG_CP_HQD_VMID, LEAF_VMID);
    q_set_reg(cp, m, REG_CP_HQD_PQ_BASE, (LEAF_VA + 0x3000) >> 8);
    q_set_reg(cp, m, REG_CP_HQD_PQ_CONTROL, 7);
    q_set_reg(cp, m, REG_CP_HQD_PQ_WPTR_LO, ARRAY_SIZE(mec));
    cp_run_queue(cp, m);
    snapshot(cp, "initial.json");

    g = &cp->gfx[0][0];
    q_set_reg(cp, g, REG_CP_GFX_HQD_ACTIVE, 1);
    q_set_reg(cp, g, REG_CP_GFX_HQD_VMID, LEAF_VMID);
    q_set_reg(cp, g, REG_CP_GFX_HQD_BASE, (LEAF_VA + 0x2000) >> 8);
    q_set_reg(cp, g, REG_CP_GFX_HQD_CNTL, 7);
    q_set_reg(cp, g, REG_CP_GFX_HQD_WPTR, ARRAY_SIZE(gfx));
    cp_run_all(cp);
    g_assert_cmphex(ldq_le_p(ram + 0x1000), ==, 0xf111ed);
    g_assert_cmphex(ldl_le_p(ram + 0x1008), ==, 0);
    cp_poll_tick(cp);
    g_assert_cmphex(ldl_le_p(ram + 0x1008), ==, 7);
    snapshot(cp, "final.json");
    backend.exec_cs = delayed_cs;
    fair_case(cp, ram);
    ahead_case(cp, ram, false);
    ahead_case(cp, ram, true);
    leaf_teardown(e);
    return 0;
}
"""


class TestCpWait(unittest.TestCase):
    def test_wait_retires_before_mec_dispatch(self):
        out = ROOT / 'build/prospero-qemu/out'
        if not (out / 'compile_commands.json').is_file() or not (
                (out / 'qemu-system-x86_64.exe').is_file() or
                (out / 'qemu-system-x86_64').is_file()):
            self.skipTest('built QEMU binary and compile_commands.json not present')
        spec = importlib.util.spec_from_file_location(
            'cp_unit_runner', ROOT / 'scripts/run-unit-tests.py')
        runner = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(runner)
        with tempfile.TemporaryDirectory() as scratch:
            work = Path(scratch)
            # Use the runner's recorded flags and link dependencies, substituting
            # only the CP object with the source under test in this translation unit.
            runner.ROOT = work
            runner.TESTS = {'test-cp-wait': (None, ('gpu_cp',))}
            source = work / 'prospero/qemu/tree/tests/unit/test-cp-wait.c'
            source.parent.mkdir(parents=True)
            source.write_text(CASE.replace('@TREE@', TREE.as_posix()), encoding='utf-8')
            argv = sys.argv
            try:
                sys.argv = ['run-unit-tests.py', '--build', str(ROOT / 'build/prospero-qemu/out'),
                            '--work', str(work), 'test-cp-wait']
                self.assertEqual(runner.main(), 0)
            finally:
                sys.argv = argv
            initial, dispatch, final = [
                json.loads((work / f'{name}.json').read_text(encoding='utf-8'))
                for name in ('initial', 'dispatch', 'final')]
            self.assertEqual(initial['waiting_queues'], 1)
            self.assertEqual(initial['waits'][0]['queue'], 'mec1.0.0')
            self.assertEqual(initial['waits'][0]['value'], 1)
            self.assertIsNone(initial['active_dispatch'])
            self.assertEqual(dispatch['waiting_queues'], 1)
            self.assertEqual([w['queue'] for w in dispatch['waits']], ['gfx0.0.0'])
            self.assertEqual(dispatch['waits'][0]['value'], 0x63)
            active = dispatch['active_dispatch']
            self.assertEqual(active['queue'], 'mec1.0.0')
            self.assertEqual(active['vmid'], 1)
            self.assertEqual(active['pgm'], (1 << 30) + 0x5000)
            self.assertEqual(active['dim'], [2, 1, 1])
            self.assertGreaterEqual(active['elapsed_us'], 0)
            self.assertEqual(final['waiting_queues'], 0)
            self.assertEqual(final['waits'], [])
            self.assertIsNone(final['active_dispatch'])
            self.assertEqual(final['blocked_queues'], 0)
            self.assertEqual(final['dispatches'], 1)
