#!/usr/bin/env python3
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: MIT
"""
Scientific benchmark aggregator: reads TSV rows produced by the PIRC benchmark
runners, computes normalized geometric means (higher = better, baseline = 100%),
and prints clean Markdown + JSON summaries.
"""

import json
import math
import sys
from collections import defaultdict


def geomean(vals):
    pos = [v for v in vals if v > 0.0]
    if not pos:
        return None
    return math.exp(sum(math.log(v) for v in pos) / len(pos))


def summarize_mainframe(tsv_path, baseline_col="clang"):
    rows = []
    with open(tsv_path, "r", encoding="utf-8") as f:
        header = None
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if header is None:
                header = parts
                continue
            rows.append(dict(zip(header, parts)))

    if not rows:
        print("(no rows)")
        return

    by_bench = defaultdict(dict)
    compilers = []
    for r in rows:
        b = r["benchmark"]
        c = r["compiler"]
        if c not in compilers:
            compilers.append(c)
        by_bench[b][c] = r

    ratios = {c: [] for c in compilers}
    size_ratios = {c: [] for c in compilers}
    print(f"\n### Summary (Geomean Performance vs {baseline_col} = 100.0%, higher is faster)\n")
    hdr = "| Benchmark | " + " | ".join(f"{c} (ms)" for c in compilers) + " |"
    sep = "|---|" + "|".join("---:" for _ in compilers) + "|"
    print(hdr)
    print(sep)
    for b, cmap in by_bench.items():
        base_ms = None
        base_sz = None
        if baseline_col in cmap and cmap[baseline_col].get("status") == "OK":
            try:
                base_ms = float(cmap[baseline_col]["median_ms"])
                base_sz = float(cmap[baseline_col].get("code_bytes", "0") or 0)
            except ValueError:
                pass
        cells = []
        for c in compilers:
            rec = cmap.get(c)
            if not rec or rec.get("status") != "OK":
                cells.append(rec.get("status", "N/A") if rec else "N/A")
                continue
            ms = float(rec["median_ms"])
            sz = float(rec.get("code_bytes", "0") or 0)
            if base_ms and ms > 0:
                pct = 100.0 * base_ms / ms
                ratios[c].append(base_ms / ms)
                cells.append(f"{ms:.2f} ({pct:.1f}%)")
            else:
                cells.append(f"{ms:.2f}")
            if base_sz and sz > 0:
                size_ratios[c].append(sz / base_sz)
        print(f"| {b} | " + " | ".join(cells) + " |")

    gm_cells = []
    for c in compilers:
        gm = geomean(ratios[c])
        gm_cells.append(f"**{gm * 100.0:.1f}%**" if gm is not None else "N/A")
    print("| **Geomean Speed** | " + " | ".join(gm_cells) + " |")

    if any(size_ratios[c] for c in compilers):
        sz_cells = []
        for c in compilers:
            gm = geomean(size_ratios[c])
            sz_cells.append(f"{gm * 100.0:.1f}%" if gm is not None else "N/A")
        print("| **Geomean Code Size** | " + " | ".join(sz_cells) + " |")


def summarize_embedded(tsv_path, baseline_col="clang"):
    rows = []
    with open(tsv_path, "r", encoding="utf-8") as f:
        header = None
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if header is None:
                header = parts
                continue
            rows.append(dict(zip(header, parts)))

    by_tgt = defaultdict(lambda: defaultdict(dict))
    targets = []
    compilers_by_tgt = defaultdict(list)
    for r in rows:
        t = r["target"]
        b = r["benchmark"]
        c = r["compiler"]
        if t not in targets:
            targets.append(t)
        if c not in compilers_by_tgt[t]:
            compilers_by_tgt[t].append(c)
        by_tgt[t][b][c] = r

    print(f"\n### Embedded Summary (Geomean Speed vs {baseline_col} = 100.0%, higher is faster)\n")
    print("| Target | Benchmarks | pirc vs clang (Cycles Speed) | pirc vs clang (Code Size) | pirc vs gcc (Cycles Speed) | pirc vs gcc (Code Size) |")
    print("|---|---:|---:|---:|---:|---:|")
    for t in targets:
        cyc_vs_clang, sz_vs_clang = [], []
        cyc_vs_gcc, sz_vs_gcc = [], []
        n_ok = 0
        for b, cmap in by_tgt[t].items():
            pr = cmap.get("pirc")
            if not pr or pr.get("status") != "OK":
                continue
            n_ok += 1
            p_cyc = float(pr["cycles"])
            p_sz = float(pr["code_bytes"])
            cl = cmap.get("clang")
            if cl and cl.get("status") == "OK" and p_cyc > 0:
                cyc_vs_clang.append(float(cl["cycles"]) / p_cyc)
                if float(cl["code_bytes"]) > 0 and p_sz > 0:
                    sz_vs_clang.append(p_sz / float(cl["code_bytes"]))
            gc = cmap.get("gcc")
            if gc and gc.get("status") == "OK" and p_cyc > 0:
                cyc_vs_gcc.append(float(gc["cycles"]) / p_cyc)
                if float(gc["code_bytes"]) > 0 and p_sz > 0:
                    sz_vs_gcc.append(p_sz / float(gc["code_bytes"]))
        fmt = lambda xs: f"{geomean(xs)*100.0:.1f}%" if xs else "N/A"
        print(f"| `{t}` | {n_ok} | **{fmt(cyc_vs_clang)}** | {fmt(sz_vs_clang)} | **{fmt(cyc_vs_gcc)}** | {fmt(sz_vs_gcc)} |")


def main():
    if len(sys.argv) < 3:
        sys.stderr.write("Usage: stats_report.py <mainframe|embedded> <results.tsv> [baseline]\n")
        sys.exit(2)
    mode = sys.argv[1]
    path = sys.argv[2]
    base = sys.argv[3] if len(sys.argv) > 3 else "clang"
    if mode == "mainframe":
        summarize_mainframe(path, base)
    elif mode == "embedded":
        summarize_embedded(path, base)
    else:
        sys.stderr.write(f"Unknown mode: {mode}\n")
        sys.exit(2)


if __name__ == "__main__":
    main()
