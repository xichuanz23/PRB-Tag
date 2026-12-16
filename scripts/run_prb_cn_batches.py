#!/usr/bin/env python3
"""PRB-Tag Computer Networks Journal Revision Audited Experiment Runner.

Executes locked-binary ns-3.46.1 batches directly from config/prb_cn_schedule_20261214.csv
plus Step 3 B3/B4 tx_seq verification and supplementary same-binary co-runs:

  - S3_B3B4 : 60 runs (B3 A->B->A & B4 4-flap x {prb_t_obs, prb_alg1_orig, prb_static} x s13..22)
  - A0      : 16 pilot runs from schedule CSV (T2, T3 x {Full, ID-Only, Tier1-Only, EV-Only} x s13..14)
  - A1      : 104 runs from schedule CSV (completes 120-run Batch A incl. WCMP & REPS)
  - B       : 150 runs from schedule CSV (W4b-fixed, W4b-drop, W4c, 400G, 800G x {Full, R-MTU, R-MTU-trigger})
  - C       : 240 runs from schedule CSV (M=4, T2 & T3 x {Full, ID-Only, EV-Only} x N in {4,8,16,64} x s13..22)
  - SUPP    : Same-binary co-runs for full audit closure:
              W4b-fixed (Cold, Preloaded, R-64B, LAPS, WCMP, REPS) x 10 seeds = 60 runs
              W4b-drop  (Cold, Static, Preloaded, R-64B, LAPS, WCMP) x 10 seeds = 60 runs
              E1_Bidir128 (Full, ID-Only, Tier1-Only, EV-Only, WCMP, REPS, LAPS, R-MTU, R-MTU-trigger, R-64B) x 10 = 100 runs
              T5_Bidir256 (Full, ID-Only, Tier1-Only, EV-Only) x 10 = 40 runs
              Total SUPP = 260 runs
"""

import argparse
import csv
import hashlib
import json
import math
import re
import shlex
import statistics
import subprocess
import sys
import time
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
sys.path.insert(0, str(SCRIPT_DIR))
import run_prb_ns3_full_suite as base  # noqa: E402

SCHEDULE_CSV = REPO_ROOT / "config" / "prb_cn_schedule_20261214.csv"
DEFAULT_BIN = REPO_ROOT / "ns-3.46.1" / "build" / "scratch" / "ns3.46.1-prb-mrc-sim-optimized"
_LIB_DIR = REPO_ROOT / "ns-3.46.1" / "build" / "lib"
DEFAULT_LIB = next(
    (p for p in (_LIB_DIR / "libns3.46.1-prb-mrc-optimized.dylib", _LIB_DIR / "libns3.46.1-prb-mrc-optimized.so") if p.exists()),
    _LIB_DIR / "libns3.46.1-prb-mrc-optimized.dylib",
)
# New runs go to runs/ so that the archived results in results/PRB_cn_journal are never overwritten.
DEFAULT_OUT = REPO_ROOT / "runs" / "PRB_cn_journal"

PRB_BASE = ["--prbDecoupleRate=1", "--prbFastPathMode=hw_o1"]
RONDO_MTU_ARGS = ["--rondoProbeMode=mtu_rate", "--rondoProbeQMax=4"]
RONDO_MTU_TRIGGER_ARGS = ["--rondoProbeMode=mtu_trigger", "--rondoProbeQMax=4"]
RONDO_64B_ARGS = ["--rondoProbeMode=periodic_64b", "--rondoProbeQMax=4"]
LAPS_ARGS = ["--lapsBeta=0.15"]

RE_ALIAS_CERR = re.compile(r"conservation_error_bytes (\d+)")
RE_PRB_DIAG = re.compile(
    r"NS3_PRB_DIAG rebind_events (\d+) rebind_migrated_pkts (\d+) port_mismatch_acks (\d+) "
    r"all_bound_mean_us ([0-9.eE+-]+) all_bound_p99_us ([0-9.eE+-]+) unbound_flows (\d+) "
    r"same_ts_same_ev_sends (\d+) same_ts_port_conflicts (\d+)"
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
    r"probe_mb ([0-9.eE+-]+) probe_pct_of_data ([0-9.eE+-]+) switch_probe_drops (\d+) "
    r"probe_acks (\d+) probe_win_starts (\d+) probe_win_stops (\d+)"
)
RE_EV_DIST = re.compile(
    r"NS3_EV_DIST inter_tor_flows (\d+) m_uplinks (\d+) n_evs (\d+) "
    r"mean_reachable_uplinks ([0-9.eE+-]+) full_reach_pct ([0-9.eE+-]+) "
    r"ev_per_port_min (\d+) ev_per_port_mean ([0-9.eE+-]+) ev_per_port_max (\d+) ev_per_port_std ([0-9.eE+-]+)"
)


