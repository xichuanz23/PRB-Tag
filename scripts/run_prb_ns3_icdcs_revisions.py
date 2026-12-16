#!/usr/bin/env python3
"""Audited NS-3.46.1 ICDCS 2027 Revision Validation Suite:

  S1 (P0 - OCP MRC 1.0 Sec. 7.5.2.2): 64-bit SETH SACK bitmap + signed 16-bit sack_offset + BTH.AR
      Re-verifies C1 (B=128, K=1,2,4,8), C2 (Agg-Core BH K=4), and C3 (B=256, K=4).
  S2 (P0 - Continuous / A->B->A ECMP Flapping): Ground-truth switch-egress port audit
      Compares PRB-Tag (monotone all-receipt t_e^{obs}) vs Alg.1-Orig (rebind-only t_bind) vs Static
      under A->B->A (120,160 us) and 4-flap (100,140,180,220 us) churn:
      measures OOO stale rollbacks, GT stale rollbacks, per-packet misattribution %, and convergence time.
  S3 (P1 - Controlled Two-Tier Ablation): Same 1-byte feedback & CC, disabling Level-2 intra-port EV control
      Compares PRB-Full vs ID-Only vs Tier1-Only vs WCMP across Source-ToR, Agg-Core, and Bidirectional regimes.
  S4 (P1 - Unified Main-Table Cohort + Full Rondo-MTU Expansion):
      Runs unified PRB-Tag (and PRB-QP on W4b) + Rondo Sec. 4.2.2 MTU gap-filling on identical seeds & binary
      across all 14 main-table regimes + symmetric sanity check.
"""

import argparse
import csv
import json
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

RE_ALIAS_CERR = re.compile(r"conservation_error_bytes (\d+)")
RE_PRB_DIAG = re.compile(
    r"NS3_PRB_DIAG rebind_events (\d+) rebind_migrated_pkts (\d+) port_mismatch_acks (\d+) "
    r"all_bound_mean_us ([0-9.eE+-]+) all_bound_p99_us ([0-9.eE+-]+) unbound_flows (\d+)"
)
RE_ECMP_GT = re.compile(
    r"NS3_ECMP_GT_DIAG bound_pkts (\d+) gt_send_misattr (\d+) gt_send_misattr_pct ([0-9.eE+-]+) "
    r"gt_ack_misattr (\d+) gt_ack_misattr_pct ([0-9.eE+-]+) "
    r"gt_stale_rollbacks (\d+) ooo_rollbacks (\d+) "
    r"conv_samples (\d+) conv_mean_us ([0-9.eE+-]+) conv_p95_us ([0-9.eE+-]+) unconverged (\d+)"
)
RE_FAULT_DIAG = re.compile(
    r"NS3_FAULT_DIAG false_healthy_flows (\d+) false_healthy_events (\d+) "
    r"false_healthy_us_per_flow ([0-9.eE+-]+) false_healthy_pct_mean ([0-9.eE+-]+) "
    r"post_rec_holdover_us_per_flow ([0-9.eE+-]+) firsthop_detect_flows (\d+) "
    r"firsthop_detect_mean_us ([0-9.eE+-]+) firsthop_detect_p90_us ([0-9.eE+-]+) "
    r"firsthop_rto_port_pauses (\d+) firsthop_rto_ev_only_misses (\d+) firsthop_rto_ev_only_stale_ack (\d+)"
)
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

