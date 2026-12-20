#!/usr/bin/env python3
"""
Generate docs/hybmem_whitepaper_v7.pdf using Matplotlib (300 DPI charts)
and ReportLab Platypus. All metrics come directly from verified memlab v7.0
benchmark logs (zero synthetic/fabricated claims).
"""
import os
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches
import numpy as np

from reportlab.lib import colors
from reportlab.lib.pagesizes import letter
from reportlab.lib.styles import getSampleStyleSheet, ParagraphStyle
from reportlab.lib.units import inch
from reportlab.lib.enums import TA_LEFT, TA_CENTER, TA_JUSTIFY
from reportlab.platypus import (
    SimpleDocTemplate, Paragraph, Spacer, Table, TableStyle,
    Image, PageBreak, HRFlowable, KeepTogether
)

OUT_DIR = os.path.dirname(os.path.abspath(__file__))
CHART_DIR = os.path.join(OUT_DIR, "charts")
PDF_PATH = os.path.join(OUT_DIR, "hybmem_whitepaper_v7.pdf")
os.makedirs(CHART_DIR, exist_ok=True)

# Modern technical palette
NAVY = "#0F172A"
SLATE = "#334155"
MUTED = "#64748B"
BORDER = "#CBD5E1"
BG_LIGHT = "#F8FAFC"
BG_TINT = "#EFF6FF"
BLUE = "#2563EB"
TEAL = "#0D9488"
AMBER = "#D97706"
RED = "#DC2626"
GRAY = "#94A3B8"

RL_NAVY = colors.HexColor(NAVY)
RL_SLATE = colors.HexColor(SLATE)
RL_MUTED = colors.HexColor(MUTED)
RL_BORDER = colors.HexColor(BORDER)
RL_BG_LIGHT = colors.HexColor(BG_LIGHT)
RL_BG_TINT = colors.HexColor(BG_TINT)
RL_BLUE = colors.HexColor(BLUE)
RL_TEAL = colors.HexColor(TEAL)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "axes.edgecolor": BORDER,
    "axes.linewidth": 0.8,
    "grid.color": "#E2E8F0",
    "grid.linewidth": 0.7,
    "figure.facecolor": "white",
    "axes.facecolor": "white",
})


def make_architecture_diagram():
    fig, ax = plt.subplots(figsize=(8.0, 2.55), dpi=300)
    ax.set_xlim(0, 100)
    ax.set_ylim(0, 32)
    ax.axis("off")

    boxes = [
        (1,  15, 11.5, 11, "#1E293B", "Input\n4 KB Page", "From app / NBD\n/ ublk io_uring"),
        (15, 15, 12.5, 11, "#0D9488", "Tier 0a/0b\nZero & Dedup", "SSE4.2 CRC32C\n0 extra bytes"),
        (30, 15, 12.5, 11, "#D97706", "Tier 1\nEntropyGate", "256B probe >=150\nRaw bypass"),
        (45, 15, 12.5, 11, "#2563EB", "Tier 2\nBaseZero", "64B gate + 2b BDI\n609 ns p50"),
        (60, 15, 13.0, 11, "#1D4ED8", "Tier 3\nLZAV 7.2 / zstd", "64KB reusable HT\nzero-malloc"),
        (76, 15, 11.0, 11, "#475569", "Slab Arena\n(RAM Pool)", "512/1K/2K/4K\nzero malloc"),
        (89, 15, 10.0, 11, "#7C3AED", "SSD Spill\n256 KB", "O(1) slot reuse\nRAW first"),
    ]
    for x, y, w, h, col, title, sub in boxes:
        rect = mpatches.FancyBboxPatch(
            (x, y), w, h, boxstyle="round,pad=0.3,rounding_size=1.0",
            facecolor=col, edgecolor="none"
        )
        ax.add_patch(rect)
        ax.text(x + w / 2, y + h * 0.64, title, color="white",
                fontsize=6.6, fontweight="bold", ha="center", va="center")
        ax.text(x + w / 2, y + h * 0.25, sub, color="#E2E8F0",
                fontsize=5.2, ha="center", va="center")

    # Arrows between main pipeline stages
    for x0, x1 in [(12.8, 14.8), (27.8, 29.8), (42.8, 44.8), (57.8, 59.8), (73.3, 75.8), (87.3, 88.8)]:
        ax.annotate("", xy=(x1, 20.5), xytext=(x0, 20.5),
                    arrowprops=dict(arrowstyle="->", color="#475569", lw=1.1))

    # Hot SIEVE cache bar underneath (wide box so text has generous side padding)
    hot = mpatches.FancyBboxPatch(
        (8, 2.2), 82, 7.6, boxstyle="round,pad=0.3,rounding_size=1.0",
        facecolor="#F0FDFA", edgecolor=TEAL, linewidth=1.2
    )
    ax.add_patch(hot)
    ax.text(49, 7.0, "Hot-4KB SIEVE Promotion Cache (NSDI'24 quick demotion, 2-read admission, O(1) hole reuse)",
            color="#0F766E", fontsize=6.4, fontweight="bold", ha="center", va="center")
    ax.text(49, 4.1, "Hit: ~0.3-0.5 us memcpy   |   Invalidated immediately on PUT / FREE   |   81.1% hit rate (80/20 trace)",
            color="#334155", fontsize=5.6, ha="center", va="center")

    # Clean orthogonal connectors outside the text area
    ax.annotate("", xy=(81.5, 10.1), xytext=(81.5, 14.7),
                arrowprops=dict(arrowstyle="<->", color=TEAL, lw=1.0))
    ax.annotate("", xy=(6.7, 14.7), xytext=(7.7, 6.0),
                arrowprops=dict(arrowstyle="->", color=TEAL, lw=1.0, connectionstyle="angle,angleA=180,angleB=90"))

    ax.text(1, 30.0, "HYBMEM v7.0 — Per-Page Compression, Caching & Coalesced Spill Pipeline",
            color=NAVY, fontsize=8.5, fontweight="bold", va="center")

    path = os.path.join(CHART_DIR, "architecture.png")
    fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=0.12)
    plt.close(fig)
    return path