def _rel_to_repo(path: Path) -> str:
    try:
        return str(Path(path).resolve().relative_to(REPO_ROOT))
    except ValueError:
        return str(path)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def scheme_to_cli(scheme: str, cache_mode: str = "off"):
    """Map human-readable schedule scheme name to exact (policy, extra_args)."""
    extra = []
    if scheme == "Full":
        pol = "prb_tag"
        extra = list(PRB_BASE) + ["--prbDisableTier2=0"]
        if cache_mode == "PRB-QP":
            extra.append("--onlineCacheMode=qp")
        elif cache_mode == "off":
            extra.append("--onlineCacheMode=off")
    elif scheme == "Cold":
        pol = "prb_tag"
        extra = list(PRB_BASE) + ["--prbDisableTier2=0", "--onlineCacheMode=off"]
    elif scheme == "Static":
        pol = "prb_tag"
        extra = list(PRB_BASE) + ["--prbDisableTier2=0", "--prbDynamicRebind=0", "--onlineCacheMode=qp"]
    elif scheme == "Preloaded":
        pol = "prb_tag_preloaded"
        extra = list(PRB_BASE) + ["--prbDisableTier2=0", "--onlineCacheMode=off"]
    elif scheme == "ID-Only":
        pol = "prb_tag_online"
        extra = list(PRB_BASE) + ["--prbDisableTier2=0", "--onlineCacheMode=off"]
    elif scheme == "Tier1-Only":
        pol = "prb_tag"
        extra = list(PRB_BASE) + ["--prbDisableTier2=1", "--onlineCacheMode=off"]
    elif scheme == "EV-Only":
        pol = "prb_ev_only"
        extra = list(PRB_BASE) + ["--prbDisableTier2=0", "--onlineCacheMode=off"]
    elif scheme == "WCMP":
        pol = "wcmp_phys"
    elif scheme == "REPS":
        pol = "reps_official"
    elif scheme == "LAPS":
        pol = "laps_joint"
        extra = list(LAPS_ARGS)
    elif scheme == "R-MTU":
        pol = "rondo"
        extra = list(RONDO_MTU_ARGS)
    elif scheme == "R-MTU-trigger":
        pol = "rondo"
        extra = list(RONDO_MTU_TRIGGER_ARGS)
    elif scheme == "R-64B":
        pol = "rondo"
        extra = list(RONDO_64B_ARGS)
    else:
        raise ValueError(f"Unknown scheme: {scheme}")
    return pol, extra


def build_cmd_with_paths(binary: Path, job: dict):
    cmd = [
        str(binary),
        f"--nodes={job.get('nodes', 128)}",
        f"--tiers={job.get('tiers', 3)}",
        f"--workload={job.get('workload', 'matrix')}",
        f"--linkGbps={job.get('link_gbps', 100)}",
        f"--hopLatencyUs={job.get('hop_latency_us', 1.0)}",
        f"--paths={job.get('paths', 32)}",
        f"--mtu={base.MTU}",
        f"--queuePkts={job.get('queue_pkts', 200)}",
        f"--torDownQueuePkts={job.get('tor_down_q', 1000)}",
        f"--ecnThreshPkts={job.get('ecn_pkts', 15)}",
        f"--bdpBytes={job.get('bdp', 0)}",
        f"--endUs={job.get('end_us', 30000)}",
        f"--seed={job['seed']}",
        f"--aspraySeed={job.get('aspray_seed', 1000003 + job['seed'])}",
        f"--minRtoUs={job.get('min_rto_us', 200)}",
        f"--rtoBackoffCapUs={job.get('rto_cap_us', 2000)}",
        f"--policy={job['policy']}",
        f"--scenario={job['scenario']}",
        f"--ccMode={job.get('cc_mode', 'nscc')}",
        f"--blackholeMode={job.get('blackhole_mode', 'full')}",
        f"--faultPlacement={job.get('fault_placement', 'stratified')}",
        f"--faultJitter={1 if job.get('fault_jitter', True) else 0}",
        f"--oooBufCap={job.get('ooo_cap', 128)}",
        f"--mrcMpr={1 if job.get('mrc_mode', 'mrc') == 'mrc' else 0}",
    ]
    if job.get("workload", "matrix") == "matrix":
        cmd.append(f"--tm={job['matrix']}")
    else:
        cmd.append(f"--collectiveGroupSize={job.get('coll_group_size', 16)}")
        cmd.append(f"--collectiveA2aBytes={job.get('coll_a2a_bytes', 128000)}")
        cmd.append(f"--collectiveRingChunkBytes={job.get('coll_ring_bytes', 64000)}")

    if job.get("cc_mode", "nscc") == "fixed":
        cmd.append(f"--cwnd={job.get('cwnd', 50)}")
    else:
        cmd.append(f"--ccInitCwnd={job.get('cc_init_cwnd', 16)}")
        cmd.append(f"--ccMaxCwnd={job.get('cc_max_cwnd', 64)}")

    cmd.extend(list(job.get("extra", [])))
    return cmd