PRB_BASE = ["--prbDecoupleRate=1", "--prbFastPathMode=hw_o1"]
RONDO_MTU_ARGS = ["--rondoProbeMode=mtu_rate", "--rondoProbeQMax=4"]
LAPS_ARGS = ["--lapsBeta=0.15"]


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
    meta = {} if is_barrier else meta_lookup.get(job["matrix"], {})
    fcts, stall_us_list = [], []
    class_fcts = defaultdict(list)
    odrops = new_tot = rtx_tot = acks_tot = dup_acks_tot = e2e_deliv_err_max = 0

    for m in base.RE_FLOW.finditer(stdout):
        fid = int(m.group(3))
        end_t = float(m.group(4))
        new_tot += int(m.group(7))
        rtx_tot += int(m.group(8))
        acks_tot += int(m.group(9))
        odrops += int(m.group(14))
        stall_us_list.append(float(m.group(20)))
        start_us = float(m.group(21))
        dup_acks_tot += int(m.group(23))
        e2e_deliv_err_max = max(e2e_deliv_err_max, int(m.group(27)))
        dur = max(0.1, end_t - start_us)
        fcts.append(dur)
        cls = meta[fid][2] if (not is_barrier and fid in meta) else "bulk"
        class_fcts[cls].append(dur)

    cerr_max = 0
    for m in RE_ALIAS_CERR.finditer(stdout):
        cerr_max = max(cerr_max, int(m.group(1)))

    fm = base.RE_FABRIC.search(stdout)
    qdrop_m = int(fm.group(3)) if fm else 0
    bh_m = int(fm.group(4)) if fm else 0

    pd = RE_PRB_DIAG.search(stdout)
    eg = RE_ECMP_GT.search(stdout)
    fd = RE_FAULT_DIAG.search(stdout)
    pm = RE_PORT_STATS.search(stdout)
    rm = RE_RONDO_PROBE.search(stdout)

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
        "mice_p99_us": base.percentile(class_fcts.get("mice", []), 0.99),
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
        "bound_pkts": int(eg.group(1)) if eg else 0,
        "gt_send_misattr": int(eg.group(2)) if eg else 0,
        "gt_send_misattr_pct": float(eg.group(3)) if eg else 0.0,
        "gt_ack_misattr": int(eg.group(4)) if eg else 0,
        "gt_ack_misattr_pct": float(eg.group(5)) if eg else 0.0,
        "gt_stale_rollbacks": int(eg.group(6)) if eg else 0,
        "ooo_rollbacks": int(eg.group(7)) if eg else 0,
        "conv_samples": int(eg.group(8)) if eg else 0,
        "conv_mean_us": float(eg.group(9)) if eg else -1.0,
        "conv_p95_us": float(eg.group(10)) if eg else -1.0,
        "unconverged": int(eg.group(11)) if eg else 0,
        "false_healthy_us_per_flow": float(fd.group(3)) if fd else 0.0,
        "slow_util_pct": float(pm.group(3)) if pm else 0.0,
        "slow_q_mean": float(pm.group(4)) if pm else 0.0,
        "slow_q_p99": float(pm.group(6)) if pm else 0.0,
        "fast_util_pct": float(pm.group(9)) if pm else 0.0,
        "fast_q_p99": float(pm.group(12)) if pm else 0.0,
        "probe_mode": rm.group(1) if rm else "",
        "probe_mb": float(rm.group(4)) if rm else 0.0,
        "probe_pct_of_data": float(rm.group(5)) if rm else 0.0,
        "switch_probe_drops": int(rm.group(6)) if rm else 0,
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
        fname = base._safe_name(f"{job['suite']}_{job['tag']}_{job['config']}_s{job['seed']}.log")
        (log_dir / fname).write_text(
            f"# CMD: {repro_cmd}\n# FAIL: {res['audit_fail_reason']}\n{stderr}\n{stdout[-4000:]}\n",
            encoding="utf-8",
        )
    return res


