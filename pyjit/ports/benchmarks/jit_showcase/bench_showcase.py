#!/usr/bin/env python3
"""Pure JIT Showcase — Aside Compute-Kernel Benchmark Suite.

Clearly framed as an *aside* alongside the 8-app real-world ecosystem suite
(``pyjit/ports/benchmarks/``) and the 16-app pure-Python suite, this suite
highlights pure-Python and Python-over-NumPy compute kernels where PyJIT's
optimizations shine:

1. ``numpy_seam_carving``        — Content-aware seam carving (2D NumPy DP + backtracking)
2. ``fixed_key_dict_marshal``    — 160k fixed-schema record marshal/unmarshal/aggregate
3. ``raytrace_spheres_vec3``     — 3D ray-sphere tracer with Vec3 methods, shadows & reflections
4. ``astar_grid_pathfinding``    — Multi-query 2D A* over weighted NumPy terrain grid
5. ``bytecode_vm_and_expr_eval`` — Mini-language recursive-descent compiler + register VM + expr eval

Uses ONLY Python stdlib + ``numpy`` (gracefully skipping NumPy-only kernels when
``numpy`` is not installed on host Python). Every kernel computes a deterministic
SHA-256 digest asserted byte-identical between Upstream CPython 3.15.1 and PyJIT.
"""

from __future__ import annotations

import argparse
import hashlib
import heapq
import json
import math
import os
import resource
import statistics
import sys
import time
from typing import Any, Callable

try:
    import numpy as np  # type: ignore[import-not-found]
except ImportError:
    np = None  # type: ignore[assignment]


# =============================================================================
# Kernel 1: numpy_seam_carving
# =============================================================================

def _make_seam_image(height: int, width: int) -> Any:
    """Create a deterministic synthetic 2D float64 image with geometric features."""
    ys = np.arange(height, dtype=np.float64)[:, None]
    xs = np.arange(width, dtype=np.float64)[None, :]

    # Smooth sky/ground base gradient
    img = 35.0 + 90.0 * (ys / float(height)) + 25.0 * (xs / float(width))

    # Bright foreground circle (left-center)
    cy1, cx1, r1 = height * 0.42, width * 0.30, min(height, width) * 0.18
    d1 = np.sqrt((ys - cy1) ** 2 + (xs - cx1) ** 2)
    img += np.where(d1 < r1, 120.0 * (1.0 - (d1 / r1) ** 2), 0.0)

    # High-contrast vertical pillar (right-of-center)
    x0, x1 = int(width * 0.64), int(width * 0.74)
    y0, y1 = int(height * 0.18), int(height * 0.88)
    img[y0:y1, x0:x1] += 85.0

    # Diagonal ridge + soft texture
    ridge = np.abs((ys - 0.55 * xs) - height * 0.12)
    img += np.where(ridge < 6.0, 60.0 * (1.0 - ridge / 6.0), 0.0)
    img += 12.0 * np.sin(xs * 0.17) * np.cos(ys * 0.13)

    # Tiny deterministic per-pixel tie-breaker so DP min paths are strictly unique
    tb = ((np.arange(height, dtype=np.int64)[:, None] * 131
           + np.arange(width, dtype=np.int64)[None, :] * 17) & 255).astype(np.float64) * 1e-6
    return np.ascontiguousarray(img + tb, dtype=np.float64)


def setup_numpy_seam_carving(quick: bool) -> dict[str, Any]:
    if quick:
        height, width, n_seams = 64, 80, 8
    else:
        height, width, n_seams = 240, 300, 34
    base_img = _make_seam_image(height, width)
    return {
        "base_img": base_img,
        "height": height,
        "width": width,
        "n_seams": n_seams,
    }


def _compute_seam_dp(
    energy_mv: memoryview,
    dp_mv: memoryview,
    bt_mv: memoryview,
    height: int,
    w: int,
) -> tuple[int, float]:
    """Row-by-row 2D DP cumulative energy + bottom-row argmin (sequential across rows)."""
    w_m1 = w - 1
    for r in range(1, height):
        prev_r = r - 1

        # Left edge (c = 0)
        m0 = dp_mv[prev_r, 0]
        r0 = dp_mv[prev_r, 1]
        if m0 <= r0:
            dp_mv[r, 0] = energy_mv[r, 0] + m0
            bt_mv[r, 0] = 0
        else:
            dp_mv[r, 0] = energy_mv[r, 0] + r0
            bt_mv[r, 0] = 1

        # Interior columns
        for c in range(1, w_m1):
            left = dp_mv[prev_r, c - 1]
            mid = dp_mv[prev_r, c]
            right = dp_mv[prev_r, c + 1]
            if left < mid:
                if left < right:
                    best = left
                    step = -1
                else:
                    best = right
                    step = 1
            else:
                if mid <= right:
                    best = mid
                    step = 0
                else:
                    best = right
                    step = 1
            dp_mv[r, c] = energy_mv[r, c] + best
            bt_mv[r, c] = step

        # Right edge (c = w - 1)
        lw = dp_mv[prev_r, w_m1 - 1]
        mw = dp_mv[prev_r, w_m1]
        if lw < mw:
            dp_mv[r, w_m1] = energy_mv[r, w_m1] + lw
            bt_mv[r, w_m1] = -1
        else:
            dp_mv[r, w_m1] = energy_mv[r, w_m1] + mw
            bt_mv[r, w_m1] = 0

    # Find minimum-energy endpoint on bottom row
    last_r = height - 1
    best_col = 0
    best_val = dp_mv[last_r, 0]
    for c in range(1, w):
        val = dp_mv[last_r, c]
        if val < best_val:
            best_val = val
            best_col = c
    return best_col, best_val


def run_numpy_seam_carving(ctx: dict[str, Any]) -> tuple[str, float, dict[str, Any]]:
    """Carve `n_seams` minimum-energy vertical seams using row-by-row 2D DP.

    Vectorized NumPy computes the dual-gradient energy map; zero-copy 2D
    ``memoryview`` views over the ``np.float64``/``np.int64`` arrays drive the
    inherently sequential row-by-row DP and seam backtracking.
    """
    height: int = ctx["height"]
    width: int = ctx["width"]
    n_seams: int = ctx["n_seams"]

    img = ctx["base_img"].copy()
    energy = np.empty((height, width), dtype=np.float64)
    dp = np.empty((height, width), dtype=np.float64)
    bt = np.zeros((height, width), dtype=np.int64)

    energy_mv = memoryview(energy)
    dp_mv = memoryview(dp)
    bt_mv = memoryview(bt)

    total_seam_energy = 0.0
    seam_hash = 0
    total_dp_cells = 0
    last_r = height - 1

    for s in range(n_seams):
        w = width - s
        cur = img[:, :w]

        # Dual-gradient energy map (vectorized NumPy slice differences)
        e_view = energy[:, :w]
        e_view[:, 1:-1] = np.abs(cur[:, 2:] - cur[:, :-2])
        e_view[:, 0] = np.abs(cur[:, 1] - cur[:, 0]) * 2.0
        e_view[:, w - 1] = np.abs(cur[:, w - 1] - cur[:, w - 2]) * 2.0

        e_view[1:-1, :] += np.abs(cur[2:, :] - cur[:-2, :])
        e_view[0, :] += np.abs(cur[1, :] - cur[0, :]) * 2.0
        e_view[last_r, :] += np.abs(cur[last_r, :] - cur[last_r - 1, :]) * 2.0

        # Row 0 initialization + row-by-row DP cumulative energy
        dp[0, :w] = e_view[0, :]
        best_col, best_val = _compute_seam_dp(energy_mv, dp_mv, bt_mv, height, w)
        total_dp_cells += last_r * w
        total_seam_energy += best_val

        # Backtrack seam from bottom row to top row and carve each row in-place
        w_m1 = w - 1
        col = best_col
        for r in range(last_r, -1, -1):
            seam_hash = ((seam_hash * 131) + col + (r * 7) + s) & 0xFFFFFFFFFFFF
            if col < w_m1:
                img[r, col:w_m1] = img[r, col + 1:w]
            if r > 0:
                col += bt_mv[r, col]

    carved = img[:, :width - n_seams]
    quant = np.round(carved * 100.0).astype(np.int64)
    meta = json.dumps(
        {
            "shape": [int(carved.shape[0]), int(carved.shape[1])],
            "n_seams": n_seams,
            "seam_hash": seam_hash,
            "total_seam_energy": round(total_seam_energy, 3),
        },
        sort_keys=True,
    ).encode("utf-8")
    h = hashlib.sha256()
    h.update(meta)
    h.update(quant.tobytes())
    return h.hexdigest(), float(total_dp_cells), {
        "final_shape": [int(carved.shape[0]), int(carved.shape[1])],
        "seams_carved": n_seams,
        "dp_cells": total_dp_cells,
    }


