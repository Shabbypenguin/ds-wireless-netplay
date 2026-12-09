#!/usr/bin/env python3
"""Compare P1 and P2 netplay diagnostic logs aligned by ds_step.

Streams large stderr logs line-by-line and answers:
  - Which ds_step first diverged (desync check / rbdbgblk / rnglog / swaplog / rbdbgin).
  - For --addr 0x..., the first ds_step where that address's block or wrtrace value differs.
  - For wrtrace logs, the first diverging write (addr, val) with frame, ~step, fn, lr.

Usage:
  python tools/desync_diff.py p1.err p2.err
  python tools/desync_diff.py p1.err p2.err --addr 0x0212e230
  python tools/desync_diff.py p1.err p2.err --wrtrace --addr 0x0212e230 --context 5
"""
from __future__ import annotations

import argparse
import bisect
import re
import sys
from pathlib import Path

RE_FRAME_STEP = re.compile(r"net:\s+frame\s+(\d+):.*\bstep\s+(\d+)\b")
RE_DESYNC_CHK = re.compile(r"net:\s+desync check:\s+step\s+(\d+),\s+(\d+)\s+regions differ")
RE_RBDBG_FIRST = re.compile(r"net:\s+rbdbgfirst\s+step\s+(\d+)\s+seat\s+(\d+)\s+regions\s*(.*)")
RE_RBDBG_BLK = re.compile(r"net:\s+rbdbgblk\s+step\s+(\d+)\s+region\s+(\d+)\s+addr\s+0x([0-9a-fA-F]+)\s*:\s*([0-9a-fA-F]+)")
RE_RBDBG_IN = re.compile(r"net:\s+rbdbgin\s+step\s+(\d+)\s+seat\s+(\d+)\s*:\s*([0-9a-fA-F]+)")
RE_SWAPLOG = re.compile(r"net:\s+swaplog\s+step\s+(\d+)\s+(.*)")
RE_RNGLOG = re.compile(r"net:\s+rnglog\s+step\s+(\d+)\s+(.*)")
RE_WRTRACE = re.compile(
    r"wrtrace\s+frame=(\d+)\s+fn=([0-9a-fA-F]+)\s+lr=([0-9a-fA-F]+)\s+addr=([0-9a-fA-F]+)\s+val=([0-9a-fA-F]+)(?:\s+sz=(\d+))?"
)


def parse_addr(s: str | None) -> int | None:
    if not s:
        return None
    return int(s, 16)


def estimate_step(anchors: list[tuple[int, int]], frame: int) -> int | None:
    if not anchors:
        return None
    idx = bisect.bisect_right(anchors, (frame, 1 << 60)) - 1
    if idx < 0:
        f0, s0 = anchors[0]
        return max(0, s0 - (f0 - frame))
    f0, s0 = anchors[idx]
    return s0 + (frame - f0)