def build_jobs(mat_dir: Path, suites: set):
    s10 = list(range(13, 23))
    s5 = list(range(13, 18))
    meta_lookup = {}
    perm100, perm400, perm800, incast100, mixed1024 = {}, {}, {}, {}, {}

    for s in s10:
        p = mat_dir / f"perm128_3584kb_s{s}.cm"
        n, m = base.make_perm_matrix(p, 128, s, base.PERM_FLOW_BYTES)
        perm100[s] = (str(p), n); meta_lookup[str(p)] = m

        p2 = mat_dir / f"incast128_8to1_s{s}.cm"
        n2, m2 = base.make_incast_8to1(p2, s)
        incast100[s] = (str(p2), n2); meta_lookup[str(p2)] = m2

        p8 = mat_dir / f"perm128_8mb_s{s}.cm"
        n8, m8 = base.make_perm_matrix(p8, 128, s, 8_000_000)
        perm400[s] = (str(p8), n8); meta_lookup[str(p8)] = m8

        p16 = mat_dir / f"perm128_16mb_s{s}.cm"
        n16, m16 = base.make_perm_matrix(p16, 128, s, 16_000_000)
        perm800[s] = (str(p16), n16); meta_lookup[str(p16)] = m16

    for s in s5:
        pm = mat_dir / f"mixed1024_poisson_s{s}.cm"
        nm, mm = base.make_mixed_poisson_1024(pm, s)
        mixed1024[s] = (str(pm), nm); meta_lookup[str(pm)] = mm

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
    # S1: Standard OCP MRC 1.0 Sec. 7.5.2.2 64-bit SETH SACK + BTH.AR (150 runs)
    # =========================================================================
    if "S1" in suites:
        for s in s10:
            add_job("S1", "C1_Bidir128_Sack64", "prb_k1", "prb_tag", s, perm100, scenario="cap25_p25",
                    extra=PRB_BASE + ["--sackEveryK=1"])
            for k in (2, 4, 8):
                add_job("S1", "C1_Bidir128_Sack64", f"prb_k{k}_off", "prb_tag", s, perm100, scenario="cap25_p25",
                        extra=PRB_BASE + [f"--sackEveryK={k}", "--sackDelayUs=10", "--coldAckReq=0"])
                add_job("S1", "C1_Bidir128_Sack64", f"prb_k{k}_ar", "prb_tag", s, perm100, scenario="cap25_p25",
                        extra=PRB_BASE + [f"--sackEveryK={k}", "--sackDelayUs=10", "--coldAckReq=1"])
            add_job("S1", "C1_Bidir128_Sack64", "laps_k4", "laps_joint", s, perm100, scenario="cap25_p25",
                    extra=LAPS_ARGS + ["--sackEveryK=4", "--sackDelayUs=10"])
            add_job("S1", "C1_Bidir128_Sack64", "rondo_k4", "rondo", s, perm100, scenario="cap25_p25",
                    extra=["--sackEveryK=4", "--sackDelayUs=10"])

            add_job("S1", "C2_AggCoreBH_Sack64_K4", "prb_k1", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                    extra=PRB_BASE + ["--sackEveryK=1"])
            add_job("S1", "C2_AggCoreBH_Sack64_K4", "prb_k4_off", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                    extra=PRB_BASE + ["--sackEveryK=4", "--sackDelayUs=10", "--coldAckReq=0"])
            add_job("S1", "C2_AggCoreBH_Sack64_K4", "prb_k4_ar", "prb_tag", s, perm100, scenario="agg_dyn_blackhole",
                    extra=PRB_BASE + ["--sackEveryK=4", "--sackDelayUs=10", "--coldAckReq=1"])

            add_job("S1", "C3_Bidir256_Sack64_K4", "prb_k1", "prb_tag", s, perm100, scenario="cap25_p25", ooo_cap=256,
                    extra=PRB_BASE + ["--sackEveryK=1"])
            add_job("S1", "C3_Bidir256_Sack64_K4", "prb_k4_off", "prb_tag", s, perm100, scenario="cap25_p25", ooo_cap=256,
                    extra=PRB_BASE + ["--sackEveryK=4", "--sackDelayUs=10", "--coldAckReq=0"])
            add_job("S1", "C3_Bidir256_Sack64_K4", "prb_k4_ar", "prb_tag", s, perm100, scenario="cap25_p25", ooo_cap=256,
                    extra=PRB_BASE + ["--sackEveryK=4", "--sackDelayUs=10", "--coldAckReq=1"])

    # =========================================================================
    # S2: Continuous & A->B->A ECMP Flapping Ground-Truth Audit (100 runs)
    # =========================================================================
    if "S2" in suites:
        for s in s10:
            for tag, sched in [
                ("B3_ABA_120_160", ["--ecmpRemapSchedule=120,160", "--ecmpRemapPattern=aba"]),
                ("B4_ContFlap_100_140_180_220", ["--ecmpRemapSchedule=100,140,180,220", "--ecmpRemapPattern=aba"]),
            ]:
                add_job("S2", tag, "prb_t_obs", "prb_tag", s, perm100, scenario="cap25_p25",
                        extra=PRB_BASE + ["--prbDynamicRebind=1", "--prbAdvanceObsOnMatch=1"] + sched)
                add_job("S2", tag, "prb_alg1_orig", "prb_tag", s, perm100, scenario="cap25_p25",
                        extra=PRB_BASE + ["--prbDynamicRebind=1", "--prbAdvanceObsOnMatch=0"] + sched)
                add_job("S2", tag, "prb_static", "prb_tag", s, perm100, scenario="cap25_p25",
                        extra=PRB_BASE + ["--prbDynamicRebind=0"] + sched)
                add_job("S2", tag, "laps_new", "laps_joint", s, perm100, scenario="cap25_p25",
                        extra=LAPS_ARGS + sched)
                add_job("S2", tag, "rondo_mtu", "rondo", s, perm100, scenario="cap25_p25",
                        extra=RONDO_MTU_ARGS + sched)

    # =========================================================================
    # S3: Controlled Two-Tier Ablation (PRB-Full vs ID-Only vs Tier1-Only vs WCMP) (200 runs)
    # =========================================================================
    if "S3" in suites:
        ablation_regimes = [
            ("T1_Source25G_B128_Fixed50", "src_tor_cap25_p25", 128, "fixed", 50),
            ("T2_Source25G_B128_NSCC", "src_tor_cap25_p25", 128, "nscc", 50),
            ("T3_AggCore25G_B128_NSCC", "agg_cap25_p25", 128, "nscc", 50),
            ("T4_Bidir25G_B128_NSCC", "cap25_p25", 128, "nscc", 50),
            ("T5_Bidir25G_B256_NSCC", "cap25_p25", 256, "nscc", 50),
        ]
        for tag, sc, cap, ccm, cw in ablation_regimes:
            for s in s10:
                add_job("S3", tag, "prb_full", "prb_tag", s, perm100, scenario=sc, ooo_cap=cap, cc_mode=ccm, cwnd=cw,
                        extra=PRB_BASE + ["--prbDisableTier2=0"])
                add_job("S3", tag, "prb_id_only", "prb_tag_online", s, perm100, scenario=sc, ooo_cap=cap, cc_mode=ccm, cwnd=cw,
                        extra=PRB_BASE + ["--prbDisableTier2=0"])
                add_job("S3", tag, "prb_tier1_only", "prb_tag", s, perm100, scenario=sc, ooo_cap=cap, cc_mode=ccm, cwnd=cw,
                        extra=PRB_BASE + ["--prbDisableTier2=1"])
                add_job("S3", tag, "wcmp", "wcmp_phys", s, perm100, scenario=sc, ooo_cap=cap, cc_mode=ccm, cwnd=cw)

    # =========================================================================
    # S4: Unified Main-Table Cohort + Full Rondo-MTU Across ALL 14 Regimes + Sym (280 runs)
    # =========================================================================
    if "S4" in suites:
        def add_pair(tag, seeds, mat_map=None, workload="matrix", expected_override=None,
                     scenario="cap25_p25", link_gbps=100, ooo_cap=128, cc_mode="nscc",
                     cwnd=50, cc_init_cwnd=16, cc_max_cwnd=64, queue_pkts=200, tor_down_q=1000,
                     ecn_pkts=15, end_us=30000, fault_jitter=True, prb_cache="off", extra=None):
            for s in seeds:
                add_job("S4", tag, "prb_tag", "prb_tag", s, mat_map, workload=workload,
                        expected_override=expected_override, scenario=scenario, link_gbps=link_gbps,
                        ooo_cap=ooo_cap, cc_mode=cc_mode, cwnd=cwnd, cc_init_cwnd=cc_init_cwnd,
                        cc_max_cwnd=cc_max_cwnd, queue_pkts=queue_pkts, tor_down_q=tor_down_q,
                        ecn_pkts=ecn_pkts, end_us=end_us, fault_jitter=fault_jitter,
                        extra=list(extra or []) + PRB_BASE + [f"--onlineCacheMode={prb_cache}"])
                add_job("S4", tag, "rondo_mtu", "rondo", s, mat_map, workload=workload,
                        expected_override=expected_override, scenario=scenario, link_gbps=link_gbps,
                        ooo_cap=ooo_cap, cc_mode=cc_mode, cwnd=cwnd, cc_init_cwnd=cc_init_cwnd,
                        cc_max_cwnd=cc_max_cwnd, queue_pkts=queue_pkts, tor_down_q=tor_down_q,
                        ecn_pkts=ecn_pkts, end_us=end_us, fault_jitter=fault_jitter,
                        extra=list(extra or []) + RONDO_MTU_ARGS)

        add_pair("E1_M2_B128_nscc", s10, perm100, scenario="cap25_p25", ooo_cap=128)
        add_pair("E1_M2_B256_nscc", s10, perm100, scenario="cap25_p25", ooo_cap=256)
        add_pair("E1_SrcM2_B128_fixed50", s10, perm100, scenario="src_tor_cap25_p25", ooo_cap=128, cc_mode="fixed", cwnd=50)
        add_pair("E3_S5_degrade_B128_nscc", s10, perm100, scenario="dyn_degrade", ooo_cap=128)
        add_pair("E4_Agg_cap25_B128_nscc", s10, perm100, scenario="agg_cap25_p25", ooo_cap=128)
        add_pair("W4a_Scale1024_Mixed_Poisson_M2_B128", s5, mixed1024, scenario="cap25_p25", ooo_cap=128, end_us=45000)
        add_pair("W4b_AI_Collective_Barrier_M2_B128", s10, workload="ai_collective_barrier",
                 expected_override=11520, scenario="cap25_p25", ooo_cap=128, end_us=60000, prb_cache="qp")
        add_pair("Exp1_W4b_B128_MidDegrade850", s5, workload="ai_collective_barrier",
                 expected_override=11520, scenario="dyn_degrade", ooo_cap=128, cc_max_cwnd=128,
                 end_us=60000, fault_jitter=False, prb_cache="qp", extra=["--faultTriggerUs=850"])
        add_pair("W4c_Incast_8to1_M2_B128_nscc", s10, incast100, scenario="cap25_p25", ooo_cap=128, end_us=35000)
        add_pair("D1_400G_cap25_B256_NSCC", s10, perm400, scenario="cap25_p25", link_gbps=400,
                 ooo_cap=256, cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30)
        add_pair("D4_800G_cap25_B512_NSCC", s10, perm800, scenario="cap25_p25", link_gbps=800,
                 ooo_cap=512, cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)
        add_pair("D4_800G_dyn_degrade_B256_NSCC", s10, perm800, scenario="dyn_degrade", link_gbps=800,
                 ooo_cap=256, cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)
        add_pair("E3_PropH_B128_nscc", s10, perm100, scenario="prop_hetero", ooo_cap=128)
        add_pair("D1_400G_dyn_degrade_B128_NSCC", s10, perm400, scenario="dyn_degrade", link_gbps=400,
                 ooo_cap=128, cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30)
        add_pair("E7_D1_sym_B128_nscc", s10, perm100, scenario="symmetric", ooo_cap=128)

    return jobs, meta_lookup


