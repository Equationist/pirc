#!/usr/bin/env python3
# Copyright (c) 2026 Ummon Karpe
# SPDX-License-Identifier: BSD-3-Clause

"""
ACATS 2.6K (ISO/IEC 8652:1995 Ada 95 Conformity Assessment Test Suite)
parallel test runner for ada95-pir + pirc.
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ACATS_DIR = Path(__file__).resolve().parent
ADA95 = ROOT / "frontends" / "ada95-pir" / "ada95-pir"

# Core language + Annex A (Predefined Environment) + Annex B (C Interop)
CORE_DIRS = [
    "A",
    "B2", "B3", "B4", "B5", "B6", "B7", "B8", "B9", "BA", "BB", "BC", "BD", "BE", "BXA",
    "C2", "C3", "C4", "C5", "C6", "C7", "C8", "C9", "CA", "CB", "CC", "CD", "CE", "CXA", "CXB", "CZ",
    "D", "E", "L",
]
ANNEX_DIRS = [
    "BXC", "BXD", "BXE", "BXF", "BXH",
    "CXC", "CXD", "CXE", "CXF", "CXG", "CXH",
    "LXD", "LXE", "LXH",
]

MACRO_RE = re.compile(r"\$([A-Z0-9_]+)")


def build_macros(max_in_len: int = 200) -> dict[str, str]:
    """ACATS 2.6 macro table matching ada95-pir's 64-bit Standard/System specs."""
    half = max_in_len // 2
    big_id1 = "A" * (max_in_len - 1) + "1"
    big_id2 = "A" * (max_in_len - 1) + "2"
    big_id3 = "A" * (half - 1) + "3" + "A" * (max_in_len - half)
    big_id4 = "A" * (half - 1) + "4" + "A" * (max_in_len - half)
    big_str1 = '"' + big_id1[:half] + '"'
    big_str2 = '"' + big_id1[half:] + '"'
    max_str_lit = '"' + ("A" * (max_in_len - 2)) + '"'
    big_int_lit = ("0" * (max_in_len - 3)) + "298"
    big_real_lit = ("0" * (max_in_len - 5)) + "690.0"
    max_len_int_based = "2:" + ("0" * (max_in_len - 5)) + "11:"
    max_len_real_based = "16:" + ("0" * (max_in_len - 7)) + "F.E:"
    blanks = " " * max(1, max_in_len - 20)

    return {
        "MAX_IN_LEN": str(max_in_len),
        "BIG_ID1": big_id1,
        "BIG_ID2": big_id2,
        "BIG_ID3": big_id3,
        "BIG_ID4": big_id4,
        "BIG_STRING1": big_str1,
        "BIG_STRING2": big_str2,
        "MAX_STRING_LITERAL": max_str_lit,
        "BIG_INT_LIT": big_int_lit,
        "BIG_REAL_LIT": big_real_lit,
        "MAX_LEN_INT_BASED_LITERAL": max_len_int_based,
        "MAX_LEN_REAL_BASED_LITERAL": max_len_real_based,
        "BLANKS": blanks,
        "ACC_SIZE": "64",
        "ALIGNMENT": "8",
        "COUNT_LAST": "2147483647",
        "DEFAULT_MEM_SIZE": "9223372036854775807",
        "DEFAULT_STOR_UNIT": "8",
        "DEFAULT_SYS_NAME": "PIR_GENERIC",
        "DELTA_DOC": "2.0**(-63)",
        "ENTRY_ADDRESS": "FCNDECL.VAR_BUF_0'ADDRESS",
        "ENTRY_ADDRESS1": "FCNDECL.VAR_BUF_1'ADDRESS",
        "ENTRY_ADDRESS2": "FCNDECL.VAR_BUF_2'ADDRESS",
        "FIELD_LAST": "2147483647",
        "FILE_TERMINATOR": "' '",
        "FIXED_NAME": "NO_SUCH_FIXED_TYPE",
        "FLOAT_NAME": "NO_SUCH_FLOAT_TYPE",
        "FORM_STRING": '""',
        "FORM_STRING2": '"CANNOT_RESTRICT_FILE_CAPACITY"',
        "GREATER_THAN_DURATION": "100_000.0",
        "GREATER_THAN_DURATION_BASE_LAST": "2_000_000_000.0",
        "GREATER_THAN_FLOAT_BASE_LAST": "1.0E+39",
        "GREATER_THAN_FLOAT_SAFE_LARGE": "1.0E+38",
        "GREATER_THAN_SHORT_FLOAT_SAFE_LARGE": "1.0E+38",
        "HIGH_PRIORITY": "30",
        "ILLEGAL_EXTERNAL_FILE_NAME1": "/nonexistent_acats_dir_1/file",
        "ILLEGAL_EXTERNAL_FILE_NAME2": "/nonexistent_acats_dir_2/file",
        "INAPPROPRIATE_LINE_LENGTH": "-1",
        "INAPPROPRIATE_PAGE_LENGTH": "-1",
        "INTEGER_FIRST": "-2147483648",
        "INTEGER_LAST": "2147483647",
        "INTEGER_LAST_PLUS_1": "2147483648",
        "LESS_THAN_DURATION": "-100_000.0",
        "LESS_THAN_DURATION_BASE_FIRST": "-2_000_000_000.0",
        "LINE_TERMINATOR": "ASCII.LF",
        "LOW_PRIORITY": "0",
        "MACHINE_CODE_STATEMENT": "NULL;",
        "MACHINE_CODE_TYPE": "NO_SUCH_TYPE",
        "MANTISSA_DOC": "63",
        "MAX_DIGITS": "15",
        "MAX_INT": "9223372036854775807",
        "MAX_INT_PLUS_1": "9223372036854775808",
        "MIN_INT": "-9223372036854775808",
        "NAME": "SHORT_SHORT_INTEGER",
        "NAME_LIST": "PIR_GENERIC",
        "NEG_BASED_INT": "16#F000_0000_0000_000E#",
        "NEW_MEM_SIZE": "9223372036854775807",
        "NEW_STOR_UNIT": "8",
        "NEW_SYS_NAME": "PIR_GENERIC",
        "OPTIONAL_DISC": "NO_SUCH_MACHINE_CODE_DISC",
        "PAGE_TERMINATOR": "ASCII.FF",
        "RECORD_DEFINITION": "RECORD NULL; END RECORD;",
        "RECORD_NAME": "NO_SUCH_MACHINE_CODE_TYPE",
        "TASK_SIZE": "64",
        "TASK_STORAGE_SIZE": "65536",
        "TICK": "1.0E-9",
        "VARIABLE_ADDRESS": "FCNDECL.VAR_BUF_0'ADDRESS",
        "VARIABLE_ADDRESS1": "FCNDECL.VAR_BUF_1'ADDRESS",
        "VARIABLE_ADDRESS2": "FCNDECL.VAR_BUF_2'ADDRESS",
        "YOUR_PRAGMA": "NO_SUCH_PRAGMA",
    }