# =============================================================================
# Kernel 2: fixed_key_dict_marshal
# =============================================================================

_REGIONS = ("us-east", "us-west", "eu-west", "eu-cent", "ap-south", "ap-east")
_TIERS = ("free", "pro", "team", "enterprise")
_CHANNELS = ("web", "ios", "android", "api")
_TIER_MULT = {
    "free": 0.85,
    "pro": 1.00,
    "team": 1.15,
    "enterprise": 1.35,
}


def setup_fixed_key_dict_marshal(quick: bool) -> dict[str, Any]:
    n_records = 20_000 if quick else 260_000
    records: list[dict[str, Any]] = []
    state = 0x12345678
    regions = _REGIONS
    tiers = _TIERS
    channels = _CHANNELS

    for i in range(n_records):
        state = (state * 1103515245 + 12345) & 0x7FFFFFFF
        r_idx = state % 6
        state = (state * 1103515245 + 12345) & 0x7FFFFFFF
        t_idx = state % 4
        c_idx = (state >> 4) & 3
        qty = ((state >> 8) % 12) + 1
        unit_cents = 500 + ((state >> 12) % 24500)
        state = (state * 1103515245 + 12345) & 0x7FFFFFFF
        tax_bps = (state % 13) * 100
        disc_bps = ((state >> 5) % 21) * 100
        retry = (state >> 11) & 3
        flags = (state >> 13) & 15
        score = 0.10 + ((state >> 17) % 890) * 0.001

        sku0 = 1000 + (i % 500)
        sku1 = 2000 + ((i * 7 + flags) % 500)
        sku2 = 3000 + ((i * 13 + retry) % 500)
        w0 = (qty & 3) + 1
        w1 = (retry & 3) + 1
        w2 = (flags & 3) + 1
        p0 = 120 + ((i * 19) % 1800)
        p1 = 240 + ((i * 31) % 2200)
        p2 = 180 + ((i * 43) % 1500)

        records.append({
            "id": i + 1,
            "ts": 1700000000 + (i * 17) % 86400,
            "region": regions[r_idx],
            "tier": tiers[t_idx],
            "qty": qty,
            "unit_cents": unit_cents,
            "tax_bps": tax_bps,
            "discount_bps": disc_bps,
            "score": score,
            "meta": {
                "channel": channels[c_idx],
                "retry": retry,
                "flags": flags,
            },
            "items": [
                {"sku": sku0, "w": w0, "price": p0},
                {"sku": sku1, "w": w1, "price": p1},
                {"sku": sku2, "w": w2, "price": p2},
            ],
        })

    return {"records": records, "n_records": n_records}


def run_fixed_key_dict_marshal(ctx: dict[str, Any]) -> tuple[str, float, dict[str, Any]]:
    """Validate, marshal into compact fixed-key wire dicts, unmarshal, and aggregate."""
    records: list[dict[str, Any]] = ctx["records"]
    tier_mult = _TIER_MULT

    # Pass 1: validate, compute financials & risk score, marshal to compact wire dicts
    wire: list[dict[str, Any]] = []
    wire_append = wire.append
    valid_count = 0

    for rec in records:
        qty = rec["qty"]
        unit_cents = rec["unit_cents"]
        tax_bps = rec["tax_bps"]
        disc_bps = rec["discount_bps"]
        if qty <= 0 or unit_cents <= 0 or tax_bps > 2500 or disc_bps > 5000:
            continue

        meta = rec["meta"]
        retry = meta["retry"]
        flags = meta["flags"]
        if retry > 5:
            continue

        item_total = 0
        item_weight = 0
        for it in rec["items"]:
            iw = it["w"]
            item_weight += iw
            item_total += iw * it["price"]

        gross = qty * unit_cents + item_total
        disc = (gross * disc_bps) // 10000
        taxable = gross - disc
        tax = (taxable * tax_bps) // 10000
        net = taxable + tax

        tier = rec["tier"]
        adj_score = rec["score"] * tier_mult[tier] + 0.0125 * retry - 0.0015 * (flags & 7)

        wire_append({
            "k": rec["id"],
            "r": rec["region"],
            "t": tier,
            "n": net,
            "s": adj_score,
            "x": item_total,
            "w": item_weight,
            "m": {
                "c": meta["channel"],
                "f": flags,
            },
        })
        valid_count += 1

    # Pass 2: unmarshal compact wire dicts & aggregate by region and channel
    by_region: dict[str, dict[str, Any]] = {
        r: {
            "count": 0,
            "net_sum": 0,
            "item_sum": 0,
            "weight_sum": 0,
            "max_net": 0,
            "flag_hits": 0,
            "score_sum": 0.0,
        }
        for r in _REGIONS
    }
    by_channel: dict[str, dict[str, Any]] = {
        c: {
            "count": 0,
            "net_sum": 0,
            "item_sum": 0,
            "flag_hits": 0,
            "score_sum": 0.0,
        }
        for c in _CHANNELS
    }

    checksum = 0
    for msg in wire:
        rec_id = msg["k"]
        reg = msg["r"]
        net = msg["n"]
        sc = msg["s"]
        itot = msg["x"]
        iwgt = msg["w"]
        mm = msg["m"]
        chan = mm["c"]
        flg = mm["f"]

        rb = by_region[reg]
        rb["count"] += 1
        rb["net_sum"] += net
        rb["item_sum"] += itot
        rb["weight_sum"] += iwgt
        if net > rb["max_net"]:
            rb["max_net"] = net
        if flg & 4:
            rb["flag_hits"] += 1
        rb["score_sum"] += sc

        cb = by_channel[chan]
        cb["count"] += 1
        cb["net_sum"] += net
        cb["item_sum"] += itot
        if flg & 8:
            cb["flag_hits"] += 1
        cb["score_sum"] += sc

        mix = (rec_id + (net & 0xFFFFF) * 7 + (flg << 9) + itot) & 0xFFFFFFFFFF
        checksum = ((checksum * 131) ^ mix) & 0xFFFFFFFFFF

    summary = {
        "valid_count": valid_count,
        "checksum": checksum,
        "by_region": {
            k: {
                "count": v["count"],
                "net_sum": v["net_sum"],
                "item_sum": v["item_sum"],
                "weight_sum": v["weight_sum"],
                "max_net": v["max_net"],
                "flag_hits": v["flag_hits"],
                "score_sum": round(v["score_sum"], 4),
            }
            for k, v in sorted(by_region.items())
        },
        "by_channel": {
            k: {
                "count": v["count"],
                "net_sum": v["net_sum"],
                "item_sum": v["item_sum"],
                "flag_hits": v["flag_hits"],
                "score_sum": round(v["score_sum"], 4),
            }
            for k, v in sorted(by_channel.items())
        },
    }
    digest = hashlib.sha256(
        json.dumps(summary, sort_keys=True).encode("utf-8")
    ).hexdigest()
    return digest, float(valid_count), {
        "records": valid_count,
        "checksum": checksum,
    }


# =============================================================================
# Kernel 3: raytrace_spheres_vec3
# =============================================================================