def paired_ci(rows_a, rows_b, metric="primary_metric_us"):
    ma = {r["seed"]: float(r[metric]) for r in rows_a if r.get(metric) is not None}
    mb = {r["seed"]: float(r[metric]) for r in rows_b if r.get(metric) is not None}
    seeds = sorted(set(ma) & set(mb))
    diffs = [mb[s] - ma[s] for s in seeds]
    if not diffs:
        return "-"
    m, lo, hi = base.mean_ci95(diffs)
    return f"{m:+.1f} [{lo:+.1f}, {hi:+.1f}]"


def paired_ratio_ci(rows_a, rows_b, metric="primary_metric_us"):
    ma = {r["seed"]: float(r[metric]) for r in rows_a if r.get(metric) is not None and float(r[metric]) > 0}
    mb = {r["seed"]: float(r[metric]) for r in rows_b if r.get(metric) is not None and float(r[metric]) > 0}
    seeds = sorted(set(ma) & set(mb))
    rats = [mb[s] / ma[s] for s in seeds]
    if not rats:
        return "-"
    m, lo, hi = base.mean_ci95(rats)
    hw = 0.5 * (hi - lo)
    return f"{m:.2f} ± {hw:.2f}x"


def fmt(v, nd=1):
    return "-" if v is None else f"{v:.{nd}f}"