def prepare_matrices(mat_dir: Path):
    mat_dir.mkdir(parents=True, exist_ok=True)
    mats = {}
    meta_lookup = {}
    sha_lookup = {}
    for s in range(13, 23):
        for name, fn in [
            (f"perm128_3584kb_s{s}.cm", lambda p, s=s: base.make_perm_matrix(p, 128, s, base.PERM_FLOW_BYTES)),
            (f"incast128_8to1_s{s}.cm", lambda p, s=s: base.make_incast_8to1(p, s)),
            (f"perm128_8mb_s{s}.cm", lambda p, s=s: base.make_perm_matrix(p, 128, s, 8_000_000)),
            (f"perm128_16mb_s{s}.cm", lambda p, s=s: base.make_perm_matrix(p, 128, s, 16_000_000)),
        ]:
            p = mat_dir / name
            n, m = fn(p)
            mats[name] = (str(p), n)
            meta_lookup[str(p)] = m
            sha_lookup[name] = sha256_file(p)
    return mats, meta_lookup, sha_lookup


def load_schedule_jobs(batch_name: str, mats: dict, sha_lookup: dict):
    jobs = []
    with SCHEDULE_CSV.open("r", encoding="utf-8-sig", newline="") as f:
        for row in csv.DictReader(f):
            if row["批次"] != batch_name:
                continue
            scheme = row["方案"]
            pol, extra = scheme_to_cli(scheme, row["跨步缓存"])
            if row["固定触发微秒"]:
                extra.append(f"--faultTriggerUs={int(row['固定触发微秒'])}")
            k_sack = int(row["K_SACK"])
            if k_sack != 1:
                extra.append(f"--sackEveryK={k_sack}")

            mat_or_wl = row["矩阵文件或负载"]
            if mat_or_wl == "ai_collective_barrier":
                workload = "ai_collective_barrier"
                mat_path = ""
                mat_sha = ""
            else:
                workload = "matrix"
                mat_path, n_flows = mats[mat_or_wl]
                mat_sha = sha_lookup[mat_or_wl]
                exp_sha = row["输入矩阵SHA256"].strip()
                if exp_sha and mat_sha != exp_sha:
                    raise RuntimeError(f"Matrix SHA256 mismatch for {mat_or_wl}: got {mat_sha} vs expected {exp_sha}")
                if n_flows != int(row["预期流数"]):
                    raise RuntimeError(f"Flow count mismatch for {mat_or_wl}: {n_flows} != {row['预期流数']}")

            jobs.append({
                "batch": row["批次"],
                "task_id": row["任务ID"],
                "pair_group": row["配对组"],
                "tag": row["场景"],
                "scheme": scheme,
                "policy": pol,
                "paths": int(row["N_EV"]),
                "m_uplinks": int(row["M_出口"]),
                "link_gbps": int(row["Gbps"]),
                "ooo_cap": int(row["B_MPR包数"]),
                "seed": int(row["seed"]),
                "aspray_seed": int(row["aspraySeed"]),
                "cc_mode": "nscc",  # Rondo uses built-in ARCC inside ns-3 when policy=rondo
                "scenario": row["scenario"],
                "workload": workload,
                "matrix": mat_path,
                "matrix_name": mat_or_wl,
                "matrix_sha256": mat_sha,
                "expected": int(row["预期流数"]),
                "primary_metric_name": row["主指标"],
                "fault_jitter": (row["faultJitter"].strip() == "1"),
                "cc_init_cwnd": int(row["初始窗口包"]),
                "cc_max_cwnd": int(row["上限窗口包"]),
                "queue_pkts": int(row["队列包"]),
                "tor_down_q": int(row["ToR下行队列包"]),
                "ecn_pkts": int(row["ECN阈值包"]),
                "end_us": int(row["仿真上限微秒"]),
                "hist_ref_us": row["历史S3参考微秒_非新结果"].strip(),
                "extra": extra,
            })
    return jobs