class Vec3:
    __slots__ = ("x", "y", "z")

    def __init__(self, x: float, y: float, z: float) -> None:
        self.x = x
        self.y = y
        self.z = z

    def add(self, o: Vec3) -> Vec3:
        return Vec3(self.x + o.x, self.y + o.y, self.z + o.z)

    def sub(self, o: Vec3) -> Vec3:
        return Vec3(self.x - o.x, self.y - o.y, self.z - o.z)

    def scale(self, s: float) -> Vec3:
        return Vec3(self.x * s, self.y * s, self.z * s)

    def mul(self, o: Vec3) -> Vec3:
        return Vec3(self.x * o.x, self.y * o.y, self.z * o.z)

    def dot(self, o: Vec3) -> float:
        return self.x * o.x + self.y * o.y + self.z * o.z

    def length_sq(self) -> float:
        return self.x * self.x + self.y * self.y + self.z * self.z

    def length(self) -> float:
        return math.sqrt(self.x * self.x + self.y * self.y + self.z * self.z)

    def normalized(self) -> Vec3:
        inv = 1.0 / math.sqrt(self.x * self.x + self.y * self.y + self.z * self.z)
        return Vec3(self.x * inv, self.y * inv, self.z * inv)

    def reflect(self, n: Vec3) -> Vec3:
        k = 2.0 * (self.x * n.x + self.y * n.y + self.z * n.z)
        return Vec3(self.x - k * n.x, self.y - k * n.y, self.z - k * n.z)


class Sphere:
    __slots__ = ("center", "radius", "inv_radius", "radius_sq", "color", "specular", "reflectivity", "checker")

    def __init__(
        self,
        center: Vec3,
        radius: float,
        color: Vec3,
        specular: float,
        reflectivity: float,
        checker: bool = False,
    ) -> None:
        self.center = center
        self.radius = radius
        self.inv_radius = 1.0 / radius
        self.radius_sq = radius * radius
        self.color = color
        self.specular = specular
        self.reflectivity = reflectivity
        self.checker = checker

    def intersect(self, origin: Vec3, direction: Vec3) -> float:
        oc = origin.sub(self.center)
        b = oc.dot(direction)
        c = oc.length_sq() - self.radius_sq
        disc = b * b - c
        if disc < 0.0:
            return -1.0
        sq = math.sqrt(disc)
        t = -b - sq
        if t > 1e-4:
            return t
        t = -b + sq
        if t > 1e-4:
            return t
        return -1.0


class Light:
    __slots__ = ("pos", "color", "intensity")

    def __init__(self, pos: Vec3, color: Vec3, intensity: float) -> None:
        self.pos = pos
        self.color = color
        self.intensity = intensity


def _trace_ray(
    origin: Vec3,
    direction: Vec3,
    spheres: tuple[Sphere, ...],
    lights: tuple[Light, ...],
    depth: int,
) -> Vec3:
    best_t = 1e30
    hit: Sphere | None = None
    for sph in spheres:
        t = sph.intersect(origin, direction)
        if 0.0 < t < best_t:
            best_t = t
            hit = sph

    if hit is None:
        # Vertical sky gradient
        t_sky = 0.5 * (direction.y + 1.0)
        inv = 1.0 - t_sky
        return Vec3(inv * 0.92 + t_sky * 0.35, inv * 0.95 + t_sky * 0.58, inv * 1.0 + t_sky * 0.95)

    p = origin.add(direction.scale(best_t))
    n = p.sub(hit.center).scale(hit.inv_radius)
    base_col = hit.color

    if hit.checker:
        cx = math.floor(p.x * 0.9)
        cz = math.floor(p.z * 0.9)
        if (cx + cz) & 1:
            base_col = Vec3(0.22, 0.24, 0.28)
        else:
            base_col = Vec3(0.86, 0.84, 0.78)

    # Ambient light
    col = base_col.scale(0.14)
    shadow_origin = p.add(n.scale(1e-4))
    view_dir = direction.scale(-1.0)

    for light in lights:
        to_light = light.pos.sub(p)
        light_dist = to_light.length()
        l_dir = to_light.scale(1.0 / light_dist)

        ndotl = n.dot(l_dir)
        if ndotl <= 0.0:
            continue

        # Hard shadow ray
        in_shadow = False
        for occ in spheres:
            st = occ.intersect(shadow_origin, l_dir)
            if 0.0 < st < light_dist:
                in_shadow = True
                break
        if in_shadow:
            continue

        # Diffuse contribution
        diff = ndotl * light.intensity
        col = col.add(base_col.mul(light.color).scale(diff))

        # Blinn-Phong specular (exponent 32 via repeated squaring — pure float64 mul)
        half_v = l_dir.add(view_dir).normalized()
        ndoth = n.dot(half_v)
        if ndoth > 0.0 and hit.specular > 0.0:
            s2 = ndoth * ndoth
            s4 = s2 * s2
            s8 = s4 * s4
            s16 = s8 * s8
            s32 = s16 * s16
            col = col.add(light.color.scale(hit.specular * light.intensity * s32))

    # Recursive mirror reflection
    refl = hit.reflectivity
    if refl > 0.0 and depth > 0:
        r_dir = direction.reflect(n).normalized()
        r_col = _trace_ray(shadow_origin, r_dir, spheres, lights, depth - 1)
        col = col.scale(1.0 - refl).add(r_col.scale(refl))

    return col


def setup_raytrace_spheres_vec3(quick: bool) -> dict[str, Any]:
    width, height = (64, 48) if quick else (256, 192)
    spheres = (
        # Ground plane sphere with checkerboard pattern
        Sphere(Vec3(0.0, -1001.0, -5.0), 1000.0, Vec3(0.8, 0.8, 0.8), 0.15, 0.22, checker=True),
        # Central chrome mirror sphere
        Sphere(Vec3(0.0, 0.25, -4.6), 1.25, Vec3(0.92, 0.94, 0.98), 0.90, 0.72),
        # Left glossy crimson sphere
        Sphere(Vec3(-2.15, -0.10, -4.2), 0.90, Vec3(0.88, 0.18, 0.22), 0.65, 0.25),
        # Right emerald sphere
        Sphere(Vec3(2.05, -0.15, -4.4), 0.85, Vec3(0.16, 0.76, 0.36), 0.55, 0.30),
        # Foreground cobalt glass-like sphere
        Sphere(Vec3(-0.85, -0.52, -2.85), 0.48, Vec3(0.18, 0.42, 0.92), 0.85, 0.45),
        # Back-right warm amber sphere
        Sphere(Vec3(1.15, 0.75, -6.4), 0.72, Vec3(0.95, 0.66, 0.16), 0.50, 0.20),
    )
    lights = (
        Light(Vec3(-5.0, 7.5, -1.0), Vec3(1.00, 0.96, 0.90), 0.88),
        Light(Vec3(6.5, 5.0, -2.0), Vec3(0.76, 0.86, 1.00), 0.52),
    )
    return {
        "width": width,
        "height": height,
        "spheres": spheres,
        "lights": lights,
        "max_depth": 3,
    }


