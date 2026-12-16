# Reproducibility & Artifact Guide

This document maps every evaluation table and figure in **PRB-Tag: Two-Level Packet Spraying with First-Hop Feedback for OCP MRC** to its exact archived per-seed data, traffic matrices, and runner command.

---

## 1. Primary vs. Auxiliary Cohorts

As described in Section 6.1 of the paper:

- **Primary single-binary cohort (`results/PRB_cn_journal/`, 1,380 runs, 1,380/1,380 audit passed)**:
  All primary comparison and ablation experiments were executed with a single locked optimized ns-3.46.1 binary (with unique-byte NSCC ACK crediting, unified `--rondoProbeQMax=4` across all Rondo modes, and `--prbUseTxSeq` tie-breaking).
  Runner: [`scripts/run_prb_cn_batches.py`](../scripts/run_prb_cn_batches.py)
  Manifest: [`config/prb_cn_schedule_20261214.csv`](../config/prb_cn_schedule_20261214.csv)

- **Auxiliary ns-3.46.1 cohorts (`results/PRB_ns3_*/`)**:
  Cover mixed Poisson traffic (`W4a`), silent blackhole cutovers (`Table 11`), single-event ECMP remapping (`B1`/`B2`), 64-bit coalesced SACK (`Table 14`), narrow-window $B=64$ sweeps, alternative topologies (`Leaf-Spine`, `432-host Fat-Tree`, `High-RTT`), CC compatibility (`DCQCN`, `Swift`), parameter sensitivity, and $O(1)$ fast-path state-access benchmarks.

All archived runs enforce the same hard audit gate:
- `exit_code == 0`
- `100%` flow completion (and `4/4` synchronous barrier phases for `W4b`)
- `conservation_error_max == 0 B` (exact Eq. (5) byte conservation)
- `e2e_delivery_error_max == 0 B`
- `ooo_buf_drops == 0` in MRC mode and `queue_drops == 0`

---

## 2. Paper Table & Figure Mapping

| Paper Artifact | Experiment Description | Archived Per-Seed Data (`results/`) | Reproducing Command |
|---|---|---|---|
| **Table 7, Fig. 5** | Two-level ablation (`Full`, `ID-Only`, `Tier1-Only`, `EV-Only`, `WCMP`) across `T1`–`T5` ($N=32$, 100G, $n=10$) | `PRB_cn_journal/summary_{A0,A1,SUPP}.csv` | `python3 scripts/run_prb_cn_batches.py --suite A0` (and `A1`, `SUPP`) |
| **Table 8, Fig. 6** | $N$-to-$M$ sweep ($M=4$, $N\in\{4,8,16,32,64\}$) on `T2` and `T3` ($n=10$) | `PRB_cn_journal/summary_{C,A0,A1}.csv` | `python3 scripts/run_prb_cn_batches.py --suite C` |
| **Table 9, Fig. 7** | 100 Gbps degradation (`Symmetric`, `T1`, `T4`, `T5`, `Rate drop`, `T3`) + slow-port queue & fast-port utilization ($n=10$) | `PRB_cn_journal/summary_{A0,A1,SUPP}.csv` (ConWeave/DFS in `PRB_ns3_audited/ns3_summary.csv`) | `python3 scripts/run_prb_cn_batches.py --suite SUPP` |
| **Table 10, Figs. 8–9** | `W4b` fixed-rate & rate-drop 4-phase collectives, `W4c` 8:1 incast ($n=10$); `W4a` mixed Poisson ($n=5$) | `W4b`/`W4c`: `PRB_cn_journal/summary_{B,SUPP}.csv`; `W4a`: `PRB_ns3_online_v2/ns3_online_v2_summary.csv` & `PRB_ns3_audited/ns3_summary.csv` | `python3 scripts/run_prb_cn_batches.py --suite B` (and `SUPP`) |
| **Table 11** | Silent blackholes (`A1`, `A2`, `A3`, `A5`): send-timestamp vs. ACK-arrival liveness ($n=10$) | `PRB_ns3_reviewer_checks/reviewer_checks_summary.csv` | `python3 scripts/run_prb_ns3_reviewer_checks.py --suites A` |
| **Table 12, Fig. 10** | ECMP remapping: `B1`/`B2` single remap; `B3` ($A\to B\to A$) & `B4` (4-flap) with `tx_seq` ablation ($n=10$) | `B3`/`B4`: `PRB_cn_journal/summary_S3_B3B4.csv`; `B1`/`B2`: `PRB_ns3_reviewer_checks/reviewer_checks_summary.csv` | `python3 scripts/run_prb_cn_batches.py --suite S3_B3B4` |
| **Table 13** | 400 Gbps ($B=256$) and 800 Gbps ($B=512$ and rate drop at $B=256$) bulk transfers & probe volume ($n=10$) | `PRB_cn_journal/summary_{B,SUPP}.csv` | `python3 scripts/run_prb_cn_batches.py --suite B` (and `SUPP`) |
| **Table 14** | 64-bit `SETH` coalesced SACK ($K\in\{1,2,4,8\}$) with/without `BTH.AR` (`C1`–`C3`, $n=10$) | `PRB_ns3_icdcs_revisions/icdcs_revisions_S1_S2_S3_S4_summary.csv` | `python3 scripts/run_prb_ns3_icdcs_revisions.py --suites S1` |
| **§7.5 (Fast path)** | `legacy` vs. `exact_o1` vs. `hw_o1` logical read count and FCT equivalence (135 runs) | `PRB_ns3_fastpath_o1/fastpath_o1_summary.csv` | `python3 scripts/run_prb_ns3_fastpath_o1_bench.py` |
| **§7.5 (Topologies, CC, sensitivity)** | Leaf-Spine, 432-host $k=12$ Fat-Tree, High-RTT, DCQCN/Swift, parameter sensitivity, $B=64$ | `PRB_ns3_online_v2/ns3_online_v2_summary.csv`, `PRB_ns3_audited/ns3_summary.csv`, `PRB_ns3_mechanisms_exp123/mechanisms_exp123_summary.csv` | `python3 scripts/run_prb_ns3_online_b128_800g.py`, `scripts/run_prb_ns3_mechanisms_exp123.py` |

