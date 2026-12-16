#!/usr/bin/env python3
"""Audited NS-3.46.1 Validation Suite for Three Reviewer Deep-Dive Mechanics + 10-Seed 400G/800G:

  Suite A: Fault cutover + reverse-path ACK delay spike + intermittent 30% gray-loss
           (exact ground-truth false healthy-port pause time, post-recovery holdover,
            missed first-hop outage detection time/count, and FCT cost).
  Suite B: Mid-run & cross-collective-phase ECMP member remapping
           (static Alg.1 line-14 binding vs monotone send-ts dynamic rebinding,
            measuring port-mismatch ACKs, migrated in-flight pkts, 0 B conservation, and FCT/CCT).
  Suite C: Threshold-triggered coalesced SACK (K in {1,2,4,8}) with/without cold-start ack_req
           (measuring EV cold-start binding latency, unbound flows, co-uplink liveness under Agg-Core BH, and FCT).
  Suite D: 10-seed expansion of 400G & 800G regimes against faithful LAPS (ToN 2026) and faithful Rondo.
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

RE_ALIAS_CERR = re.compile(r"conservation_error_bytes (\d+)")
RE_PRB_DIAG = re.compile(
    r"NS3_PRB_DIAG rebind_events (\d+) rebind_migrated_pkts (\d+) port_mismatch_acks (\d+) "
    r"all_bound_mean_us ([0-9.eE+-]+) all_bound_p99_us ([0-9.eE+-]+) unbound_flows (\d+)"
)
RE_FAULT_DIAG = re.compile(
    r"NS3_FAULT_DIAG false_healthy_flows (\d+) false_healthy_events (\d+) "
    r"false_healthy_us_per_flow ([0-9.eE+-]+) false_healthy_pct_mean ([0-9.eE+-]+) "
    r"post_rec_holdover_us_per_flow ([0-9.eE+-]+) firsthop_detect_flows (\d+) "
    r"firsthop_detect_mean_us ([0-9.eE+-]+) firsthop_detect_p90_us ([0-9.eE+-]+) "
    r"firsthop_rto_port_pauses (\d+) firsthop_rto_ev_only_misses (\d+) firsthop_rto_ev_only_stale_ack (\d+)"
)

PRB_BASE = ["--prbDecoupleRate=1", "--prbFastPathMode=hw_o1"]


def run_one(binary: Path, job: dict, log_dir: Path, timeout: int):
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
    fcts, stall_us_list = [], []
    odrops = new_tot = rtx_tot = acks_tot = dup_acks_tot = e2e_deliv_err_max = 0

    for m in base.RE_FLOW.finditer(stdout):
        end_t = float(m.group(4))
        new_tot += int(m.group(7))
        rtx_tot += int(m.group(8))
        acks_tot += int(m.group(9))
        odrops += int(m.group(14))
        stall_us_list.append(float(m.group(20)))
        start_us = float(m.group(21))
        dup_acks_tot += int(m.group(23))
        e2e_deliv_err_max = max(e2e_deliv_err_max, int(m.group(27)))
        fcts.append(max(0.1, end_t - start_us))

    cerr_max = 0
    for m in RE_ALIAS_CERR.finditer(stdout):
        cerr_max = max(cerr_max, int(m.group(1)))

    fm = base.RE_FABRIC.search(stdout)
    qdrop_m = int(fm.group(3)) if fm else 0
    bh_m = int(fm.group(4)) if fm else 0

    pd = RE_PRB_DIAG.search(stdout)
    fd = RE_FAULT_DIAG.search(stdout)

    mean_fct = statistics.mean(fcts) if fcts else 0.0
    mean_stall_us = statistics.mean(stall_us_list) if stall_us_list else 0.0
    stall_pct = (100.0 * mean_stall_us / mean_fct) if mean_fct > 0 else 0.0

    res = {
        "suite": job["suite"],
        "tag": job["tag"],
        "config": job["config"],
        "policy": job["policy"],
        "scenario": job["scenario"],
        "seed": job["seed"],
        "exit_code": rc,
        "completed": len(fcts),
        "expected": job["expected"],
        "fct_p50_us": base.percentile(fcts, 0.50),
        "fct_p99_us": base.percentile(fcts, 0.99),
        "mpr_stall_pct": stall_pct,
        "new_packets": new_tot,
        "data_acks": acks_tot,
        "rtx_packets": rtx_tot,
        "dup_acks": dup_acks_tot,
        "ooo_buf_drops": odrops,
        "conservation_error_max": cerr_max,
        "e2e_delivery_error_max": e2e_deliv_err_max,
        "queue_drops": qdrop_m,
        "blackhole_drops": bh_m,
        "rebind_events": int(pd.group(1)) if pd else 0,
        "rebind_migrated_pkts": int(pd.group(2)) if pd else 0,
        "port_mismatch_acks": int(pd.group(3)) if pd else 0,
        "all_bound_mean_us": float(pd.group(4)) if pd else -1.0,
        "all_bound_p99_us": float(pd.group(5)) if pd else -1.0,
        "unbound_flows": int(pd.group(6)) if pd else 0,
        "false_healthy_flows": int(fd.group(1)) if fd else 0,
        "false_healthy_events": int(fd.group(2)) if fd else 0,
        "false_healthy_us_per_flow": float(fd.group(3)) if fd else 0.0,
        "false_healthy_pct_mean": float(fd.group(4)) if fd else 0.0,
        "post_rec_holdover_us_per_flow": float(fd.group(5)) if fd else 0.0,
        "firsthop_detect_flows": int(fd.group(6)) if fd else 0,
        "firsthop_detect_mean_us": float(fd.group(7)) if fd else -1.0,
        "firsthop_detect_p90_us": float(fd.group(8)) if fd else -1.0,
        "firsthop_rto_port_pauses": int(fd.group(9)) if fd else 0,
        "firsthop_rto_ev_only_misses": int(fd.group(10)) if fd else 0,
        "firsthop_rto_ev_only_stale_ack": int(fd.group(11)) if fd else 0,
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


def build_jobs(mat_dir: Path):
    s10 = list(range(13, 23))
    s5 = list(range(13, 18))

    perm100, perm400, perm800 = {}, {}, {}
    for s in s10:
        p = mat_dir / f"perm128_3584kb_s{s}.cm"
        n, _ = base.make_perm_matrix(p, 128, s, base.PERM_FLOW_BYTES)
        perm100[s] = (str(p), n)

        p8 = mat_dir / f"perm128_8mb_s{s}.cm"
        n8, _ = base.make_perm_matrix(p8, 128, s, 8_000_000)
        perm400[s] = (str(p8), n8)

        p16 = mat_dir / f"perm128_16mb_s{s}.cm"
        n16, _ = base.make_perm_matrix(p16, 128, s, 16_000_000)
        perm800[s] = (str(p16), n16)

    jobs = []

    def add_job(suite, tag, cfg_name, pol, seed, mat_map=None, workload="matrix", expected_override=None,
                scenario="cap25_p25", link_gbps=100, ooo_cap=128, cc_mode="nscc",
                cwnd=50, cc_init_cwnd=16, cc_max_cwnd=64, queue_pkts=200, tor_down_q=1000,
                ecn_pkts=15, end_us=30000, fault_jitter=True, extra=None):
        jobs.append({
            "suite": suite, "tag": tag, "config": cfg_name, "policy": pol, "seed": seed,
            "workload": workload, "mrc_mode": "mrc", "scenario": scenario,
            "matrix": mat_map[seed][0] if mat_map else "",
            "expected": expected_override if expected_override is not None else mat_map[seed][1],
            "nodes": 128, "tiers": 3, "link_gbps": link_gbps, "hop_latency_us": 1.0,
            "bdp": 0, "cc_mode": cc_mode, "cwnd": cwnd,
            "cc_init_cwnd": cc_init_cwnd, "cc_max_cwnd": cc_max_cwnd,
            "ooo_cap": ooo_cap, "queue_pkts": queue_pkts, "tor_down_q": tor_down_q,
            "ecn_pkts": ecn_pkts, "min_rto_us": 200, "rto_cap_us": 2000,
            "end_us": end_us, "blackhole_mode": "full", "fault_placement": "stratified",
            "fault_jitter": fault_jitter, "coll_group_size": 16,
            "coll_a2a_bytes": 128000, "coll_ring_bytes": 64000,
            "extra": list(extra or []),
        })

    # =========================================================================
    # SUITE A: Fault Cutover + Reverse-Path ACK Delay + Intermittent Gray-Loss
    # =========================================================================
    for s in s10:
        # A1: First-hop blackhole cutover, rev=0us
        add_job("A", "A1_FirstHopBH_Rev0", "prb_sendts", "prb_tag", s, perm100, scenario="dyn_blackhole",
                extra=PRB_BASE + ["--prbSendTsLiveness=1"])
        add_job("A", "A1_FirstHopBH_Rev0", "prb_arrival", "prb_tag", s, perm100, scenario="dyn_blackhole",
                extra=PRB_BASE + ["--prbSendTsLiveness=0"])
        add_job("A", "A1_FirstHopBH_Rev0", "laps_new", "laps_joint", s, perm100, scenario="dyn_blackhole",
                extra=["--lapsBeta=0.15"])
        add_job("A", "A1_FirstHopBH_Rev0", "rondo_new", "rondo", s, perm100, scenario="dyn_blackhole")

        # A2: First-hop cutover @ t=100us + 150us reverse ACK queuing spike starting @ t=85us
        rev_spike = ["--faultTriggerUs=100", "--revAckDelayUs=150", "--revAckDelayStartUs=85"]
        add_job("A", "A2_FirstHopBH_RevSpike150", "prb_sendts", "prb_tag", s, perm100, scenario="dyn_blackhole",
                fault_jitter=False, extra=PRB_BASE + ["--prbSendTsLiveness=1"] + rev_spike)
        add_job("A", "A2_FirstHopBH_RevSpike150", "prb_arrival", "prb_tag", s, perm100, scenario="dyn_blackhole",
                fault_jitter=False, extra=PRB_BASE + ["--prbSendTsLiveness=0"] + rev_spike)
        add_job("A", "A2_FirstHopBH_RevSpike150", "laps_new", "laps_joint", s, perm100, scenario="dyn_blackhole",
                fault_jitter=False, extra=["--lapsBeta=0.15"] + rev_spike)
        add_job("A", "A2_FirstHopBH_RevSpike150", "rondo_new", "rondo", s, perm100, scenario="dyn_blackhole",
                fault_jitter=False, extra=rev_spike)

        # A3: Upper-tier Agg-Core blackhole (ALL first-hop ports healthy -> measures true false healthy-port pause!)
        add_job("A", "A3_AggCoreBH_Rev0", "prb_sendts", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                extra=PRB_BASE + ["--prbSendTsLiveness=1"])
        add_job("A", "A3_AggCoreBH_Rev0", "prb_arrival", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                extra=PRB_BASE + ["--prbSendTsLiveness=0"])
        add_job("A", "A3_AggCoreBH_Rev0", "laps_new", "laps_joint", s, perm100, scenario="agg_dyn_blackhole",
                extra=["--lapsBeta=0.15"])
        add_job("A", "A3_AggCoreBH_Rev0", "rondo_new", "rondo", s, perm100, scenario="agg_dyn_blackhole")

        # A4: Upper-tier Agg-Core blackhole + 150us reverse ACK spike
        add_job("A", "A4_AggCoreBH_RevSpike150", "prb_sendts", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                fault_jitter=False, extra=PRB_BASE + ["--prbSendTsLiveness=1"] + rev_spike)
        add_job("A", "A4_AggCoreBH_RevSpike150", "prb_arrival", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                fault_jitter=False, extra=PRB_BASE + ["--prbSendTsLiveness=0"] + rev_spike)

        # A5: Intermittent 30% first-hop gray-loss (sibling EVs keep returning real fresh ACKs!)
        add_job("A", "A5_FirstHopGray30_Rev0", "prb_sendts", "prb_tag", s, perm100, scenario="dyn_grayloss",
                extra=PRB_BASE + ["--prbSendTsLiveness=1"])
        add_job("A", "A5_FirstHopGray30_Rev0", "laps_new", "laps_joint", s, perm100, scenario="dyn_grayloss",
                extra=["--lapsBeta=0.15"])
        add_job("A", "A5_FirstHopGray30_Rev0", "rondo_new", "rondo", s, perm100, scenario="dyn_grayloss")

    # =========================================================================
    # SUITE B: Dynamic ECMP Member Remapping (Mid-Flow & Cross-Phase Persistent QP)
    # =========================================================================
    for s in s10:
        remap150 = ["--ecmpRemapUs=150"]
        add_job("B", "B1_Perm100G_EcmpRemap150", "prb_rebind", "prb_tag", s, perm100, scenario="cap25_p25",
                extra=PRB_BASE + ["--prbDynamicRebind=1"] + remap150)
        add_job("B", "B1_Perm100G_EcmpRemap150", "prb_static", "prb_tag", s, perm100, scenario="cap25_p25",
                extra=PRB_BASE + ["--prbDynamicRebind=0"] + remap150)
        add_job("B", "B1_Perm100G_EcmpRemap150", "laps_new", "laps_joint", s, perm100, scenario="cap25_p25",
                extra=["--lapsBeta=0.15"] + remap150)
        add_job("B", "B1_Perm100G_EcmpRemap150", "rondo_new", "rondo", s, perm100, scenario="cap25_p25",
                extra=remap150)

    for s in s5:
        # Triggers ECMP member rehash at t=1200us right across collective Phase 2->3 while persistent QPs are cached!
        remap1200 = ["--ecmpRemapUs=1200"]
        add_job("B", "B2_W4b_Collective_EcmpRemap1200", "prb_qp_rebind", "prb_tag", s,
                workload="ai_collective_barrier", expected_override=11520, scenario="cap25_p25", end_us=60000,
                extra=PRB_BASE + ["--onlineCacheMode=qp", "--prbDynamicRebind=1"] + remap1200)
        add_job("B", "B2_W4b_Collective_EcmpRemap1200", "prb_qp_static", "prb_tag", s,
                workload="ai_collective_barrier", expected_override=11520, scenario="cap25_p25", end_us=60000,
                extra=PRB_BASE + ["--onlineCacheMode=qp", "--prbDynamicRebind=0"] + remap1200)
        add_job("B", "B2_W4b_Collective_EcmpRemap1200", "prb_cold_rebind", "prb_tag", s,
                workload="ai_collective_barrier", expected_override=11520, scenario="cap25_p25", end_us=60000,
                extra=PRB_BASE + ["--onlineCacheMode=off", "--prbDynamicRebind=1"] + remap1200)
        add_job("B", "B2_W4b_Collective_EcmpRemap1200", "laps_new", "laps_joint", s,
                workload="ai_collective_barrier", expected_override=11520, scenario="cap25_p25", end_us=60000,
                extra=["--lapsBeta=0.15"] + remap1200)
        add_job("B", "B2_W4b_Collective_EcmpRemap1200", "rondo_new", "rondo", s,
                workload="ai_collective_barrier", expected_override=11520, scenario="cap25_p25", end_us=60000,
                extra=remap1200)

    # =========================================================================
    # SUITE C: Threshold-Triggered Coalesced SACK (K=1,2,4,8) & Liveness Preservation
    # =========================================================================
    for s in s10:
        add_job("C", "C1_Bidir128_SackSweep", "prb_k1", "prb_tag", s, perm100, scenario="cap25_p25",
                extra=PRB_BASE + ["--sackEveryK=1"])
        for k in (2, 4, 8):
            add_job("C", "C1_Bidir128_SackSweep", f"prb_k{k}_off", "prb_tag", s, perm100, scenario="cap25_p25",
                    extra=PRB_BASE + [f"--sackEveryK={k}", "--sackDelayUs=10", "--coldAckReq=0"])
            add_job("C", "C1_Bidir128_SackSweep", f"prb_k{k}_req", "prb_tag", s, perm100, scenario="cap25_p25",
                    extra=PRB_BASE + [f"--sackEveryK={k}", "--sackDelayUs=10", "--coldAckReq=1"])
        add_job("C", "C1_Bidir128_SackSweep", "laps_k4", "laps_joint", s, perm100, scenario="cap25_p25",
                extra=["--lapsBeta=0.15", "--sackEveryK=4", "--sackDelayUs=10"])
        add_job("C", "C1_Bidir128_SackSweep", "rondo_k4", "rondo", s, perm100, scenario="cap25_p25",
                extra=["--sackEveryK=4", "--sackDelayUs=10"])

        # C2: Agg-Core blackhole under coalesced SACK K=4 -> tests co-uplink liveness under 4x sparser ACKs!
        add_job("C", "C2_AggCoreBH_SackK4", "prb_k1", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                extra=PRB_BASE + ["--sackEveryK=1"])
        add_job("C", "C2_AggCoreBH_SackK4", "prb_k4_off", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                extra=PRB_BASE + ["--sackEveryK=4", "--sackDelayUs=10", "--coldAckReq=0"])
        add_job("C", "C2_AggCoreBH_SackK4", "prb_k4_req", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                extra=PRB_BASE + ["--sackEveryK=4", "--sackDelayUs=10", "--coldAckReq=1"])

    # =========================================================================
    # SUITE D: 10-Seed 400G & 800G High-Speed Regimes vs Faithful LAPS & Rondo
    # =========================================================================
    for s in s10:
        for cfg_name, pol, ext in [
            ("prb_tag", "prb_tag", PRB_BASE),
            ("laps_new", "laps_joint", ["--lapsBeta=0.15"]),
            ("rondo_new", "rondo", []),
        ]:
            add_job("D", "D1_400G_cap25_B256_NSCC", cfg_name, pol, s, perm400, scenario="cap25_p25",
                    link_gbps=400, ooo_cap=256, cc_init_cwnd=32, cc_max_cwnd=256,
                    queue_pkts=400, tor_down_q=2000, ecn_pkts=30, extra=ext)
            add_job("D", "D1_400G_dyn_degrade_B128_NSCC", cfg_name, pol, s, perm400, scenario="dyn_degrade",
                    link_gbps=400, ooo_cap=128, cc_init_cwnd=32, cc_max_cwnd=256,
                    queue_pkts=400, tor_down_q=2000, ecn_pkts=30, extra=ext)
            add_job("D", "D4_800G_cap25_B512_NSCC", cfg_name, pol, s, perm800, scenario="cap25_p25",
                    link_gbps=800, ooo_cap=512, cc_init_cwnd=64, cc_max_cwnd=512,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, extra=ext)
            add_job("D", "D4_800G_dyn_degrade_B256_NSCC", cfg_name, pol, s, perm800, scenario="dyn_degrade",
                    link_gbps=800, ooo_cap=256, cc_init_cwnd=64, cc_max_cwnd=512,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, extra=ext)

    return jobs


def paired_ci(rows_a, rows_b, metric="primary_metric_us"):
    ma = {r["seed"]: float(r[metric]) for r in rows_a if r.get(metric) is not None}
    mb = {r["seed"]: float(r[metric]) for r in rows_b if r.get(metric) is not None}
    seeds = sorted(set(ma) & set(mb))
    diffs = [mb[s] - ma[s] for s in seeds]
    if not diffs:
        return "-"
    m, lo, hi = base.mean_ci95(diffs)
    return f"{m:+.1f} [{lo:+.1f}, {hi:+.1f}]"


def fmt(v, nd=1):
    return "-" if v is None else f"{v:.{nd}f}"


def write_report(rows, out_dir: Path):
    passed = [r for r in rows if r["audit_passed"]]
    failed = [r for r in rows if not r["audit_passed"]]
    by_tc = defaultdict(list)
    for r in passed:
        by_tc[(r["tag"], r["config"])].append(r)

    def m(tag, cfg, key, skip_neg=False):
        vals = [float(r[key]) for r in by_tc.get((tag, cfg), []) if r.get(key) is not None and (not skip_neg or float(r[key]) >= 0.0)]
        return statistics.mean(vals) if vals else None

    lines = [
        "# Reviewer Deep-Dive Mechanics + 10-Seed 400G/800G Audited Report",
        "",
        f"- Generated (UTC): `{datetime.now(timezone.utc).isoformat()}`",
        f"- Audited runs: **{len(passed)}/{len(rows)} PASSED** ({len(failed)} failed)",
        "",
        "## Suite A: Fault Cutover + Reverse-Path ACK Delay Spike + Intermittent Gray-Loss",
        "",
        "| Regime | Config | N | p99 (µs) | False Healthy Pause (µs/flow, %) | Post-Rec Holdover (µs/flow) | 1st-Hop Detect mean/p90 (µs) | Down-Port RTO: Pause / EV-Miss / StaleACK |",
        "|---|---|---:|---:|---|---:|---|---|",
    ]
    for tag in ("A1_FirstHopBH_Rev0", "A2_FirstHopBH_RevSpike150", "A3_AggCoreBH_Rev0", "A4_AggCoreBH_RevSpike150", "A5_FirstHopGray30_Rev0"):
        for cfg in ("prb_sendts", "prb_arrival", "laps_new", "rondo_new"):
            rs = by_tc.get((tag, cfg), [])
            if not rs:
                continue
            fh_us = m(tag, cfg, "false_healthy_us_per_flow")
            fh_pct = m(tag, cfg, "false_healthy_pct_mean")
            pr_us = m(tag, cfg, "post_rec_holdover_us_per_flow")
            dm = m(tag, cfg, "firsthop_detect_mean_us", skip_neg=True)
            dp90 = m(tag, cfg, "firsthop_detect_p90_us", skip_neg=True)
            rp = m(tag, cfg, "firsthop_rto_port_pauses")
            rm = m(tag, cfg, "firsthop_rto_ev_only_misses")
            rs_ack = m(tag, cfg, "firsthop_rto_ev_only_stale_ack")
            lines.append(
                f"| `{tag}` | `{cfg}` | {len(rs)} | **{fmt(m(tag, cfg, 'primary_metric_us'))}** | "
                f"{fmt(fh_us)} µs ({fmt(fh_pct, 2)}%) | {fmt(pr_us)} | "
                f"{fmt(dm)} / {fmt(dp90)} | {fmt(rp, 0)} / {fmt(rm, 0)} / {fmt(rs_ack, 0)} |"
            )

    lines += ["", "Paired deltas (`prb_sendts` vs `prb_arrival`, positive => `sendTsLiveness=1` is faster):"]
    for tag in ("A1_FirstHopBH_Rev0", "A2_FirstHopBH_RevSpike150", "A3_AggCoreBH_Rev0", "A4_AggCoreBH_RevSpike150"):
        lines.append(f"- `{tag}`: {paired_ci(by_tc[(tag, 'prb_sendts')], by_tc[(tag, 'prb_arrival')])} µs")

    lines += [
        "",
        "## Suite B: Dynamic ECMP Member Remapping (Mid-Flow & Cross-Collective Persistent QP)",
        "",
        "| Regime | Config | N | p99 / CCT (µs) | Rebinds | Migrated Pkts | Port-Mismatch ACKs | Conservation Err |",
        "|---|---|---:|---:|---:|---:|---:|---:|",
    ]
    for tag, cfgs in [
        ("B1_Perm100G_EcmpRemap150", ["prb_rebind", "prb_static", "laps_new", "rondo_new"]),
        ("B2_W4b_Collective_EcmpRemap1200", ["prb_qp_rebind", "prb_qp_static", "prb_cold_rebind", "laps_new", "rondo_new"]),
    ]:
        for cfg in cfgs:
            rs = by_tc.get((tag, cfg), [])
            if not rs:
                continue
            lines.append(
                f"| `{tag}` | `{cfg}` | {len(rs)} | **{fmt(m(tag, cfg, 'primary_metric_us'))}** | "
                f"{fmt(m(tag, cfg, 'rebind_events'), 0)} | {fmt(m(tag, cfg, 'rebind_migrated_pkts'), 0)} | "
                f"{fmt(m(tag, cfg, 'port_mismatch_acks'), 0)} | {int(max(r['conservation_error_max'] for r in rs))} B |"
            )
    lines += [
        "",
        f"- `B1_Perm100G_EcmpRemap150` (`prb_rebind` vs `prb_static`): **{paired_ci(by_tc[('B1_Perm100G_EcmpRemap150', 'prb_rebind')], by_tc[('B1_Perm100G_EcmpRemap150', 'prb_static')])} µs**",
        f"- `B2_W4b_Collective_EcmpRemap1200` (`prb_qp_rebind` vs `prb_qp_static`): **{paired_ci(by_tc[('B2_W4b_Collective_EcmpRemap1200', 'prb_qp_rebind')], by_tc[('B2_W4b_Collective_EcmpRemap1200', 'prb_qp_static')])} µs**",
        f"- `B2_W4b_Collective_EcmpRemap1200` (`prb_qp_rebind` vs `prb_cold_rebind`): **{paired_ci(by_tc[('B2_W4b_Collective_EcmpRemap1200', 'prb_qp_rebind')], by_tc[('B2_W4b_Collective_EcmpRemap1200', 'prb_cold_rebind')])} µs**",
    ]

    lines += [
        "",
        "## Suite C: Threshold-Triggered Coalesced SACK (`K=1,2,4,8`) & Co-Uplink Liveness",
        "",
        "| Regime | Config | N | p99 (µs) | Data ACKs | All-Bound mean / p99 (µs) | Unbound Flows | False Healthy Pause (µs/flow) |",
        "|---|---|---:|---:|---:|---|---:|---:|",
    ]
    for tag, cfgs in [
        ("C1_Bidir128_SackSweep", ["prb_k1", "prb_k2_off", "prb_k2_req", "prb_k4_off", "prb_k4_req", "prb_k8_off", "prb_k8_req", "laps_k4", "rondo_k4"]),
        ("C2_AggCoreBH_SackK4", ["prb_k1", "prb_k4_off", "prb_k4_req"]),
    ]:
        for cfg in cfgs:
            rs = by_tc.get((tag, cfg), [])
            if not rs:
                continue
            abm = m(tag, cfg, "all_bound_mean_us", skip_neg=True)
            ab99 = m(tag, cfg, "all_bound_p99_us", skip_neg=True)
            lines.append(
                f"| `{tag}` | `{cfg}` | {len(rs)} | **{fmt(m(tag, cfg, 'primary_metric_us'))}** | "
                f"{fmt(m(tag, cfg, 'data_acks'), 0)} | {fmt(abm)} / {fmt(ab99)} | "
                f"{fmt(m(tag, cfg, 'unbound_flows'), 1)} | {fmt(m(tag, cfg, 'false_healthy_us_per_flow'))} |"
            )

    lines += [
        "",
        "## Suite D: 10-Seed 400G & 800G High-Speed Regimes vs Faithful LAPS (ToN 2026) & Faithful Rondo",
        "",
        "| Regime | N | **PRB-Tag** | **New LAPS** | **New Rondo** | PRB vs New LAPS (95% CI) | PRB vs New Rondo (95% CI) |",
        "|---|---:|---:|---:|---:|---|---|",
    ]
    for tag in ("D1_400G_cap25_B256_NSCC", "D1_400G_dyn_degrade_B128_NSCC", "D4_800G_cap25_B512_NSCC", "D4_800G_dyn_degrade_B256_NSCC"):
        prb_r = by_tc[(tag, "prb_tag")]
        ln_r = by_tc[(tag, "laps_new")]
        rn_r = by_tc[(tag, "rondo_new")]
        lines.append(
            f"| `{tag}` | {len(prb_r)} | **{fmt(m(tag, 'prb_tag', 'primary_metric_us'))}** | "
            f"**{fmt(m(tag, 'laps_new', 'primary_metric_us'))}** | **{fmt(m(tag, 'rondo_new', 'primary_metric_us'))}** | "
            f"{paired_ci(prb_r, ln_r)} | {paired_ci(prb_r, rn_r)} |"
        )

    if failed:
        lines += ["", "## Audit Failures", ""]
        for r in failed:
            lines.append(f"- `{r['tag']}` `{r['config']}` seed={r['seed']}: {r['audit_fail_reason']}")

    report_path = out_dir / "reviewer_checks_report.md"
    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return report_path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--out", type=str, default="")
    args = ap.parse_args()

    ns3_root = SCRIPT_DIR.parent / "ns-3.46.1"
    binary = ns3_root / "build" / "scratch" / "ns3.46.1-prb-mrc-sim-optimized"
    results_root = SCRIPT_DIR.parent / "results"
    out_dir = Path(args.out) if args.out else (SCRIPT_DIR.parent / "runs" / "PRB_ns3_reviewer_checks")
    mat_dir = out_dir / "matrices"
    log_dir = out_dir / "fail_logs"
    mat_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    jobs = build_jobs(mat_dir)
    print(f"[INFO] Launching {len(jobs)} audited NS-3 runs with {args.workers} workers -> {out_dir}")

    rows = []
    done = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_one, binary, j, log_dir, args.timeout) for j in jobs]
        for fut in as_completed(futs):
            rows.append(fut.result())
            done += 1
            if done % 50 == 0 or done == len(jobs):
                n_fail = sum(1 for x in rows if not x["audit_passed"])
                print(f"[PROGRESS] {done}/{len(jobs)} done (audit failures: {n_fail})", flush=True)

    rows.sort(key=lambda r: (r["suite"], r["tag"], r["config"], r["seed"]))
    fieldnames = []
    for r in rows:
        for k in r.keys():
            if k not in fieldnames:
                fieldnames.append(k)
    csv_path = out_dir / "reviewer_checks_summary.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        for r in rows:
            w.writerow(r)

    report_path = write_report(rows, out_dir)
    n_pass = sum(1 for r in rows if r["audit_passed"])
    (out_dir / "run_meta.json").write_text(
        json.dumps({"total": len(rows), "passed": n_pass, "failed": len(rows) - n_pass}, indent=2),
        encoding="utf-8",
    )
    print(f"[DONE] {n_pass}/{len(rows)} audit PASSED. Report: {report_path}")


if __name__ == "__main__":
    main()