def make_corpus_chart():
    corpora = ["Canterbury\n(10 files, 2.7 MiB)", "Canterbury Large\n(3 files, 10.6 MiB)", "Calgary\n(18 files, 3.1 MiB)"]
    # Exact verified values from vm/hard_test_report.log (v7.0)
    comp = {
        "HYBMEM (LZAV 7.2)": [216, 134, 182],
        "zstd fast=2":       [162, 109, 151],
        "zstd-1":            [113,  89, 101],
        "zlib-1":            [ 26,  31,  24],
    }
    decomp = {
        "HYBMEM (LZAV 7.2)": [1352, 1063, 1559],
        "zstd fast=2":       [ 488,  320,  543],
        "zstd-1":            [ 294,  235,  285],
        "zlib-1":            [ 142,  124,  118],
    }
    palette = [BLUE, TEAL, AMBER, GRAY]
    labels = list(comp.keys())
    x = np.arange(len(corpora))
    w = 0.19

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(8.2, 3.05), dpi=300)
    for idx, (lab, col) in enumerate(zip(labels, palette)):
        b1 = ax1.bar(x + (idx - 1.5) * w, comp[lab], w, label=lab, color=col, edgecolor="none")
        b2 = ax2.bar(x + (idx - 1.5) * w, decomp[lab], w, label=lab, color=col, edgecolor="none")
        for bar in b1:
            ax1.text(bar.get_x() + bar.get_width() / 2, bar.get_height() + 4,
                     f"{int(bar.get_height())}", ha="center", va="bottom", fontsize=5.4, color=SLATE)
        for bar in b2:
            ax2.text(bar.get_x() + bar.get_width() / 2, bar.get_height() + 28,
                     f"{int(bar.get_height())}", ha="center", va="bottom", fontsize=5.4, color=SLATE)

    for ax, title in [(ax1, "Compress Throughput (MB/s, higher = better)"),
                      (ax2, "Decompress Throughput (MB/s, higher = better)")]:
        ax.set_xticks(x)
        ax.set_xticklabels(corpora, fontsize=6.8, color=SLATE)
        ax.set_title(title, fontsize=8.0, fontweight="bold", color=NAVY, pad=8)
        ax.grid(axis="y", linestyle="--", alpha=0.7)
        ax.set_axisbelow(True)
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)
        ax.tick_params(axis="y", labelsize=6.8, colors=MUTED)

    ax1.set_ylim(0, 265)
    ax2.set_ylim(0, 1820)
    fig.legend(labels, loc="lower center", ncol=4, frameon=False, fontsize=7.0,
               bbox_to_anchor=(0.5, -0.02))
    fig.tight_layout(rect=[0, 0.05, 1, 1])

    path = os.path.join(CHART_DIR, "corpus_throughput.png")
    fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=0.1)
    plt.close(fig)
    return path


def make_kernel_chart():
    # Exact verified values from vm/hard_test_report.log (Linux 7.0 KVM, 1,564 x 4KB real files)
    algos = ["hybmem_bz\n(1.01x)", "lz4 built-in\n(1.22x)", "hybmem_hybrid\n(1.22x)",
             "hybmem_lzav\n(1.19x)", "zstd built-in\n(1.53x)"]
    comp_ns = [4300, 11962, 13419, 26612, 108885]
    dec_ns  = [2272,  2779,  2762,  2727,  24642]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(8.2, 2.8), dpi=300)
    y = np.arange(len(algos))
    colors_c = [TEAL, GRAY, BLUE, AMBER, RED]
    bars1 = ax1.barh(y, [v / 1000.0 for v in comp_ns], color=colors_c, height=0.58)
    bars2 = ax2.barh(y, [v / 1000.0 for v in dec_ns],  color=colors_c, height=0.58)

    for b, val in zip(bars1, comp_ns):
        ax1.text(b.get_width() + 2.0, b.get_y() + b.get_height() / 2,
                 f"{val/1000:.1f} us", va="center", fontsize=6.4, color=SLATE)
    for b, val in zip(bars2, dec_ns):
        ax2.text(b.get_width() + 0.5, b.get_y() + b.get_height() / 2,
                 f"{val/1000:.2f} us", va="center", fontsize=6.4, color=SLATE)

    for ax, title, xlim in [(ax1, "In-Kernel Compress Latency (us/page, lower = better)", 132),
                            (ax2, "In-Kernel Decompress Latency (us/page, lower = better)", 31)]:
        ax.set_yticks(y)
        ax.set_yticklabels(algos, fontsize=6.7, color=SLATE)
        ax.invert_yaxis()
        ax.set_xlim(0, xlim)
        ax.set_title(title, fontsize=7.8, fontweight="bold", color=NAVY, pad=7)
        ax.grid(axis="x", linestyle="--", alpha=0.7)
        ax.set_axisbelow(True)
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)
        ax.tick_params(axis="x", labelsize=6.6, colors=MUTED)

    fig.tight_layout()
    path = os.path.join(CHART_DIR, "kernel_kvm.png")
    fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=0.1)
    plt.close(fig)
    return path


def make_eviction_and_ssd_chart():
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(8.2, 2.75), dpi=300)

    # Left: Eviction shootout (exact from bench_eviction)
    traces = ["80/20\nHot/Cold", "70% Scan\n+ 30% Hot", "Phase-Shift\n(2 Regimes)"]
    x = np.arange(len(traces))
    w = 0.19
    pols = [
        ("FIFO",    [58.34, 10.48, 91.42], GRAY),
        ("Clock",   [64.98, 11.21, 91.16], AMBER),
        ("SIEVE",   [81.07, 29.73, 90.74], BLUE),
        ("S3-FIFO", [81.00, 29.74, 91.12], TEAL),
    ]
    for i, (name, vals, col) in enumerate(pols):
        bs = ax1.bar(x + (i - 1.5) * w, vals, w, label=name, color=col)
        for b in bs:
            ax1.text(b.get_x() + b.get_width() / 2, b.get_height() + 1.2,
                     f"{b.get_height():.0f}%", ha="center", va="bottom", fontsize=5.3, color=SLATE)
    ax1.set_xticks(x)
    ax1.set_xticklabels(traces, fontsize=6.7, color=SLATE)
    ax1.set_ylim(0, 108)
    ax1.set_title("Hot-Cache Hit Rate (cap=128, 100k ops)", fontsize=7.8, fontweight="bold", color=NAVY, pad=7)
    ax1.legend(loc="upper left", ncol=2, frameon=False, fontsize=6.2)
    ax1.grid(axis="y", linestyle="--", alpha=0.7)
    ax1.set_axisbelow(True)
    ax1.spines["top"].set_visible(False)
    ax1.spines["right"].set_visible(False)
    ax1.tick_params(axis="y", labelsize=6.5, colors=MUTED)

    # Right: Micron 1300 SATA SSD O_DIRECT sequential coalescing bandwidth (from Round 3)
    chunks = ["4 KB\n(random-like)", "64 KB\n(coalesced)", "256 KB\n(HYBMEM spill)"]
    bw = [75, 177, 263]
    cols = [RED, AMBER, TEAL]
    bs2 = ax2.bar(np.arange(len(chunks)), bw, width=0.52, color=cols)
    for b, val in zip(bs2, bw):
        ax2.text(b.get_x() + b.get_width() / 2, val + 6, f"{val} MB/s",
                 ha="center", va="bottom", fontsize=6.8, fontweight="bold", color=SLATE)
    ax2.set_xticks(np.arange(len(chunks)))
    ax2.set_xticklabels(chunks, fontsize=6.7, color=SLATE)
    ax2.set_ylim(0, 315)
    ax2.set_title("Micron 1300 SSD O_DIRECT Seq Bandwidth", fontsize=7.8, fontweight="bold", color=NAVY, pad=7)
    ax2.grid(axis="y", linestyle="--", alpha=0.7)
    ax2.set_axisbelow(True)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.tick_params(axis="y", labelsize=6.5, colors=MUTED)

    fig.tight_layout()
    path = os.path.join(CHART_DIR, "eviction_and_ssd.png")
    fig.savefig(path, dpi=300, bbox_inches="tight", pad_inches=0.1)
    plt.close(fig)
    return path


