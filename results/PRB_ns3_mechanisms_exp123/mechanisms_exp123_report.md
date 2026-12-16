# NS-3.46.1 Mechanism Validation Report (Experiments 1, 2, and 3)

- **Generated (UTC)**: `2026-12-01 16:08:11`
- **Total runs**: `755` | **Hard-audit PASS**: `755` | **FAIL**: `0`
- **Invariants across passed runs**: `conservation_error_max == 0 B`, `e2e_delivery_error_max == 0 B`, `ooo_buf_drops == 0`, `queue_drops == 0`, `rtx == 0 => dup_acks == 0`.

## Experiment 3 — Decoupled 2-Bit Rate Ceiling (`--prbDecoupleRate=1`) & Port Queue/Util Telemetry

### 3A. Main Results (Old `maxWeight * congRatio` vs Decoupled `min(maxWeight, congRatio)` vs ID-Only)

| Regime | `prb_old` (us) | `prb_dec` (us) | `prb_online_id` (us) | Paired Gain `old->dec` [95% CI] | Slow Port Util% (`old`->`dec`) | Slow Q p99 pkts (`old`->`dec`) |
|---|---:|---:|---:|---|---:|---:|
| `Exp3_E1_Bidir_B064_nscc` | 551.2 | **551.2** | 530.6 | -0.0 [-7.9, +7.9] (n=10) | 42.2 -> 43.1 | 13.5 -> 13.5 |
| `Exp3_E1_Bidir_B128_nscc` | 554.6 | **560.8** | 537.8 | -6.2 [-12.7, +0.2] (n=10) | 43.2 -> 43.8 | 13.5 -> 13.4 |
| `Exp3_E1_Bidir_B256_nscc` | 554.5 | **560.4** | 539.8 | -5.9 [-13.0, +1.1] (n=10) | 43.2 -> 43.8 | 13.5 -> 13.4 |
| `Exp3_E6_Bidir_B064_fixed50` | 568.9 | **558.8** | 547.2 | +10.1 [+2.1, +18.0] (n=10) | 40.9 -> 56.9 | 41.0 -> 39.3 |
| `Exp3_E3_S5_Degrade_B128` | 547.7 | **528.7** | 532.5 | +19.0 [+12.6, +25.5] (n=10) | 76.3 -> 101.4 | 23.7 -> 23.3 |
| `Exp3_Src_B128_fixed50` | 444.1 | **434.0** | 447.7 | +10.1 [+7.0, +13.2] (n=10) | 49.5 -> 70.5 | 41.5 -> 39.7 |
| `Exp3_400G_cap25_B256` | 390.7 | **392.1** | 400.3 | -1.4 [-5.5, +2.8] (n=5) | 38.8 -> 39.2 | 20.2 -> 20.2 |
| `Exp3_400G_dynDeg_B128` | 395.8 | **392.6** | 404.7 | +3.2 [-3.6, +9.9] (n=5) | 68.7 -> 83.1 | 48.0 -> 46.4 |
| `Exp3_800G_cap25_B256` | 460.1 | **459.0** | 469.4 | +1.1 [-3.1, +5.3] (n=5) | 37.9 -> 38.6 | 38.8 -> 38.6 |
| `Exp3_800G_cap25_B512` | 457.3 | **457.9** | 468.6 | -0.6 [-5.4, +4.1] (n=5) | 38.3 -> 38.9 | 38.8 -> 38.6 |
| `Exp3_800G_dynDeg_B256` | 406.1 | **401.9** | 423.4 | +4.2 [-4.7, +13.1] (n=5) | 70.6 -> 84.0 | 96.6 -> 94.4 |

### 3B. Direct Switch-Port Queue & Utilization Evidence at `B=128` and Zero-Stall `B=256` (Reviewer 3 Question)

