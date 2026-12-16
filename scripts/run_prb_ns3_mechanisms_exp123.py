#!/usr/bin/env python3
"""Controlled NS-3.46.1 Mechanism Validation Suite (Experiments 1, 2, and 3).

Validates three zero-prior / algorithmic improvements to full-online PRB-Tag
at standard OCP MRC B=128 (plus B=64/256/512 Pareto guards at 100G/400G/800G):
  - Mechanism 3 (--prbDecoupleRate=1): Decoupled 2-bit rate ceiling eliminating
    slowdown + queuing double-counting, with direct switch port util/queue telemetry.
  - Mechanism 1 (--onlineCacheMode=qp): Persistent-QP zero-prior online cache
    with Ring Step 1..30 learning curve, Early/Warm mice split, and mid-run
    cache freshness control.
  - Mechanism 2 (--onlineCacheMode=nic): NIC-local M-entry shared source-ToR
    uplink rate/health table with cross-flow NIC liveness guard and Agg-Core
    zero-collateral-damage negative controls.
"""

import argparse
import csv
import json
import math
import random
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

RE_ALIAS_FULL = re.compile(
    r"ASPRAY_ALIAS_END src (\d+) dst (\d+) mode (\S+) fail_open (\d+) "
    r"inflight_end (\d+) seq_map_end (\d+) conservation_error_bytes (\d+) "
    r"r_floor_us ([0-9.eE+-]+) first_slow_detect_us ([0-9.eE+-]+)"
)
RE_RING_STEPS = re.compile(
    r"NS3_BARRIER_RING_STEPS phase (\d+) steps (\d+) max_us (\S+) mean_us (\S+)"
)
RE_PORT_STATS = re.compile(
    r"NS3_PORT_STATS slow_ports (\d+) slow_tx_bytes (\d+) slow_util_pct ([0-9.eE+-]+) "
    r"slow_q_mean ([0-9.eE+-]+) slow_q_p50 ([0-9.eE+-]+) slow_q_p99 ([0-9.eE+-]+) "
    r"fast_ports (\d+) fast_tx_bytes (\d+) fast_util_pct ([0-9.eE+-]+) "
    r"fast_q_mean ([0-9.eE+-]+) fast_q_p50 ([0-9.eE+-]+) fast_q_p99 ([0-9.eE+-]+)"
)

# Canonical configuration presets (label -> (policy, extra CLI flags))
CONFIGS = {
    "prb_old": ("prb_tag", ["--onlineCacheMode=off", "--prbDecoupleRate=0"]),
    "prb_dec": ("prb_tag", ["--onlineCacheMode=off", "--prbDecoupleRate=1"]),
    "prb_qp": ("prb_tag", ["--onlineCacheMode=qp", "--prbDecoupleRate=1"]),
    "prb_nic": ("prb_tag", ["--onlineCacheMode=nic", "--prbDecoupleRate=1"]),
    "prb_online_id": ("prb_tag_online", ["--onlineCacheMode=off", "--prbDecoupleRate=0"]),
    "prb_preloaded": ("prb_tag_preloaded", ["--prbDecoupleRate=1"]),
    "wcmp_phys": ("wcmp_phys", []),
    "reps_official": ("reps_official", []),
    "rondo": ("rondo", []),
    "laps_joint": ("laps_joint", []),
}


def make_group_poisson_1024(path: Path, seed: int, group_size: int = 16):
    """1,024-flow Poisson mixed workload (50% mice 32-64KB, 30% med, 20% elephant)
    communicating within 8 cross-ToR 16-host job groups (realistic persistent-QP working set)."""
    rng = random.Random(seed * 97 + 11)
    num_groups = 128 // group_size
    groups = [[g + num_groups * p for p in range(group_size)] for g in range(num_groups)]
    host_group = {}
    for g_idx, members in enumerate(groups):
        for h in members:
            host_group[h] = g_idx

    conns = []
    n_flows = 1024
    mean_iat_us = 1500.0 / n_flows
    t_us = 0.0
    for fid in range(1, n_flows + 1):
        t_us += rng.expovariate(1.0 / mean_iat_us)
        s = rng.randrange(128)
        peers = [h for h in groups[host_group[s]] if h != s]
        d = rng.choice(peers)
        u = rng.random()
        if u < 0.50:
            sz = rng.choice([32000, 48000, 64000])
            cls = "mice"
        elif u < 0.80:
            sz = rng.choice([256000, 512000, 1024000])
            cls = "med"
        else:
            sz = rng.choice([2000000, 3000000, 4000000])
            cls = "elephant"
        conns.append((s, d, fid, t_us, sz, cls))
    return base._write_cm(path, 128, conns)


