# Reviewer Deep-Dive Mechanics + 10-Seed 400G/800G Audited Report

- Generated (UTC): `2026-12-09T14:04:12.306495+00:00`
- Audited runs: **475/475 PASSED** (0 failed)

## Suite A: Fault Cutover + Reverse-Path ACK Delay Spike + Intermittent Gray-Loss

| Regime | Config | N | p99 (µs) | False Healthy Pause (µs/flow, %) | Post-Rec Holdover (µs/flow) | 1st-Hop Detect mean/p90 (µs) | Down-Port RTO: Pause / EV-Miss / StaleACK |
|---|---|---:|---:|---|---:|---|---|
| `A1_FirstHopBH_Rev0` | `prb_sendts` | 10 | **939.1** | 82.9 µs (11.19%) | 532.9 | 202.4 / 209.0 | 1104 / 177 / 24 |
| `A1_FirstHopBH_Rev0` | `prb_arrival` | 10 | **1039.9** | 197.2 µs (25.60%) | 564.1 | 201.1 / 207.2 | 1002 / 279 / 135 |
| `A1_FirstHopBH_Rev0` | `laps_new` | 10 | **1027.3** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A1_FirstHopBH_Rev0` | `rondo_new` | 10 | **850.3** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A2_FirstHopBH_RevSpike150` | `prb_sendts` | 10 | **6493.4** | 205.4 µs (3.92%) | 4934.2 | 220.2 / 230.0 | 6 / 0 / 0 |
| `A2_FirstHopBH_RevSpike150` | `prb_arrival` | 10 | **6516.6** | 209.7 µs (4.01%) | 4953.7 | 224.4 / 224.0 | 1 / 5 / 4 |
| `A2_FirstHopBH_RevSpike150` | `laps_new` | 10 | **2497.0** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A2_FirstHopBH_RevSpike150` | `rondo_new` | 10 | **15353.1** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A3_AggCoreBH_Rev0` | `prb_sendts` | 10 | **990.8** | 383.7 µs (50.40%) | 0.0 | - / - | 0 / 0 / 0 |
| `A3_AggCoreBH_Rev0` | `prb_arrival` | 10 | **1032.2** | 765.5 µs (96.87%) | 0.0 | - / - | 0 / 0 / 0 |
| `A3_AggCoreBH_Rev0` | `laps_new` | 10 | **991.6** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A3_AggCoreBH_Rev0` | `rondo_new` | 10 | **849.3** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A4_AggCoreBH_RevSpike150` | `prb_sendts` | 10 | **6441.3** | 1022.4 µs (17.26%) | 0.0 | - / - | 0 / 0 / 0 |
| `A4_AggCoreBH_RevSpike150` | `prb_arrival` | 10 | **6461.3** | 904.3 µs (15.23%) | 0.0 | - / - | 0 / 0 / 0 |
| `A5_FirstHopGray30_Rev0` | `prb_sendts` | 10 | **832.8** | 0.0 µs (0.00%) | 66.0 | 242.6 / 245.0 | 21 / 795 / 792 |
| `A5_FirstHopGray30_Rev0` | `laps_new` | 10 | **764.8** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |
| `A5_FirstHopGray30_Rev0` | `rondo_new` | 10 | **784.9** | 0.0 µs (0.00%) | 0.0 | - / - | 0 / 0 / 0 |

Paired deltas (`prb_sendts` vs `prb_arrival`, positive => `sendTsLiveness=1` is faster):
- `A1_FirstHopBH_Rev0`: +100.8 [-8.5, +210.1] µs
- `A2_FirstHopBH_RevSpike150`: +23.2 [-5.9, +52.3] µs
- `A3_AggCoreBH_Rev0`: +41.4 [+5.4, +77.4] µs
- `A4_AggCoreBH_RevSpike150`: +20.1 [-56.3, +96.4] µs

## Suite B: Dynamic ECMP Member Remapping (Mid-Flow & Cross-Collective Persistent QP)

| Regime | Config | N | p99 / CCT (µs) | Rebinds | Migrated Pkts | Port-Mismatch ACKs | Conservation Err |
|---|---|---:|---:|---:|---:|---:|---:|
| `B1_Perm100G_EcmpRemap150` | `prb_rebind` | 10 | **640.1** | 1456 | 3567 | 1537 | 0 B |
| `B1_Perm100G_EcmpRemap150` | `prb_static` | 10 | **686.0** | 0 | 0 | 57273 | 0 B |
| `B1_Perm100G_EcmpRemap150` | `laps_new` | 10 | **670.7** | 0 | 0 | 0 | 0 B |
| `B1_Perm100G_EcmpRemap150` | `rondo_new` | 10 | **752.5** | 0 | 0 | 0 | 0 B |
| `B2_W4b_Collective_EcmpRemap1200` | `prb_qp_rebind` | 5 | **2980.8** | 32837 | 3642 | 32842 | 0 B |
| `B2_W4b_Collective_EcmpRemap1200` | `prb_qp_static` | 5 | **2964.8** | 0 | 0 | 46434 | 0 B |
| `B2_W4b_Collective_EcmpRemap1200` | `prb_cold_rebind` | 5 | **3392.4** | 0 | 0 | 0 | 0 B |
| `B2_W4b_Collective_EcmpRemap1200` | `laps_new` | 5 | **3829.2** | 0 | 0 | 0 | 0 B |
| `B2_W4b_Collective_EcmpRemap1200` | `rondo_new` | 5 | **3328.6** | 0 | 0 | 0 | 0 B |