def build_s3_b3b4_jobs(mats: dict, sha_lookup: dict):
    jobs = []
    for tag, sched in [
        ("B3_ABA_120_160", ["--ecmpRemapSchedule=120,160", "--ecmpRemapPattern=aba"]),
        ("B4_ContFlap_100_140_180_220", ["--ecmpRemapSchedule=100,140,180,220", "--ecmpRemapPattern=aba"]),
    ]:
        for s in range(13, 23):
            mat_name = f"perm128_3584kb_s{s}.cm"
            mat_path, n_flows = mats[mat_name]
            for scheme, extra_cfg in [
                ("prb_t_obs", PRB_BASE + ["--prbDynamicRebind=1", "--prbAdvanceObsOnMatch=1", "--prbUseTxSeq=1"]),
                ("prb_t_obs_notxseq", PRB_BASE + ["--prbDynamicRebind=1", "--prbAdvanceObsOnMatch=1", "--prbUseTxSeq=0"]),
                ("prb_alg1_orig", PRB_BASE + ["--prbDynamicRebind=1", "--prbAdvanceObsOnMatch=0", "--prbUseTxSeq=1"]),
                ("prb_static", PRB_BASE + ["--prbDynamicRebind=0", "--prbUseTxSeq=1"]),
            ]:
                jobs.append({
                    "batch": "S3_B3B4",
                    "task_id": f"{tag}_s{s}_{scheme}",
                    "pair_group": f"{tag}_s{s}",
                    "tag": tag,
                    "scheme": scheme,
                    "policy": "prb_tag",
                    "paths": 32,
                    "m_uplinks": 4,
                    "link_gbps": 100,
                    "ooo_cap": 128,
                    "seed": s,
                    "aspray_seed": 1000003 + s,
                    "cc_mode": "nscc",
                    "scenario": "cap25_p25",
                    "workload": "matrix",
                    "matrix": mat_path,
                    "matrix_name": mat_name,
                    "matrix_sha256": sha_lookup[mat_name],
                    "expected": n_flows,
                    "primary_metric_name": "p99_FCT_us",
                    "fault_jitter": True,
                    "cc_init_cwnd": 16,
                    "cc_max_cwnd": 64,
                    "queue_pkts": 200,
                    "tor_down_q": 1000,
                    "ecn_pkts": 15,
                    "end_us": 30000,
                    "hist_ref_us": "",
                    "extra": list(extra_cfg) + list(sched),
                })
    return jobs