| Regime | Config | p99 FCT (us) | MPR Stall% | Slow Port Util% | Fast Port Util% | Slow Q Mean / p50 / p99 (pkts) | Fast Q Mean / p50 / p99 (pkts) |
|---|---|---:|---:|---:|---:|---|---|
| `Exp3_E1_Bidir_B128_nscc` | `prb_dec` | 560.8 | 0.00% | 43.8% | 62.1% | 1.4 / 0.0 / 13.4 | 3.4 / 1.1 / 17.6 |
| `Exp3_E1_Bidir_B128_nscc` | `prb_old` | 554.6 | 0.00% | 43.2% | 62.2% | 1.4 / 0.0 / 13.5 | 3.4 / 1.2 / 17.7 |
| `Exp3_E1_Bidir_B128_nscc` | `prb_online_id` | 537.8 | 0.01% | 73.8% | 62.3% | 4.5 / 4.1 / 14.6 | 2.8 / 1.0 / 15.1 |
| `Exp3_E1_Bidir_B128_nscc` | `prb_preloaded` | 558.4 | 0.00% | 24.0% | 64.0% | 0.3 / 0.0 / 2.9 | 3.7 / 1.6 / 18.8 |
| `Exp3_E1_Bidir_B128_nscc` | `wcmp_phys` | 1556.4 | 0.94% | 22.2% | 22.2% | 0.1 / 0.0 / 1.2 | 0.1 / 0.0 / 2.1 |
| `Exp3_E1_Bidir_B128_nscc` | `reps_official` | 794.8 | 0.66% | 70.8% | 39.4% | 8.2 / 8.3 / 19.1 | 1.1 / 0.0 / 12.5 |
| `Exp3_E1_Bidir_B128_nscc` | `rondo` | 667.1 | 0.03% | 73.9% | 48.5% | 7.6 / 7.9 / 17.6 | 1.3 / 0.0 / 10.5 |
| `Exp3_E1_Bidir_B128_nscc` | `laps_joint` | 647.6 | 0.00% | 43.2% | 52.0% | 2.8 / 0.4 / 19.0 | 2.3 / 0.0 / 20.1 |
| `Exp3_E1_Bidir_B256_nscc` | `prb_dec` | 560.4 | 0.00% | 43.8% | 62.1% | 1.4 / 0.0 / 13.4 | 3.4 / 1.1 / 17.6 |
| `Exp3_E1_Bidir_B256_nscc` | `prb_old` | 554.5 | 0.00% | 43.2% | 62.2% | 1.4 / 0.0 / 13.5 | 3.4 / 1.2 / 17.7 |
| `Exp3_E1_Bidir_B256_nscc` | `prb_online_id` | 539.8 | 0.00% | 74.0% | 62.5% | 4.5 / 4.2 / 14.5 | 2.8 / 1.0 / 15.0 |
| `Exp3_E1_Bidir_B256_nscc` | `wcmp_phys` | 1552.1 | 0.00% | 22.2% | 22.2% | 0.1 / 0.0 / 1.2 | 0.1 / 0.0 / 2.2 |
| `Exp3_E1_Bidir_B256_nscc` | `reps_official` | 792.2 | 0.00% | 71.7% | 39.9% | 8.2 / 8.5 / 18.6 | 1.1 / 0.0 / 12.2 |
| `Exp3_E1_Bidir_B256_nscc` | `laps_joint` | 647.6 | 0.00% | 43.2% | 52.0% | 2.8 / 0.4 / 19.0 | 2.3 / 0.0 / 20.1 |

## Experiment 1 — Persistent-QP Zero-Prior Online Cache (`--onlineCacheMode=qp`) & Freshness Control

### 1A. W4b 4-Phase Synchronous-Barrier AI Collective at Standard `B=128` (`cap25_p25`, 10 seeds)

