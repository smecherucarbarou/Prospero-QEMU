/*
 * Regression tests for the tessellator (gpu_tess.c). Needs only that object
 * and GLib. The checks are geometric: counts, full coverage of the domain and
 * consistent winding. They do not claim hardware-identical connectivity.
 *
 * Not yet compiled or executed, and not registered in tests/unit/meson.build.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "../../hw/i386/prospero/gpu_tess.h"

#define MAX_VERTS 32768

static float uv[MAX_VERTS][2];

/* Signed (u, v) area; every triangle must have the requested orientation. */
static double covered_area(int n, bool clockwise)
{
    double sum = 0.0;

    g_assert_cmpint(n % 3, ==, 0);
    for (int i = 0; i < n; i += 3) {
        double ax = uv[i + 1][0] - uv[i][0], ay = uv[i + 1][1] - uv[i][1];
        double bx = uv[i + 2][0] - uv[i][0], by = uv[i + 2][1] - uv[i][1];
        double area = (ax * by - ay * bx) / 2.0;

        g_assert_true(clockwise ? area < 0.0 : area > 0.0);
        sum += fabs(area);
    }
    return sum;
}

static void check(uint32_t domain, float edge, float in, double expect,
                  bool clockwise)
{
    const float outer[4] = { edge, edge, edge, edge };
    const float inner[2] = { in, in };
    int n = prospero_tessellate(domain, PROSPERO_TESS_INTEGER, outer, inner,
                                clockwise, uv, MAX_VERTS);

    g_assert_cmpint(n, >, 0);
    g_assert_cmpfloat(fabs(covered_area(n, clockwise) - expect), <, 1e-4);
}

static void test_domains_are_covered(void)
{
    static const float level[] = { 1, 2, 3, 4, 7, 16, 64 };

    for (unsigned e = 0; e < G_N_ELEMENTS(level); e++) {
        for (unsigned i = 0; i < G_N_ELEMENTS(level); i++) {
            check(PROSPERO_TESS_TRIANGLE, level[e], level[i], 0.5, false);
            check(PROSPERO_TESS_QUAD, level[e], level[i], 1.0, false);
        }
    }
    check(PROSPERO_TESS_QUAD, 4, 4, 1.0, true);
}

static void test_discard_and_limits(void)
{
    const float zero[4] = { 1, 0, 1, 1 };
    const float one[4] = { 1, 1, 1, 1 };
    const float inner[2] = { 1, 1 };

    g_assert_cmpint(prospero_tessellate(PROSPERO_TESS_TRIANGLE, 0, zero, inner,
                                        false, uv, MAX_VERTS), ==, 0);
    g_assert_cmpint(prospero_tessellate(PROSPERO_TESS_TRIANGLE, 0, one, inner,
                                        false, uv, MAX_VERTS), ==, 3);
    g_assert_cmpint(prospero_tessellate(PROSPERO_TESS_QUAD, 0, one, inner,
                                        false, uv, MAX_VERTS), ==, 6);
    g_assert_cmpint(prospero_tessellate(PROSPERO_TESS_QUAD, 0, one, inner,
                                        false, uv, 3), ==, -1);
    g_assert_cmpint(prospero_tessellate(PROSPERO_TESS_ISOLINE, 0, one, inner,
                                        false, uv, MAX_VERTS), ==, -1);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/prospero/tess/coverage", test_domains_are_covered);
    g_test_add_func("/prospero/tess/discard_and_limits",
                    test_discard_and_limits);
    return g_test_run();
}