def run_raytrace_spheres_vec3(ctx: dict[str, Any]) -> tuple[str, float, dict[str, Any]]:
    width: int = ctx["width"]
    height: int = ctx["height"]
    spheres: tuple[Sphere, ...] = ctx["spheres"]
    lights: tuple[Light, ...] = ctx["lights"]
    max_depth: int = ctx["max_depth"]

    cam = Vec3(0.0, 0.75, 1.45)
    aspect = float(width) / float(height)
    fov_scale = 0.62
    inv_w = 1.0 / float(width)
    inv_h = 1.0 / float(height)

    fb = bytearray(width * height * 3)
    idx = 0
    for py in range(height):
        ny = (1.0 - 2.0 * (py + 0.5) * inv_h) * fov_scale - 0.12
        for px in range(width):
            nx = (2.0 * (px + 0.5) * inv_w - 1.0) * aspect * fov_scale
            ray_dir = Vec3(nx, ny, -1.0).normalized()
            c = _trace_ray(cam, ray_dir, spheres, lights, max_depth)

            # Fast sRGB gamma 2.0 (sqrt) + clamp to 8-bit RGB
            rx = c.x if c.x < 1.0 else 1.0
            ry = c.y if c.y < 1.0 else 1.0
            rz = c.z if c.z < 1.0 else 1.0
            if rx < 0.0:
                rx = 0.0
            if ry < 0.0:
                ry = 0.0
            if rz < 0.0:
                rz = 0.0

            fb[idx] = int(math.sqrt(rx) * 255.0 + 0.5)
            fb[idx + 1] = int(math.sqrt(ry) * 255.0 + 0.5)
            fb[idx + 2] = int(math.sqrt(rz) * 255.0 + 0.5)
            idx += 3

    digest = hashlib.sha256(bytes(fb)).hexdigest()
    pixels = width * height
    return digest, float(pixels), {
        "resolution": f"{width}x{height}",
        "pixels": pixels,
        "max_depth": max_depth,
    }


# =============================================================================
# Kernel 4: astar_grid_pathfinding
# =============================================================================