| Config | Total CCT (us) | P1 A2A (us) | P2 Ring-30 (us) | P3 A2A (us) | P4 Ring-30 (us) | Slow Q Mean / p99 | Paired vs `wcmp_phys` [95% CI] |
|---|---:|---:|---:|---:|---:|---|---|
| `prb_old` | **3392.0** | 634.4 | 1050.3 | 638.1 | 1069.1 | 50.1 / 199.0 | -476.4 [-571.3, -381.5] |
| `prb_dec` | **3391.8** | 634.4 | 1050.3 | 638.0 | 1069.1 | 50.1 / 199.0 | -476.3 [-571.2, -381.4] |
| `prb_qp` | **2893.8** | 634.4 | 853.6 | 538.0 | 867.8 | 62.5 / 199.0 | +21.7 [-12.5, +55.9] |
| `prb_nic` | **2906.1** | 634.4 | 853.6 | 543.7 | 874.4 | 62.6 / 199.0 | +9.4 [-25.2, +44.0] |
| `prb_preloaded` | **2836.1** | 556.4 | 865.6 | 552.1 | 862.0 | 21.8 / 99.5 | +79.4 [+42.9, +115.9] |
| `wcmp_phys` | **2915.5** | 592.1 | 862.6 | 588.5 | 872.3 | 10.9 / 41.9 | ref |
| `reps_official` | **3639.9** | 705.4 | 1101.5 | 710.8 | 1122.2 | 54.9 / 199.0 | -724.4 [-788.8, -660.0] |
| `rondo` | **3273.7** | 580.4 | 1052.4 | 584.3 | 1056.6 | 50.0 / 199.0 | -358.2 [-446.8, -269.6] |
| `laps_joint` | **3788.5** | 832.0 | 1050.3 | 837.1 | 1069.1 | 60.5 / 199.0 | -872.9 [-978.7, -767.2] |

### 1A-Curve. Phase-2 Ring-30 Per-Step Max CCT Convergence (`Step 1 -> Step 30`, us)

| Config | Step 1 | Step 2 | Step 3 | Step 5 | Step 10 | Step 20 | Step 30 |
|---|---:|---:|---:|---:|---:|---:|---:|
| `prb_dec` | 47.0 | 43.2 | 39.8 | 37.7 | 35.3 | 35.1 | 33.9 |
| `prb_qp` | 46.1 | 39.0 | 35.3 | 31.1 | 28.4 | 27.5 | 27.0 |
| `prb_nic` | 46.1 | 39.0 | 35.3 | 31.1 | 28.4 | 27.5 | 27.0 |
| `prb_preloaded` | 40.7 | 39.5 | 37.2 | 32.7 | 29.0 | 27.7 | 27.3 |
| `wcmp_phys` | 40.8 | 39.8 | 37.6 | 31.8 | 29.0 | 27.5 | 27.2 |
| `rondo` | 49.1 | 43.2 | 39.7 | 38.1 | 35.6 | 35.0 | 33.8 |
| `laps_joint` | 47.0 | 43.2 | 39.8 | 37.7 | 35.3 | 35.1 | 33.9 |

### 1B. W4a 16-Peer Poisson Mixed Workload (`B=128`, `cap25_p25`) — Early vs Warm Mice p99

| Config | Overall p99 (us) | All Mice p99 (us) | Early Mice `<750us` (us) | Warm Mice `>=750us` (us) | Elephant p99 (us) | Slow Detect Mean (us) |
|---|---:|---:|---:|---:|---:|---:|
| `prb_dec` | 960.3 | 50.9 | 49.4 | **51.5** | 1362.4 | 19.5 |
| `prb_qp` | 954.7 | 49.4 | 47.7 | **50.3** | 1361.1 | 15.0 |
| `prb_nic` | 954.7 | 49.4 | 47.7 | **50.3** | 1361.1 | 15.0 |
| `prb_preloaded` | 962.6 | 46.6 | 45.6 | **47.4** | 1363.2 | 0.0 |
| `wcmp_phys` | 2889.2 | 127.5 | 94.6 | **135.0** | 3524.8 | 0.0 |
| `reps_official` | 1061.1 | 71.5 | 65.1 | **72.0** | 1407.9 | - |
| `rondo` | 1062.5 | 84.4 | 83.9 | **84.6** | 1385.8 | - |
| `laps_joint` | 1019.8 | 61.2 | 63.4 | **60.4** | 1347.3 | - |