- `B1_Perm100G_EcmpRemap150` (`prb_rebind` vs `prb_static`): **+45.9 [+26.7, +65.1] µs**
- `B2_W4b_Collective_EcmpRemap1200` (`prb_qp_rebind` vs `prb_qp_static`): **-16.0 [-123.1, +91.1] µs**
- `B2_W4b_Collective_EcmpRemap1200` (`prb_qp_rebind` vs `prb_cold_rebind`): **+411.6 [+246.5, +576.7] µs**

## Suite C: Threshold-Triggered Coalesced SACK (`K=1,2,4,8`) & Co-Uplink Liveness

| Regime | Config | N | p99 (µs) | Data ACKs | All-Bound mean / p99 (µs) | Unbound Flows | False Healthy Pause (µs/flow) |
|---|---|---:|---:|---:|---|---:|---:|
| `C1_Bidir128_SackSweep` | `prb_k1` | 10 | **552.9** | 114677 | 54.4 / 70.2 | 0.0 | 0.0 |
| `C1_Bidir128_SackSweep` | `prb_k2_off` | 10 | **553.6** | 57393 | 139.4 / 246.9 | 0.0 | 0.0 |
| `C1_Bidir128_SackSweep` | `prb_k2_req` | 10 | **558.8** | 61436 | 54.4 / 70.4 | 0.0 | 0.0 |
| `C1_Bidir128_SackSweep` | `prb_k4_off` | 10 | **587.1** | 28764 | 303.0 / 480.6 | 10.6 | 0.0 |
| `C1_Bidir128_SackSweep` | `prb_k4_req` | 10 | **561.3** | 34830 | 54.4 / 70.5 | 0.0 | 0.0 |
| `C1_Bidir128_SackSweep` | `prb_k8_off` | 10 | **634.7** | 14556 | 430.9 / 555.2 | 104.2 | 0.0 |
| `C1_Bidir128_SackSweep` | `prb_k8_req` | 10 | **596.4** | 21551 | 54.4 / 70.4 | 0.0 | 0.0 |
| `C1_Bidir128_SackSweep` | `laps_k4` | 10 | **725.8** | 28877 | - / - | 128.0 | 0.0 |
| `C1_Bidir128_SackSweep` | `rondo_k4` | 10 | **1429.4** | 28928 | - / - | 128.0 | 0.0 |
| `C2_AggCoreBH_SackK4` | `prb_k1` | 10 | **990.8** | 112560 | 35.5 / 38.6 | 0.0 | 383.7 |
| `C2_AggCoreBH_SackK4` | `prb_k4_off` | 10 | **1011.9** | 28474 | 560.5 / 823.5 | 7.7 | 58.8 |
| `C2_AggCoreBH_SackK4` | `prb_k4_req` | 10 | **964.5** | 33106 | 35.5 / 38.6 | 0.0 | 125.9 |

## Suite D: 10-Seed 400G & 800G High-Speed Regimes vs Faithful LAPS (ToN 2026) & Faithful Rondo

| Regime | N | **PRB-Tag** | **New LAPS** | **New Rondo** | PRB vs New LAPS (95% CI) | PRB vs New Rondo (95% CI) |
|---|---:|---:|---:|---:|---|---|
| `D1_400G_cap25_B256_NSCC` | 10 | **387.9** | **438.4** | **480.2** | +50.5 [+28.5, +72.5] | +92.3 [+81.1, +103.5] |
| `D1_400G_dyn_degrade_B128_NSCC` | 10 | **393.0** | **343.3** | **455.9** | -49.7 [-64.9, -34.5] | +62.9 [+52.7, +73.1] |
| `D4_800G_cap25_B512_NSCC` | 10 | **452.4** | **507.2** | **491.1** | +54.7 [+42.7, +66.8] | +38.7 [+33.0, +44.4] |
| `D4_800G_dyn_degrade_B256_NSCC` | 10 | **400.2** | **421.2** | **467.2** | +20.9 [+10.6, +31.2] | +67.0 [+55.2, +78.8] |
