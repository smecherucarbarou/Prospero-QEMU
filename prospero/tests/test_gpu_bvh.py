# SPDX-License-Identifier: MIT
"""image_bvh_intersect_ray and the FLAT windows into LDS and private memory.

RE3 traces rays on its "Checking add-ons" screen. The expected results come
from another method than the model's: Moeller-Trumbore for triangles and exact
fractions for boxes.
"""
from fractions import Fraction
import math
import random
import struct
import unittest

from prospero.tests import test_gpu_cs_buffers as base

pkt3 = base.pkt3
NODES, RAYS, OUT = 0x40000, 0x60000, 0x80000
CODE_RAY, CODE_RAY_A16, CODE_FLAT, CODE_GROUPS = 0x10400, 0x10500, 0x10600, 0x10700
NONE = 0xffffffff
LANES = 64
TRIANGLES = ((0, 1, 2), (1, 3, 2), (2, 3, 4), (2, 4, 0))

LOADS = [0xe0382000, 0x80000400,        # buffer_load_dwordx4 v[4:7], v0, s[0:3], 0 idxen
         0xe0382010, 0x80000800,        # ... v[8:11], 16
         0xe0382020, 0x80000c00]        # ... v[12:15], 32
STORE = [0xe0782000, 0x80021000,        # buffer_store_dwordx4 v[16:19], v0, s[8:11], 0 idxen
         0xbf810000]
RAY = LOADS + [0xf1989f01, 0x00011004] + STORE      # image_bvh_intersect_ray v[16:19], v4, s[4:7]
RAY_A16 = LOADS + [0xf1989f01, 0x40011004] + STORE
# The same for record 64 * group + lane; s12 is TGID_X.
RAY_GROUPS = [0x8f0c860c, 0x4a00000c] + RAY         # s_lshl_b32 s12, s12, 6 / v0 += s12
FLAT = [0x34020082,                     # v_lshlrev_b32 v1, 2, v0
        0x7e0402ff, 0x80000000,         # v_mov_b32 v2, the LDS window
        0x4a0600ff, 100,                # v_add_nc_u32 v3, 100, v0
        0xdc700000, 0x007d0301,         # flat_store_dword v[1:2], v3
        0xd8d80000, 0x10000001,         # ds_read_b32 v16, v1
        0x7e08028c,                     # v_mov_b32 v4, 12
        0x7e0a02ff, 0x70000000,         # v_mov_b32 v5, the private window
        0x7e0c0290,                     # v_mov_b32 v6, 16
        0x7e0e02ff, 0x70000000,
        0xdc700000, 0x007d0304,         # flat_store_dword v[4:5], v3
        0xdc700000, 0x007d0006,         # flat_store_dword v[6:7], v0
        0xdc300000, 0x117d0004,         # flat_load_dword v17, v[4:5]
        0xdc300000, 0x127d0006,         # flat_load_dword v18, v[6:7]
        0xdc300000, 0x137d0001] + STORE     # flat_load_dword v19, v[1:2]


def f32(value):
    return struct.unpack('<f', struct.pack('<f', value))[0]


def inverse(value):
    return f32(1 / value) if value else math.inf


def hit_triangle(ray, a, b, c):
    """(t, weights of a, b and c, front) or None: Moeller-Trumbore."""
    org, d = ray[1], ray[2]
    sub = lambda p, q: [x - y for x, y in zip(p, q)]
    dot = lambda p, q: sum(x * y for x, y in zip(p, q))
    cross = lambda p, q: [p[1] * q[2] - p[2] * q[1], p[2] * q[0] - p[0] * q[2],
                          p[0] * q[1] - p[1] * q[0]]
    ab, ac, ao = sub(b, a), sub(c, a), sub(org, a)
    h = cross(d, ac)
    det = dot(ab, h)
    if abs(det) < 1e-9:
        return None
    u = dot(ao, h) / det
    k = cross(ao, ab)
    v, t = dot(d, k) / det, dot(ac, k) / det
    return (t, (1 - u - v, u, v)) if min(u, v, 1 - u - v, t) >= 0 else None


def hit_box(ray, low, high):
    """Distance at which the ray enters the box, or None."""
    near, far = Fraction(0), None
    for o, d, lo, hi in zip(ray[1], ray[2], low, high):
        if not d:
            if not lo <= o <= hi:
                return None
            continue
        a, b = sorted((Fraction(side) - Fraction(o)) / Fraction(d) for side in (lo, hi))
        near, far = max(near, a), b if far is None else min(far, b)
    return near if near <= far and near <= ray[0] else None