def parse_log(path: Path, target_addr: int | None, parse_wrtrace: bool) -> dict:
    anchors: list[tuple[int, int]] = []
    desync_checks: dict[int, int] = {}
    rbdbg_first: tuple[int, str] | None = None
    rbdbg_blk: dict[tuple[int, int], tuple[int, str]] = {}
    rbdbg_in: dict[tuple[int, int], str] = {}
    swaplog: dict[int, str] = {}
    rnglog: dict[int, str] = {}
    wrtraces: list[tuple[int, int, int, int, int, int]] = []

    target_blk = (target_addr & ~0xFF) if target_addr is not None else None
    target_word = (target_addr & ~3) if target_addr is not None else None

    with path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("wrtrace "):
                if not parse_wrtrace:
                    continue
                m = RE_WRTRACE.match(line)
                if not m:
                    continue
                addr = int(m.group(4), 16)
                if target_word is not None and (addr & ~3) != target_word and addr != target_addr:
                    continue
                frame = int(m.group(1))
                fn = int(m.group(2), 16)
                lr = int(m.group(3), 16)
                val = int(m.group(5), 16)
                sz = int(m.group(6)) if m.group(6) else 4
                wrtraces.append((frame, fn, lr, addr, val, sz))
                continue

            if "net:" not in line:
                continue

            if m := RE_FRAME_STEP.search(line):
                anchors.append((int(m.group(1)), int(m.group(2))))
            elif m := RE_DESYNC_CHK.search(line):
                step, diff = int(m.group(1)), int(m.group(2))
                if diff > 0:
                    desync_checks.setdefault(step, diff)
            elif m := RE_RBDBG_FIRST.search(line):
                if rbdbg_first is None:
                    rbdbg_first = (int(m.group(1)), m.group(3).strip())
            elif m := RE_RBDBG_BLK.search(line):
                step = int(m.group(1))
                region = int(m.group(2))
                addr = int(m.group(3), 16)
                if target_blk is not None and addr != target_blk:
                    continue
                rbdbg_blk.setdefault((step, addr), (region, m.group(4).lower()))
            elif m := RE_RBDBG_IN.search(line):
                rbdbg_in[(int(m.group(1)), int(m.group(2)))] = m.group(3).lower()
            elif m := RE_SWAPLOG.search(line):
                swaplog[int(m.group(1))] = m.group(2).strip()
            elif m := RE_RNGLOG.search(line):
                rnglog[int(m.group(1))] = m.group(2).strip()

    anchors.sort()
    return {
        "anchors": anchors,
        "desync_checks": desync_checks,
        "rbdbg_first": rbdbg_first,
        "rbdbg_blk": rbdbg_blk,
        "rbdbg_in": rbdbg_in,
        "swaplog": swaplog,
        "rnglog": rnglog,
        "wrtraces": wrtraces,
    }


def first_dict_diff(d1: dict, d2: dict) -> tuple[int | tuple, object, object] | None:
    for k in sorted(set(d1.keys()) & set(d2.keys())):
        if d1[k] != d2[k]:
            return k, d1[k], d2[k]
    return None


def report_rbdbg(p1: dict, p2: dict, target_addr: int | None, limit: int) -> None:
    print("=== Step-aligned summary (ds_step) ===")
    if p1["desync_checks"]:
        s1 = min(p1["desync_checks"])
        print(f"P1 first desync check: step {s1} ({p1['desync_checks'][s1]} regions)")
    else:
        print("P1 first desync check: none")
    if p2["desync_checks"]:
        s2 = min(p2["desync_checks"])
        print(f"P2 first desync check: step {s2} ({p2['desync_checks'][s2]} regions)")
    else:
        print("P2 first desync check: none")

    if p1["rbdbg_first"] or p2["rbdbg_first"]:
        print(f"rbdbgfirst: P1={p1['rbdbg_first']} P2={p2['rbdbg_first']}")

    if d := first_dict_diff(p1["rbdbg_in"], p2["rbdbg_in"]):
        (step, seat), v1, v2 = d
        print(f"FIRST rbdbgin diff: step {step} seat {seat}\n  P1: {v1}\n  P2: {v2}")
    elif p1["rbdbg_in"] and p2["rbdbg_in"]:
        print("rbdbgin: all shared steps match")

    if d := first_dict_diff(p1["swaplog"], p2["swaplog"]):
        step, v1, v2 = d
        print(f"FIRST swaplog diff: step {step}\n  P1: {v1}\n  P2: {v2}")

    if d := first_dict_diff(p1["rnglog"], p2["rnglog"]):
        step, v1, v2 = d
        print(f"FIRST rnglog diff: step {step}\n  P1: {v1}\n  P2: {v2}")

    shared_blk_keys = sorted(set(p1["rbdbg_blk"].keys()) & set(p2["rbdbg_blk"].keys()))
    diffs = []
    for k in shared_blk_keys:
        r1, h1 = p1["rbdbg_blk"][k]
        _, h2 = p2["rbdbg_blk"][k]
        if h1 != h2:
            diffs.append((k[0], r1, k[1], h1, h2))
    if diffs:
        first_step = diffs[0][0]
        label = f" for block 0x{target_addr & ~0xFF:08x}" if target_addr is not None else ""
        print(f"FIRST rbdbgblk diff{label}: step {first_step} ({len(diffs)} total differing step/block pairs)")
        print("  NOTE: rbdbgblk dumps LIVE RAM at compare_hashes time (>=30 steps after the labeled step),")
        print("        so these bytes reflect downstream state, not the exact first differing byte at that step.")
        for step, region, addr, h1, h2 in diffs[:limit]:
            print(f"  step {step} region {region} addr 0x{addr:08x}:")
            print(f"    P1: {h1}")
            print(f"    P2: {h2}")
    else:
        print("rbdbgblk: no differing shared blocks found")