### 1C. Cache Freshness Control — `W4b B=128` Mid-Phase-2 Degradation (`dyn_degrade` at `850 us`)

| Config | Total CCT (us) | P1 A2A | P2 Ring (fault @850us) | P3 A2A | P4 Ring | Paired vs `prb_preloaded` [95% CI] | Paired vs `wcmp_phys` [95% CI] |
|---|---:|---:|---:|---:|---:|---|---|
| `prb_dec` | **2687.1** | 264.2 | 711.3 | 637.6 | 1074.0 | -162.7 [-269.5, -55.9] | -24.4 [-125.6, +76.8] |
| `prb_qp` | **2358.1** | 264.2 | 685.9 | 531.6 | 876.5 | +166.3 [+120.0, +212.6] | +304.6 [+262.4, +346.7] |
| `prb_nic` | **2372.5** | 264.2 | 685.9 | 554.2 | 868.3 | +151.9 [+98.7, +205.1] | +290.2 [+227.3, +353.0] |
| `prb_preloaded` | **2524.4** | 269.3 | 678.2 | 517.2 | 1059.7 | ref | +138.3 [+121.9, +154.6] |
| `wcmp_phys` | **2662.7** | 266.9 | 677.1 | 659.0 | 1059.7 | -138.3 [-154.6, -121.9] | ref |
| `rondo` | **2627.3** | 264.2 | 711.3 | 578.5 | 1073.4 | -102.9 [-219.9, +14.2] | +35.4 [-85.5, +156.3] |
| `laps_joint` | **2898.0** | 264.3 | 711.6 | 848.0 | 1074.0 | -373.5 [-498.3, -248.8] | -235.3 [-356.8, -113.7] |

## Experiment 2 — NIC-Shared `M`-Entry Source Uplink Table (`--onlineCacheMode=nic`) & Agg-Core Safety

### 2A & 2B. Runtime Source-ToR Faults Across Concurrent QPs (`W4a_Group` @ `500 us` & `W4b` @ `850 us`)

| Regime | Config | Primary p99/CCT (us) | Post-Fault p99 (us) | Post-Fault Mice p99 | During-BH p99 / Post-Rec p99 | Total RTX | Post-Fault RTX | Slow Detect Mean (us) |
|---|---|---:|---:|---:|---|---:|---:|---:|
| `Exp2_W4a_Group_MidDegrade500` | `prb_dec` | **956.7** | 907.5 | 56.6 | - / - | 0 | 0 | 41.7 |
| `Exp2_W4a_Group_MidDegrade500` | `prb_qp` | **963.7** | 903.6 | 58.4 | - / - | 0 | 0 | 38.3 |
| `Exp2_W4a_Group_MidDegrade500` | `prb_nic` | **942.7** | 911.5 | 57.9 | - / - | 0 | 0 | 36.0 |
| `Exp2_W4a_Group_MidDegrade500` | `prb_preloaded` | **957.4** | 907.0 | 56.0 | - / - | 0 | 0 | - |
| `Exp2_W4a_Group_MidDegrade500` | `wcmp_phys` | **2443.3** | 2465.3 | 114.0 | - / - | 0 | 0 | - |
| `Exp2_W4a_Group_MidDegrade500` | `rondo` | **1035.2** | 961.7 | 89.0 | - / - | 0 | 0 | - |
| `Exp2_W4a_Group_MidDegrade500` | `laps_joint` | **989.7** | 945.0 | 87.8 | - / - | 0 | 0 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `prb_dec` | **1200.9** | 1153.7 | 474.6 | 1370.8 / 922.4 | 3928 | 2004 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `prb_qp` | **1241.4** | 1144.0 | 438.5 | 1358.2 / 914.5 | 3914 | 2002 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `prb_nic` | **1229.0** | 1185.0 | 438.5 | 1397.4 / 923.5 | 3906 | 1991 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `prb_preloaded` | **1239.8** | 1123.7 | 430.6 | 1377.1 / 922.3 | 3714 | 1828 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `wcmp_phys` | **1453.1** | 1224.8 | 480.9 | 1477.9 / 980.5 | 5754 | 2149 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `reps_official` | **1268.1** | 1207.6 | 446.7 | 1370.1 / 931.0 | 4049 | 2036 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `rondo` | **1345.2** | 1198.5 | 475.7 | 1418.9 / 968.3 | 4356 | 2115 | - |
| `Exp2_W4a_Group_MidBlackhole500` | `laps_joint` | **1463.9** | 1268.6 | 474.1 | 1575.8 / 952.8 | 4914 | 2076 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `prb_dec` | **2449.5** | 249.2 | - | 629.4 / 248.7 | 817 | 141 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `prb_qp` | **2420.3** | 249.6 | - | 628.3 / 248.9 | 1074 | 94 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `prb_nic` | **2459.1** | 253.3 | - | 628.3 / 251.9 | 2221 | 1240 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `prb_preloaded` | **2416.5** | 250.0 | - | 621.3 / 248.7 | 1068 | 162 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `wcmp_phys` | **2413.1** | 285.9 | - | 629.9 / 249.4 | 1632 | 407 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `rondo` | **2448.3** | 248.8 | - | 629.6 / 248.3 | 817 | 141 | - |
| `Exp2_W4b_B128_MidBlackhole850` | `laps_joint` | **2448.3** | 249.0 | - | 629.4 / 248.4 | 840 | 141 | - |

