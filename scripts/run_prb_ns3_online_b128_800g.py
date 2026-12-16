#!/usr/bin/env python3
"""NS-3.46.1 Full-Online PRB-Tag + Standard OCP-MRC B=128 + 400G/800G Audited Suite.

Executes:
  - Block A: New true cold-start full-online `prb_tag` (6-bit portId + 2-bit rateCode decoded online)
    across all 44 existing audited regimes + sensitivity + ablation triplets
    (`prb_tag` vs `prb_tag_online` [ID-only] vs `prb_tag_preloaded` [warm-start]).
  - Block B: OCP MRC 1.0 compliant B=128 (Table 6-1 128-packet MPR unit) full multi-scheme suite
    across CC modes, dynamic faults, Agg-Core/downstream, AI workloads (incl. 10-seed W4b barrier),
    2-tier Leaf-Spine, and 432-host k=12 Fat-Tree.
  - Block C: High-speed 400 Gbps (B=128/256 + runtime degrade) and 800 Gbps
    (B=128/256/512 + runtime degrade + Agg-Core bottleneck) suites.

Reuses all 10 unchanged baselines from PRB_ns3_audited/ns3_summary.csv for Block A cross-ranking
while enforcing the exact same hard audit gate (0 B conservation err, 0 B e2e delivery err,
0 MRC out-of-window drops, 100% flow completion, W4b 4/4 barrier phases).
"""

import argparse
import csv
import json
import math
import statistics
import sys
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime, timezone
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(SCRIPT_DIR))
import run_prb_ns3_full_suite as base  # noqa: E402

CORE6 = ["prb_tag", "wcmp_phys", "reps_official", "rondo", "laps_joint", "rr_fixed"]
CORE7 = ["prb_tag", "wcmp_phys", "reps_official", "rondo", "laps_joint", "conweave", "dfs_int"]
CORE8_HS = ["prb_tag", "prb_tag_preloaded", "prb_tag_online", "wcmp_phys", "reps_official", "rondo", "laps_joint", "rr_fixed"]