def _make_terrain_grid(height: int, width: int) -> Any:
    """Create a deterministic 2D float64 weighted terrain grid (-1.0 = impassable wall)."""
    ys = np.arange(height, dtype=np.float64)[:, None]
    xs = np.arange(width, dtype=np.float64)[None, :]

    # Weighted terrain cost in [1.0, 9.0]: plains, hills, ridges
    waves = (
        2.5
        + 1.8 * np.sin(ys * 0.09 + xs * 0.05)
        + 1.4 * np.cos(ys * 0.06 - xs * 0.11)
        + 1.2 * np.sin((ys + xs) * 0.07)
    )
    # Deterministic per-cell micro-roughness (always >= 1.0)
    hash_grid = ((np.arange(height, dtype=np.int64)[:, None] * 73856093
                  ^ np.arange(width, dtype=np.int64)[None, :] * 19349663) & 255).astype(np.float64)
    grid = np.clip(waves + hash_grid * 0.012, 1.0, 9.5)

    # Interior barrier walls with narrow passes to force non-trivial detours
    for k in range(1, 5):
        col = (width * k) // 5
        grid[4:height - 4, col] = -1.0
        # Open 2 strategic passes per vertical wall
        p1 = ((k * 37) % (height - 16)) + 8
        p2 = ((k * 83 + height // 2) % (height - 16)) + 8
        grid[p1 - 1:p1 + 2, col] = 1.25
        grid[p2 - 1:p2 + 2, col] = 1.75

    for k in range(1, 4):
        row = (height * k) // 4
        grid[row, 6:width - 6] = -1.0
        g1 = ((k * 53) % (width - 16)) + 8
        g2 = ((k * 97 + width // 2) % (width - 16)) + 8
        grid[row, g1 - 1:g1 + 2] = 1.50
        grid[row, g2 - 1:g2 + 2] = 2.00

    # Keep a low-cost perimeter corridor so every interior query is always reachable
    grid[0:2, :] = 1.5
    grid[height - 2:height, :] = 1.5
    grid[:, 0:2] = 1.5
    grid[:, width - 2:width] = 1.5

    return np.ascontiguousarray(grid, dtype=np.float64)


def _find_passable(grid: Any, r: int, c: int, height: int, width: int) -> tuple[int, int]:
    for dr in range(0, 8):
        for dc in range(0, 8):
            nr = min(max(r + dr, 1), height - 2)
            nc = min(max(c + dc, 1), width - 2)
            if float(grid[nr, nc]) >= 1.0:
                return nr, nc
    return 1, 1


def setup_astar_grid_pathfinding(quick: bool) -> dict[str, Any]:
    if quick:
        height, width, n_queries = 72, 72, 4
    else:
        height, width, n_queries = 240, 240, 16

    grid = _make_terrain_grid(height, width)
    queries: list[tuple[int, int, int, int]] = []
    state = 0x51A7F00D
    for q in range(n_queries):
        state = (state * 1103515245 + 12345) & 0x7FFFFFFF
        if q % 2 == 0:
            sr = 2 + (state % (height // 3))
            sc = 2 + ((state >> 7) % (width // 3))
            gr = height - 3 - ((state >> 13) % (height // 3))
            gc = width - 3 - ((state >> 19) % (width // 3))
        else:
            sr = height - 3 - (state % (height // 3))
            sc = 2 + ((state >> 7) % (width // 3))
            gr = 2 + ((state >> 13) % (height // 3))
            gc = width - 3 - ((state >> 19) % (width // 3))
        sr, sc = _find_passable(grid, sr, sc, height, width)
        gr, gc = _find_passable(grid, gr, gc, height, width)
        queries.append((sr, sc, gr, gc))

    return {
        "grid": grid,
        "height": height,
        "width": width,
        "queries": queries,
    }


def _astar_single(
    grid: Any,
    height: int,
    width: int,
    sr: int,
    sc: int,
    gr: int,
    gc: int,
) -> tuple[bool, int, float, int, int]:
    start = (sr << 16) | sc
    goal = (gr << 16) | gc

    heappush = heapq.heappush
    heappop = heapq.heappop

    h0 = float(abs(sr - gr) + abs(sc - gc))
    heap: list[tuple[float, int]] = [(h0, start)]
    g_score: dict[int, float] = {start: 0.0}
    came_from: dict[int, int] = {}
    closed: set[int] = set()

    expanded = 0
    found = False
    h_m1 = height - 1
    w_m1 = width - 1

    while heap:
        _, cur = heappop(heap)
        if cur in closed:
            continue
        closed.add(cur)
        expanded += 1
        if cur == goal:
            found = True
            break

        r = cur >> 16
        c = cur & 0xFFFF
        cur_g = g_score[cur]

        # 4-connected neighbors (up, down, left, right)
        if r > 0:
            nr = r - 1
            npos = (nr << 16) | c
            if npos not in closed:
                step = grid[nr, c]
                if step >= 0.0:
                    tg = cur_g + step
                    pg = g_score.get(npos)
                    if pg is None or tg < pg:
                        g_score[npos] = tg
                        came_from[npos] = cur
                        heappush(heap, (tg + abs(nr - gr) + abs(c - gc), npos))

        if r < h_m1:
            nr = r + 1
            npos = (nr << 16) | c
            if npos not in closed:
                step = grid[nr, c]
                if step >= 0.0:
                    tg = cur_g + step
                    pg = g_score.get(npos)
                    if pg is None or tg < pg:
                        g_score[npos] = tg
                        came_from[npos] = cur
                        heappush(heap, (tg + abs(nr - gr) + abs(c - gc), npos))

        if c > 0:
            nc = c - 1
            npos = (r << 16) | nc
            if npos not in closed:
                step = grid[r, nc]
                if step >= 0.0:
                    tg = cur_g + step
                    pg = g_score.get(npos)
                    if pg is None or tg < pg:
                        g_score[npos] = tg
                        came_from[npos] = cur
                        heappush(heap, (tg + abs(r - gr) + abs(nc - gc), npos))

        if c < w_m1:
            nc = c + 1
            npos = (r << 16) | nc
            if npos not in closed:
                step = grid[r, nc]
                if step >= 0.0:
                    tg = cur_g + step
                    pg = g_score.get(npos)
                    if pg is None or tg < pg:
                        g_score[npos] = tg
                        came_from[npos] = cur
                        heappush(heap, (tg + abs(r - gr) + abs(nc - gc), npos))

    if not found:
        return False, 0, 0.0, expanded, 0

    # Reconstruct canonical shortest path
    node = goal
    path_len = 0
    path_hash = 0
    while node != start:
        path_hash = ((path_hash * 131) ^ node) & 0xFFFFFFFFFF
        node = came_from[node]
        path_len += 1
    path_hash = ((path_hash * 131) ^ start) & 0xFFFFFFFFFF

    return True, path_len, float(g_score[goal]), expanded, path_hash


def run_astar_grid_pathfinding(ctx: dict[str, Any]) -> tuple[str, float, dict[str, Any]]:
    grid_mv = memoryview(ctx["grid"])
    height: int = ctx["height"]
    width: int = ctx["width"]
    queries: list[tuple[int, int, int, int]] = ctx["queries"]

    results = []
    total_expanded = 0
    total_path_len = 0
    for sr, sc, gr, gc in queries:
        found, plen, cost, exp, phash = _astar_single(grid_mv, height, width, sr, sc, gr, gc)
        total_expanded += exp
        total_path_len += plen
        results.append([found, plen, round(cost, 4), exp, phash])

    digest = hashlib.sha256(
        json.dumps(results, sort_keys=True).encode("utf-8")
    ).hexdigest()
    return digest, float(total_expanded), {
        "grid": f"{height}x{width}",
        "queries": len(queries),
        "nodes_expanded": total_expanded,
        "total_path_steps": total_path_len,
    }


# =============================================================================
# Kernel 5: bytecode_vm_and_expr_eval
# =============================================================================

# Flat integer opcodes for the register VM
OP_LOADI = 0    # regs[a] = b
OP_MOV = 1      # regs[a] = regs[b]
OP_ADD = 2      # regs[a] = regs[b] + regs[c]
OP_SUB = 3      # regs[a] = regs[b] - regs[c]
OP_MUL = 4      # regs[a] = regs[b] * regs[c]
OP_DIV = 5      # regs[a] = regs[b] // regs[c]
OP_MOD = 6      # regs[a] = regs[b] % regs[c]
OP_BAND = 7     # regs[a] = regs[b] & regs[c]
OP_BOR = 8      # regs[a] = regs[b] | regs[c]
OP_BXOR = 9     # regs[a] = regs[b] ^ regs[c]
OP_SHL = 10     # regs[a] = regs[b] << regs[c]
OP_SHR = 11     # regs[a] = regs[b] >> regs[c]
OP_LT = 12      # regs[a] = 1 if regs[b] < regs[c] else 0
OP_LE = 13      # regs[a] = 1 if regs[b] <= regs[c] else 0
OP_EQ = 14      # regs[a] = 1 if regs[b] == regs[c] else 0
OP_NE = 15      # regs[a] = 1 if regs[b] != regs[c] else 0
OP_NEG = 16     # regs[a] = -regs[b]
OP_JMP = 17     # pc = a
OP_JMPF = 18    # if regs[a] == 0: pc = b
OP_MLOAD = 19   # regs[a] = mem[regs[b]]
OP_MSTORE = 20  # mem[regs[a]] = regs[b]
OP_CALL = 21    # call target pc=b with arg regs starting at c, dst=a (n_args encoded in frame)
OP_RET = 22     # return regs[a]
OP_HALT = 23    # halt with result regs[a]

_TWO_CHAR_OPS = {"<=", ">=", "==", "!=", "<<", ">>"}
_KEYWORDS = {"fn", "let", "if", "else", "while", "return", "mem"}


def _tokenize(src: str) -> list[tuple[str, str]]:
    tokens: list[tuple[str, str]] = []
    n = len(src)
    i = 0
    while i < n:
        ch = src[i]
        if ch in " \t\r\n":
            i += 1
        elif ch == "#":
            while i < n and src[i] != "\n":
                i += 1
        elif ch.isdigit():
            j = i + 1
            while j < n and src[j].isdigit():
                j += 1
            tokens.append(("INT", src[i:j]))
            i = j
        elif ch.isalpha() or ch == "_":
            j = i + 1
            while j < n and (src[j].isalnum() or src[j] == "_"):
                j += 1
            word = src[i:j]
            tokens.append((word if word in _KEYWORDS else "ID", word))
            i = j
        elif i + 1 < n and src[i:i + 2] in _TWO_CHAR_OPS:
            op2 = src[i:i + 2]
            tokens.append((op2, op2))
            i += 2
        else:
            tokens.append((ch, ch))
            i += 1
    tokens.append(("EOF", ""))
    return tokens


class _MiniCompiler:
    """Recursive-descent compiler targeting flat register-VM bytecode."""

    def __init__(self, tokens: list[tuple[str, str]]) -> None:
        self.tokens = tokens
        self.pos = 0
        self.ops: list[int] = []
        self.a: list[int] = []
        self.b: list[int] = []
        self.c: list[int] = []
        self.funcs: dict[str, tuple[int, int, int]] = {}  # name -> (entry_pc, n_params, frame_size)
        self.locals: dict[str, int] = {}
        self.next_reg = 0
        self.max_reg = 0
        self.call_patches: list[tuple[int, str, int]] = []

    def peek(self) -> str:
        return self.tokens[self.pos][0]

    def consume(self, expected: str | None = None) -> tuple[str, str]:
        tok = self.tokens[self.pos]
        if expected is not None and tok[0] != expected:
            raise SyntaxError(f"Expected {expected}, got {tok} at token {self.pos}")
        self.pos += 1
        return tok

    def emit(self, op: int, a: int = 0, b: int = 0, c: int = 0) -> int:
        idx = len(self.ops)
        self.ops.append(op)
        self.a.append(a)
        self.b.append(b)
        self.c.append(c)
        return idx

    def alloc_reg(self) -> int:
        r = self.next_reg
        self.next_reg += 1
        if self.next_reg > self.max_reg:
            self.max_reg = self.next_reg
        return r

    def compile_program(self) -> tuple[list[int], list[int], list[int], list[int], dict[str, tuple[int, int, int]]]:
        while self.peek() == "fn":
            self.compile_fn()
        self.consume("EOF")
        # Patch function call targets now that all entry PCs are known
        for idx, fname, n_args in self.call_patches:
            entry_pc, n_params, _ = self.funcs[fname]
            if n_args != n_params:
                raise SyntaxError(f"Function {fname} expects {n_params} args, got {n_args}")
            self.b[idx] = entry_pc
        return self.ops, self.a, self.b, self.c, self.funcs

    def compile_fn(self) -> None:
        self.consume("fn")
        fname = self.consume("ID")[1]
        self.consume("(")
        params: list[str] = []
        if self.peek() != ")":
            params.append(self.consume("ID")[1])
            while self.peek() == ",":
                self.consume(",")
                params.append(self.consume("ID")[1])
        self.consume(")")

        entry_pc = len(self.ops)
        self.locals = {p: i for i, p in enumerate(params)}
        self.next_reg = len(params)
        self.max_reg = len(params)

        self.compile_block()
        # Implicit return 0 if function falls through
        r0 = self.alloc_reg()
        self.emit(OP_LOADI, r0, 0, 0)
        self.emit(OP_RET, r0, 0, 0)
        self.funcs[fname] = (entry_pc, len(params), self.max_reg + 2)

    def compile_block(self) -> None:
        self.consume("{")
        while self.peek() != "}":
            self.compile_stmt()
        self.consume("}")

    def compile_stmt(self) -> None:
        tk = self.peek()
        if tk == "let":
            self.consume("let")
            name = self.consume("ID")[1]
            self.consume("=")
            saved = self.next_reg
            val_r = self.compile_expr()
            self.consume(";")
            if name not in self.locals:
                dst = saved
                if val_r != dst:
                    self.emit(OP_MOV, dst, val_r, 0)
                self.locals[name] = dst
                self.next_reg = saved + 1
                if self.next_reg > self.max_reg:
                    self.max_reg = self.next_reg
            else:
                self.emit(OP_MOV, self.locals[name], val_r, 0)
                self.next_reg = saved
        elif tk == "mem":
            self.consume("mem")
            self.consume("[")
            saved = self.next_reg
            idx_r = self.compile_expr()
            self.consume("]")
            self.consume("=")
            val_r = self.compile_expr()
            self.consume(";")
            self.emit(OP_MSTORE, idx_r, val_r, 0)
            self.next_reg = saved
        elif tk == "if":
            self.consume("if")
            self.consume("(")
            saved = self.next_reg
            cond_r = self.compile_expr()
            self.consume(")")
            jmpf_idx = self.emit(OP_JMPF, cond_r, 0, 0)
            self.next_reg = saved
            self.compile_block()
            if self.peek() == "else":
                self.consume("else")
                jmp_end = self.emit(OP_JMP, 0, 0, 0)
                self.b[jmpf_idx] = len(self.ops)
                self.compile_block()
                self.a[jmp_end] = len(self.ops)
            else:
                self.b[jmpf_idx] = len(self.ops)
        elif tk == "while":
            self.consume("while")
            loop_pc = len(self.ops)
            self.consume("(")
            saved = self.next_reg
            cond_r = self.compile_expr()
            self.consume(")")
            jmpf_idx = self.emit(OP_JMPF, cond_r, 0, 0)
            self.next_reg = saved
            self.compile_block()
            self.emit(OP_JMP, loop_pc, 0, 0)
            self.b[jmpf_idx] = len(self.ops)
        elif tk == "return":
            self.consume("return")
            saved = self.next_reg
            val_r = self.compile_expr()
            self.consume(";")
            self.emit(OP_RET, val_r, 0, 0)
            self.next_reg = saved
        else:
            name = self.consume("ID")[1]
            self.consume("=")
            saved = self.next_reg
            val_r = self.compile_expr()
            self.consume(";")
            self.emit(OP_MOV, self.locals[name], val_r, 0)
            self.next_reg = saved

    def compile_expr(self) -> int:
        return self.compile_bitor()

    def compile_bitor(self) -> int:
        lhs = self.compile_bitxor()
        while self.peek() == "|":
            self.consume("|")
            rhs = self.compile_bitxor()
            dst = self.alloc_reg()
            self.emit(OP_BOR, dst, lhs, rhs)
            lhs = dst
        return lhs

    def compile_bitxor(self) -> int:
        lhs = self.compile_bitand()
        while self.peek() == "^":
            self.consume("^")
            rhs = self.compile_bitand()
            dst = self.alloc_reg()
            self.emit(OP_BXOR, dst, lhs, rhs)
            lhs = dst
        return lhs

    def compile_bitand(self) -> int:
        lhs = self.compile_cmp()
        while self.peek() == "&":
            self.consume("&")
            rhs = self.compile_cmp()
            dst = self.alloc_reg()
            self.emit(OP_BAND, dst, lhs, rhs)
            lhs = dst
        return lhs

    def compile_cmp(self) -> int:
        lhs = self.compile_shift()
        tk = self.peek()
        if tk in ("<", "<=", ">", ">=", "==", "!="):
            self.consume(tk)
            rhs = self.compile_shift()
            dst = self.alloc_reg()
            if tk == "<":
                self.emit(OP_LT, dst, lhs, rhs)
            elif tk == "<=":
                self.emit(OP_LE, dst, lhs, rhs)
            elif tk == ">":
                self.emit(OP_LT, dst, rhs, lhs)
            elif tk == ">=":
                self.emit(OP_LE, dst, rhs, lhs)
            elif tk == "==":
                self.emit(OP_EQ, dst, lhs, rhs)
            else:
                self.emit(OP_NE, dst, lhs, rhs)
            return dst
        return lhs

    def compile_shift(self) -> int:
        lhs = self.compile_add()
        while self.peek() in ("<<", ">>"):
            tk = self.consume()[0]
            rhs = self.compile_add()
            dst = self.alloc_reg()
            self.emit(OP_SHL if tk == "<<" else OP_SHR, dst, lhs, rhs)
            lhs = dst
        return lhs

    def compile_add(self) -> int:
        lhs = self.compile_mul()
        while self.peek() in ("+", "-"):
            tk = self.consume()[0]
            rhs = self.compile_mul()
            dst = self.alloc_reg()
            self.emit(OP_ADD if tk == "+" else OP_SUB, dst, lhs, rhs)
            lhs = dst
        return lhs

    def compile_mul(self) -> int:
        lhs = self.compile_unary()
        while self.peek() in ("*", "/", "%"):
            tk = self.consume()[0]
            rhs = self.compile_unary()
            dst = self.alloc_reg()
            if tk == "*":
                self.emit(OP_MUL, dst, lhs, rhs)
            elif tk == "/":
                self.emit(OP_DIV, dst, lhs, rhs)
            else:
                self.emit(OP_MOD, dst, lhs, rhs)
            lhs = dst
        return lhs

    def compile_unary(self) -> int:
        if self.peek() == "-":
            self.consume("-")
            sub = self.compile_unary()
            dst = self.alloc_reg()
            self.emit(OP_NEG, dst, sub, 0)
            return dst
        return self.compile_primary()

    def compile_primary(self) -> int:
        tk = self.peek()
        if tk == "INT":
            val = int(self.consume("INT")[1])
            dst = self.alloc_reg()
            self.emit(OP_LOADI, dst, val, 0)
            return dst
        if tk == "mem":
            self.consume("mem")
            self.consume("[")
            idx_r = self.compile_expr()
            self.consume("]")
            dst = self.alloc_reg()
            self.emit(OP_MLOAD, dst, idx_r, 0)
            return dst
        if tk == "(":
            self.consume("(")
            r = self.compile_expr()
            self.consume(")")
            return r
        name = self.consume("ID")[1]
        if self.peek() == "(":
            self.consume("(")
            arg_regs: list[int] = []
            if self.peek() != ")":
                arg_regs.append(self.compile_expr())
                while self.peek() == ",":
                    self.consume(",")
                    arg_regs.append(self.compile_expr())
            self.consume(")")
            # Place arguments in contiguous registers starting at base
            base = self.next_reg
            for ar in arg_regs:
                slot = self.alloc_reg()
                if ar != slot:
                    self.emit(OP_MOV, slot, ar, 0)
            dst = self.alloc_reg()
            # Encode (base << 8) | len(arg_regs) into c
            call_idx = self.emit(OP_CALL, dst, 0, (base << 8) | len(arg_regs))
            self.call_patches.append((call_idx, name, len(arg_regs)))
            return dst
        return self.locals[name]


def _run_vm(
    ops: list[int],
    a_arr: list[int],
    b_arr: list[int],
    c_arr: list[int],
    entry_pc: int,
    args: list[int],
    frame_size: int,
    mem: list[int],
) -> tuple[int, int]:
    """Tight register-VM interpreter loop."""
    regs = [0] * frame_size
    for i, v in enumerate(args):
        regs[i] = v
    call_stack: list[tuple[int, list[int], int]] = []
    pc = entry_pc
    steps = 0

    while True:
        op = ops[pc]
        a = a_arr[pc]
        b = b_arr[pc]
        c = c_arr[pc]
        pc += 1
        steps += 1

        if op == OP_LOADI:
            regs[a] = b
        elif op == OP_MOV:
            regs[a] = regs[b]
        elif op == OP_ADD:
            regs[a] = regs[b] + regs[c]
        elif op == OP_SUB:
            regs[a] = regs[b] - regs[c]
        elif op == OP_MUL:
            regs[a] = regs[b] * regs[c]
        elif op == OP_DIV:
            regs[a] = regs[b] // regs[c]
        elif op == OP_MOD:
            regs[a] = regs[b] % regs[c]
        elif op == OP_BAND:
            regs[a] = regs[b] & regs[c]
        elif op == OP_BOR:
            regs[a] = regs[b] | regs[c]
        elif op == OP_BXOR:
            regs[a] = regs[b] ^ regs[c]
        elif op == OP_SHL:
            regs[a] = regs[b] << regs[c]
        elif op == OP_SHR:
            regs[a] = regs[b] >> regs[c]
        elif op == OP_LT:
            regs[a] = 1 if regs[b] < regs[c] else 0
        elif op == OP_LE:
            regs[a] = 1 if regs[b] <= regs[c] else 0
        elif op == OP_EQ:
            regs[a] = 1 if regs[b] == regs[c] else 0
        elif op == OP_NE:
            regs[a] = 1 if regs[b] != regs[c] else 0
        elif op == OP_NEG:
            regs[a] = -regs[b]
        elif op == OP_JMP:
            pc = a
        elif op == OP_JMPF:
            if regs[a] == 0:
                pc = b
        elif op == OP_MLOAD:
            regs[a] = mem[regs[b]]
        elif op == OP_MSTORE:
            mem[regs[a]] = regs[b]
        elif op == OP_CALL:
            arg_base = c >> 8
            n_args = c & 0xFF
            new_regs = [0] * frame_size
            for i in range(n_args):
                new_regs[i] = regs[arg_base + i]
            call_stack.append((pc, regs, a))
            regs = new_regs
            pc = b
        elif op == OP_RET:
            ret_val = regs[a]
            if not call_stack:
                return ret_val, steps
            pc, regs, dst_reg = call_stack.pop()
            regs[dst_reg] = ret_val
        elif op == OP_HALT:
            return regs[a], steps


class _ExprEvaluator:
    """Direct recursive-descent arithmetic/bitwise expression evaluator."""
    __slots__ = ("tokens", "pos", "x", "y", "z")

    def __init__(self, tokens: list[tuple[str, str]], x: int, y: int, z: int) -> None:
        self.tokens = tokens
        self.pos = 0
        self.x = x
        self.y = y
        self.z = z

    def eval_or(self) -> int:
        v = self.eval_xor()
        toks = self.tokens
        while toks[self.pos][0] == "|":
            self.pos += 1
            v = v | self.eval_xor()
        return v

    def eval_xor(self) -> int:
        v = self.eval_and()
        toks = self.tokens
        while toks[self.pos][0] == "^":
            self.pos += 1
            v = v ^ self.eval_and()
        return v

    def eval_and(self) -> int:
        v = self.eval_add()
        toks = self.tokens
        while toks[self.pos][0] == "&":
            self.pos += 1
            v = v & self.eval_add()
        return v

    def eval_add(self) -> int:
        v = self.eval_mul()
        toks = self.tokens
        while True:
            tk = toks[self.pos][0]
            if tk == "+":
                self.pos += 1
                v = v + self.eval_mul()
            elif tk == "-":
                self.pos += 1
                v = v - self.eval_mul()
            else:
                return v

    def eval_mul(self) -> int:
        v = self.eval_atom()
        toks = self.tokens
        while True:
            tk = toks[self.pos][0]
            if tk == "*":
                self.pos += 1
                v = v * self.eval_atom()
            elif tk == "/":
                self.pos += 1
                d = self.eval_atom()
                v = v // d if d != 0 else v
            elif tk == "%":
                self.pos += 1
                d = self.eval_atom()
                v = v % d if d != 0 else v
            else:
                return v

    def eval_atom(self) -> int:
        tk, val = self.tokens[self.pos]
        self.pos += 1
        if tk == "INT":
            return int(val)
        if tk == "ID":
            if val == "x":
                return self.x
            if val == "y":
                return self.y
            return self.z
        if tk == "(":
            v = self.eval_or()
            self.pos += 1  # consume ')'
            return v
        if tk == "-":
            return -self.eval_atom()
        return 0


_VM_PROGRAM_SOURCE = """
fn fib_rec(n) {
    if (n <= 1) {
        return n;
    }
    return fib_rec(n - 1) + fib_rec(n - 2);
}

fn fib_mod_kernel(n_rec, n_iter) {
    let base = fib_rec(n_rec);
    let a = 1;
    let b = 1;
    let acc = base;
    let i = 0;
    while (i < n_iter) {
        let nxt = (a + b) % 1000000007;
        a = b;
        b = nxt;
        acc = (acc * 31 + nxt) & 1073741823;
        i = i + 1;
    }
    return acc;
}

fn prime_sieve(limit) {
    let i = 0;
    while (i <= limit) {
        mem[i] = 1;
        i = i + 1;
    }
    mem[0] = 0;
    mem[1] = 0;
    let p = 2;
    while (p * p <= limit) {
        if (mem[p] == 1) {
            let m = p * p;
            while (m <= limit) {
                mem[m] = 0;
                m = m + p;
            }
        }
        p = p + 1;
    }
    let count = 0;
    let h = 0;
    let k = 2;
    while (k <= limit) {
        if (mem[k] == 1) {
            count = count + 1;
            h = (h * 131 + k * count) & 1073741823;
        }
        k = k + 1;
    }
    return (count << 30) | h;
}

fn collatz_poly(limit) {
    let total = 0;
    let n = 2;
    while (n <= limit) {
        let v = n;
        let s = 0;
        while (v > 1) {
            if ((v & 1) == 0) {
                v = v >> 1;
            } else {
                v = v * 3 + 1;
            }
            s = s + 1;
        }
        total = ((total * 33) ^ (s * 17 + n)) & 1073741823;
        n = n + 1;
    }
    return total;
}
"""


def setup_bytecode_vm_and_expr_eval(quick: bool) -> dict[str, Any]:
    if quick:
        fib_rec_n = 13
        fib_iter_n = 3_000
        sieve_limit = 3_000
        collatz_limit = 600
        expr_count = 250
    else:
        fib_rec_n = 17
        fib_iter_n = 36_000
        sieve_limit = 36_000
        collatz_limit = 6_500
        expr_count = 2_400

    # Generate deterministic batch of nested expressions for the direct evaluator
    expr_sources: list[str] = []
    for i in range(expr_count):
        a = (i % 19) + 3
        b = ((i * 7) % 23) + 5
        c = ((i * 13) % 11) + 2
        expr_sources.append(
            f"((x * {a} + y * {b}) ^ (z * {c} - {a + b})) + ((x + y) % {b + 1}) * (z & 255) | ({c} * {a})"
        )

    return {
        "source": _VM_PROGRAM_SOURCE,
        "fib_rec_n": fib_rec_n,
        "fib_iter_n": fib_iter_n,
        "sieve_limit": sieve_limit,
        "collatz_limit": collatz_limit,
        "expr_sources": expr_sources,
    }


def run_bytecode_vm_and_expr_eval(ctx: dict[str, Any]) -> tuple[str, float, dict[str, Any]]:
    # 1. Lex & compile the mini-language source into flat register bytecode
    tokens = _tokenize(ctx["source"])
    compiler = _MiniCompiler(tokens)
    ops, a_arr, b_arr, c_arr, funcs = compiler.compile_program()

    max_frame = max(f[2] for f in funcs.values())
    sieve_limit: int = ctx["sieve_limit"]
    mem = [0] * (sieve_limit + 2)

    # 2. Execute the 3 compiled kernels on the register VM
    fib_pc = funcs["fib_mod_kernel"][0]
    fib_res, s1 = _run_vm(
        ops, a_arr, b_arr, c_arr, fib_pc,
        [ctx["fib_rec_n"], ctx["fib_iter_n"]], max_frame, mem,
    )

    sieve_pc = funcs["prime_sieve"][0]
    sieve_packed, s2 = _run_vm(
        ops, a_arr, b_arr, c_arr, sieve_pc,
        [sieve_limit], max_frame, mem,
    )
    prime_count = sieve_packed >> 30
    prime_hash = sieve_packed & 0x3FFFFFFF

    collatz_pc = funcs["collatz_poly"][0]
    collatz_res, s3 = _run_vm(
        ops, a_arr, b_arr, c_arr, collatz_pc,
        [ctx["collatz_limit"]], max_frame, mem,
    )

    # 3. Tokenize & evaluate expression batch via direct recursive-descent evaluator
    expr_hash = 0
    expr_sources: list[str] = ctx["expr_sources"]
    for i, esrc in enumerate(expr_sources):
        etoks = _tokenize(esrc)
        ev = _ExprEvaluator(etoks, (i * 17 + 11) & 1023, (i * 29 + 7) & 1023, (i * 43 + 3) & 1023)
        val = ev.eval_or()
        expr_hash = ((expr_hash * 131) ^ (val & 0x3FFFFFFF)) & 0xFFFFFFFFFF

    total_vm_ops = s1 + s2 + s3
    summary = {
        "fib_res": fib_res,
        "prime_count": prime_count,
        "prime_hash": prime_hash,
        "collatz_res": collatz_res,
        "expr_hash": expr_hash,
        "total_vm_ops": total_vm_ops,
        "exprs_evaluated": len(expr_sources),
    }
    digest = hashlib.sha256(
        json.dumps(summary, sort_keys=True).encode("utf-8")
    ).hexdigest()
    return digest, float(total_vm_ops), {
        "vm_ops": total_vm_ops,
        "prime_count": prime_count,
        "exprs": len(expr_sources),
    }


# =============================================================================
# Kernel Registry & Runner Harness
# =============================================================================

KERNEL_SPECS: list[dict[str, Any]] = [
    {
        "name": "numpy_seam_carving",
        "category": "numpy_kernel",
        "requires_numpy": True,
        "ops_unit": "dp_cells/s",
        "setup": setup_numpy_seam_carving,
        "run": run_numpy_seam_carving,
        "summary": "2D NumPy float64 content-aware seam carving (DP + backtracking)",
    },
    {
        "name": "fixed_key_dict_marshal",
        "category": "pure_python",
        "requires_numpy": False,
        "ops_unit": "records/s",
        "setup": setup_fixed_key_dict_marshal,
        "run": run_fixed_key_dict_marshal,
        "summary": "260k fixed-key dict validation, wire marshaling & aggregation",
    },
    {
        "name": "raytrace_spheres_vec3",
        "category": "pure_python",
        "requires_numpy": False,
        "ops_unit": "pixels/s",
        "setup": setup_raytrace_spheres_vec3,
        "run": run_raytrace_spheres_vec3,
        "summary": "Pure-Python 3D ray-sphere tracer (Vec3 slots, shadows, reflections)",
    },
    {
        "name": "astar_grid_pathfinding",
        "category": "numpy_kernel",
        "requires_numpy": True,
        "ops_unit": "nodes/s",
        "setup": setup_astar_grid_pathfinding,
        "run": run_astar_grid_pathfinding,
        "summary": "2D A* shortest-path search over weighted NumPy terrain grid",
    },
    {
        "name": "bytecode_vm_and_expr_eval",
        "category": "pure_python",
        "requires_numpy": False,
        "ops_unit": "vm_ops/s",
        "setup": setup_bytecode_vm_and_expr_eval,
        "run": run_bytecode_vm_and_expr_eval,
        "summary": "Recursive-descent compiler + flat register VM + expression evaluator",
    },
]

KERNEL_BY_NAME: dict[str, dict[str, Any]] = {spec["name"]: spec for spec in KERNEL_SPECS}
ALL_KERNELS: list[str] = [spec["name"] for spec in KERNEL_SPECS]


def _detect_runtime() -> tuple[bool, str, str]:
    is_pyjit = (
        ("pyjit" in sys.version.lower())
        or ("3.16" in sys.version and hasattr(sys, "_is_gil_enabled"))
        or ("PYTHON_JIT" in os.environ)
    )
    jit_mode = os.environ.get("PYTHON_JIT", "n/a") if is_pyjit else "n/a"
    trace_mode = os.environ.get("PYTHON_TRACE", "n/a") if is_pyjit else "n/a"
    return is_pyjit, jit_mode, trace_mode


def run_kernel(
    spec: dict[str, Any],
    warmup: int,
    iters: int,
    quick: bool,
) -> dict[str, Any]:
    is_pyjit, jit_mode, trace_mode = _detect_runtime()
    base_info: dict[str, Any] = {
        "benchmark": spec["name"],
        "category": spec["category"],
        "requires_numpy": spec["requires_numpy"],
        "quick": quick,
        "python_version": sys.version.split()[0],
        "implementation": "pyjit" if is_pyjit else "cpython",
        "jit": jit_mode,
        "trace": trace_mode,
        "numpy_version": np.__version__ if np is not None else None,
        "iterations": iters,
        "warmup": warmup,
    }

    if spec["requires_numpy"] and np is None:
        base_info.update({
            "skipped": True,
            "reason": "numpy not installed",
        })
        return base_info

    setup_fn: Callable[[bool], dict[str, Any]] = spec["setup"]
    run_fn: Callable[[dict[str, Any]], tuple[str, float, dict[str, Any]]] = spec["run"]

    ctx = setup_fn(quick)

    digest = ""
    work_units = 0.0
    metrics: dict[str, Any] = {}
    for _ in range(warmup):
        digest, work_units, metrics = run_fn(ctx)

    times: list[float] = []
    for _ in range(iters):
        t0 = time.perf_counter()
        d, work_units, metrics = run_fn(ctx)
        dt = time.perf_counter() - t0
        if digest and d != digest:
            raise RuntimeError(
                f"Non-deterministic digest in {spec['name']}: {d} != {digest}"
            )
        digest = d
        times.append(dt)

    rss_mb = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1024.0
    med = statistics.median(times)
    base_info.update({
        "skipped": False,
        "times_s": [round(x, 6) for x in times],
        "median_s": round(med, 6),
        "min_s": round(min(times), 6),
        "max_s": round(max(times), 6),
        "ops_per_sec": round(work_units / med, 2) if med > 0 else 0.0,
        "ops_unit": spec["ops_unit"],
        "rss_mb": round(rss_mb, 2),
        "digest": digest,
        "metrics": metrics,
    })
    return base_info


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Pure JIT Showcase — 5 compute kernels (stdlib + optional NumPy)"
    )
    parser.add_argument(
        "--kernel",
        choices=ALL_KERNELS,
        default=None,
        help="Run a single kernel and emit one JSON record to stdout",
    )
    parser.add_argument(
        "--only",
        nargs="+",
        choices=ALL_KERNELS,
        default=None,
        help="Run a subset of kernels",
    )
    parser.add_argument("--warmup", type=int, default=None)
    parser.add_argument("--iters", type=int, default=None)
    parser.add_argument(
        "--quick",
        action="store_true",
        help="Run scaled-down ~0.05-0.15s smoke workloads",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit JSON output even when running multiple kernels",
    )
    args = parser.parse_args()

    warmup = args.warmup if args.warmup is not None else (1 if args.quick else 2)
    iters = args.iters if args.iters is not None else (1 if args.quick else 3)

    if args.kernel is not None:
        rec = run_kernel(KERNEL_BY_NAME[args.kernel], warmup=warmup, iters=iters, quick=args.quick)
        print(json.dumps(rec))
        return

    selected = args.only if args.only else ALL_KERNELS
    results = [
        run_kernel(KERNEL_BY_NAME[name], warmup=warmup, iters=iters, quick=args.quick)
        for name in selected
    ]

    if args.json:
        print(json.dumps({"results": results}, indent=2))
        return

    mode_str = "QUICK" if args.quick else "FULL"
    np_str = f"numpy {np.__version__}" if np is not None else "no numpy (NumPy kernels skipped)"
    print(f"Pure JIT Showcase ({mode_str}) | Python {sys.version.split()[0]} | {np_str}")
    print("-" * 102)
    print(f"{'Kernel':27s} | {'Median':>9s} | {'Throughput':>19s} | {'RSS':>8s} | {'SHA-256 Digest':>20s}")
    print("-" * 102)
    for r in results:
        if r["skipped"]:
            print(f"{r['benchmark']:27s} | {'SKIPPED':>9s} | {r['reason']:>19s} | {'—':>8s} | {'—':>20s}")
        else:
            tput = f"{r['ops_per_sec']:,.0f} {r['ops_unit']}"
            print(
                f"{r['benchmark']:27s} | {r['median_s']:8.4f}s | {tput:>19s} | "
                f"{r['rss_mb']:6.1f}MB | {r['digest'][:16]}..."
            )
    print("-" * 102)


if __name__ == "__main__":
    main()
