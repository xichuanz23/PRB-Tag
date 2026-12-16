#!/usr/bin/env python3
"""Targeted 3-Scenario Audited NS-3.46.1 Comparison:
Rondo Sec. 4.2.2 MTU gap-filling + probe-ACK arrival-rate probing (rondo_mtu)
vs. 64B periodic probe adaptation (rondo_64b) vs. PRB-Tag (prb_tag).

Scenarios (10 stratified seeds each, 90 runs total):
  1. E1_M2_B256_nscc: 100G 1/4 bidirectional 25G degradation, B=256, NSCC
  2. E3_S5_degrade_B128_nscc: 100G runtime 100->25G degradation, B=128, NSCC
  3. E3_PropH_B128_nscc: 100G +15 us static propagation skew, B=128, NSCC
"""

import argparse
import csv
import math
import re
import shlex
import statistics
import subprocess
import sys
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import run_prb_ns3_full_suite as base  # noqa: E402

RE_PORT_STATS = re.compile(
    r"NS3_PORT_STATS slow_ports (\d+) slow_tx_bytes (\d+) slow_util_pct ([0-9.eE+-]+) "
    r"slow_q_mean ([0-9.eE+-]+) slow_q_p50 ([0-9.eE+-]+) slow_q_p99 ([0-9.eE+-]+) "
    r"fast_ports (\d+) fast_tx_bytes (\d+) fast_util_pct ([0-9.eE+-]+) "
    r"fast_q_mean ([0-9.eE+-]+) fast_q_p50 ([0-9.eE+-]+) fast_q_p99 ([0-9.eE+-]+)"
)
RE_RONDO_PROBE = re.compile(
    r"NS3_RONDO_PROBE mode (\S+) probe_pkts (\d+) probe_bytes (\d+) "
    r"probe_mb ([0-9.eE+-]+) probe_pct_of_data ([0-9.eE+-]+) switch_probe_drops (\d+)"
)
RE_ALIAS_CERR = re.compile(r"conservation_error_bytes (\d+)")

TCRIT = {4: 2.776445, 9: 2.262157}

CONFIGS = {
    "prb_tag": ("prb_tag", ["--onlineCacheMode=off", "--prbDecoupleRate=1", "--prbFastPathMode=hw_o1"]),
    "rondo_64b": ("rondo", ["--rondoProbeMode=periodic_64b"]),
    "rondo_mtu": ("rondo", ["--rondoProbeMode=mtu_rate", "--rondoProbeQMax=4"]),
}


def ci95(vals):
    n = len(vals)
    m = sum(vals) / n
    if n < 2:
        return m, 0.0
    sd = math.sqrt(sum((x - m) ** 2 for x in vals) / (n - 1))
    return m, TCRIT.get(n - 1, 1.96) * sd / math.sqrt(n)