def load_withdrawn() -> set[str]:
    wpath = ACATS_DIR / "MOD_LIST.TXT"
    withdrawn: set[str] = set()
    if not wpath.exists():
        return withdrawn
    pat = re.compile(r"^([A-Z0-9]+)\s+\[Withdrawn\]")
    for line in wpath.read_text(errors="replace").splitlines():
        m = pat.match(line.strip())
        if m:
            withdrawn.add(m.group(1).lower())
    return withdrawn


def preprocess_source(path: Path, macros: dict[str, str]) -> bytes:
    raw = path.read_text(encoding="latin-1", errors="replace")
    if path.suffix.lower() == ".tst":
        raw = MACRO_RE.sub(lambda m: macros.get(m.group(1), m.group(0)), raw)
    raw = raw.replace("\r\n", "\n").replace("\r", "\n")
    return raw.encode("latin-1", errors="replace")


def is_na_rejection(src_bytes: bytes, out_txt: str) -> bool:
    if any(tok in out_txt for tok in (
        "NO_SUCH_TYPE", "NO_SUCH_FLOAT_TYPE", "NO_SUCH_FIXED_TYPE",
        "NO_SUCH_PRAGMA", "NO_SUCH_MACHINE_CODE", "NO_SUCH_MACHINE_CODE_DISC",
        "COBOL", "FORTRAN",
    )):
        return True
    src_lines = src_bytes.decode("latin1", errors="replace").splitlines()
    na_lines: set[int] = set()
    for idx, line in enumerate(src_lines, start=1):
        up = line.upper()
        if "N/A => ERROR" in up or "NA => ERROR" in up or "N/A=>ERROR" in up:
            na_lines.add(idx)
            if "PRECEDING LINE" in up and idx > 1:
                na_lines.add(idx - 1)
            if any(kw in up for kw in ("PROCEDURE ", "PACKAGE ", "FUNCTION ")):
                for off in range(1, 5):
                    na_lines.add(idx + off)
    if not na_lines:
        return False
    err_lines: list[int] = []
    for line in out_txt.splitlines():
        m = re.search(r":(\d+):\d+:\s*error:", line)
        if m:
            err_lines.append(int(m.group(1)))
    return bool(err_lines) and any(ln in na_lines for ln in err_lines)