def header_footer(canvas, doc):
    canvas.saveState()
    w, h = letter
    if doc.page > 1:
        canvas.setStrokeColor(RL_BORDER)
        canvas.setLineWidth(0.5)
        canvas.line(0.6 * inch, h - 0.55 * inch, w - 0.6 * inch, h - 0.55 * inch)
        canvas.setFont("Helvetica-Bold", 7.5)
        canvas.setFillColor(RL_NAVY)
        canvas.drawString(0.6 * inch, h - 0.46 * inch, "STRATUM / HYBMEM v7.4")
        canvas.setFont("Helvetica", 7.5)
        canvas.setFillColor(RL_MUTED)
        canvas.drawRightString(w - 0.6 * inch, h - 0.46 * inch, "Technical Benchmark & Engineering Report")
    canvas.setStrokeColor(RL_BORDER)
    canvas.setLineWidth(0.5)
    canvas.line(0.6 * inch, 0.5 * inch, w - 0.6 * inch, 0.5 * inch)
    canvas.setFont("Helvetica", 7.5)
    canvas.setFillColor(RL_MUTED)
    canvas.drawString(0.6 * inch, 0.34 * inch, "MIT (userspace / ublk / NBD)  |  GPL-2.0 (kmodule/*.c)  |  github.com/unshakensoul17/stratum (v7.4)")
    canvas.drawRightString(w - 0.6 * inch, 0.34 * inch, f"Page {doc.page}")
    canvas.restoreState()