def build_jobs(mat_dir: Path, meta_lookup: dict):
    # Pre-generate all traffic matrices identically to run_prb_ns3_full_suite.py
    perm128 = {}
    incast128 = {}
    for s in range(13, 23):
        p = mat_dir / f"perm128_3584kb_s{s}.cm"
        n, m = base.make_perm_matrix(p, 128, s, base.PERM_FLOW_BYTES)
        perm128[s] = (str(p), n); meta_lookup[str(p)] = m

        p2 = mat_dir / f"incast128_8to1_s{s}.cm"
        n2, m2 = base.make_incast_8to1(p2, s)
        incast128[s] = (str(p2), n2); meta_lookup[str(p2)] = m2

    mixed1024 = {}
    perm128_8mb = {}
    perm128_16mb = {}
    perm432 = {}
    for s in range(13, 18):
        pm = mat_dir / f"mixed1024_poisson_s{s}.cm"
        nm, mm = base.make_mixed_poisson_1024(pm, s)
        mixed1024[s] = (str(pm), nm); meta_lookup[str(pm)] = mm

        p8 = mat_dir / f"perm128_8mb_s{s}.cm"
        n8, m8 = base.make_perm_matrix(p8, 128, s, 8_000_000)
        perm128_8mb[s] = (str(p8), n8); meta_lookup[str(p8)] = m8

        p16 = mat_dir / f"perm128_16mb_s{s}.cm"
        n16, m16 = base.make_perm_matrix(p16, 128, s, 16_000_000)
        perm128_16mb[s] = (str(p16), n16); meta_lookup[str(p16)] = m16

        p432 = mat_dir / f"perm432_3584kb_s{s}.cm"
        n432, m432 = base.make_perm_matrix(p432, 432, s, base.PERM_FLOW_BYTES)
        perm432[s] = (str(p432), n432); meta_lookup[str(p432)] = m432

    jobs = []
    seen = set()

    def add_job(exp, tag, sc, seed, pol, mat_pair=None, variant="default",
                workload="matrix", expected_override=None,
                nodes=128, tiers=3, link_gbps=100, hop_latency_us=1.0, bdp=0,
                cc="nscc", cwnd=50, cc_init_cwnd=16, cc_max_cwnd=64, ooo=64,
                queue_pkts=200, tor_down_q=1000, ecn_pkts=15,
                min_rto=200, rto_cap=2000, end_us=30000, mrc_mpr=True,
                blackhole_mode="full", fault_placement="stratified", fault_jitter=True,
                coll_group_size=16, coll_a2a_bytes=128000, coll_ring_bytes=64000,
                extra=None):
        key = (tag, variant, pol, seed)
        if key in seen:
            return
        seen.add(key)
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

    # =========================================================================
    # BLOCK A: Full-Online `prb_tag` on ALL 44 existing PRB_ns3_audited regimes
    #          + clean ablation triplet (`prb_tag`, `prb_tag_preloaded`, `prb_tag_online`)
    # =========================================================================
    full_suite_jobs = base.build_jobs(mat_dir, meta_lookup)
    for j in full_suite_jobs:
        if j["policy"] == "prb_tag":
            key = (j["tag"], j["variant"], j["policy"], j["seed"])
            if key not in seen:
                seen.add(key)
                jobs.append(dict(j))

    # Ablation triplet (prb_tag vs prb_tag_preloaded vs prb_tag_online [ID-only]) on key 100G regimes
    abl_targets_100g = [
        ("ExpA_OnlineAbl", "E1_M2_B064_nscc", "cap25_p25", "nscc", 50, 64, range(13, 23)),
        ("ExpA_OnlineAbl", "E1_M2_B128_nscc", "cap25_p25", "nscc", 50, 128, range(13, 23)),
        ("ExpA_OnlineAbl", "E1_M2_B256_nscc", "cap25_p25", "nscc", 50, 256, range(13, 23)),
        ("ExpA_OnlineAbl", "E1_SrcM2_B064_fixed50", "src_tor_cap25_p25", "fixed", 50, 64, range(13, 23)),
        ("ExpA_OnlineAbl", "E1_SrcM2_B128_fixed50", "src_tor_cap25_p25", "fixed", 50, 128, range(13, 23)),
        ("ExpA_OnlineAbl", "E6_BidirM2_B064_fixed50_MRC", "cap25_p25", "fixed", 50, 64, range(13, 23)),
        ("ExpA_OnlineAbl", "E3_S5_degrade_B064_nscc", "dyn_degrade", "nscc", 50, 64, range(13, 23)),
        ("ExpA_OnlineAbl", "E3_S6_blackhole_B064_nscc", "dyn_blackhole", "nscc", 50, 64, range(13, 23)),
        ("ExpA_OnlineAbl", "E3_PropH_B064_nscc", "prop_hetero", "nscc", 50, 64, range(13, 23)),
        ("ExpA_OnlineAbl", "E4_Agg_cap25_B064_nscc", "agg_cap25_p25", "nscc", 50, 64, range(13, 23)),
    ]
    for exp_n, tag, sc, cc, cw, ooo, seeds in abl_targets_100g:
        for s in seeds:
            for pol in ("prb_tag_preloaded", "prb_tag_online"):
                add_job(exp_n, tag, sc, s, pol, perm128[s], cc=cc, cwnd=cw, ooo=ooo)

    # =========================================================================
    # BLOCK B: Standard OCP MRC 1.0 B=128 Core Main Suite (128-packet MPR unit!)
    # =========================================================================
    # B1. Exp2 CC matrix at B=128 (M2 1/4 bidirectional 25G)
    for cc_tag, cc_mode, cw in [("swift", "swift", 50), ("dcqcn", "dcqcn", 50), ("fixed44_1bdp", "fixed", 44)]:
        for s in range(13, 23):
            for pol in CORE7:
                add_job("ExpB_MRC128_CC", f"E2_M2_B128_{cc_tag}", "cap25_p25", s, pol, perm128[s], cc=cc_mode, cwnd=cw, ooo=128)

    # B2. Exp3 First-hop dynamic faults, blackhole, prop skew, clustered at B=128
    for tag, sc, fp in [
        ("E3_S5_degrade_B128_nscc", "dyn_degrade", "stratified"),
        ("E3_S6_blackhole_B128_nscc", "dyn_blackhole", "stratified"),
        ("E3_PropH_B128_nscc", "prop_hetero", "stratified"),
        ("E3_Clustered_cap25_B128_nscc", "cap25_p25", "clustered"),
    ]:
        pols = CORE7 + (["prb_tag_preloaded", "prb_tag_online"] if tag == "E3_S5_degrade_B128_nscc" else [])
        for s in range(13, 23):
            for pol in pols:
                add_job("ExpB_MRC128_Faults", tag, sc, s, pol, perm128[s], cc="nscc", ooo=128, fault_placement=fp)

    # B3. Exp4 Upper-tier Agg-Core & Downstream at B=128
    for tag, sc in [
        ("E4_Agg_cap25_B128_nscc", "agg_cap25_p25"),
        ("E4_Agg_dyn_degrade_B128_nscc", "agg_dyn_degrade"),
        ("E4_Agg_dyn_blackhole_B128_nscc", "agg_dyn_blackhole"),
        ("E4_Agg_prop_hetero_B128_nscc", "agg_prop_hetero"),
        ("E4_DstDown_cap25_B128_nscc", "dst_down_cap25_p25"),
    ]:
        for s in range(13, 23):
            for pol in CORE7:
                add_job("ExpB_MRC128_AggCore", tag, sc, s, pol, perm128[s], cc="nscc", ooo=128)

    # B4. Exp5 AI workloads at B=128 — W4b expanded to 10 SEEDS (13..22) to resolve 5-seed CI vs WCMP!
    for s in range(13, 18):
        for pol in CORE7 + ["prb_tag_preloaded", "prb_tag_online"]:
            add_job("ExpB_MRC128_AI", "W4a_Scale1024_Mixed_Poisson_M2_B128", "cap25_p25", s, pol,
                    mixed1024[s], cc="nscc", ooo=128, end_us=45000)
    for s in range(13, 23):
        for pol in CORE7 + ["prb_tag_preloaded", "prb_tag_online"]:
            add_job("ExpB_MRC128_AI", "W4b_AI_Collective_Barrier_M2_B128", "cap25_p25", s, pol,
                    mat_pair=None, workload="ai_collective_barrier", expected_override=11520,
                    cc="nscc", ooo=128, end_us=60000,
                    coll_group_size=16, coll_a2a_bytes=128000, coll_ring_bytes=64000)
        for pol in CORE7:
            add_job("ExpB_MRC128_AI", "W4c_Incast_8to1_M2_B128_nscc", "cap25_p25", s, pol,
                    incast128[s], cc="nscc", ooo=128, end_us=35000)

    # B5. Exp6 2-Tier Leaf-Spine & Symmetric Sanity at B=128
    for s in range(13, 23):
        for pol in CORE7:
            add_job("ExpB_MRC128_Topo", "E5_T3_cap25_2tier_B128", "cap25_p25", s, pol, perm128[s], cc="nscc", ooo=128, tiers=2)
            add_job("ExpB_MRC128_Topo", "E7_D1_sym_B128_nscc", "symmetric", s, pol, perm128[s], cc="nscc", ooo=128)

    # B6. 432-host k=12 Fat-Tree at B=128
    for s in range(13, 18):
        for pol in CORE6 + ["prb_tag_preloaded"]:
            add_job("ExpB_MRC128_Scale", "D3_Scale432_cap25_B128_NSCC", "cap25_p25", s, pol,
                    perm432[s], nodes=432, link_gbps=100, bdp=0,
                    cc="nscc", cc_init_cwnd=16, cc_max_cwnd=64, ooo=128,
                    queue_pkts=200, tor_down_q=1000, ecn_pkts=15, min_rto=200, end_us=40000)

    # =========================================================================
    # BLOCK C: High-Speed 400 Gbps & 800 Gbps Ports (B=128 / B=256 / B=512)
    # =========================================================================
    for s in range(13, 18):
        for pol in CORE8_HS:
            # 400 Gbps (true 1-BDP = 625 KB ~ 156 pkts, 8 MB flows)
            add_job("ExpC_400G", "D1_400G_cap25_B128_NSCC", "cap25_p25", s, pol,
                    perm128_8mb[s], nodes=128, link_gbps=400, bdp=0,
                    cc="nscc", cc_init_cwnd=32, cc_max_cwnd=256, ooo=128,
                    queue_pkts=400, tor_down_q=2000, ecn_pkts=30, min_rto=200, end_us=30000)
            add_job("ExpC_400G", "D1_400G_cap25_B256_NSCC", "cap25_p25", s, pol,
                    perm128_8mb[s], nodes=128, link_gbps=400, bdp=0,
                    cc="nscc", cc_init_cwnd=32, cc_max_cwnd=256, ooo=256,
                    queue_pkts=400, tor_down_q=2000, ecn_pkts=30, min_rto=200, end_us=30000)
            add_job("ExpC_400G", "D1_400G_dyn_degrade_B128_NSCC", "dyn_degrade", s, pol,
                    perm128_8mb[s], nodes=128, link_gbps=400, bdp=0,
                    cc="nscc", cc_init_cwnd=32, cc_max_cwnd=256, ooo=128,
                    queue_pkts=400, tor_down_q=2000, ecn_pkts=30, min_rto=200, end_us=30000)

            # 800 Gbps (true 1-BDP = 1,225 KB ~ 306 pkts, 16 MB flows)
            add_job("ExpC_800G", "D4_800G_cap25_B128_NSCC", "cap25_p25", s, pol,
                    perm128_16mb[s], nodes=128, link_gbps=800, bdp=0,
                    cc="nscc", cc_init_cwnd=64, cc_max_cwnd=512, ooo=128,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, min_rto=200, end_us=30000)
            add_job("ExpC_800G", "D4_800G_cap25_B256_NSCC", "cap25_p25", s, pol,
                    perm128_16mb[s], nodes=128, link_gbps=800, bdp=0,
                    cc="nscc", cc_init_cwnd=64, cc_max_cwnd=512, ooo=256,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, min_rto=200, end_us=30000)
            add_job("ExpC_800G", "D4_800G_cap25_B512_NSCC", "cap25_p25", s, pol,
                    perm128_16mb[s], nodes=128, link_gbps=800, bdp=0,
                    cc="nscc", cc_init_cwnd=64, cc_max_cwnd=512, ooo=512,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, min_rto=200, end_us=30000)
            add_job("ExpC_800G", "D4_800G_dyn_degrade_B256_NSCC", "dyn_degrade", s, pol,
                    perm128_16mb[s], nodes=128, link_gbps=800, bdp=0,
                    cc="nscc", cc_init_cwnd=64, cc_max_cwnd=512, ooo=256,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, min_rto=200, end_us=30000)
            add_job("ExpC_800G", "D4_800G_agg_cap25_B256_NSCC", "agg_cap25_p25", s, pol,
                    perm128_16mb[s], nodes=128, link_gbps=800, bdp=0,
                    cc="nscc", cc_init_cwnd=64, cc_max_cwnd=512, ooo=256,
                    queue_pkts=600, tor_down_q=3000, ecn_pkts=60, min_rto=200, end_us=30000)

    return jobs


