#!/usr/bin/env python3
"""Targeted Audited NS-3.46.1 Comparison: Faithful LAPS (IEEE ToN June 2026)
& Faithful Rondo (Sec. 4.2.2 low-priority probing + per-EV baseline) vs PRB-Tag.

Compares on identical seeds against archived OLD LAPS / OLD Rondo runs from:
  - results/PRB_ns3_audited/ns3_summary.csv
  - results/PRB_ns3_online_v2/ns3_online_v2_summary.csv
  - results/PRB_ns3_mechanisms_exp123/mechanisms_exp123_summary.csv

Enforces the exact same hard audit gate (exit_code==0, 100% flow completion,
4/4 barrier phases, 0 B selector conservation err, 0 B e2e delivery err,
0 MRC OOO drops, 0 switch queue drops, rtx==0 => dup_acks==0).
"""

import argparse
import csv
import json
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
RE_ALIAS_CERR = re.compile(r"conservation_error_bytes (\d+)")

CONFIGS = {
    "prb_tag": ("prb_tag", ["--onlineCacheMode=off", "--prbDecoupleRate=1", "--prbFastPathMode=hw_o1"]),
    "prb_qp": ("prb_tag", ["--onlineCacheMode=qp", "--prbDecoupleRate=1", "--prbFastPathMode=hw_o1"]),
    "laps_new": ("laps_joint", ["--lapsBeta=0.15"]),
    "rondo_new": ("rondo", []),
}


def run_one(binary: Path, job: dict, meta_lookup: dict, log_dir: Path, timeout: int):
    cmd = base.build_cmd(binary, job)
    repro_cmd = " ".join(shlex.quote(x) for x in cmd)
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        rc, stdout, stderr = proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        rc = 124
        stdout = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        stderr = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")

    is_barrier = (job.get("workload", "matrix") == "ai_collective_barrier")
    meta = {} if is_barrier else meta_lookup[job["matrix"]]

    fcts, stall_us_list = [], []
    class_fcts = defaultdict(list)
    min_start_us = None
    max_end_us = 0.0
    total_delivered_bytes = 0
    odrops = new_tot = rtx_tot = dup_acks_tot = e2e_deliv_err_max = 0

    for m in base.RE_FLOW.finditer(stdout):
        fid = int(m.group(3))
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

        dur = max(0.1, end_t - start_us)
        fcts.append(dur)
        cls = meta[fid][2] if (not is_barrier and fid in meta) else "collective"
        class_fcts[cls].append(dur)

    cerr_max = 0
    for m in RE_ALIAS_CERR.finditer(stdout):
        cerr_max = max(cerr_max, int(m.group(1)))

    fm = base.RE_FABRIC.search(stdout)
    ecn_m = int(fm.group(1)) if fm else 0
    trim_m = int(fm.group(2)) if fm else 0
    qdrop_m = int(fm.group(3)) if fm else 0
    bh_m = int(fm.group(4)) if fm else 0

    pm = RE_PORT_STATS.search(stdout)
    port_stats = {}
    if pm:
        port_stats = {
            "slow_util_pct": float(pm.group(3)),
            "slow_q_mean": float(pm.group(4)),
            "slow_q_p50": float(pm.group(5)),
            "slow_q_p99": float(pm.group(6)),
            "fast_util_pct": float(pm.group(9)),
            "fast_q_mean": float(pm.group(10)),
            "fast_q_p50": float(pm.group(11)),
            "fast_q_p99": float(pm.group(12)),
        }

    mean_fct = statistics.mean(fcts) if fcts else 0.0
    mean_stall_us = statistics.mean(stall_us_list) if stall_us_list else 0.0
    stall_pct = (100.0 * mean_stall_us / mean_fct) if mean_fct > 0 else 0.0
    makespan_us = max(0.1, max_end_us - (min_start_us if min_start_us is not None else 0.0)) if fcts else 0.0
    agg_goodput_gbps = (total_delivered_bytes * 8.0) / (makespan_us * 1000.0) if makespan_us > 0 else 0.0

    res = {
        "tag": job["tag"],
        "config": job["config"],
        "policy": job["policy"],
        "scenario": job["scenario"],
        "workload": job.get("workload", "matrix"),
        "link_gbps": job.get("link_gbps", 100),
        "ooo_cap": job.get("ooo_cap", 128),
        "cc_mode": job.get("cc_mode", "nscc"),
        "seed": job["seed"],
        "exit_code": rc,
        "completed": len(fcts),
        "expected": job["expected"],
        "fct_p50_us": base.percentile(fcts, 0.50),
        "fct_p99_us": base.percentile(fcts, 0.99),
        "mice_p99_us": base.percentile(class_fcts.get("mice", []), 0.99),
        "eleph_p99_us": base.percentile(class_fcts.get("elephant", []), 0.99),
        "agg_goodput_gbps": agg_goodput_gbps,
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
    }

    if is_barrier:
        phases = {}
        for bm in base.RE_BARRIER_PHASE.finditer(stdout):
            phases[int(bm.group(1))] = float(bm.group(10))
        bs = base.RE_BARRIER_SUM.search(stdout)
        phases_done = int(bs.group(2)) if bs else 0
        res["barrier_phases_completed"] = phases_done
        if phases_done == 4 and all(p in phases for p in (1, 2, 3, 4)):
            res["w4b_total_cct_us"] = float(bs.group(1))
            res["primary_metric_us"] = float(bs.group(1))
        else:
            res["primary_metric_us"] = None
    else:
        res["primary_metric_us"] = res["fct_p99_us"]

    reasons = []
    if rc != 0:
        reasons.append(f"exit_code={rc}")
    if len(fcts) != job["expected"]:
        reasons.append(f"incomplete({len(fcts)}/{job['expected']})")
    if is_barrier and res.get("barrier_phases_completed", 0) != 4:
        reasons.append(f"barrier_phases={res.get('barrier_phases_completed', 0)}/4")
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
    if res["primary_metric_us"] is None:
        reasons.append("missing_primary_metric")

    res["audit_passed"] = (len(reasons) == 0)
    res["audit_fail_reason"] = "; ".join(reasons)
    if not res["audit_passed"]:
        fname = base._safe_name(f"{job['tag']}_{job['config']}_s{job['seed']}.log")
        (log_dir / fname).write_text(f"# CMD: {repro_cmd}\n# FAIL: {res['audit_fail_reason']}\n{stderr}\n{stdout[-4000:]}\n", encoding="utf-8")
    return res


