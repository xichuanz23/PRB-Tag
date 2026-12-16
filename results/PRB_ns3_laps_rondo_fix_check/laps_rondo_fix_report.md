# Faithful LAPS (IEEE ToN June 2026) & Faithful Rondo Targeted Audit Report

- Generated (UTC): `2026-12-09T12:44:30.149709+00:00`
- Audited runs: **400/400 PASSED** (0 failed)
- Faithful LAPS (`laps_new`): Real-time OWD Softmax (`--lapsBeta=0.15`), pre-initialized uncongested `baseVal` (+5 pkts/switch), strictly ECN-free Algorithm 2 AIMD+HAI rate control, and in-band active probing (`MRC_PROBE`) with 64B-vs-4KB serialization compensation.
- Faithful Rondo (`rondo_new`): Strict lowest-priority QoS probe queue (`m_probeQueue`), separate 64B probe RTT baseline (zero pollution of 4KB data `rttMinUs`), per-EV `e.rttMinUs` ARCC baseline, and BDP-scaled queue margin.
- PRB-Tag (`prb_tag` / `prb_qp`): Zero-prior full-online (`--prbDecoupleRate=1 --prbFastPathMode=hw_o1`, plus `--onlineCacheMode=qp` on 4-phase collectives).

## 1. Old vs New Faithful Baseline Shifts & Paired Comparison vs PRB-Tag

Positive `PRB vs X` means PRB-Tag is faster (lower p99 FCT or 4-phase CCT in µs); negative means X is faster.

| Regime | N | Old LAPS | **New LAPS** | LAPS Shift (Old->New) | Old Rondo | **New Rondo** | Rondo Shift (Old->New) | **PRB-Tag** | PRB vs New LAPS (95% CI) | PRB vs New Rondo (95% CI) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| `D1_400G_cap25_B256_NSCC` | 5 | 466.5 | **423.2** | -43.3 | 468.1 | **485.7** | +17.6 | **392.8** | +30.4 [-0.3, +61.1] | +92.9 [+68.0, +117.8] |
| `D1_400G_dyn_degrade_B128_NSCC` | 5 | 516.0 | **349.3** | -166.7 | 468.3 | **462.1** | -6.3 | **392.4** | -43.1 [-67.1, -19.1] | +69.6 [+50.7, +88.6] |
| `D4_800G_cap25_B512_NSCC` | 5 | 553.7 | **501.8** | -51.8 | 501.4 | **491.7** | -9.7 | **457.7** | +44.1 [+24.1, +64.2] | +34.0 [+24.5, +43.5] |
| `D4_800G_dyn_degrade_B256_NSCC` | 5 | 575.6 | **420.5** | -155.1 | 538.5 | **468.3** | -70.1 | **401.7** | +18.8 [-5.8, +43.4] | +66.7 [+46.7, +86.6] |
| `E1_M2_B128_nscc` | 10 | 647.6 | **645.4** | -2.2 | 667.1 | **671.3** | +4.2 | **553.3** | +92.1 [+77.3, +106.9] | +118.1 [+99.6, +136.5] |
| `E1_M2_B256_nscc` | 10 | 647.6 | **596.6** | -51.0 | 672.1 | **674.4** | +2.3 | **552.1** | +44.5 [+32.8, +56.2] | +122.2 [+101.9, +142.6] |
| `E1_SrcM2_B128_fixed50` | 10 | 690.8 | **598.3** | -92.5 | 474.0 | **470.4** | -3.6 | **433.6** | +164.7 [+157.8, +171.6] | +36.8 [+32.0, +41.7] |
| `E3_PropH_B128_nscc` | 10 | 769.7 | **553.4** | -216.3 | 1173.9 | **574.5** | -599.4 | **680.3** | -126.8 [-141.0, -112.6] | -105.7 [-122.9, -88.6] |
| `E3_S5_degrade_B128_nscc` | 10 | 664.1 | **591.9** | -72.2 | 592.0 | **605.3** | +13.3 | **529.8** | +62.0 [+30.3, +93.7] | +75.5 [+55.2, +95.7] |
| `E3_S6_blackhole_B128_nscc` | 10 | 1510.9 | **1027.3** | -483.6 | 904.7 | **850.3** | -54.4 | **1052.6** | -25.3 [-152.3, +101.7] | -202.3 [-294.8, -109.8] |
| `E4_Agg_cap25_B128_nscc` | 10 | 618.2 | **650.0** | +31.8 | 609.8 | **614.6** | +4.8 | **522.8** | +127.2 [+109.6, +144.8] | +91.8 [+81.5, +102.2] |
| `E7_D1_sym_B128_nscc` | 10 | 481.6 | **390.8** | -90.7 | 406.6 | **399.9** | -6.7 | **406.5** | -15.6 [-20.3, -11.0] | -6.6 [-12.0, -1.3] |
| `Exp1_W4b_B128_MidDegrade850` | 5 | 2898.0 | **2899.8** | +1.9 | 2627.3 | **2634.8** | +7.5 | **2358.1** (qp) | +541.7 [+421.1, +662.3] | +276.7 [+236.0, +317.4] |
| `W4a_Scale1024_Mixed_Poisson_M2_B128` | 5 | 996.2 | **1094.8** | +98.6 | 1062.1 | **1070.8** | +8.7 | **983.1** | +111.7 [+43.4, +180.0] | +87.7 [+47.6, +127.9] |
| `W4b_AI_Collective_Barrier_M2_B128` | 10 | 3788.5 | **3795.0** | +6.5 | 3273.7 | **3302.1** | +28.4 | **2884.4** (qp) | +910.5 [+804.6, +1016.4] | +417.7 [+321.8, +513.5] |
| `W4c_Incast_8to1_M2_B128_nscc` | 10 | 1047.4 | **1108.0** | +60.6 | 990.2 | **987.9** | -2.3 | **948.0** | +160.1 [+140.7, +179.4] | +39.9 [+14.8, +65.0] |

