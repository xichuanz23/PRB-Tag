# Code Map: Paper-to-Implementation Reference

This guide maps the protocol mechanisms, equations, algorithms, baselines, and verification tests in **PRB-Tag: Two-Level Packet Spraying with First-Hop Feedback for OCP MRC** directly to the C++ source files in [`prb-mrc/`](../prb-mrc/) and [`scratch/`](../scratch/).

---

## 1. Module Overview (`contrib/prb-mrc`)

| File | Lines | Responsibility |
|---|---:|---|
| `prb-mrc/CMakeLists.txt` | 22 | ns-3.46.1 CMake build target (`libns3.46.1-prb-mrc`, links `core` and `network`) |
| `prb-mrc/model/mrc-header.{h,cc}` | 456 | Packet headers: EV, PSN, `tx_seq`, 1-byte source-ToR tag (6-bit port ID + 2-bit rate code), ECN, trim/NACK, 64-bit `SETH` SACK bitmap + signed 16-bit offset, `BTH.AR`, INT fields |
| `prb-mrc/model/mrc-lb-selector.{h,cc}` | 3,461 | Core PRB-Tag scheduler (`ChoosePrbTag`, `BindOrUpdateFromTag`, `UpdatePrbTagAck`, `OnRtxTimeout`), hierarchical byte ledger, $O(1)$ intrusive doubly-linked lists (`hw_o1` / `exact_o1` / `legacy`), ablation variants, and endpoint baselines |
| `prb-mrc/model/mrc-transport.{h,cc}` | 2,094 | OCP MRC 1.0 sender/responder state machines: MPR gate, responder reorder bitmap, silent out-of-window drop, coalesced 64-bit SACK + `BTH.AR`, unique-byte NSCC crediting, DCQCN, Swift, ARCC, LAPS-CC, RTO/retransmission |
| `prb-mrc/model/mrc-switch.{h,cc}` | 1,260 | ECMP forwarding, egress 1-byte port-ID + rate-code stamping (stateless), ECN marking, packet trimming, unified 4-packet lowest-priority Rondo probe queue, mid-run ECMP remapping (`aba` / `cycle`), ConWeave/CONGA/LetFlow/DFS switch logic |
| `prb-mrc/model/mrc-net-device.{h,cc}` | 822 | Full-duplex link model, dynamic rate changes, physical bidirectional blackholes (dropping in-flight frames and flushing queues), reverse-path ACK delay injection, per-port queue/utilization telemetry |
| `prb-mrc/model/mrc-topology.{h,cc}` | 1,938 | Fat-Tree ($k=8, k=12$), 2-tier Leaf-Spine, High-RTT Fat-Tree, stratified/clustered fault placement, traffic matrix loader, synchronous 4-phase AI collective barrier driver (`W4b`), and diagnostic/audit summary printer |
| `prb-mrc/test/prb-mrc-tests.h` | 1,935 | 25 C++ white-box unit tests verifying protocol invariants, edge cases, and baseline fidelity |
| `prb-mrc/test/prb-mrc-test-suite.cc` | 65 | ns-3 `TestSuite` registration wrapper for the unit tests |
| `scratch/prb-mrc-sim.cc` | 123 | Main simulation CLI entry point (all topology, impairment, CC, policy, and PRB-Tag ablation flags) |
| `scratch/prb-mrc-unit-tests.cc` | 19 | Standalone runner executing all 25 C++ white-box unit tests |

---

## 2. Paper Design to C++ Function Map

