#!/usr/bin/env python3
"""Zero-dependency SVG benchmark & acceptance chart generator for rk3576_ipc_ota.

Reads raw CSV evidence from bench_logs/ (and optional sibling
rk3576_edge_vision/bench_logs/stage5_soak12h/) and emits crisp vector SVGs
into docs/assets/. Contains zero private IPs or host paths.

Usage:
    python3 bench/generate_charts.py
"""

from __future__ import annotations

import csv
import math
import statistics
import sys
from pathlib import Path
from typing import Callable, Iterable, Sequence
from xml.sax.saxutils import escape

ROOT = Path(__file__).resolve().parent.parent
LOGS = ROOT / "bench_logs"
SIBLING_SOAK = ROOT.parent / "rk3576_edge_vision" / "bench_logs" / "stage5_soak12h" / "soak_daemon_metrics.csv"
OUT = ROOT / "docs" / "assets"

FONT = (
    "-apple-system, BlinkMacSystemFont, 'Segoe UI', 'Ubuntu', "
    "'DejaVu Sans', Arial, sans-serif"
)
MONO = "'SFMono-Regular', Consolas, 'Ubuntu Mono', 'DejaVu Sans Mono', monospace"

C_BG = "#ffffff"
C_PANEL = "#f8fafc"
C_BORDER = "#e2e8f0"
C_GRID = "#e2e8f0"
C_AXIS = "#94a3b8"
C_INK = "#0f172a"
C_SUB = "#475569"
C_MUTED = "#64748b"

C_BLUE = "#2563eb"
C_TEAL = "#0d9488"
C_ORANGE = "#ea580c"
C_RED = "#dc2626"
C_VIOLET = "#7c3aed"
C_SKY = "#0284c7"
C_GREEN = "#16a34a"
C_AMBER = "#d97706"
C_SLATE = "#64748b"


def read_csv(path: Path) -> list[dict[str, str]]:
    with path.open("r", encoding="utf-8", newline="") as f:
        return list(csv.DictReader(f))


def esc(text: str) -> str:
    return escape(str(text), {'"': "&quot;", "'": "&apos;"})


def mean(vals: Iterable[float]) -> float:
    lst = list(vals)
    return statistics.fmean(lst) if lst else 0.0


def fmt_num(v: float, decimals: int = 1) -> str:
    if abs(v) < 1e-9:
        v = 0.0
    if decimals == 0:
        return f"{v:.0f}"
    if abs(v - round(v)) < 1e-6 and decimals <= 2:
        return f"{v:.0f}"
    return f"{v:.{decimals}f}"


def svg_header(w: int, h: int, title: str, subtitle: str, badge: str = "") -> list[str]:
    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" '
        f'viewBox="0 0 {w} {h}" role="img" aria-label="{esc(title)}">',
        f'<rect x="0.5" y="0.5" width="{w-1}" height="{h-1}" rx="12" fill="{C_BG}" stroke="{C_BORDER}" stroke-width="1"/>',
        f'<rect x="0" y="0" width="{w}" height="6" rx="12" fill="{C_TEAL}"/>',
        f'<rect x="0" y="3" width="{w}" height="3" fill="{C_TEAL}"/>',
        f'<text x="32" y="38" font-family="{FONT}" font-size="18.2" font-weight="700" fill="{C_INK}">{esc(title)}</text>',
        f'<text x="32" y="59" font-family="{FONT}" font-size="12.5" fill="{C_SUB}">{esc(subtitle)}</text>',
    ]
    if badge:
        bw = max(110, len(badge) * 7.2 + 24)
        bx = w - 32 - bw
        parts.extend([
            f'<rect x="{bx:.1f}" y="20" width="{bw:.1f}" height="28" rx="14" fill="#f0fdfa" stroke="#99f6e4" stroke-width="1"/>',
            f'<text x="{bx + bw/2:.1f}" y="38.5" text-anchor="middle" font-family="{FONT}" font-size="11.5" font-weight="600" fill="{C_TEAL}">{esc(badge)}</text>',
        ])
    parts.append(f'<line x1="32" y1="72" x2="{w-32}" y2="72" stroke="{C_BORDER}" stroke-width="1"/>')
    return parts


def svg_footer(w: int, h: int, text: str) -> list[str]:
    return [
        f'<line x1="32" y1="{h-34}" x2="{w-32}" y2="{h-34}" stroke="{C_BORDER}" stroke-width="1"/>',
        f'<text x="32" y="{h-15}" font-family="{FONT}" font-size="9.8" fill="{C_MUTED}">{esc(text)}</text>',
        f'<text x="{w-32}" y="{h-15}" text-anchor="end" font-family="{MONO}" font-size="9.8" fill="{C_MUTED}">bench/generate_charts.py</text>',
        "</svg>",
    ]


def polyline_points(xs: Sequence[float], ys: Sequence[float]) -> str:
    return " ".join(f"{x:.1f},{y:.1f}" for x, y in zip(xs, ys))