### 2C. Paired `prb_qp` -> `prb_nic` Gains on Runtime Faults

| Regime | Metric | `prb_qp` | `prb_nic` | Paired Gain `qp->nic` [95% CI] |
|---|---|---:|---:|---|
| `Exp1_W4b_B128_MidDegrade850` | `w4b_total_cct_us` | 2358.1 | **2372.5** | -14.4 [-97.9, +69.2] (n=5) |
| `Exp2_W4a_Group_MidDegrade500` | `post_fault_mice_p99_us` | 58.4 | **57.9** | +0.5 [-1.4, +2.4] (n=5) |
| `Exp2_W4a_Group_MidDegrade500` | `fct_p99_us` | 963.7 | **942.7** | +21.0 [-2.1, +44.2] (n=5) |
| `Exp2_W4a_Group_MidBlackhole500` | `during_bh_p99_us` | 1358.2 | **1397.4** | -39.3 [-139.0, +60.5] (n=5) |
| `Exp2_W4a_Group_MidBlackhole500` | `post_fault_mice_p99_us` | 438.5 | **438.5** | -0.0 [-1.7, +1.6] (n=5) |
| `Exp2_W4a_Group_MidBlackhole500` | `post_fault_rtx` | 2001.8 | **1990.6** | +11.2 [-2.7, +25.1] (n=5) |
| `Exp2_W4b_B128_MidBlackhole850` | `w4b_total_cct_us` | 2420.3 | **2459.1** | -38.8 [-57.3, -20.2] (n=5) |

### 2D. Negative / Zero-Collateral-Damage Safety Controls (Upper-Tier Agg-Core Faults at `B=128`)

| Regime | `prb_dec` (us) | `prb_qp` (us) | `prb_nic` (us) | `wcmp_phys` (us) | `laps_joint` (us) | Paired `qp->nic` [95% CI] |
|---|---:|---:|---:|---:|---:|---|
| `Exp2_Neg_AggCap25_B128` | 527.3 | 527.3 | **527.3** | 1512.8 | 618.2 | +0.00 [+0.00, +0.00] (n=10) |
| `Exp2_Neg_AggBlackhole_B128` | 1078.8 | 1078.8 | **1078.8** | 1402.0 | 1515.9 | +0.00 [+0.00, +0.00] (n=10) |
| `Exp2_Neg_W4a_AggBlackhole500` | 1214.4 | 1217.2 | **1213.1** | 1431.4 | 1426.8 | +4.12 [-17.99, +26.24] (n=5) |
