# PRB-Tag: Two-Level Packet Spraying with First-Hop Feedback for OCP MRC

This repository contains the official ns-3.46.1 simulation code, automated unit tests, experiment scripts, configuration manifests, traffic matrices, and per-seed evaluation data for the paper:

> **PRB-Tag: Two-Level Packet Spraying with First-Hop Feedback for OCP MRC**
> Xichuan Zhao, Xiaoshan Yu (Xidian University)

---

## Overview

In OCP Multipath Reliable Connection (MRC), a sender sprays packets across paths by varying each packet's entropy value (EV), while switches forward packets using ECMP. Under link-rate asymmetry or partial failures, flat per-EV spraying cannot distinguish whether two EVs share a degraded first-hop uplink or diverge onto independent downstream links:

- If a **source ToR uplink** is degraded, switching to another EV mapped to the same uplink sends traffic into the same bottleneck queue.
- If a **downstream (aggregation-to-core) link** is degraded, avoiding the entire uplink discards healthy sibling EVs that still traverse that uplink.

**PRB-Tag** resolves this ambiguity with minimal switch support and zero active probing:

<p align="center">
  <img src="docs/architecture.png" alt="PRB-Tag feedback path and two-level scheduling architecture" width="95%">
</p>

1. **Stateless 1-byte source-ToR tag**: After ECMP lookup, the source ToR stamps a mutable 1-byte tag carrying its 6-bit local egress port ID and a 2-bit link-rate ratio code ($\rho \in \{1.0, 0.5, 0.25, 0.125\}$). No per-flow switch state is required, and packet trimming preserves the tag.
2. **Online EV-to-uplink mapping with safe rebinding**: The receiver echoes the tag and EV on SACKs and NACKs. The sender learns and reuses the EV-to-uplink mapping on persistent QPs and guards dynamic ECMP remapping with lexicographic `(t_send, tx_seq)` ordering to prevent out-of-order feedback rollbacks.
3. **Two-level arrival-time scheduling & hierarchical accounting**: The sender maintains exact in-flight byte counts per uplink and per EV (`0 B` conservation error across all runs), selecting first the uplink with the earliest estimated arrival time (Level 1) and then an EV on that uplink using per-EV load, delay, and sibling health (Level 2).
4. **Hardware-friendly $O(1)$ fast path (`hw_o1`)**: Per-uplink and per-EV intrusive doubly-linked lists track the oldest outstanding send timestamp in $O(1)$ time without scanning the send window, averaging 13.0–13.3 logical state reads per packet at 400–800 Gbps.

---

## Repository Structure

```text
.
├── prb-mrc/                      # ns-3.46.1 contrib module (contrib/prb-mrc)
│   ├── CMakeLists.txt
│   ├── model/                    # OCP MRC 1.0, PRB-Tag, and 8 baselines (~10K LOC C++)
│   └── test/                     # 25 C++ white-box unit tests
├── scratch/
│   ├── prb-mrc-sim.cc            # Main ns-3 CLI simulation driver
│   └── prb-mrc-unit-tests.cc     # Standalone C++ unit test runner
├── scripts/
│   ├── setup_ns3.sh              # Fetches ns-3.46.1 (SHA-256 verified), builds & tests
│   ├── run_prb_cn_batches.py     # Primary 1,380-run single-binary cohort runner
│   ├── test_audit_gate.py        # 6 Python audit-gate unit tests
│   └── run_prb_ns3_*.py          # Auxiliary validation & benchmark suites
├── config/
│   └── prb_cn_schedule_20261214.csv  # Primary batch schedule, seeds, & matrix SHA-256s
├── results/                      # Archived per-seed CSVs, traffic matrices (.cm), audit
│   ├── PRB_cn_journal/           #   reports (.md), metadata (.json), & raw logs.tar.gz
│   └── PRB_ns3_*/                #   Auxiliary suites (W4a, blackholes, SACK, fast-path, ...)
├── docs/
│   ├── architecture.png          # System architecture diagram
│   ├── CODE_MAP.md               # Paper section/equation/algorithm-to-code mapping
│   └── REPRODUCIBILITY.md        # Table/figure-to-CSV mapping & reproduction commands
└── LICENSE                       # GNU General Public License v2.0 (matching ns-3)
```

---

## Quick Start

### Prerequisites
- C++20 compiler (`g++` or `clang++`)
- `cmake` (>= 3.13) and `ninja` (or `make`)
- `python3` (>= 3.8, standard library only — no third-party Python packages required)
- `curl` and `tar` (or a local copy of `ns-3.46.1.tar.bz2`)