| Paper Section / Element | Mechanism | Source Location |
|---|---|---|
| §4.1, §5.1, Fig. 4, Table 3 | 1-byte forward tag (`[7:2]` 6-bit port ID, `[1:0]` 2-bit rate code $\rho \in \{1.0, 0.5, 0.25, 0.125\}$), preserved across trimming, echoed on SACK/NACK | `mrc-header.h`, `mrc-switch.cc`, `mrc-transport.cc` |
| §4.2, Alg. 1, Eqs. (1)–(3) | Level-1 uplink score $S_p(t)$, Level-2 EV score $e^*$, closed-form multipliers $\gamma_x^{(q)}, \gamma_x^{(c)}, \gamma_x^{(a)}$, eligibility & fallback | `MrcLbSelector::ChoosePrbTag()` (`mrc-lb-selector.cc`) |
| §4.3, Eq. (4) | Online cold-start binding, persistent-QP mapping reuse (`--onlineCacheMode=qp`), lexicographic `(t_send, tx_seq)` ordering, same-port advance of $(t_e^{\mathrm{obs}}, \sigma_e^{\mathrm{obs}})$ preventing $A\to B\to A$ rollback | `MrcLbSelector::BindOrUpdateFromTag()` (`mrc-lb-selector.cc`) |
| §4.4, Eq. (5) | Hierarchical byte accounting $\sum_e q_e = L|\mathcal{S}|$ and $\sum_p Q_p + L|\mathcal{S}_{\mathrm{unb}}| = L|\mathcal{S}|$ across all 5 transitions (send, initial bind, rebind migration, ACK/NACK release, RTO release) | `OnPacketSent()`, `BindOrUpdateFromTag()`, `ReleaseSeq()`, `ConservationErrorBytes()` (`mrc-lb-selector.cc`) |
| §4.5, Eqs. (6)–(11) | Propagation-delay offset $\Delta_x^{\mathrm{prop}}$, 32-ACK incast guard, EV weight updates, single-pass sibling scan & cached $q_p^{\mathrm{ex}}$, decoupled rate ceiling $w_p^{\mathrm{tgt}}=\min(w_p^{\max}, r_{\mathrm{ref}}/\hat{r}_p^{\mathrm{q}})$ | `RefreshUplinkCachedMinEv()`, `UpdatePrbTagAck()`, `OnDataNack()` (`mrc-lb-selector.cc`) |
| §4.6, Alg. 2, Eq. (12) | Silent blackhole timeout handler: send-timestamp sibling liveness (`lastAckSendTsNs > rtoSentNs`), $Q_p > q_e$ check, exponential pause backoff | `MrcLbSelector::OnRtxTimeout()` (`mrc-lb-selector.cc`) |
| §5.2–5.3, Tables 4–5 | $O(1)$ intrusive doubly-linked lists per EV and per uplink (`hw_o1`, `exact_o1`, `legacy`) and logical state-read counters | `LinkSeqIntoEv()`, `UnlinkSeqFromEv()`, `LinkSeqIntoUplink()`, `UnlinkSeqFromUplink()` (`mrc-lb-selector.cc`) |
| §5.1, §7.5, Table 14 | 64-bit `SETH` SACK bitmap with signed 16-bit offset, threshold-triggered coalescing (`--sackEveryK`), and cold-start `BTH.AR` (`--coldAckReq`) | `mrc-transport.cc` |
| §6.1 | Unique-byte NSCC ACK crediting (late per-packet ACK after cumulative/SACK release does not double-credit `cwnd`) | `UpdateCcOnAck()` (`mrc-transport.cc`) |

---

## 3. Policies & Ablation CLI Flags (`--policy`)

| Paper Name | CLI Flag(s) | Description |
|---|---|---|
| **PRB-Tag (`Full`)** | `--policy=prb_tag --prbDecoupleRate=1 --prbFastPathMode=hw_o1` | Full online two-level PRB-Tag (6-bit port ID + 2-bit rate code) |
| **ID-Only** | `--policy=prb_tag_online --prbDecoupleRate=1 --prbFastPathMode=hw_o1` | Uses 6-bit port ID only; ignores 2-bit rate code |
| **Tier1-Only** | `--policy=prb_tag --prbDisableTier2=1` | Keeps 1-byte feedback, Level-1 uplink scheduling, and CC; replaces Level-2 EV scoring & sibling isolation with round-robin on $p^*$ |
| **EV-Only** | `--policy=prb_ev_only` | Flat Level-2 EV scoring across all $N$ EVs without port grouping, tag, or sibling state |
| **Preloaded** | `--policy=prb_tag_preloaded` | Warm-start ablation initialized with exact EV-to-uplink mapping |
| **Cold / Static** | `--onlineCacheMode=off` / `--prbDynamicRebind=0` | Collective reuse (`W4b`) and ECMP remapping (`B1`–`B4`) ablations |
| **WCMP** | `--policy=wcmp_phys` | Physical-rate weighted ECMP (with NSCC / Fixed) |
| **REPS** | `--policy=reps_official` | Circular-buffer REPS with freezing mode |
| **R-64B / R-MTU / R-Trig** | `--policy=rondo --rondoProbeMode={periodic_64b,mtu_rate,mtu_trigger} --rondoProbeQMax=4` | Rondo variants with ARCC and unified 4-packet low-priority probe queue |
| **LAPS** | `--policy=laps_joint --ccMode=laps --lapsBeta=0.15` | OWD-based softmax EV selection with ECN-free AIMD/HAI controller |
| **ConWeave / CONGA / LetFlow / DFS** | `--policy={conweave,conga_tag,letflow,dfs_int}` | Switch-side and multi-hop INT load-balancing baselines |