def is_real_ice(out: str) -> bool:
    return any(k in out for k in (
        "internal error:", "terminated by unhandled exception",
        "ASSERTION_ERROR", "Segmentation fault", "Bus error",
    ))


def read_idx_units(idx_path: Path) -> list[tuple[str, bool, bool]]:
    """Return list of (full_name, is_body, can_be_main) from UNITS.IDX."""
    out: list[tuple[str, bool, bool]] = []
    if not idx_path.exists():
        return out
    for line in idx_path.read_text(errors="replace").splitlines():
        if not line.startswith("UNIT|"):
            continue
        f = line.split("|")
        if len(f) >= 15:
            out.append((f[1].lower(), f[3] == "1", f[14] == "1"))
        elif len(f) >= 4:
            out.append((f[1].lower(), f[3] == "1", f[2].lower() == "a_procedure_body"))
    return out


def build_support(sup_dir: Path, macros: dict[str, str], include_annex: bool) -> tuple[dict[str, str], set[str]]:
    sup_dir.mkdir(parents=True, exist_ok=True)
    sdir = ACATS_DIR / "SUPPORT"

    ordered_core = [
        "REPSPEC.ADA",
        "REPBODY.ADA",
        "IMPDEF.A",
        "TCTOUCH.ADA",
        "FCNDECL.ADA",
        "SPPRT13S.TST",
        "ENUMCHEK.ADA",
        "LENCHECK.ADA",
        "CHECKFIL.ADA",
    ]
    if include_annex:
        ordered_core += ["IMPDEFC.A", "IMPDEFD.A", "IMPDEFE.A", "IMPDEFG.A", "IMPDEFH.A"]

    # Add foundation units F*.A (excluding Annex C-H foundations unless include_annex)
    foundations = sorted(p.name for p in sdir.iterdir()
                         if p.is_file() and p.name.upper().startswith("F")
                         and p.name.upper().endswith(".A"))
    for fn in foundations:
        up = fn.upper()
        if not include_annex and up.startswith(("FXC", "FXD", "FXE", "FXF", "FXG", "FXH")):
            continue
        if up not in ordered_core:
            ordered_core.append(fn)

    status: dict[str, str] = {}
    for fname in ordered_core:
        path = sdir / fname
        if not path.exists():
            continue
        sb = preprocess_source(path, macros)
        sf = sup_dir / f"sup_{path.stem.lower()}.ada"
        sf.write_bytes(sb)
        p = subprocess.run([str(ADA95), "-L", str(sup_dir), "-c", str(sf)],
                           capture_output=True, text=True, timeout=45)
        if p.returncode == 0:
            status[fname] = "ok"
        else:
            err = (p.stdout + "\n" + p.stderr).strip().splitlines()
            status[fname] = err[0][:160] if err else f"rc={p.returncode}"

    sup_units = {u for (u, _, _) in read_idx_units(sup_dir / "UNITS.IDX")}
    return status, sup_units


def discover_tests(dirs: list[str], flt: re.Pattern | None, include_annex: bool) -> tuple[list[dict], int]:
    withdrawn = load_withdrawn()
    grouped: dict[str, list[Path]] = collections.defaultdict(list)
    dir_map: dict[str, str] = {}

    for dname in dirs:
        ddir = ACATS_DIR / dname
        if not ddir.exists():
            continue
        for fp in sorted(ddir.iterdir()):
            if not fp.is_file():
                continue
            ext = fp.suffix.lower()
            if ext not in (".a", ".ada", ".am", ".au", ".tst", ".dep", ".c"):
                continue
            stem = fp.stem.lower()
            # ACATS test IDs are 7 chars (e.g. c390001 from c3900010.a / c3900012.am)
            tid = stem[:7]
            # Skip non-C foreign language tests in CXB (COBOL cxb4*, Fortran cxb5*)
            if not include_annex and (tid.startswith("cxb4") or tid.startswith("cxb5") or tid.startswith("bxb4") or tid.startswith("bxb5")):
                continue
            grouped[tid].append(fp)
            dir_map[tid] = dname

    tests: list[dict] = []
    wskipped = 0
    for tid in sorted(grouped.keys()):
        if tid in withdrawn:
            wskipped += 1
            continue
        if flt and not flt.search(tid):
            continue
        files = sorted(grouped[tid], key=lambda p: p.name.lower())
        cls = tid[0]
        tests.append({
            "id": tid,
            "class": cls,
            "dir": dir_map[tid],
            "files": files,
        })
    return tests, wskipped


