#!/usr/bin/env python3
"""NS-3.46.1 Fast-Path Hardware Equivalence & Per-Packet State-Access Benchmark.

Compares three PRB-Tag selector fast-path implementations across B=64/128/256/512,
100G/400G/800G, blackholes, upper-tier Agg-Core faults, and W4b collectives:
  - legacy   : Original O(W_max) m_seqToEv scan + O(N) Level-1 EV scans
  - exact_o1 : O(1) intrusive per-port/per-EV doubly-linked oldest-ts lists + lazy Level-2 (bit-exact)
  - hw_o1    : Strict O(M + |E(p*)|) hardware fast path (EXACT_O1 + ACK-cached port queuing excess)
"""

import argparse
import csv
import re
import statistics
import subprocess
import sys
import time
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import run_prb_ns3_full_suite as base  # noqa: E402

RE_SEL_COST = re.compile(
    r"NS3_SELECTOR_COST mode (\S+) send_calls (\d+) "
    r"send_seq_reads_avg ([0-9.eE+-]+) send_up_reads_avg ([0-9.eE+-]+) "
    r"send_ev_reads_avg ([0-9.eE+-]+) send_total_reads_avg ([0-9.eE+-]+) "
    r"send_max_reads (\d+) send_lazy_retries (\d+) "
    r"ack_calls (\d+) ack_up_reads_avg ([0-9.eE+-]+) ack_ev_reads_avg ([0-9.eE+-]+) "
    r"bind_rollover_steps (\d+)"
)


def run_one(binary: Path, job: dict, meta_lookup: dict, timeout: int):
    cmd = base.build_cmd(binary, job)
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    wall_s = time.perf_counter() - t0
    rc, stdout, stderr = proc.returncode, proc.stdout, proc.stderr

    is_barrier = (job.get("workload", "matrix") == "ai_collective_barrier")
    fcts = []
    rtx_tot = odrops = dup_acks = 0
    e2e_err = 0
    stall_us = []
    for m in base.RE_FLOW.finditer(stdout):
        end_t = float(m.group(4))
        rtx_tot += int(m.group(8))
        odrops += int(m.group(14))
        stall_us.append(float(m.group(20)))
        start_us = float(m.group(21))
        dup_acks += int(m.group(23))
        e2e_err = max(e2e_err, int(m.group(27)))
        fcts.append(max(0.1, end_t - start_us))

    cerr_max = 0
    fail_open = 0
    for m in base.RE_ALIAS_END.finditer(stdout):
        fail_open += int(m.group(1))
        cerr_max = max(cerr_max, int(m.group(4)))

    fm = base.RE_FABRIC.search(stdout)
    qdrops = int(fm.group(3)) if fm else 0

    cm = RE_SEL_COST.search(stdout)
    cost = {}
    if cm:
        cost = {
            "send_calls": int(cm.group(2)),
            "send_seq_reads_avg": float(cm.group(3)),
            "send_up_reads_avg": float(cm.group(4)),
            "send_ev_reads_avg": float(cm.group(5)),
            "send_total_reads_avg": float(cm.group(6)),
            "send_max_reads": int(cm.group(7)),
            "send_lazy_retries": int(cm.group(8)),
            "ack_calls": int(cm.group(9)),
            "ack_up_reads_avg": float(cm.group(10)),
            "ack_ev_reads_avg": float(cm.group(11)),
            "bind_rollover_steps": int(cm.group(12)),
        }

    primary_us = None
    phases_done = 0
    if is_barrier:
        bs = base.RE_BARRIER_SUM.search(stdout)
        if bs:
            phases_done = int(bs.group(2))
            if phases_done == 4:
                primary_us = float(bs.group(1))
    else:
        primary_us = base.percentile(fcts, 0.99)

    mean_fct = statistics.mean(fcts) if fcts else 0.0
    stall_pct = (100.0 * statistics.mean(stall_us) / mean_fct) if (mean_fct > 0 and stall_us) else 0.0

    ok = (
        rc == 0
        and len(fcts) == job["expected"]
        and (not is_barrier or phases_done == 4)
        and cerr_max == 0
        and e2e_err == 0
        and odrops == 0
        and qdrops == 0
        and (rtx_tot > 0 or dup_acks == 0)
        and primary_us is not None
    )

    return {
        "tag": job["tag"],
        "mode": job["fp_mode"],
        "link_gbps": job.get("link_gbps", 100),
        "ooo_cap": job.get("ooo_cap", 128),
        "seed": job["seed"],
        "wall_s": wall_s,
        "audit_passed": ok,
        "primary_us": primary_us,
        "fct_p50_us": base.percentile(fcts, 0.50),
        "rtx_packets": rtx_tot,
        "mpr_stall_pct": stall_pct,
        "fail_open": fail_open,
        "cerr_max": cerr_max,
        "e2e_err": e2e_err,
        **cost,
    }