def write_summary_report(new_rows, old_csv: Path, out_dir: Path):
    valid_new = [r for r in new_rows if base.is_valid_row(r)]
    mrc_new = [r for r in new_rows if r["mrc_mode"] == "mrc"]
    mrc_passed = [r for r in mrc_new if base.is_valid_row(r)]

    # Load unchanged baselines from PRB_ns3_audited for full 44-regime cross-comparison
    merged = list(valid_new)
    new_keys = {(r["tag"], r["variant"], r["policy"], int(r["seed"])) for r in valid_new}
    if old_csv and old_csv.exists():
        with old_csv.open("r", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                if row.get("audit_passed") not in ("True", "true", "1"):
                    continue
                if row["policy"] == "prb_tag":
                    continue  # Replaced by new true cold-start full-online prb_tag!
                k = (row["tag"], row.get("variant", "default"), row["policy"], int(row["seed"]))
                if k not in new_keys:
                    # Cast numeric fields used below
                    r = dict(row)
                    r["seed"] = int(row["seed"])
                    for nf in ("fct_p50_us", "fct_p99_us", "mean_flow_goodput_gbps",
                               "per_host_agg_goodput_gbps", "mpr_stall_pct", "cct_sum_us",
                               "cct_r1_a2a_us", "cct_r2_ring_us", "cct_r3_a2a_us", "cct_r4_ring_us"):
                        r[nf] = float(row[nf]) if row.get(nf) not in (None, "") else None
                    for inf in ("ooo_buf_drops", "rtx_packets", "dup_acks"):
                        r[inf] = int(float(row[inf])) if row.get(inf) not in (None, "") else 0
                    merged.append(r)

    by_tp = defaultdict(list)
    for r in merged:
        if r.get("variant", "default") == "default":
            by_tp[(r["tag"], r["policy"])].append(r)

    def m_str(tag, pol, col="fct_p99_us", d=1):
        rs = [r[col] for r in by_tp.get((tag, pol), []) if r.get(col) is not None]
        return base.fmt(statistics.mean(rs), d) if rs else "—"

    def paired_diff_ci(tag, p_main, p_base, col="fct_p99_us"):
        a = {r["seed"]: r[col] for r in by_tp.get((tag, p_main), []) if r.get(col) is not None}
        b = {r["seed"]: r[col] for r in by_tp.get((tag, p_base), []) if r.get(col) is not None}
        common = sorted(set(a) & set(b))
        if len(common) < 2:
            return "—"
        diffs = [b[s] - a[s] for s in common]
        m, lo, hi = base.mean_ci95(diffs)
        return f"{m:+.1f} [{lo:+.1f}, {hi:+.1f}] (n={len(common)})"

    lines = [
        "# NS-3.46.1 Full-Online PRB-Tag + Standard B=128 + 400G/800G Report",
        "",
        f"- Generated (UTC): {datetime.now(timezone.utc).isoformat()}",
        f"- New runs executed: **{len(new_rows)}** (Audit-passed: **{len(valid_new)}/{len(new_rows)}**, "
        f"MRC audit-passed: **{len(mrc_passed)}/{len(mrc_new)}**)",
        f"- Max selector conservation err: **{max((r['conservation_error_max'] for r in new_rows), default=0)} B**, "
        f"Max E2E delivery err: **{max((r['e2e_delivery_error_max'] for r in new_rows), default=0)} B**, "
        f"Max MRC drops: **{max((r['ooo_buf_drops'] for r in mrc_new), default=0)}**, "
        f"Total queue drops: **{sum(r['queue_drops'] for r in new_rows)}**",
        "",
        "## 1. Cold-Start Full-Online PRB-Tag vs. ID-Only vs. Preloaded Ablation (p99 FCT µs)",
        "",
        "| Regime | Full-Online `prb_tag` (6b ID + 2b Rate) | Online `ID-Only` (6b ID) | `Preloaded` (Warm-Start) | WCMP | REPS | Rondo | LAPS | 2b Rate Gain (ID-only − Full) | Cold-Start Cost (Full − Preload) |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    abl_tags = [
        "E1_M2_B064_nscc", "E1_M2_B128_nscc", "E1_M2_B256_nscc",
        "E1_SrcM2_B064_fixed50", "E1_SrcM2_B128_fixed50", "E6_BidirM2_B064_fixed50_MRC",
        "E3_S5_degrade_B064_nscc", "E3_S5_degrade_B128_nscc",
        "E3_S6_blackhole_B064_nscc", "E3_PropH_B064_nscc", "E4_Agg_cap25_B064_nscc",
        "W4a_Scale1024_Mixed_Poisson_M2_B128", "W4b_AI_Collective_Barrier_M2_B128",
        "D1_400G_cap25_B128_NSCC", "D1_400G_cap25_B256_NSCC", "D1_400G_dyn_degrade_B128_NSCC",
        "D4_800G_cap25_B128_NSCC", "D4_800G_cap25_B256_NSCC", "D4_800G_cap25_B512_NSCC",
        "D4_800G_dyn_degrade_B256_NSCC", "D4_800G_agg_cap25_B256_NSCC",
    ]
    for t in abl_tags:
        col = "cct_sum_us" if "W4b_" in t else "fct_p99_us"
        lines.append(
            f"| {t} | **{m_str(t,'prb_tag',col)}** | {m_str(t,'prb_tag_online',col)} | "
            f"{m_str(t,'prb_tag_preloaded',col)} | {m_str(t,'wcmp_phys',col)} | "
            f"{m_str(t,'reps_official',col)} | {m_str(t,'rondo',col)} | {m_str(t,'laps_joint',col)} | "
            f"{paired_diff_ci(t,'prb_tag','prb_tag_online',col)} | "
            f"{paired_diff_ci(t,'prb_tag_preloaded','prb_tag',col)} |"
        )

    lines += [
        "",
        "## 2. Standard OCP MRC 1.0 `B = 128` Main Multi-Scheme Suite (p99 FCT µs, MPR = 128 pkts)",
        "",
        "| Regime (B=128) | **PRB-Tag (Online)** | WCMP | REPS | Rondo | LAPS | ConWeave | DFS | PRB Stall% | PRB Rank |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    b128_tags = [
        "E1_M2_B128_nscc", "E1_D2_B128_nscc", "E1_SrcM2_B128_fixed50", "E1_SrcD2_B128_fixed50",
        "E2_M2_B128_dcqcn", "E2_M2_B128_swift", "E2_M2_B128_fixed44_1bdp",
        "E3_S5_degrade_B128_nscc", "E3_S6_blackhole_B128_nscc", "E3_PropH_B128_nscc", "E3_Clustered_cap25_B128_nscc",
        "E4_Agg_cap25_B128_nscc", "E4_Agg_dyn_degrade_B128_nscc", "E4_Agg_dyn_blackhole_B128_nscc",
        "E4_Agg_prop_hetero_B128_nscc", "E4_DstDown_cap25_B128_nscc",
        "W4a_Scale1024_Mixed_Poisson_M2_B128", "W4c_Incast_8to1_M2_B128_nscc",
        "E5_T3_cap25_2tier_B128", "E7_D1_sym_B128_nscc", "D3_Scale432_cap25_B128_NSCC",
    ]
    for t in b128_tags:
        cand = [p for p in base.CORE11 if by_tp.get((t, p))]
        ord_p = sorted(cand, key=lambda p: statistics.mean(r["fct_p99_us"] for r in by_tp[(t, p)]))
        rk = f"#{ord_p.index('prb_tag')+1}/{len(ord_p)}" if "prb_tag" in ord_p else "—"
        lines.append(
            f"| {t} | **{m_str(t,'prb_tag')}** | {m_str(t,'wcmp_phys')} | {m_str(t,'reps_official')} | "
            f"{m_str(t,'rondo')} | {m_str(t,'laps_joint')} | {m_str(t,'conweave')} | {m_str(t,'dfs_int')} | "
            f"{m_str(t,'prb_tag','mpr_stall_pct',2)}% | {rk} |"
        )

    # W4b 10-seed B=128 Barrier CCT Table
    wtag = "W4b_AI_Collective_Barrier_M2_B128"
    wpols = [p for p in CORE7 + ["prb_tag_preloaded", "prb_tag_online"] if by_tp.get((wtag, p))]
    if wpols:
        lines += [
            "",
            "## 3. W4b 10-Seed Synchronous Barrier CCT at Standard `B = 128` (8×16-GPU, 4 Phases)",
            "",
            "| Scheme | P1 A2A (µs) | P2 Ring-30 (µs) | P3 A2A (µs) | P4 Ring-30 (µs) | 4-Phase Sum (95% CI, n=10) | Paired Δ vs PRB-Tag (95% CI) |",
            "|---|---:|---:|---:|---:|---:|---:|",
        ]
        for pol in sorted(wpols, key=lambda p: statistics.mean(r["cct_sum_us"] for r in by_tp[(wtag, p)])):
            rs = by_tp[(wtag, pol)]
            pl = f"**{pol}**" if pol == "prb_tag" else pol
            sum_ci = base.fmt_ci([r["cct_sum_us"] for r in rs], 1)
            pd = "0.0 (ref)" if pol == "prb_tag" else paired_diff_ci(wtag, "prb_tag", pol, "cct_sum_us")
            lines.append(
                f"| {pl} | {m_str(wtag,pol,'cct_r1_a2a_us')} | {m_str(wtag,pol,'cct_r2_ring_us')} | "
                f"{m_str(wtag,pol,'cct_r3_a2a_us')} | {m_str(wtag,pol,'cct_r4_ring_us')} | {sum_ci} | {pd} |"
            )

    # 400G and 800G High-Speed Table
    lines += [
        "",
        "## 4. High-Speed 400 Gbps & 800 Gbps Scaling Suite (True Physical 1-BDP, Standard 128-Unit MPR)",
        "",
        "| High-Speed Regime | **PRB-Tag (Online)** | Preloaded | ID-Only | WCMP | REPS | Rondo | LAPS | RR | PRB Agg GP (Gbps) | PRB Stall% |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    hs_tags = [
        "D1_400G_cap25_B128_NSCC", "D1_400G_cap25_B256_NSCC", "D1_400G_dyn_degrade_B128_NSCC",
        "D4_800G_cap25_B128_NSCC", "D4_800G_cap25_B256_NSCC", "D4_800G_cap25_B512_NSCC",
        "D4_800G_dyn_degrade_B256_NSCC", "D4_800G_agg_cap25_B256_NSCC",
    ]
    for t in hs_tags:
        lines.append(
            f"| {t} | **{m_str(t,'prb_tag')}** | {m_str(t,'prb_tag_preloaded')} | {m_str(t,'prb_tag_online')} | "
            f"{m_str(t,'wcmp_phys')} | {m_str(t,'reps_official')} | {m_str(t,'rondo')} | "
            f"{m_str(t,'laps_joint')} | {m_str(t,'rr_fixed')} | {m_str(t,'prb_tag','per_host_agg_goodput_gbps',1)} | "
            f"{m_str(t,'prb_tag','mpr_stall_pct',2)}% |"
        )

    lines.append("")
    (out_dir / "ns3_online_v2_report.md").write_text("\n".join(lines), encoding="utf-8")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", type=Path,
                    default=Path(__file__).resolve().parent.parent / "ns-3.46.1/build/scratch/ns3.46.1-prb-mrc-sim-optimized")
    ap.add_argument("--out-dir", type=Path, default=Path(__file__).resolve().parent.parent / "runs/PRB_ns3_online_v2")
    ap.add_argument("--old-csv", type=Path, default=Path(__file__).resolve().parent.parent / "results/PRB_ns3_audited/ns3_summary.csv")
    ap.add_argument("--workers", type=int, default=14)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    binary = args.binary.resolve()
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
        print(f"DRY RUN: {len(jobs)} total jobs -> {out_dir}")
        for k, v in sorted(by_exp.items()):
            print(f"  {k:28s}: {v:4d} runs")
        return

    log_dir.mkdir(parents=True, exist_ok=True)
    print(f"Launching {len(jobs)} audited NS-3.46.1 simulations (Full-Online PRB-Tag + B=128 + 400G/800G) across {args.workers} workers -> {out_dir}", flush=True)
    rows = []
    done = 0
    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(base.run_job, binary, j, meta_lookup, log_dir, args.timeout, False) for j in jobs]
        for f in as_completed(futs):
            r = f.result()
            rows.append(r)
            done += 1
            if done % 150 == 0 or done == len(jobs):
                print(f"  [{done}/{len(jobs)}] {r['exp']} {r['tag']} ({r['variant']}) s={r['seed']} {r['policy']} "
                      f"rc={r['exit_code']} comp={r['completed']}/{r['expected']} "
                      f"p99={base.fmt(r['fct_p99_us'],1)} drops={r['ooo_buf_drops']} "
                      f"cerr={r['conservation_error_max']} e2e={r['e2e_delivery_error_max']}", flush=True)

    rows.sort(key=lambda r: (r["exp"], r["tag"], r["variant"], r["policy"], r["seed"]))
    fields = sorted({k for r in rows for k in r.keys()})
    with (out_dir / "ns3_online_v2_summary.csv").open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        w.writerows(rows)

    write_summary_report(rows, args.old_csv.resolve() if args.old_csv else None, out_dir)
    failures = sum(r["exit_code"] != 0 for r in rows)
    incomplete = sum(r["completed"] < r["expected"] for r in rows)
    audit_passed_tot = sum(1 for r in rows if base.is_valid_row(r))
    mrc_rows = [r for r in rows if r["mrc_mode"] == "mrc"]
    mrc_audit_passed = sum(1 for r in mrc_rows if base.is_valid_row(r))
    summary = {
        "simulator": "ns-3.46.1 (Full-Online PRB-Tag + B=128 + 400G/800G)",
        "total_runs": len(rows),
        "total_audit_passed_runs": audit_passed_tot,
        "total_audit_failed_runs": len(rows) - audit_passed_tot,
        "mrc_configured_runs": len(mrc_rows),
        "mrc_audit_passed_runs": mrc_audit_passed,
        "failures": failures,
        "incomplete_runs": incomplete,
        "max_selector_conservation_error_bytes": max((r["conservation_error_max"] for r in rows), default=0),
        "max_e2e_delivery_error_bytes": max((r["e2e_delivery_error_max"] for r in rows), default=0),
        "max_mrc_out_of_window_drops": max((r["ooo_buf_drops"] for r in mrc_rows), default=0),
        "total_queue_drops": sum(r["queue_drops"] for r in rows),
        "finished_utc": datetime.now(timezone.utc).isoformat(),
    }
    (out_dir / "ns3_online_v2_audit.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print(f"\nDONE: {len(rows)} NS-3 runs (audit_passed={audit_passed_tot}/{len(rows)}, "
          f"MRC_passed={mrc_audit_passed}/{len(mrc_rows)}), failures={failures}, "
          f"cerr={summary['max_selector_conservation_error_bytes']} B, "
          f"e2e_err={summary['max_e2e_delivery_error_bytes']} B, "
          f"max_mrc_drops={summary['max_mrc_out_of_window_drops']}", flush=True)
    print(f"Report: {out_dir / 'ns3_online_v2_report.md'}", flush=True)


if __name__ == "__main__":
    main()