---

## 4. Automated Verification Suite (25 C++ + 6 Python Unit Tests)

Running `./scripts/setup_ns3.sh` builds and executes all 31 automated tests:

### C++ White-Box Unit Tests (`prb-mrc/test/prb-mrc-tests.h`)
1. `TestDuplicateAndStaleNackSuppression` — Stale/duplicate NACK suppression
2. `TestDuplicateTrimmedNoNackOrPull` — Duplicate trimmed header handling
3. `TestDuplicateAckNoCcOrRttPollution` — Duplicate ACK isolation from CC/RTT state
4. `TestFullBlackholeDropsInFlightWireAndClassifiesTrimmed` — Physical bidirectional blackhole semantics
5. `TestPerGroupIndependentRingBarriersAndFlowIdCheck` — `W4b` per-group synchronous barrier integrity
6. `TestLapsNackParityAndUniqueDelivery` — LAPS NACK handling and unique byte delivery
7. `TestReorderedLateAckAfterCumAckAcceptedOnce` — Late per-packet ACK accepted once after cumulative ACK
8. `TestFullOnlineColdStartPortAndRateCode` — Online 1-byte tag decoding and cold-start binding
9. `TestPersistentQpAndNicSharedCacheWithAggCoreIsolation` — Persistent-QP and NIC-shared cache isolation
10. `TestDecoupledRateCeilingAvoidsDoubleCounting` — Decoupled rate ceiling $\min(w_p^{\max}, r_{\mathrm{ref}}/\hat{r}_p^{\mathrm{q}})$
11. `TestO1FastPathBitExactParityAndZeroSeqScan` — Bit-exact parity between `exact_o1` and `legacy`, plus zero sequence scans in `hw_o1`
12. `TestFaithfulLapsToN2026OwdEcnFreeAndActiveProbing` — LAPS OWD baseline, ECN-free CC, and probing
13. `TestFaithfulRondoLowPriorityProbeAndPerEvBaseline` — Rondo low-priority probe queue and per-EV RTT baseline
14. `TestDynamicEcmpRebindingAndExactPrePostAccounting` — Dynamic rebinding and 0 B conservation across migration
15. `TestSendTimestampLivenessGuardAgainstDelayedReverseAck` — Send-timestamp liveness guard under reverse-path ACK delay
16. `TestCoalescedSackBitmapAndColdAckReq` — Threshold-triggered SACK coalescing + `BTH.AR`
17. `TestRondoSec422MtuRateProbingAndProbeDropThreshold` — Rondo MTU probing and switch probe-queue drop threshold
18. `TestOcpMrc64BitSackOffsetSlidingWindow` — 64-bit `SETH` SACK sliding window over $B=256$
19. `TestAbaEcmpRebindRollbackPrevention` — Prevention of out-of-order $A\to B\to A$ binding rollbacks
20. `TestTier1OnlyDisablesIntraPortEvDifferentiation` — `Tier1-Only` ablation semantics
21. `TestSameTimestampTxSeqOrderingAndTieBreaking` — Lexicographic `(t_send, tx_seq)` ordering under same-tick sends
22. `TestEvOnlyStrictTagInvarianceAndZeroPortLeakage` — `EV-Only` ablation tag invariance
23. `TestRondoMtuTriggerWindowStateMachine` — `R-MTU-trigger` probing state machine
24. `TestFiveTransitionByteConservationAndO1HeadInvariant` — 5-transition byte conservation and $O(1)$ head timestamp invariant
25. `TestNsccZeroDuplicateAckCreditAndUnifiedProbeQueue` — Unique-byte NSCC ACK crediting and unified `--rondoProbeQMax=4` across all Rondo modes

### Python Audit-Gate Unit Tests (`scripts/test_audit_gate.py`)
6 unit tests verifying that the experiment runner strictly rejects runs with non-zero exit codes, incomplete flows, non-zero byte conservation error, non-zero E2E delivery error, MRC out-of-window drops, switch queue drops, or inconsistent `rtx == 0 => dup_acks == 0` invariants, and excludes failed runs from summary tables.