def run_mech_job(binary: Path, job: dict, meta_lookup: dict, log_dir: Path, timeout: int):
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

    topo_m = base.RE_TOPO.search(stdout)
    sc_m = base.RE_SCENARIO.search(stdout)
    trig_us = int(sc_m.group(8)) if sc_m else 0
    end_trig_us = int(sc_m.group(9)) if sc_m else 0

    fcts, ooos, flow_gps = [], [], []
    stall_us_list, stall_ev_list = [], []
    class_fcts = defaultdict(list)
    early_mice_fcts, warm_mice_fcts = [], []
    post_fault_fcts, post_fault_mice_fcts = [], []
    during_bh_fcts, post_rec_fcts = [], []
    post_fault_rtx = 0
    during_bh_rtx = 0

    min_start_us = None
    max_end_us = 0.0
    total_delivered_bytes = 0
    odrops = new_tot = rtx_tot = acks_tot = dup_acks_tot = dup_nacks_tot = dup_data_tot = nacks_tot = stall_blocked_tot = 0
    e2e_deliv_err_max = 0

    for m in base.RE_FLOW.finditer(stdout):
        fid = int(m.group(3))
        end_t = float(m.group(4))
        new_tot += int(m.group(7))
        f_rtx = int(m.group(8))
        rtx_tot += f_rtx
        acks_tot += int(m.group(9))
        nacks_tot += int(m.group(10))
        max_ooo = int(m.group(13))
        odrops += int(m.group(14))
        stall_ev_list.append(int(m.group(18)))
        stall_blocked_tot += int(m.group(19))
        stall_us_list.append(float(m.group(20)))
        start_us = float(m.group(21))
        fbytes = int(m.group(22))
        dup_acks_tot += int(m.group(23))
        dup_nacks_tot += int(m.group(24))
        dup_data_tot += int(m.group(25))
        deliv_bytes = int(m.group(26))
        deliv_err = int(m.group(27))

        total_delivered_bytes += deliv_bytes
        e2e_deliv_err_max = max(e2e_deliv_err_max, deliv_err)
        if min_start_us is None or start_us < min_start_us:
            min_start_us = start_us
        if end_t > max_end_us:
            max_end_us = end_t

        dur = max(0.1, end_t - start_us)
        fcts.append(dur)
        ooos.append(max_ooo)
        flow_gps.append((fbytes * 8.0) / (dur * 1000.0))
        cls = meta[fid][2] if (not is_barrier and fid in meta) else "collective"
        class_fcts[cls].append(dur)

        if cls == "mice":
            if start_us < 750.0:
                early_mice_fcts.append(dur)
            else:
                warm_mice_fcts.append(dur)
        if trig_us > 0:
            if start_us >= float(trig_us):
                post_fault_fcts.append(dur)
                post_fault_rtx += f_rtx
                if cls == "mice":
                    post_fault_mice_fcts.append(dur)
            if end_trig_us > trig_us:
                if float(trig_us) <= start_us < float(end_trig_us):
                    during_bh_fcts.append(dur)
                    during_bh_rtx += f_rtx
                elif start_us >= float(end_trig_us) + 50.0:
                    post_rec_fcts.append(dur)

    cerr_max = 0
    fail_open_sum = 0
    detect_vals = []
    for m in RE_ALIAS_FULL.finditer(stdout):
        fail_open_sum += int(m.group(4))
        cerr_max = max(cerr_max, int(m.group(7)))
        d_us = float(m.group(9))
        if d_us >= 0.0:
            detect_vals.append(d_us)

    fm = base.RE_FABRIC.search(stdout)
    ecn_m = int(fm.group(1)) if fm else 0
    trim_m = int(fm.group(2)) if fm else 0
    qdrop_m = int(fm.group(3)) if fm else 0
    bh_m = int(fm.group(4)) if fm else 0

    pm = RE_PORT_STATS.search(stdout)
    port_stats = {}
    if pm:
        port_stats = {
            "slow_ports": int(pm.group(1)),
            "slow_tx_bytes": int(pm.group(2)),
            "slow_util_pct": float(pm.group(3)),
            "slow_q_mean": float(pm.group(4)),
            "slow_q_p50": float(pm.group(5)),
            "slow_q_p99": float(pm.group(6)),
            "fast_ports": int(pm.group(7)),
            "fast_tx_bytes": int(pm.group(8)),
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
        "exp": job["exp"],
        "tag": job["tag"],
        "config": job["config"],
        "policy": job["policy"],
        "scenario": job["scenario"],
        "workload": job.get("workload", "matrix"),
        "link_gbps": job.get("link_gbps", 100),
        "ooo_cap": job.get("ooo_cap", 128),
        "cc_mode": job.get("cc_mode", "nscc"),
        "fault_trigger_us": trig_us,
        "fault_end_us": end_trig_us,
        "seed": job["seed"],
        "exit_code": rc,
        "completed": len(fcts),
        "expected": job["expected"],
        "completion_pct": 100.0 * len(fcts) / job["expected"] if job["expected"] else 0.0,
        "makespan_us": makespan_us,
        "fct_p50_us": base.percentile(fcts, 0.50),
        "fct_p99_us": base.percentile(fcts, 0.99),
        "mice_p99_us": base.percentile(class_fcts.get("mice", []), 0.99),
        "early_mice_p99_us": base.percentile(early_mice_fcts, 0.99),
        "warm_mice_p99_us": base.percentile(warm_mice_fcts, 0.99),
        "eleph_p99_us": base.percentile(class_fcts.get("elephant", []), 0.99),
        "post_fault_p99_us": base.percentile(post_fault_fcts, 0.99),
        "post_fault_mice_p99_us": base.percentile(post_fault_mice_fcts, 0.99),
        "post_fault_rtx": post_fault_rtx,
        "during_bh_p99_us": base.percentile(during_bh_fcts, 0.99),
        "during_bh_rtx": during_bh_rtx,
        "post_rec_p99_us": base.percentile(post_rec_fcts, 0.99),
        "agg_goodput_gbps": agg_goodput_gbps,
        "ooo_p99_pkts": base.percentile(ooos, 0.99),
        "ooo_buf_drops": odrops,
        "new_packets": new_tot,
        "rtx_packets": rtx_tot,
        "dup_acks": dup_acks_tot,
        "mpr_stall_pct": stall_pct,
        "fail_open": fail_open_sum,
        "conservation_error_max": cerr_max,
        "e2e_delivery_error_max": e2e_deliv_err_max,
        "ecn_marked": ecn_m,
        "trimmed": trim_m,
        "queue_drops": qdrop_m,
        "blackhole_drops": bh_m,
        "detect_count": len(detect_vals),
        "first_slow_detect_mean_us": statistics.mean(detect_vals) if detect_vals else None,
        "first_slow_detect_p90_us": base.percentile(detect_vals, 0.90) if detect_vals else None,
        "base_rtt_us": float(topo_m.group(5)) if topo_m else None,
        "true_bdp_bytes": int(topo_m.group(6)) if topo_m else None,
        **port_stats,
    }

    if is_barrier:
        phases = {}
        for bm in base.RE_BARRIER_PHASE.finditer(stdout):
            pid = int(bm.group(1))
            phases[pid] = float(bm.group(10))
        bs = base.RE_BARRIER_SUM.search(stdout)
        phases_done = int(bs.group(2)) if bs else 0
        res["barrier_phases_completed"] = phases_done
        if phases_done == 4 and all(p in phases for p in (1, 2, 3, 4)):
            res["w4b_phase1_us"] = phases[1]
            res["w4b_phase2_us"] = phases[2]
            res["w4b_phase3_us"] = phases[3]
            res["w4b_phase4_us"] = phases[4]
            res["w4b_total_cct_us"] = float(bs.group(1))
            res["primary_metric_us"] = float(bs.group(1))
        else:
            res["primary_metric_us"] = None

        for rm in RE_RING_STEPS.finditer(stdout):
            pid = int(rm.group(1))
            max_vals = [float(x) for x in rm.group(3).split(",")]
            mean_vals = [float(x) for x in rm.group(4).split(",")]
            for st_idx in (1, 2, 3, 5, 10, 15, 20, 30):
                if st_idx <= len(max_vals):
                    res[f"p{pid}_s{st_idx}_max_us"] = max_vals[st_idx - 1]
                    res[f"p{pid}_s{st_idx}_mean_us"] = mean_vals[st_idx - 1]
    else:
        res["primary_metric_us"] = res["fct_p99_us"]

    # Hard audit gate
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

    def get_perm(nodes: int, seed: int, flow_bytes: int, label: str):
        p = mat_dir / f"perm_{label}_n{nodes}_s{seed}.cm"
        if str(p) not in meta_lookup:
            n, meta = base.make_perm_matrix(p, nodes, seed, flow_bytes)
            meta_lookup[str(p)] = meta
            meta_lookup[str(p) + ":n"] = n
        return str(p), meta_lookup[str(p) + ":n"]

    def get_group_poisson(seed: int):
        p = mat_dir / f"w4a_group16_s{seed}.cm"
        if str(p) not in meta_lookup:
            n, meta = make_group_poisson_1024(p, seed, group_size=16)
            meta_lookup[str(p)] = meta
            meta_lookup[str(p) + ":n"] = n
        return str(p), meta_lookup[str(p) + ":n"]

    def add_group(exp, tag, cfgs, seeds, **kwargs):
        for s in seeds:
            for cfg_name in cfgs:
                pol, extra_cfg = CONFIGS[cfg_name]
                j = dict(kwargs)
                j["exp"] = exp
                j["tag"] = tag
                j["config"] = cfg_name
                j["policy"] = pol
                j["seed"] = s
                j["extra"] = list(kwargs.get("extra", [])) + list(extra_cfg)
                if j.get("workload", "matrix") == "matrix":
                    m_kind = j.pop("matrix_kind")
                    if m_kind == "perm_100g":
                        mat, n = get_perm(128, s, base.PERM_FLOW_BYTES, "100g")
                    elif m_kind == "perm_400g":
                        mat, n = get_perm(128, s, 8_000_000, "400g")
                    elif m_kind == "perm_800g":
                        mat, n = get_perm(128, s, 16_000_000, "800g")
                    elif m_kind == "w4a_group16":
                        mat, n = get_group_poisson(s)
                    else:
                        raise ValueError(m_kind)
                    j["matrix"] = mat
                    j["expected"] = n
                else:
                    j["expected"] = 11520
                jobs.append(j)

    s10 = list(range(13, 15)) if quick else list(range(13, 23))
    s5 = list(range(13, 15)) if quick else list(range(13, 18))

    # =========================================================================
    # EXPERIMENT 3: Decoupled 2-bit Rate Ceiling + Port Queue/Util Diagnostics
    # =========================================================================
    # 3A: Benefit Group (100G Bidirectional + Dynamic Degradation)
    add_group("Exp3", "Exp3_E1_Bidir_B064_nscc",
              ["prb_old", "prb_dec", "prb_online_id", "prb_preloaded"], s10,
              matrix_kind="perm_100g", scenario="cap25_p25", ooo_cap=64,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=64)
    add_group("Exp3", "Exp3_E1_Bidir_B128_nscc",
              ["prb_old", "prb_dec", "prb_online_id", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"], s10,
              matrix_kind="perm_100g", scenario="cap25_p25", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)
    add_group("Exp3", "Exp3_E1_Bidir_B256_nscc",
              ["prb_old", "prb_dec", "prb_online_id", "wcmp_phys", "reps_official", "laps_joint"], s10,
              matrix_kind="perm_100g", scenario="cap25_p25", ooo_cap=256,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)
    add_group("Exp3", "Exp3_E6_Bidir_B064_fixed50",
              ["prb_old", "prb_dec", "prb_online_id"], s10,
              matrix_kind="perm_100g", scenario="cap25_p25", ooo_cap=64,
              cc_mode="fixed", cwnd=50)
    add_group("Exp3", "Exp3_E3_S5_Degrade_B128",
              ["prb_old", "prb_dec", "prb_online_id"], s10,
              matrix_kind="perm_100g", scenario="dyn_degrade", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)

    # 3B: No-Regression Pareto Guard (100G Source-Only + 400G + 800G)
    add_group("Exp3", "Exp3_Src_B128_fixed50",
              ["prb_old", "prb_dec", "prb_online_id", "wcmp_phys"], s10,
              matrix_kind="perm_100g", scenario="src_tor_cap25_p25", ooo_cap=128,
              cc_mode="fixed", cwnd=50)
    add_group("Exp3", "Exp3_400G_cap25_B256",
              ["prb_old", "prb_dec", "prb_online_id"], s5,
              matrix_kind="perm_400g", scenario="cap25_p25", link_gbps=400, ooo_cap=256,
              cc_mode="nscc", cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30)
    add_group("Exp3", "Exp3_400G_dynDeg_B128",
              ["prb_old", "prb_dec", "prb_online_id"], s5,
              matrix_kind="perm_400g", scenario="dyn_degrade", link_gbps=400, ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=32, cc_max_cwnd=256, queue_pkts=400, tor_down_q=2000, ecn_pkts=30)
    add_group("Exp3", "Exp3_800G_cap25_B256",
              ["prb_old", "prb_dec", "prb_online_id"], s5,
              matrix_kind="perm_800g", scenario="cap25_p25", link_gbps=800, ooo_cap=256,
              cc_mode="nscc", cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)
    add_group("Exp3", "Exp3_800G_cap25_B512",
              ["prb_old", "prb_dec", "prb_online_id"], s5,
              matrix_kind="perm_800g", scenario="cap25_p25", link_gbps=800, ooo_cap=512,
              cc_mode="nscc", cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)
    add_group("Exp3", "Exp3_800G_dynDeg_B256",
              ["prb_old", "prb_dec", "prb_online_id"], s5,
              matrix_kind="perm_800g", scenario="dyn_degrade", link_gbps=800, ooo_cap=256,
              cc_mode="nscc", cc_init_cwnd=64, cc_max_cwnd=512, queue_pkts=600, tor_down_q=3000, ecn_pkts=60)

    # =========================================================================
    # EXPERIMENT 1: Persistent-QP Zero-Prior Online Cache + Freshness Control
    # =========================================================================
    add_group("Exp1", "Exp1_W4b_B128_cap25",
              ["prb_old", "prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"], s10,
              workload="ai_collective_barrier", scenario="cap25_p25", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)
    add_group("Exp1", "Exp1_W4a_Group_B128_cap25",
              ["prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"], s5,
              matrix_kind="w4a_group16", scenario="cap25_p25", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)
    add_group("Exp1", "Exp1_W4b_B128_MidDegrade850",
              ["prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "rondo", "laps_joint"], s5,
              workload="ai_collective_barrier", scenario="dyn_degrade", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128, fault_jitter=False,
              extra=["--faultTriggerUs=850"])

    # =========================================================================
    # EXPERIMENT 2: NIC-Shared M-Entry Table + Agg-Core Zero Collateral Damage
    # =========================================================================
    add_group("Exp2", "Exp2_W4a_Group_MidDegrade500",
              ["prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "rondo", "laps_joint"], s5,
              matrix_kind="w4a_group16", scenario="dyn_degrade", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128, fault_jitter=False,
              extra=["--faultTriggerUs=500"])
    add_group("Exp2", "Exp2_W4a_Group_MidBlackhole500",
              ["prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"], s5,
              matrix_kind="w4a_group16", scenario="dyn_blackhole", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128, fault_jitter=False,
              extra=["--faultTriggerUs=500"])
    add_group("Exp2", "Exp2_W4b_B128_MidBlackhole850",
              ["prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "rondo", "laps_joint"], s5,
              workload="ai_collective_barrier", scenario="dyn_blackhole", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128, fault_jitter=False,
              extra=["--faultTriggerUs=850"])
    # Negative / Zero-Collateral-Damage Controls (Upper-tier Agg-Core faults!)
    add_group("Exp2", "Exp2_Neg_AggCap25_B128",
              ["prb_dec", "prb_qp", "prb_nic", "wcmp_phys", "laps_joint"], s10,
              matrix_kind="perm_100g", scenario="agg_cap25_p25", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)
    add_group("Exp2", "Exp2_Neg_AggBlackhole_B128",
              ["prb_dec", "prb_qp", "prb_nic", "wcmp_phys", "laps_joint"], s10,
              matrix_kind="perm_100g", scenario="agg_dyn_blackhole", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128)
    add_group("Exp2", "Exp2_Neg_W4a_AggBlackhole500",
              ["prb_dec", "prb_qp", "prb_nic", "wcmp_phys", "laps_joint"], s5,
              matrix_kind="w4a_group16", scenario="agg_dyn_blackhole", ooo_cap=128,
              cc_mode="nscc", cc_init_cwnd=16, cc_max_cwnd=128, fault_jitter=False,
              extra=["--faultTriggerUs=500"])

    return jobs, meta_lookup


def paired_diff_ci(rows, tag, cfg_a, cfg_b, metric="primary_metric_us"):
    """Computes paired mean(cfg_b - cfg_a) and 95% t-CI (positive => cfg_a is faster)."""
    by_seed = defaultdict(dict)
    for r in rows:
        if r["tag"] == tag and r["audit_passed"] and r.get(metric) is not None:
            by_seed[r["seed"]][r["config"]] = float(r[metric])
    diffs = []
    for s in sorted(by_seed):
        if cfg_a in by_seed[s] and cfg_b in by_seed[s]:
            diffs.append(by_seed[s][cfg_b] - by_seed[s][cfg_a])
    return len(diffs), base.mean_ci95(diffs)


def fmt(v, nd=1):
    return "-" if v is None else f"{v:.{nd}f}"


def write_report(rows, out_dir: Path):
    passed = [r for r in rows if r["audit_passed"]]
    failed = [r for r in rows if not r["audit_passed"]]

    by_tag_cfg = defaultdict(list)
    for r in passed:
        by_tag_cfg[(r["tag"], r["config"])].append(r)

    def m_stat(tag, cfg, key):
        vals = [float(r[key]) for r in by_tag_cfg.get((tag, cfg), []) if r.get(key) is not None]
        return statistics.mean(vals) if vals else None

    lines = [
        "# NS-3.46.1 Mechanism Validation Report (Experiments 1, 2, and 3)",
        "",
        f"- **Generated (UTC)**: `{datetime.now(timezone.utc).strftime('%Y-%m-%d %H:%M:%S')}`",
        f"- **Total runs**: `{len(rows)}` | **Hard-audit PASS**: `{len(passed)}` | **FAIL**: `{len(failed)}`",
        f"- **Invariants across passed runs**: `conservation_error_max == 0 B`, `e2e_delivery_error_max == 0 B`, `ooo_buf_drops == 0`, `queue_drops == 0`, `rtx == 0 => dup_acks == 0`.",
        "",
    ]

    # =========================================================================
    # SECTION 1: EXPERIMENT 3 (Decoupled Rate Ceiling + Port Queue/Util)
    # =========================================================================
    lines += [
        "## Experiment 3 — Decoupled 2-Bit Rate Ceiling (`--prbDecoupleRate=1`) & Port Queue/Util Telemetry",
        "",
        "### 3A. Main Results (Old `maxWeight * congRatio` vs Decoupled `min(maxWeight, congRatio)` vs ID-Only)",
        "",
        "| Regime | `prb_old` (us) | `prb_dec` (us) | `prb_online_id` (us) | Paired Gain `old->dec` [95% CI] | Slow Port Util% (`old`->`dec`) | Slow Q p99 pkts (`old`->`dec`) |",
        "|---|---:|---:|---:|---|---:|---:|",
    ]
    exp3_tags = [
        "Exp3_E1_Bidir_B064_nscc", "Exp3_E1_Bidir_B128_nscc", "Exp3_E1_Bidir_B256_nscc",
        "Exp3_E6_Bidir_B064_fixed50", "Exp3_E3_S5_Degrade_B128", "Exp3_Src_B128_fixed50",
        "Exp3_400G_cap25_B256", "Exp3_400G_dynDeg_B128",
        "Exp3_800G_cap25_B256", "Exp3_800G_cap25_B512", "Exp3_800G_dynDeg_B256",
    ]
    for tag in exp3_tags:
        v_old = m_stat(tag, "prb_old", "primary_metric_us")
        v_dec = m_stat(tag, "prb_dec", "primary_metric_us")
        v_id = m_stat(tag, "prb_online_id", "primary_metric_us")
        n_p, (dm, dlo, dhi) = paired_diff_ci(rows, tag, "prb_dec", "prb_old")
        ci_s = f"{dm:+.1f} [{dlo:+.1f}, {dhi:+.1f}] (n={n_p})" if dm is not None else "-"
        su_o, su_d = m_stat(tag, "prb_old", "slow_util_pct"), m_stat(tag, "prb_dec", "slow_util_pct")
        sq_o, sq_d = m_stat(tag, "prb_old", "slow_q_p99"), m_stat(tag, "prb_dec", "slow_q_p99")
        lines.append(
            f"| `{tag}` | {fmt(v_old)} | **{fmt(v_dec)}** | {fmt(v_id)} | {ci_s} | {fmt(su_o)} -> {fmt(su_d)} | {fmt(sq_o)} -> {fmt(sq_d)} |"
        )

    lines += [
        "",
        "### 3B. Direct Switch-Port Queue & Utilization Evidence at `B=128` and Zero-Stall `B=256` (Reviewer 3 Question)",
        "",
        "| Regime | Config | p99 FCT (us) | MPR Stall% | Slow Port Util% | Fast Port Util% | Slow Q Mean / p50 / p99 (pkts) | Fast Q Mean / p50 / p99 (pkts) |",
        "|---|---|---:|---:|---:|---:|---|---|",
    ]
    for tag in ("Exp3_E1_Bidir_B128_nscc", "Exp3_E1_Bidir_B256_nscc"):
        for cfg in ("prb_dec", "prb_old", "prb_online_id", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"):
            if (tag, cfg) not in by_tag_cfg:
                continue
            lines.append(
                f"| `{tag}` | `{cfg}` | {fmt(m_stat(tag, cfg, 'primary_metric_us'))} | {fmt(m_stat(tag, cfg, 'mpr_stall_pct'), 2)}% "
                f"| {fmt(m_stat(tag, cfg, 'slow_util_pct'))}% | {fmt(m_stat(tag, cfg, 'fast_util_pct'))}% "
                f"| {fmt(m_stat(tag, cfg, 'slow_q_mean'))} / {fmt(m_stat(tag, cfg, 'slow_q_p50'))} / {fmt(m_stat(tag, cfg, 'slow_q_p99'))} "
                f"| {fmt(m_stat(tag, cfg, 'fast_q_mean'))} / {fmt(m_stat(tag, cfg, 'fast_q_p50'))} / {fmt(m_stat(tag, cfg, 'fast_q_p99'))} |"
            )

    # =========================================================================
    # SECTION 2: EXPERIMENT 1 (Persistent-QP Zero-Prior Online Cache)
    # =========================================================================
    lines += [
        "",
        "## Experiment 1 — Persistent-QP Zero-Prior Online Cache (`--onlineCacheMode=qp`) & Freshness Control",
        "",
        "### 1A. W4b 4-Phase Synchronous-Barrier AI Collective at Standard `B=128` (`cap25_p25`, 10 seeds)",
        "",
        "| Config | Total CCT (us) | P1 A2A (us) | P2 Ring-30 (us) | P3 A2A (us) | P4 Ring-30 (us) | Slow Q Mean / p99 | Paired vs `wcmp_phys` [95% CI] |",
        "|---|---:|---:|---:|---:|---:|---|---|",
    ]
    for cfg in ("prb_old", "prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"):
        tag = "Exp1_W4b_B128_cap25"
        if (tag, cfg) not in by_tag_cfg:
            continue
        n_p, (dm, dlo, dhi) = paired_diff_ci(rows, tag, cfg, "wcmp_phys")
        ci_s = "ref" if cfg == "wcmp_phys" else (f"{dm:+.1f} [{dlo:+.1f}, {dhi:+.1f}]" if dm is not None else "-")
        lines.append(
            f"| `{cfg}` | **{fmt(m_stat(tag, cfg, 'w4b_total_cct_us'))}** | {fmt(m_stat(tag, cfg, 'w4b_phase1_us'))} "
            f"| {fmt(m_stat(tag, cfg, 'w4b_phase2_us'))} | {fmt(m_stat(tag, cfg, 'w4b_phase3_us'))} "
            f"| {fmt(m_stat(tag, cfg, 'w4b_phase4_us'))} "
            f"| {fmt(m_stat(tag, cfg, 'slow_q_mean'))} / {fmt(m_stat(tag, cfg, 'slow_q_p99'))} | {ci_s} |"
        )

    lines += [
        "",
        "### 1A-Curve. Phase-2 Ring-30 Per-Step Max CCT Convergence (`Step 1 -> Step 30`, us)",
        "",
        "| Config | Step 1 | Step 2 | Step 3 | Step 5 | Step 10 | Step 20 | Step 30 |",
        "|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for cfg in ("prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "rondo", "laps_joint"):
        tag = "Exp1_W4b_B128_cap25"
        if (tag, cfg) not in by_tag_cfg:
            continue
        vals = [fmt(m_stat(tag, cfg, f"p2_s{k}_max_us")) for k in (1, 2, 3, 5, 10, 20, 30)]
        lines.append(f"| `{cfg}` | " + " | ".join(vals) + " |")

    lines += [
        "",
        "### 1B. W4a 16-Peer Poisson Mixed Workload (`B=128`, `cap25_p25`) — Early vs Warm Mice p99",
        "",
        "| Config | Overall p99 (us) | All Mice p99 (us) | Early Mice `<750us` (us) | Warm Mice `>=750us` (us) | Elephant p99 (us) | Slow Detect Mean (us) |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for cfg in ("prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"):
        tag = "Exp1_W4a_Group_B128_cap25"
        if (tag, cfg) not in by_tag_cfg:
            continue
        lines.append(
            f"| `{cfg}` | {fmt(m_stat(tag, cfg, 'fct_p99_us'))} | {fmt(m_stat(tag, cfg, 'mice_p99_us'))} "
            f"| {fmt(m_stat(tag, cfg, 'early_mice_p99_us'))} | **{fmt(m_stat(tag, cfg, 'warm_mice_p99_us'))}** "
            f"| {fmt(m_stat(tag, cfg, 'eleph_p99_us'))} | {fmt(m_stat(tag, cfg, 'first_slow_detect_mean_us'))} |"
        )

    lines += [
        "",
        "### 1C. Cache Freshness Control — `W4b B=128` Mid-Phase-2 Degradation (`dyn_degrade` at `850 us`)",
        "",
        "| Config | Total CCT (us) | P1 A2A | P2 Ring (fault @850us) | P3 A2A | P4 Ring | Paired vs `prb_preloaded` [95% CI] | Paired vs `wcmp_phys` [95% CI] |",
        "|---|---:|---:|---:|---:|---:|---|---|",
    ]
    for cfg in ("prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "rondo", "laps_joint"):
        tag = "Exp1_W4b_B128_MidDegrade850"
        if (tag, cfg) not in by_tag_cfg:
            continue
        _, (dm_p, dlo_p, dhi_p) = paired_diff_ci(rows, tag, cfg, "prb_preloaded")
        _, (dm_w, dlo_w, dhi_w) = paired_diff_ci(rows, tag, cfg, "wcmp_phys")
        ci_p = "ref" if cfg == "prb_preloaded" else (f"{dm_p:+.1f} [{dlo_p:+.1f}, {dhi_p:+.1f}]" if dm_p is not None else "-")
        ci_w = "ref" if cfg == "wcmp_phys" else (f"{dm_w:+.1f} [{dlo_w:+.1f}, {dhi_w:+.1f}]" if dm_w is not None else "-")
        lines.append(
            f"| `{cfg}` | **{fmt(m_stat(tag, cfg, 'w4b_total_cct_us'))}** | {fmt(m_stat(tag, cfg, 'w4b_phase1_us'))} "
            f"| {fmt(m_stat(tag, cfg, 'w4b_phase2_us'))} | {fmt(m_stat(tag, cfg, 'w4b_phase3_us'))} "
            f"| {fmt(m_stat(tag, cfg, 'w4b_phase4_us'))} | {ci_p} | {ci_w} |"
        )

    # =========================================================================
    # SECTION 3: EXPERIMENT 2 (NIC-Shared M-Entry Table + Agg-Core Safety)
    # =========================================================================
    lines += [
        "",
        "## Experiment 2 — NIC-Shared `M`-Entry Source Uplink Table (`--onlineCacheMode=nic`) & Agg-Core Safety",
        "",
        "### 2A & 2B. Runtime Source-ToR Faults Across Concurrent QPs (`W4a_Group` @ `500 us` & `W4b` @ `850 us`)",
        "",
        "| Regime | Config | Primary p99/CCT (us) | Post-Fault p99 (us) | Post-Fault Mice p99 | During-BH p99 / Post-Rec p99 | Total RTX | Post-Fault RTX | Slow Detect Mean (us) |",
        "|---|---|---:|---:|---:|---|---:|---:|---:|",
    ]
    for tag in ("Exp2_W4a_Group_MidDegrade500", "Exp2_W4a_Group_MidBlackhole500", "Exp2_W4b_B128_MidBlackhole850"):
        for cfg in ("prb_dec", "prb_qp", "prb_nic", "prb_preloaded", "wcmp_phys", "reps_official", "rondo", "laps_joint"):
            if (tag, cfg) not in by_tag_cfg:
                continue
            lines.append(
                f"| `{tag}` | `{cfg}` | **{fmt(m_stat(tag, cfg, 'primary_metric_us'))}** "
                f"| {fmt(m_stat(tag, cfg, 'post_fault_p99_us'))} | {fmt(m_stat(tag, cfg, 'post_fault_mice_p99_us'))} "
                f"| {fmt(m_stat(tag, cfg, 'during_bh_p99_us'))} / {fmt(m_stat(tag, cfg, 'post_rec_p99_us'))} "
                f"| {fmt(m_stat(tag, cfg, 'rtx_packets'), 0)} | {fmt(m_stat(tag, cfg, 'post_fault_rtx'), 0)} "
                f"| {fmt(m_stat(tag, cfg, 'first_slow_detect_mean_us'))} |"
            )

    lines += [
        "",
        "### 2C. Paired `prb_qp` -> `prb_nic` Gains on Runtime Faults",
        "",
        "| Regime | Metric | `prb_qp` | `prb_nic` | Paired Gain `qp->nic` [95% CI] |",
        "|---|---|---:|---:|---|",
    ]
    for tag, metric in [
        ("Exp1_W4b_B128_MidDegrade850", "w4b_total_cct_us"),
        ("Exp2_W4a_Group_MidDegrade500", "post_fault_mice_p99_us"),
        ("Exp2_W4a_Group_MidDegrade500", "fct_p99_us"),
        ("Exp2_W4a_Group_MidBlackhole500", "during_bh_p99_us"),
        ("Exp2_W4a_Group_MidBlackhole500", "post_fault_mice_p99_us"),
        ("Exp2_W4a_Group_MidBlackhole500", "post_fault_rtx"),
        ("Exp2_W4b_B128_MidBlackhole850", "w4b_total_cct_us"),
    ]:
        n_p, (dm, dlo, dhi) = paired_diff_ci(rows, tag, "prb_nic", "prb_qp", metric=metric)
        lines.append(
            f"| `{tag}` | `{metric}` | {fmt(m_stat(tag, 'prb_qp', metric))} | **{fmt(m_stat(tag, 'prb_nic', metric))}** "
            f"| {dm:+.1f} [{dlo:+.1f}, {dhi:+.1f}] (n={n_p}) |" if dm is not None else
            f"| `{tag}` | `{metric}` | - | - | - |"
        )

    lines += [
        "",
        "### 2D. Negative / Zero-Collateral-Damage Safety Controls (Upper-Tier Agg-Core Faults at `B=128`)",
        "",
        "| Regime | `prb_dec` (us) | `prb_qp` (us) | `prb_nic` (us) | `wcmp_phys` (us) | `laps_joint` (us) | Paired `qp->nic` [95% CI] |",
        "|---|---:|---:|---:|---:|---:|---|",
    ]
    for tag in ("Exp2_Neg_AggCap25_B128", "Exp2_Neg_AggBlackhole_B128", "Exp2_Neg_W4a_AggBlackhole500"):
        n_p, (dm, dlo, dhi) = paired_diff_ci(rows, tag, "prb_nic", "prb_qp")
        ci_s = f"{dm:+.2f} [{dlo:+.2f}, {dhi:+.2f}] (n={n_p})" if dm is not None else "-"
        lines.append(
            f"| `{tag}` | {fmt(m_stat(tag, 'prb_dec', 'primary_metric_us'))} "
            f"| {fmt(m_stat(tag, 'prb_qp', 'primary_metric_us'))} "
            f"| **{fmt(m_stat(tag, 'prb_nic', 'primary_metric_us'))}** "
            f"| {fmt(m_stat(tag, 'wcmp_phys', 'primary_metric_us'))} "
            f"| {fmt(m_stat(tag, 'laps_joint', 'primary_metric_us'))} | {ci_s} |"
        )

    (out_dir / "mechanisms_exp123_report.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=str(SCRIPT_DIR.parent / "ns-3.46.1/build/scratch/ns3.46.1-prb-mrc-sim-optimized"))
    ap.add_argument("--out-dir", default=str(SCRIPT_DIR.parent / "runs/PRB_ns3_mechanisms_exp123"))
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--quick", action="store_true")
    args = ap.parse_args()

    binary = Path(args.binary).resolve()
    out_dir = Path(args.out_dir).resolve()
    mat_dir = out_dir / "matrices"
    log_dir = out_dir / "logs"
    mat_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    jobs, meta_lookup = build_jobs(mat_dir, quick=args.quick)
    print(f"[EXP123] Launching {len(jobs)} audited NS-3 runs across {args.workers} workers -> {out_dir}", flush=True)

    rows = []
    done = 0
    failed = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_mech_job, binary, j, meta_lookup, log_dir, args.timeout) for j in jobs]
        for fut in as_completed(futs):
            r = fut.result()
            rows.append(r)
            done += 1
            if not r["audit_passed"]:
                failed += 1
                print(f"[AUDIT FAIL] {r['tag']} {r['config']} s{r['seed']}: {r['audit_fail_reason']}", flush=True)
            if done % 50 == 0 or done == len(jobs):
                print(f"[PROGRESS] {done}/{len(jobs)} completed (audit_fail={failed})", flush=True)

    rows.sort(key=lambda r: (r["exp"], r["tag"], r["config"], r["seed"]))
    all_keys = []
    seen = set()
    for r in rows:
        for k in r.keys():
            if k not in seen:
                seen.add(k)
                all_keys.append(k)

    csv_path = out_dir / "mechanisms_exp123_summary.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=all_keys)
        w.writeheader()
        w.writerows(rows)

    write_report(rows, out_dir)
    print(f"[DONE] {len(rows)} total | {len(rows)-failed} PASS | {failed} FAIL -> {out_dir / 'mechanisms_exp123_report.md'}", flush=True)


if __name__ == "__main__":
    main()