class Bvh(base.CsBuffers):
    def setUp(self):
        super().setUp()
        for off, code in ((CODE_RAY, RAY), (CODE_RAY_A16, RAY_A16), (CODE_FLAT, FLAT),
                          (CODE_GROUPS, RAY_GROUPS)):
            self.qt.write_mem(self.pa + off, struct.pack('<%dI' % len(code), *code))
        self.rng = random.Random(11)

    def buffer(self, off, stride):
        at = self.va + off
        return [at & 0xffffffff, at >> 32 | stride << 16, 2048, 0x14fac]

    def bvh(self, sort=1, barycentrics=1):
        at = self.va + NODES >> 8
        return [at & 0xffffffff, at >> 32 | sort << 31, 0x7ff, 8 << 28 | barycentrics << 24]

    def run_code(self, code, descriptor, groups=1):
        self.count += 1
        size = groups * LANES * 16
        self.qt.write_mem(self.pa + OUT, b'\x55' * size)
        words = self.set_sh(0x2e07, LANES, 1, 1)
        words += self.set_sh(0x2e0c, (self.va + code) >> 8, 0)
        words += self.set_sh(0x2e13, 12 << 1 | 1 << 7 | 1 << 15)     # 12 user SGPRs, TGID_X, LDS
        words += self.set_sh(0x2e40, *self.buffer(RAYS, 64), *descriptor, *self.buffer(OUT, 16))
        self.fenced(words + pkt3(0x15, [groups, 1, 1, 0x8005]))
        raw = self.qt.read_mem(self.pa + OUT, size)
        return [raw[i:i + 16] for i in range(0, len(raw), 16)]

    def trace(self, node, rays, a16=False, **kw):
        raw = b''
        for extent, org, d in rays:
            tail = [*d, *map(inverse, d)]
            ray = struct.pack('<I4f', node, extent, *org)
            ray += struct.pack('<6e' if a16 else '<6f', *tail)
            raw += ray.ljust(64, b'\0')
        self.qt.write_mem(self.pa + RAYS, raw)
        if len(rays) > LANES:
            return self.run_code(CODE_GROUPS, self.bvh(**kw), len(rays) // LANES)
        return self.run_code(CODE_RAY_A16 if a16 else CODE_RAY, self.bvh(**kw))

    def rays(self, extent=100.0, half=False):
        out = []
        for i in range(LANES):
            org = [f32(self.rng.uniform(-6, 6)) for _ in range(3)]
            to = [self.rng.uniform(-2, 2) for _ in range(3)]
            d = [f32(b - a) for a, b in zip(org, to)]
            if i % 8 == 7:
                d = [0.0, 0.0, self.rng.choice((-1.0, 1.0))]
                org[:2] = to[:2] = [f32(v) for v in to[:2]]
            if half:                    # powers of two: exact inverses
                d = [self.rng.choice((-2.0, -1.0, -.5, .5, 1.0, 2.0)) for _ in d]
                org = [f32(b - 3 * a) for a, b in zip(d, to)]
            out.append((extent, org, d))
        return out

    def boxes(self, index, half):
        boxes = []
        for i in range(4):
            low = [self.rng.randrange(-24, 16) / 8 for _ in range(3)]
            boxes.append((low, [v + self.rng.randrange(4, 24) / 8 for v in low]))
        children = [0x100 + i * 8 + 5 for i in range(4)]
        raw = struct.pack('<4I', *children)
        for low, high in boxes:
            raw += struct.pack('<6e' if half else '<6f', *low, *high)
        self.qt.write_mem(self.pa + NODES + index * 64, raw)
        return children, boxes

    def check_boxes(self, half, a16=False):
        index = 6
        children, boxes = self.boxes(index, half)
        node = index << 3 | (4 if half else 5)
        rays = self.rays(half=a16)
        rays[:16] = [(self.rng.uniform(0, 1), o, d) for _, o, d in rays[:16]]
        rays = [(f32(e), o, d) for e, o, d in rays]
        hits = 0
        for sort in (1, 0):
            got = self.trace(node, rays, a16=a16, sort=sort)
            for ray, raw in zip(rays, got):
                dist = [hit_box(ray, *box) for box in boxes]
                at = [i for i in range(4) if dist[i] is not None]
                hits += len(at)
                if sort:
                    at.sort(key=lambda i: dist[i])
                    want = [children[i] for i in at] + [NONE] * (4 - len(at))
                else:
                    want = [children[i] if i in at else NONE for i in range(4)]
                self.assertEqual(struct.unpack('<4I', raw), tuple(want), (ray, dist))
        self.assertGreater(hits, 40)
        self.healthy()

    def test_box32(self):
        self.check_boxes(False)

    def test_box16(self):
        self.check_boxes(True)

    def test_box_half_ray(self):
        self.check_boxes(False, a16=True)

    def test_groups(self):
        """More groups than the interpreter has threads."""
        children, boxes = self.boxes(6, False)
        for _ in range(4):
            rays = [ray for _ in range(24) for ray in self.rays()]
            for ray, raw in zip(rays, self.trace(6 << 3 | 5, rays, sort=0)):
                want = [child if hit_box(ray, *box) is not None else NONE
                        for child, box in zip(children, boxes)]
                self.assertEqual(struct.unpack('<4I', raw), tuple(want), ray)
        self.healthy()

    def test_inactive_children(self):
        """No child, and a box of NaNs."""
        box = [-9.0] * 3 + [9.0] * 3
        raw = struct.pack('<4I', NONE, 0x105, 0x10d, 0x115)
        raw += struct.pack('<24f', *box, *[math.nan] * 6, *box, *box)
        self.qt.write_mem(self.pa + NODES, raw)
        got = self.trace(5, self.rays(), sort=0)
        self.assertEqual({struct.unpack('<4I', v) for v in got}, {(NONE, NONE, 0x10d, 0x115)})
        self.healthy()

    def test_triangles(self):
        """The four triangles of a node, from both sides."""
        points = [[f32(self.rng.uniform(-4, 4)) for _ in range(3)] for _ in range(5)]
        ids = (0b1001, 0b0010, 0b0100, 0b1000)              # which two weights
        raw = struct.pack('<15f4B', *sum(points, []), *ids)
        self.qt.write_mem(self.pa + NODES + 3 * 64, raw)
        hits, signs = 0, set()
        for which, corners in enumerate(TRIANGLES):
            a, b, c = (points[i] for i in corners)
            rays = self.rays()
            for i in range(0, 40):                          # aimed at it
                w = sorted((self.rng.uniform(.02, .98), self.rng.uniform(.02, .98)))
                w = [w[0], w[1] - w[0], 1 - w[1]]
                to = [sum(k * p[j] for k, p in zip(w, (a, b, c))) for j in range(3)]
                org = rays[i][1]
                rays[i] = (100.0, org, [f32(t - o) for t, o in zip(to, org)])
            for mode in (1, 0):
                got = self.trace(3 << 3 | which, rays, barycentrics=mode)
                for ray, out in zip(rays, got):
                    want = hit_triangle(ray, a, b, c)
                    num, det, one, two = struct.unpack('<4f', out)
                    if want is None:
                        self.assertEqual(num, math.inf, ray)
                        self.assertEqual(det, 1.0)
                        self.assertEqual(out[12:], bytes(4))
                        continue
                    hits += 1
                    signs.add(det > 0)
                    self.assertAlmostEqual(num / det, want[0], delta=1e-4 * max(1, want[0]))
                    if mode:
                        for value, k in ((one, ids[which] & 3), (two, ids[which] >> 2)):
                            self.assertAlmostEqual(value / det, want[1][k], delta=1e-4)
                    else:
                        self.assertEqual(struct.unpack('<2I', out[8:]), (ids[which], 1))
        self.assertGreater(hits, 200)
        self.assertEqual(signs, {True, False})
        self.healthy()

    def test_other_nodes(self):
        """Nodes that the program handles itself, and no node at all."""
        for node in (6, 7, NONE, 0x7fffff8 | 5):
            self.assertEqual(set(self.trace(node, self.rays())), {b'\xff' * 16}, hex(node))
        self.healthy()

    def test_flat_windows(self):
        """Every lane has its own private memory; LDS is the group's."""
        got = self.run_code(CODE_FLAT, self.bvh())
        for lane, raw in enumerate(got):
            self.assertEqual(struct.unpack('<4I', raw),
                             (100 + lane, 100 + lane, lane, 100 + lane), lane)
        self.healthy()


def load_tests(loader, _tests, _pattern):
    return unittest.TestSuite(Bvh(name) for name in (
        'test_box32', 'test_box16', 'test_box_half_ray', 'test_groups',
        'test_inactive_children',
        'test_triangles', 'test_other_nodes', 'test_flat_windows'))


if __name__ == '__main__':
    unittest.main()