---

## 3. Running Experiments

All scripts write new outputs under `runs/` by default so that the archived CSVs and audit reports under `results/` are never overwritten.

### Step 1: Build and verify the simulator
```bash
./scripts/setup_ns3.sh
```
This downloads the official `ns-3.46.1.tar.bz2` release (verified against SHA-256 `fd3255df035a52008638fb5d81f77685260fd607be107eaf8e5116bcf1fd2c03`), copies `prb-mrc/` into `ns-3.46.1/contrib/prb-mrc` and `scratch/*.cc` into `ns-3.46.1/scratch/`, compiles the optimized profile, and runs all **25 C++ white-box unit tests** and **6 Python audit-gate tests**.

If you already have `ns-3.46.1.tar.bz2` locally, pass it directly:
```bash
NS3_TARBALL=/path/to/ns-3.46.1.tar.bz2 ./scripts/setup_ns3.sh
```

### Step 2: Quick reproduction pilot (~4 seconds on an 8-core machine)
```bash
python3 scripts/run_prb_cn_batches.py --suite A0 --workers 8
```
This executes the 16-run `A0` pilot (`T2` and `T3` across `Full`, `ID-Only`, `Tier1-Only`, `EV-Only` for seeds 13–14) and writes `runs/PRB_cn_journal/summary_A0.csv`. On the same architecture and compiler, outputs match `results/PRB_cn_journal/summary_A0.csv` bit-for-bit.

### Step 3: Full primary cohort (1,380 runs)
```bash
for suite in A0 A1 S3_B3B4 C B SUPP; do
  python3 scripts/run_prb_cn_batches.py --suite "$suite" --workers 8
done
```

### Step 4: Inspecting raw per-run logs
To keep the repository lightweight and cleanly browsable on GitHub, raw stdout logs for the large suites are stored in compressed archives (`logs.tar.gz`) inside the corresponding `results/<suite>/` directory. To inspect them:
```bash
tar -xzf results/PRB_cn_journal/logs.tar.gz -C /tmp/prb_logs
```

---

## 4. Running a Single Simulation Directly

You can also invoke the ns-3 binary directly for custom scenarios or debugging:
```bash
./ns-3.46.1/build/scratch/ns3.46.1-prb-mrc-sim-optimized \
  --nodes=128 --tiers=3 --workload=matrix \
  --tm=results/PRB_cn_journal/matrices/perm128_3584kb_s13.cm \
  --linkGbps=100 --hopLatencyUs=1.0 --paths=32 --mtu=4000 \
  --queuePkts=200 --torDownQueuePkts=1000 --ecnThreshPkts=15 \
  --oooBufCap=128 --mrcMpr=1 --ccMode=nscc --ccInitCwnd=16 --ccMaxCwnd=64 \
  --policy=prb_tag --scenario=agg_cap25_p25 \
  --prbDecoupleRate=1 --prbFastPathMode=hw_o1 \
  --seed=13 --aspraySeed=1000016 --endUs=30000
```
Run with `--PrintHelp` to list all command-line parameters.