> Note on `W4b_AI_Collective_Barrier_M2_B128`: Cold-start per-flow `prb_tag` = **3391.3 µs**, persistent-QP `prb_qp` = **2884.4 µs**.

## 2. Detailed Diagnostics (MPR Stall %, Retransmissions, Aggregate Goodput)

| Regime | Config | p50 (µs) | p99 / CCT (µs) | Mice p99 (µs) | Stall % | Mean RTX | Goodput (Gbps) |
|---|---|---:|---:|---:|---:|---:|---:|
| `D1_400G_cap25_B256_NSCC` | `prb_tag` | 357.2 | 392.8 | - | 0.02% | 0.0 | 20782.7 |
| `D1_400G_cap25_B256_NSCC` | `laps_new` | 340.8 | 423.2 | - | 28.98% | 2.4 | 18151.5 |
| `D1_400G_cap25_B256_NSCC` | `rondo_new` | 403.7 | 485.7 | - | 0.00% | 0.0 | 16419.1 |
| `D1_400G_dyn_degrade_B128_NSCC` | `prb_tag` | 362.8 | 392.4 | - | 26.44% | 0.0 | 20610.7 |
| `D1_400G_dyn_degrade_B128_NSCC` | `laps_new` | 314.1 | 349.3 | - | 70.20% | 0.0 | 23400.4 |
| `D1_400G_dyn_degrade_B128_NSCC` | `rondo_new` | 387.8 | 462.1 | - | 2.60% | 0.0 | 17454.1 |
| `D4_800G_cap25_B512_NSCC` | `prb_tag` | 399.2 | 457.7 | - | 0.00% | 0.0 | 35677.4 |
| `D4_800G_cap25_B512_NSCC` | `laps_new` | 364.2 | 501.8 | - | 8.12% | 0.0 | 31147.0 |
| `D4_800G_cap25_B512_NSCC` | `rondo_new` | 430.4 | 491.7 | - | 0.00% | 0.0 | 32680.3 |
| `D4_800G_dyn_degrade_B256_NSCC` | `prb_tag` | 361.3 | 401.7 | - | 21.83% | 0.0 | 40044.8 |
| `D4_800G_dyn_degrade_B256_NSCC` | `laps_new` | 370.3 | 420.5 | - | 52.55% | 0.0 | 38546.1 |
| `D4_800G_dyn_degrade_B256_NSCC` | `rondo_new` | 414.4 | 468.3 | - | 1.62% | 0.0 | 34100.0 |
| `E1_M2_B128_nscc` | `prb_tag` | 459.0 | 553.3 | - | 0.00% | 0.0 | 6388.0 |
| `E1_M2_B128_nscc` | `laps_new` | 521.9 | 645.4 | - | 23.94% | 0.1 | 5406.2 |
| `E1_M2_B128_nscc` | `rondo_new` | 518.9 | 671.3 | - | 0.03% | 0.0 | 5203.4 |
| `E1_M2_B256_nscc` | `prb_tag` | 458.9 | 552.1 | - | 0.00% | 0.0 | 6391.2 |
| `E1_M2_B256_nscc` | `laps_new` | 483.8 | 596.6 | - | 2.14% | 0.2 | 5784.8 |
| `E1_M2_B256_nscc` | `rondo_new` | 519.3 | 674.4 | - | 0.00% | 0.0 | 5213.9 |
| `E1_SrcM2_B128_fixed50` | `prb_tag` | 406.0 | 433.6 | - | 3.49% | 0.0 | 8373.5 |
| `E1_SrcM2_B128_fixed50` | `laps_new` | 524.3 | 598.3 | - | 22.05% | 2.1 | 6100.1 |
| `E1_SrcM2_B128_fixed50` | `rondo_new` | 414.8 | 470.4 | - | 8.62% | 0.0 | 7739.6 |
| `E3_PropH_B128_nscc` | `prb_tag` | 508.8 | 680.3 | - | 0.00% | 0.0 | 5132.7 |
| `E3_PropH_B128_nscc` | `laps_new` | 487.5 | 553.4 | - | 0.04% | 0.0 | 6567.1 |
| `E3_PropH_B128_nscc` | `rondo_new` | 501.8 | 574.5 | - | 0.00% | 0.0 | 6274.0 |
| `E3_S5_degrade_B128_nscc` | `prb_tag` | 460.2 | 529.8 | - | 0.99% | 0.0 | 6781.6 |
| `E3_S5_degrade_B128_nscc` | `laps_new` | 483.0 | 591.9 | - | 22.12% | 0.3 | 6082.7 |
| `E3_S5_degrade_B128_nscc` | `rondo_new` | 488.3 | 605.3 | - | 2.98% | 0.0 | 5888.0 |
| `E3_S6_blackhole_B128_nscc` | `prb_tag` | 703.5 | 1052.6 | - | 17.05% | 3306.7 | 3110.5 |
| `E3_S6_blackhole_B128_nscc` | `laps_new` | 736.1 | 1027.3 | - | 17.31% | 7603.7 | 2829.3 |
| `E3_S6_blackhole_B128_nscc` | `rondo_new` | 709.2 | 850.3 | - | 10.34% | 4556.4 | 4099.7 |
| `E4_Agg_cap25_B128_nscc` | `prb_tag` | 433.1 | 522.8 | - | 0.00% | 0.0 | 6712.7 |
| `E4_Agg_cap25_B128_nscc` | `laps_new` | 518.9 | 650.0 | - | 33.20% | 2.7 | 5617.3 |
| `E4_Agg_cap25_B128_nscc` | `rondo_new` | 500.1 | 614.6 | - | 0.01% | 0.0 | 5794.6 |
| `E7_D1_sym_B128_nscc` | `prb_tag` | 385.1 | 406.5 | - | 0.00% | 0.0 | 8946.6 |
| `E7_D1_sym_B128_nscc` | `laps_new` | 367.1 | 390.8 | - | 0.07% | 0.0 | 9289.1 |
| `E7_D1_sym_B128_nscc` | `rondo_new` | 373.8 | 399.9 | - | 0.00% | 0.0 | 9040.1 |
| `Exp1_W4b_B128_MidDegrade850` | `prb_qp` | 24.7 | 2358.1 | - | 0.00% | 6252.4 | 3335.8 |
| `Exp1_W4b_B128_MidDegrade850` | `laps_new` | 26.0 | 2899.8 | - | 0.00% | 10987.4 | 2715.8 |
| `Exp1_W4b_B128_MidDegrade850` | `rondo_new` | 25.4 | 2634.8 | - | 0.00% | 12506.8 | 2986.2 |
| `W4a_Scale1024_Mixed_Poisson_M2_B128` | `prb_tag` | 54.2 | 983.1 | 48.2 | 0.00% | 0.0 | 2953.7 |
| `W4a_Scale1024_Mixed_Poisson_M2_B128` | `laps_new` | 86.1 | 1094.8 | 180.4 | 5.21% | 97.2 | 2823.5 |
| `W4a_Scale1024_Mixed_Poisson_M2_B128` | `rondo_new` | 73.2 | 1070.8 | 102.5 | 0.29% | 0.0 | 2911.0 |
| `W4b_AI_Collective_Barrier_M2_B128` | `prb_tag` | 27.8 | 3391.3 | - | 0.00% | 19404.7 | 2321.8 |
| `W4b_AI_Collective_Barrier_M2_B128` | `prb_qp` | 25.9 | 2884.4 | - | 0.00% | 17443.5 | 2727.3 |
| `W4b_AI_Collective_Barrier_M2_B128` | `laps_new` | 27.8 | 3795.0 | - | 0.00% | 22879.2 | 2074.7 |
| `W4b_AI_Collective_Barrier_M2_B128` | `rondo_new` | 27.5 | 3302.1 | - | 0.00% | 24821.0 | 2384.0 |
| `W4c_Incast_8to1_M2_B128_nscc` | `prb_tag` | 849.7 | 948.0 | - | 0.01% | 0.0 | 1432.1 |
| `W4c_Incast_8to1_M2_B128_nscc` | `laps_new` | 832.2 | 1108.0 | - | 0.22% | 610.6 | 1204.1 |
| `W4c_Incast_8to1_M2_B128_nscc` | `rondo_new` | 876.1 | 987.9 | - | 0.00% | 18.0 | 1379.7 |