def build_jobs(mat_dir: Path, quick: bool = False):
    jobs = []
    meta_lookup = {}

    s10 = list(range(13, 15)) if quick else list(range(13, 23))
    s5 = list(range(13, 15)) if quick else list(range(13, 18))

    perm100, incast100, mixed1024, perm400, perm800 = {}, {}, {}, {}, {}
    for s in s10:
        p = mat_dir / f"perm128_3584kb_s{s}.cm"
        n, m = base.make_perm_matrix(p, 128, s, base.PERM_FLOW_BYTES)
        perm100[s] = (str(p), n); meta_lookup[str(p)] = m

        p2 = mat_dir / f"incast128_8to1_s{s}.cm"
        n2, m2 = base.make_incast_8to1(p2, s)
        incast100[s] = (str(p2), n2); meta_lookup[str(p2)] = m2

    for s in s5:
        pm = mat_dir / f"mixed1024_poisson_s{s}.cm"
        nm, mm = base.make_mixed_poisson_1024(pm, s)
        mixed1024[s] = (str(pm), nm); meta_lookup[str(pm)] = mm

        p8 = mat_dir / f"perm128_8mb_s{s}.cm"
        n8, m8 = base.make_perm_matrix(p8, 128, s, 8_000_000)
        perm400[s] = (str(p8), n8); meta_lookup[str(p8)] = m8

        p16 = mat_dir / f"perm128_16mb_s{s}.cm"
        n16, m16 = base.make_perm_matrix(p16, 128, s, 16_000_000)
        perm800[s] = (str(p16), n16); meta_lookup[str(p16)] = m16

    def add_group(tag, cfgs, seeds, mat_map=None, workload="matrix", expected_override=None,
                  scenario="cap25_p25", link_gbps=100, ooo_cap=128, cc_mode="nscc",
                  cwnd=50, cc_init_cwnd=16, cc_max_cwnd=64,
                  queue_pkts=200, tor_down_q=1000, ecn_pkts=15,
                  end_us=30000, fault_jitter=True, extra=None):
        for s in seeds:
            for cfg_name in cfgs:
                pol, cfg_extra = CONFIGS[cfg_name]
                jobs.append({
                    "tag": tag, "config": cfg_name, "policy": pol, "seed": s,
                    "workload": workload, "mrc_mode": "mrc", "scenario": scenario,
                    "matrix": mat_map[s][0] if mat_map else "",
                    "expected": expected_override if expected_override is not None else mat_map[s][1],
                    "nodes": 128, "tiers": 3, "link_gbps": link_gbps, "hop_latency_us": 1.0,
                    "bdp": 0, "cc_mode": cc_mode, "cwnd": cwnd,
                    "cc_init_cwnd": cc_init_cwnd, "cc_max_cwnd": cc_max_cwnd,
                    "ooo_cap": ooo_cap, "queue_pkts": queue_pkts, "tor_down_q": tor_down_q,
                    "ecn_pkts": ecn_pkts, "min_rto_us": 200, "rto_cap_us": 2000,
                    "end_us": end_us, "blackhole_mode": "full", "fault_placement": "stratified",
                    "fault_jitter": fault_jitter, "coll_group_size": 16,
                    "coll_a2a_bytes": 128000, "coll_ring_bytes": 64000,
                    "extra": list(extra or []) + list(cfg_extra),
                })

    C3 = ["prb_tag", "laps_new", "rondo_new"]

    # 1-8: Core 100G 10-seed regimes (exact match with audited / online_v2!)
    add_group("E1_M2_B128_nscc", C3, s10, perm100, scenario="cap25_p25", ooo_cap=128)
    add_group("E1_M2_B256_nscc", C3, s10, perm100, scenario="cap25_p25", ooo_cap=256)
    add_group("E1_SrcM2_B128_fixed50", C3, s10, perm100, scenario="src_tor_cap25_p25", ooo_cap=128, cc_mode="fixed", cwnd=50)
    add_group("E3_S5_degrade_B128_nscc", C3, s10, perm100, scenario="dyn_degrade", ooo_cap=128)
    add_group("E3_S6_blackhole_B128_nscc", C3, s10, perm100, scenario="dyn_blackhole", ooo_cap=128)
    add_group("E3_PropH_B128_nscc", C3, s10, perm100, scenario="prop_hetero", ooo_cap=128)
    add_group("E4_Agg_cap25_B128_nscc", C3, s10, perm100, scenario="agg_cap25_p25", ooo_cap=128)
    add_group("E7_D1_sym_B128_nscc", C3, s10, perm100, scenario="symmetric", ooo_cap=128)

    # 9-12: AI workloads (W4a Poisson mixed, W4c 8:1 Incast, W4b 4-phase barrier + MidDegrade850)
    add_group("W4a_Scale1024_Mixed_Poisson_M2_B128", C3, s5, mixed1024, scenario="cap25_p25", ooo_cap=128, end_us=45000)
    add_group("W4c_Incast_8to1_M2_B128_nscc", C3, s10, incast100, scenario="cap25_p25", ooo_cap=128, end_us=35000)
    add_group("W4b_AI_Collective_Barrier_M2_B128", ["prb_tag", "prb_qp", "laps_new", "rondo_new"], s10,
              workload="ai_collective_barrier", expected_override=11520, scenario="cap25_p25", ooo_cap=128, end_us=60000)
    add_group("Exp1_W4b_B128_MidDegrade850", ["prb_qp", "laps_new", "rondo_new"], s5,
              workload="ai_collective_barrier", expected_override=11520, scenario="dyn_degrade",
              ooo_cap=128, cc_max_cwnd=128, end_us=60000, fault_jitter=False, extra=["--faultTriggerUs=850"])

    # 13-16: High-speed 400G and 800G regimes (exact match with online_v2!)
    add_group("D1_400G_cap25_B256_NSCC", C3, s5, perm400, scenario="cap25_p25", link_gbps=400,
              ooo_cap=256, cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30)
    add_group("D1_400G_dyn_degrade_B128_NSCC", C3, s5, perm400, scenario="dyn_degrade", link_gbps=400,
              ooo_cap=128, cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30)
    add_group("D4_800G_cap25_B512_NSCC", C3, s5, perm800, scenario="cap25_p25", link_gbps=800,
              ooo_cap=512, cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)
    add_group("D4_800G_dyn_degrade_B256_NSCC", C3, s5, perm800, scenario="dyn_degrade", link_gbps=800,
              ooo_cap=256, cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)

    return jobs, meta_lookup


