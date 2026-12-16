# Rondo Sec. 4.2.2 MTU Gap-Filling Probing vs. 64B Periodic Probing Audit Report

- Generated (UTC): `2026-12-09T14:51:03.650084+00:00`
- Audited runs: **90/90 PASSED** (0 failed)

## 1. Per-Scenario Comparison (p99 FCT, Stall %, Queue Depth, and Probe Overhead)

| Scenario | Config | N | p99 (µs) | Stall % | Slow Util / Q p99 | Fast Util | Probe MB | Probe % Data | Sw Probe Drops |
|---|---|---:|---:|---:|---|---:|---:|---:|---:|
| `E1_M2_B256_nscc` | `prb_tag` | 10 | **553.0** | 0.00% | 44.2% / 13.5 | 62.5% | 0.00 | 0.00% | 0 |
| `E1_M2_B256_nscc` | `rondo_64b` | 10 | **674.4** | 0.00% | 75.7% / 18.6 | 47.1% | 1.21 | 0.26% | 6357 |
| `E1_M2_B256_nscc` | `rondo_mtu` | 10 | **563.4** | 0.00% | 78.8% / 22.7 | 58.5% | 206.41 | 44.99% | 41686 |
| `E3_S5_degrade_B128_nscc` | `prb_tag` | 10 | **526.3** | 1.17% | 101.9% / 24.5 | 61.4% | 0.00 | 0.00% | 0 |
| `E3_S5_degrade_B128_nscc` | `rondo_64b` | 10 | **605.3** | 2.98% | 111.0% / 40.6 | 51.1% | 1.13 | 0.25% | 3584 |
| `E3_S5_degrade_B128_nscc` | `rondo_mtu` | 10 | **513.4** | 7.11% | 129.2% / 45.2 | 60.3% | 198.86 | 43.35% | 34144 |
| `E3_PropH_B128_nscc` | `prb_tag` | 10 | **678.0** | 0.00% | 0.0% / 0.0 | 39.5% | 0.00 | 0.00% | 0 |
| `E3_PropH_B128_nscc` | `rondo_64b` | 10 | **574.5** | 0.00% | 0.0% / 0.0 | 48.2% | 1.16 | 0.25% | 149 |
| `E3_PropH_B128_nscc` | `rondo_mtu` | 10 | **522.9** | 0.01% | 0.0% / 0.0 | 53.3% | 188.49 | 41.09% | 17849 |

## 2. Paired Differences (95% Student-t CI; Positive = PRB-Tag Faster / Second Faster)

- `E1_M2_B256_nscc`: `rondo_mtu - prb_tag` = **+10.4 [-10.3, +31.1] µs** (1.02 ± 0.04x) | `rondo_64b - prb_tag` = +121.4 [+104.1, +138.6] µs | `rondo_64b - rondo_mtu` = +111.0 [+97.6, +124.3] µs
- `E3_S5_degrade_B128_nscc`: `rondo_mtu - prb_tag` = **-12.9 [-25.5, -0.3] µs** (0.98 ± 0.02x) | `rondo_64b - prb_tag` = +79.0 [+61.9, +96.1] µs | `rondo_64b - rondo_mtu` = +91.9 [+80.6, +103.1] µs
- `E3_PropH_B128_nscc`: `rondo_mtu - prb_tag` = **-155.1 [-169.0, -141.2] µs** (0.77 ± 0.02x) | `rondo_64b - prb_tag` = -103.5 [-117.6, -89.3] µs | `rondo_64b - rondo_mtu` = +51.6 [+44.5, +58.8] µs
