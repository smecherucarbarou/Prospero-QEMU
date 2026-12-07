/*
 * Fixed-function tessellator: see gpu_tess.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include <math.h>
#include "gpu_tess.h"

#define TESS_MAX_LEVEL 64u

typedef struct TessOut {
    float (*uv)[2];
    uint32_t n, max;
    bool clockwise, overflow;
} TessOut;

typedef struct Point {
    float u, v;
} Point;

static uint32_t tess_level(float f, uint32_t partitioning)
{
    uint32_t n, p = 1;

    n = f <= 1.0f ? 1u : f >= TESS_MAX_LEVEL ? TESS_MAX_LEVEL
        : (uint32_t)ceilf(f);
    if (partitioning != PROSPERO_TESS_POW2) {
        return n;
    }
    while (p < n) {
        p *= 2u;
    }
    return p;
}

static void triangle(TessOut *o, Point a, Point b, Point c)
{
    Point second = o->clockwise ? c : b;
    Point third = o->clockwise ? b : c;

    if (o->n + 3u > o->max) {
        o->overflow = true;
        return;
    }
    o->uv[o->n][0] = a.u;
    o->uv[o->n++][1] = a.v;
    o->uv[o->n][0] = second.u;
    o->uv[o->n++][1] = second.v;
    o->uv[o->n][0] = third.u;
    o->uv[o->n++][1] = third.v;
}

static Point lerp(Point a, Point b, uint32_t i, uint32_t n)
{
    float t = n ? (float)i / (float)n : 0.0f;
    Point p = { a.u + (b.u - a.u) * t, a.v + (b.v - a.v) * t };
    return p;
}

/*
 * Fill the strip between an outer edge of `a` segments from p0 to p1 and the
 * parallel inner edge of `b` segments from q0 to q1, with the inside on the
 * left of the direction of travel.
 */
static void stitch(TessOut *o, Point p0, Point p1, uint32_t a,
                   Point q0, Point q1, uint32_t b)
{
    uint32_t i = 0, j = 0;

    while (i < a || j < b) {
        if (j == b || (i < a && (i + 1u) * (b + 2u) <= (j + 2u) * a)) {
            triangle(o, lerp(p0, p1, i, a), lerp(p0, p1, i + 1u, a),
                     lerp(q0, q1, j, b));
            i++;
        } else {
            triangle(o, lerp(p0, p1, i, a), lerp(q0, q1, j + 1u, b),
                     lerp(q0, q1, j, b));
            j++;
        }
    }
}

static void tess_triangle(TessOut *o, uint32_t inner, const uint32_t edge[3])
{
    /* Corners at (u, v) = (1,0), (0,1), (0,0): counter-clockwise. */
    Point c[3] = { { 1.0f, 0.0f }, { 0.0f, 1.0f }, { 0.0f, 0.0f } };
    /* Side i runs c[i] -> c[i+1]: w = 0, u = 0, v = 0. */
    uint32_t seg[3] = { edge[2], edge[0], edge[1] };
    uint32_t ring, i;

    if (inner == 1u && edge[0] == 1u && edge[1] == 1u && edge[2] == 1u) {
        triangle(o, c[0], c[1], c[2]);
        return;
    }
    inner = MAX(inner, 2u);
    for (ring = 1; ; ring++) {
        int32_t side = (int32_t)inner - 2 * (int32_t)ring;
        float d = 2.0f * (float)ring / (3.0f * (float)inner);
        Point in[3] = {
            { 1.0f - 2.0f * d, d }, { d, 1.0f - 2.0f * d }, { d, d },
        };
        uint32_t m = side > 0 ? (uint32_t)side : 0;

        for (i = 0; i < 3u; i++) {
            stitch(o, c[i], c[(i + 1u) % 3u], seg[i],
                   in[i], in[(i + 1u) % 3u], m);
        }
        if (side <= 0) {
            return;                     /* the ring collapsed to a point */
        }
        if (side == 1) {
            triangle(o, in[0], in[1], in[2]);
            return;
        }
        for (i = 0; i < 3u; i++) {
            c[i] = in[i];
            seg[i] = m;
        }
    }
}

static void tess_quad(TessOut *o, uint32_t m, uint32_t n,
                      const uint32_t edge[4])
{
    /* Counter-clockwise boundary: v = 0, u = 1, v = 1, u = 0. */
    static const Point corner[4] = {
        { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 1.0f, 1.0f }, { 0.0f, 1.0f },
    };
    uint32_t seg[4] = { edge[1], edge[2], edge[3], edge[0] };
    Point in[4];
    uint32_t i, j;
    float du, dv;

    if (m == 1u && n == 1u && edge[0] == 1u && edge[1] == 1u &&
        edge[2] == 1u && edge[3] == 1u) {
        triangle(o, corner[0], corner[1], corner[2]);
        triangle(o, corner[0], corner[2], corner[3]);
        return;
    }
    m = MAX(m, 2u);
    n = MAX(n, 2u);
    du = 1.0f / (float)m;
    dv = 1.0f / (float)n;
    in[0] = (Point){ du, dv };
    in[1] = (Point){ 1.0f - du, dv };
    in[2] = (Point){ 1.0f - du, 1.0f - dv };
    in[3] = (Point){ du, 1.0f - dv };

    for (j = 1; j + 1u < n; j++) {
        for (i = 1; i + 1u < m; i++) {
            Point a = { i * du, j * dv }, b = { (i + 1u) * du, j * dv };
            Point c = { (i + 1u) * du, (j + 1u) * dv };
            Point d = { i * du, (j + 1u) * dv };

            triangle(o, a, b, c);
            triangle(o, a, c, d);
        }
    }
    for (i = 0; i < 4u; i++) {
        stitch(o, corner[i], corner[(i + 1u) % 4u], seg[i],
               in[i], in[(i + 1u) % 4u], ((i & 1u) ? n : m) - 2u);
    }
}

int prospero_tessellate(uint32_t domain, uint32_t partitioning,
                        const float outer[4], const float inner[2],
                        bool clockwise, float (*uv)[2], uint32_t max)
{
    TessOut o = { .uv = uv, .max = max, .clockwise = clockwise };
    uint32_t edge[4] = { 1, 1, 1, 1 };
    uint32_t sides, i;

    if ((domain != PROSPERO_TESS_TRIANGLE && domain != PROSPERO_TESS_QUAD) ||
        partitioning > PROSPERO_TESS_POW2) {
        return -1;
    }
    sides = domain == PROSPERO_TESS_TRIANGLE ? 3u : 4u;
    for (i = 0; i < sides; i++) {
        if (!(outer[i] > 0.0f)) {       /* also catches NaN */
            return 0;
        }
        edge[i] = tess_level(outer[i], partitioning);
    }
    if (domain == PROSPERO_TESS_TRIANGLE) {
        tess_triangle(&o, tess_level(inner[0], partitioning), edge);
    } else {
        tess_quad(&o, tess_level(inner[0], partitioning),
                  tess_level(inner[1], partitioning), edge);
    }
    return o.overflow ? -1 : (int)o.n;
}