def load_archived_baselines(results_root: Path):
    """Loads archived OLD laps_joint, rondo, wcmp_phys, reps_official by (tag, policy, seed)."""
    arch = {}  # (tag, policy, seed) -> primary_metric_us
    sources = [
        results_root / "PRB_ns3_audited" / "ns3_summary.csv",
        results_root / "PRB_ns3_online_v2" / "ns3_online_v2_summary.csv",
        results_root / "PRB_ns3_mechanisms_exp123" / "mechanisms_exp123_summary.csv",
    ]
    for path in sources:
        if not path.exists():
            continue
        with path.open("r", encoding="utf-8") as f:
            for r in csv.DictReader(f):
                if r.get("audit_passed") not in ("True", "true", "1"):
                    continue
                if r.get("variant", "default") not in ("default", "", None):
                    continue
                pol = r.get("policy")
                if pol not in ("laps_joint", "rondo", "wcmp_phys", "reps_official"):
                    continue
                tag = r["tag"]
                seed = int(r["seed"])
                val = None
                if "w4b" in tag.lower():
                    for k in ("primary_metric_us", "w4b_total_cct_us", "cct_sum_us"):
                        if r.get(k) not in (None, ""):
                            val = float(r[k])
                            break
                else:
                    for k in ("primary_metric_us", "fct_p99_us"):
                        if r.get(k) not in (None, ""):
                            val = float(r[k])
                            break
                if val is not None:
                    arch[(tag, pol, seed)] = val
    return arch