def build_pdf():
    arch_png = make_architecture_diagram()
    corpus_png = make_corpus_chart()
    kernel_png = make_kernel_chart()
    evict_png = make_eviction_and_ssd_chart()

    doc = SimpleDocTemplate(
        PDF_PATH, pagesize=letter,
        leftMargin=0.55 * inch, rightMargin=0.55 * inch,
        topMargin=0.62 * inch, bottomMargin=0.56 * inch,
        title="stratum / hybmem v7.4 — Technical Report & Benchmark Whitepaper",
        author="memlab contributors",
        subject="Entropy-aware hybrid memory compression, io_uring ublk, and Linux 7.0 scomp_alg modules",
    )

    styles = getSampleStyleSheet()
    s_h1 = ParagraphStyle("H1", parent=styles["Heading1"], fontName="Helvetica-Bold",
                          fontSize=13.2, textColor=RL_NAVY, spaceBefore=3, spaceAfter=4, leading=16)
    s_h2 = ParagraphStyle("H2", parent=styles["Heading2"], fontName="Helvetica-Bold",
                          fontSize=9.8, textColor=RL_BLUE, spaceBefore=7, spaceAfter=3, leading=12)
    s_body = ParagraphStyle("Body", parent=styles["Normal"], fontName="Helvetica",
                            fontSize=8.3, textColor=RL_SLATE, leading=11.4, spaceAfter=3.5, alignment=TA_LEFT)
    s_small = ParagraphStyle("Small", parent=styles["Normal"], fontName="Helvetica",
                             fontSize=7.2, textColor=RL_MUTED, leading=9.8, spaceAfter=3)
    s_code = ParagraphStyle("Code", parent=styles["Normal"], fontName="Courier",
                            fontSize=7.4, textColor=RL_NAVY, backColor=RL_BG_LIGHT,
                            borderColor=RL_BORDER, borderWidth=0.5, borderPadding=6,
                            leading=10.5, spaceBefore=3, spaceAfter=6)
    s_cap = ParagraphStyle("Cap", parent=styles["Normal"], fontName="Helvetica-Oblique",
                           fontSize=7.4, textColor=RL_MUTED, alignment=TA_CENTER, spaceBefore=2, spaceAfter=8)

    def make_table(data, col_widths, header_bg=RL_NAVY, align_right_from=1):
        t = Table(data, colWidths=col_widths, repeatRows=1)
        ts = [
            ("BACKGROUND", (0, 0), (-1, 0), header_bg),
            ("TEXTCOLOR", (0, 0), (-1, 0), colors.white),
            ("FONTNAME", (0, 0), (-1, 0), "Helvetica-Bold"),
            ("FONTSIZE", (0, 0), (-1, 0), 7.6),
            ("BOTTOMPADDING", (0, 0), (-1, 0), 5),
            ("TOPPADDING", (0, 0), (-1, 0), 5),
            ("FONTNAME", (0, 1), (-1, -1), "Helvetica"),
            ("FONTSIZE", (0, 1), (-1, -1), 7.4),
            ("TEXTCOLOR", (0, 1), (-1, -1), RL_SLATE),
            ("TOPPADDING", (0, 1), (-1, -1), 3.0),
            ("BOTTOMPADDING", (0, 1), (-1, -1), 3.0),
            ("LINEBELOW", (0, 0), (-1, -1), 0.35, RL_BORDER),
            ("ROWBACKGROUNDS", (0, 1), (-1, -1), [colors.white, RL_BG_LIGHT]),
            ("VALIGN", (0, 0), (-1, -1), "MIDDLE"),
            ("ALIGN", (0, 0), (align_right_from - 1, -1), "LEFT"),
            ("ALIGN", (align_right_from, 0), (-1, -1), "RIGHT"),
        ]
        t.setStyle(TableStyle(ts))
        return t

    story = []

    # ==================== PAGE 1: COVER & EXECUTIVE SUMMARY ====================
    banner = Table([
        [Paragraph(
            '<font color="#93C5FD" size="8.5"><b>OPEN-SOURCE SYSTEMS ENGINEERING &amp; BENCHMARK REPORT  |  RELEASE v7.4 (STRATUM)</b></font><br/><br/>'
            '<font color="#FFFFFF" size="21"><b>stratum / hybmem</b></font><br/>'
            '<font color="#E2E8F0" size="11.5">First-Principles Entropy-Aware Hybrid Memory Compression Engine,<br/>'
            'Zero-Dependency Linux 7.0 <b>ublk (io_uring)</b> Daemon &amp; Kernel <b>scomp_alg</b> Modules</font>',
            ParagraphStyle("Banner", fontName="Helvetica", leading=16)
        )]
    ], colWidths=[7.3 * inch])
    banner.setStyle(TableStyle([
        ("BACKGROUND", (0, 0), (-1, -1), RL_NAVY),
        ("TOPPADDING", (0, 0), (-1, -1), 16),
        ("BOTTOMPADDING", (0, 0), (-1, -1), 16),
        ("LEFTPADDING", (0, 0), (-1, -1), 18),
        ("RIGHTPADDING", (0, 0), (-1, -1), 18),
    ]))
    story.append(banner)
    story.append(Spacer(1, 10))

    # KPI Strip
    kpis = [
        ("1,127 MB/s", "PUT Throughput\n(test_hybmem, 3.47 us/pg)"),
        ("3,566 MB/s", "GET Throughput\n(test_hybmem, 1.10 us/pg)"),
        ("2.8x - 3.3x", "Faster Decode vs zstd -2\n(31 classic corpus files)"),
        ("14,135 pages", "Live ublk Dedup Hits\n(r1.pdf + r2.pdf, 1.63 GB/s)"),
    ]
    kpi_tbl = Table(
        [[Paragraph(f'<font size="14" color="{BLUE}"><b>{v}</b></font><br/>'
                    f'<font size="7.0" color="{MUTED}">{lbl.replace(chr(10), "<br/>")}</font>',
                    ParagraphStyle("K", alignment=TA_CENTER, leading=10.5))
          for v, lbl in kpis]],
        colWidths=[1.825 * inch] * 4
    )
    kpi_tbl.setStyle(TableStyle([
        ("BACKGROUND", (0, 0), (-1, -1), RL_BG_LIGHT),
        ("BOX", (0, 0), (-1, -1), 0.7, RL_BORDER),
        ("INNERGRID", (0, 0), (-1, -1), 0.5, RL_BORDER),
        ("TOPPADDING", (0, 0), (-1, -1), 10),
        ("BOTTOMPADDING", (0, 0), (-1, -1), 10),
    ]))
    story.append(kpi_tbl)
    story.append(Spacer(1, 10))

    story.append(Paragraph("Executive Summary", s_h1))
    story.append(Paragraph(
        "<b>memlab / hybmem</b> investigates why standard Linux compressed memory (<b>zram</b>) and SSD swap "
        "hit brutal latency, CPU, and fragmentation walls on low-power devices. Rather than accepting "
        "one-size-fits-all compression, we built, benchmarked, and adversarially audited a multi-tier "
        "architecture spanning userspace (<b>libhybmem.a</b>), zero-dependency Linux block frontends "
        "(<b>hybmem-ublk</b> via raw <i>io_uring</i> and legacy <b>hybmem-nbd</b>), and three Linux 7.0 "
        "<b>scomp_alg</b> kernel modules tested inside hardware KVM.",
        s_body
    ))
    story.append(Paragraph(
        "Every number in this report comes verbatim from reproducible benchmarks on our reference low-power "
        "hardware, with zero sugarcoating: payload-only ratios are explicitly separated from honest "
        "<i>total_ram_ratio</i> (which charges every slot, hash table, slab waste byte, spill buffer, and "
        "hot cache). Where competing algorithms win (such as <b>zstd</b> on pure English prose/DNA density, "
        "or built-in <b>lz4</b> on pure dense binary compression), we state it plainly.",
        s_body
    ))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Reference Test Platform &amp; Repository Scope", s_h2))
    hw_data = [
        ["Component", "Specification"],
        ["CPU", "Intel Celeron N4020 (Goldmont Plus, 2 cores @ 1.10 GHz, SSE4.2 + POPCNT, no AVX2)"],
        ["Caches & RAM", "24 KiB L1d / core (48 KiB total), 4 MiB shared L2, 3.6 GiB system RAM"],
        ["Storage (O_DIRECT)", "Micron 1300 256 GB SATA SSD (MTFDDAK256TDL)"],
        ["OS / Kernel", "Linux 7.0.0-28-generic (x86_64, GCC 13.3.0, hardware KVM enabled)"],
        ["Live Host zram Baseline", "lz4 (10G): 390.9 MiB orig -> 143.5 MiB compr -> 198.9 MiB real RAM (+38.6% bloat, 9,524 huge pages)"],
        ["Repository / Licenses", "github.com/unshakensoul17/stratum (v7.4)  |  MIT (userspace/ublk/NBD) & GPL-2.0 (kmodule/*.c)"],
    ]
    story.append(make_table(hw_data, [1.85 * inch, 5.45 * inch], align_right_from=2))
    story.append(Spacer(1, 10))

    story.append(Paragraph("Headline Findings at a Glance", s_h2))
    bullets = [
        "<b>EntropyGate (256B probe, threshold 150):</b> Caught 99.2% of incompressible real pages with 0.02% false bypass, eliminating wasted CPU on media, PDF streams, and TLS/encrypted data (~716-944 ns bypass).",
        "<b>BaseZero (64B sparse/signed-int16 gate + 2-bit BDI):</b> Zero hash tables, silicon-friendly encoding. Hits 2,080 MB/s compress and 2,653 MB/s decompress (609 ns p50) on mixed/structured RAM pages.",
        "<b>Zero-malloc LZAV 7.2 Tier-3:</b> Reusing a 64-byte-aligned 64 KB hash table eliminates per-page malloc/free and delivers 2.8x-3.3x faster decompression than zstd fast=2 across all 31 classic community files.",
        "<b>Live Linux 7.0 ublk (io_uring):</b> Verified ext4 mount on /dev/ublkb1 with zero external libraries (no liburing/libublksrv). Copying two identical 56 MB PDFs yielded 14,135 dedup hits (110.7 -> 54.54 MiB payload, exact SHA-256 match) at 2,511 ns PUT / 1,087 ns GET.",
        "<b>Linux 7.0 Kernel Modules (KVM):</b> hybmem_lzav.ko (16 KB L1D ctx, zero stack warnings) decoded real files in 2,727 ns/pg inside KVM — beating built-in lz4 (2,779 ns/pg) and zstd (24,642 ns/pg, 9.0x faster). Also verified stock zram.ko rejects arbitrary /proc/crypto names via sysfs.",
    ]
    for b in bullets:
        story.append(Paragraph(f"&bull;  {b}", ParagraphStyle("B", parent=s_body, leftIndent=10, spaceAfter=2.8)))

    story.append(PageBreak())

    # ==================== PAGE 2: ARCHITECTURE & SSD CLIFF ====================
    story.append(Paragraph("1. System Architecture &amp; Physical Storage Cliff", s_h1))
    story.append(Paragraph(
        "<b>hybmem</b> replaces monolithic page compression with a deterministic, fast-path-first pipeline. "
        "Each 4 KB page enters the cheapest discriminator first, avoiding expensive LZ77/entropy work whenever "
        "a page is all-zero, duplicated, incompressible, or word-aligned sparse.",
        s_body
    ))
    story.append(Image(arch_png, width=7.3 * inch, height=2.33 * inch))
    story.append(Paragraph("Figure 1: hybmem v7.0 tiered compression pipeline, SIEVE hot-4KB cache, and 256 KB coalesced SSD spill tier.", s_cap))

    story.append(Paragraph("Component Design Summary", s_h2))
    arch_tbl = [
        ["Layer", "Mechanism", "Key Property / Measured Cost"],
        ["Tier 0a: Zero", "8-word early-exit bitwise OR scan", "0 bytes stored; exits on first non-zero word"],
        ["Tier 0b: Dedup", "SSE4.2 CRC32C (32 strided u64) + 4 KB memcmp", "0 extra bytes; refcounted; auto tombstone rehash"],
        ["Tier 1: EntropyGate", "4 x 64B stripe presence bitmap (256 bits, POPCNT)", "Threshold >=150: 99.2% true bypass, 0.02% false"],
        ["Tier 2: BaseZero", "64B signed-int16 gate -> 2-bit BDI tag map", "2,080 MB/s C, 2,653 MB/s D, 609 ns p50 (no HT)"],
        ["Tier 3: Codec", "Zero-malloc LZAV 7.2 (default) or zstd -2", "Reusable 64 KB lzav_ht; selectable via --codec"],
        ["Hot Cache", "SIEVE (NSDI'24) 4 KB raw ring, 2-read admission", "81.1% hit (80/20); ~0.3-0.5 us hits; O(1) holes"],
        ["Slab Arena", "4-class free list: 10%x512, 15%x1K, 15%x2K, 60%x4K", "Zero malloc/free in PUT/GET/FREE hot path"],
        ["Cold Spill", "256 KB sequential coalesced buffer + 4 KB free stack", "Evicts RAW first; coherent in-buffer slot reuse"],
        ["Sharded Pool", "N cache-line-aligned mutexes, XOR bijection", "(page_id ^ (page_id / N)) & (N-1); 39.7 ms 4Tx4S"],
    ]
    story.append(make_table(arch_tbl, [1.3 * inch, 2.95 * inch, 3.05 * inch], align_right_from=3))
    story.append(Spacer(1, 10))

    story.append(Paragraph("Why Naive SSD-as-RAM Fails (Measured O_DIRECT on Micron 1300)", s_h2))
    ssd_tbl = [
        ["Storage / Memory Access Pattern", "Measured Latency / Bandwidth", "Relative to BaseZero (0.61 us)"],
        ["In-RAM BaseZero Decompress (p50 / p99)", "0.61 us / 2.13 us", "1.0x (baseline)"],
        ["Random 4 KB O_DIRECT SATA SSD Read (p50 / p99)", "108.1 us / 280.0 us", "177x - 460x slower"],
        ["Sequential O_DIRECT 4 KB Reads (32 MiB)", "75 MB/s (427.1 ms)", "1.0x SSD baseline"],
        ["Sequential O_DIRECT 64 KB Coalesced (32 MiB)", "177 MB/s (180.3 ms)", "2.36x faster than 4 KB"],
        ["Sequential O_DIRECT 256 KB Coalesced (32 MiB)", "263 MB/s (121.8 ms)", "3.51x faster than 4 KB"],
    ]
    story.append(make_table(ssd_tbl, [3.05 * inch, 2.15 * inch, 2.1 * inch], align_right_from=1))
    story.append(Spacer(1, 6))
    story.append(Paragraph(
        "<b>Key systems takeaway:</b> On a 2-core Celeron N4020, even an atomic lock-free SPSC ring buffer "
        "(861 MB/s) lost to single-threaded cached <i>pread</i> (2,212 MB/s) due to cross-core cache-line "
        "bouncing. Reserve async, 64-256 KB coalesced I/O strictly for the >100 us physical SSD tier.",
        s_body
    ))

    story.append(PageBreak())

    # ==================== PAGE 3: 31-FILE COMMUNITY CORPORA ====================
    story.append(Paragraph("2. Industry-Standard Corpus Benchmarks (31 Real Files)", s_h1))
    story.append(Paragraph(
        "To avoid cherry-picking synthetic workloads, we evaluated <b>HYBMEM v7.0</b> page-by-page (4 KB) "
        "against stripped-header <b>zstd fast=2</b>, <b>zstd-1</b>, and <b>zlib-1</b> across three classic "
        "community corpora: <b>Canterbury</b> (10 files, 2.7 MiB), <b>Canterbury Large</b> (3 files, 10.6 MiB: "
        "DNA, prose, factbook), and <b>Calgary</b> (18 files, 3.1 MiB). Every page was verified byte-for-byte "
        "outside the timed loop. All figures below come verbatim from <i>vm/hard_test_report.log</i>.",
        s_body
    ))
    story.append(Image(corpus_png, width=7.3 * inch, height=2.72 * inch))
    story.append(Paragraph("Figure 2: 4 KB page-by-page compress &amp; decompress throughput on Celeron N4020 (31 classic files).", s_cap))

    corp_tbl = [
        ["Corpus (4 KB Pages)", "HYBMEM (LZAV 7.2)", "zstd fast=2", "zstd-1", "zlib-1"],
        ["Canterbury (10 files, 2.7 MiB)", "1.85x | 216 / 1,352 MB/s", "2.24x | 162 / 488", "3.30x | 113 / 294", "3.01x | 26 / 142"],
        ["Canterbury Large (3, 10.6 MiB)", "1.47x | 134 / 1,063 MB/s", "1.81x | 109 / 320", "2.51x | 89 / 235", "2.43x | 31 / 124"],
        ["Calgary (18 files, 3.1 MiB)", "1.49x | 182 / 1,559 MB/s", "1.64x | 151 / 543", "2.32x | 101 / 285", "2.29x | 24 / 118"],
    ]
    story.append(make_table(corp_tbl, [1.85 * inch, 1.65 * inch, 1.3 * inch, 1.25 * inch, 1.25 * inch], align_right_from=1))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Honest Ratio vs. Latency Pareto Frontier (16 KB Superpages, refPrefix &amp; Hot Cache)", s_h2))
    story.append(Paragraph(
        "Pure dense prose/DNA has zero sparse or duplicate pages, so isolated 4 KB codecs hit an entropy-header "
        "ceiling. We built two dedicated experiments (<i>bench_hybmem_v11.c</i>, <i>bench_v12_shared.c</i>) "
        "charging <b>all metadata, hot caches, and hit counters</b> into the honest total RAM ratio:",
        s_body
    ))
    pareto_tbl = [
        ["Configuration (Honest Total Ratio)", "Canterbury (2.61 MiB)", "Large (10.62 MiB)", "Calgary (2.98 MiB)"],
        ["4 KB zstd -2 (baseline zram-style)", "2.22x | C:8.2 | H:6.3 us", "1.79x | C:11.0 | H:15.0 us", "1.63x | C:7.4 | H:6.0 us"],
        ["4 KB zstd -2 + 16 KB trained Dict", "2.25x | C:8.2 us (p99 14.8)", "1.86x | C:12.5 us", "1.66x | C:7.6 us (p99 15.8)"],
        ["16 KB refPrefix zstd -2 (max 2-pg seek)", "2.40x | C:17.9 us", "2.03x | C:22.3 us", "1.76x | C:16.5 us"],
        ["16 KB refPrefix zstd 1 (max 2-pg seek)", "3.61x | C:29.5 us", "2.61x | C:32.5 us", "2.42x | C:28.9 us"],
        ["16 KB zstd 1 + 10% Hot-4KB Raw Cache", "2.74x | H:0.3 us (56% hit)", "2.16x | H:0.5 us (62% hit)", "2.04x | H:0.3 us (57% hit)"],
    ]
    story.append(make_table(pareto_tbl, [2.35 * inch, 1.65 * inch, 1.65 * inch, 1.65 * inch], align_right_from=1))
    story.append(Spacer(1, 6))
    story.append(Paragraph(
        "<b>Key insight:</b> On pure unique prose/DNA, <i>HYBMEM (LZAV 7.2)</i> wins decisively on speed "
        "(<b>+21% to +33% faster compress, 2.77x-3.32x faster decompress</b> than zstd fast=2) while trading "
        "ratio (1.47x-1.85x vs 1.64x-2.24x). Switch to <b>--codec zstd</b> when density outweighs decode speed. "
        "When 80/20 locality exists, adding a 10% Hot-4KB cache slashes median latency to <b>0.3-0.5 us</b> "
        "(20x-30x faster than 4 KB zstd -2) while still gaining +21% to +25% honest total RAM ratio.",
        s_body
    ))

    story.append(PageBreak())

    # ==================== PAGE 4: LINUX 7.0 KERNEL MODULES ====================
    story.append(Paragraph("3. Linux 7.0 Kernel Modules &amp; Hardware KVM Shootout", s_h1))
    story.append(Paragraph(
        "We implemented three real out-of-tree Linux 7.0 <b>scomp_alg</b> kernel modules — "
        "<b>hybmem_comp.ko</b> (EntropyGate + BaseZero), <b>hybmem_hybrid.ko</b> (EntropyGate + BaseZero + "
        "kernel LZ4), and <b>hybmem_lzav.ko</b> (EntropyGate + BaseZero + pure ISO C99 LZAV 7.2 with a "
        "16 KB L1d-resident per-CPU context and zero stack-frame warnings) — and benchmarked them inside a "
        "disposable <b>hardware KVM</b> VM against built-in <b>lz4</b> and <b>zstd</b> via the exact "
        "<i>crypto_alloc_acomp()</i> API used by Linux swap.",
        s_body
    ))
    story.append(Image(kernel_png, width=7.3 * inch, height=2.5 * inch))
    story.append(Paragraph("Figure 3: Real-corpus Linux 7.0 KVM shootout (1,564 x 4 KB pages: libc.so.6, python3, guide.pdf, json).", s_cap))

    k_tbl = [
        ["Kernel Module (crypto_acomp)", "Ratio", "Avg Compress", "Avg Decompress", "Notes"],
        ["hybmem_lzav.ko (EG+BZ+LZAV 7.2)", "1.19x", "26,612 ns/pg", "2,727 ns/pg", "Fastest full codec decode; 0 stack warn"],
        ["hybmem_hybrid.ko (EG+BZ+LZ4)", "1.22x", "13,419 ns/pg", "2,762 ns/pg", "Matches lz4 ratio; beats lz4 decode"],
        ["hybmem_comp.ko (hybmem_bz only)", "1.01x", "4,300 ns/pg", "2,272 ns/pg", "Ultra-fast sparse/ptr accelerator"],
        ["Linux built-in lz4", "1.22x", "11,962 ns/pg", "2,779 ns/pg", "Baseline hot-path zram codec"],
        ["Linux built-in zstd", "1.53x", "108,885 ns/pg", "24,642 ns/pg", "Highest ratio; 9.0x slower decode"],
    ]
    story.append(make_table(k_tbl, [2.15 * inch, 0.55 * inch, 1.0 * inch, 1.05 * inch, 2.55 * inch], align_right_from=1))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Synthetic 5-Class Mixed RAM Shootout (KVM, 2,560 x 4 KB)", s_h2))
    syn_tbl = [
        ["Algorithm", "Overall Ratio", "Avg Compress", "Avg Decompress", "POINTER_TBL", "HIGH_ENTROPY"],
        ["hybmem_hybrid (EG+BZ+LZ4)", "3.67x", "2,384 ns/pg", "1,052 ns/pg", "6.35x / 1,958 ns", "944 ns"],
        ["hybmem_bz (EG+BZ only)", "2.17x", "2,101 ns/pg", "1,362 ns/pg", "6.35x / 1,944 ns", "716 ns"],
        ["Linux built-in lz4", "3.47x", "3,761 ns/pg", "1,093 ns/pg", "3.28x / 7,067 ns", "2,887 ns"],
        ["Linux built-in zstd", "4.14x", "62,304 ns/pg", "10,075 ns/pg", "8.80x / 79,573 ns", "62,637 ns"],
    ]
    story.append(make_table(syn_tbl, [1.85 * inch, 0.85 * inch, 1.0 * inch, 1.05 * inch, 1.45 * inch, 1.1 * inch], align_right_from=1))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Empirical Linux 7.0 zram.ko Finding (vm/test_zram_kvm.sh)", s_h2))
    zram_box = Table([[Paragraph(
        "<b>Verified in KVM (0.93s):</b> Both <i>hybmem_lzav</i> and <i>hybmem_hybrid</i> register cleanly in "
        "<b>/proc/crypto</b> with <b>selftest: passed</b>. However, stock Linux 7.0 <b>zram.ko</b> enforces a "
        "hardcoded backend list (<i>[lzo-rle] lzo lz4 lz4hc zstd deflate 842</i>) and returns <b>EINVAL</b> "
        "when writing arbitrary crypto names to <i>/sys/block/zram0/comp_algorithm</i>. Deploying custom codecs "
        "directly inside stock zram therefore requires either a tiny backend-table patch in <i>drivers/block/zram</i> "
        "or running via our zero-dependency <b>hybmem-ublk</b> userspace frontend.",
        ParagraphStyle("Box", parent=s_body, spaceAfter=0)
    )]], colWidths=[7.3 * inch])
    zram_box.setStyle(TableStyle([
        ("BACKGROUND", (0, 0), (-1, -1), RL_BG_TINT),
        ("BOX", (0, 0), (-1, -1), 0.7, RL_BLUE),
        ("TOPPADDING", (0, 0), (-1, -1), 8),
        ("BOTTOMPADDING", (0, 0), (-1, -1), 8),
        ("LEFTPADDING", (0, 0), (-1, -1), 11),
        ("RIGHTPADDING", (0, 0), (-1, -1), 11),
    ]))
    story.append(zram_box)

    story.append(PageBreak())

    # ==================== PAGE 5: EVICTION & LIVE UBLK VALIDATION ====================
    story.append(Paragraph("4. Eviction Policy Shootout &amp; Live Linux 7.0 ublk Results", s_h1))
    story.append(Paragraph(
        "Guided by 2024-2026 caching literature (<b>SIEVE</b>, NSDI'24; <b>S3-FIFO</b>, SOSP'23), we "
        "benchmarked four bounded eviction policies (128 slots, 100,000 accesses) and paired the winner "
        "with a 2-read admission filter and O(1) immediate hole reuse inside <b>libhybmem.a</b>.",
        s_body
    ))
    story.append(Image(evict_png, width=7.1 * inch, height=2.38 * inch))
    story.append(Paragraph("Figure 4: Left — hot-cache hit rate across 3 access traces. Right — Micron 1300 SATA SSD sequential coalescing.", s_cap))

    story.append(Paragraph("Live End-to-End Linux 7.0 Validation (ext4 &rarr; ublk &rarr; hybmem-ublk)", s_h2))
    story.append(Paragraph(
        "Our zero-dependency <b>hybmem-ublk</b> daemon uses raw <i>SYS_io_uring_setup</i> / "
        "<i>SYS_io_uring_enter</i> syscalls (no <i>liburing</i> or <i>libublksrv</i>). Copying the same "
        "56 MB PDF twice (<i>r1.pdf</i> + <i>r2.pdf</i>) onto a mounted <b>ext4</b> filesystem over "
        "<b>/dev/ublkb1</b> exposed and validated our <b>v6.1</b> exact SSE4.2 CRC32C dedup fix:",
        s_body
    ))
    ublk_tbl = [
        ["Live Metric (r1.pdf + r2.pdf, 56 MB each)", "Before Fix (v6.0, sampled dedup)", "After Fix (v7.0, exact CRC32C)"],
        ["Same-page dedup hits", "0 pages", "14,135 pages (~55.2 MiB saved)"],
        ["Payload RAM used (110.7 MiB logical)", "76.89 MiB (1.02x on 78.1 MiB)", "54.54 MiB (2.03x payload / 1.35x total*)"],
        ["avg_put latency (write)", "3,697 ns/pg (1.11 GB/s)", "2,511 ns/pg (1.63 GB/s, 1.47x faster)"],
        ["avg_get latency (read)", "1,250 ns/pg (3.28 GB/s)", "1,087 ns/pg (3.77 GB/s)"],
        ["SHA-256 verification (3 files)", "Exact match", "Exact match (65a75108...575b7c)"],
        ["Live SIGUSR1 & teardown", "Clean stats / stale ublkc0", "Clean STATS/FINAL + DEL_DEV"],
    ]
    story.append(make_table(ublk_tbl, [2.7 * inch, 2.25 * inch, 2.35 * inch], align_right_from=1))
    story.append(Paragraph(
        "*Honest accounting: total=1.35x charges the entire 16 MiB SIEVE hot cache plus all slots/objs/dedup "
        "metadata on top of the 54.54 MiB payload.",
        s_small
    ))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Standalone Library &amp; Automated Verification Summary (hard_test_report.log)", s_h2))
    ver_tbl = [
        ["Test Suite", "Result", "Key Measured Output"],
        ["test_hybmem (32 MiB mixed)", "PASS", "8,192/8,192 OK | 4.02x payload, 3.72x total | 1,127 MB/s PUT, 3,566 MB/s GET"],
        ["Tombstone & Spill Churn", "PASS", "25k tombstone + 12k spill ops | 1,287 slots reused | coalesce regression OK"],
        ["Zero-malloc Slab Arena", "PASS", "8,192/8,192 OK | 8.45/16.00 MiB used | 0 bytes leaked on free-all"],
        ["test_sharded (4T x 4S)", "PASS", "8,192/8,192 OK | 41.9 ms combined PUT+GET | 0 bytes leaked"],
        ["hybmem-nbd --selftest", "PASS", "WRITE/READ/RMW/FLUSH/TRIM/DEDUP/DISC | 1,975 ns PUT, 785 ns GET"],
        ["hybmem-ublk --selftest", "PASS", "io_uring(SQE128) + single & 4-shard op dispatch | 744-956 ns GET"],
        ["ASan + UBSan", "PASS", "Zero memory leaks, zero undefined behavior, zero use-after-free"],
        ["KVM 5-Algo Shootout", "PASS", "Zero Oops / BUG / panic / stack warnings | 1.10s boot-to-poweroff"],
    ]
    story.append(make_table(ver_tbl, [1.85 * inch, 0.65 * inch, 4.8 * inch], align_right_from=3))

    story.append(PageBreak())

    # ==================== PAGE 6: POSTMORTEMS, LIMITATIONS & REPRODUCE ====================
    story.append(Paragraph("5. Real Engineering Bug Postmortems", s_h1))
    story.append(Paragraph(
        "Adversarial code review, hardware KVM testing, and live host runs uncovered six concrete bugs — "
        "every single one was fixed and locked down with a regression test:",
        s_body
    ))
    s_cell = ParagraphStyle("Cell", parent=styles["Normal"], fontName="Helvetica",
                            fontSize=7.3, textColor=RL_SLATE, leading=9.8)
    s_cell_b = ParagraphStyle("CellB", parent=s_cell, fontName="Helvetica-Bold", textColor=RL_NAVY)
    bugs = [
        ["Bug Discovered", "Root Cause & Fix", "Caught By"],
        [Paragraph("Silent SSD spill corruption", s_cell_b),
         Paragraph("Reused unflushed slot inside 256 KB coalesce_buf was pwrite()'d behind its back. Fixed by updating coalesce_buf in place when slot resides in buffer.", s_cell),
         Paragraph("Adversarial Reviewer", s_cell)],
        [Paragraph("Linux 7.0 kernel NULL deref", s_cell_b),
         Paragraph("crypto_acomp_alloc_streams() calls scomp_alg.streams.alloc_ctx() unconditionally. Added alloc_ctx/free_ctx callbacks in all 3 kernel modules.", s_cell),
         Paragraph("Hardware KVM VM", s_cell)],
        [Paragraph("8,312B kernel stack frame", s_cell_b),
         Paragraph("lzav.h allocated uint32_t stack_buf[2048] on stack. Guarded under #ifdef __KERNEL__ and shrank extbuf to 16 KB L1d-resident per-CPU ctx.", s_cell),
         Paragraph("Kbuild -Wframe-larger-than", s_cell)],
        [Paragraph("Dedup blind spot on r1+r2.pdf", s_cell_b),
         Paragraph("Adaptive dedup sampling skipped 7/8 pages after 64 misses, missing duplicate PDF copy. Replaced with always-on SSE4.2 CRC32C (~20 ns/pg).", s_cell),
         Paragraph("Live ublk Test", s_cell)],
        [Paragraph("obj_id leak on OOM", s_cell_b),
         Paragraph("hybmem_put_page() returned -1 on arena/malloc failure without returning obj_id to free_objs[]. Fixed on both paths.", s_cell),
         Paragraph("Adversarial Reviewer", s_cell)],
        [Paragraph("SIGUSR1 killed NBD daemon", s_cell_b),
         Paragraph("SIGUSR1 interrupted ioctl(NBD_DO_IT). Blocked SIGUSR1 on main/IO threads and moved printing to a dedicated sigwait() thread.", s_cell),
         Paragraph("Live NBD Test", s_cell)],
    ]
    story.append(make_table(bugs, [1.75 * inch, 4.15 * inch, 1.4 * inch], align_right_from=3))
    story.append(Spacer(1, 10))

    story.append(Paragraph("6. Honest Limitations &amp; Open Research Frontiers", s_h1))
    lims = [
        "<b>Dense unique prose/DNA ratio:</b> 4 KB LZAV 7.2 trails zstd fast=2 on ratio (1.47x-1.85x vs 1.64x-2.24x) in exchange for 2.8x-3.3x faster decompression. Use <i>--codec zstd</i> when density dominates.",
        "<b>No mainline zram plug-in without kernel patch:</b> Stock Linux 7.0 zram.ko restricts comp_algorithm to a hardcoded list, so hybmem_lzav.ko / hybmem_hybrid.ko cannot be selected via sysfs without patching drivers/block/zram.",
        "<b>Userspace swap deadlock caution:</b> Only use hybmem-ublk / hybmem-nbd as mounted filesystems for testing unless running with --mlock, --arena-mb (zero malloc), and an isolated mount namespace.",
        "<b>Hardware scope:</b> All measurements were captured on a single Intel Celeron N4020 (SSE4.2, no AVX2). Re-benchmarking on ARM64, AMD Zen, and AVX-512 systems is an open community contribution.",
        "<b>Next high-value frontier:</b> Asymmetric codecs (LZAV HI, misa77, ZXC) on 256 KB coalesced SSD spill segments, plus true multi-queue (nr_hw_queues &gt; 1) io_uring rings inside hybmem-ublk.",
    ]
    for l in lims:
        story.append(Paragraph(f"&bull;  {l}", ParagraphStyle("L", parent=s_body, leftIndent=10, spaceAfter=4.2)))

    story.append(Spacer(1, 8))
    story.append(Paragraph("7. Quick Reproduction Guide", s_h1))
    story.append(Paragraph(
        "# 1. Build and run all unprivileged tests (userspace + NBD + ublk selftests)<br/>"
        "make clean all test<br/><br/>"
        "# 2. Full automated 4-stage suite (build, ASan/UBSan, 31-file corpora, eviction, KVM shootout)<br/>"
        "./vm/hard_test_vm.sh<br/><br/>"
        "# 3. Live Linux 7.0 ublk ext4 + 56 MB PDF dedup + SHA-256 test (zero liburing dependency)<br/>"
        "DEV_ID=1 ./vm/test_ublk_dedup.sh<br/><br/>"
        "# 4. Verify stock zram.ko backend list vs /proc/crypto hybmem modules inside KVM<br/>"
        "./vm/test_zram_kvm.sh<br/><br/>"
        "# 5. Standalone blk-mq kernel swap test (2-vCPU KVM, mkswap + swapon + 280 MiB verify)<br/>"
        "./vm/test_hybmem_blk_kvm.sh",
        s_code
    ))
    story.append(PageBreak())

    # ==================== PAGE 7: STANDALONE BLK-MQ SWAP DRIVER (v7.2-v7.4) ====================
    story.append(Paragraph("8. Standalone Linux 7.0 blk-mq Swap Driver (hybmem_blk.ko, v7.2-v7.4)", s_h1))
    story.append(Paragraph(
        "Because stock Linux 7.0 <i>zram.ko</i> restricts <i>comp_algorithm</i> to a hardcoded list, "
        "<b>stratum v7.2-v7.4</b> adds an out-of-tree standalone <b>blk-mq</b> swap/block driver exposing "
        "<b>/dev/hybmem0</b> with zero kernel patches, 64 striped slot mutexes, full <i>REQ_OP_DISCARD</i>, "
        "deadlock-safe non-blocking allocation under <i>ctx-&gt;lock</i>, and live sysfs telemetry at "
        "<i>/sys/kernel/hybmem/stats</i>.",
        s_body
    ))
    story.append(Paragraph("KVM Swap Stress Comparison (2 vCPU, 320 MiB VM, 280 MiB Mixed Anonymous RAM)", s_h2))
    blk_tbl = [
        ["Metric", "hybmem_blk v1 (lzav + kmalloc)", "hybmem_blk v2 (lz4 + 8-class slab)"],
        ["Raw libc.so.6 (1 MiB)", "1.30x payload", "1.36x payload / 1.14x real slab"],
        ["Swap stress (280 MiB verified)", "2.93x payload", "3.00x payload / 2.80x real slab"],
        ["Slab overhead vs payload", "unmeasured (power-of-2 kmalloc)", "+7.0% (97.0 MB -> 103.8 MB)"],
        ["Zero-page check", "4 KB memchr_inv on every page", "1-word fast guard (>99% skip)"],
        ["Tier split (71,168 pages)", "bz=34,457 | lzav=20,398 | raw=15,801", "bz=34,697 | lz4=19,126 | raw=17,345"],
        ["alloc_fails / dmesg / uptime", "0 / clean / 3.5s", "0 / clean / 3.7s"],
    ]
    story.append(make_table(blk_tbl, [2.15 * inch, 2.55 * inch, 2.6 * inch], align_right_from=3))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Real Desktop Measurements (Intel Celeron N4020, 3.6 GiB RAM, Linux 7.0)", s_h2))
    desk_tbl = [
        ["Live Workload", "Measured Result", "Honest Finding"],
        [Paragraph("1,800 MiB bench_hybmem_live (v1)", s_cell_b),
         Paragraph("Fill 302.4 MiB/s (5.95s) | Verify 278.3 MiB/s (6.47s) | 0 errors", s_cell),
         Paragraph("Peak 321,461 pgs: 1,255.7 -> 434.7 MiB (2.88x). +992 MiB auto-discarded on free().", s_cell)],
        [Paragraph("RN 0.84.1 release build (v1 life)", s_cell_b),
         Paragraph("3,358,196 reads | 2,215,388 writes | 2.50x | alloc_fails=0", s_cell),
         Paragraph("bz=86,879 | lzav=419,349 | raw=14,080 | zero=543. Zero /swapfile spillover.", s_cell)],
        [Paragraph("Same build: stock zram0 (lz4)", s_cell_b),
         Paragraph("2.53x real RAM (zsmalloc) | lower CPU churn", s_cell),
         Paragraph("Motivated v2 switch from LZAV (26.6 us C) to kernel LZ4 (~12 us C).", s_cell)],
    ]
    story.append(make_table(desk_tbl, [2.0 * inch, 2.65 * inch, 2.65 * inch], align_right_from=3))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Additional v7.2-v7.4 Bug Postmortems", s_h2))
    blk_bugs = [
        ["Bug Discovered", "Root Cause & Fix", "Caught By"],
        [Paragraph("ctx-&gt;lock + GFP_NOIO deadlock", s_cell_b),
         Paragraph("Blocking kmalloc(GFP_NOIO) while holding ctx-&gt;lock stalled kswapd during heavy swap-out. Fixed via non-blocking GFP_ATOMIC fast path and unlocking before fallback alloc.", s_cell),
         Paragraph("2-vCPU KVM VM", s_cell)],
        [Paragraph("SLAB_RECLAIM_ACCOUNT hang", s_cell_b),
         Paragraph("Marking 8-class kmem_cache swap payload pools reclaimable caused low-RAM stalls. Changed flags to 0 (swap payloads are pinned, not reclaimable slab).", s_cell),
         Paragraph("2-vCPU KVM VM", s_cell)],
        [Paragraph("lsmod | grep -q SIGPIPE", s_cell_b),
         Paragraph("With set -euo pipefail, grep -q closed the pipe early and sent SIGPIPE to lsmod, skipping rmmod hybmem_blk. Replaced with /sys/module/hybmem_blk check.", s_cell),
         Paragraph("Live Host Reload", s_cell)],
    ]
    story.append(make_table(blk_bugs, [1.8 * inch, 4.1 * inch, 1.4 * inch], align_right_from=3))
    story.append(Spacer(1, 8))

    story.append(Paragraph("Live 3-Tier Swap &amp; Reproducibility Scripts (scripts/)", s_h2))
    story.append(Spacer(1, 8))
    story.append(Paragraph(
        "# Apply 2G hybmem0 (v2 lz4, prio 110, discard) + 4G zram0 (lz4) + 2G /swapfile<br/>"
        "sudo ./scripts/setup_3tier_swap.sh apply   # status | revert<br/><br/>"
        "# Run 1,800 MiB real anonymous-RAM swap-out/in verification on host<br/>"
        "gcc -O2 -o scripts/bench_hybmem_live scripts/bench_hybmem_live.c &amp;&amp; ./scripts/bench_hybmem_live 1800<br/><br/>"
        "# Optional non-blocking systemd oneshot service at boot (safe on kernel upgrades)<br/>"
        "sudo ./scripts/enable_boot.sh enable       # disable | status",
        s_code
    ))
    story.append(Spacer(1, 6))
    story.append(Paragraph(
        "<i>Generated automatically from verified stratum v7.4 artifacts via docs/generate_whitepaper.py "
        "(Matplotlib 300 DPI + ReportLab Platypus). Third-party references: LZAV 7.2 (avaneev/lzav), "
        "SIEVE (NSDI'24), S3-FIFO (SOSP'23), Ariadne (arXiv:2502.12826), ACEAPEX (arXiv:2609.16731).</i>",
        s_small
    ))

    doc.build(story, onFirstPage=header_footer, onLaterPages=header_footer)
    print(f"Generated {PDF_PATH} ({os.path.getsize(PDF_PATH) / 1024:.1f} KiB)")


if __name__ == "__main__":
    build_pdf()