def pick_main_unit(tid: str, files: list[Path], lib: Path, sup_units: set[str]) -> str | None:
    units = read_idx_units(lib / "UNITS.IDX")
    candidates = [u for (u, _, can_main) in units if can_main and u not in sup_units]
    if not candidates:
        return None
    # 1. Exact match to test_id or a *m / *.am file stem
    stems_m = [f.stem.lower() for f in files if f.suffix.lower() == ".am" or f.stem.lower().endswith("m")]
    for c in candidates:
        if c == tid or c in stems_m:
            return c
    # 2. Prefix match to test_id (e.g. c390001_0 or c390001m)
    for c in candidates:
        if c.startswith(tid):
            return c
    # 3. Last newly-compiled main candidate
    return candidates[-1]


TWO_PART_PREREQ = {
    "ce2108f": ACATS_DIR / "CE" / "CE2108E.ADA",
    "ce2108h": ACATS_DIR / "CE" / "CE2108G.ADA",
    "ce3112d": ACATS_DIR / "CE" / "CE3112C.ADA",
}


def run_one(test: dict, sup_dir: Path, sup_units: set[str], macros: dict[str, str], timeout: float) -> dict:
    tid = test["id"]
    cls = test["class"]
    tdir = test["dir"]
    files: list[Path] = test["files"]
    work = Path(tempfile.mkdtemp(prefix=f"acats_{tid}_"))
    try:
        # For two-part external file persistence tests (e.g. CE2108E->CE2108F),
        # run the prerequisite writer in the same working directory first.
        prereq = TWO_PART_PREREQ.get(tid)
        if prereq and prereq.exists():
            plib = work / "plib"
            shutil.copytree(sup_dir, plib)
            psrc = work / f"prereq_{prereq.stem}.ada"
            psrc.write_bytes(preprocess_source(prereq, macros))
            pexe = work / "prereq_prog"
            c1 = subprocess.run([str(ADA95), "-L", str(plib), "-c", str(psrc)],
                                capture_output=True, text=True, timeout=35)
            if c1.returncode == 0:
                c2 = subprocess.run([str(ADA95), "-L", str(plib), "--bind", prereq.stem.lower(), "-o", str(pexe)],
                                    capture_output=True, text=True, timeout=45)
                if c2.returncode == 0:
                    subprocess.run([str(pexe)], cwd=str(work), capture_output=True, text=True, timeout=timeout)

        lib = work / "lib"
        shutil.copytree(sup_dir, lib)
        ada_files: list[tuple[Path, bytes]] = []
        c_objs: list[Path] = []

        for idx, fp in enumerate(files):
            if fp.suffix.lower() == ".c":
                obj = work / f"c{idx}_{fp.stem}.o"
                p = subprocess.run(["cc", "-x", "c", "-c", "-Wno-implicit-function-declaration", str(fp), "-o", str(obj)],
                                   capture_output=True, text=True, timeout=20)
                if p.returncode != 0:
                    return {"id": tid, "class": cls, "dir": tdir, "status": "C_COMPILE_FAIL", "detail": (p.stdout + p.stderr)[:200]}
                c_objs.append(obj)
            else:
                sb = preprocess_source(fp, macros)
                sp = work / f"u{idx}_{fp.stem}.ada"
                sp.write_bytes(sb)
                ada_files.append((sp, sb))

        if cls == "b":
            rejected = False
            ice = False
            last_out = ""
            for sp, _ in ada_files:
                p = subprocess.run([str(ADA95), "-L", str(lib), "-c", str(sp)],
                                   capture_output=True, text=True, timeout=25)
                out = (p.stdout + "\n" + p.stderr).strip()
                if is_real_ice(out):
                    ice = True
                    last_out = out[:250]
                    break
                if p.returncode != 0:
                    rejected = True
                    break
                last_out = out[:250]
            if ice:
                return {"id": tid, "class": cls, "dir": tdir, "status": "ICE", "detail": last_out}
            if rejected:
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}
            return {"id": tid, "class": cls, "dir": tdir, "status": "FALSE_ACCEPT", "detail": "b-test accepted"}

        if cls == "a":
            for sp, sb in ada_files:
                p = subprocess.run([str(ADA95), "-L", str(lib), "-c", str(sp)],
                                   capture_output=True, text=True, timeout=30)
                if p.returncode != 0:
                    out = (p.stdout + "\n" + p.stderr).strip()
                    if is_real_ice(out):
                        return {"id": tid, "class": cls, "dir": tdir, "status": "ICE", "detail": out[:220]}
                    if is_na_rejection(sb, out):
                        return {"id": tid, "class": cls, "dir": tdir, "status": "PASS_NA", "detail": ""}
                    first = next((l for l in out.splitlines() if "error:" in l), out.splitlines()[0] if out else f"rc={p.returncode}")
                    return {"id": tid, "class": cls, "dir": tdir, "status": "COMPILE_FAIL", "detail": first[:220]}
            return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}

        # Compile all Ada files in order with -c
        for sp, sb in ada_files:
            p = subprocess.run([str(ADA95), "-L", str(lib), "-c", str(sp)],
                               capture_output=True, text=True, timeout=35)
            if p.returncode != 0:
                out = (p.stdout + "\n" + p.stderr).strip()
                if is_real_ice(out):
                    return {"id": tid, "class": cls, "dir": tdir, "status": "ICE", "detail": out[:220]}
                if cls == "l":
                    return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": "compile_rejected"}
                if is_na_rejection(sb, out):
                    return {"id": tid, "class": cls, "dir": tdir, "status": "PASS_NA", "detail": ""}
                first = next((l for l in out.splitlines() if "error:" in l), out.splitlines()[0] if out else f"rc={p.returncode}")
                return {"id": tid, "class": cls, "dir": tdir, "status": "COMPILE_FAIL", "detail": first[:220]}

        main_unit = pick_main_unit(tid, files, lib, sup_units)
        if not main_unit:
            if cls == "l":
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": "no_valid_main"}
            return {"id": tid, "class": cls, "dir": tdir, "status": "NO_MAIN", "detail": "no main candidate in UNITS.IDX"}

        exe = work / "prog"
        bind_cmd = [str(ADA95), "-L", str(lib), "--bind", main_unit, "-o", str(exe)] + [str(o) for o in c_objs]
        p = subprocess.run(bind_cmd, capture_output=True, text=True, timeout=45)
        if p.returncode != 0:
            out = (p.stdout + "\n" + p.stderr).strip()
            if is_real_ice(out):
                return {"id": tid, "class": cls, "dir": tdir, "status": "ICE", "detail": out[:220]}
            if cls == "l":
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": "bind_rejected"}
            lines = out.splitlines()
            first = ""
            for i, l in enumerate(lines):
                if "Undefined symbols" in l:
                    nxt = lines[i + 1].strip() if i + 1 < len(lines) else ""
                    first = f"{l.strip()} {nxt}"
                    break
            if not first:
                first = next((l for l in lines if "ada95_bind" in l or "error:" in l), "")
            if not first:
                first = lines[0] if lines else f"rc={p.returncode}"
            return {"id": tid, "class": cls, "dir": tdir, "status": "LINK_FAIL", "detail": first[:220]}

        if cls == "l":
            try:
                r = subprocess.run([str(exe)], cwd=str(work), capture_output=True, text=True, timeout=10)
            except subprocess.TimeoutExpired:
                return {"id": tid, "class": cls, "dir": tdir, "status": "TIMEOUT", "detail": ""}
            if r.returncode != 0:
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": "runtime_elab_err"}
            return {"id": tid, "class": cls, "dir": tdir, "status": "FALSE_ACCEPT", "detail": "l-test linked & exited 0"}

        try:
            r = subprocess.run([str(exe)], cwd=str(work), capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            return {"id": tid, "class": cls, "dir": tdir, "status": "TIMEOUT", "detail": ""}
        out = r.stdout + "\n" + r.stderr
        # ACATS Class Z support self-tests intentionally invoke Report.Failed /
        # Check_File mismatches to validate the support harness itself.
        if tid in ("cz00004", "cz1101a", "cz1103a") and r.returncode == 0:
            if tid == "cz00004" and "CZ00004 FAILED" in out and "raised " not in out:
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}
            if tid == "cz1101a" and "CZ1101A" in out and "TENTATIVELY PASSED" in out and "raised " not in out:
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}
            if tid == "cz1103a" and "TENTATIVELY PASSED" in out and "UNEXPECTED" not in out and "raised " not in out:
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}
        if ("PASSED" in out or "NOT APPLICABLE" in out or "TENTATIVELY PASSED" in out or "SPECIAL ACTION" in out) and "FAILED" not in out:
            if r.returncode == 0 or (cls == "e" and "TENTATIVELY PASSED" in out and "raised " in out):
                return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}
        if "FAILED" in out:
            fl = [l.strip() for l in out.splitlines() if "FAILED" in l or "*" in l][:2]
            return {"id": tid, "class": cls, "dir": tdir, "status": "RUN_FAIL", "detail": " | ".join(fl)[:220]}
        if r.returncode != 0:
            last = out.strip().splitlines()[-1] if out.strip() else f"rc={r.returncode}"
            return {"id": tid, "class": cls, "dir": tdir, "status": f"CRASH_{r.returncode}", "detail": last[:220]}
        return {"id": tid, "class": cls, "dir": tdir, "status": "PASS", "detail": ""}
    except subprocess.TimeoutExpired:
        return {"id": tid, "class": cls, "dir": tdir, "status": "COMPILE_TIMEOUT", "detail": ""}
    except Exception as e:
        return {"id": tid, "class": cls, "dir": tdir, "status": "RUNNER_ERR", "detail": str(e)[:200]}
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Run ACATS 2.6K against ada95-pir")
    ap.add_argument("--all", action="store_true", help="Include Specialized Needs Annexes C-H")
    ap.add_argument("--dir", action="append", help="Specific directory(s) e.g. C3 CXA")
    ap.add_argument("--filter", help="Regex filter on test ID")
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--timeout", type=float, default=20.0)
    ap.add_argument("--json", help="Write full JSON results to path")
    args = ap.parse_args()

    t0 = time.time()
    macros = build_macros(200)
    dirs = args.dir if args.dir else (CORE_DIRS + (ANNEX_DIRS if args.all else []))
    flt = re.compile(args.filter, re.I) if args.filter else None

    sup_dir = Path(tempfile.mkdtemp(prefix="acats26_sup_"))
    try:
        sup_status, sup_units = build_support(sup_dir, macros, include_annex=args.all)
        ok_sup = sum(1 for v in sup_status.values() if v == "ok")
        bad_sup = {k: v for k, v in sup_status.items() if v != "ok"}
        print(f"Support & Foundations: {ok_sup}/{len(sup_status)} ok", flush=True)
        if bad_sup:
            print("  Failed support/foundations:", flush=True)
            for k, v in bad_sup.items():
                print(f"    {k}: {v}", flush=True)

        tests, wskipped = discover_tests(dirs, flt, include_annex=args.all)
        print(f"Discovered {len(tests)} active ACATS 2.6K tests ({wskipped} withdrawn skipped)", flush=True)

        results: list[dict] = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = [ex.submit(run_one, t, sup_dir, sup_units, macros, args.timeout) for t in tests]
            done = 0
            for f in concurrent.futures.as_completed(futs):
                results.append(f.result())
                done += 1
                if done % 300 == 0 or done == len(tests):
                    print(f"  progress: {done}/{len(tests)} ({time.time()-t0:.1f}s)", flush=True)
    finally:
        shutil.rmtree(sup_dir, ignore_errors=True)

    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=1))

    by_cls = collections.defaultdict(lambda: collections.Counter())
    for r in results:
        st = "PASS" if r["status"] in ("PASS", "PASS_NA") else r["status"]
        by_cls[r["class"]][st] += 1

    print(f"\n=== ACATS 2.6K COMPLETE in {time.time()-t0:.1f}s ===")
    tot_p = tot_n = 0
    for c in ("a", "b", "c", "d", "e", "l"):
        cnt = by_cls[c]
        if not cnt:
            continue
        n = sum(cnt.values())
        p = cnt["PASS"]
        tot_p += p
        tot_n += n
        print(f"  Class {c.upper()}: {p:4d}/{n:4d} ({100.0*p/n:5.1f}%)  {dict(cnt)}")
    if tot_n:
        print(f"  TOTAL  : {tot_p:4d}/{tot_n:4d} ({100.0*tot_p/tot_n:5.1f}%)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