def paired_ci(map_a: dict, map_b: dict):
    """Returns (n, (mean_b_minus_a, lo, hi)). Positive => a is faster than b."""
    seeds = sorted(set(map_a) & set(map_b))
    diffs = [map_b[s] - map_a[s] for s in seeds]
    if not diffs:
        return 0, (None, None, None)
    return len(diffs), base.mean_ci95(diffs)


def fmt(v, nd=1):
    return "-" if v is None else f"{v:.{nd}f}"


def fmt_delta_ci(ci_tup):
    m, lo, hi = ci_tup
    if m is None:
        return "-"
    return f"{m:+.1f} [{lo:+.1f}, {hi:+.1f}]"


def write_report(rows, arch, out_dir: Path):
    passed = [r for r in rows if r["audit_passed"]]
    failed = [r for r in rows if not r["audit_passed"]]

    # Index new runs: (tag, config) -> {seed: row}
    by_tc = defaultdict(dict)
    for r in passed:
        by_tc[(r["tag"], r["config"])][r["seed"]] = r

    tags_order = []
    for r in rows:
        if r["tag"] not in tags_order:
            tags_order.append(r["tag"])

    lines = [
        "# Faithful LAPS (IEEE ToN June 2026) & Faithful Rondo Targeted Audit Report",
        "",
        f"- Generated (UTC): `{datetime.now(timezone.utc).isoformat()}`",
        f"- Audited runs: **{len(passed)}/{len(rows)} PASSED** ({len(failed)} failed)",
        "- Faithful LAPS (`laps_new`): Real-time OWD Softmax (`--lapsBeta=0.15`), pre-initialized uncongested `baseVal` (+5 pkts/switch), strictly ECN-free Algorithm 2 AIMD+HAI rate control, and in-band active probing (`MRC_PROBE`) with 64B-vs-4KB serialization compensation.",
        "- Faithful Rondo (`rondo_new`): Strict lowest-priority QoS probe queue (`m_probeQueue`), separate 64B probe RTT baseline (zero pollution of 4KB data `rttMinUs`), per-EV `e.rttMinUs` ARCC baseline, and BDP-scaled queue margin.",
        "- PRB-Tag (`prb_tag` / `prb_qp`): Zero-prior full-online (`--prbDecoupleRate=1 --prbFastPathMode=hw_o1`, plus `--onlineCacheMode=qp` on 4-phase collectives).",
        "",
        "## 1. Old vs New Faithful Baseline Shifts & Paired Comparison vs PRB-Tag",
        "",
        "Positive `PRB vs X` means PRB-Tag is faster (lower p99 FCT or 4-phase CCT in µs); negative means X is faster.",
        "",
        "| Regime | N | Old LAPS | **New LAPS** | LAPS Shift (Old->New) | Old Rondo | **New Rondo** | Rondo Shift (Old->New) | **PRB-Tag** | PRB vs New LAPS (95% CI) | PRB vs New Rondo (95% CI) |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|",
    ]

    for tag in tags_order:
        prb_key = "prb_qp" if (tag, "prb_qp") in by_tc else "prb_tag"
        prb_map = {s: r["primary_metric_us"] for s, r in by_tc[(tag, prb_key)].items()}
        ln_map = {s: r["primary_metric_us"] for s, r in by_tc[(tag, "laps_new")].items()}
        rn_map = {s: r["primary_metric_us"] for s, r in by_tc[(tag, "rondo_new")].items()}
        seeds = sorted(prb_map.keys())

        lo_map = {s: arch[(tag, "laps_joint", s)] for s in seeds if (tag, "laps_joint", s) in arch}
        ro_map = {s: arch[(tag, "rondo", s)] for s in seeds if (tag, "rondo", s) in arch}

        m_lo = statistics.mean(lo_map.values()) if lo_map else None
        m_ln = statistics.mean(ln_map.values()) if ln_map else None
        m_ro = statistics.mean(ro_map.values()) if ro_map else None
        m_rn = statistics.mean(rn_map.values()) if rn_map else None
        m_prb = statistics.mean(prb_map.values()) if prb_map else None

        dl = (m_ln - m_lo) if (m_ln is not None and m_lo is not None) else None
        dr = (m_rn - m_ro) if (m_rn is not None and m_ro is not None) else None
        _, ci_l = paired_ci(prb_map, ln_map)
        _, ci_r = paired_ci(prb_map, rn_map)

        prb_lbl = f"**{fmt(m_prb)}**" + (" (qp)" if prb_key == "prb_qp" else "")
        dl_s = f"{dl:+.1f}" if dl is not None else "-"
        dr_s = f"{dr:+.1f}" if dr is not None else "-"
        lines.append(
            f"| `{tag}` | {len(seeds)} | {fmt(m_lo)} | **{fmt(m_ln)}** | {dl_s} | "
            f"{fmt(m_ro)} | **{fmt(m_rn)}** | {dr_s} | {prb_lbl} | "
            f"{fmt_delta_ci(ci_l)} | {fmt_delta_ci(ci_r)} |"
        )

    # Extra note for cold-start W4b prb_tag vs prb_qp
    if ("W4b_AI_Collective_Barrier_M2_B128", "prb_tag") in by_tc:
        cold = statistics.mean(r["primary_metric_us"] for r in by_tc[("W4b_AI_Collective_Barrier_M2_B128", "prb_tag")].values())
        qp = statistics.mean(r["primary_metric_us"] for r in by_tc[("W4b_AI_Collective_Barrier_M2_B128", "prb_qp")].values())
        lines.append("")
        lines.append(f"> Note on `W4b_AI_Collective_Barrier_M2_B128`: Cold-start per-flow `prb_tag` = **{cold:.1f} µs**, persistent-QP `prb_qp` = **{qp:.1f} µs**.")

    # Section 2: Stall%, Retransmissions, Goodput, and W4a Mice p99
    lines += [
        "",
        "## 2. Detailed Diagnostics (MPR Stall %, Retransmissions, Aggregate Goodput)",
        "",
        "| Regime | Config | p50 (µs) | p99 / CCT (µs) | Mice p99 (µs) | Stall % | Mean RTX | Goodput (Gbps) |",
        "|---|---|---:|---:|---:|---:|---:|---:|",
    ]
    for tag in tags_order:
        for cfg in ("prb_tag", "prb_qp", "laps_new", "rondo_new"):
            if (tag, cfg) not in by_tc:
                continue
            rs = list(by_tc[(tag, cfg)].values())
            mp50 = statistics.mean(r["fct_p50_us"] for r in rs)
            mprim = statistics.mean(r["primary_metric_us"] for r in rs)
            mice_vals = [r["mice_p99_us"] for r in rs if r["mice_p99_us"] is not None]
            mmice = statistics.mean(mice_vals) if mice_vals else None
            mst = statistics.mean(r["mpr_stall_pct"] for r in rs)
            mrtx = statistics.mean(r["rtx_packets"] for r in rs)
            mgp = statistics.mean(r["agg_goodput_gbps"] for r in rs)
            lines.append(
                f"| `{tag}` | `{cfg}` | {fmt(mp50)} | {fmt(mprim)} | {fmt(mmice)} | "
                f"{fmt(mst, 2)}% | {fmt(mrtx, 1)} | {fmt(mgp, 1)} |"
            )

    # Section 3: Switch Port Queue & Utilization Telemetry on E1_M2_B128 and E1_M2_B256
    lines += [
        "",
        "## 3. Switch Port Queue & Utilization Telemetry (`E1_M2_B128` & Zero-Stall `E1_M2_B256`)",
        "",
        "| Regime | Config | p99 (µs) | Stall % | Slow Util % | Slow Q mean / p99 (pkts) | Fast Util % | Fast Q mean / p99 (pkts) |",
        "|---|---|---:|---:|---:|---|---:|---|",
    ]
    for tag in ("E1_M2_B128_nscc", "E1_M2_B256_nscc"):
        for cfg in ("prb_tag", "laps_new", "rondo_new"):
            if (tag, cfg) not in by_tc:
                continue
            rs = list(by_tc[(tag, cfg)].values())
            if rs and "slow_q_p99" in rs[0]:
                lines.append(
                    f"| `{tag}` | `{cfg}` | {fmt(statistics.mean(r['primary_metric_us'] for r in rs))} | "
                    f"{fmt(statistics.mean(r['mpr_stall_pct'] for r in rs), 2)}% | "
                    f"{fmt(statistics.mean(r['slow_util_pct'] for r in rs))}% | "
                    f"{fmt(statistics.mean(r['slow_q_mean'] for r in rs))} / {fmt(statistics.mean(r['slow_q_p99'] for r in rs))} | "
                    f"{fmt(statistics.mean(r['fast_util_pct'] for r in rs))}% | "
                    f"{fmt(statistics.mean(r['fast_q_mean'] for r in rs))} / {fmt(statistics.mean(r['fast_q_p99'] for r in rs))} |"
                )

    if failed:
        lines += ["", "## Audit Failures", ""]
        for r in failed:
            lines.append(f"- `{r['tag']}` `{r['config']}` seed={r['seed']}: {r['audit_fail_reason']}")

    report_path = out_dir / "laps_rondo_fix_report.md"
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return report_path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--out", type=str, default="")
    args = ap.parse_args()

    ns3_root = SCRIPT_DIR.parent / "ns-3.46.1"
    binary = ns3_root / "build" / "scratch" / "ns3.46.1-prb-mrc-sim-optimized"
    if not binary.exists():
        raise FileNotFoundError(f"Missing binary: {binary}")

    results_root = SCRIPT_DIR.parent / "results"
    out_dir = Path(args.out) if args.out else (SCRIPT_DIR.parent / "runs" / "PRB_ns3_laps_rondo_fix_check")
    mat_dir = out_dir / "matrices"
    log_dir = out_dir / "fail_logs"
    mat_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    jobs, meta_lookup = build_jobs(mat_dir, quick=args.quick)
    print(f"[INFO] Launching {len(jobs)} audited NS-3 runs with {args.workers} workers -> {out_dir}")

    rows = []
    done = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_one, binary, j, meta_lookup, log_dir, args.timeout) for j in jobs]
        for fut in as_completed(futs):
            r = fut.result()
            rows.append(r)
            done += 1
            if done % 40 == 0 or done == len(jobs):
                n_fail = sum(1 for x in rows if not x["audit_passed"])
                print(f"[PROGRESS] {done}/{len(jobs)} done (audit failures: {n_fail})", flush=True)

    rows.sort(key=lambda r: (r["tag"], r["config"], r["seed"]))
    fieldnames = []
    for r in rows:
        for k in r.keys():
            if k not in fieldnames:
                fieldnames.append(k)
    csv_path = out_dir / "laps_rondo_fix_summary.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        for r in rows:
            w.writerow(r)

    arch = load_archived_baselines(results_root)
    report_path = write_report(rows, arch, out_dir)
    n_pass = sum(1 for r in rows if r["audit_passed"])
    (out_dir / "run_meta.json").write_text(
        json.dumps({"total": len(rows), "passed": n_pass, "failed": len(rows) - n_pass}, indent=2),
        encoding="utf-8",
    )
    print(f"[DONE] {n_pass}/{len(rows)} audit PASSED. Report: {report_path}")


if __name__ == "__main__":
    main()