def run_one(binary: Path, job: dict, meta_lookup: dict, log_dir: Path, timeout: int):
    cmd = base.build_cmd(binary, job) + list(job.get("extra_args", []))
    repro_cmd = " ".join(shlex.quote(x) for x in cmd)
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        rc, stdout, stderr = proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        rc = 124
        stdout = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        stderr = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")

    fcts, stall_us_list = [], []
    min_start_us = None
    max_end_us = 0.0
    total_delivered_bytes = 0
    odrops = new_tot = rtx_tot = dup_acks_tot = e2e_deliv_err_max = 0

    for m in base.RE_FLOW.finditer(stdout):
        end_t = float(m.group(4))
        new_tot += int(m.group(7))
        rtx_tot += int(m.group(8))
        odrops += int(m.group(14))
        stall_us_list.append(float(m.group(20)))
        start_us = float(m.group(21))
        dup_acks_tot += int(m.group(23))
        total_delivered_bytes += int(m.group(26))
        e2e_deliv_err_max = max(e2e_deliv_err_max, int(m.group(27)))
        if min_start_us is None or start_us < min_start_us:
            min_start_us = start_us
        if end_t > max_end_us:
            max_end_us = end_t
        fcts.append(max(0.1, end_t - start_us))

    cerr_max = 0
    for m in RE_ALIAS_CERR.finditer(stdout):
        cerr_max = max(cerr_max, int(m.group(1)))

    fm = base.RE_FABRIC.search(stdout)
    ecn_m = int(fm.group(1)) if fm else 0
    trim_m = int(fm.group(2)) if fm else 0
    qdrop_m = int(fm.group(3)) if fm else 0
    bh_m = int(fm.group(4)) if fm else 0

    pm = RE_PORT_STATS.search(stdout)
    port_stats = {
        "slow_util_pct": float(pm.group(3)) if pm else 0.0,
        "slow_q_mean": float(pm.group(4)) if pm else 0.0,
        "slow_q_p99": float(pm.group(6)) if pm else 0.0,
        "fast_util_pct": float(pm.group(9)) if pm else 0.0,
        "fast_q_mean": float(pm.group(10)) if pm else 0.0,
        "fast_q_p99": float(pm.group(12)) if pm else 0.0,
    }

    rm = RE_RONDO_PROBE.search(stdout)
    probe_stats = {
        "probe_mode": rm.group(1) if rm else "",
        "probe_pkts": int(rm.group(2)) if rm else 0,
        "probe_bytes": int(rm.group(3)) if rm else 0,
        "probe_mb": float(rm.group(4)) if rm else 0.0,
        "probe_pct_of_data": float(rm.group(5)) if rm else 0.0,
        "switch_probe_drops": int(rm.group(6)) if rm else 0,
    }

    mean_fct = statistics.mean(fcts) if fcts else 0.0
    mean_stall_us = statistics.mean(stall_us_list) if stall_us_list else 0.0
    stall_pct = (100.0 * mean_stall_us / mean_fct) if mean_fct > 0 else 0.0

    reasons = []
    if rc != 0:
        reasons.append(f"exit_code={rc}")
    if len(fcts) != job["expected"]:
        reasons.append(f"incomplete({len(fcts)}/{job['expected']})")
    if cerr_max != 0:
        reasons.append(f"selector_cerr={cerr_max}")
    if e2e_deliv_err_max != 0:
        reasons.append(f"e2e_delivery_err={e2e_deliv_err_max}")
    if odrops != 0:
        reasons.append(f"mrc_ooo_drops={odrops}")
    if qdrop_m != 0:
        reasons.append(f"queue_drops={qdrop_m}")
    if rtx_tot == 0 and dup_acks_tot != 0:
        reasons.append(f"zero_rtx_dup_acks={dup_acks_tot}")
    exp_pm = job.get("expected_probe_mode", "")
    if exp_pm and probe_stats["probe_mode"] != exp_pm:
        reasons.append(f"probe_mode_mismatch({probe_stats['probe_mode']}!={exp_pm})")

    passed = (len(reasons) == 0)
    if not passed:
        fname = base._safe_name(f"{job['tag']}_{job['config']}_s{job['seed']}.log")
        (log_dir / fname).write_text(f"# CMD: {repro_cmd}\n# FAIL: {'; '.join(reasons)}\n{stderr}\n{stdout[-4000:]}\n", encoding="utf-8")

    return {
        "tag": job["tag"],
        "config": job["config"],
        "policy": job["policy"],
        "scenario": job["scenario"],
        "ooo_cap": job["ooo_cap"],
        "seed": job["seed"],
        "exit_code": rc,
        "completed": len(fcts),
        "expected": job["expected"],
        "fct_p50_us": base.percentile(fcts, 0.50),
        "fct_p99_us": base.percentile(fcts, 0.99),
        "mpr_stall_pct": stall_pct,
        "rtx_packets": rtx_tot,
        "dup_acks": dup_acks_tot,
        "ooo_buf_drops": odrops,
        "conservation_error_max": cerr_max,
        "e2e_delivery_error_max": e2e_deliv_err_max,
        "ecn_marked": ecn_m,
        "trimmed": trim_m,
        "queue_drops": qdrop_m,
        "blackhole_drops": bh_m,
        **port_stats,
        **probe_stats,
        "audit_passed": passed,
        "audit_fail_reason": "; ".join(reasons),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workers", type=int, default=12)
    ap.add_argument("--timeout", type=int, default=180)
    args = ap.parse_args()

    repo = SCRIPT_DIR.parent
    binary = repo / "ns-3.46.1/build/scratch/ns3.46.1-prb-mrc-sim-optimized"
    out_dir = repo / "runs/PRB_ns3_rondo_mtu_check"
    mat_dir = out_dir / "matrices"
    log_dir = out_dir / "fail_logs"
    out_dir.mkdir(parents=True, exist_ok=True)
    mat_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    seeds = list(range(13, 23))
    meta_lookup = {}
    perm100 = {}
    for s in seeds:
        p = mat_dir / f"perm128_3584kb_s{s}.cm"
        n, m = base.make_perm_matrix(p, 128, s, base.PERM_FLOW_BYTES)
        perm100[s] = (str(p), n)
        meta_lookup[str(p)] = m

    scenarios = [
        ("E1_M2_B256_nscc", "cap25_p25", 256),
        ("E3_S5_degrade_B128_nscc", "dyn_degrade", 128),
        ("E3_PropH_B128_nscc", "prop_hetero", 128),
    ]

    jobs = []
    for tag, sc, cap in scenarios:
        for s in seeds:
            for cfg_name, (pol, extra) in CONFIGS.items():
                jobs.append({
                    "tag": tag, "config": cfg_name, "policy": pol, "seed": s,
                    "workload": "matrix", "mrc_mode": "mrc", "scenario": sc,
                    "matrix": perm100[s][0], "expected": perm100[s][1],
                    "nodes": 128, "tiers": 3, "link_gbps": 100, "hop_latency_us": 1.0,
                    "bdp": 0, "cc_mode": "nscc", "cwnd": 50,
                    "cc_init_cwnd": 16, "cc_max_cwnd": 64,
                    "ooo_cap": cap, "queue_pkts": 200, "tor_down_q": 1000,
                    "ecn_pkts": 15, "min_rto_us": 200, "rto_cap_us": 2000,
                    "end_us": 30000, "blackhole_mode": "full", "fault_placement": "stratified",
                    "fault_jitter": True, "coll_group_size": 16,
                    "coll_a2a_bytes": 128000, "coll_ring_bytes": 64000,
                    "extra_args": list(extra),
                    "expected_probe_mode": "mtu_rate" if cfg_name == "rondo_mtu" else "periodic_64b",
                })

    print(f"Running {len(jobs)} audited Rondo MTU-vs-64B comparison jobs ({args.workers} workers)...")
    results = []
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_one, binary, j, meta_lookup, log_dir, args.timeout) for j in jobs]
        done = 0
        for fut in as_completed(futs):
            r = fut.result()
            results.append(r)
            done += 1
            if not r["audit_passed"]:
                print(f"[FAIL] {r['tag']} {r['config']} s={r['seed']}: {r['audit_fail_reason']}")
            elif done % 15 == 0 or done == len(jobs):
                print(f"  progress: {done}/{len(jobs)} passed={sum(x['audit_passed'] for x in results)}")

    results.sort(key=lambda r: (r["tag"], r["config"], r["seed"]))
    csv_path = out_dir / "rondo_mtu_check_summary.csv"
    with open(csv_path, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(results[0].keys()))
        w.writeheader()
        w.writerows(results)

    passed = sum(1 for r in results if r["audit_passed"])
    by_tc = defaultdict(lambda: defaultdict(dict))
    for r in results:
        by_tc[r["tag"]][r["config"]][r["seed"]] = r

    lines = [
        "# Rondo Sec. 4.2.2 MTU Gap-Filling Probing vs. 64B Periodic Probing Audit Report",
        "",
        f"- Generated (UTC): `{datetime.now(timezone.utc).isoformat()}`",
        f"- Audited runs: **{passed}/{len(results)} PASSED** ({len(results) - passed} failed)",
        "",
        "## 1. Per-Scenario Comparison (p99 FCT, Stall %, Queue Depth, and Probe Overhead)",
        "",
        "| Scenario | Config | N | p99 (µs) | Stall % | Slow Util / Q p99 | Fast Util | Probe MB | Probe % Data | Sw Probe Drops |",
        "|---|---|---:|---:|---:|---|---:|---:|---:|---:|",
    ]

    for tag, _, _ in scenarios:
        for cfg in ("prb_tag", "rondo_64b", "rondo_mtu"):
            rs = list(by_tc[tag][cfg].values())
            p99 = statistics.mean(x["fct_p99_us"] for x in rs)
            st = statistics.mean(x["mpr_stall_pct"] for x in rs)
            su = statistics.mean(x["slow_util_pct"] for x in rs)
            sq = statistics.mean(x["slow_q_p99"] for x in rs)
            fu = statistics.mean(x["fast_util_pct"] for x in rs)
            pmb = statistics.mean(x["probe_mb"] for x in rs)
            ppct = statistics.mean(x["probe_pct_of_data"] for x in rs)
            pdrops = statistics.mean(x["switch_probe_drops"] for x in rs)
            lines.append(
                f"| `{tag}` | `{cfg}` | {len(rs)} | **{p99:.1f}** | {st:.2f}% | {su:.1f}% / {sq:.1f} | {fu:.1f}% | {pmb:.2f} | {ppct:.2f}% | {pdrops:.0f} |"
            )

    lines += [
        "",
        "## 2. Paired Differences (95% Student-t CI; Positive = PRB-Tag Faster / Second Faster)",
        "",
    ]
    for tag, _, _ in scenarios:
        p = by_tc[tag]["prb_tag"]
        r64 = by_tc[tag]["rondo_64b"]
        rmtu = by_tc[tag]["rondo_mtu"]
        d_mtu = [rmtu[s]["fct_p99_us"] - p[s]["fct_p99_us"] for s in seeds]
        d_64 = [r64[s]["fct_p99_us"] - p[s]["fct_p99_us"] for s in seeds]
        d_diff = [r64[s]["fct_p99_us"] - rmtu[s]["fct_p99_us"] for s in seeds]
        m1, h1 = ci95(d_mtu)
        m2, h2 = ci95(d_64)
        m3, h3 = ci95(d_diff)
        rat_mtu = [rmtu[s]["fct_p99_us"] / p[s]["fct_p99_us"] for s in seeds]
        rm, rh = ci95(rat_mtu)
        lines.append(
            f"- `{tag}`: `rondo_mtu - prb_tag` = **{m1:+.1f} [{m1-h1:+.1f}, {m1+h1:+.1f}] µs** ({rm:.2f} ± {rh:.2f}x) | "
            f"`rondo_64b - prb_tag` = {m2:+.1f} [{m2-h2:+.1f}, {m2+h2:+.1f}] µs | "
            f"`rondo_64b - rondo_mtu` = {m3:+.1f} [{m3-h3:+.1f}, {m3+h3:+.1f}] µs"
        )

    rep_path = out_dir / "rondo_mtu_check_report.md"
    rep_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines))
    print(f"\nSaved: {csv_path}\nSaved: {rep_path}")
    if passed != len(results):
        sys.exit(1)


if __name__ == "__main__":
    main()