def write_report(rows, out_dir: Path):
    passed = [r for r in rows if r["audit_passed"]]
    failed = [r for r in rows if not r["audit_passed"]]
    by_tc = defaultdict(list)
    for r in passed:
        by_tc[(r["suite"], r["tag"], r["config"])].append(r)

    def m(suite, tag, cfg, key, skip_neg=False):
        vals = [float(r[key]) for r in by_tc.get((suite, tag, cfg), [])
                if r.get(key) is not None and (not skip_neg or float(r[key]) >= 0.0)]
        return statistics.mean(vals) if vals else None

    lines = [
        "# ICDCS 2027 Revision Audited Validation Report (Suites S1–S4)",
        "",
        f"- Generated (UTC): `{datetime.now(timezone.utc).isoformat()}`",
        f"- Audited runs: **{len(passed)}/{len(rows)} PASSED** ({len(failed)} failed)",
        "",
    ]

    # S1 report
    if any(r["suite"] == "S1" for r in rows):
        lines += [
            "## Suite S1: Standard OCP MRC 1.0 Sec. 7.5.2.2 64-bit SETH SACK + BTH.AR",
            "",
            "| Regime | Config | N | p99 (µs) | Data ACKs | All-Bound mean / p99 (µs) | Unbound Flows | False Healthy Pause (µs/flow) |",
            "|---|---|---:|---:|---:|---|---:|---:|",
        ]
        for tag, cfgs in [
            ("C1_Bidir128_Sack64", ["prb_k1", "prb_k2_off", "prb_k2_ar", "prb_k4_off", "prb_k4_ar", "prb_k8_off", "prb_k8_ar", "laps_k4", "rondo_k4"]),
            ("C2_AggCoreBH_Sack64_K4", ["prb_k1", "prb_k4_off", "prb_k4_ar"]),
            ("C3_Bidir256_Sack64_K4", ["prb_k1", "prb_k4_off", "prb_k4_ar"]),
        ]:
            for cfg in cfgs:
                rs = by_tc.get(("S1", tag, cfg), [])
                if not rs:
                    continue
                lines.append(
                    f"| `{tag}` | `{cfg}` | {len(rs)} | **{fmt(m('S1', tag, cfg, 'primary_metric_us'))}** | "
                    f"{fmt(m('S1', tag, cfg, 'data_acks'), 0)} | "
                    f"{fmt(m('S1', tag, cfg, 'all_bound_mean_us', True))} / {fmt(m('S1', tag, cfg, 'all_bound_p99_us', True))} | "
                    f"{fmt(m('S1', tag, cfg, 'unbound_flows'), 1)} | {fmt(m('S1', tag, cfg, 'false_healthy_us_per_flow'))} |"
                )
        lines.append("")

    # S2 report
    if any(r["suite"] == "S2" for r in rows):
        lines += [
            "## Suite S2: Continuous & A->B->A ECMP Flapping Ground-Truth Switch-Egress Audit",
            "",
            "| Regime | Config | N | p99 (µs) | Rebinds | Mismatch ACKs | OOO Rollbacks | GT Rollbacks | GT Send Misattr % | GT Ack Misattr % | Conv mean / p95 (µs) | Unconv |",
            "|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|",
        ]
        for tag in ("B3_ABA_120_160", "B4_ContFlap_100_140_180_220"):
            for cfg in ("prb_t_obs", "prb_alg1_orig", "prb_static", "laps_new", "rondo_mtu"):
                rs = by_tc.get(("S2", tag, cfg), [])
                if not rs:
                    continue
                lines.append(
                    f"| `{tag}` | `{cfg}` | {len(rs)} | **{fmt(m('S2', tag, cfg, 'primary_metric_us'))}** | "
                    f"{fmt(m('S2', tag, cfg, 'rebind_events'), 0)} | {fmt(m('S2', tag, cfg, 'port_mismatch_acks'), 0)} | "
                    f"**{fmt(m('S2', tag, cfg, 'ooo_rollbacks'), 1)}** | **{fmt(m('S2', tag, cfg, 'gt_stale_rollbacks'), 1)}** | "
                    f"{fmt(m('S2', tag, cfg, 'gt_send_misattr_pct'), 2)}% | {fmt(m('S2', tag, cfg, 'gt_ack_misattr_pct'), 2)}% | "
                    f"{fmt(m('S2', tag, cfg, 'conv_mean_us', True))} / {fmt(m('S2', tag, cfg, 'conv_p95_us', True))} | "
                    f"{fmt(m('S2', tag, cfg, 'unconverged'), 1)} |"
                )
        lines += ["", "Paired deltas (`prb_t_obs` vs `prb_alg1_orig` and `prb_static`, positive => `prb_t_obs` faster):"]
        for tag in ("B3_ABA_120_160", "B4_ContFlap_100_140_180_220"):
            r_obs = by_tc[("S2", tag, "prb_t_obs")]
            r_orig = by_tc[("S2", tag, "prb_alg1_orig")]
            r_stat = by_tc[("S2", tag, "prb_static")]
            lines.append(
                f"- `{tag}`: vs `prb_alg1_orig` = {paired_ci(r_obs, r_orig)} µs | vs `prb_static` = {paired_ci(r_obs, r_stat)} µs"
            )
        lines.append("")

    # S3 report
    if any(r["suite"] == "S3" for r in rows):
        lines += [
            "## Suite S3: Controlled Two-Tier Ablation (PRB-Full vs ID-Only vs Tier1-Only vs WCMP)",
            "",
            "| Regime | PRB-Full | ID-Only (no 2b rate) | Tier1-Only (no L2 EV) | WCMP | Full vs Tier1-Only (95% CI) | Full vs ID-Only (95% CI) |",
            "|---|---:|---:|---:|---:|---|---|",
        ]
        for tag in ("T1_Source25G_B128_Fixed50", "T2_Source25G_B128_NSCC", "T3_AggCore25G_B128_NSCC", "T4_Bidir25G_B128_NSCC", "T5_Bidir25G_B256_NSCC"):
            rf = by_tc[("S3", tag, "prb_full")]
            ri = by_tc[("S3", tag, "prb_id_only")]
            rt = by_tc[("S3", tag, "prb_tier1_only")]
            rw = by_tc[("S3", tag, "wcmp")]
            if not rf:
                continue
            lines.append(
                f"| `{tag}` | **{fmt(m('S3', tag, 'prb_full', 'primary_metric_us'))}** | "
                f"{fmt(m('S3', tag, 'prb_id_only', 'primary_metric_us'))} | "
                f"{fmt(m('S3', tag, 'prb_tier1_only', 'primary_metric_us'))} | "
                f"{fmt(m('S3', tag, 'wcmp', 'primary_metric_us'))} | "
                f"{paired_ci(rf, rt)} | {paired_ci(rf, ri)} |"
            )
        lines.append("")

    # S4 report
    if any(r["suite"] == "S4" for r in rows):
        lines += [
            "## Suite S4: Unified Main-Table Cohort + Full Rondo-MTU Across All 14 Regimes + Sym",
            "",
            "| Regime | N | PRB-Tag (µs) | Rondo-MTU (µs) | R-MTU - PRB (95% CI) | Ratio (R-MTU/PRB) | Slow Q p99 (PRB/R-MTU) | Stall % (PRB/R-MTU) | R-MTU Probe % / MB |",
            "|---|---:|---:|---:|---|---|---|---|---|",
        ]
        order = [
            "E1_M2_B128_nscc", "E1_M2_B256_nscc", "E1_SrcM2_B128_fixed50", "E3_S5_degrade_B128_nscc",
            "E4_Agg_cap25_B128_nscc", "W4a_Scale1024_Mixed_Poisson_M2_B128",
            "W4b_AI_Collective_Barrier_M2_B128", "Exp1_W4b_B128_MidDegrade850",
            "W4c_Incast_8to1_M2_B128_nscc", "D1_400G_cap25_B256_NSCC", "D4_800G_cap25_B512_NSCC",
            "D4_800G_dyn_degrade_B256_NSCC", "E3_PropH_B128_nscc", "D1_400G_dyn_degrade_B128_NSCC",
            "E7_D1_sym_B128_nscc",
        ]
        for tag in order:
            rp = by_tc.get(("S4", tag, "prb_tag"), [])
            rm = by_tc.get(("S4", tag, "rondo_mtu"), [])
            if not rp and not rm:
                continue
            mice_extra = ""
            if "W4a" in tag:
                mice_extra = f" (mice {fmt(m('S4', tag, 'prb_tag', 'mice_p99_us'))}/{fmt(m('S4', tag, 'rondo_mtu', 'mice_p99_us'))})"
            lines.append(
                f"| `{tag}`{mice_extra} | {min(len(rp), len(rm))} | **{fmt(m('S4', tag, 'prb_tag', 'primary_metric_us'))}** | "
                f"**{fmt(m('S4', tag, 'rondo_mtu', 'primary_metric_us'))}** | "
                f"{paired_ci(rp, rm)} | {paired_ratio_ci(rp, rm)} | "
                f"{fmt(m('S4', tag, 'prb_tag', 'slow_q_p99'))} / {fmt(m('S4', tag, 'rondo_mtu', 'slow_q_p99'))} | "
                f"{fmt(m('S4', tag, 'prb_tag', 'mpr_stall_pct'), 2)}% / {fmt(m('S4', tag, 'rondo_mtu', 'mpr_stall_pct'), 2)}% | "
                f"{fmt(m('S4', tag, 'rondo_mtu', 'probe_pct_of_data'), 1)}% / {fmt(m('S4', tag, 'rondo_mtu', 'probe_mb'), 1)} MB |"
            )
        lines.append("")

    if failed:
        lines += ["## Audit Failures", ""]
        for r in failed:
            lines.append(f"- `{r['suite']}` `{r['tag']}` `{r['config']}` seed={r['seed']}: {r['audit_fail_reason']}")

    rep = out_dir / "icdcs_revisions_report.md"
    rep.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return rep


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--suites", type=str, default="S1,S2,S3,S4")
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--out", type=str, default="")
    args = ap.parse_args()

    suites = {s.strip() for s in args.suites.split(",") if s.strip()}
    ns3_root = SCRIPT_DIR.parent / "ns-3.46.1"
    binary = ns3_root / "build" / "scratch" / "ns3.46.1-prb-mrc-sim-optimized"
    results_root = SCRIPT_DIR.parent / "results"
    out_dir = Path(args.out) if args.out else (SCRIPT_DIR.parent / "runs" / "PRB_ns3_icdcs_revisions")
    mat_dir = out_dir / "matrices"
    log_dir = out_dir / "fail_logs"
    mat_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    jobs, meta_lookup = build_jobs(mat_dir, suites)
    print(f"[INFO] Launching {len(jobs)} audited NS-3 runs ({sorted(suites)}) with {args.workers} workers -> {out_dir}", flush=True)

    rows = []
    done = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_one, binary, j, meta_lookup, log_dir, args.timeout) for j in jobs]
        for fut in as_completed(futs):
            r = fut.result()
            rows.append(r)
            done += 1
            if not r["audit_passed"]:
                print(f"[FAIL] {r['suite']} {r['tag']} {r['config']} s={r['seed']}: {r['audit_fail_reason']}", flush=True)
            if done % 25 == 0 or done == len(jobs):
                n_fail = sum(1 for x in rows if not x["audit_passed"])
                print(f"[PROGRESS] {done}/{len(jobs)} done (audit failures: {n_fail})", flush=True)

    rows.sort(key=lambda r: (r["suite"], r["tag"], r["config"], r["seed"]))
    fieldnames = []
    for r in rows:
        for k in r.keys():
            if k not in fieldnames:
                fieldnames.append(k)
    tag_sfx = "_".join(sorted(suites))
    csv_path = out_dir / f"icdcs_revisions_{tag_sfx}_summary.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(rows)

    rep_path = write_report(rows, out_dir)
    n_pass = sum(1 for r in rows if r["audit_passed"])
    (out_dir / f"run_meta_{tag_sfx}.json").write_text(
        json.dumps({"suites": sorted(suites), "total": len(rows), "passed": n_pass, "failed": len(rows) - n_pass}, indent=2),
        encoding="utf-8",
    )
    print(f"[DONE] {n_pass}/{len(rows)} audit PASSED. Report: {rep_path}", flush=True)


if __name__ == "__main__":
    main()
