#!/usr/bin/env python3
"""Offline GOW3 texture knowledge-base builder.

The script is intentionally read-only for WAD inputs. It parses the same texture
wrapper/DDS layout used by gowtex, extracts content features, classifies each
texture, learns per-WAD class weights, then consolidates final runtime scoring
weights with a cross-WAD stability penalty.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import os
import statistics
import struct
import time
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable


DEFAULT_INPUT = Path(r"D:\GAMES\EMULATION\ISOs\PS4\CUSA01715\EXEC\WAD\PS4_LE")
DEFAULT_OUTPUT = Path(r"D:\CODING\PROJETOS\GOWviewer\texture_knowledge_base_offline")
VERSION = "gow3_offline_texture_analyzer.v1"

CLASSES = [
    "albedo",
    "normal",
    "normal_dxt5nm",
    "mask",
    "specular_gloss",
    "roughness_like",
    "alpha_mask",
    "ui_sprite",
    "font_glyph",
    "lightmap",
    "lookup_ramp",
    "noise",
    "height_or_displacement",
    "unknown",
]

WEIGHT_KEYS = [
    "mip_consistency",
    "spatial_continuity",
    "normal_validity",
    "alpha_consistency",
    "padding_garbage_penalty",
    "block_repetition_penalty",
]


@dataclass
class TextureRecord:
    asset_id: str
    wad: str
    wad_path: Path
    chunk_index: int
    chunk_offset: int
    payload_offset: int
    dds_offset: int
    source_size: int
    name: str
    wrapper_kind: int
    wrapper_flags: int
    format: str
    width: int
    height: int
    levels: int
    layers: int
    has_alpha: bool
    is_block_compressed: bool
    block_format: str
    dds_size: int
    expected_dds_size: int
    valid: bool
    validation_message: str
    payload: bytes
    dds: bytes
    mip0: bytes
    all_mips: bytes
    file_hash: str
    payload_hash: str
    mip0_hash: str
    all_mips_hash: str


def align16(value: int) -> int:
    return (value + 15) & ~15


def read_c_string(data: bytes) -> str:
    end = data.find(b"\0")
    if end < 0:
        end = len(data)
    return data[:end].decode("ascii", "replace")


def sha1_hex(data: bytes) -> str:
    return hashlib.sha1(data).hexdigest()


def entropy(values: Iterable[int]) -> float:
    counts = Counter(values)
    total = sum(counts.values())
    if total == 0:
        return 0.0
    return -sum((count / total) * math.log2(count / total) for count in counts.values())


def safe_mean(values: list[float]) -> float:
    return statistics.fmean(values) if values else 0.0


def safe_stdev(values: list[float]) -> float:
    return statistics.pstdev(values) if len(values) > 1 else 0.0


def correlation(a: list[float], b: list[float]) -> float:
    if len(a) < 2 or len(a) != len(b):
        return 0.0
    ma = safe_mean(a)
    mb = safe_mean(b)
    sa = math.sqrt(sum((x - ma) ** 2 for x in a))
    sb = math.sqrt(sum((x - mb) ** 2 for x in b))
    if sa == 0.0 or sb == 0.0:
        return 0.0
    return sum((x - ma) * (y - mb) for x, y in zip(a, b)) / (sa * sb)


def unpack_565(value: int) -> tuple[int, int, int]:
    r = ((value >> 11) & 31) * 255 // 31
    g = ((value >> 5) & 63) * 255 // 63
    b = (value & 31) * 255 // 31
    return r, g, b


def decode_bc1_block(block: bytes) -> list[tuple[int, int, int, int]]:
    c0, c1, bits = struct.unpack_from("<HHI", block)
    p0 = unpack_565(c0)
    p1 = unpack_565(c1)
    palette: list[tuple[int, int, int, int]] = [(*p0, 255), (*p1, 255)]
    if c0 > c1:
        palette.append(tuple((2 * p0[i] + p1[i]) // 3 for i in range(3)) + (255,))
        palette.append(tuple((p0[i] + 2 * p1[i]) // 3 for i in range(3)) + (255,))
    else:
        palette.append(tuple((p0[i] + p1[i]) // 2 for i in range(3)) + (255,))
        palette.append((0, 0, 0, 0))
    return [palette[(bits >> (2 * i)) & 3] for i in range(16)]


def decode_bc3_block(block: bytes) -> list[tuple[int, int, int, int]]:
    a0, a1 = block[0], block[1]
    alpha_bits = int.from_bytes(block[2:8], "little")
    alpha = [a0, a1]
    if a0 > a1:
        alpha.extend(((7 - i) * a0 + i * a1) // 7 for i in range(1, 7))
    else:
        alpha.extend(((5 - i) * a0 + i * a1) // 5 for i in range(1, 5))
        alpha.extend([0, 255])
    colors = decode_bc1_block(block[8:16])
    out = []
    for i, (r, g, b, _) in enumerate(colors):
        out.append((r, g, b, alpha[(alpha_bits >> (3 * i)) & 7]))
    return out


def decode_blocks(data: bytes, width: int, height: int, fmt: str) -> list[tuple[int, int, int, int]]:
    pixels = [(0, 0, 0, 0)] * (width * height)
    block_w = max(1, (width + 3) // 4)
    block_h = max(1, (height + 3) // 4)
    block_size = 8 if fmt == "DXT1" else 16
    decoder = decode_bc1_block if fmt == "DXT1" else decode_bc3_block
    for by in range(block_h):
        for bx in range(block_w):
            offset = (by * block_w + bx) * block_size
            if offset + block_size > len(data):
                continue
            block = decoder(data[offset : offset + block_size])
            for y in range(4):
                py = by * 4 + y
                if py >= height:
                    continue
                for x in range(4):
                    px = bx * 4 + x
                    if px < width:
                        pixels[py * width + px] = block[y * 4 + x]
    return pixels


def decode_block_samples(data: bytes, width: int, height: int, fmt: str, max_blocks: int = 256) -> tuple[list[tuple[int, int, int, int]], int, int]:
    block_w = max(1, (width + 3) // 4)
    block_h = max(1, (height + 3) // 4)
    total = block_w * block_h
    block_step = max(1, int(math.sqrt(max(1, total // max_blocks))))
    block_size = 8 if fmt == "DXT1" else 16
    decoder = decode_bc1_block if fmt == "DXT1" else decode_bc3_block
    sample_w = (block_w + block_step - 1) // block_step * 4
    sample_h = (block_h + block_step - 1) // block_step * 4
    pixels: list[tuple[int, int, int, int]] = []
    for by in range(0, block_h, block_step):
        row_blocks: list[tuple[int, int, int, int]] = []
        for bx in range(0, block_w, block_step):
            offset = (by * block_w + bx) * block_size
            if offset + block_size <= len(data):
                row_blocks.extend(decoder(data[offset : offset + block_size]))
            else:
                row_blocks.extend([(0, 0, 0, 0)] * 16)
        for y in range(4):
            pixels.extend(row_blocks[y::4])
    return pixels, max(1, sample_w), max(1, sample_h)


def decode_mip(data: bytes, width: int, height: int, fmt: str) -> list[tuple[int, int, int, int]]:
    if width <= 0 or height <= 0:
        return []
    if fmt in {"DXT1", "DXT5"}:
        return decode_blocks(data, width, height, fmt)
    if fmt == "RGBA8":
        return [tuple(data[i : i + 4]) for i in range(0, min(len(data), width * height * 4), 4)]
    if fmt == "A8":
        return [(255, 255, 255, a) for a in data[: width * height]]
    return []


def decode_mip_sample(data: bytes, width: int, height: int, fmt: str, max_pixels: int = 4096) -> tuple[list[tuple[int, int, int, int]], int, int]:
    if width * height <= max_pixels:
        return decode_mip(data, width, height, fmt), width, height
    if fmt in {"DXT1", "DXT5"}:
        return decode_block_samples(data, width, height, fmt)
    stride = max(1, int(math.sqrt((width * height) / max_pixels)))
    sample_w = (width + stride - 1) // stride
    sample_h = (height + stride - 1) // stride
    pixels = []
    if fmt == "RGBA8":
        for y in range(0, height, stride):
            for x in range(0, width, stride):
                off = (y * width + x) * 4
                if off + 4 <= len(data):
                    pixels.append(tuple(data[off : off + 4]))
    elif fmt == "A8":
        for y in range(0, height, stride):
            for x in range(0, width, stride):
                off = y * width + x
                if off < len(data):
                    pixels.append((255, 255, 255, data[off]))
    return pixels, sample_w, sample_h


def dds_format(header: bytes) -> str:
    fourcc = struct.unpack_from("<I", header, 84)[0]
    pf_flags = struct.unpack_from("<I", header, 80)[0]
    rgb_bits = struct.unpack_from("<I", header, 88)[0]
    r, g, b, a = struct.unpack_from("<IIII", header, 92)
    if pf_flags & 0x4 and fourcc == 0x31545844:
        return "DXT1"
    if pf_flags & 0x4 and fourcc == 0x35545844:
        return "DXT5"
    if rgb_bits == 32 and (r, g, b, a) == (0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000):
        return "RGBA8"
    if rgb_bits == 8 and a == 0x000000FF:
        return "A8"
    return "UNKNOWN"


def mip_size(fmt: str, width: int, height: int) -> int:
    width = max(1, width)
    height = max(1, height)
    if fmt == "DXT1":
        return max(1, (width + 3) // 4) * max(1, (height + 3) // 4) * 8
    if fmt == "DXT5":
        return max(1, (width + 3) // 4) * max(1, (height + 3) // 4) * 16
    if fmt == "RGBA8":
        return width * height * 4
    if fmt == "A8":
        return width * height
    return 0


def mip_layout(fmt: str, width: int, height: int, levels: int, layers: int) -> list[tuple[int, int, int, int, int]]:
    layout = []
    face_chain = 0
    w, h = width, height
    for mip in range(max(1, levels)):
        size = mip_size(fmt, w, h)
        layout.append((mip, w, h, face_chain, size))
        face_chain += size
        w = max(1, w // 2)
        h = max(1, h // 2)
    full = []
    for layer in range(layers):
        base = 128 + face_chain * layer
        for mip, w, h, rel, size in layout:
            full.append((mip, w, h, base + rel, size))
    return full


def expected_size(fmt: str, width: int, height: int, levels: int, layers: int) -> int:
    return max((off + size for _, _, _, off, size in mip_layout(fmt, width, height, levels, layers)), default=128)


def parse_wad(path: Path, root: Path, data: bytes, file_hash: str) -> list[TextureRecord]:
    rel = path.relative_to(root).as_posix()
    records = []
    offset = 0
    index = 0
    while offset + 64 <= len(data):
        chunk_type, subtype, declared = struct.unpack_from("<HHI", data, offset)
        name = read_c_string(data[offset + 8 : offset + 64])
        payload_size = 0 if chunk_type == 0 and name == "EntityCount" else declared
        if payload_size > len(data) - offset - 64:
            break
        payload_offset = offset + 64
        payload = data[payload_offset : payload_offset + payload_size]
        if payload_size >= 204 and payload[76:80] == b"DDS ":
            wrapper = payload[:76]
            dds = payload[76:]
            header = dds[:128]
            fmt = dds_format(header)
            height = struct.unpack_from("<I", header, 12)[0]
            width = struct.unpack_from("<I", header, 16)[0]
            levels = max(1, struct.unpack_from("<I", header, 28)[0])
            caps2 = struct.unpack_from("<I", header, 112)[0]
            layers = 6 if caps2 & 0x200 else 1
            exp = expected_size(fmt, width, height, levels, layers)
            valid = (
                struct.unpack_from("<I", header, 4)[0] == 124
                and struct.unpack_from("<I", header, 76)[0] == 32
                and width > 0
                and height > 0
                and fmt != "UNKNOWN"
                and len(dds) >= exp
            )
            message = "ok" if valid else "invalid_or_unsupported_dds_layout"
            layout = mip_layout(fmt, width, height, levels, layers)
            mip0_off, mip0_size = (layout[0][3], layout[0][4]) if layout else (128, 0)
            mip0 = dds[mip0_off : mip0_off + mip0_size]
            all_mips = dds[128:exp] if exp <= len(dds) else dds[128:]
            asset_id = "tex_" + sha1_hex(f"{rel}:{index}:{name}".encode("utf-8"))[:16]
            records.append(
                TextureRecord(
                    asset_id=asset_id,
                    wad=rel,
                    wad_path=path,
                    chunk_index=index,
                    chunk_offset=offset,
                    payload_offset=payload_offset,
                    dds_offset=payload_offset + 76,
                    source_size=payload_size,
                    name=name,
                    wrapper_kind=struct.unpack_from("<H", wrapper, 0)[0],
                    wrapper_flags=struct.unpack_from("<H", wrapper, 2)[0],
                    format=fmt,
                    width=width,
                    height=height,
                    levels=levels,
                    layers=layers,
                    has_alpha=fmt in {"DXT5", "RGBA8", "A8"},
                    is_block_compressed=fmt in {"DXT1", "DXT5"},
                    block_format=fmt if fmt in {"DXT1", "DXT5"} else "",
                    dds_size=len(dds),
                    expected_dds_size=exp,
                    valid=valid,
                    validation_message=message,
                    payload=payload,
                    dds=dds,
                    mip0=mip0,
                    all_mips=all_mips,
                    file_hash=file_hash,
                    payload_hash=sha1_hex(payload),
                    mip0_hash=sha1_hex(mip0),
                    all_mips_hash=sha1_hex(all_mips),
                )
            )
        offset = align16(offset + 64 + payload_size)
        index += 1
    return records


def subsample_pixels(pixels: list[tuple[int, int, int, int]], limit: int = 65536) -> list[tuple[int, int, int, int]]:
    if len(pixels) <= limit:
        return pixels
    step = max(1, len(pixels) // limit)
    return pixels[::step][:limit]


def block_stats(data: bytes, fmt: str) -> tuple[float, float, float]:
    if fmt not in {"DXT1", "DXT5"}:
        return 0.0, 0.0, 0.0
    size = 8 if fmt == "DXT1" else 16
    blocks = [data[i : i + size] for i in range(0, len(data) - size + 1, size)]
    if not blocks:
        return 0.0, 0.0, 0.0
    zero = sum(1 for b in blocks if not any(b)) / len(blocks)
    constant = sum(1 for b in blocks if len(set(b)) <= 1) / len(blocks)
    repeated = 1.0 - (len(set(blocks)) / len(blocks))
    return zero, constant, repeated


def edge_metrics(pixels: list[tuple[int, int, int, int]], width: int, height: int) -> tuple[float, float]:
    if width < 2 or height < 2 or not pixels:
        return 0.0, 0.0
    limit_w = min(width, 512)
    limit_h = min(height, 512)
    sx = max(1, width // limit_w)
    sy = max(1, height // limit_h)
    diffs = []
    block_edges = []
    for y in range(0, height - sy, sy):
        for x in range(0, width - sx, sx):
            p = pixels[y * width + x]
            pr = pixels[y * width + min(width - 1, x + sx)]
            pd = pixels[min(height - 1, y + sy) * width + x]
            l = 0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2]
            lr = 0.2126 * pr[0] + 0.7152 * pr[1] + 0.0722 * pr[2]
            ld = 0.2126 * pd[0] + 0.7152 * pd[1] + 0.0722 * pd[2]
            d = abs(l - lr) + abs(l - ld)
            diffs.append(d / 510.0)
            if x % 4 == 3 or y % 4 == 3:
                block_edges.append(d / 510.0)
    edge_density = sum(1 for d in diffs if d > 0.12) / len(diffs) if diffs else 0.0
    block_edge = safe_mean(block_edges) if block_edges else 0.0
    return edge_density, block_edge


def feature_row(record: TextureRecord) -> tuple[dict[str, object], list[dict[str, object]]]:
    layout = mip_layout(record.format, record.width, record.height, record.levels, record.layers)
    first_face = [x for x in layout if x[0] < record.levels and layout.index(x) < record.levels]
    mip_profiles = []
    mip_means = []
    mip_stds = []
    mip0_pixels: list[tuple[int, int, int, int]] = []
    mip0_sample_width = max(1, record.width)
    mip0_sample_height = max(1, record.height)
    for mip, width, height, off, size in first_face:
        raw = record.dds[off : off + size]
        pixels, sample_width, sample_height = decode_mip_sample(raw, width, height, record.format)
        if mip == 0:
            mip0_pixels = pixels
            mip0_sample_width = sample_width
            mip0_sample_height = sample_height
        sample = subsample_pixels(pixels, 32768)
        lumas = [0.2126 * p[0] + 0.7152 * p[1] + 0.0722 * p[2] for p in sample]
        mean = safe_mean(lumas)
        std = safe_stdev(lumas)
        mip_means.append(mean)
        mip_stds.append(std)
        mip_profiles.append(
            {
                "texture_asset_id": record.asset_id,
                "source_package": record.wad,
                "mip_level": mip,
                "width": width,
                "height": height,
                "byte_size": size,
                "luma_mean": mean / 255.0,
                "luma_std": std / 255.0,
                "payload_hash": sha1_hex(raw),
            }
        )
    sample = subsample_pixels(mip0_pixels)
    channels = [[p[i] for p in sample] for i in range(4)]
    r, g, b, a = channels if channels else ([0], [0], [0], [255])
    luma = [0.2126 * rr + 0.7152 * gg + 0.0722 * bb for rr, gg, bb in zip(r, g, b)]
    rgb_entropy = safe_mean([entropy(c) / 8.0 for c in [r, g, b]])
    luma_entropy = entropy([min(255, max(0, int(x))) for x in luma]) / 8.0
    sats = []
    for rr, gg, bb in zip(r, g, b):
        mx, mn = max(rr, gg, bb), min(rr, gg, bb)
        sats.append(0.0 if mx == 0 else (mx - mn) / mx)
    alpha_coverage = sum(1 for x in a if x >= 16) / len(a) if a else 1.0
    alpha_entropy = entropy(a) / 8.0 if a else 0.0
    edge_pixels = mip0_pixels[: mip0_sample_width * mip0_sample_height]
    edge_density, block_edge_energy = edge_metrics(edge_pixels, mip0_sample_width, mip0_sample_height)
    zero_blocks, constant_blocks, repeated_blocks = block_stats(record.mip0, record.format)
    rf = [x / 255.0 for x in r]
    gf = [x / 255.0 for x in g]
    bf = [x / 255.0 for x in b]
    corr_rg = correlation(rf, gf)
    corr_rb = correlation(rf, bf)
    corr_gb = correlation(gf, bf)
    channel_independence = 1.0 - min(1.0, (abs(corr_rg) + abs(corr_rb) + abs(corr_gb)) / 3.0)
    constant_mask = "".join(name for name, values in zip("rgba", [r, g, b, a]) if safe_stdev([float(v) for v in values]) < 1.5)
    normal_errors = []
    normal_xy_hits = 0
    for rr, gg, bb in zip(rf, gf, bf):
        x = rr * 2.0 - 1.0
        y = gg * 2.0 - 1.0
        z_sq = max(0.0, 1.0 - x * x - y * y)
        z = math.sqrt(z_sq)
        normal_errors.append(abs(bb - z))
        if 0.25 <= rr <= 0.75 and 0.25 <= gg <= 0.75 and bb >= 0.45:
            normal_xy_hits += 1
    normal_z_error = safe_mean(normal_errors)
    normal_xy_likelihood = normal_xy_hits / len(rf) if rf else 0.0
    mip_consistency_score = 1.0
    if len(mip_means) > 1:
        jumps = [abs(mip_means[i] - mip_means[i - 1]) / 255.0 for i in range(1, len(mip_means))]
        mip_consistency_score = max(0.0, 1.0 - safe_mean(jumps) * 3.0)
    high_frequency_energy = min(1.0, edge_density * 0.65 + (safe_stdev(luma) / 255.0) * 0.35)
    row = {
        "texture_asset_id": record.asset_id,
        "format": record.format,
        "width": record.width,
        "height": record.height,
        "levels": record.levels,
        "has_alpha": int(record.has_alpha),
        "alpha_coverage": alpha_coverage,
        "alpha_entropy": alpha_entropy,
        "rgb_mean_r": safe_mean([float(x) for x in r]) / 255.0,
        "rgb_mean_g": safe_mean([float(x) for x in g]) / 255.0,
        "rgb_mean_b": safe_mean([float(x) for x in b]) / 255.0,
        "rgb_std_r": safe_stdev([float(x) for x in r]) / 255.0,
        "rgb_std_g": safe_stdev([float(x) for x in g]) / 255.0,
        "rgb_std_b": safe_stdev([float(x) for x in b]) / 255.0,
        "rgb_entropy": rgb_entropy,
        "luma_mean": safe_mean(luma) / 255.0,
        "luma_std": safe_stdev(luma) / 255.0,
        "luma_entropy": luma_entropy,
        "saturation_mean": safe_mean(sats),
        "saturation_std": safe_stdev(sats),
        "edge_density": edge_density,
        "high_frequency_energy": high_frequency_energy,
        "block_edge_energy": block_edge_energy,
        "normal_xy_likelihood": normal_xy_likelihood,
        "normal_z_reconstruct_error": normal_z_error,
        "channel_correlation_rg": corr_rg,
        "channel_correlation_rb": corr_rb,
        "channel_correlation_gb": corr_gb,
        "channel_independence_score": channel_independence,
        "constant_channel_mask": constant_mask,
        "zero_block_ratio": zero_blocks,
        "constant_block_ratio": constant_blocks,
        "repeated_block_ratio": repeated_blocks,
        "mip_consistency_score": mip_consistency_score,
        "spatial_continuity_score": max(0.0, 1.0 - edge_density - block_edge_energy),
    }
    return row, mip_profiles


def classify(features: dict[str, object], record: TextureRecord) -> tuple[str, str, float, str]:
    width = int(features["width"])
    height = int(features["height"])
    alpha_coverage = float(features["alpha_coverage"])
    alpha_entropy = float(features["alpha_entropy"])
    entropy_rgb = float(features["rgb_entropy"])
    luma_std = float(features["luma_std"])
    sat = float(features["saturation_mean"])
    normal_xy = float(features["normal_xy_likelihood"])
    normal_err = float(features["normal_z_reconstruct_error"])
    indep = float(features["channel_independence_score"])
    edge = float(features["edge_density"])
    repeated = float(features["repeated_block_ratio"])
    corr_avg = safe_mean([abs(float(features[k])) for k in ["channel_correlation_rg", "channel_correlation_rb", "channel_correlation_gb"]])
    reasons = []
    score_by_class: dict[str, float] = defaultdict(float)
    if record.format == "DXT5" and normal_xy > 0.55 and normal_err < 0.24:
        score_by_class["normal"] += 0.35 + normal_xy * 0.45 + max(0, 0.25 - normal_err)
        reasons.append("normal_xy_centered;normal_z_plausible")
        if float(features["rgb_mean_b"]) < 0.35 or alpha_entropy > 0.25:
            score_by_class["normal_dxt5nm"] += 0.75
            reasons.append("dxt5nm_like_alpha_or_low_blue")
    if indep > 0.58 and entropy_rgb > 0.35:
        score_by_class["mask"] += 0.35 + indep * 0.55
        score_by_class["specular_gloss"] += 0.25 + indep * 0.35
        reasons.append("channels_independent")
    if alpha_coverage < 0.92 or alpha_entropy > 0.18:
        score_by_class["alpha_mask"] += 0.4 + alpha_entropy * 0.5 + (1.0 - alpha_coverage) * 0.4
        reasons.append("nontrivial_alpha")
    if corr_avg > 0.62 and sat > 0.12 and entropy_rgb > 0.35 and luma_std > 0.05:
        score_by_class["albedo"] += 0.45 + corr_avg * 0.35 + sat * 0.2
        reasons.append("rgb_correlated;colorful")
    if width <= 512 and height <= 512 and (record.format in {"RGBA8", "A8"} or alpha_entropy > 0.25):
        score_by_class["ui_sprite"] += 0.45
        reasons.append("small_alpha_ui_candidate")
    if record.format == "A8" or (alpha_entropy > 0.45 and entropy_rgb < 0.2):
        score_by_class["font_glyph"] += 0.55
        reasons.append("single_channel_glyph_candidate")
    if min(width, height) <= 8 or max(width, height) / max(1, min(width, height)) >= 8:
        score_by_class["lookup_ramp"] += 0.65
        reasons.append("ramp_aspect_or_tiny_dimension")
    if edge > 0.55 and repeated < 0.08 and entropy_rgb > 0.65:
        score_by_class["noise"] += 0.75
        reasons.append("high_entropy_high_edge_low_repeat")
    if sat < 0.08 and luma_std > 0.08 and corr_avg > 0.75:
        score_by_class["height_or_displacement"] += 0.45
        score_by_class["roughness_like"] += 0.35
        reasons.append("grayscale_correlated")
    if float(features["rgb_mean_r"]) > 0.55 and float(features["rgb_mean_g"]) > 0.55 and float(features["rgb_mean_b"]) > 0.55 and luma_std < 0.16:
        score_by_class["lightmap"] += 0.35
        reasons.append("bright_low_variance")
    if not score_by_class:
        return "unknown", "", 0.30, "fallback_unknown"
    ranked = sorted(score_by_class.items(), key=lambda kv: kv[1], reverse=True)
    primary, score = ranked[0]
    secondary = ranked[1][0] if len(ranked) > 1 and ranked[1][1] > score * 0.55 else ""
    confidence = max(0.35, min(0.98, score / (sum(score_by_class.values()) + 0.25) + min(score, 1.0) * 0.25))
    return primary, secondary, confidence, ";".join(dict.fromkeys(reasons))


def normalized_metric_values(features: dict[str, object]) -> dict[str, float]:
    return {
        "mip_consistency": float(features["mip_consistency_score"]),
        "spatial_continuity": float(features["spatial_continuity_score"]),
        "normal_validity": max(0.0, min(1.0, float(features["normal_xy_likelihood"]) * (1.0 - float(features["normal_z_reconstruct_error"])))),
        "alpha_consistency": max(0.0, min(1.0, float(features["alpha_entropy"]) + abs(float(features["alpha_coverage"]) - 1.0))),
        "padding_garbage_penalty": max(0.0, min(1.0, float(features["zero_block_ratio"]) + float(features["constant_block_ratio"]) + float(features["block_edge_energy"]))),
        "block_repetition_penalty": float(features["repeated_block_ratio"]),
    }


def learn_weights(class_rows: list[dict[str, object]], all_rows: list[dict[str, object]]) -> dict[str, float]:
    if not class_rows:
        return {key: 0.0 for key in WEIGHT_KEYS}
    all_values = {key: [float(row[key]) for row in all_rows] for key in WEIGHT_KEYS}
    class_values = {key: [float(row[key]) for row in class_rows] for key in WEIGHT_KEYS}
    weights = {}
    for key in WEIGHT_KEYS:
        global_mean = safe_mean(all_values[key])
        global_std = safe_stdev(all_values[key]) or 1e-6
        class_mean = safe_mean(class_values[key])
        class_std = safe_stdev(class_values[key])
        separation = abs(class_mean - global_mean) / global_std
        consistency = 1.0 / (1.0 + class_std)
        weights[key] = max(0.0, min(1.5, 0.25 + separation * 0.45 + consistency * 0.35))
    return weights


def consolidate_weights(partials: dict[str, list[tuple[int, dict[str, float]]]]) -> dict[str, dict[str, object]]:
    out: dict[str, dict[str, object]] = {}
    for cls in CLASSES:
        entries = partials.get(cls, [])
        if not entries:
            out[cls] = {"weights": {key: 0.0 for key in WEIGHT_KEYS}, "confidence": 0.0, "wad_support": 0, "texture_support": 0}
            continue
        texture_support = sum(count for count, _ in entries)
        wad_support = len(entries)
        weights = {}
        for key in WEIGHT_KEYS:
            vals = [w[key] for _, w in entries]
            weighted = sum(math.sqrt(count) * w[key] for count, w in entries) / sum(math.sqrt(count) for count, _ in entries)
            stability = 1.0 / (1.0 + safe_stdev(vals))
            weights[key] = round(max(0.0, min(1.5, weighted * stability + weighted * 0.15)), 4)
        confidence = min(0.99, (1.0 - math.exp(-texture_support / 80.0)) * min(1.0, wad_support / 12.0))
        out[cls] = {"weights": weights, "confidence": round(confidence, 4), "wad_support": wad_support, "texture_support": texture_support}
    return out


def write_csv(path: Path, rows: list[dict[str, object]], fieldnames: list[str]) -> None:
    with path.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames, extrasaction="ignore")
        writer.writeheader()
        for row in rows:
            writer.writerow(row)


def main() -> int:
    parser = argparse.ArgumentParser(description="Build GOW3 offline texture analysis outputs.")
    parser.add_argument("--input", type=Path, default=DEFAULT_INPUT)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--limit-wads", type=int, default=0)
    parser.add_argument("--limit-textures", type=int, default=0)
    args = parser.parse_args()
    root = args.input
    output = args.output
    output.mkdir(parents=True, exist_ok=True)
    started = time.time()
    wads = sorted(root.rglob("*.WAD")) + sorted(root.rglob("*.wad"))
    seen = set()
    wads = [w for w in wads if not (str(w).lower() in seen or seen.add(str(w).lower()))]
    if args.limit_wads:
        wads = wads[: args.limit_wads]
    catalog_rows: list[dict[str, object]] = []
    feature_rows: list[dict[str, object]] = []
    class_rows: list[dict[str, object]] = []
    mip_rows: list[dict[str, object]] = []
    weight_metric_rows: list[dict[str, object]] = []
    parse_errors: list[dict[str, object]] = []
    for wad_index, wad in enumerate(wads, 1):
        print(f"[{wad_index}/{len(wads)}] {wad.relative_to(root).as_posix()}", flush=True)
        try:
            data = wad.read_bytes()
            file_hash = sha1_hex(data)
            records = parse_wad(wad, root, data, file_hash)
        except Exception as exc:  # noqa: BLE001 - must keep processing other WADs.
            parse_errors.append({"source_package": wad.relative_to(root).as_posix(), "error": str(exc)})
            continue
        for local_index, record in enumerate(records, 1):
            if args.limit_textures and len(catalog_rows) >= args.limit_textures:
                break
            if local_index % 250 == 0:
                print(f"  processed {local_index}/{len(records)} textures in WAD", flush=True)
            catalog_rows.append(
                {
                    "texture_asset_id": record.asset_id,
                    "source_path": str(record.wad_path),
                    "source_package": record.wad,
                    "source_offset": record.dds_offset,
                    "source_size": record.source_size,
                    "format": record.format,
                    "width": record.width,
                    "height": record.height,
                    "levels": record.levels,
                    "layers": record.layers,
                    "is_block_compressed": int(record.is_block_compressed),
                    "block_format": record.block_format,
                    "has_alpha": int(record.has_alpha),
                    "file_hash": record.file_hash,
                    "payload_hash": record.payload_hash,
                    "mip0_hash": record.mip0_hash,
                    "all_mips_hash": record.all_mips_hash,
                    "container_id": record.wad,
                    "container_entry_id": record.chunk_index,
                    "container_local_offset": record.chunk_offset,
                    "name": record.name,
                    "valid": int(record.valid),
                    "validation_message": record.validation_message,
                }
            )
            features, mips = feature_row(record)
            feature_rows.append(features)
            mip_rows.extend(mips)
            primary, secondary, confidence, reasons = classify(features, record)
            class_rows.append(
                {
                    "texture_asset_id": record.asset_id,
                    "source_package": record.wad,
                    "primary_class": primary,
                    "secondary_class": secondary,
                    "confidence": confidence,
                    "reason_flags": reasons,
                    "classifier_version": VERSION,
                }
            )
            metrics = normalized_metric_values(features)
            metrics.update({"texture_asset_id": record.asset_id, "source_package": record.wad, "primary_class": primary})
            weight_metric_rows.append(metrics)
        if args.limit_textures and len(catalog_rows) >= args.limit_textures:
            break
    by_id_class = {row["texture_asset_id"]: row for row in class_rows}
    by_id_source = {row["texture_asset_id"]: row["source_package"] for row in class_rows}
    for row in feature_rows:
        row["source_package"] = by_id_source.get(row["texture_asset_id"], "")
    wad_summary_rows = []
    partial_rows = []
    partials: dict[str, list[tuple[int, dict[str, float]]]] = defaultdict(list)
    for wad in sorted({row["source_package"] for row in class_rows}):
        wad_classes = [row for row in class_rows if row["source_package"] == wad]
        counts = Counter(row["primary_class"] for row in wad_classes)
        total = sum(counts.values())
        wad_summary_rows.append({"source_package": wad, "texture_count": total, **{f"class_{c}": counts.get(c, 0) for c in CLASSES}})
        wad_metrics = [row for row in weight_metric_rows if row["source_package"] == wad]
        for cls in CLASSES:
            cls_metrics = [row for row in wad_metrics if row["primary_class"] == cls]
            if not cls_metrics:
                continue
            weights = learn_weights(cls_metrics, wad_metrics)
            partials[cls].append((len(cls_metrics), weights))
            partial_rows.append({"source_package": wad, "primary_class": cls, "texture_count": len(cls_metrics), **weights})
    scoring = consolidate_weights(partials)
    class_counts = Counter(row["primary_class"] for row in class_rows)
    class_conf = defaultdict(list)
    for row in class_rows:
        class_conf[row["primary_class"]].append(float(row["confidence"]))
    metric_distribution = {}
    for cls in CLASSES:
        rows = [row for row in weight_metric_rows if row["primary_class"] == cls]
        metric_distribution[cls] = {
            key: {"mean": round(safe_mean([float(r[key]) for r in rows]), 6), "std": round(safe_stdev([float(r[key]) for r in rows]), 6)}
            for key in WEIGHT_KEYS
        }
    write_csv(output / "texture_catalog.csv", catalog_rows, list(catalog_rows[0].keys()) if catalog_rows else [])
    feature_fields = [
        "texture_asset_id",
        "source_package",
        "format",
        "width",
        "height",
        "levels",
        "has_alpha",
        "alpha_coverage",
        "alpha_entropy",
        "rgb_mean_r",
        "rgb_mean_g",
        "rgb_mean_b",
        "rgb_std_r",
        "rgb_std_g",
        "rgb_std_b",
        "rgb_entropy",
        "luma_mean",
        "luma_std",
        "luma_entropy",
        "saturation_mean",
        "saturation_std",
        "edge_density",
        "high_frequency_energy",
        "block_edge_energy",
        "normal_xy_likelihood",
        "normal_z_reconstruct_error",
        "channel_correlation_rg",
        "channel_correlation_rb",
        "channel_correlation_gb",
        "channel_independence_score",
        "constant_channel_mask",
        "zero_block_ratio",
        "constant_block_ratio",
        "repeated_block_ratio",
        "mip_consistency_score",
        "spatial_continuity_score",
    ]
    write_csv(output / "texture_features.csv", feature_rows, feature_fields)
    write_csv(output / "texture_classification.csv", class_rows, ["texture_asset_id", "source_package", "primary_class", "secondary_class", "confidence", "reason_flags", "classifier_version"])
    write_csv(output / "texture_mip_profiles.csv", mip_rows, ["texture_asset_id", "source_package", "mip_level", "width", "height", "byte_size", "luma_mean", "luma_std", "payload_hash"])
    write_csv(output / "texture_wad_class_summary.csv", wad_summary_rows, ["source_package", "texture_count", *[f"class_{c}" for c in CLASSES]])
    write_csv(output / "texture_wad_partial_weights.csv", partial_rows, ["source_package", "primary_class", "texture_count", *WEIGHT_KEYS])
    summary = {
        "schema": "gow3.offline_texture_analysis.summary.v1",
        "classifier_version": VERSION,
        "input_root": str(root),
        "output_root": str(output),
        "wad_count": len(wads),
        "texture_count": len(catalog_rows),
        "valid_texture_count": sum(1 for row in catalog_rows if row["valid"]),
        "class_counts": {cls: class_counts.get(cls, 0) for cls in CLASSES},
        "class_mean_confidence": {cls: round(safe_mean(class_conf[cls]), 6) for cls in CLASSES},
        "metric_distribution_by_class": metric_distribution,
        "parse_errors": parse_errors,
        "elapsed_seconds": round(time.time() - started, 3),
    }
    (output / "texture_scoring_weights.json").write_text(json.dumps({"schema": "gow3.texture_scoring_weights.v1", "weights": scoring}, indent=2), encoding="utf-8")
    (output / "texture_analysis_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(json.dumps({"output": str(output), "textures": len(catalog_rows), "wads": len(wads), "elapsed_seconds": summary["elapsed_seconds"]}, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