def draw_panel_frame(
    out: list[str],
    px: float,
    py: float,
    pw: float,
    ph: float,
    title: str,
    unit: str,
    x_ticks: list[tuple[float, str]],
    y_min: float,
    y_max: float,
    y_ticks: list[float],
    y_fmt: Callable[[float], str] = lambda v: fmt_num(v, 1),
    x_label: str = "",
    legend: list[tuple[str, str, str]] | None = None,
) -> tuple[Callable[[float, float, float], float], Callable[[float], float]]:
    mx_l, mx_r, my_t, my_b = 58.0, 16.0, (48.0 if legend else 34.0), (34.0 if x_label else 24.0)
    ix, iy = px + mx_l, py + my_t
    iw, ih = pw - mx_l - mx_r, ph - my_t - my_b

    out.append(f'<rect x="{px:.1f}" y="{py:.1f}" width="{pw:.1f}" height="{ph:.1f}" rx="8" fill="{C_PANEL}" stroke="{C_BORDER}" stroke-width="1"/>')
    out.append(f'<rect x="{ix:.1f}" y="{iy:.1f}" width="{iw:.1f}" height="{ih:.1f}" fill="{C_BG}" stroke="#e2e8f0" stroke-width="0.8"/>')
    out.append(f'<text x="{px+14:.1f}" y="{py+20:.1f}" font-family="{FONT}" font-size="12.2" font-weight="700" fill="{C_INK}">{esc(title)}</text>')
    if unit:
        out.append(f'<text x="{px+pw-14:.1f}" y="{py+20:.1f}" text-anchor="end" font-family="{FONT}" font-size="10" fill="{C_MUTED}">{esc(unit)}</text>')
    if legend:
        lx = px + 14
        ly = py + 35
        for label, color, kind in legend:
            if kind == "line":
                out.append(f'<line x1="{lx:.1f}" y1="{ly-3.5:.1f}" x2="{lx+12:.1f}" y2="{ly-3.5:.1f}" stroke="{color}" stroke-width="2.2"/>')
            elif kind == "dash":
                out.append(f'<line x1="{lx:.1f}" y1="{ly-3.5:.1f}" x2="{lx+12:.1f}" y2="{ly-3.5:.1f}" stroke="{color}" stroke-width="1.8" stroke-dasharray="4,2.5"/>')
            else:
                out.append(f'<rect x="{lx:.1f}" y="{ly-8.5:.1f}" width="10" height="10" rx="2" fill="{color}"/>')
            out.append(f'<text x="{lx+15:.1f}" y="{ly:.1f}" font-family="{FONT}" font-size="10.0" fill="{C_SUB}">{esc(label)}</text>')
            lx += len(label) * 6.0 + 28

    def map_y(v: float) -> float:
        return iy + ih - (v - y_min) / max(y_max - y_min, 1e-12) * ih

    def map_x(v: float, xmin: float, xmax: float) -> float:
        return ix + (v - xmin) / max(xmax - xmin, 1e-12) * iw

    for yt in y_ticks:
        yy = map_y(yt)
        if iy - 1 <= yy <= iy + ih + 1:
            out.append(f'<line x1="{ix:.1f}" y1="{yy:.1f}" x2="{ix+iw:.1f}" y2="{yy:.1f}" stroke="{C_GRID}" stroke-width="1" stroke-dasharray="3,3"/>')
            out.append(f'<text x="{ix-7:.1f}" y="{yy+3.5:.1f}" text-anchor="end" font-family="{MONO}" font-size="9.8" fill="{C_MUTED}">{esc(y_fmt(yt))}</text>')

    out.append(f'<line x1="{ix:.1f}" y1="{iy+ih:.1f}" x2="{ix+iw:.1f}" y2="{iy+ih:.1f}" stroke="{C_AXIS}" stroke-width="1.1"/>')
    out.append(f'<line x1="{ix:.1f}" y1="{iy:.1f}" x2="{ix:.1f}" y2="{iy+ih:.1f}" stroke="{C_AXIS}" stroke-width="1.1"/>')
    for fx, label in x_ticks:
        xx = ix + fx * iw
        out.append(f'<line x1="{xx:.1f}" y1="{iy+ih:.1f}" x2="{xx:.1f}" y2="{iy+ih+4:.1f}" stroke="{C_AXIS}" stroke-width="1"/>')
        out.append(f'<text x="{xx:.1f}" y="{iy+ih+15:.1f}" text-anchor="middle" font-family="{MONO}" font-size="9.6" fill="{C_MUTED}">{esc(label)}</text>')
    if x_label:
        out.append(f'<text x="{ix+iw/2:.1f}" y="{iy+ih+29:.1f}" text-anchor="middle" font-family="{FONT}" font-size="10.4" fill="{C_SUB}">{esc(x_label)}</text>')
    return map_x, map_y


def draw_kpi_card(
    out: list[str], x: float, y: float, w: float, h: float,
    label: str, value: str, detail: str, color: str
) -> None:
    out.extend([
        f'<rect x="{x:.1f}" y="{y:.1f}" width="{w:.1f}" height="{h:.1f}" rx="8" fill="{C_PANEL}" stroke="{C_BORDER}" stroke-width="1"/>',
        f'<rect x="{x:.1f}" y="{y:.1f}" width="4" height="{h:.1f}" rx="2" fill="{color}"/>',
        f'<text x="{x+14:.1f}" y="{y+19:.1f}" font-family="{FONT}" font-size="10.5" font-weight="600" fill="{C_MUTED}">{esc(label)}</text>',
        f'<text x="{x+14:.1f}" y="{y+42:.1f}" font-family="{MONO}" font-size="19" font-weight="700" fill="{C_INK}">{esc(value)}</text>',
        f'<text x="{x+14:.1f}" y="{y+58:.1f}" font-family="{FONT}" font-size="10" fill="{C_SUB}">{esc(detail)}</text>',
    ])


def save_svg(name: str, parts: list[str]) -> Path:
    OUT.mkdir(parents=True, exist_ok=True)
    path = OUT / name
    path.write_text("\n".join(parts) + "\n", encoding="utf-8")
    return path