def report_wrtrace(p1: dict, p2: dict, context: int) -> None:
    w1, w2 = p1["wrtraces"], p2["wrtraces"]
    print(f"\n=== WRTRACE diff (P1={len(w1)} events, P2={len(w2)} events) ===")
    if not w1 or not w2:
        print("Need wrtrace events in both logs to compare.")
        return

    n = min(len(w1), len(w2))
    diff_idx = None
    for i in range(n):
        if w1[i][3] != w2[i][3] or w1[i][4] != w2[i][4]:
            diff_idx = i
            break

    if diff_idx is None:
        if len(w1) == len(w2):
            print(f"All {n} wrtrace (addr, val) events match.")
        else:
            print(f"First {n} wrtrace (addr, val) events match; lengths differ (P1={len(w1)}, P2={len(w2)}).")
        return

    start = max(0, diff_idx - context)
    for i in range(start, diff_idx):
        f1, fn1, lr1, a1, v1, sz1 = w1[i]
        s1 = estimate_step(p1["anchors"], f1)
        print(f"  [match #{i}] frame={f1} (~step {s1}) fn={fn1:08x} lr={lr1:08x} addr={a1:08x} val={v1:08x} sz={sz1}")

    f1, fn1, lr1, a1, v1, sz1 = w1[diff_idx]
    f2, fn2, lr2, a2, v2, sz2 = w2[diff_idx]
    s1 = estimate_step(p1["anchors"], f1)
    s2 = estimate_step(p2["anchors"], f2)
    print(f"FIRST wrtrace diff at event #{diff_idx}:")
    print(f"  P1: frame={f1} (~step {s1}) fn={fn1:08x} lr={lr1:08x} addr={a1:08x} val={v1:08x} sz={sz1}")
    print(f"  P2: frame={f2} (~step {s2}) fn={fn2:08x} lr={lr2:08x} addr={a2:08x} val={v2:08x} sz={sz2}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare P1 and P2 netplay diagnostic logs aligned by ds_step.")
    ap.add_argument("p1", type=Path, help="P1 stderr log")
    ap.add_argument("p2", type=Path, help="P2 stderr log")
    ap.add_argument("--addr", help="Hex address to filter (e.g. 0x0212e230)")
    ap.add_argument("--wrtrace", action="store_true", help="Parse and diff wrtrace lines")
    ap.add_argument("--limit", type=int, default=8, help="Max differing rbdbgblk entries to print (default: 8)")
    ap.add_argument("--context", type=int, default=3, help="Matching wrtrace events to show before first diff")
    args = ap.parse_args()

    target_addr = parse_addr(args.addr)
    p1 = parse_log(args.p1, target_addr, args.wrtrace)
    p2 = parse_log(args.p2, target_addr, args.wrtrace)

    report_rbdbg(p1, p2, target_addr, args.limit)
    if args.wrtrace:
        report_wrtrace(p1, p2, args.context)
    return 0


if __name__ == "__main__":
    sys.exit(main())