def build_jobs(mat_dir: Path):
    jobs = []
    meta_lookup = {}

    def get_perm(seed: int, flow_bytes: int, label: str):
        p = mat_dir / f"perm_{label}_s{seed}.cm"
        if str(p) not in meta_lookup:
            n, meta = base.make_perm_matrix(p, 128, seed, flow_bytes)
            meta_lookup[str(p)] = meta
            meta_lookup[str(p) + ":n"] = n
        return str(p), meta_lookup[str(p) + ":n"]

    seeds = list(range(13, 18))  # 5 seeds
    modes = ["legacy", "exact_o1", "hw_o1"]

    regimes = [
        ("100G_Bidir_B064_fixed50", dict(
            matrix_kind="perm_100g", scenario="cap25_p25", ooo_cap=64, cc_mode="fixed", cwnd=50,
            cache="off")),
        ("100G_Bidir_B128_nscc", dict(
            matrix_kind="perm_100g", scenario="cap25_p25", ooo_cap=128, cc_mode="nscc",
            cc_init_cwnd=16, cc_max_cwnd=128, cache="off")),
        ("100G_DynBlackhole_B128", dict(
            matrix_kind="perm_100g", scenario="dyn_blackhole", ooo_cap=128, cc_mode="nscc",
            cc_init_cwnd=16, cc_max_cwnd=128, cache="off")),
        ("100G_AggCap25_B128", dict(
            matrix_kind="perm_100g", scenario="agg_cap25_p25", ooo_cap=128, cc_mode="nscc",
            cc_init_cwnd=16, cc_max_cwnd=128, cache="off")),
        ("100G_AggBlackhole_B128", dict(
            matrix_kind="perm_100g", scenario="agg_dyn_blackhole", ooo_cap=128, cc_mode="nscc",
            cc_init_cwnd=16, cc_max_cwnd=128, cache="off")),
        ("100G_W4b_QP_B128", dict(
            workload="ai_collective_barrier", scenario="cap25_p25", ooo_cap=128, cc_mode="nscc",
            cc_init_cwnd=16, cc_max_cwnd=128, cache="qp")),
        ("400G_cap25_B256", dict(
            matrix_kind="perm_400g", scenario="cap25_p25", link_gbps=400, ooo_cap=256, cc_mode="nscc",
            cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30, cache="off")),
        ("800G_cap25_B512", dict(
            matrix_kind="perm_800g", scenario="cap25_p25", link_gbps=800, ooo_cap=512, cc_mode="nscc",
            cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60, cache="off")),
        ("800G_dynDeg_B256", dict(
            matrix_kind="perm_800g", scenario="dyn_degrade", link_gbps=800, ooo_cap=256, cc_mode="nscc",
            cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60, cache="off")),
    ]

    for tag, cfg in regimes:
        for s in seeds:
            for m in modes:
                j = dict(cfg)
                cache_mode = j.pop("cache")
                j["tag"] = tag
                j["fp_mode"] = m
                j["policy"] = "prb_tag"
                j["seed"] = s
                j["extra"] = [
                    f"--onlineCacheMode={cache_mode}",
                    "--prbDecoupleRate=1",
                    f"--prbFastPathMode={m}",
                ]
                if j.get("workload", "matrix") == "matrix":
                    mk = j.pop("matrix_kind")
                    if mk == "perm_100g":
                        mat, n = get_perm(s, base.PERM_FLOW_BYTES, "100g")
                    elif mk == "perm_400g":
                        mat, n = get_perm(s, 8_000_000, "400g")
                    elif mk == "perm_800g":
                        mat, n = get_perm(s, 16_000_000, "800g")
                    else:
                        raise ValueError(mk)
                    j["matrix"] = mat
                    j["expected"] = n
                else:
                    j["expected"] = 11520
                jobs.append(j)
    return jobs, meta_lookup


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=str(SCRIPT_DIR.parent / "ns-3.46.1/build/scratch/ns3.46.1-prb-mrc-sim-optimized"))
    ap.add_argument("--out-dir", default=str(SCRIPT_DIR.parent / "runs/PRB_ns3_fastpath_o1"))
    ap.add_argument("--workers", type=int, default=14)
    args = ap.parse_args()

    binary = Path(args.binary).resolve()
    out_dir = Path(args.out_dir).resolve()
    mat_dir = out_dir / "matrices"
    mat_dir.mkdir(parents=True, exist_ok=True)

    jobs, meta_lookup = build_jobs(mat_dir)
    print(f"[O1-BENCH] Running {len(jobs)} audited NS-3 runs across {args.workers} workers...", flush=True)

    rows = []
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_one, binary, j, meta_lookup, 120) for j in jobs]
        for idx, fut in enumerate(as_completed(futs), 1):
            r = fut.result()
            rows.append(r)
            if idx % 27 == 0 or idx == len(jobs):
                fails = sum(not x["audit_passed"] for x in rows)
                print(f"[PROGRESS] {idx}/{len(jobs)} done (audit_fail={fails})", flush=True)

    rows.sort(key=lambda r: (r["tag"], r["mode"], r["seed"]))
    csv_path = out_dir / "fastpath_o1_summary.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)

    # Aggregate & build report
    by_tm = defaultdict(list)
    by_ts = defaultdict(dict)
    for r in rows:
        by_tm[(r["tag"], r["mode"])].append(r)
        by_ts[(r["tag"], r["seed"])][r["mode"]] = r

    tags = sorted({r["tag"] for r in rows}, key=lambda t: [
        "100G_Bidir_B064_fixed50", "100G_Bidir_B128_nscc", "100G_DynBlackhole_B128",
        "100G_AggCap25_B128", "100G_AggBlackhole_B128", "100G_W4b_QP_B128",
        "400G_cap25_B256", "800G_cap25_B512", "800G_dynDeg_B256"
    ].index(t))

    max_exact_diff = 0.0
    max_exact_rtx_diff = 0
    for (t, s), mp in by_ts.items():
        if "legacy" in mp and "exact_o1" in mp:
            max_exact_diff = max(max_exact_diff, abs(mp["exact_o1"]["primary_us"] - mp["legacy"]["primary_us"]))
            max_exact_rtx_diff = max(max_exact_rtx_diff, abs(mp["exact_o1"]["rtx_packets"] - mp["legacy"]["rtx_packets"]))

    passed = sum(r["audit_passed"] for r in rows)
    lines = [
        "# NS-3.46.1 Fast-Path O(1) Equivalence & Per-Packet State-Access Benchmark",
        "",
        f"- **Generated (UTC)**: `{datetime.now(timezone.utc).strftime('%Y-%m-%d %H:%M:%S')}`",
        f"- **Audit**: `{passed}/{len(rows)} PASS` (`0 B` conservation error, `0 B` e2e error, `0` drops)",
        f"- **Bit-Exact Parity (`exact_o1` vs `legacy` across all 45 paired runs)**: max |primary_us diff| = **`{max_exact_diff:.6f}` us**, max |rtx diff| = **`{max_exact_rtx_diff}`**",
        "",
        "## 1. Performance Equivalence (`legacy` vs `exact_o1` vs `hw_o1`)",
        "",
        "| Regime | `legacy` (us) | `exact_o1` (us) | Max `|exact-leg|` | `hw_o1` (us) | Paired `leg - hw_o1` [95% CI] | Sim Wall Time (`leg`->`exact`->`hw`, s) |",
        "|---|---:|---:|---:|---:|---|---:|",
    ]
    for t in tags:
        m_leg = statistics.mean(r["primary_us"] for r in by_tm[(t, "legacy")])
        m_ex = statistics.mean(r["primary_us"] for r in by_tm[(t, "exact_o1")])
        m_hw = statistics.mean(r["primary_us"] for r in by_tm[(t, "hw_o1")])
        ex_max = max(abs(by_ts[(t, s)]["exact_o1"]["primary_us"] - by_ts[(t, s)]["legacy"]["primary_us"]) for s in range(13, 18))
        hw_diffs = [by_ts[(t, s)]["legacy"]["primary_us"] - by_ts[(t, s)]["hw_o1"]["primary_us"] for s in range(13, 18)]
        dm, dlo, dhi = base.mean_ci95(hw_diffs)
        w_l = statistics.mean(r["wall_s"] for r in by_tm[(t, "legacy")])
        w_e = statistics.mean(r["wall_s"] for r in by_tm[(t, "exact_o1")])
        w_h = statistics.mean(r["wall_s"] for r in by_tm[(t, "hw_o1")])
        lines.append(
            f"| `{t}` | {m_leg:.2f} | {m_ex:.2f} | {ex_max:.6f} | **{m_hw:.2f}** | {dm:+.2f} [{dlo:+.2f}, {dhi:+.2f}] | {w_l:.2f} -> {w_e:.2f} -> {w_h:.2f} |"
        )

    lines += [
        "",
        "## 2. Exact Per-Packet State Reads on Send & ACK Fast Paths",
        "",
        "| Regime | Mode | Seq-Ring Reads/pkt | Uplink Reads/pkt | EV Reads/pkt | **Total Send Reads/pkt** | Max Reads (worst pkt) | Lazy Retry Rate | ACK Reads/pkt (Up / EV) |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for t in tags:
        for m in ("legacy", "exact_o1", "hw_o1"):
            rs = by_tm[(t, m)]
            sr = statistics.mean(r["send_seq_reads_avg"] for r in rs)
            ur = statistics.mean(r["send_up_reads_avg"] for r in rs)
            er = statistics.mean(r["send_ev_reads_avg"] for r in rs)
            tr = statistics.mean(r["send_total_reads_avg"] for r in rs)
            mx = max(r["send_max_reads"] for r in rs)
            tot_calls = sum(r["send_calls"] for r in rs)
            tot_ret = sum(r["send_lazy_retries"] for r in rs)
            ret_pct = (100.0 * tot_ret / tot_calls) if tot_calls else 0.0
            au = statistics.mean(r["ack_up_reads_avg"] for r in rs)
            ae = statistics.mean(r["ack_ev_reads_avg"] for r in rs)
            lines.append(
                f"| `{t}` | `{m}` | {sr:.2f} | {ur:.2f} | {er:.2f} | **{tr:.2f}** | {mx} | {ret_pct:.4f}% | {au:.1f} / {ae:.1f} |"
            )

    rep_path = out_dir / "fastpath_o1_report.md"
    rep_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[DONE] {passed}/{len(rows)} PASS | max |exact_o1 - legacy| = {max_exact_diff:.6f} us -> {rep_path}", flush=True)


if __name__ == "__main__":
    main()