# ---------------------------------------------------------------------------
# Chart 1: Stage 5 Group 3 — SHM Bus vs Pipe / UDS (Latency, Tput, Whisker, CRC32)
# ---------------------------------------------------------------------------
def chart_stage5_shm_latency_throughput() -> Path:
    rows = read_csv(LOGS / "stage5_shm_bench" / "02_ipc_bus_summary_a72.csv")
    idx: dict[tuple[str, int], dict[str, str]] = {
        (r["transport"], int(r["msg_bytes"])): r for r in rows
    }

    w, h = 1140, 700
    out = svg_header(
        w, h,
        "Stage 5 · Lock-Free SHM Bus vs Pipe & UDS (RK3576 Cortex-A72, cpu4 ↔ cpu5)",
        "Two independent fork() processes · lossless flow control · CLOCK_MONOTONIC RTT/2 one-way latency · 0 dirty drops / 0 CRC errors",
        "1 KB P99: 0.65 µs · 5.03 GB/s",
    )

    kpis = [
        ("1 KB P99 LATENCY", "0.65 µs", "18.3× faster than pipe · 23.1× vs UDS", C_BLUE),
        ("PEAK THROUGHPUT", "5.03 GB/s", "64 KB shm_seqlock_efd (5.8× vs pipe)", C_TEAL),
        ("1 MB THROUGHPUT", "4.32 GB/s", "P99 142.8 µs vs pipe 839.3 µs", C_VIOLET),
        ("SIGKILL RECOVERY", "0 µs", "EAGAIN · dirty_drop=1 · no deadlock", C_GREEN),
    ]
    kw = (w - 64 - 36) / 4
    for i, (lab, val, det, col) in enumerate(kpis):
        draw_kpi_card(out, 32 + i * (kw + 12), 84, kw, 64, lab, val, det, col)

    pw, ph = (w - 64 - 16) / 2, 238
    y0 = 164

    # P1: One-way P99 latency (log10 scale, 0.3..30000 us)
    sizes = [(1024, "1 KB"), (65536, "64 KB"), (1048576, "1 MB")]
    t_lat = [
        ("shm_seqlock_poll", "shm_poll", C_BLUE),
        ("shm_seqlock_efd", "shm_efd", C_TEAL),
        ("uds_stream", "uds", C_ORANGE),
        ("pipe", "pipe", C_RED),
        ("shm_seqlock_crc32_efd", "crc32", C_VIOLET),
    ]
    l_min, l_max = math.log10(0.3), math.log10(40000.0)
    _, my = draw_panel_frame(
        out, 32, y0, pw, ph, "One-Way P99 Latency (µs, log scale · lower better)", "µs",
        [((i + 0.5) / 3.0, lbl) for i, (_, lbl) in enumerate(sizes)],
        l_min, l_max, [math.log10(v) for v in (1, 10, 100, 1000, 10000)],
        lambda v: f"{10**v:.0f}",
        legend=[("poll", C_BLUE, "bar"), ("efd", C_TEAL, "bar"), ("uds", C_ORANGE, "bar"), ("pipe", C_RED, "bar"), ("crc32", C_VIOLET, "bar")]
    )
    ix, iw = 32 + 58, pw - 74
    gw = iw / 3.0
    bw = min(20.0, gw / 6.2)
    for si, (sb, _) in enumerate(sizes):
        gx = ix + (si + 0.5) * gw
        for ti, (tk, _, tcol) in enumerate(t_lat):
            val = float(idx[(tk, sb)]["one_way_p99_us"])
            x = gx + (ti - 2.5) * (bw + 2)
            yt = my(math.log10(val))
            yb = my(l_min)
            out.append(f'<rect x="{x:.1f}" y="{yt:.1f}" width="{bw:.1f}" height="{yb-yt:.1f}" rx="2" fill="{tcol}"/>')
            lbl = f"{val:.2f}" if val < 10 else (f"{val:.0f}" if val < 1000 else f"{val/1000:.1f}k")
            out.append(f'<text x="{x+bw/2:.1f}" y="{yt-3.5:.1f}" text-anchor="middle" font-family="{MONO}" font-size="7.6" font-weight="600" fill="{tcol}">{lbl}</text>')

    # P2: Throughput (GB/s, linear 0..5.8)
    t_tp = [
        ("shm_seqlock_poll", "poll", C_BLUE),
        ("shm_seqlock_efd", "efd", C_TEAL),
        ("uds_stream", "uds", C_ORANGE),
        ("pipe", "pipe", C_RED),
    ]
    _, my = draw_panel_frame(
        out, 32 + pw + 16, y0, pw, ph, "Lossless Throughput (GB/s · higher better)", "GB/s",
        [((i + 0.5) / 3.0, lbl) for i, (_, lbl) in enumerate(sizes)],
        0.0, 5.8, [0, 1, 2, 3, 4, 5], lambda v: fmt_num(v, 0),
        legend=[("poll", C_BLUE, "bar"), ("efd", C_TEAL, "bar"), ("uds", C_ORANGE, "bar"), ("pipe", C_RED, "bar")]
    )
    ix = 32 + pw + 16 + 58
    bw = min(24.0, gw / 5.0)
    for si, (sb, _) in enumerate(sizes):
        gx = ix + (si + 0.5) * gw
        for ti, (tk, _, tcol) in enumerate(t_tp):
            val = float(idx[(tk, sb)]["tput_gbps"])
            x = gx + (ti - 2.0) * (bw + 3)
            yt = my(val)
            yb = my(0.0)
            out.append(f'<rect x="{x:.1f}" y="{yt:.1f}" width="{bw:.1f}" height="{yb-yt:.1f}" rx="2.5" fill="{tcol}"/>')
            out.append(f'<text x="{x+bw/2:.1f}" y="{yt-4:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.2" font-weight="600" fill="{tcol}">{val:.2f}</text>')

    # P3: Native 296 B ABI v2.0 + P50/P95/P99/Max whiskers (log10)
    y1 = y0 + ph + 16
    whisk_items = [
        ("296B libipc_poll", ("libipc_bus_poll", 296), C_BLUE),
        ("296B libipc_efd", ("libipc_bus_efd", 296), C_TEAL),
        ("296B pipe", ("pipe", 296), C_RED),
        ("296B uds", ("uds_stream", 296), C_ORANGE),
        ("1KB shm_poll", ("shm_seqlock_poll", 1024), C_BLUE),
        ("1KB pipe", ("pipe", 1024), C_RED),
        ("64KB shm_poll", ("shm_seqlock_poll", 65536), C_BLUE),
        ("64KB pipe", ("pipe", 65536), C_RED),
        ("1MB shm_poll", ("shm_seqlock_poll", 1048576), C_BLUE),
        ("1MB pipe", ("pipe", 1048576), C_RED),
    ]
    w_min, w_max = math.log10(0.15), math.log10(1500.0)
    _, my = draw_panel_frame(
        out, 32, y1, pw, ph, "Latency Spread: P50 (dot) / P95 (box) / P99–Max (whisker)", "µs",
        [], w_min, w_max, [math.log10(v) for v in (0.2, 1, 10, 100, 1000)],
        lambda v: ("0.2" if v < -0.5 else f"{10**v:.0f}"),
        legend=[("SHM", C_BLUE, "line"), ("efd", C_TEAL, "line"), ("uds", C_ORANGE, "line"), ("pipe", C_RED, "line")]
    )
    ix = 32 + 58
    step_x = iw / len(whisk_items)
    for i, (lbl, key, col) in enumerate(whisk_items):
        r = idx[key]
        p50, p95, p99, mxv = (float(r["one_way_p50_us"]), float(r["one_way_p95_us"]),
                              float(r["one_way_p99_us"]), float(r["one_way_max_us"]))
        cx = ix + (i + 0.5) * step_x
        out.append(f'<line x1="{cx:.1f}" y1="{my(math.log10(p50)):.1f}" x2="{cx:.1f}" y2="{my(math.log10(mxv)):.1f}" stroke="{col}" stroke-width="1.3"/>')
        out.append(f'<rect x="{cx-6:.1f}" y="{my(math.log10(p99)):.1f}" width="12" height="{max(2.0, my(math.log10(p50))-my(math.log10(p99))):.1f}" rx="2" fill="{col}" fill-opacity="0.28" stroke="{col}" stroke-width="1.2"/>')
        out.append(f'<circle cx="{cx:.1f}" cy="{my(math.log10(p50)):.1f}" r="3.0" fill="{col}"/>')
        out.append(f'<line x1="{cx-4:.1f}" y1="{my(math.log10(mxv)):.1f}" x2="{cx+4:.1f}" y2="{my(math.log10(mxv)):.1f}" stroke="{col}" stroke-width="1.4"/>')
        # Short rotated x label
        short_lbl = lbl.split(" ")[0]
        short_sub = lbl.split(" ")[1].replace("libipc_", "ipc_")
        out.append(f'<text x="{cx:.1f}" y="{y1+ph-12:.1f}" text-anchor="middle" font-family="{MONO}" font-size="7.2" fill="{C_MUTED}">{esc(short_lbl)}</text>')
        out.append(f'<text x="{cx:.1f}" y="{y1+ph-3:.1f}" text-anchor="middle" font-family="{MONO}" font-size="6.8" fill="{col}">{esc(short_sub)}</text>')

    # P4: Bitwise ipc_crc32() throughput ceiling
    crc_rows = [
        ("1KB raw", float(idx[("shm_seqlock_poll", 1024)]["tput_gbps"]), C_BLUE),
        ("1KB crc", float(idx[("shm_seqlock_crc32_efd", 1024)]["tput_gbps"]), C_VIOLET),
        ("64KB raw", float(idx[("shm_seqlock_efd", 65536)]["tput_gbps"]), C_TEAL),
        ("64KB crc", float(idx[("shm_seqlock_crc32_efd", 65536)]["tput_gbps"]), C_VIOLET),
        ("1MB raw", float(idx[("shm_seqlock_poll", 1048576)]["tput_gbps"]), C_BLUE),
        ("1MB crc", float(idx[("shm_seqlock_crc32_efd", 1048576)]["tput_gbps"]), C_VIOLET),
    ]
    _, my = draw_panel_frame(
        out, 32 + pw + 16, y1, pw, ph, "Why Video Stays on DMA-BUF: Bitwise CRC32 Ceiling", "GB/s",
        [((i + 0.5) / 6.0, lbl.replace("\n", " ")) for i, (lbl, _, _) in enumerate(crc_rows)],
        0.0, 5.8, [0, 1, 2, 3, 4, 5], lambda v: fmt_num(v, 0),
        x_label="Software bitwise ipc_crc32() caps throughput at ~0.061–0.065 GB/s",
    )
    ix = 32 + pw + 16 + 58
    cgw = iw / 6.0
    cbw = min(38.0, cgw * 0.58)
    for i, (_, val, col) in enumerate(crc_rows):
        cx = ix + (i + 0.5) * cgw
        yt = my(val)
        bh = max(2.0, my(0.0) - yt)
        out.append(f'<rect x="{cx-cbw/2:.1f}" y="{yt:.1f}" width="{cbw:.1f}" height="{bh:.1f}" rx="3" fill="{col}"/>')
        txt = f"{val:.3f}" if val < 0.2 else f"{val:.2f}"
        out.append(f'<text x="{cx:.1f}" y="{yt-4:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.6" font-weight="600" fill="{col}">{txt}</text>')
    # Ceiling callout placed cleanly in open upper-right whitespace with leader line down to 0.065
    out.append(f'<line x1="{ix:.1f}" y1="{my(0.065):.1f}" x2="{ix+iw:.1f}" y2="{my(0.065):.1f}" stroke="{C_RED}" stroke-width="1.1" stroke-dasharray="4,3"/>')
    out.append(f'<rect x="{ix+iw-162:.1f}" y="{my(5.55):.1f}" width="156" height="19" rx="4" fill="#fef2f2" stroke="#fecaca" stroke-width="0.8"/>')
    out.append(f'<text x="{ix+iw-84:.1f}" y="{my(5.55)+13:.1f}" text-anchor="middle" font-family="{FONT}" font-size="9.0" font-weight="700" fill="{C_RED}">CRC32 ceiling ~0.065 GB/s</text>')
    out.append(f'<line x1="{ix+iw-10:.1f}" y1="{my(5.55)+19:.1f}" x2="{ix+iw-10:.1f}" y2="{my(0.35):.1f}" stroke="{C_RED}" stroke-width="0.9" stroke-dasharray="2,2"/>')

    out.extend(svg_footer(
        w, h,
        "Source: stage5_shm_bench/02_ipc_bus_summary_a72.csv · pipe 64 KB, uds 213 KB · 296 B ABI v2.0 uses 1-slot ext_read_seq"
    ))
    return save_svg("stage5_shm_latency_throughput.svg", out)


