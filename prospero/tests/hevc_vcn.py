# SPDX-License-Identifier: MIT
"""HEVC elementary stream to VCN decode messages, as the guest's library does.

Layout: qemu/tree/hw/i386/prospero/gpu_vcn_msg.h.  Parsing and the decoded
picture buffer follow ITU-T H.265.  `python -m prospero.tests.hevc_vcn --make`
rebuilds the fixtures in data/vcn (needs ffmpeg with libx265).
"""
import hashlib
import json
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

DATA = Path(__file__).parent / 'data' / 'vcn'

MSG_BYTES, SCALING_BYTES, CODEC = 0xde8, 0x3e8, 0xe4
CREATE, DECODE, DESTROY = 0, 1, 2
STREAM_HEVC = 0x10

# nal_unit_type
RADL_N, RASL_N, RASL_R, BLA_W_LP, IDR_W_RADL, IDR_N_LP, CRA = 6, 8, 9, 16, 19, 20, 21
VPS_NUT, SPS_NUT, PPS_NUT, EOS_NUT, EOB_NUT = 32, 33, 34, 36, 37
SLICE_TYPES = frozenset(range(10)) | frozenset(range(16, 22))


def split_nals(data):
    """Annex-B stream to NAL units without start codes and trailing zeros."""
    starts = [m.end() for m in re.finditer(rb'\x00\x00\x01', data)]
    ends = [s - 3 for s in starts[1:]] + [len(data)]
    return [n for n in (data[s:e].rstrip(b'\0') for s, e in zip(starts, ends))
            if n]


class BitReader:
    """MSB first over a NAL unit, emulation prevention bytes removed."""

    def __init__(self, nal):
        self.data = nal.replace(b'\x00\x00\x03', b'\x00\x00')
        self.pos = 0

    def u(self, n=1):
        value = 0
        for _ in range(n):
            byte = self.data[self.pos >> 3]
            value = value << 1 | (byte >> (7 - (self.pos & 7)) & 1)
            self.pos += 1
        return value

    def skip(self, n):
        self.pos += n

    def ue(self):
        zeros = 0
        while not self.u():
            zeros += 1
            if zeros > 31:
                raise ValueError('bad Exp-Golomb code')
        return (1 << zeros) - 1 + self.u(zeros)

    def se(self):
        k = self.ue()
        return (k + 1) // 2 if k & 1 else -(k // 2)


# --- scaling lists ----------------------------------------------------------

def _diagonal(n):
    """Raster positions of an n x n block in up-right diagonal scan order."""
    return [y * n + d - y for d in range(2 * n - 1)
            for y in range(min(d, n - 1), -1, -1) if d - y < n]


def _from_raster(text):
    raster = [int(v) for v in text.split()]
    return [raster[p] for p in _diagonal(8)]


# Tables 7-5 and 7-6, written here as raster matrices.
_DEFAULT_8X8 = [_from_raster("""
16 16 16 16 17 18 21 24
16 16 16 16 17 19 22 25
16 16 17 18 20 22 25 29
16 16 18 21 24 27 31 36
17 17 20 24 30 35 41 47
18 19 22 27 35 44 54 65
21 22 25 31 41 54 70 88
24 25 29 36 47 65 88 115"""), _from_raster("""
16 16 16 16 17 18 20 24
16 16 16 17 18 20 24 25
16 16 17 18 20 24 25 28
16 17 18 20 24 25 28 33
17 18 20 24 25 28 33 41
18 20 24 25 28 33 41 54
20 24 25 28 33 41 54 71
24 25 28 33 41 54 71 91""")]