def build_supp_jobs(mats: dict, sha_lookup: dict):
    jobs = []
    # 1. W4b-fixed supplementary baselines & Cold/Preloaded
    for s in range(13, 23):
        for scheme in ["Cold", "Preloaded", "R-64B", "LAPS", "WCMP", "REPS"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"W4b-fixed_N32_s{s}_{scheme}",
                "pair_group": f"W4b-fixed_N32_s{s}",
                "tag": "W4b-fixed",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 128,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "cap25_p25",
                "workload": "ai_collective_barrier",
                "matrix": "",
                "matrix_name": "ai_collective_barrier",
                "matrix_sha256": "",
                "expected": 11520,
                "primary_metric_name": "CCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 64,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 60000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 2. W4b-drop supplementary (Cold, Static, Preloaded, R-64B, LAPS, WCMP)
        for scheme in ["Cold", "Static", "Preloaded", "R-64B", "LAPS", "WCMP"]:
            pol, extra = scheme_to_cli(scheme, "off")
            extra = list(extra) + ["--faultTriggerUs=850"]
            jobs.append({
                "batch": "SUPP",
                "task_id": f"W4b-drop_N32_s{s}_{scheme}",
                "pair_group": f"W4b-drop_N32_s{s}",
                "tag": "W4b-drop",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 128,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "dyn_degrade",
                "workload": "ai_collective_barrier",
                "matrix": "",
                "matrix_name": "ai_collective_barrier",
                "matrix_sha256": "",
                "expected": 11520,
                "primary_metric_name": "CCT_us",
                "fault_jitter": False,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 128,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 60000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 3. T4 Bidirectional B=128 NSCC full same-binary cohort
        mat_name = f"perm128_3584kb_s{s}.cm"
        mat_path, n_flows = mats[mat_name]
        for scheme in ["Full", "ID-Only", "Tier1-Only", "EV-Only", "WCMP", "REPS", "LAPS", "R-MTU", "R-MTU-trigger", "R-64B"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"T4_Bidir128_s{s}_{scheme}",
                "pair_group": f"T4_Bidir128_s{s}",
                "tag": "T4_Bidir128",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 128,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "cap25_p25",
                "workload": "matrix",
                "matrix": mat_path,
                "matrix_name": mat_name,
                "matrix_sha256": sha_lookup[mat_name],
                "expected": n_flows,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 64,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 4. T5 Bidirectional B=256 NSCC full 10-scheme cohort (eliminates REPS/WCMP historical mixing!)
        for scheme in ["Full", "ID-Only", "Tier1-Only", "EV-Only", "WCMP", "REPS", "LAPS", "R-MTU", "R-MTU-trigger", "R-64B"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"T5_Bidir256_s{s}_{scheme}",
                "pair_group": f"T5_Bidir256_s{s}",
                "tag": "T5_Bidir256",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 256,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "cap25_p25",
                "workload": "matrix",
                "matrix": mat_path,
                "matrix_name": mat_name,
                "matrix_sha256": sha_lookup[mat_name],
                "expected": n_flows,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 64,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 5. T3 Agg-Core missing external baselines (closes E04 & Table decomp on locked binary)
        for scheme in ["LAPS", "R-MTU", "R-MTU-trigger", "R-64B"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"T3_N32_s{s}_{scheme}",
                "pair_group": f"T3_N32_s{s}",
                "tag": "T3",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 128,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "agg_cap25_p25",
                "workload": "matrix",
                "matrix": mat_path,
                "matrix_name": mat_name,
                "matrix_sha256": sha_lookup[mat_name],
                "expected": n_flows,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 64,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 6. T1 Source-ToR Fixed-50 (10 schemes)
        for scheme in ["Full", "ID-Only", "Tier1-Only", "EV-Only", "WCMP", "REPS", "LAPS", "R-MTU", "R-MTU-trigger", "R-64B"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"T1_SrcFixed50_s{s}_{scheme}",
                "pair_group": f"T1_SrcFixed50_s{s}",
                "tag": "T1_SrcFixed50",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 128,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "fixed",
                "cwnd": 50,
                "scenario": "src_tor_cap25_p25",
                "workload": "matrix",
                "matrix": mat_path,
                "matrix_name": mat_name,
                "matrix_sha256": sha_lookup[mat_name],
                "expected": n_flows,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 64,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 7. Symmetric & Rate-Drop 100G B=128 (7 schemes each)
        for tag, sc in [("Sym_100G", "symmetric"), ("RateDrop_100G", "dyn_degrade")]:
            for scheme in ["Full", "LAPS", "R-MTU", "R-MTU-trigger", "R-64B", "REPS", "WCMP"]:
                pol, extra = scheme_to_cli(scheme, "off")
                jobs.append({
                    "batch": "SUPP",
                    "task_id": f"{tag}_s{s}_{scheme}",
                    "pair_group": f"{tag}_s{s}",
                    "tag": tag,
                    "scheme": scheme,
                    "policy": pol,
                    "paths": 32,
                    "m_uplinks": 4,
                    "link_gbps": 100,
                    "ooo_cap": 128,
                    "seed": s,
                    "aspray_seed": 1000003 + s,
                    "cc_mode": "nscc",
                    "scenario": sc,
                    "workload": "matrix",
                    "matrix": mat_path,
                    "matrix_name": mat_name,
                    "matrix_sha256": sha_lookup[mat_name],
                    "expected": n_flows,
                    "primary_metric_name": "p99_FCT_us",
                    "fault_jitter": True,
                    "cc_init_cwnd": 16,
                    "cc_max_cwnd": 64,
                    "queue_pkts": 200,
                    "tor_down_q": 1000,
                    "ecn_pkts": 15,
                    "end_us": 30000,
                    "hist_ref_us": "",
                    "extra": extra,
                })
        # 8. W4c Incast missing external baselines
        inc_name = f"incast128_8to1_s{s}.cm"
        inc_path, inc_n = mats[inc_name]
        for scheme in ["R-64B", "LAPS", "REPS", "WCMP"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"W4c_N32_s{s}_{scheme}",
                "pair_group": f"W4c_N32_s{s}",
                "tag": "W4c",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 100,
                "ooo_cap": 128,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "cap25_p25",
                "workload": "matrix",
                "matrix": inc_path,
                "matrix_name": inc_name,
                "matrix_sha256": sha_lookup[inc_name],
                "expected": inc_n,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 16,
                "cc_max_cwnd": 64,
                "queue_pkts": 200,
                "tor_down_q": 1000,
                "ecn_pkts": 15,
                "end_us": 35000,
                "hist_ref_us": "",
                "extra": extra,
            })
        # 9. 400G and 800G missing external baselines + 800G drop
        m400_name = f"perm128_8mb_s{s}.cm"
        m400_path, m400_n = mats[m400_name]
        for scheme in ["R-64B", "LAPS", "REPS", "WCMP"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"400G_N32_s{s}_{scheme}",
                "pair_group": f"400G_N32_s{s}",
                "tag": "400G",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 400,
                "ooo_cap": 256,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "cap25_p25",
                "workload": "matrix",
                "matrix": m400_path,
                "matrix_name": m400_name,
                "matrix_sha256": sha_lookup[m400_name],
                "expected": m400_n,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 32,
                "cc_max_cwnd": 256,
                "queue_pkts": 400,
                "tor_down_q": 2000,
                "ecn_pkts": 30,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
        m800_name = f"perm128_16mb_s{s}.cm"
        m800_path, m800_n = mats[m800_name]
        for scheme in ["R-64B", "LAPS", "REPS", "WCMP"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"800G_N32_s{s}_{scheme}",
                "pair_group": f"800G_N32_s{s}",
                "tag": "800G",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 800,
                "ooo_cap": 512,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "cap25_p25",
                "workload": "matrix",
                "matrix": m800_path,
                "matrix_name": m800_name,
                "matrix_sha256": sha_lookup[m800_name],
                "expected": m800_n,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 64,
                "cc_max_cwnd": 512,
                "queue_pkts": 600,
                "tor_down_q": 3000,
                "ecn_pkts": 60,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
        for scheme in ["Full", "LAPS", "R-MTU", "R-MTU-trigger", "R-64B", "REPS", "WCMP"]:
            pol, extra = scheme_to_cli(scheme, "off")
            jobs.append({
                "batch": "SUPP",
                "task_id": f"800G_drop_s{s}_{scheme}",
                "pair_group": f"800G_drop_s{s}",
                "tag": "800G_drop",
                "scheme": scheme,
                "policy": pol,
                "paths": 32,
                "m_uplinks": 4,
                "link_gbps": 800,
                "ooo_cap": 256,
                "seed": s,
                "aspray_seed": 1000003 + s,
                "cc_mode": "nscc",
                "scenario": "dyn_degrade",
                "workload": "matrix",
                "matrix": m800_path,
                "matrix_name": m800_name,
                "matrix_sha256": sha_lookup[m800_name],
                "expected": m800_n,
                "primary_metric_name": "p99_FCT_us",
                "fault_jitter": True,
                "cc_init_cwnd": 64,
                "cc_max_cwnd": 512,
                "queue_pkts": 600,
                "tor_down_q": 3000,
                "ecn_pkts": 60,
                "end_us": 30000,
                "hist_ref_us": "",
                "extra": extra,
            })
    return jobs


def run_one(binary: Path, bin_sha: str, job: dict, log_dir: Path, timeout: int):
    cmd = build_cmd_with_paths(binary, job)
    repro_cmd = " ".join(shlex.quote(x) for x in cmd)
    t0 = time.monotonic()
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        rc, stdout, stderr = proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        rc = 124
        stdout = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        stderr = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
    elapsed = time.monotonic() - t0

    is_barrier = (job["workload"] == "ai_collective_barrier")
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
    sc_m = base.RE_SCENARIO.search(stdout)
    affected_links = int(sc_m.group(4)) if sc_m else 0

    pd = RE_PRB_DIAG.search(stdout)
    eg = RE_ECMP_GT.search(stdout)
    fd = RE_FAULT_DIAG.search(stdout)
    pm = RE_PORT_STATS.search(stdout)
    rm = RE_RONDO_PROBE.search(stdout)
    ed = RE_EV_DIST.search(stdout)

    mean_fct = statistics.mean(fcts) if fcts else 0.0
    mean_stall_us = statistics.mean(stall_us_list) if stall_us_list else 0.0
    stall_pct = (100.0 * mean_stall_us / mean_fct) if mean_fct > 0 else 0.0

    # Save concise audit trace (head + summary diagnostics, skipping 128+ per-flow lines for compact disk footprint)
    diag_lines = [ln for ln in stdout.splitlines() if ln.startswith(("NS3_", "ASPRAY_SCENARIO"))]
    log_path = log_dir / f"{job['task_id']}.log"
    log_path.write_text(
        f"# TASK_ID: {job['task_id']}\n# BIN_SHA256: {bin_sha}\n# MATRIX_SHA256: {job['matrix_sha256']}\n"
        f"# CMD: {repro_cmd}\n# RC: {rc} ELAPSED_S: {elapsed:.2f}\n"
        + "\n".join(diag_lines) + "\n" + (f"# STDERR:\n{stderr}\n" if stderr else ""),
        encoding="utf-8",
    )

    res = {
        "batch": job["batch"],
        "task_id": job["task_id"],
        "pair_group": job["pair_group"],
        "tag": job["tag"],
        "scheme": job["scheme"],
        "policy": job["policy"],
        "paths": job["paths"],
        "scenario": job["scenario"],
        "seed": job["seed"],
        "link_gbps": job["link_gbps"],
        "ooo_cap": job["ooo_cap"],
        "matrix_sha256": job["matrix_sha256"],
        "bin_sha256": bin_sha,
        "exit_code": rc,
        "elapsed_s": round(elapsed, 2),
        "completed": len(fcts),
        "expected": job["expected"],
        "affected_links": affected_links,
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
        "same_ts_same_ev_sends": int(pd.group(7)) if pd else 0,
        "same_ts_port_conflicts": int(pd.group(8)) if pd else 0,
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
        "slow_util_pct": float(pm.group(3)) if pm else 0.0,
        "slow_q_mean": float(pm.group(4)) if pm else 0.0,
        "slow_q_p99": float(pm.group(6)) if pm else 0.0,
        "fast_util_pct": float(pm.group(9)) if pm else 0.0,
        "fast_q_p99": float(pm.group(12)) if pm else 0.0,
        "probe_mode": rm.group(1) if rm else "",
        "probe_pkts": int(rm.group(2)) if rm else 0,
        "probe_bytes": int(rm.group(3)) if rm else 0,
        "probe_mb": float(rm.group(4)) if rm else 0.0,
        "probe_pct_of_data": float(rm.group(5)) if rm else 0.0,
        "switch_probe_drops": int(rm.group(6)) if rm else 0,
        "probe_acks": int(rm.group(7)) if rm else 0,
        "probe_win_starts": int(rm.group(8)) if rm else 0,
        "probe_win_stops": int(rm.group(9)) if rm else 0,
        "ev_dist_n_evs": int(ed.group(3)) if ed else 0,
        "mean_reachable_uplinks": float(ed.group(4)) if ed else 0.0,
        "full_reach_pct": float(ed.group(5)) if ed else 0.0,
        "ev_per_port_min": int(ed.group(6)) if ed else 0,
        "ev_per_port_mean": float(ed.group(7)) if ed else 0.0,
        "ev_per_port_max": int(ed.group(8)) if ed else 0,
        "ev_per_port_std": float(ed.group(9)) if ed else 0.0,
        "hist_ref_us": job.get("hist_ref_us", ""),
        "log_rel_path": _rel_to_repo(log_path),
        "cmd": repro_cmd,
    }

    res["phase1_us"] = ""
    res["phase2_us"] = ""
    res["phase3_us"] = ""
    res["phase4_us"] = ""
    if is_barrier:
        phases = {}
        for bm in base.RE_BARRIER_PHASE.finditer(stdout):
            phases[int(bm.group(1))] = float(bm.group(10))
        bs = base.RE_BARRIER_SUM.search(stdout)
        phases_done = int(bs.group(2)) if bs else 0
        res["barrier_phases_completed"] = phases_done
        if phases_done == 4 and all(p in phases for p in (1, 2, 3, 4)):
            res["primary_metric_us"] = float(bs.group(1))
            for p in (1, 2, 3, 4):
                res[f"phase{p}_us"] = phases[p]
        else:
            res["primary_metric_us"] = None
    else:
        res["barrier_phases_completed"] = 0
        res["primary_metric_us"] = res["fct_p99_us"]

    reasons = []
    if rc != 0:
        reasons.append(f"exit_code={rc}")
    if len(fcts) != job["expected"]:
        reasons.append(f"incomplete({len(fcts)}/{job['expected']})")
    if is_barrier and res["barrier_phases_completed"] != 4:
        reasons.append(f"barrier_phases={res['barrier_phases_completed']}/4")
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
    if res["ev_dist_n_evs"] != job["paths"]:
        reasons.append(f"paths_mismatch({res['ev_dist_n_evs']}!={job['paths']})")
    if res["primary_metric_us"] is None:
        reasons.append("missing_primary_metric")

    res["audit_passed"] = (len(reasons) == 0)
    res["audit_fail_reason"] = "; ".join(reasons)
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--suite", required=True, choices=["S3_B3B4", "A0", "A1", "B", "C", "SUPP"])
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--binary", type=Path, default=DEFAULT_BIN)
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT)
    args = ap.parse_args()

    out_dir = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    log_dir = out_dir / "logs" / args.suite
    log_dir.mkdir(parents=True, exist_ok=True)
    mat_dir = out_dir / "matrices"

    bin_sha = sha256_file(args.binary)
    lib_sha = sha256_file(DEFAULT_LIB) if DEFAULT_LIB.exists() else ""
    print(f"[RUN] Suite={args.suite} workers={args.workers}")
    print(f"[LOCK] binary={args.binary.name} sha256={bin_sha}")
    print(f"[LOCK] lib={DEFAULT_LIB.name} sha256={lib_sha}")

    mats, _, sha_lookup = prepare_matrices(mat_dir)
    if args.suite == "S3_B3B4":
        jobs = build_s3_b3b4_jobs(mats, sha_lookup)
    elif args.suite == "SUPP":
        jobs = build_supp_jobs(mats, sha_lookup)
    else:
        jobs = load_schedule_jobs(args.suite, mats, sha_lookup)

    print(f"[JOBS] Loaded {len(jobs)} jobs for {args.suite}")
    t_start = time.monotonic()
    results = []
    passed_cnt = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = {ex.submit(run_one, args.binary, bin_sha, j, log_dir, args.timeout): j for j in jobs}
        for i, fut in enumerate(as_completed(futs), 1):
            r = fut.result()
            results.append(r)
            if r["audit_passed"]:
                passed_cnt += 1
            else:
                print(f"  [FAIL] {r['task_id']}: {r['audit_fail_reason']}")
            if i % max(1, min(20, len(jobs) // 4 or 1)) == 0 or i == len(jobs):
                print(f"  progress {i}/{len(jobs)} (passed={passed_cnt}, elapsed={time.monotonic()-t_start:.1f}s)", flush=True)

    results.sort(key=lambda x: x["task_id"])
    csv_path = out_dir / f"summary_{args.suite}.csv"
    fieldnames = list(dict.fromkeys(k for r in results for k in r.keys()))
    with csv_path.open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fieldnames)
        w.writeheader()
        w.writerows(results)

    meta_path = out_dir / f"meta_{args.suite}.json"
    meta_path.write_text(json.dumps({
        "suite": args.suite,
        "generated_utc": datetime.now(timezone.utc).isoformat(),
        "binary_path": str(args.binary),
        "binary_sha256": bin_sha,
        "lib_sha256": lib_sha,
        "total_jobs": len(results),
        "passed_jobs": passed_cnt,
        "elapsed_s": round(time.monotonic() - t_start, 2),
    }, indent=2), encoding="utf-8")

    print(f"[DONE] Suite={args.suite}: {passed_cnt}/{len(results)} AUDIT PASSED in {time.monotonic()-t_start:.1f}s -> {csv_path}")
    if passed_cnt != len(results):
        sys.exit(2)


if __name__ == "__main__":
    main()