### 1. Build & Run Automated Unit Tests
```bash
./scripts/setup_ns3.sh
```
This script downloads the official `ns-3.46.1` release tarball (verifying its SHA-256), installs `prb-mrc/` into `ns-3.46.1/contrib/prb-mrc` and `scratch/*.cc` into `ns-3.46.1/scratch/`, compiles the optimized profile (`core;network;prb-mrc`), and executes:
- **25/25 C++ white-box unit tests** (`prb-mrc/test/prb-mrc-tests.h`)
- **6/6 Python audit-gate unit tests** (`scripts/test_audit_gate.py`)

> To build offline using an existing tarball: `NS3_TARBALL=/path/to/ns-3.46.1.tar.bz2 ./scripts/setup_ns3.sh`

### 2. Run a Quick Verification Batch (~4 seconds on 8 cores)
```bash
python3 scripts/run_prb_cn_batches.py --suite A0 --workers 8
```
New outputs are written under `runs/` so the archived reference data in `results/` remain untouched. You can compare `runs/PRB_cn_journal/summary_A0.csv` directly against `results/PRB_cn_journal/summary_A0.csv`.

### 3. Reproduce the Full Primary Cohort (1,380 Runs)
```bash
for suite in A0 A1 S3_B3B4 C B SUPP; do
  python3 scripts/run_prb_cn_batches.py --suite "$suite" --workers 8
done
```

See [`docs/REPRODUCIBILITY.md`](docs/REPRODUCIBILITY.md) for the complete mapping of Tables 7–14 and Figures 5–10 to archived CSV files and commands, and [`docs/CODE_MAP.md`](docs/CODE_MAP.md) for the mapping of every paper mechanism, equation, and baseline to C++ functions.

---

## Key Archived Results & Audit Guarantees

Every archived run in `results/` passed strict automated end-to-end checks:
- **0 failures** across the 1,380-run primary single-binary cohort (`results/PRB_cn_journal/audit_report.md`) and all auxiliary cohorts
- **0 B** maximum selector byte-conservation error (Eq. (5)) and **0 B** end-to-end unique delivery error
- **0** out-of-window receiver drops in OCP MRC mode

Highlights from the primary 100–800 Gbps evaluations:
- **Two-level separation (`Table 7`)**: On 100 Gbps source-uplink (`T2`) and aggregation-to-core (`T3`) degradation, port grouping reduces p99 FCT by 7.3%–11.3% over flat `EV-Only` spraying (up to 18.0% across `T1`–`T5`), while within-uplink Level-2 EV selection cuts p99 FCT by 54.1% on `T3` over `Tier1-Only`.
- **Degraded fabric comparisons (`Table 9`)**: Under bidirectional (`T4`) and aggregation-to-core (`T3`) degradation without active probes, PRB-Tag reduces p99 FCT by 14.2%–19.7% relative to LAPS, 30.9%–31.1% relative to REPS, and 64.4%–65.5% relative to WCMP.
- **Synchronous AI collectives (`Table 10`)**: Reusing partial EV-to-uplink mappings on persistent QPs across a 4-phase All-to-All / Ring AllReduce workload (`W4b`) cuts collective completion time by 15.2% relative to per-transfer cold learning at fixed rates, and by 9.7%–24.2% relative to Rondo and LAPS across the fixed-rate and rate-drop experiments.
- **ECMP flapping (`Table 12`)**: Dynamic rebinding with monotonic `(t_send, tx_seq)` ordering eliminates out-of-order feedback rollbacks (`0` across `B3`/`B4`) and cuts physical misattribution by 3.1× while preserving exact `0 B` byte conservation.

---

## License & Acknowledgments

- The `prb-mrc` ns-3 module and simulation drivers are released under the **GNU General Public License v2.0** ([`LICENSE`](LICENSE)), consistent with ns-3.
- Adapted baseline implementations inside `contrib/prb-mrc` build on published designs and open-source artifacts including ns-3, REPS, ConWeave/CONGA/LetFlow, PrioPlus (DCQCN/Swift), LAPS, Rondo, and DFS, unified under a common OCP MRC 1.0 packet-level network model for controlled comparison.

---

## Citation

If you use PRB-Tag or this ns-3 OCP MRC evaluation framework in your research, please cite:

```bibtex
@article{zhao2026prbtag,
  title   = {PRB-Tag: Two-Level Packet Spraying with First-Hop Feedback for OCP MRC},
  author  = {Zhao, Xichuan and Yu, Xiaoshan},
  journal = {Computer Networks (under review)},
  year    = {2026}
}
```
