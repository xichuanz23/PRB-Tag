#!/usr/bin/env python3
"""White-box unit tests for the audited NS-3 runner's strict audit gate & report filtering."""

import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_prb_ns3_full_suite as runner


def make_base_row(**overrides):
    row = {
        "exp": "Exp1_BoundedMPR",
        "tag": "E1_M2_B064_nscc",
        "variant": "default",
        "mrc_mode": "mrc",
        "workload": "matrix",
        "scenario": "cap25_p25",
        "fault_placement": "stratified",
        "blackhole_mode": "full",
        "cc_mode": "nscc",
        "ooo_cap": 64,
        "seed": 13,
        "policy": "prb_tag",
        "exit_code": 0,
        "completed": 128,
        "expected": 128,
        "completion_pct": 100.0,
        "fct_p50_us": 450.0,
        "fct_p99_us": 520.0,
        "mice_p99_us": None,
        "eleph_p99_us": None,
        "mean_flow_goodput_gbps": 62.0,
        "agg_goodput_gbps": 7000.0,
        "per_host_agg_goodput_gbps": 54.68,
        "ooo_p99_pkts": 45.0,
        "ooo_buf_drops": 0,
        "rtx_packets": 0,
        "dup_acks": 0,
        "dup_nacks": 0,
        "mpr_stall_mean_us": 10.0,
        "mpr_stall_pct": 2.0,
        "conservation_error_max": 0,
        "e2e_delivery_error_max": 0,
    }
    row.update(overrides)
    return row


def main():
    # 1. Valid MRC row passes
    ok = make_base_row()
    assert runner.is_valid_row(ok) and runner.audit_failure_reasons(ok) == []

    # 2. Selector conservation error MUST fail audit gate
    bad_cerr = make_base_row(conservation_error_max=4000, fct_p99_us=99999.0)
    assert not runner.is_valid_row(bad_cerr)
    assert "selector_conservation_err" in runner.audit_failure_reasons(bad_cerr)

    # 3. End-to-end delivery error MUST fail audit gate
    bad_e2e = make_base_row(e2e_delivery_error_max=4000, fct_p99_us=99999.0)
    assert not runner.is_valid_row(bad_e2e)
    assert "e2e_delivery_err" in runner.audit_failure_reasons(bad_e2e)

    # 4. MRC out-of-window drop MUST fail audit gate, while Legacy-NDP drop MUST pass
    bad_mrc_drop = make_base_row(mrc_mode="mrc", ooo_buf_drops=1)
    assert not runner.is_valid_row(bad_mrc_drop)
    assert "mrc_ooo_drop" in runner.audit_failure_reasons(bad_mrc_drop)
    ok_legacy = make_base_row(mrc_mode="legacy_ndp", ooo_buf_drops=50000)
    assert runner.is_valid_row(ok_legacy)

    # 5. W4b barrier run with <4 completed phases MUST fail even if flows==expected
    bad_w4b = make_base_row(workload="ai_collective_barrier", barrier_phases_completed=3)
    assert not runner.is_valid_row(bad_w4b)
    assert "incomplete_barrier_phases" in runner.audit_failure_reasons(bad_w4b)
    ok_w4b = make_base_row(workload="ai_collective_barrier", barrier_phases_completed=4)
    assert runner.is_valid_row(ok_w4b)

    # 6. write_reports MUST exclude all anomalous rows from aggregated averages
    with tempfile.TemporaryDirectory() as td:
        out = Path(td)
        rows = [
            make_base_row(seed=13, fct_p99_us=500.0),
            make_base_row(seed=14, fct_p99_us=500.0),
            make_base_row(seed=15, fct_p99_us=99999.0, conservation_error_max=4000),
            make_base_row(seed=16, fct_p99_us=99999.0, e2e_delivery_error_max=4000),
            make_base_row(seed=17, fct_p99_us=99999.0, ooo_buf_drops=5),
        ]
        runner.write_reports(rows, out)
        md = (out / "ns3_mrc_analysis.md").read_text(encoding="utf-8")
        assert "| **prb_tag** | 2/5 |" in md, f"Expected 2/5 valid rows in table:\n{md}"
        assert "500.0 ± 0.0" in md, f"Anomalous 99999.0 leaked into report mean!\n{md}"
        assert "MRC audit-passed: **2/5**" in md, f"Missing MRC audit-passed count:\n{md}"

    print("[PY PASS] All 6 Python audit-gate & report-exclusion unit tests passed.")


if __name__ == "__main__":
    main()
