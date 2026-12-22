# SPDX-License-Identifier: MIT
"""hevc_vcn: parser, decoded picture buffer and message layout."""
import functools
import json
import struct
import unittest

from prospero.tests import hevc_vcn as hevc


@functools.cache
def clip(name):
    info = json.loads((hevc.DATA / f'{name}.json').read_text())
    data = (hevc.DATA / f'{name}.hevc').read_bytes()
    return info, data, list(hevc.pictures(data))


def message(pic):
    pitch = (pic.width + 255) & ~255
    deep = 2 if pic.bit_depth > 8 else 1
    return pic.message(handle=7, feedback_number=9, dt_pitch=pitch,
                       dt_chroma=pitch * pic.height * deep)


def u32(msg, offset):
    return struct.unpack_from('<I', msg, offset)[0]


# --- hand written streams, for what x265 does not produce --------------------

class Bits:
    def __init__(self):
        self.bits = ''

    def u(self, value, n=1):
        self.bits += format(value, f'0{n}b') if n else ''
        return self

    def ue(self, *values):
        for v in values:
            self.bits += '0' * ((v + 1).bit_length() - 1) + format(v + 1, 'b')
        return self

    def se(self, *values):
        for v in values:
            self.ue(2 * v - 1 if v > 0 else -2 * v)
        return self

    def nal(self, kind):
        bits = self.bits + '1'
        bits += '0' * (-len(bits) % 8)
        out, zeros = bytearray([kind << 1, 1]), 0
        for byte in int(bits, 2).to_bytes(len(bits) // 8, 'big'):
            if zeros >= 2 and byte <= 3:
                out.append(3)
                zeros = 0
            out.append(byte)
            zeros = 0 if byte else zeros + 1
        return bytes(out)


def scaling_data(w):
    """Flat defaults, but for two 4x4 and two 16x16 lists."""
    for size_id in range(4):
        for matrix_id in range(0, 6, 3 if size_id == 3 else 1):
            if (size_id, matrix_id) == (0, 0):
                w.u(1).se(12, *[0] * 15)        # all 20
            elif (size_id, matrix_id) == (2, 0):
                w.u(1).se(30 - 8, 10, *[0] * 63)  # DC 30, then all 40
            elif (size_id, matrix_id) in ((0, 1), (2, 2)):
                w.u(0).ue(matrix_id)            # copy of matrix 0
            else:
                w.u(0).ue(0)                    # default
    return w


def profile(w):
    return w.u(1, 8).u(0x60000000, 32).u(9, 4).u(0, 44).u(120, 8)


def vps_nal():
    w = Bits().u(0, 4).u(3, 2).u(0, 6).u(0, 3).u(1).u(0xffff, 16)
    return profile(w).u(1).ue(5, 0, 0).u(0, 6).ue(0).u(0).u(0).nal(32)


def sps_nal():
    w = profile(Bits().u(0, 4).u(0, 3).u(1))
    w.ue(0, 1, 416, 240).u(0).ue(0, 0, 0)       # 16 values of POC LSB
    w.u(1).ue(5, 0, 0)
    w.ue(0, 3, 0, 3, 0, 0)
    w.u(1).u(1)
    scaling_data(w)
    w.u(0).u(0)                                 # amp, sao
    w.u(1).u(7, 4).u(7, 4).ue(0, 2).u(1)        # pcm
    w.ue(2)                                     # short term sets
    w.ue(1, 0, 0).u(1)                          # {-1}
    w.u(1).u(1).ue(0).u(1).u(1)                 # predicted: {-1, -2}
    w.u(1).ue(1).u(0, 4).u(1)                   # long term: LSB 0, used
    w.u(0).u(0).u(0).u(0)
    return w.nal(33)


def pps_nal(uniform):
    w = Bits().ue(0, 0).u(0).u(0).u(0, 3).u(0).u(0).ue(0, 0).se(-3)
    w.u(0).u(0).u(0).se(2, -2).u(0).u(0).u(0).u(0)
    w.u(1).u(0).ue(2, 1).u(uniform)             # 3 x 2 tiles
    if not uniform:
        w.ue(0, 2, 1)
    w.u(0).u(0).u(0).u(0).u(0).ue(1).u(0).u(0)
    return w.nal(34)


def slice_nal(poc, sets=None, lt_cycle=None):
    """I slice; sets: 'sps1' or 'inter' (own set, predicted from set 1)."""
    if poc == 0:
        w = Bits().u(1).u(0).ue(0, 2)
    else:
        w = Bits().u(1).ue(0, 2).u(poc % 16, 4)
        if sets == 'sps1':
            w.u(1).u(1)
        elif sets == 'sps0':
            w.u(1).u(0)
        else:       # from set 1 by -1: {-1, -2, -3}, the last one unused
            w.u(0).u(1).ue(0).u(1).ue(0).u(1).u(0).u(1).u(1)
        if poc < 4:
            w.ue(0, 0)
        elif lt_cycle is None:
            w.ue(1, 0).u(0)                     # the SPS candidate
        else:
            w.ue(0, 1).u(0, 4).u(1).u(1).ue(lt_cycle)
    w.se(0).ue(0)
    return w.nal(19 if poc == 0 else 1) + b'\xab'


def synthetic(uniform=0):
    slices = [slice_nal(0), slice_nal(1, 'sps0'), slice_nal(2, 'sps1'),
              slice_nal(3, 'inter')]
    slices += [slice_nal(p, 'sps0', p // 16 if p >= 16 else None)
               for p in range(4, 40)]
    return b''.join(b'\0\0\0\1' + n for n in
                    [vps_nal(), sps_nal(), pps_nal(uniform)] + slices)


class TestSynthetic(unittest.TestCase):
    def setUp(self):
        self.pics = list(hevc.pictures(synthetic()))

    def test_long_term_reference_across_poc_wrap(self):
        self.assertEqual([p.poc for p in self.pics], list(range(40)))
        for pic in self.pics[4:]:
            self.assertEqual(pic.refs[0], 0)
            self.assertEqual(pic.ref_pic_list[pic.lt_curr[0]], 0)
            self.assertEqual(len(pic.st_curr_before), 1)
            self.assertNotEqual(pic.curr_idx, 0)

    def test_short_term_sets_predicted_from_others(self):
        sps = self.pics[0].sps
        self.assertEqual(sps.st_rps, [([(-1, 1)], []),
                                      ([(-1, 1), (-2, 1)], [])])
        inter = self.pics[3]
        self.assertEqual(inter.header.st_rps,
                         ([(-1, 1), (-2, 1), (-3, 0)], []))
        self.assertEqual(inter.num_delta_pocs_ref_rps_idx, 2)
        self.assertEqual([inter.refs[inter.ref_pic_list[p]]
                          for p in inter.st_curr_before], [2, 1])
        self.assertEqual(sorted(inter.refs.values()), [0, 1, 2])  # Foll too
        self.assertEqual(self.pics[2].num_delta_pocs_ref_rps_idx, 0)

    def test_message_of_pcm_long_term_tiles(self):
        msg = message(self.pics[4])
        flags = u32(msg, 0xe4)
        self.assertEqual(flags, 1 | 8 | 16 | 32)
        self.assertEqual(msg[0xe4 + 0x13:0xe4 + 0x19],
                         bytes([7, 7, 0, 2, 0, 2]))
        self.assertEqual(struct.unpack_from('<bb', msg, 0xe4 + 0x1c), (2, -2))
        self.assertEqual(struct.unpack_from('<b', msg, 0xe4 + 0x74), (-3,))
        self.assertEqual(msg[0xe4 + 0x21:0xe4 + 0x23], bytes([2, 1]))
        self.assertEqual(struct.unpack_from('<3H', msg, 0xe4 + 0x24), (0, 2, 0))
        self.assertEqual(struct.unpack_from('<2H', msg, 0xe4 + 0x4a), (1, 0))
        self.assertFalse(u32(msg, 0xe8) & 1 << 13)

    def test_uniform_tiles(self):
        msg = message(next(hevc.pictures(synthetic(uniform=1))))
        self.assertTrue(u32(msg, 0xe8) & 1 << 13)
        # 7 x 4 coding tree blocks of 64: columns 2, 2, 3 and rows 2, 2
        self.assertEqual(struct.unpack_from('<3H', msg, 0xe4 + 0x24), (1, 1, 0))
        self.assertEqual(struct.unpack_from('<2H', msg, 0xe4 + 0x4a), (1, 0))

    def test_scaling_prediction_and_dc(self):
        q = self.pics[0].scaling
        self.assertEqual(q[:32], bytes([20]) * 32)          # 4x4 0 and 1
        self.assertEqual(q[32:96], bytes([16]) * 64)
        self.assertEqual(q[480:544], bytes([40]) * 64)      # 16x16 0
        self.assertEqual(q[608:672], bytes([40]) * 64)      # 16x16 2 = 0
        self.assertEqual(q[544:608], q[96:160])             # default intra
        self.assertEqual(q[992:], bytes([30, 16, 30, 16, 16, 16, 16, 16]))
        msg = message(self.pics[0])
        self.assertEqual(msg[0xe4 + 0xe4:0xe4 + 0xec], q[992:])


class TestPrimitives(unittest.TestCase):
    def test_exp_golomb(self):
        w = Bits().ue(0, 1, 2, 3, 254, 2 ** 20).se(0, 1, -1, 7, -300)
        r = hevc.BitReader(w.nal(1))
        r.skip(16)
        self.assertEqual([r.ue() for _ in range(6)],
                         [0, 1, 2, 3, 254, 2 ** 20])
        self.assertEqual([r.se() for _ in range(5)], [0, 1, -1, 7, -300])

    def test_emulation_prevention_and_nal_split(self):
        r = hevc.BitReader(bytes.fromhex('000003000003 01'))
        self.assertEqual(r.u(40), 1)
        data = bytes.fromhex('00000001 4001aa 0000 000001 4201bb 000000')
        self.assertEqual(hevc.split_nals(data),
                         [b'\x40\x01\xaa', b'\x42\x01\xbb'])

    def test_default_scaling_lists(self):
        q = hevc.ScalingLists().qmatrix()
        self.assertEqual(len(q), hevc.SCALING_BYTES)
        intra, inter = q[96:160], q[96 + 192:160 + 192]
        self.assertEqual((intra[0], intra[-1], inter[-1]), (16, 115, 91))
        self.assertEqual(q[-8 - 128:-8 - 64], intra)
        self.assertEqual(q[-8 - 64:-8], inter)
        self.assertEqual(hevc.ScalingLists(flat=True).qmatrix(),
                         bytes([16]) * 1000)

    def test_create_and_destroy(self):
        msg = hevc.create_message(5, 1920, 1080)
        self.assertEqual(len(msg), 0xde8)
        self.assertEqual(struct.unpack_from('<9I', msg),
                         (0xde8, 0, 5, 0, 0x10, 0, 0, 1920, 1080))
        msg = hevc.destroy_message(5)
        self.assertEqual((len(msg), struct.unpack_from('<4I', msg)),
                         (0xde8, (0xde8, 2, 5, 0)))


class TestClips(unittest.TestCase):
    def test_pictures_and_output_order(self):
        reordered = 0
        for name in hevc.CLIPS:
            with self.subTest(name=name):
                info, _, pics = clip(name)
                self.assertEqual(len(pics), len(info['frames']))
                self.assertEqual((pics[0].crop[2], pics[0].crop[3],
                                  pics[0].bit_depth),
                                 (info['width'], info['height'],
                                  info['depth']))
                keys = [(p.cvs, p.poc) for p in pics]
                self.assertEqual(len(set(keys)), len(keys))
                order = sorted(pics, key=lambda p: (p.cvs, p.poc))
                self.assertEqual([p.output_index for p in order],
                                 list(range(len(pics))))
                reordered += order != pics
        self.assertTrue(reordered)

    def check_references(self, pics):
        held = {}                                   # DPB index -> picture
        for pic in pics:
            self.assertNotIn(pic.curr_idx, pic.ref_pic_list)
            msg = message(pic)
            codec = msg[0xe4:]
            listed = codec[0x7c:0x8c]
            pocs = struct.unpack_from('<16i', codec, 0x8c)
            for offset, side, used in ((0xcc, -1, pic.header.st_rps[0]),
                                       (0xd4, 1, pic.header.st_rps[1])):
                found = []
                for at in codec[offset:offset + 8]:
                    if at == 0xff:
                        continue
                    ref = held[listed[at]]
                    self.assertEqual((ref.poc, ref.cvs), (pocs[at], pic.cvs))
                    self.assertGreater((ref.poc - pic.poc) * side, 0)
                    found.append(ref.poc - pic.poc)
                self.assertEqual(found, [d for d, u in used if u])
            for index, poc in zip(listed, pocs):
                if index != 0xff:
                    self.assertEqual(held[index].poc, poc)
            held[pic.curr_idx] = pic

    def test_references_are_in_the_buffer(self):
        for name in hevc.CLIPS:
            with self.subTest(name=name):
                self.check_references(clip(name)[2])

    def test_rasl_pictures_are_dropped_after_a_cra_start(self):
        _, data, pics = clip('main_tools')
        nals = hevc.split_nals(data)
        cra = next(i for i, n in enumerate(nals) if n[0] >> 1 == hevc.CRA)
        start = max(i for i in range(cra) if nals[i][0] >> 1 == hevc.VPS_NUT)
        cut = list(hevc.pictures(b''.join(b'\0\0\1' + n
                                          for n in nals[start:])))
        first, second = [i for i, p in enumerate(pics)
                         if p.nal_type == hevc.CRA][:2]
        # Only the RASL pictures of the CRA the stream starts at go away.
        expected = [p.poc for i, p in enumerate(pics) if i >= first and
                    (i > second or p.nal_type not in (hevc.RASL_N,
                                                      hevc.RASL_R))]
        self.assertLess(len(expected), len(pics) - first)
        self.assertEqual([p.poc for p in cut], expected)
        self.check_references(cut)

    def test_message_fields(self):
        info, _, pics = clip('main_b')
        msg = message(pics[1])
        self.assertEqual(len(msg), hevc.MSG_BYTES)
        self.assertEqual([u32(msg, o) for o in (0, 4, 8, 0xc, 0x10, 0x18, 0x1c)],
                         [0xde8, 1, 7, 9, 0x10, 416, 240])
        self.assertEqual(u32(msg, 0x58), (len(pics[1].bitstream) + 63) // 64 * 64)
        self.assertEqual([u32(msg, o) for o in (0x70, 0x74, 0x80, 0x88, 0x98)],
                         [512, 0, 0, 512 * 240, 0])
        codec = msg[0xe4:]
        # AMP, SAO, temporal MVP, strong intra smoothing
        self.assertEqual(u32(codec, 0), 2 | 4 | 64 | 128)
        self.assertTrue(u32(codec, 4) & 1 << 8 and u32(codec, 4) & 1 << 9)
        self.assertEqual(codec[8:12], bytes([1, 0, 0, 4]))
        # 64 x 64 coding tree blocks down to 8 x 8
        self.assertEqual(codec[13:15], bytes([0, 3]))
        self.assertEqual(struct.unpack_from('<i', codec, 0x78)[0], pics[1].poc)
        self.assertEqual(codec[0x76], pics[1].curr_idx)
        self.assertEqual(codec[0xee:0xf4], bytes(6))

    def test_tools_of_each_clip(self):
        tools = clip('main_tools')[2]
        self.assertEqual({len(p.slices) for p in tools}, {4})
        self.assertEqual(tools[0].bitstream.count(b'\0\0\1'), 4)
        self.assertTrue(tools[0].pps_info_flags() & 1 << 12)       # WPP
        self.assertEqual(tools[0].scaling,
                         hevc.ScalingLists().qmatrix())
        tskip = clip('main_tskip')[2][0].pps_info_flags()
        self.assertEqual(tskip & (1 << 5 | 1 << 10), 1 << 5)
        deep = message(clip('main10_b')[2][0])
        self.assertEqual(deep[0xe4 + 9:0xe4 + 11], bytes([2, 2]))
        self.assertEqual(deep[0xe4 + 0xee:0xe4 + 0xf0], bytes([1, 1]))

    def test_coded_scaling_lists(self):
        q = clip('main_scaling')[2][0].scaling
        scan8 = [(x, d - x) for d in range(15) for x in range(8)
                 if 0 <= d - x < 8]
        scan4 = [(x, d - x) for d in range(7) for x in range(4)
                 if 0 <= d - x < 4]
        at, dcs = 0, []
        for values, dc in hevc.scaling_file_values().values():
            scan = scan4 if len(values) == 16 else scan8
            n = 4 if len(values) == 16 else 8
            self.assertEqual(list(q[at:at + n * n]),
                             [values[y * n + x] for x, y in scan])
            at += n * n
            if dc is not None:
                dcs.append(dc)
        self.assertEqual((at, list(q[at:])), (992, dcs))


if __name__ == '__main__':
    unittest.main()