## 3. Switch Port Queue & Utilization Telemetry (`E1_M2_B128` & Zero-Stall `E1_M2_B256`)

| Regime | Config | p99 (µs) | Stall % | Slow Util % | Slow Q mean / p99 (pkts) | Fast Util % | Fast Q mean / p99 (pkts) |
|---|---|---:|---:|---:|---|---:|---|
| `E1_M2_B128_nscc` | `prb_tag` | 553.3 | 0.00% | 43.3% | 1.4 / 13.5 | 61.8% | 3.4 / 17.6 |
| `E1_M2_B128_nscc` | `laps_new` | 645.4 | 23.94% | 60.5% | 23.5 / 93.1 | 50.3% | 10.5 / 74.8 |
| `E1_M2_B128_nscc` | `rondo_new` | 671.3 | 0.03% | 75.5% | 8.8 / 18.7 | 47.0% | 0.9 / 8.1 |
| `E1_M2_B256_nscc` | `prb_tag` | 552.1 | 0.00% | 43.4% | 1.4 / 13.5 | 61.9% | 3.4 / 17.7 |
| `E1_M2_B256_nscc` | `laps_new` | 596.6 | 2.14% | 61.6% | 22.7 / 89.5 | 54.1% | 11.7 / 72.5 |
| `E1_M2_B256_nscc` | `rondo_new` | 674.4 | 0.00% | 75.7% | 8.8 / 18.6 | 47.1% | 0.9 / 8.1 |