class ScalingLists:
    """lists[sizeId][matrixId] and dc[sizeId][matrixId] (sizeId 2 and 3)."""

    def __init__(self, flat=False):
        self.lists = [[self._default(s, m, flat) for m in range(6)]
                      for s in range(4)]
        self.dc = [[16] * 6 for _ in range(4)]

    @staticmethod
    def _default(size_id, matrix_id, flat):
        if flat or size_id == 0:
            return [16] * (16 if size_id == 0 else 64)
        return list(_DEFAULT_8X8[matrix_id // 3])

    def parse(self, r):
        """scaling_list_data()"""
        for size_id in range(4):
            step = 3 if size_id == 3 else 1
            for matrix_id in range(0, 6, step):
                if not r.u():       # scaling_list_pred_mode_flag
                    delta = r.ue() * step
                    if delta:
                        ref = matrix_id - delta
                        values = list(self.lists[size_id][ref])
                        dc = self.dc[size_id][ref]
                    else:
                        values = self._default(size_id, matrix_id, False)
                        dc = 16
                else:
                    coef, dc, values = 8, 16, []
                    if size_id > 1:
                        coef = dc = r.se() + 8
                    for _ in range(16 if size_id == 0 else 64):
                        coef = (coef + r.se() + 256) % 256
                        values.append(coef)
                self.lists[size_id][matrix_id] = values
                self.dc[size_id][matrix_id] = dc
        return self

    def qmatrix(self):
        """DXVA_Qmatrix_HEVC."""
        out = bytearray()
        for size_id in range(3):
            for values in self.lists[size_id]:
                out += bytes(values)
        out += bytes(self.lists[3][0]) + bytes(self.lists[3][3])
        out += bytes(self.dc[2]) + bytes([self.dc[3][0], self.dc[3][3]])
        return bytes(out)


# --- parameter sets ---------------------------------------------------------

class Params(dict):
    """Syntax elements under their H.265 names."""
    __getattr__ = dict.__getitem__
    __setattr__ = dict.__setitem__


def _read(r, p, kind, *names):
    for name in names:
        p[name] = r.u() if kind == 'u' else getattr(r, kind)()


def _profile_tier_level(r, sub_layers_minus1):
    r.skip(96)
    present = [(r.u(), r.u()) for _ in range(sub_layers_minus1)]
    if sub_layers_minus1:
        r.skip(2 * (8 - sub_layers_minus1))
    for profile, level in present:
        r.skip(88 * profile + 8 * level)


def st_ref_pic_set(r, idx, sets, num_sets):
    """Returns (negative, positive): lists of (DeltaPoc, used_by_curr)."""
    if idx and r.u():       # inter_ref_pic_set_prediction_flag
        delta_idx = r.ue() + 1 if idx == num_sets else 1
        sign = r.u()
        delta_rps = (1 - 2 * sign) * (r.ue() + 1)
        neg, pos = sets[idx - delta_idx]
        deltas = [d for d, _ in neg + pos] + [0]
        flags = []
        for _ in deltas:
            used = r.u()
            flags.append((used, used or r.u()))     # use_delta_flag
        # (7-61), (7-62): the kept pictures, nearest first on each side.
        kept = [(d + delta_rps, used) for d, (used, use) in zip(deltas, flags)
                if use]
        return (sorted((x for x in kept if x[0] < 0), reverse=True),
                sorted(x for x in kept if x[0] > 0))
    num_neg, num_pos = r.ue(), r.ue()
    result = []
    for count, sign in ((num_neg, -1), (num_pos, 1)):
        poc, side = 0, []
        for _ in range(count):
            poc += sign * (r.ue() + 1)
            side.append((poc, r.u()))
        result.append(side)
    return tuple(result)


def parse_sps(nal):
    r, p = BitReader(nal), Params()
    r.skip(16)
    r.skip(4)                                       # sps_video_parameter_set_id
    p.sps_max_sub_layers_minus1 = r.u(3)
    r.skip(1)
    _profile_tier_level(r, p.sps_max_sub_layers_minus1)
    _read(r, p, 'ue', 'sps_id', 'chroma_format_idc')
    p.separate_colour_plane_flag = r.u() if p.chroma_format_idc == 3 else 0
    _read(r, p, 'ue', 'width', 'height')
    window = [r.ue() for _ in range(4)] if r.u() else [0] * 4
    sub_w = 2 if p.chroma_format_idc in (1, 2) else 1
    sub_h = 2 if p.chroma_format_idc == 1 else 1
    left, right, top, bottom = window
    p.crop = (left * sub_w, top * sub_h, p.width - (left + right) * sub_w,
              p.height - (top + bottom) * sub_h)
    _read(r, p, 'ue', 'bit_depth_luma_minus8', 'bit_depth_chroma_minus8',
          'log2_max_pic_order_cnt_lsb_minus4')
    first = 0 if r.u() else p.sps_max_sub_layers_minus1
    for _ in range(first, p.sps_max_sub_layers_minus1 + 1):
        _read(r, p, 'ue', 'sps_max_dec_pic_buffering_minus1',
              'sps_max_num_reorder_pics', 'sps_max_latency_increase_plus1')
    _read(r, p, 'ue', 'log2_min_luma_coding_block_size_minus3',
          'log2_diff_max_min_luma_coding_block_size',
          'log2_min_luma_transform_block_size_minus2',
          'log2_diff_max_min_luma_transform_block_size',
          'max_transform_hierarchy_depth_inter',
          'max_transform_hierarchy_depth_intra')
    _read(r, p, 'u', 'scaling_list_enabled_flag')
    p.scaling = None
    if p.scaling_list_enabled_flag:
        p.scaling = ScalingLists()
        if r.u():
            p.scaling.parse(r)
    _read(r, p, 'u', 'amp_enabled_flag', 'sample_adaptive_offset_enabled_flag',
          'pcm_enabled_flag')
    for name in ('pcm_sample_bit_depth_luma_minus1',
                 'pcm_sample_bit_depth_chroma_minus1',
                 'log2_min_pcm_luma_coding_block_size_minus3',
                 'log2_diff_max_min_pcm_luma_coding_block_size',
                 'pcm_loop_filter_disabled_flag'):
        p[name] = 0
    if p.pcm_enabled_flag:
        p.pcm_sample_bit_depth_luma_minus1 = r.u(4)
        p.pcm_sample_bit_depth_chroma_minus1 = r.u(4)
        _read(r, p, 'ue', 'log2_min_pcm_luma_coding_block_size_minus3',
              'log2_diff_max_min_pcm_luma_coding_block_size')
        p.pcm_loop_filter_disabled_flag = r.u()
    count = r.ue()
    p.st_rps = []
    for i in range(count):
        p.st_rps.append(st_ref_pic_set(r, i, p.st_rps, count))
    _read(r, p, 'u', 'long_term_ref_pics_present_flag')
    p.lt_sps = []
    if p.long_term_ref_pics_present_flag:
        bits = p.log2_max_pic_order_cnt_lsb_minus4 + 4
        p.lt_sps = [(r.u(bits), r.u()) for _ in range(r.ue())]
    _read(r, p, 'u', 'sps_temporal_mvp_enabled_flag',
          'strong_intra_smoothing_enabled_flag')
    return p                        # VUI and extensions are not needed


def parse_pps(nal):
    r, p = BitReader(nal), Params()
    r.skip(16)
    _read(r, p, 'ue', 'pps_id', 'sps_id')
    _read(r, p, 'u', 'dependent_slice_segments_enabled_flag',
          'output_flag_present_flag')
    p.num_extra_slice_header_bits = r.u(3)
    _read(r, p, 'u', 'sign_data_hiding_enabled_flag', 'cabac_init_present_flag')
    _read(r, p, 'ue', 'num_ref_idx_l0_default_active_minus1',
          'num_ref_idx_l1_default_active_minus1')
    p.init_qp_minus26 = r.se()
    _read(r, p, 'u', 'constrained_intra_pred_flag',
          'transform_skip_enabled_flag', 'cu_qp_delta_enabled_flag')
    p.diff_cu_qp_delta_depth = r.ue() if p.cu_qp_delta_enabled_flag else 0
    _read(r, p, 'se', 'pps_cb_qp_offset', 'pps_cr_qp_offset')
    _read(r, p, 'u', 'pps_slice_chroma_qp_offsets_present_flag',
          'weighted_pred_flag', 'weighted_bipred_flag',
          'transquant_bypass_enabled_flag', 'tiles_enabled_flag',
          'entropy_coding_sync_enabled_flag')
    p.num_tile_columns_minus1 = p.num_tile_rows_minus1 = 0
    p.uniform_spacing_flag = p.loop_filter_across_tiles_enabled_flag = 1
    p.column_width_minus1, p.row_height_minus1 = [], []
    if p.tiles_enabled_flag:
        _read(r, p, 'ue', 'num_tile_columns_minus1', 'num_tile_rows_minus1')
        p.uniform_spacing_flag = r.u()
        if not p.uniform_spacing_flag:
            p.column_width_minus1 = [
                r.ue() for _ in range(p.num_tile_columns_minus1)]
            p.row_height_minus1 = [
                r.ue() for _ in range(p.num_tile_rows_minus1)]
        p.loop_filter_across_tiles_enabled_flag = r.u()
    _read(r, p, 'u', 'pps_loop_filter_across_slices_enabled_flag')
    p.deblocking_filter_override_enabled_flag = 0
    p.pps_deblocking_filter_disabled_flag = 0
    p.pps_beta_offset_div2 = p.pps_tc_offset_div2 = 0
    if r.u():                       # deblocking_filter_control_present_flag
        _read(r, p, 'u', 'deblocking_filter_override_enabled_flag',
              'pps_deblocking_filter_disabled_flag')
        if not p.pps_deblocking_filter_disabled_flag:
            _read(r, p, 'se', 'pps_beta_offset_div2', 'pps_tc_offset_div2')
    p.scaling = ScalingLists().parse(r) if r.u() else None
    _read(r, p, 'u', 'lists_modification_present_flag')
    p.log2_parallel_merge_level_minus2 = r.ue()
    _read(r, p, 'u', 'slice_segment_header_extension_present_flag')
    return p


def parse_slice(nal, spss, ppss):
    """slice_segment_header() of a first segment, up to the reference sets."""
    r, h = BitReader(nal), Params()
    r.skip(1)
    h.nal_type = r.u(6)
    r.skip(6)
    h.temporal_id = r.u(3) - 1
    h.first_slice_segment_in_pic_flag = r.u()
    irap = BLA_W_LP <= h.nal_type <= 23
    h.no_output_of_prior_pics_flag = r.u() if irap else 0
    h.pps_id = r.ue()
    if not h.first_slice_segment_in_pic_flag:
        return h
    pps = ppss[h.pps_id]
    sps = spss[pps.sps_id]
    r.skip(pps.num_extra_slice_header_bits)
    h.slice_type = r.ue()
    h.pic_output_flag = r.u() if pps.output_flag_present_flag else 1
    if sps.separate_colour_plane_flag:
        r.skip(2)
    h.lsb, h.st_rps, h.lt = 0, ([], []), []
    h.num_delta_pocs_ref_rps_idx = h.st_rps_bits = 0
    if h.nal_type in (IDR_W_RADL, IDR_N_LP):
        return h
    bits = sps.log2_max_pic_order_cnt_lsb_minus4 + 4
    h.lsb = r.u(bits)
    count = len(sps.st_rps)
    if not r.u():                   # short_term_ref_pic_set_sps_flag
        start = r.pos
        peek = BitReader(nal)
        peek.pos = start
        if count and peek.u():      # inter_ref_pic_set_prediction_flag
            ref = count - (peek.ue() + 1)
            h.num_delta_pocs_ref_rps_idx = sum(map(len, sps.st_rps[ref]))
        h.st_rps = st_ref_pic_set(r, count, sps.st_rps, count)
        h.st_rps_bits = r.pos - start
    else:
        h.st_rps = sps.st_rps[r.u((count - 1).bit_length()) if count > 1 else 0]
    if sps.long_term_ref_pics_present_flag:
        num_sps = r.ue() if sps.lt_sps else 0
        num_pics = r.ue()
        cycle = 0
        for i in range(num_sps + num_pics):
            if i < num_sps:
                idx = (r.u((len(sps.lt_sps) - 1).bit_length())
                       if len(sps.lt_sps) > 1 else 0)
                lsb, used = sps.lt_sps[idx]
            else:
                lsb, used = r.u(bits), r.u()
            if i == num_sps:
                cycle = 0
            present = r.u()         # delta_poc_msb_present_flag
            if present:
                cycle += r.ue()
            # (lsb, used, DeltaPocMsbCycleLt or None)
            h.lt.append((lsb, used, cycle if present else None))
    return h


# --- messages ---------------------------------------------------------------

def _message(msg_type, handle, feedback_number=0):
    msg = bytearray(MSG_BYTES)
    struct.pack_into('<4I', msg, 0, MSG_BYTES, msg_type, handle,
                     feedback_number)
    return msg


def create_message(handle, width, height):
    msg = _message(CREATE, handle)
    struct.pack_into('<I', msg, 0x10, STREAM_HEVC)
    struct.pack_into('<2I', msg, 0x1c, width, height)
    return bytes(msg)


def destroy_message(handle):
    return bytes(_message(DESTROY, handle))


def _tile_sizes(explicit, count_minus1, ctbs, uniform):
    """column_width_minus1 or row_height_minus1 of all but the last tile."""
    if not uniform:
        return explicit
    n = count_minus1 + 1
    return [(i + 1) * ctbs // n - i * ctbs // n - 1 for i in range(count_minus1)]


class Picture:
    """One coded picture.

    refs maps each DPB index in ref_pic_list to its POC.  output is
    PicOutputFlag; output_index is the position in output order, filled in as
    pictures() advances, and stays None for a picture that is never output.
    (cvs, poc) sorts into output order.
    """

    def __init__(self, header, sps, pps):
        self.header, self.sps, self.pps = header, sps, pps
        self.nal_type = header.nal_type
        self.temporal_id = header.temporal_id
        self.output = bool(header.pic_output_flag)
        self.output_index = None
        self.width, self.height, self.crop = sps.width, sps.height, sps.crop
        self.bit_depth = sps.bit_depth_luma_minus8 + 8
        self.bit_depth_chroma = sps.bit_depth_chroma_minus8 + 8
        self.num_delta_pocs_ref_rps_idx = header.num_delta_pocs_ref_rps_idx
        self.st_rps_bits = header.st_rps_bits
        self.slices = []

    @property
    def lists(self):
        if not self.sps.scaling_list_enabled_flag:
            return ScalingLists(flat=True)
        return self.pps.scaling or self.sps.scaling

    @property
    def scaling(self):
        return self.lists.qmatrix()

    @property
    def bitstream(self):
        return b''.join(b'\0\0\1' + nal for nal in self.slices)

    def sps_info_flags(self):
        s = self.sps
        flags = (s.scaling_list_enabled_flag, s.amp_enabled_flag,
                 s.sample_adaptive_offset_enabled_flag, s.pcm_enabled_flag,
                 s.pcm_loop_filter_disabled_flag,
                 s.long_term_ref_pics_present_flag,
                 s.sps_temporal_mvp_enabled_flag,
                 s.strong_intra_smoothing_enabled_flag,
                 s.separate_colour_plane_flag)
        return sum(bool(v) << i for i, v in enumerate(flags))

    def pps_info_flags(self):
        p = self.pps
        flags = (p.dependent_slice_segments_enabled_flag,
                 p.output_flag_present_flag, p.sign_data_hiding_enabled_flag,
                 p.cabac_init_present_flag, p.constrained_intra_pred_flag,
                 p.transform_skip_enabled_flag, p.cu_qp_delta_enabled_flag,
                 p.pps_slice_chroma_qp_offsets_present_flag,
                 p.weighted_pred_flag, p.weighted_bipred_flag,
                 p.transquant_bypass_enabled_flag, p.tiles_enabled_flag,
                 p.entropy_coding_sync_enabled_flag, p.uniform_spacing_flag,
                 p.loop_filter_across_tiles_enabled_flag,
                 p.pps_loop_filter_across_slices_enabled_flag,
                 p.deblocking_filter_override_enabled_flag,
                 p.pps_deblocking_filter_disabled_flag,
                 p.lists_modification_present_flag,
                 p.slice_segment_header_extension_present_flag)
        return sum(bool(v) << i for i, v in enumerate(flags))

    def codec_message(self, msb_mode):
        """VcnHevcMsg"""
        s, p = self.sps, self.pps
        ctb = 1 << (s.log2_min_luma_coding_block_size_minus3 + 3 +
                    s.log2_diff_max_min_luma_coding_block_size)
        columns = _tile_sizes(p.column_width_minus1, p.num_tile_columns_minus1,
                              -(-s.width // ctb), p.uniform_spacing_flag)
        rows = _tile_sizes(p.row_height_minus1, p.num_tile_rows_minus1,
                           -(-s.height // ctb), p.uniform_spacing_flag)
        out = bytearray(0xf4)
        struct.pack_into(
            '<2I16B4B4b4B', out, 0,
            self.sps_info_flags(), self.pps_info_flags(),
            s.chroma_format_idc, s.bit_depth_luma_minus8,
            s.bit_depth_chroma_minus8, s.log2_max_pic_order_cnt_lsb_minus4,
            s.sps_max_dec_pic_buffering_minus1,
            s.log2_min_luma_coding_block_size_minus3,
            s.log2_diff_max_min_luma_coding_block_size,
            s.log2_min_luma_transform_block_size_minus2,
            s.log2_diff_max_min_luma_transform_block_size,
            s.max_transform_hierarchy_depth_inter,
            s.max_transform_hierarchy_depth_intra,
            s.pcm_sample_bit_depth_luma_minus1,
            s.pcm_sample_bit_depth_chroma_minus1,
            s.log2_min_pcm_luma_coding_block_size_minus3,
            s.log2_diff_max_min_pcm_luma_coding_block_size,
            p.num_extra_slice_header_bits,
            len(s.st_rps), len(s.lt_sps),
            p.num_ref_idx_l0_default_active_minus1,
            p.num_ref_idx_l1_default_active_minus1,
            p.pps_cb_qp_offset, p.pps_cr_qp_offset,
            p.pps_beta_offset_div2, p.pps_tc_offset_div2,
            p.diff_cu_qp_delta_depth, p.num_tile_columns_minus1,
            p.num_tile_rows_minus1, p.log2_parallel_merge_level_minus2)
        struct.pack_into(f'<{len(columns)}H', out, 0x24, *columns)
        struct.pack_into(f'<{len(rows)}H', out, 0x4a, *rows)
        struct.pack_into('<bBBxi', out, 0x74, p.init_qp_minus26,
                         self.num_delta_pocs_ref_rps_idx, self.curr_idx,
                         self.poc)
        out[0x7c:0x8c] = bytes(self.ref_pic_list).ljust(16, b'\xff')
        struct.pack_into(f'<{len(self.ref_pic_list)}i', out, 0x8c,
                         *[self.refs[i] for i in self.ref_pic_list])
        for offset, positions in ((0xcc, self.st_curr_before),
                                  (0xd4, self.st_curr_after),
                                  (0xdc, self.lt_curr)):
            out[offset:offset + 8] = bytes(positions).ljust(8, b'\xff')
        lists = self.lists
        sublayer_non_ref = self.nal_type < 16 and not self.nal_type & 1
        deep = self.bit_depth > 8
        msb = deep if msb_mode is None else msb_mode
        out[0xe4:0xf0] = bytes(lists.dc[2] + [lists.dc[3][0], lists.dc[3][3],
                                              self.temporal_id,
                                              sublayer_non_ref, deep, msb])
        return bytes(out)

    def message(self, *, handle, feedback_number, dt_pitch, dt_chroma,
                dt_luma=0, tiling=0, array=0, msb_mode=None, stale_codes=0):
        """msb_mode None: high bits for streams deeper than 8 bit.

        stale_codes: start codes ahead of this picture's data in the guest's
        buffer; 0 when self.bitstream is at its start.
        """
        msg = _message(DECODE, handle, feedback_number)
        struct.pack_into('<I', msg, 0x10, STREAM_HEVC)
        struct.pack_into('<2I', msg, 0x18, self.width, self.height)
        struct.pack_into('<I', msg, 0x58, (len(self.bitstream) + 63) & ~63)
        struct.pack_into('<3I', msg, 0x70, dt_pitch, tiling, array)
        struct.pack_into('<I', msg, 0x80, dt_luma)
        struct.pack_into('<I', msg, 0x88, dt_chroma)
        struct.pack_into('<I', msg, 0x98, stale_codes)
        codec = self.codec_message(msb_mode)
        msg[CODEC:CODEC + len(codec)] = codec
        return bytes(msg)


# --- decoding process -------------------------------------------------------

class _Frame:
    def __init__(self, pic):
        self.pic, self.poc = pic, pic.poc
        self.ref, self.long_term = True, False
        self.waiting, self.latency = pic.output, 0


class _Dpb:
    def __init__(self):
        self.frames = {}                # DPB index -> _Frame
        self.outputs = 0
        self.cvs = -1
        self.prev_tid0 = 0              # PicOrderCntVal of prevTid0Pic
        self.first = True               # at the start or after end of sequence
        self.skip_rasl = True

    def bump(self):
        idx = min((i for i, f in self.frames.items() if f.waiting),
                  key=lambda i: self.frames[i].poc)
        frame = self.frames[idx]
        frame.waiting = False
        frame.pic.output_index = self.outputs
        self.outputs += 1
        if not frame.ref:
            del self.frames[idx]

    def waiting(self):
        return [f for f in self.frames.values() if f.waiting]

    def flush(self):
        while self.waiting():
            self.bump()
        self.frames.clear()

    def decode(self, pic):
        """Runs 8.1 to 8.3 and C.5.2; False if the picture is skipped."""
        h, sps, kind = pic.header, pic.sps, pic.nal_type
        irap = BLA_W_LP <= kind <= 23
        no_rasl = irap and (self.first or kind < CRA)
        if irap:
            self.skip_rasl = no_rasl
        elif self.first or (kind in (RASL_N, RASL_R) and self.skip_rasl):
            return False
        self.first = False

        max_lsb = 1 << (sps.log2_max_pic_order_cnt_lsb_minus4 + 4)
        msb = 0
        if not no_rasl:
            prev_lsb = self.prev_tid0 & (max_lsb - 1)
            msb = self.prev_tid0 - prev_lsb
            if h.lsb < prev_lsb and prev_lsb - h.lsb >= max_lsb // 2:
                msb += max_lsb
            elif h.lsb > prev_lsb and h.lsb - prev_lsb > max_lsb // 2:
                msb -= max_lsb
        pic.poc = msb + h.lsb
        sublayer_non_ref = kind < 16 and not kind & 1
        if (h.temporal_id == 0 and not RADL_N <= kind <= RASL_R and
                not sublayer_non_ref):
            self.prev_tid0 = pic.poc

        sets = self._reference_sets(pic, max_lsb, no_rasl)
        if no_rasl:
            self.cvs += 1
            # C.5.2.2; NoOutputOfPriorPicsFlag is inferred 1 for a CRA.
            if kind == CRA or h.no_output_of_prior_pics_flag:
                self.frames.clear()
            else:
                self.flush()
        else:
            for i in [i for i, f in self.frames.items()
                      if not (f.ref or f.waiting)]:
                del self.frames[i]
            while self.waiting() and (self._late(sps) or len(self.frames) >
                                      sps.sps_max_dec_pic_buffering_minus1):
                self.bump()
        pic.cvs = self.cvs

        pic.curr_idx = next((i for i in range(16) if i not in self.frames), None)
        if pic.curr_idx is None:
            raise ValueError('decoded picture buffer is full')
        self._describe(pic, sets)

        for frame in self.waiting():
            frame.latency += 1
        self.frames[pic.curr_idx] = _Frame(pic)
        while self.waiting() and self._late(sps):
            self.bump()
        return True

    def _late(self, sps):
        waiting = self.waiting()
        limit = sps.sps_max_latency_increase_plus1
        return (len(waiting) > sps.sps_max_num_reorder_pics or
                bool(limit) and any(
                    f.latency >= sps.sps_max_num_reorder_pics + limit - 1
                    for f in waiting))

    def _reference_sets(self, pic, max_lsb, no_rasl):
        """8.3.2: DPB indices for before, after, lt and the Foll pictures."""
        if no_rasl:
            for frame in self.frames.values():
                frame.ref = False
            return [], [], [], []
        h = pic.header
        refs = {i: f for i, f in self.frames.items() if f.ref}

        def find(match, used):
            idx = next((i for i, f in refs.items() if match(f)), None)
            if idx is None and used:
                raise ValueError(f'POC {pic.poc}: missing reference picture')
            return idx

        lt, foll, long_term = [], [], []
        for lsb, used, cycle in h.lt:
            if cycle is None:
                idx = find(lambda f: f.poc & (max_lsb - 1) == lsb, used)
            else:
                poc = pic.poc - cycle * max_lsb - h.lsb + lsb
                idx = find(lambda f: f.poc == poc, used)
            if idx is not None:
                long_term.append(idx)
                (lt if used else foll).append(idx)
        short = []
        for side in h.st_rps:
            curr = []
            for delta, used in side:
                idx = find(lambda f: not f.long_term and
                           f.poc == pic.poc + delta, used)
                if idx is not None:
                    (curr if used else foll).append(idx)
            short.append(curr)
        keep = set(short[0] + short[1] + lt + foll)
        for i, frame in refs.items():
            frame.ref = i in keep
            frame.long_term = i in long_term
        return short[0], short[1], lt, foll

    def _describe(self, pic, sets):
        before, after, lt, foll = sets
        pic.ref_pic_list = sorted(before + after + lt + foll)
        pic.refs = {i: self.frames[i].poc for i in pic.ref_pic_list}
        pic.st_curr_before, pic.st_curr_after, pic.lt_curr = (
            [pic.ref_pic_list.index(i) for i in s] for s in (before, after, lt))


def pictures(data):
    """Yields a Picture for each decoded picture, in decode order."""
    spss, ppss, dpb = {}, {}, _Dpb()
    current = None
    for nal in split_nals(data):
        kind = nal[0] >> 1 & 63
        if (nal[0] & 1) << 5 | nal[1] >> 3:     # nuh_layer_id
            continue
        if kind == SPS_NUT:
            sps = parse_sps(nal)
            spss[sps.sps_id] = sps
        elif kind == PPS_NUT:
            pps = parse_pps(nal)
            ppss[pps.pps_id] = pps
        elif kind in (EOS_NUT, EOB_NUT):
            dpb.first = True
        elif kind in SLICE_TYPES:
            if nal[2] & 0x80:       # first_slice_segment_in_pic_flag
                if current:
                    yield current
                header = parse_slice(nal, spss, ppss)
                pps = ppss[header.pps_id]
                current = Picture(header, spss[pps.sps_id], pps)
                if not dpb.decode(current):
                    current = None
            if current:
                current.slices.append(nal)
    if current:
        yield current
    dpb.flush()


# --- fixtures ---------------------------------------------------------------

def scaling_file():
    """x265 scaling list file; raster order, some matrices repeated."""
    lines, lists = [], scaling_file_values()
    for name, (values, dc) in lists.items():
        lines.append(name)
        lines.append(','.join(map(str, values)))
        if dc is not None:
            lines.append(f'{name}_DC')
            lines.append(str(dc))
    return '\n'.join(lines) + '\n'


def scaling_file_values():
    """{name: (raster values, DC or None)} in (sizeId, matrixId) order."""
    lists = {}
    for size_id, size in enumerate((4, 8, 16, 32)):
        n = min(size, 8)
        for matrix_id, name in enumerate(
                f'{mode}{size}X{size}_{plane}' for mode in ('INTRA', 'INTER')
                for plane in ('LUMA', 'CHROMAU', 'CHROMAV')):
            if size == 32 and matrix_id % 3:
                continue
            seed = matrix_id - (matrix_id % 3 == 2)     # Cr repeats Cb
            values = [8 + size_id + 2 * seed + (i % n) * 2 + i // n * 3
                      for i in range(n * n)]
            lists[name] = values, 10 + size_id + seed if size > 8 else None
    return lists


# name: (lavfi source, frames, pixel format, x265 parameters)
# NVIDIA's decoder takes no picture below 144x144, and its lossless coding
# units differ from FFmpeg's software decoder, so no clip has either.
CLIPS = {
    'main_b': (
        'testsrc2=size=416x240:rate=24,fade=in:0:20', 24, 'yuv420p',
        'crf=30:keyint=16:min-keyint=16:scenecut=0:open-gop=0:bframes=4:'
        'b-adapt=0:b-pyramid=1:ref=4:weightp=1:weightb=1:sao=1:rect=1:amp=1'),
    'main10_b': (
        'mandelbrot=size=416x240:rate=24,fade=in:0:14', 18, 'yuv420p10le',
        'crf=32:keyint=48:open-gop=0:bframes=4:b-adapt=0:b-pyramid=1:ref=4:'
        'weightp=1:weightb=1:sao=1:rect=1:amp=1'),
    'main_tools': (
        'testsrc2=size=352x288:rate=24', 30, 'yuv420p',
        'crf=32:keyint=12:min-keyint=12:scenecut=0:open-gop=1:bframes=3:'
        'b-adapt=0:b-pyramid=1:ref=3:slices=4:wpp=1:scaling-list=default:'
        'repeat-headers=1'),
    'main_tskip': (
        'testsrc=size=256x160:rate=24', 8, 'yuv420p',
        'crf=24:bframes=2:ref=2:tskip=1:ctu=32'),
    'main_scaling': (
        'mandelbrot=size=256x160:rate=24', 8, 'yuv420p',
        'crf=26:bframes=2:ref=2:scaling-list=scaling.txt'),
}


def _ffmpeg(args, cwd):
    return subprocess.run(args, cwd=cwd, check=True, capture_output=True).stdout


def make():
    DATA.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, 'scaling.txt').write_text(scaling_file(), newline='\n')
        for name, (source, frames, pix_fmt, params) in CLIPS.items():
            out = f'{name}.hevc'
            encode = [
                'ffmpeg', '-v', 'error', '-y', '-f', 'lavfi', '-i', source,
                '-frames:v', str(frames), '-pix_fmt', pix_fmt,
                '-c:v', 'libx265', '-x265-params',
                params + ':info=0:frame-threads=1:pools=4:log-level=error',
                '-bsf:v', 'filter_units=remove_types=39|40', '-f', 'hevc', out]
            decode = ['ffmpeg', '-v', 'error', '-i', out, '-fps_mode',
                      'passthrough', '-f', 'rawvideo', '-pix_fmt', pix_fmt, '-']
            _ffmpeg(encode, tmp)
            raw = _ffmpeg(decode, tmp)
            stream = Path(tmp, out).read_bytes()
            first = next(pictures(stream))
            width, height = first.crop[2:]
            size = width * height * 3 // 2 * (2 if first.bit_depth > 8 else 1)
            assert len(raw) % size == 0
            info = {
                'width': width, 'height': height, 'depth': first.bit_depth,
                'encode': subprocess.list2cmdline(encode),
                'decode': subprocess.list2cmdline(decode),
                'frames': [hashlib.sha256(raw[i:i + size]).hexdigest()
                           for i in range(0, len(raw), size)]}
            (DATA / out).write_bytes(stream)
            (DATA / f'{name}.json').write_text(
                json.dumps(info, indent=1) + '\n', newline='\n')
            print(f'{out}: {len(stream)} bytes, {len(info["frames"])} frames')


if __name__ == '__main__':
    if sys.argv[1:] != ['--make']:
        sys.exit('usage: python -m prospero.tests.hevc_vcn --make')
    make()