# ---------------------------------------------------------------------------
# Chart 2: Stage 5 Group 3 — Empirical Latency CDFs from Raw Samples
# ---------------------------------------------------------------------------
def chart_stage5_shm_latency_cdf() -> Path:
    raw = read_csv(LOGS / "stage5_shm_bench" / "02_ipc_bus_raw_a72.csv")
    groups: dict[tuple[str, int], list[float]] = {}
    for r in raw:
        key = (r["transport"], int(r["msg_bytes"]))
        groups.setdefault(key, []).append(float(r["one_way_est_us"]))
    for lst in groups.values():
        lst.sort()

    w, h = 1140, 434
    out = svg_header(
        w, h,
        "Stage 5 · Empirical One-Way Latency CDFs (Raw RTT/2 Samples, Cortex-A72)",
        "Computed directly from all raw samples (4,000 @ 1 KB · 1,500 @ 64 KB · 300 @ 1 MB) — full tail behavior, not averages",
        "Zero Tail Spikes on SHM",
    )

    panels = [
        (1024, "1 KB (n=4,000 / transport)", 0.15, 60.0, [0.2, 1, 5, 10, 50]),
        (65536, "64 KB (n=1,500 / transport)", 10.0, 160.0, [10, 20, 40, 80, 150]),
        (1048576, "1 MB (n=300 / transport)", 100.0, 1000.0, [100, 200, 400, 800]),
    ]
    series = [
        ("shm_seqlock_poll", "shm_seqlock_poll", C_BLUE),
        ("shm_seqlock_efd", "shm_seqlock_efd", C_TEAL),
        ("uds_stream", "uds_stream (AF_UNIX)", C_ORANGE),
        ("pipe", "pipe (64 KB buf)", C_RED),
    ]
    # Shared legend strip cleanly above all 3 panels
    lx = 32.0
    for _, lbl, col in series:
        out.append(f'<line x1="{lx:.1f}" y1="90" x2="{lx+18:.1f}" y2="90" stroke="{col}" stroke-width="2.6"/>')
        out.append(f'<text x="{lx+24:.1f}" y="93.5" font-family="{FONT}" font-size="11" font-weight="600" fill="{C_SUB}">{esc(lbl)}</text>')
        lx += len(lbl) * 6.8 + 46

    pw = (w - 64 - 28) / 3
    ph = 278

    for pi, (sz, ptitle, xlo, xhi, xticks_v) in enumerate(panels):
        px = 32 + pi * (pw + 14)
        lmin, lmax = math.log10(xlo), math.log10(xhi)
        x_ticks = [((math.log10(v) - lmin) / (lmax - lmin), f"{v:g}") for v in xticks_v]
        _, my = draw_panel_frame(
            out, px, 108, pw, ph, ptitle, "", x_ticks, 0.0, 104.0, [0, 25, 50, 75, 100],
            lambda v: f"{v:.0f}%", x_label="One-Way Latency (µs, log scale)",
            legend=None
        )
        ix, iw = px + 58, pw - 74
        # P99 dashed reference labeled cleanly on the right below 100%
        out.append(f'<line x1="{ix:.1f}" y1="{my(99):.1f}" x2="{ix+iw:.1f}" y2="{my(99):.1f}" stroke="{C_SLATE}" stroke-width="0.9" stroke-dasharray="3,3"/>')
        out.append(f'<text x="{ix+iw-4:.1f}" y="{my(99)-4:.1f}" text-anchor="end" font-family="{MONO}" font-size="8.0" fill="{C_SLATE}">P99</text>')

        for tk, _, col in series:
            vals = groups[(tk, sz)]
            n = len(vals)
            # Sample up to ~200 quantiles so SVG stays super compact yet exact
            step = max(1, n // 180)
            idxs = list(range(0, n, step))
            if idxs[-1] != n - 1:
                idxs.append(n - 1)
            xs, ys = [], []
            for ii in idxs:
                v = max(xlo, min(xhi, vals[ii]))
                xs.append(ix + (math.log10(v) - lmin) / (lmax - lmin) * iw)
                ys.append(my((ii + 1) / n * 100.0))
            out.append(f'<polyline fill="none" stroke="{col}" stroke-width="2.0" points="{polyline_points(xs, ys)}"/>')

    out.extend(svg_footer(
        w, h,
        "Source: stage5_shm_bench/02_ipc_bus_raw_a72.csv · left = lower latency · steeper = tighter tail"
    ))
    return save_svg("stage5_shm_latency_cdf.svg", out)


# ---------------------------------------------------------------------------
# Chart 3: Stage 3 — SIGSTOP Hang Recovery & Bad OTA Auto-Rollback Timelines
# ---------------------------------------------------------------------------
def chart_stage3_wdt_and_ota_timelines() -> Path:
    d1 = read_csv(LOGS / "stage3_step1_acceptance" / "03_daemon_metrics.csv")
    d2 = read_csv(LOGS / "stage3_step2_acceptance" / "03_ota_metrics.csv")

    t0_1 = float(d1[0]["ts_mono_ms"])
    t1 = [(float(r["ts_mono_ms"]) - t0_1) / 1000.0 for r in d1]
    t0_2 = float(d2[0]["ts_mono_ms"])
    t2 = [(float(r["ts_mono_ms"]) - t0_2) / 1000.0 for r in d2]

    w, h = 1120, 620
    out = svg_header(
        w, h,
        "Stage 3 · Live Fault-Injection Timelines (Hang Heal & OTA Rollback)",
        "Hardware Synopsys DesignWare Watchdog (22 s timeout / 1 s keepalive) + epoll/signalfd + lightweight blackbox + atomic A/B slots",
        "5,022 ms hang · ~1.2 s rollback",
    )

    pw, ph = w - 64, 232

    # Top: SIGSTOP hang self-healing
    mx, my = draw_panel_frame(
        out, 32, 90, pw, ph,
        "Step 3.1 · SIGSTOP Freeze → 5,022 ms Hang Detect → WDT Pause + Blackbox (7.4 KB) → SIGKILL → PID 2466→2502",
        "FPS", [(i / 6.0, f"{i*5}s") for i in range(7)],
        0.0, 8.0, [0, 2, 4, 6, 8], lambda v: fmt_num(v, 0),
        x_label="Elapsed Time (s) · daemon_fds constant = 9 · exit magic close 'V' (0 false reboots)",
        legend=[("worker FPS", C_BLUE, "line"), ("daemon RSS (MB)", C_VIOLET, "dash"), ("blackbox/restart", C_RED, "bar")]
    )
    t1_max = max(t1)
    # Mark restart transition (child_pid 2466 -> 2502)
    rst_idx = next(i for i, r in enumerate(d1) if int(r["restarts"]) >= 1)
    tx_rst = mx(t1[rst_idx], 0, t1_max)
    # Hang window ~5s before restart
    tx_frz = mx(max(0.0, t1[rst_idx] - 5.022), 0, t1_max)
    out.append(f'<rect x="{tx_frz:.1f}" y="{90+48:.1f}" width="{tx_rst-tx_frz:.1f}" height="{ph-82:.1f}" fill="{C_RED}" fill-opacity="0.10"/>')
    out.append(f'<line x1="{tx_rst:.1f}" y1="{90+48:.1f}" x2="{tx_rst:.1f}" y2="{90+ph-34:.1f}" stroke="{C_RED}" stroke-width="1.6" stroke-dasharray="4,2"/>')
    out.append(f'<rect x="{(tx_frz+tx_rst)/2 - 74:.1f}" y="{90+54:.1f}" width="148" height="16" rx="3" fill="#ffffff" fill-opacity="0.92" stroke="#fecaca" stroke-width="0.6"/>')
    out.append(f'<text x="{(tx_frz+tx_rst)/2:.1f}" y="{90+65.5:.1f}" text-anchor="middle" font-family="{FONT}" font-size="9.2" font-weight="700" fill="{C_RED}">SIGSTOP frozen (5,022 ms)</text>')
    out.append(f'<rect x="{tx_rst+6:.1f}" y="{90+54:.1f}" width="214" height="16" rx="3" fill="#ffffff" fill-opacity="0.92" stroke="#99f6e4" stroke-width="0.6"/>')
    out.append(f'<text x="{tx_rst+12:.1f}" y="{90+65.5:.1f}" font-family="{MONO}" font-size="8.9" font-weight="600" fill="{C_TEAL}">PID 2502 healed (100 ms backoff)</text>')
    xs1 = [mx(t, 0, t1_max) for t in t1]
    out.append(f'<polyline fill="none" stroke="{C_BLUE}" stroke-width="2.2" points="{polyline_points(xs1, [my(float(r["fps"])) for r in d1])}"/>')
    # Daemon RSS mapped 0..2.5 MB -> 0..8
    drss1 = [float(r["daemon_rss_kb"]) / 1024.0 / 2.5 * 8.0 for r in d1]
    out.append(f'<polyline fill="none" stroke="{C_VIOLET}" stroke-width="1.8" stroke-dasharray="5,3" points="{polyline_points(xs1, [my(v) for v in drss1])}"/>')
    # Place daemon RSS note cleanly in lower-right open whitespace below the FPS trace
    out.append(f'<rect x="{32+pw-268:.1f}" y="{my(2.2):.1f}" width="244" height="16" rx="3" fill="#ffffff" fill-opacity="0.94" stroke="#ddd6fe" stroke-width="0.7"/>')
    out.append(f'<text x="{32+pw-146:.1f}" y="{my(2.2)+11.5:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.6" font-weight="600" fill="{C_VIOLET}">daemon 0.81→1.69 MB (popen arena, flat)</text>')

    # Bottom: Bad OTA v2.0.0 auto-rollback
    mx, my = draw_panel_frame(
        out, 32, 90 + ph + 18, pw, ph,
        "Step 3.2 · A/B Atomic Switch (33.67 ms) → Bad v2.0.0 3× Crash → ~1.2 s Auto-Rollback → slot_a PID 3049",
        "FPS", [(i / 4.0, f"{i*5}s") for i in range(5)],
        0.0, 9.2, [0, 2, 4, 6, 8], lambda v: fmt_num(v, 0),
        x_label="Elapsed Time (s) · blacklists '2.0.0-bad' · rollback_*.json (49 KPIs) · daemon_fds constant = 9",
        legend=[("worker FPS", C_TEAL, "line"), ("worker FDs (×0.1)", C_SKY, "dash"), ("trial crash window", C_ORANGE, "band")]
    )
    t2_max = max(t2)
    r_start = next(i for i, r in enumerate(d2) if int(r["restarts"]) >= 1)
    r_rec = next(i for i, r in enumerate(d2) if int(r["child_pid"]) == 3049)
    xs2 = [mx(t, 0, t2_max) for t in t2]
    xa, xb = mx(t2[r_start] - 0.3, 0, t2_max), mx(t2[r_rec], 0, t2_max)
    out.append(f'<rect x="{xa:.1f}" y="{90+ph+18+48:.1f}" width="{max(10, xb-xa):.1f}" height="{ph-82:.1f}" fill="{C_ORANGE}" fill-opacity="0.16"/>')
    out.append(f'<rect x="{(xa+xb)/2 - 48:.1f}" y="{90+ph+18+53:.1f}" width="96" height="15" rx="3" fill="#ffffff" fill-opacity="0.92" stroke="#fed7aa" stroke-width="0.6"/>')
    out.append(f'<text x="{(xa+xb)/2:.1f}" y="{90+ph+18+64:.1f}" text-anchor="middle" font-family="{FONT}" font-size="9.0" font-weight="700" fill="{C_ORANGE}">slot_b 3× crash</text>')
    out.append(f'<rect x="{xb+8:.1f}" y="{90+ph+18+53:.1f}" width="210" height="15" rx="3" fill="#ffffff" fill-opacity="0.94" stroke="#99f6e4" stroke-width="0.7"/>')
    out.append(f'<text x="{xb+113:.1f}" y="{90+ph+18+64:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.9" font-weight="600" fill="{C_TEAL}">rolled back → slot_a (PID 3049)</text>')
    out.append(f'<polyline fill="none" stroke="{C_TEAL}" stroke-width="2.2" points="{polyline_points(xs2, [my(float(r["fps"])) for r in d2])}"/>')
    # Plot worker_fds / 10 (75 -> 7.5, drops to 0 during crash!)
    wfds2 = [float(r["worker_fds"]) / 10.0 for r in d2]
    out.append(f'<polyline fill="none" stroke="{C_SKY}" stroke-width="1.8" stroke-dasharray="4,2.5" points="{polyline_points(xs2, [my(v) for v in wfds2])}"/>')
    out.append(f'<rect x="{32+pw-196:.1f}" y="{my(2.2):.1f}" width="172" height="16" rx="3" fill="#ffffff" fill-opacity="0.94" stroke="#bae6fd" stroke-width="0.7"/>')
    out.append(f'<text x="{32+pw-110:.1f}" y="{my(2.2)+11.5:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.6" font-weight="600" fill="{C_SKY}">worker OpenFDs: 75 → 0 → 75</text>')

    out.extend(svg_footer(
        w, h,
        "Sources: stage3_step1_acceptance/03_daemon_metrics.csv & stage3_step2_acceptance/03_ota_metrics.csv"
    ))
    return save_svg("stage3_wdt_and_ota_timelines.svg", out)


# ---------------------------------------------------------------------------
# Chart 4: Stage 5 Joint 12h Daemon Health (from sibling soak CSV)
# ---------------------------------------------------------------------------
def chart_stage5_joint_12h_daemon() -> Path | None:
    if not SIBLING_SOAK.is_file():
        print(f"[SKIP] sibling soak CSV not present: {SIBLING_SOAK}")
        return None
    rows = read_csv(SIBLING_SOAK)
    t0 = float(rows[0]["ts_mono_ms"])
    # 10-min buckets (72 points)
    buckets: list[list[dict[str, str]]] = [[] for _ in range(72)]
    for r in rows:
        idx = min(71, max(0, int((float(r["ts_mono_ms"]) - t0) / 600_000.0)))
        buckets[idx].append(r)
    buckets = [b for b in buckets if b]
    hrs = [mean((float(r["ts_mono_ms"]) - t0) / 3_600_000.0 for r in b) for b in buckets]

    w, h = 1120, 420
    out = svg_header(
        w, h,
        "Stage 5 · 12h Joint Soak: edge_daemon & Hardware WDT Health",
        "42,891 samples · epoll + signalfd + DesignWare /dev/watchdog (22 s timeout / 1 s keepalive) · dual thermal zones matched by type",
        "832 KB · 9 FDs · 0 errors",
    )

    pw, ph = (w - 64 - 16) / 2, 260
    xt = [(hr / 12.0, f"H{hr:02d}") for hr in (0, 2, 4, 6, 8, 10, 12)]

    # Left: Daemon RSS & FDs
    mx_l, my_l = draw_panel_frame(
        out, 32, 92, pw, ph, "Daemon VmRSS (KB) & OpenFDs (Zero Growth)", "KB",
        xt, 0.0, 1200.0, [0, 300, 600, 900, 1200], lambda v: fmt_num(v, 0),
        x_label="Elapsed Time (hours)",
        legend=[("VmRSS (832 KB)", C_TEAL, "line"), ("OpenFDs (9 × 50)", C_BLUE, "dash")]
    )
    xs_l = [mx_l(x, 0, 12) for x in hrs]
    out.append(f'<polyline fill="none" stroke="{C_TEAL}" stroke-width="2.6" points="{polyline_points(xs_l, [my_l(mean(float(r["daemon_rss_kb"]) for r in b)) for b in buckets])}"/>')
    out.append(f'<polyline fill="none" stroke="{C_BLUE}" stroke-width="2.0" stroke-dasharray="5,3" points="{polyline_points(xs_l, [my_l(mean(float(r["daemon_fds"]) for r in b)*50) for b in buckets])}"/>')
    out.append(f'<text x="{mx_l(6,0,12):.1f}" y="{my_l(832)-10:.1f}" text-anchor="middle" font-family="{MONO}" font-size="10" font-weight="700" fill="{C_TEAL}">VmRSS constant 832 KB (0.00 KB/h)</text>')
    out.append(f'<text x="{mx_l(6,0,12):.1f}" y="{my_l(450)-10:.1f}" text-anchor="middle" font-family="{MONO}" font-size="10" font-weight="700" fill="{C_BLUE}">OpenFDs constant 9</text>')

    # Right: WDT keepalive cumulative count (k) & dual thermal zones (use mx_r, my_r!)
    mx_r, my_r = draw_panel_frame(
        out, 32 + pw + 16, 92, pw, ph, "WDT Keepalive Count (k) & Thermal Zones (°C)", "k / °C",
        xt, 0.0, 64.0, [0, 16, 32, 48, 64], lambda v: fmt_num(v, 0),
        x_label="Elapsed Time (hours) · wdt_feeds=42,892 · max_gap=1,026 ms · errs=0",
        legend=[("WDT feeds (k)", C_GREEN, "line"), ("soc °C", C_RED, "line"), ("npu °C", C_ORANGE, "dash")]
    )
    xs_r = [mx_r(x, 0, 12) for x in hrs]
    out.append(f'<polyline fill="none" stroke="{C_GREEN}" stroke-width="2.2" points="{polyline_points(xs_r, [my_r(max(float(r["wdt_feeds"]) for r in b)/1000.0) for b in buckets])}"/>')
    out.append(f'<polyline fill="none" stroke="{C_RED}" stroke-width="1.8" points="{polyline_points(xs_r, [my_r(mean(float(r["soc_temp_c"]) for r in b)) for b in buckets])}"/>')
    out.append(f'<polyline fill="none" stroke="{C_ORANGE}" stroke-width="1.5" stroke-dasharray="4,2.5" points="{polyline_points(xs_r, [my_r(mean(float(r["npu_temp_c"]) for r in b)) for b in buckets])}"/>')

    out.extend(svg_footer(
        w, h,
        "Source: sibling rk3576_edge_vision/bench_logs/stage5_soak12h/soak_daemon_metrics.csv (42,891 samples)"
    ))
    return save_svg("stage5_joint_12h_daemon.svg", out)


def chart_v101_crc32_a72() -> Path | None:
    base_csv = LOGS / "stage5_shm_bench" / "02_ipc_bus_summary_a72.csv"
    v101_csv = LOGS / "v101_shm_bench" / "v101_ipc_bus_summary_a72.csv"
    if not (base_csv.is_file() and v101_csv.is_file()):
        return None
    base_rows = {(r["transport"], int(r["msg_bytes"])): r for r in read_csv(base_csv)}
    v101_rows = {(r["transport"], int(r["msg_bytes"])): r for r in read_csv(v101_csv)}

    items = [
        ("296B poll", "libipc_bus_poll", 296),
        ("296B efd", "libipc_bus_efd", 296),
        ("1KB crc+efd", "shm_seqlock_crc32_efd", 1024),
        ("64KB crc+efd", "shm_seqlock_crc32_efd", 65536),
        ("1MB crc+efd", "shm_seqlock_crc32_efd", 1048576),
    ]

    w, h = 1120, 420
    out = svg_header(
        w, h,
        "v1.0.1 · Cortex-A72 (CPU 4,5): Bitwise vs 256-Entry Table ipc_crc32()",
        "Same ABI v2.0 (0xEDB88320) · RK3576 A72 real-board A/B · 3.66x–3.77x CRC32 throughput gain & 2.8x lower 296B P99",
        "A72 3.7x Speedup",
    )

    pw, ph = (w - 64 - 16) / 2, 260
    # Left panel: Throughput (GB/s)
    mx_l, my_l = draw_panel_frame(
        out, 32, 92, pw, ph, "Throughput Comparison (GB/s, Higher is Better)", "GB/s",
        [], 0.0, 0.30, [0.0, 0.06, 0.12, 0.18, 0.24, 0.30], lambda v: f"{v:.2f}",
        x_label="CRC32-Protected Channels (RK3576 Cortex-A72)",
        legend=[("Bitwise baseline", C_SLATE, "box"), ("v1.0.1 256-entry table", C_TEAL, "box")]
    )
    pl, pr = 32 + 56, 32 + pw - 16
    gw = (pr - pl) / len(items)
    bw = gw * 0.32
    for i, (lbl, ch, sz) in enumerate(items):
        b_tp = float(base_rows[(ch, sz)]["tput_gbps"])
        v_tp = float(v101_rows[(ch, sz)]["tput_gbps"])
        cx = pl + (i + 0.5) * gw
        y0 = my_l(0.0)
        yb = my_l(b_tp)
        yv = my_l(v_tp)
        out.append(f'<rect x="{cx-bw-2:.1f}" y="{yb:.1f}" width="{bw:.1f}" height="{max(1.0, y0-yb):.1f}" rx="3" fill="{C_SLATE}" fill-opacity="0.72"/>')
        out.append(f'<rect x="{cx+2:.1f}" y="{yv:.1f}" width="{bw:.1f}" height="{max(1.0, y0-yv):.1f}" rx="3" fill="{C_TEAL}"/>')
        out.append(f'<text x="{cx-bw/2-2:.1f}" y="{yb-4:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.6" fill="{C_SUB}">{b_tp:.3f}</text>')
        out.append(f'<text x="{cx+bw/2+2:.1f}" y="{yv-4:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.8" font-weight="700" fill="{C_TEAL}">{v_tp:.3f}</text>')
        out.append(f'<text x="{cx:.1f}" y="{y0+16:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.8" fill="{C_INK}">{esc(lbl)}</text>')

    # Right panel: 1-Way P99 Latency (log10 us)
    rx = 32 + pw + 16
    mx_r, my_r = draw_panel_frame(
        out, rx, 92, pw, ph, "1-Way P99 Latency (log10 µs, Lower is Better)", "µs",
        [], 0.0, 4.6, [0.0, 1.0, 2.0, 3.0, 4.0],
        lambda v: f"{10**v:.0f}" if v < 3 else f"{int(10**v):,}",
        x_label="296B poll P99: 10.59 → 3.82 µs · 64KB: 1,608 → 414 µs · 1MB: 20,203 → 6,428 µs",
        legend=[("Bitwise baseline", C_SLATE, "box"), ("v1.0.1 256-entry table", C_BLUE, "box")]
    )
    rl, rr = rx + 56, rx + pw - 16
    gw2 = (rr - rl) / len(items)
    for i, (lbl, ch, sz) in enumerate(items):
        b_p99 = float(base_rows[(ch, sz)]["one_way_p99_us"])
        v_p99 = float(v101_rows[(ch, sz)]["one_way_p99_us"])
        cx = rl + (i + 0.5) * gw2
        y0 = my_r(0.0)
        yb = my_r(math.log10(max(1.0, b_p99)))
        yv = my_r(math.log10(max(1.0, v_p99)))
        out.append(f'<rect x="{cx-bw-2:.1f}" y="{yb:.1f}" width="{bw:.1f}" height="{max(1.0, y0-yb):.1f}" rx="3" fill="{C_SLATE}" fill-opacity="0.72"/>')
        out.append(f'<rect x="{cx+2:.1f}" y="{yv:.1f}" width="{bw:.1f}" height="{max(1.0, y0-yv):.1f}" rx="3" fill="{C_BLUE}"/>')
        bfmt = f"{b_p99:.1f}" if b_p99 < 100 else f"{b_p99:.0f}"
        vfmt = f"{v_p99:.1f}" if v_p99 < 100 else f"{v_p99:.0f}"
        out.append(f'<text x="{cx-bw/2-2:.1f}" y="{yb-4:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.4" fill="{C_SUB}">{bfmt}</text>')
        out.append(f'<text x="{cx+bw/2+2:.1f}" y="{yv-4:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.6" font-weight="700" fill="{C_BLUE}">{vfmt}</text>')
        out.append(f'<text x="{cx:.1f}" y="{y0+16:.1f}" text-anchor="middle" font-family="{MONO}" font-size="8.8" fill="{C_INK}">{esc(lbl)}</text>')

    out.extend(svg_footer(
        w, h,
        "Sources: stage5_shm_bench/02_ipc_bus_summary_a72.csv vs v101_shm_bench/v101_ipc_bus_summary_a72.csv · drop=0 · crc=0"
    ))
    return save_svg("v101_crc32_a72_comparison.svg", out)


def main() -> int:
    if not LOGS.is_dir():
        print(f"ERROR: bench_logs directory not found: {LOGS}", file=sys.stderr)
        return 1
    generated: list[Path] = [
        chart_stage5_shm_latency_throughput(),
        chart_stage5_shm_latency_cdf(),
        chart_stage3_wdt_and_ota_timelines(),
    ]
    p4 = chart_stage5_joint_12h_daemon()
    if p4 is not None:
        generated.append(p4)
    p5 = chart_v101_crc32_a72()
    if p5 is not None:
        generated.append(p5)
    for p in generated:
        print(f"[OK] {p.relative_to(ROOT)} ({p.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
