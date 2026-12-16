#!/usr/bin/env python3
"""PRB-Tag NS-3.46.1 OCP-MRC Evaluation & Audit Suite (Audited v2 Runner).

All baseline implementations inside contrib/prb-mrc are adapted implementations
in a unified NS-3.46.1 OCP-MRC packet-level fabric:
  - Switch-side ConWeave+VOQ, CONGA (DRE), LetFlow: adapted from conweave-project/conweave-ns3
  - Endpoint REPS: adapted from tommasobo/REPS_EuroSys_Artifact (CircularBufferREPS + Freezing Mode)
  - Endpoint DCQCN & Swift: window-based adaptations informed by NASA-NJU/PrioPlus
  - Endpoint Rondo (ARCC+PSN skip), LAPS (RTT Softmax+LAPS-CC), DFS (multi-hop INT), PRIME, WCMP, RR, PRB-Tag

Key methodological guarantees enforced by this audited runner:
  1. True event-driven synchronous-barrier AI collectives (W4b): 4 phases alternating full
     16x15 cross-ToR All-to-All and 30-step sequential Ring AllReduce across 8 groups (62 barriers, zero overlap).
  2. Exact topology-derived physical 1-BDP (--bdpBytes=0 auto-computed from base_rtt_us * linkGbps):
     3-tier 100G = 174,768 B (~44 pkts), 2-tier 100G = 116,512 B (~29 pkts),
     3-tier 400G = 624,768 B (~156 pkts), 3-tier High-RTT = 1,224,768 B (~306 pkts).
  3. Clean separation of CcMode::FIXED --cwnd vs elastic --ccInitCwnd/--ccMaxCwnd (no dead cwnd args).
  4. True physical full link-down blackhole (--blackholeMode=full: drops DATA+ACK+NACK+PULL+ctrl & flushes queues).
  5. Per-seed stratified fault placement + dynamic trigger jitter (plus dedicated non-uniform clustered fault stress suite).
  6. Strict end-to-end audit: selector byte conservation + receiver unique delivered byte conservation + dup-ACK tracking
     + per-task traceable audit logs + strict exclusion of failed/incomplete runs from report aggregation.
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
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path

MTU = 4000
PATHS = 32
PERM_FLOW_BYTES = 3_584_000   # 3.584 MB per bulk permutation flow (896 x 4 KB packets)
INCAST_FLOW_BYTES = 1_344_000 # 1.344 MB per 8-to-1 incast flow (336 x 4 KB packets)

CORE11 = [
    "prb_tag",
    "wcmp_phys",
    "conga_tag",
    "letflow",
    "conweave",
    "dfs_int",
    "reps_official",
    "rondo",
    "laps_joint",
    "prime",
    "rr_fixed",
]
ABL3_EXTRA = ["prb_tag_static", "prb_tag_nocap", "prb_tag_online"]
CORE6 = ["prb_tag", "wcmp_phys", "reps_official", "rondo", "laps_joint", "rr_fixed"]

RE_TOPO = re.compile(
    r"NS3_TOPO_META nodes (\d+) tiers (\d+) link_gbps ([0-9.eE+-]+) hop_us ([0-9.eE+-]+) "
    r"base_rtt_us ([0-9.eE+-]+) true_bdp_bytes (\d+) eff_bdp_bytes (\d+) "
    r"mpr_pkts (\d+) ooo_cap (\d+) silent_drop (\d+) init_cwnd_pkts (\d+) max_cwnd_pkts (\d+)"
)
RE_SCENARIO = re.compile(
    r"ASPRAY_SCENARIO name (\S+) placement (\S+) blackhole_mode (\S+) "
    r"affected (\d+) total (\d+) min_per_sw (\d+) max_per_sw (\d+) "
    r"trigger_us (\d+) end_trigger_us (\d+)"
)
RE_FLOW = re.compile(
    r"ASPRAY_FLOW_END src (\d+) dst (\d+) flow_id (\d+) time_us ([0-9.eE+-]+) "
    r"cwnd (\d+) flight_size (-?\d+) new_packets (\d+) rtx_packets (\d+) "
    r"data_acks (\d+) data_nacks (\d+) highest_sent (\d+) pull_window (-?\d+) "
    r"max_ooo (\d+) ooo_buf_drops (\d+) ooo_over_64 (\d+) ooo_over_128 (\d+) ooo_over_256 (\d+) "
    r"mpr_stalls (\d+) mpr_blocked (\d+) mpr_stall_us ([0-9.eE+-]+) "
    r"start_us ([0-9.eE+-]+) flow_bytes (\d+) dup_acks (\d+) dup_nacks (\d+) dup_data (\d+) "
    r"delivered_bytes (\d+) delivery_error_bytes (\d+)"
)
RE_ALIAS_END = re.compile(
    r"ASPRAY_ALIAS_END .*? fail_open (\d+) .*? "
    r"inflight_end (\d+) seq_map_end (\d+) conservation_error_bytes (\d+)"
)
RE_BARRIER_PHASE = re.compile(
    r"NS3_BARRIER_PHASE phase (\d+) kind (\S+) completed_steps (\d+) total_steps (\d+) "
    r"done_groups (\d+) total_groups (\d+) flows (\d+) "
    r"start_us ([0-9.eE+-]+) end_us ([0-9.eE+-]+) cct_us ([0-9.eE+-]+) "
    r"min_group_cct_us ([0-9.eE+-]+) mean_group_cct_us ([0-9.eE+-]+)"
)
RE_BARRIER_SUM = re.compile(
    r"NS3_BARRIER_SUMMARY total_cct_us ([0-9.eE+-]+) phases_completed (\d+) expected_phases (\d+) total_flows (\d+)"
)
RE_FABRIC = re.compile(
    r"NS3_FABRIC_STATS ecn_marked (\d+) trimmed (\d+) queue_drops (\d+) blackhole_drops (\d+) "
    r"bh_data_drops (\d+) bh_ctrl_drops (\d+) "
    r"cw_reroutes (\d+) cw_voq_flushes (\d+) cw_voq_timeouts (\d+) flowlet_switches (\d+)"
)


def percentile(values, frac):
    if not values:
        return None
    s = sorted(values)
    idx = max(0, min(len(s) - 1, math.ceil(len(s) * frac) - 1))
    return s[idx]


def mean_ci95(values):
    vals = [v for v in values if v is not None]
    n = len(vals)
    if n == 0:
        return (None, None, None)
    m = statistics.mean(vals)
    if n < 2:
        return (m, m, m)
    sd = statistics.stdev(vals)
    t_table = {2: 12.706, 3: 4.303, 4: 3.182, 5: 2.776, 6: 2.571, 7: 2.447,
               8: 2.365, 9: 2.306, 10: 2.262, 15: 2.145, 20: 2.093}
    t = t_table.get(n, 2.093 if n > 10 else 2.262)
    half = t * sd / math.sqrt(n)
    return (m, m - half, m + half)


def _write_cm(path: Path, nodes: int, conns):
    with path.open("w", encoding="utf-8") as f:
        f.write(f"Nodes {nodes}\nConnections {len(conns)}\n")
        for s, d, cid, start_us, size, _ in conns:
            f.write(f"{s}->{d} id {cid} start {int(round(start_us * 1_000_000))} size {size}\n")
    meta = {cid: (float(start_us), int(size), cls) for _, _, cid, start_us, size, cls in conns}
    return len(conns), meta


def make_perm_matrix(path: Path, nodes: int, seed: int, flow_bytes: int):
    rng = random.Random(seed)
    dests = list(range(nodes))
    rng.shuffle(dests)
    for i in range(nodes):
        if dests[i] == i:
            j = (i + 1) % nodes
            dests[i], dests[j] = dests[j], dests[i]
    conns = [(s, d, fid + 1, 0.0, flow_bytes, "bulk") for fid, (s, d) in enumerate(enumerate(dests))]
    return _write_cm(path, nodes, conns)


def make_mixed_poisson_1024(path: Path, seed: int):
    rng = random.Random(seed * 97 + 1)
    conns = []
    n_flows = 1024
    mean_iat_us = 1500.0 / n_flows
    t_us = 0.0
    for fid in range(1, n_flows + 1):
        t_us += rng.expovariate(1.0 / mean_iat_us)
        s = rng.randrange(128)
        d = rng.randrange(127)
        if d >= s:
            d += 1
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
    return _write_cm(path, 128, conns)


def make_incast_8to1(path: Path, seed: int):
    rng = random.Random(seed * 53 + 3)
    hosts = list(range(128))
    rng.shuffle(hosts)
    receivers = hosts[:16]
    conns = []
    fid = 1
    for idx, s in enumerate(hosts):
        d = receivers[idx % 16]
        if d == s:
            d = receivers[(idx + 1) % 16]
        conns.append((s, d, fid, 0.0, INCAST_FLOW_BYTES, "incast"))
        fid += 1
    return _write_cm(path, 128, conns)


def build_cmd(binary: Path, job: dict):
    cmd = [
        str(binary),
        f"--nodes={job.get('nodes', 128)}",
        f"--tiers={job.get('tiers', 3)}",
        f"--workload={job.get('workload', 'matrix')}",
        f"--linkGbps={job.get('link_gbps', 100)}",
        f"--hopLatencyUs={job.get('hop_latency_us', 1.0)}",
        f"--paths={PATHS}",
        f"--mtu={MTU}",
        f"--queuePkts={job.get('queue_pkts', 200)}",
        f"--torDownQueuePkts={job.get('tor_down_q', 1000)}",
        f"--ecnThreshPkts={job.get('ecn_pkts', 15)}",
        f"--bdpBytes={job.get('bdp', 0)}",  # 0 = auto-compute exact topology physical 1-BDP
        f"--endUs={job.get('end_us', 30000)}",
        f"--seed={job['seed']}",
        f"--aspraySeed={1000003 + job['seed']}",
        f"--minRtoUs={job.get('min_rto_us', 200)}",
        f"--rtoBackoffCapUs={job.get('rto_cap_us', 2000)}",
        f"--policy={job['policy']}",
        f"--scenario={job['scenario']}",
        f"--ccMode={job.get('cc_mode', 'nscc')}",
        f"--blackholeMode={job.get('blackhole_mode', 'full')}",
        f"--faultPlacement={job.get('fault_placement', 'stratified')}",
        f"--faultJitter={1 if job.get('fault_jitter', True) else 0}",
        f"--oooBufCap={job.get('ooo_cap', 64)}",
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


def _safe_name(s: str) -> str:
    return re.sub(r"[^A-Za-z0-9._-]+", "_", s)


def run_job(binary: Path, job: dict, meta_lookup: dict, log_dir: Path, timeout: int, save_full_stdout: bool):
    cmd = build_cmd(binary, job)
    repro_cmd = " ".join(shlex.quote(x) for x in cmd)

    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        rc = proc.returncode
        stdout = proc.stdout
        stderr = proc.stderr
    except subprocess.TimeoutExpired as exc:
        rc = 124
        stdout = exc.stdout.decode("utf-8", errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        stderr = exc.stderr.decode("utf-8", errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")

    is_barrier = (job.get("workload", "matrix") == "ai_collective_barrier")
    meta = {} if is_barrier else meta_lookup[job["matrix"]]

    topo_m = RE_TOPO.search(stdout)
    base_rtt_us = float(topo_m.group(5)) if topo_m else None
    true_bdp_bytes = int(topo_m.group(6)) if topo_m else None
    eff_bdp_bytes = int(topo_m.group(7)) if topo_m else None
    init_cwnd_pkts = int(topo_m.group(11)) if topo_m else None
    max_cwnd_pkts = int(topo_m.group(12)) if topo_m else None

    sc_m = RE_SCENARIO.search(stdout)
    affected_links = int(sc_m.group(4)) if sc_m else 0
    min_f_sw = int(sc_m.group(6)) if sc_m else 0
    max_f_sw = int(sc_m.group(7)) if sc_m else 0
    trig_us = int(sc_m.group(8)) if sc_m else 0
    end_trig_us = int(sc_m.group(9)) if sc_m else 0

    fcts, ooos, flow_gps = [], [], []
    stall_us_list, stall_ev_list = [], []
    class_fcts = defaultdict(list)
    min_start_us = None
    max_end_us = 0.0
    total_delivered_bytes = 0
    odrops = new_tot = rtx_tot = acks_tot = dup_acks_tot = dup_nacks_tot = dup_data_tot = nacks_tot = stall_blocked_tot = 0
    e2e_deliv_err_max = 0

    for m in RE_FLOW.finditer(stdout):
        fid = int(m.group(3))
        end_t = float(m.group(4))
        new_tot += int(m.group(7))
        rtx_tot += int(m.group(8))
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
        gp = (fbytes * 8.0) / (dur * 1000.0)
        fcts.append(dur)
        ooos.append(max_ooo)
        flow_gps.append(gp)
        cls = meta[fid][2] if (not is_barrier and fid in meta) else "collective"
        class_fcts[cls].append(dur)

    cerr_max = 0
    fail_open_sum = 0
    for m in RE_ALIAS_END.finditer(stdout):
        fail_open_sum += int(m.group(1))
        cerr_max = max(cerr_max, int(m.group(4)))

    ecn_m = trim_m = qdrop_m = bh_m = bh_data_m = bh_ctrl_m = cw_rr = cw_vf = cw_vt = fl_sw = 0
    fm = RE_FABRIC.search(stdout)
    if fm:
        ecn_m = int(fm.group(1))
        trim_m = int(fm.group(2))
        qdrop_m = int(fm.group(3))
        bh_m = int(fm.group(4))
        bh_data_m = int(fm.group(5))
        bh_ctrl_m = int(fm.group(6))
        cw_rr = int(fm.group(7))
        cw_vf = int(fm.group(8))
        cw_vt = int(fm.group(9))
        fl_sw = int(fm.group(10))

    mean_fct = statistics.mean(fcts) if fcts else 0.0
    mean_stall_us = statistics.mean(stall_us_list) if stall_us_list else 0.0
    stall_pct = (100.0 * mean_stall_us / mean_fct) if mean_fct > 0 else 0.0

    makespan_us = max(0.1, max_end_us - (min_start_us if min_start_us is not None else 0.0)) if fcts else 0.0
    agg_goodput_gbps = (total_delivered_bytes * 8.0) / (makespan_us * 1000.0) if makespan_us > 0 else 0.0
    per_host_agg_gbps = agg_goodput_gbps / float(job.get("nodes", 128)) if agg_goodput_gbps > 0 else 0.0

    res = {
        "exp": job["exp"],
        "tag": job["tag"],
        "variant": job.get("variant", "default"),
        "mrc_mode": job.get("mrc_mode", "mrc"),
        "workload": job.get("workload", "matrix"),
        "scenario": job["scenario"],
        "fault_placement": job.get("fault_placement", "stratified"),
        "blackhole_mode": job.get("blackhole_mode", "full"),
        "cc_mode": job.get("cc_mode", "nscc"),
        "ooo_cap": job.get("ooo_cap", 64),
        "init_cwnd_pkts": init_cwnd_pkts,
        "max_cwnd_pkts": max_cwnd_pkts,
        "base_rtt_us": base_rtt_us,
        "true_bdp_bytes": true_bdp_bytes,
        "eff_bdp_bytes": eff_bdp_bytes,
        "affected_links": affected_links,
        "min_faults_per_sw": min_f_sw,
        "max_faults_per_sw": max_f_sw,
        "fault_trigger_us": trig_us,
        "fault_end_us": end_trig_us,
        "seed": job["seed"],
        "policy": job["policy"],
        "exit_code": rc,
        "completed": len(fcts),
        "expected": job["expected"],
        "completion_pct": 100.0 * len(fcts) / job["expected"] if job["expected"] else 0.0,
        "makespan_us": makespan_us,
        "fct_p50_us": percentile(fcts, 0.50),
        "fct_p99_us": percentile(fcts, 0.99),
        "mice_p99_us": percentile(class_fcts.get("mice", []), 0.99),
        "eleph_p99_us": percentile(class_fcts.get("elephant", []), 0.99),
        "mean_flow_goodput_gbps": statistics.mean(flow_gps) if flow_gps else 0.0,
        "agg_goodput_gbps": agg_goodput_gbps,
        "per_host_agg_goodput_gbps": per_host_agg_gbps,
        "ooo_p99_pkts": percentile(ooos, 0.99),
        "ooo_buf_drops": odrops,
        "new_packets": new_tot,
        "rtx_packets": rtx_tot,
        "data_acks": acks_tot,
        "dup_acks": dup_acks_tot,
        "dup_nacks": dup_nacks_tot,
        "dup_data_pkts": dup_data_tot,
        "data_nacks": nacks_tot,
        "mpr_stall_events": sum(stall_ev_list),
        "mpr_stall_blocked": stall_blocked_tot,
        "mpr_stall_mean_us": mean_stall_us,
        "mpr_stall_pct": stall_pct,
        "fail_open": fail_open_sum,
        "conservation_error_max": cerr_max,
        "e2e_delivery_error_max": e2e_deliv_err_max,
        "ecn_marked": ecn_m,
        "trimmed": trim_m,
        "queue_drops": qdrop_m,
        "blackhole_drops": bh_m,
        "bh_data_drops": bh_data_m,
        "bh_ctrl_drops": bh_ctrl_m,
        "cw_reroutes": cw_rr,
        "cw_voq_flushes": cw_vf,
        "cw_voq_timeouts": cw_vt,
        "flowlet_switches": fl_sw,
    }

    if is_barrier:
        phases = {}
        for bm in RE_BARRIER_PHASE.finditer(stdout):
            pid = int(bm.group(1))
            phases[pid] = {
                "kind": bm.group(2),
                "done_steps": int(bm.group(3)),
                "tot_steps": int(bm.group(4)),
                "done_groups": int(bm.group(5)),
                "tot_groups": int(bm.group(6)),
                "flows": int(bm.group(7)),
                "cct_us": float(bm.group(10)),
                "min_group_cct_us": float(bm.group(11)),
                "mean_group_cct_us": float(bm.group(12)),
            }
        bs = RE_BARRIER_SUM.search(stdout)
        phases_done = int(bs.group(2)) if bs else 0
        res["barrier_phases_completed"] = phases_done
        if phases_done == 4 and all(p in phases for p in (1, 2, 3, 4)):
            r1, r2, r3, r4 = phases[1]["cct_us"], phases[2]["cct_us"], phases[3]["cct_us"], phases[4]["cct_us"]
            res.update({
                "cct_r1_a2a_us": r1,
                "cct_r2_ring_us": r2,
                "cct_r3_a2a_us": r3,
                "cct_r4_ring_us": r4,
                "cct_r2_ring_mean_grp_us": phases[2]["mean_group_cct_us"],
                "cct_r4_ring_mean_grp_us": phases[4]["mean_group_cct_us"],
                "cct_a2a_mean_us": 0.5 * (r1 + r3),
                "cct_ring_mean_us": 0.5 * (r2 + r4),
                "cct_sum_us": r1 + r2 + r3 + r4,
            })

    # Single unified audit gate: exact same criteria govern anomaly log dumping AND report inclusion
    reasons = audit_failure_reasons(res)
    anomaly = len(reasons) > 0
    res["audit_passed"] = not anomaly
    res["audit_failures"] = ",".join(reasons)

    exp_log_dir = log_dir / _safe_name(job["exp"])
    exp_log_dir.mkdir(parents=True, exist_ok=True)
    log_path = exp_log_dir / f"{_safe_name(job['tag'])}__{_safe_name(job.get('variant', 'default'))}__{_safe_name(job['policy'])}__s{job['seed']}.log"
    summary_lines = [
        ln for ln in stdout.splitlines()
        if ln.startswith(("NS3_TOPO_META", "ASPRAY_SCENARIO", "NS3_BARRIER_", "NS3_FABRIC_STATS"))
    ]
    with log_path.open("w", encoding="utf-8") as lf:
        lf.write(f"CMD: {repro_cmd}\n")
        lf.write(f"EXIT_CODE: {rc}\n")
        lf.write(f"AUDIT_PASSED: {not anomaly} FAILURES: {res['audit_failures'] or 'none'}\n")
        lf.write(f"COMPLETED: {len(fcts)}/{job['expected']} CERR_MAX: {cerr_max} E2E_ERR_MAX: {e2e_deliv_err_max}\n")
        if summary_lines:
            lf.write("\n--- SUMMARY STDOUT ---\n")
            lf.write("\n".join(summary_lines) + "\n")
        if stderr.strip():
            lf.write("\n--- STDERR ---\n")
            lf.write(stderr)
        if save_full_stdout or anomaly:
            lf.write("\n--- FULL STDOUT ---\n")
            lf.write(stdout)

    res["audit_log"] = str(log_path.relative_to(log_dir.parent))
    res["repro_cmd"] = repro_cmd
    return res


def fmt(v, d=1):
    return "—" if v is None else f"{v:.{d}f}"


def fmt_ci(vals, d=1):
    m, lo, hi = mean_ci95(vals)
    if m is None:
        return "—"
    if len(vals) < 2:
        return f"{m:.{d}f}"
    return f"{m:.{d}f} ± {(hi - lo) / 2.0:.{d}f}"


def audit_failure_reasons(r: dict):
    reasons = []
    if r.get("exit_code", -1) != 0:
        reasons.append("nonzero_exit")
    if r.get("completed", 0) != r.get("expected", -1):
        reasons.append("incomplete_flows")
    if r.get("conservation_error_max", 0) != 0:
        reasons.append("selector_conservation_err")
    if r.get("e2e_delivery_error_max", 0) != 0:
        reasons.append("e2e_delivery_err")
    if r.get("mrc_mode", "mrc") == "mrc" and r.get("ooo_buf_drops", 0) != 0:
        reasons.append("mrc_ooo_drop")
    if r.get("workload", "matrix") == "ai_collective_barrier" and r.get("barrier_phases_completed", 0) != 4:
        reasons.append("incomplete_barrier_phases")
    return reasons


def is_valid_row(r: dict) -> bool:
    return len(audit_failure_reasons(r)) == 0


def write_reports(rows, out_dir: Path, htsim_csv: Path = None):
    mrc_rows = [r for r in rows if r["mrc_mode"] == "mrc"]
    mrc_passed = [r for r in mrc_rows if is_valid_row(r)]
    valid_all = [r for r in rows if is_valid_row(r)]
    max_mrc_drops = max((r["ooo_buf_drops"] for r in mrc_rows), default=0)
    max_cerr = max((r["conservation_error_max"] for r in rows), default=0)
    max_e2e_err = max((r["e2e_delivery_error_max"] for r in rows), default=0)
    lines = [
        "# PRB-Tag NS-3.46.1 OCP-MRC Evaluation Report (Audited Methodology)",
        "",
        "- Simulator: **ns-3.46.1** (`contrib/prb-mrc`, `-d optimized`, adapted baseline implementations in unified MRC fabric)",
        f"- Generated (UTC): {datetime.now(timezone.utc).isoformat()}",
        f"- Total runs: **{len(rows)}** (Audit-passed: **{len(valid_all)}/{len(rows)}**, MRC configured: **{len(mrc_rows)}**, MRC audit-passed: **{len(mrc_passed)}/{len(mrc_rows)}**, Legacy-NDP ablation: **{len(rows)-len(mrc_rows)}**)",
        f"- Failures: **{sum(r['exit_code'] != 0 for r in rows)}**, "
        f"Incomplete: **{sum(r['completed'] < r['expected'] for r in rows)}**, "
        f"Selector conservation err max: **{max_cerr} B**, "
        f"E2E delivery err max: **{max_e2e_err} B**, "
        f"Max MRC out-of-window drops: **{max_mrc_drops}**",
        "",
    ]

    pol_order = CORE11 + ABL3_EXTRA
    pol_rank = {p: i for i, p in enumerate(pol_order)}
    by_tag_pol_seed = defaultdict(dict)
    for r in valid_all:
        if r["variant"] == "default":
            by_tag_pol_seed[(r["tag"], r["policy"])][r["seed"]] = r

    def render_table(sub_rows, mixed=False):
        out = []
        if mixed:
            out.append("| Policy | Valid/Tot | p99 (µs, 95% CI) | Mice p99 | Eleph p99 | Mean Flow GP (Gbps) | Agg GP (Gbps) | OOO p99 | HOL Stall (µs / %) | Drops | RTX | DupACK |")
            out.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        else:
            out.append("| Policy | Valid/Tot | p50 (µs) | p99 FCT (µs, 95% CI) | Mean Flow GP (Gbps, 95% CI) | Per-Host Agg GP | OOO p99 | HOL Stall (µs / %) | Drops | RTX | DupACK |")
            out.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
        by_pol = defaultdict(list)
        for r in sub_rows:
            by_pol[r["policy"]].append(r)
        for pol in sorted(by_pol.keys(), key=lambda p: (pol_rank.get(p, 99), p)):
            rs_all = by_pol[pol]
            rs = [r for r in rs_all if is_valid_row(r)]
            pl = f"**{pol}**" if pol == "prb_tag" else pol
            vt = f"{len(rs)}/{len(rs_all)}"
            if not rs:
                cols = " | ".join(["—"] * (10 if mixed else 9))
                out.append(f"| {pl} | {vt} | {cols} |")
                continue
            p50 = statistics.mean([r["fct_p50_us"] for r in rs if r["fct_p50_us"] is not None])
            p99_ci = fmt_ci([r["fct_p99_us"] for r in rs], 1)
            fgp_ci = fmt_ci([r["mean_flow_goodput_gbps"] for r in rs], 2)
            agg_gp = statistics.mean([r["agg_goodput_gbps"] for r in rs])
            ph_agg = statistics.mean([r["per_host_agg_goodput_gbps"] for r in rs])
            ooo = statistics.mean([r["ooo_p99_pkts"] for r in rs if r["ooo_p99_pkts"] is not None])
            st_us = statistics.mean([r["mpr_stall_mean_us"] for r in rs])
            st_pct = statistics.mean([r["mpr_stall_pct"] for r in rs])
            dr = statistics.mean([r["ooo_buf_drops"] for r in rs])
            rx = statistics.mean([r["rtx_packets"] for r in rs])
            da = statistics.mean([r["dup_acks"] for r in rs])
            st_str = f"{st_us:.1f} ({st_pct:.1f}%)"
            if mixed:
                mp = fmt(statistics.mean([r["mice_p99_us"] for r in rs if r["mice_p99_us"] is not None]), 1)
                ep = fmt(statistics.mean([r["eleph_p99_us"] for r in rs if r["eleph_p99_us"] is not None]), 1)
                out.append(f"| {pl} | {vt} | {p99_ci} | {mp} | {ep} | {fgp_ci} | {agg_gp:.1f} | {ooo:.1f} | {st_str} | {dr:.0f} | {rx:.0f} | {da:.0f} |")
            else:
                out.append(f"| {pl} | {vt} | {p50:.1f} | {p99_ci} | {fgp_ci} | {ph_agg:.2f} | {ooo:.1f} | {st_str} | {dr:.0f} | {rx:.0f} | {da:.0f} |")
        out.append("")
        return out

    exp_titles = [
        ("Exp1_BoundedMPR", "## Exp-1: Bounded OCP MRC Maximum PSN Range (MPR = B) Sweep"),
        ("Exp2_RealCC", "## Exp-2: Congestion-Control Engine Matrix (MPR = B = 64, True 1-BDP Fixed-44)"),
        ("Exp3_DynFault_PropH", "## Exp-3: First-Hop Dynamic Faults, Full Blackhole, Prop Skew & Clustered Random Faults"),
        ("Exp4_AggCore_Downstream", "## Exp-4: Upper-Tier (Agg-Core) & Downstream (Agg->DstToR) Faults (MPR = B = 64)"),
        ("Exp5_AIWorkloads", "## Exp-5: Realistic AI Cluster Workloads (Poisson, True Barrier Collectives, Incast)"),
        ("Exp6_Topo2Tier_Sym", "## Exp-6: Two-Tier Leaf-Spine & Healthy Symmetric Sanity (MPR = B = 64)"),
    ]
    for exp_key, title in exp_titles:
        sub = [r for r in rows if r["exp"] == exp_key]
        if not sub:
            continue
        lines.append(title)
        lines.append("")
        for tag in sorted({r["tag"] for r in sub}):
            lines.append(f"### {tag}")
            lines.append("")
            lines.extend(render_table([r for r in sub if r["tag"] == tag], mixed=("Mixed_Poisson" in tag)))

    # True Event-Driven Barrier W4b CCT Table (per-group 30-step Ring micro-barriers + 4 global phase barriers)
    w4b_rows = [r for r in valid_all if r["tag"] == "W4b_AI_Collective_Barrier_M2_B064" and "cct_sum_us" in r]
    if w4b_rows:
        cct_lines = [
            "## W4b True Event-Driven Synchronous Barrier CCT (8x16-GPU Cross-ToR Groups: 2x Full 16x15 All-to-All + 2x Independent Per-Group 30-Step Ring AllReduce, MPR = 64)",
            "",
            "| Scheme | P1 All-to-All (µs) | P2 Ring-30 (µs) | P3 All-to-All (µs) | P4 Ring-30 (µs) | 4-Phase Barrier Sum (µs) | vs PRB-Tag A2A / Ring |",
            "|---|---:|---:|---:|---:|---:|---:|",
        ]
        by_pol = defaultdict(list)
        for r in w4b_rows:
            by_pol[r["policy"]].append(r)
        prb_by_s = {r["seed"]: r for r in by_pol.get("prb_tag", [])}
        for pol in sorted(by_pol.keys(), key=lambda p: (statistics.mean([x["cct_sum_us"] for x in by_pol[p]]), p)):
            rs = by_pol[pol]
            r1 = fmt_ci([x["cct_r1_a2a_us"] for x in rs], 1)
            r2 = fmt_ci([x["cct_r2_ring_us"] for x in rs], 1)
            r3 = fmt_ci([x["cct_r3_a2a_us"] for x in rs], 1)
            r4 = fmt_ci([x["cct_r4_ring_us"] for x in rs], 1)
            sm = fmt_ci([x["cct_sum_us"] for x in rs], 1)
            a2a_sp, ring_sp = [], []
            for x in rs:
                if x["seed"] in prb_by_s:
                    px = prb_by_s[x["seed"]]
                    a2a_sp.append(x["cct_a2a_mean_us"] / px["cct_a2a_mean_us"])
                    ring_sp.append(x["cct_ring_mean_us"] / px["cct_ring_mean_us"])
            sp_str = "1.00× / 1.00×" if pol == "prb_tag" else (f"{statistics.mean(a2a_sp):.2f}× / {statistics.mean(ring_sp):.2f}×" if a2a_sp else "—")
            pl = f"**{pol}**" if pol == "prb_tag" else pol
            cct_lines.append(f"| {pl} | {r1} | {r2} | {r3} | {r4} | {sm} | {sp_str} |")
        cct_lines.append("")
        lines.extend(cct_lines)
        (out_dir / "w4b_cct_summary.md").write_text("\n".join(cct_lines), encoding="utf-8")

    # Exp-7: Component Ablation & Protocol-Semantics Comparison
    lines.append("## Exp-7: Component Ablation, Bidirectional Fixed-50 & MRC-vs-LegacyNDP Semantics")
    lines.append("")
    abl_pairs = [
        ("E6_Abl_M2_B064_nscc", "E1_M2_B064_nscc"),
        ("E6_Abl_SrcM2_B064_fixed50", "E1_SrcM2_B064_fixed50"),
        ("E6_Abl_S5_degrade_B064_nscc", "E3_S5_degrade_B064_nscc"),
        ("E6_Abl_S6_blackhole_B064_nscc", "E3_S6_blackhole_B064_nscc"),
        ("E6_Abl_PropH_B064_nscc", "E3_PropH_B064_nscc"),
    ]
    for abl_tag, ref_tag in abl_pairs:
        merged = [r for r in rows if r["tag"] == abl_tag]
        merged += [r for r in rows if r["tag"] == ref_tag and r["policy"] in ("prb_tag", "wcmp_phys")]
        if merged:
            lines.append(f"### {abl_tag}")
            lines.append("")
            lines.extend(render_table(merged))
    for extra_tag in ("E6_BidirM2_B064_fixed50_MRC", "E6_LegacyNDP_SrcM2_B064_fixed50"):
        sub_e = [r for r in rows if r["tag"] == extra_tag]
        if sub_e:
            lines.append(f"### {extra_tag}")
            lines.append("")
            lines.extend(render_table(sub_e))

    # Exp-8: Sensitivity & Scalability
    lines.append("## Exp-8: Dimensionless Parameter Sensitivity & Scalability (True-BDP 400G / High-RTT / 432 Hosts)")
    lines.append("")
    sens_pairs = [
        ("C1_Static_cap25", "E1_M2_B064_nscc"),
        ("C2_Dyn_degrade", "E3_S5_degrade_B064_nscc"),
        ("C3_Dyn_blackhole", "E3_S6_blackhole_B064_nscc"),
    ]
    for stag, ref_tag in sens_pairs:
        def_rows = [r for r in rows if r["tag"] == ref_tag and r["policy"] == "prb_tag" and 13 <= r["seed"] <= 17]
        s_rows = def_rows + [r for r in rows if r["tag"] == stag]
        if s_rows:
            lines.append(f"### {stag}")
            lines.append("")
            lines.append("| Variant | Valid/Tot | p99 FCT (µs, 95% CI) | Mean Flow GP (Gbps, 95% CI) | Per-Host Agg GP | OOO p99 | HOL Stall (µs / %) | Drops | RTX | DupACK |")
            lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
            by_v = defaultdict(list)
            for r in s_rows:
                by_v[r["variant"]].append(r)
            for var in sorted(by_v.keys(), key=lambda v: (0 if v == "default" else 1, v)):
                rs_all = by_v[var]
                rs = [r for r in rs_all if is_valid_row(r)]
                vl = f"**{var}**" if var == "default" else var
                vt = f"{len(rs)}/{len(rs_all)}"
                if not rs:
                    lines.append(f"| {vl} | {vt} | — | — | — | — | — | — | — | — |")
                    continue
                p99_ci = fmt_ci([r["fct_p99_us"] for r in rs], 1)
                gp_ci = fmt_ci([r["mean_flow_goodput_gbps"] for r in rs], 2)
                ph_agg = statistics.mean([r["per_host_agg_goodput_gbps"] for r in rs])
                ooo = statistics.mean([r["ooo_p99_pkts"] for r in rs if r["ooo_p99_pkts"] is not None])
                st_us = statistics.mean([r["mpr_stall_mean_us"] for r in rs])
                st_pct = statistics.mean([r["mpr_stall_pct"] for r in rs])
                dr = statistics.mean([r["ooo_buf_drops"] for r in rs])
                rx = statistics.mean([r["rtx_packets"] for r in rs])
                da = statistics.mean([r["dup_acks"] for r in rs])
                lines.append(f"| {vl} | {vt} | {p99_ci} | {gp_ci} | {ph_agg:.2f} | {ooo:.1f} | {st_us:.1f} ({st_pct:.1f}%) | {dr:.0f} | {rx:.0f} | {da:.0f} |")
            lines.append("")

    for dtag in ("D1_400G_cap25_NSCC", "D2_HighRTT_cap25_NSCC", "D3_Scale432_cap25_NSCC"):
        sub_d = [r for r in rows if r["tag"] == dtag]
        if sub_d:
            lines.append(f"### {dtag}")
            lines.append("")
            lines.extend(render_table(sub_d))

    # Paired p99 Speedup Summary Table (95% CI)
    lines.append("## Paired p99 Speedup Ratios of PRB-Tag Over Six Leading Adapted Baselines (95% CI)")
    lines.append("")
    lines.append("| Scenario | vs WCMP | vs REPS | vs Rondo | vs LAPS | vs ConWeave | vs DFS |")
    lines.append("|---|---|---|---|---|---|---|")
    speedup_tags = [
        "E1_M2_B032_nscc", "E1_M2_B064_nscc", "E1_SrcM2_B064_fixed50", "E6_BidirM2_B064_fixed50_MRC",
        "E2_M2_B064_swift", "E2_M2_B064_dcqcn", "E2_M2_B064_fixed44_1bdp", "E1_D2_B064_nscc",
        "E3_S5_degrade_B064_nscc", "E3_S6_blackhole_B064_nscc", "E3_PropH_B064_nscc",
        "E3_Clustered_cap25_B064_nscc", "E3_Clustered_blackhole_B064_nscc",
        "E4_Agg_cap25_B064_nscc", "E4_Agg_dyn_degrade_B064_nscc", "E4_Agg_dyn_blackhole_B064_nscc",
        "E4_Agg_prop_hetero_B064_nscc", "E4_DstDown_cap25_B064_nscc",
        "W4a_Scale1024_Mixed_Poisson_M2_B064", "W4b_AI_Collective_Barrier_M2_B064",
        "E5_T2_dual25_2tier_B064", "E5_T3_cap25_2tier_B064",
        "D1_400G_cap25_NSCC", "D2_HighRTT_cap25_NSCC", "D3_Scale432_cap25_NSCC",
    ]

    def paired_ci(tag, base):
        amap = by_tag_pol_seed.get((tag, "prb_tag"), {})
        bmap = by_tag_pol_seed.get((tag, base), {})
        common = sorted(set(amap.keys()) & set(bmap.keys()))
        if not common:
            return "—"
        ratios = [bmap[s]["fct_p99_us"] / amap[s]["fct_p99_us"] for s in common if amap[s]["fct_p99_us"] and bmap[s]["fct_p99_us"]]
        m, lo, hi = mean_ci95(ratios)
        if m is None:
            return "—"
        return f"{m:.2f} ± {(hi - lo) / 2.0:.2f}×"

    for tag in speedup_tags:
        if any(r["tag"] == tag for r in valid_all):
            lines.append(
                f"| {tag} | {paired_ci(tag, 'wcmp_phys')} | {paired_ci(tag, 'reps_official')} | "
                f"{paired_ci(tag, 'rondo')} | {paired_ci(tag, 'laps_joint')} | "
                f"{paired_ci(tag, 'conweave')} | {paired_ci(tag, 'dfs_int')} |"
            )
    lines.append("")
    (out_dir / "ns3_mrc_analysis.md").write_text("\n".join(lines), encoding="utf-8")

    # Side-by-side NS-3 vs htsim comparison (only for tags with matching definitions)
    if htsim_csv and htsim_csv.exists():
        ht = defaultdict(list)
        with htsim_csv.open("r", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                if row.get("variant", "default") == "default" and row.get("fct_p99_us"):
                    ht[(row["tag"], row["policy"])].append(float(row["fct_p99_us"]))
        ns = defaultdict(list)
        for r in valid_all:
            if r["variant"] == "default" and r["fct_p99_us"] is not None:
                ns[(r["tag"], r["policy"])].append(r["fct_p99_us"])

        clines = [
            "# NS-3.46.1 (Audited) vs. Legacy csg-htsim Reference Table",
            "",
            "> Note: Audited NS-3 runs use true physical 1-BDP, dup-ACK suppression, physical full blackhole, and per-seed stratified fault placement + jitter.",
            "",
            "| Scenario | PRB-Tag NS-3 / htsim (µs) | WCMP NS-3 / htsim | REPS NS-3 / htsim | Rondo NS-3 / htsim | LAPS NS-3 / htsim | ConWeave NS-3 / htsim | DFS NS-3 / htsim | PRB-Tag Rank (NS-3) |",
            "|---|---|---|---|---|---|---|---|---:|",
        ]
        for tag in speedup_tags:
            if (tag, "prb_tag") not in ns:
                continue
            def pair_str(pol):
                nv = statistics.mean(ns[(tag, pol)]) if (tag, pol) in ns else None
                hv = statistics.mean(ht[(tag, pol)]) if (tag, pol) in ht else None
                if nv is None:
                    return "—"
                return f"{nv:.1f} / {hv:.1f}" if hv is not None else f"{nv:.1f} / —"
            pols_here = [p for p in CORE11 if (tag, p) in ns]
            ranked = sorted(pols_here, key=lambda p: statistics.mean(ns[(tag, p)]))
            rk = ranked.index("prb_tag") + 1 if "prb_tag" in ranked else 0
            clines.append(
                f"| {tag} | **{pair_str('prb_tag')}** | {pair_str('wcmp_phys')} | {pair_str('reps_official')} | "
                f"{pair_str('rondo')} | {pair_str('laps_joint')} | {pair_str('conweave')} | {pair_str('dfs_int')} | "
                f"#{rk}/{len(ranked)} |"
            )
        clines.append("")
        (out_dir / "ns3_vs_htsim_comparison.md").write_text("\n".join(clines), encoding="utf-8")


def build_jobs(mat_dir: Path, meta_lookup: dict):
    perm128, incast128, perm128_8mb, perm432 = {}, {}, {}, {}
    for s in range(13, 23):
        p = mat_dir / f"perm128_3584kb_s{s}.cm"
        n, m = make_perm_matrix(p, 128, s, PERM_FLOW_BYTES)
        perm128[s] = (str(p), n); meta_lookup[str(p)] = m

        p2 = mat_dir / f"incast8to1_s{s}.cm"
        n2, m2 = make_incast_8to1(p2, s)
        incast128[s] = (str(p2), n2); meta_lookup[str(p2)] = m2

    mixed1024 = {}
    for s in range(13, 18):
        pm = mat_dir / f"mixed1024_poisson_s{s}.cm"
        nm, mm = make_mixed_poisson_1024(pm, s)
        mixed1024[s] = (str(pm), nm); meta_lookup[str(pm)] = mm

        p8 = mat_dir / f"perm128_8mb_s{s}.cm"
        n8, m8 = make_perm_matrix(p8, 128, s, 8_000_000)
        perm128_8mb[s] = (str(p8), n8); meta_lookup[str(p8)] = m8

        p432 = mat_dir / f"perm432_3584kb_s{s}.cm"
        n432, m432 = make_perm_matrix(p432, 432, s, PERM_FLOW_BYTES)
        perm432[s] = (str(p432), n432); meta_lookup[str(p432)] = m432

    jobs = []

    def add_job(exp, tag, sc, seed, pol, mat_pair=None, variant="default",
                workload="matrix", expected_override=None,
                nodes=128, tiers=3, link_gbps=100, hop_latency_us=1.0, bdp=0,
                cc="nscc", cwnd=50, cc_init_cwnd=16, cc_max_cwnd=64, ooo=64,
                queue_pkts=200, tor_down_q=1000, ecn_pkts=15,
                min_rto=200, rto_cap=2000, end_us=30000, mrc_mpr=True,
                blackhole_mode="full", fault_placement="stratified", fault_jitter=True,
                coll_group_size=16, coll_a2a_bytes=128000, coll_ring_bytes=64000,
                extra=None):
        jobs.append({
            "exp": exp, "tag": tag, "variant": variant,
            "workload": workload,
            "mrc_mode": "mrc" if mrc_mpr else "legacy_ndp",
            "scenario": sc, "seed": seed, "policy": pol,
            "matrix": mat_pair[0] if mat_pair else "",
            "expected": expected_override if expected_override is not None else mat_pair[1],
            "nodes": nodes, "tiers": tiers, "link_gbps": link_gbps,
            "hop_latency_us": hop_latency_us, "bdp": bdp,
            "cc_mode": cc, "cwnd": cwnd,
            "cc_init_cwnd": cc_init_cwnd, "cc_max_cwnd": cc_max_cwnd,
            "ooo_cap": ooo, "queue_pkts": queue_pkts, "tor_down_q": tor_down_q,
            "ecn_pkts": ecn_pkts, "min_rto_us": min_rto, "rto_cap_us": rto_cap,
            "end_us": end_us,
            "blackhole_mode": blackhole_mode,
            "fault_placement": fault_placement,
            "fault_jitter": fault_jitter,
            "coll_group_size": coll_group_size,
            "coll_a2a_bytes": coll_a2a_bytes,
            "coll_ring_bytes": coll_ring_bytes,
            "extra": list(extra or []),
        })

    # 1. Exp1_BoundedMPR (1,320)
    for sc_name, sc, caps in [("M2", "cap25_p25", [32, 64, 128, 256]), ("D2", "cap25_p50", [64, 128, 256])]:
        for cap in caps:
            for s in range(13, 23):
                for pol in CORE11:
                    add_job("Exp1_BoundedMPR", f"E1_{sc_name}_B{cap:03d}_nscc", sc, s, pol, perm128[s], cc="nscc", ooo=cap)
    for sc_name, sc, caps in [("SrcM2", "src_tor_cap25_p25", [64, 128, 256]), ("SrcD2", "src_tor_cap25_p50", [64, 128])]:
        for cap in caps:
            for s in range(13, 23):
                for pol in CORE11:
                    add_job("Exp1_BoundedMPR", f"E1_{sc_name}_B{cap:03d}_fixed50", sc, s, pol, perm128[s], cc="fixed", cwnd=50, ooo=cap)

    # 2. Exp2_RealCC (660) — Fixed window calibrated to true 3-tier 100G 1-BDP (44 pkts = 176 KB vs 174.8 KB)
    for sc_name, sc in [("M2", "cap25_p25"), ("D2", "cap25_p50")]:
        for cc_tag, cc_mode, cw in [("swift", "swift", 50), ("dcqcn", "dcqcn", 50), ("fixed44_1bdp", "fixed", 44)]:
            for s in range(13, 23):
                for pol in CORE11:
                    add_job("Exp2_RealCC", f"E2_{sc_name}_B064_{cc_tag}", sc, s, pol, perm128[s], cc=cc_mode, cwnd=cw, ooo=64)

    # 3. Exp3_DynFault_PropH (770: 550 stratified+jitter + 220 non-uniform clustered fault stress)
    for cc_tag, cc_mode in [("nscc", "nscc"), ("fixed50", "fixed")]:
        for s in range(13, 23):
            for pol in CORE11:
                add_job("Exp3_DynFault_PropH", f"E3_S5_degrade_B064_{cc_tag}", "dyn_degrade", s, pol, perm128[s], cc=cc_mode, ooo=64)
                add_job("Exp3_DynFault_PropH", f"E3_S6_blackhole_B064_{cc_tag}", "dyn_blackhole", s, pol, perm128[s], cc=cc_mode, ooo=64)
    for s in range(13, 23):
        for pol in CORE11:
            add_job("Exp3_DynFault_PropH", "E3_PropH_B064_nscc", "prop_hetero", s, pol, perm128[s], cc="nscc", ooo=64)
            # Non-uniform clustered random faults (each ToR randomly experiences 0..3 impaired uplinks, 25% global)
            add_job("Exp3_DynFault_PropH", "E3_Clustered_cap25_B064_nscc", "cap25_p25", s, pol, perm128[s],
                    cc="nscc", ooo=64, fault_placement="clustered")
            add_job("Exp3_DynFault_PropH", "E3_Clustered_blackhole_B064_nscc", "dyn_blackhole", s, pol, perm128[s],
                    cc="nscc", ooo=64, fault_placement="clustered")

    # 4. Exp4_AggCore_Downstream (550)
    for tag, sc in [
        ("E4_Agg_cap25_B064_nscc", "agg_cap25_p25"),
        ("E4_Agg_dyn_degrade_B064_nscc", "agg_dyn_degrade"),
        ("E4_Agg_dyn_blackhole_B064_nscc", "agg_dyn_blackhole"),
        ("E4_Agg_prop_hetero_B064_nscc", "agg_prop_hetero"),
        ("E4_DstDown_cap25_B064_nscc", "dst_down_cap25_p25"),
    ]:
        for s in range(13, 23):
            for pol in CORE11:
                add_job("Exp4_AggCore_Downstream", tag, sc, s, pol, perm128[s], cc="nscc", ooo=64)

    # 5. Exp5_AIWorkloads (330) — W4b uses true event-driven 62-barrier 16-GPU All-to-All + 30-step Ring AllReduce (11,520 flows)
    for s in range(13, 18):
        for pol in CORE11:
            add_job("Exp5_AIWorkloads", "W4a_Scale1024_Mixed_Poisson_M2_B064", "cap25_p25", s, pol, mixed1024[s], cc="nscc", ooo=64, end_us=45000)
            add_job("Exp5_AIWorkloads", "W4b_AI_Collective_Barrier_M2_B064", "cap25_p25", s, pol,
                    mat_pair=None, workload="ai_collective_barrier", expected_override=11520,
                    cc="nscc", ooo=64, end_us=60000,
                    coll_group_size=16, coll_a2a_bytes=128000, coll_ring_bytes=64000)
    for s in range(13, 23):
        for pol in CORE11:
            add_job("Exp5_AIWorkloads", "W4c_Incast_8to1_M2_B064_nscc", "cap25_p25", s, pol, incast128[s], cc="nscc", ooo=64, end_us=35000)
            add_job("Exp5_AIWorkloads", "W4c_Incast_8to1_SrcM2_B064_fixed50", "src_tor_cap25_p25", s, pol, incast128[s], cc="fixed", cwnd=50, ooo=64, end_us=35000)

    # 6. Exp6_Topo2Tier_Sym (550)
    for tag, sc in [
        ("E5_T1_sym_2tier_B064", "symmetric"),
        ("E5_T2_dual25_2tier_B064", "cap25_p50"),
        ("E5_T3_cap25_2tier_B064", "cap25_p25"),
    ]:
        for s in range(13, 23):
            for pol in CORE11:
                add_job("Exp6_Topo2Tier_Sym", tag, sc, s, pol, perm128[s], cc="nscc", ooo=64, tiers=2)
    for cc_tag, cc_mode in [("nscc", "nscc"), ("fixed50", "fixed")]:
        for s in range(13, 23):
            for pol in CORE11:
                add_job("Exp6_Topo2Tier_Sym", f"E7_D1_sym_B064_{cc_tag}", "symmetric", s, pol, perm128[s], cc=cc_mode, ooo=64)

    # 7. Exp7_Ablation (330)
    for tag, sc, cc in [
        ("E6_Abl_M2_B064_nscc", "cap25_p25", "nscc"),
        ("E6_Abl_SrcM2_B064_fixed50", "src_tor_cap25_p25", "fixed"),
        ("E6_Abl_S5_degrade_B064_nscc", "dyn_degrade", "nscc"),
        ("E6_Abl_S6_blackhole_B064_nscc", "dyn_blackhole", "nscc"),
        ("E6_Abl_PropH_B064_nscc", "prop_hetero", "nscc"),
    ]:
        for s in range(13, 23):
            for pol in ABL3_EXTRA:
                add_job("Exp7_Ablation", tag, sc, s, pol, perm128[s], cc=cc, ooo=64)
    for s in range(13, 23):
        for pol in CORE11 + ["prb_tag_online"]:
            add_job("Exp7_Ablation", "E6_BidirM2_B064_fixed50_MRC", "cap25_p25", s, pol, perm128[s], cc="fixed", cwnd=50, ooo=64)
    for s in range(13, 23):
        for pol in CORE6:
            add_job("Exp7_Ablation", "E6_LegacyNDP_SrcM2_B064_fixed50", "src_tor_cap25_p25", s, pol, perm128[s],
                    cc="fixed", cwnd=50, ooo=64, mrc_mpr=False)

    # 8. Exp8_Sensitivity_Scale (270) — True-BDP calibrated 400G & High-RTT without dead cwnd args
    param_variants = (
        [(f"alpha={v}", [f"--prbAlpha={v}"]) for v in ("0.125", "0.50")]
        + [(f"theta={v}", [f"--prbThetaCong={v}"]) for v in ("1.20", "1.60")]
        + [(f"beta={v}", [f"--prbBetaRec={v}"]) for v in ("0.01", "0.04")]
        + [(f"stall={v}", [f"--prbStallMult={v}"]) for v in ("3.0", "7.0")]
        + [(f"qmult={v}", [f"--prbQMult={v}"]) for v in ("4.0", "16.0")]
        + [(f"incast={v}", [f"--prbIncastThresh={v}"]) for v in ("0.60", "0.90")]
    )
    for tag, sc in [
        ("C1_Static_cap25", "cap25_p25"),
        ("C2_Dyn_degrade", "dyn_degrade"),
        ("C3_Dyn_blackhole", "dyn_blackhole"),
    ]:
        for var_name, extra_flags in param_variants:
            for s in range(13, 18):
                add_job("Exp8_Sensitivity_Scale", tag, sc, s, "prb_tag", perm128[s],
                        variant=var_name, cc="nscc", ooo=64, extra=extra_flags)
    for s in range(13, 18):
        for pol in CORE6:
            # 400G: true 1-BDP = 624,768 B (~156 pkts); tight MPR = B = 128 (~0.82 BDP), init=32, max=256
            add_job("Exp8_Sensitivity_Scale", "D1_400G_cap25_NSCC", "cap25_p25", s, pol,
                    perm128_8mb[s], nodes=128, link_gbps=400, bdp=0,
                    cc="nscc", cc_init_cwnd=32, cc_max_cwnd=256, ooo=128,
                    queue_pkts=400, tor_down_q=2000, ecn_pkts=30, min_rto=200, end_us=30000)
            # High-RTT (8 us/hop, ~98 us base RTT): true 1-BDP = 1,224,768 B (~306 pkts); MPR = B = 256 (~0.84 BDP), init=32, max=320
            add_job("Exp8_Sensitivity_Scale", "D2_HighRTT_cap25_NSCC", "cap25_p25", s, pol,
                    perm128_8mb[s], nodes=128, link_gbps=100, hop_latency_us=8.0, bdp=0,
                    cc="nscc", cc_init_cwnd=32, cc_max_cwnd=320, ooo=256,
                    queue_pkts=600, tor_down_q=2000, ecn_pkts=60,
                    min_rto=800, rto_cap=8000, end_us=100000)
            # 432-host k=12 Fat-Tree: true 1-BDP = 174,768 B (~44 pkts), MPR = B = 64
            add_job("Exp8_Sensitivity_Scale", "D3_Scale432_cap25_NSCC", "cap25_p25", s, pol,
                    perm432[s], nodes=432, link_gbps=100, bdp=0,
                    cc="nscc", cc_init_cwnd=16, cc_max_cwnd=64, ooo=64,
                    queue_pkts=200, tor_down_q=1000, ecn_pkts=15, min_rto=200, end_us=40000)

    return jobs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", type=Path,
                    default=Path(__file__).resolve().parent.parent / "ns-3.46.1/build/scratch/ns3.46.1-prb-mrc-sim-optimized")
    ap.add_argument("--out-dir", type=Path, default=Path(__file__).resolve().parent.parent / "runs/PRB_ns3_audited")
    ap.add_argument("--htsim-csv", type=Path,
                    default=Path("ecps_project/prb_v7/results/PRB_v9_mrc_unified/v9_mrc_summary.csv"))
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=240)
    ap.add_argument("--save-full-stdout", action="store_true",
                    help="Save full per-flow stdout in every task audit log (otherwise saved on anomalies + summary lines always)")
    ap.add_argument("--dry-run", action="store_true",
                    help="Generate matrices and print suite job counts + sample commands without executing simulations")
    args = ap.parse_args()

    binary = args.binary.resolve()
    if not binary.exists():
        raise FileNotFoundError(binary)

    out_dir = args.out_dir.resolve()
    mat_dir = out_dir / "_matrices"
    log_dir = out_dir / "_logs"
    mat_dir.mkdir(parents=True, exist_ok=True)
    meta_lookup = {}

    jobs = build_jobs(mat_dir, meta_lookup)

    if args.dry_run:
        by_exp = defaultdict(int)
        for j in jobs:
            by_exp[j["exp"]] += 1
        print(f"DRY RUN: {len(jobs)} total NS-3 jobs configured -> {out_dir}")
        for k, v in sorted(by_exp.items()):
            print(f"  {k:28s}: {v:4d} runs")
        for sample_tag in ("E1_M2_B064_nscc", "E2_M2_B064_fixed44_1bdp", "E3_Clustered_blackhole_B064_nscc",
                           "W4b_AI_Collective_Barrier_M2_B064", "D1_400G_cap25_NSCC", "D2_HighRTT_cap25_NSCC"):
            j = next(x for x in jobs if x["tag"] == sample_tag and x["policy"] == "prb_tag")
            print(f"\nSample [{sample_tag}]:\n  " + " ".join(shlex.quote(c) for c in build_cmd(binary, j)))
        return

    log_dir.mkdir(parents=True, exist_ok=True)
    print(f"Launching {len(jobs)} audited NS-3.46.1 OCP-MRC simulations across {args.workers} workers -> {out_dir}", flush=True)
    rows = []
    done = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(run_job, binary, j, meta_lookup, log_dir, args.timeout, args.save_full_stdout) for j in jobs]
        for f in as_completed(futs):
            r = f.result()
            rows.append(r)
            done += 1
            if done % 200 == 0 or done == len(jobs):
                print(f"  [{done}/{len(jobs)}] {r['exp']} {r['tag']} ({r['variant']}) s={r['seed']} {r['policy']} "
                      f"rc={r['exit_code']} comp={r['completed']}/{r['expected']} "
                      f"p99={fmt(r['fct_p99_us'],1)} fgp={fmt(r['mean_flow_goodput_gbps'],2)} "
                      f"agg={fmt(r['per_host_agg_goodput_gbps'],2)} "
                      f"dupA={r['dup_acks']} drops={r['ooo_buf_drops']} "
                      f"cerr={r['conservation_error_max']} e2e={r['e2e_delivery_error_max']}", flush=True)

    rows.sort(key=lambda r: (r["exp"], r["tag"], r["variant"], r["policy"], r["seed"]))
    fields = sorted({k for r in rows for k in r.keys()})
    with (out_dir / "ns3_summary.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)

    write_reports(rows, out_dir, args.htsim_csv)
    failures = sum(r["exit_code"] != 0 for r in rows)
    incomplete = sum(r["completed"] < r["expected"] for r in rows)
    audit_passed_tot = sum(1 for r in rows if is_valid_row(r))
    audit_failed_tot = len(rows) - audit_passed_tot
    max_cerr = max((r["conservation_error_max"] for r in rows), default=0)
    max_e2e_err = max((r["e2e_delivery_error_max"] for r in rows), default=0)
    mrc_rows = [r for r in rows if r["mrc_mode"] == "mrc"]
    mrc_audit_passed = sum(1 for r in mrc_rows if is_valid_row(r))
    max_mrc_drops = max((r["ooo_buf_drops"] for r in mrc_rows), default=0)
    summary = {
        "simulator": "ns-3.46.1 (contrib/prb-mrc, optimized, adapted baseline implementations)",
        "total_runs": len(rows),
        "total_audit_passed_runs": audit_passed_tot,
        "total_audit_failed_runs": audit_failed_tot,
        "mrc_configured_runs": len(mrc_rows),
        "mrc_audit_passed_runs": mrc_audit_passed,
        "legacy_ndp_ablation_runs": len(rows) - len(mrc_rows),
        "failures": failures,
        "incomplete_runs": incomplete,
        "max_selector_conservation_error_bytes": max_cerr,
        "max_e2e_delivery_error_bytes": max_e2e_err,
        "max_mrc_out_of_window_drops": max_mrc_drops,
        "total_dup_acks": sum(r["dup_acks"] for r in rows),
        "total_dup_nacks": sum(r["dup_nacks"] for r in rows),
        "total_dup_data_pkts": sum(r["dup_data_pkts"] for r in rows),
        "total_queue_drops": sum(r["queue_drops"] for r in rows),
        "total_blackhole_data_drops": sum(r["bh_data_drops"] for r in rows),
        "total_blackhole_ctrl_drops": sum(r["bh_ctrl_drops"] for r in rows),
        "finished_utc": datetime.now(timezone.utc).isoformat(),
    }
    (out_dir / "ns3_audit.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"\nDONE: {len(rows)} NS-3 runs (audit_passed={audit_passed_tot}/{len(rows)}, MRC_passed={mrc_audit_passed}/{len(mrc_rows)}), "
          f"failures={failures}, incomplete={incomplete}, cerr={max_cerr} B, e2e_err={max_e2e_err} B, max_mrc_drops={max_mrc_drops}", flush=True)
    print(f"Report: {out_dir / 'ns3_mrc_analysis.md'}", flush=True)
    print(f"Comparison: {out_dir / 'ns3_vs_htsim_comparison.md'}", flush=True)


if __name__ == "__main__":
    main()
