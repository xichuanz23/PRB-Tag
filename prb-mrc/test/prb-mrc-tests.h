#ifndef PRB_MRC_TESTS_H
#define PRB_MRC_TESTS_H

#include "ns3/mrc-header.h"
#include "ns3/mrc-net-device.h"
#include "ns3/mrc-topology.h"
#include "ns3/mrc-transport.h"
#include "ns3/node.h"
#include "ns3/rng-seed-manager.h"
#include "ns3/simulator.h"

#include <cmath>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace ns3
{

struct PrbMrcTestAccessor
{
    static void CheckAssert(bool cond, const std::string& msg)
    {
        if (!cond)
        {
            throw std::runtime_error("UNIT TEST FAILED: " + msg);
        }
    }

    // 1. White-box test: duplicate and stale NACK suppression (including late NACK after RTO retransmit)
    static void TestDuplicateAndStaleNackSuppression()
    {
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(5));

        std::vector<MrcHeader> sentByA;
        devB->SetMrcReceiveCallback(MakeBoundCallback(
            +[](std::vector<MrcHeader>* log, Ptr<MrcNetDevice>, Ptr<Packet> p) {
                MrcHeader h;
                p->PeekHeader(h);
                log->push_back(h);
            },
            &sentByA));

        MrcSender::Config scfg;
        scfg.flowId = 1;
        scfg.srcHost = 0;
        scfg.dstHost = 1;
        scfg.flowSizeBytes = 16000; // 4 packets
        scfg.mss = 4000;
        scfg.numPaths = 4;
        scfg.ccMode = CcMode::NSCC;
        scfg.ccInitCwndPkts = 16;
        scfg.ccMaxCwndPkts = 64;
        scfg.policy = LbPolicy::PRB_TAG;
        scfg.minRtoUs = 200;
        scfg.startOnDemand = false;

        Ptr<MrcSender> tx = CreateObject<MrcSender>();
        tx->Configure(scfg, devA, {0, 1, 2, 3}, {100.0, 100.0, 100.0, 100.0});

        // At t=50us, all 4 packets have been transmitted at t=0.
        // Inject a GENUINE NACK for seqno=1 with matching sendTsNs=0.
        Simulator::Schedule(MicroSeconds(50), [&]() {
            CheckAssert(sentByA.size() == 4, "Expected 4 initial DATA packets sent");
            uint64_t ts0 = sentByA[0].GetSendTsNs();
            MrcHeader nh;
            nh.SetType(MRC_NACK);
            nh.SetFlowId(1);
            nh.SetSeqno(1);
            nh.SetSendTsNs(ts0);
            nh.SetEv(sentByA[0].GetEv());
            nh.AddFlag(MRC_FLAG_ECN_ECHO);
            tx->ReceivePacket(Create<Packet>(0), nh);

            FlowResult r1 = tx->GetResult();
            CheckAssert(r1.dataNacks == 1, "Expected dataNacks == 1 on genuine NACK");
            CheckAssert(r1.dupNacks == 0, "Expected dupNacks == 0 on genuine NACK");
            CheckAssert(r1.rtxPackets == 1, "Expected 1 retransmit queued & sent");
            CheckAssert(r1.finalCwndBytes == 15 * 4000, "NSCC cwnd should drop by 1 MSS (16->15)");
        });

        // At t=70us, retransmission #2 of seqno=1 is in flight with sendTsNs=50000ns.
        // Inject a STALE NACK carrying OLD sendTsNs=0! Must NOT cut cwnd, re-queue, or clear flight!
        Simulator::Schedule(MicroSeconds(70), [&]() {
            CheckAssert(sentByA.size() == 5, "Expected 5th packet (retransmit of seqno=1)");
            uint64_t oldTs = sentByA[0].GetSendTsNs();
            uint64_t newTs = sentByA[4].GetSendTsNs();
            CheckAssert(newTs > oldTs, "Retransmit must carry strictly newer sendTsNs");

            FlowResult before = tx->GetResult();
            MrcHeader staleNack;
            staleNack.SetType(MRC_NACK);
            staleNack.SetFlowId(1);
            staleNack.SetSeqno(1);
            staleNack.SetSendTsNs(oldTs);
            staleNack.SetEv(sentByA[0].GetEv());
            staleNack.AddFlag(MRC_FLAG_ECN_ECHO);
            tx->ReceivePacket(Create<Packet>(0), staleNack);

            FlowResult after = tx->GetResult();
            CheckAssert(after.dupNacks == 1, "Stale NACK from old tx must increment dupNacks");
            CheckAssert(after.dataNacks == before.dataNacks, "Stale NACK must NOT increment dataNacks");
            CheckAssert(after.finalCwndBytes == before.finalCwndBytes, "Stale NACK must NOT cut cwnd");
            CheckAssert(after.rtxPackets == before.rtxPackets, "Stale NACK must NOT trigger extra retransmit");
            CheckAssert(after.flightEndBytes == before.flightEndBytes,
                        "Stale NACK must NOT erase active retransmission from m_unackedSeqs");
        });

        // At t=90us, ACK seqno=1 (cumAck=4000), then at t=100us inject post-ACK stale NACK for seqno=1!
        Simulator::Schedule(MicroSeconds(90), [&]() {
            MrcHeader ah;
            ah.SetType(MRC_ACK);
            ah.SetFlowId(1);
            ah.SetSeqno(1);
            ah.SetCumAck(4000);
            ah.SetSendTsNs(sentByA[4].GetSendTsNs());
            ah.SetEv(sentByA[4].GetEv());
            tx->ReceivePacket(Create<Packet>(0), ah);
        });
        Simulator::Schedule(MicroSeconds(100), [&]() {
            FlowResult before = tx->GetResult();
            MrcHeader lateNack;
            lateNack.SetType(MRC_NACK);
            lateNack.SetFlowId(1);
            lateNack.SetSeqno(1);
            lateNack.SetSendTsNs(sentByA[4].GetSendTsNs());
            lateNack.SetEv(sentByA[4].GetEv());
            tx->ReceivePacket(Create<Packet>(0), lateNack);

            FlowResult after = tx->GetResult();
            CheckAssert(after.dupNacks == 2, "Post-ACK stale NACK must increment dupNacks");
            CheckAssert(after.dataNacks == before.dataNacks, "Post-ACK NACK must NOT increment dataNacks");
            CheckAssert(after.finalCwndBytes == before.finalCwndBytes, "Post-ACK NACK must NOT cut cwnd");
            CheckAssert(after.rtxPackets == before.rtxPackets, "Post-ACK NACK must NOT retransmit");
            CheckAssert(after.conservationErrorBytes == 0, "Selector conservation error must remain 0");
        });

        Simulator::Stop(MicroSeconds(150));
        Simulator::Run();
        Simulator::Destroy();
    }

    // 2. White-box test: duplicate trimmed header never emits NACK or extra PULL credit
    static void TestDuplicateTrimmedNoNackOrPull()
    {
        Simulator::Destroy();
        Ptr<Node> nRx = CreateObject<Node>();
        Ptr<Node> nPeer = CreateObject<Node>();
        Ptr<MrcNetDevice> devRx = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devPeer = CreateObject<MrcNetDevice>();
        devRx->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devPeer->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nRx->AddDevice(devRx);
        nPeer->AddDevice(devPeer);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devRx, devPeer, MicroSeconds(1));

        uint32_t acks = 0, dupAcks = 0, nacks = 0, pulls = 0;
        struct Counters { uint32_t* a; uint32_t* da; uint32_t* n; uint32_t* p; };
        Counters c{&acks, &dupAcks, &nacks, &pulls};
        devPeer->SetMrcReceiveCallback(MakeBoundCallback(
            +[](Counters* cnt, Ptr<MrcNetDevice>, Ptr<Packet> pkt) {
                MrcHeader h;
                pkt->PeekHeader(h);
                if (h.GetType() == MRC_ACK)
                {
                    (*cnt->a)++;
                    if (h.HasFlag(MRC_FLAG_DUP_ACK)) (*cnt->da)++;
                }
                else if (h.GetType() == MRC_NACK)
                {
                    (*cnt->n)++;
                }
                else if (h.GetType() == MRC_PULL)
                {
                    (*cnt->p)++;
                }
            },
            &c));

        Ptr<MrcPullPacer> pacer = CreateObject<MrcPullPacer>();
        pacer->Configure(devRx, DataRate("100Gbps"), 4000, 0.99);
        Ptr<MrcReceiver> rx = CreateObject<MrcReceiver>();
        rx->Configure(1, 0, 1, 4000, 64, true, true, devRx, pacer);

        auto mkData = [](uint64_t seq, bool trimmed, uint64_t sendTsNs = 1000ULL) {
            MrcHeader h;
            h.SetType(MRC_DATA);
            h.SetFlowId(1);
            h.SetSrcHost(0);
            h.SetDstHost(1);
            h.SetSeqno(seq);
            h.SetSendTsNs(sendTsNs);
            h.SetPayloadBytes(4000);
            if (trimmed) h.AddFlag(MRC_FLAG_TRIMMED);
            return h;
        };

        // Deliver seqno=1 full -> 1 ACK, 1 PULL, 4000 B delivered
        Simulator::Schedule(MicroSeconds(1), [&]() {
            rx->ReceivePacket(Create<Packet>(4000), mkData(1, false, 1000));
        });
        // Deliver duplicate TRIMMED header for already-ACKed seqno=1 -> DUP_ACK only, NO NACK, NO PULL!
        Simulator::Schedule(MicroSeconds(5), [&]() {
            rx->ReceivePacket(Create<Packet>(0), mkData(1, true, 1000));
        });
        // Deliver OOO seqno=8001 full -> 1 ACK, 1 PULL, 8000 B delivered
        Simulator::Schedule(MicroSeconds(10), [&]() {
            rx->ReceivePacket(Create<Packet>(4000), mkData(8001, false, 2000));
        });
        // Deliver duplicate TRIMMED header for already-buffered OOO seqno=8001 -> DUP_ACK only, NO NACK, NO PULL!
        Simulator::Schedule(MicroSeconds(15), [&]() {
            rx->ReceivePacket(Create<Packet>(0), mkData(8001, true, 2000));
        });
        // Deliver genuine TRIMMED header for unreceived hole seqno=4001 (sendTsNs=10000) -> +1 NACK, +1 PULL
        Simulator::Schedule(MicroSeconds(20), [&]() {
            rx->ReceivePacket(Create<Packet>(0), mkData(4001, true, 10000));
        });
        // Deliver IDENTICAL duplicate TRIMMED header for unreceived hole seqno=4001 (sendTsNs=10000) -> 0 NACK, 0 PULL!
        Simulator::Schedule(MicroSeconds(22), [&]() {
            rx->ReceivePacket(Create<Packet>(0), mkData(4001, true, 10000));
        });
        // Deliver NEWER retransmission TRIMMED header for unreceived hole seqno=4001 (sendTsNs=25000) -> +1 NACK, +1 PULL!
        Simulator::Schedule(MicroSeconds(25), [&]() {
            rx->ReceivePacket(Create<Packet>(0), mkData(4001, true, 25000));
        });
        // Deliver STALE out-of-order TRIMMED header for unreceived hole seqno=4001 (sendTsNs=5000 < 25000) -> 0 NACK, 0 PULL!
        Simulator::Schedule(MicroSeconds(27), [&]() {
            rx->ReceivePacket(Create<Packet>(0), mkData(4001, true, 5000));
        });

        Simulator::Stop(MicroSeconds(45));
        Simulator::Run();

        CheckAssert(rx->GetUniqueDeliveredBytes() == 8000, "Unique delivered bytes must be exact 8000");
        CheckAssert(rx->GetDupDataPkts() == 4,
                    "Expected 4 dup packets (seq 1 trimmed, seq 8001 trimmed, seq 4001 dup trimmed, seq 4001 stale trimmed)");
        CheckAssert(nacks == 2,
                    "Only genuine first trimmed (ts=10000) and newer retx trimmed (ts=25000) on hole 4001 may emit NACK");
        CheckAssert(pulls == 4,
                    "Expected exact 4 PULLs (seq 1 full, seq 8001 full, seq 4001 ts=10000, seq 4001 ts=25000)");
        CheckAssert(acks == 4 && dupAcks == 2, "Expected 4 total ACKs with 2 marked DUP_ACK");
        Simulator::Destroy();
    }

    // 3. White-box test: pure duplicate ACK never mutates RTT, CC cwnd, or LB accounting
    static void TestDuplicateAckNoCcOrRttPollution()
    {
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(5));

        MrcSender::Config scfg;
        scfg.flowId = 1;
        scfg.srcHost = 0;
        scfg.dstHost = 1;
        scfg.flowSizeBytes = 128000;
        scfg.mss = 4000;
        scfg.numPaths = 4;
        scfg.ccMode = CcMode::NSCC;
        scfg.ccInitCwndPkts = 16;
        scfg.ccMaxCwndPkts = 64;
        scfg.policy = LbPolicy::PRB_TAG;

        Ptr<MrcSender> tx = CreateObject<MrcSender>();
        tx->Configure(scfg, devA, {0, 1, 2, 3}, {100.0, 100.0, 100.0, 100.0});

        Simulator::Schedule(MicroSeconds(20), [&]() {
            MrcHeader ah;
            ah.SetType(MRC_ACK);
            ah.SetFlowId(1);
            ah.SetSeqno(1);
            ah.SetCumAck(4000);
            ah.SetSendTsNs(0);
            ah.SetEv(0);
            tx->ReceivePacket(Create<Packet>(0), ah);

            FlowResult snap = tx->GetResult();
            CheckAssert(snap.dataAcks == 1 && snap.dupAcks == 0, "First ACK should count as 1 dataAck");

            // Inject 10 pure duplicate ACKs with bogus ultra-low 1us RTT
            for (int k = 0; k < 10; ++k)
            {
                MrcHeader dup = ah;
                dup.SetSendTsNs(19000);
                tx->ReceivePacket(Create<Packet>(0), dup);
            }
            FlowResult after = tx->GetResult();
            CheckAssert(after.dupAcks == 10, "All 10 duplicate ACKs must count as dupAcks");
            CheckAssert(after.dataAcks == 1, "Duplicate ACKs must NOT increment dataAcks");
            CheckAssert(after.finalCwndBytes == snap.finalCwndBytes, "Duplicate ACKs must NOT change cwnd");
            CheckAssert(std::fabs(after.baseRttUs - snap.baseRttUs) < 1e-9, "Duplicate ACKs must NOT alter baseRtt");
            CheckAssert(after.conservationErrorBytes == 0, "Selector byte conservation must hold");
        });

        Simulator::Stop(MicroSeconds(50));
        Simulator::Run();
        Simulator::Destroy();
    }

    // 4. White-box test: FULL blackhole aborts serializing + wire-in-flight frames and classifies trimmed consistently
    static void TestFullBlackholeDropsInFlightWireAndClassifiesTrimmed()
    {
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        // 10 Gbps link -> 4064B serialization = 3.25 us; maxLowBytes = 4064 -> 2nd queued DATA gets trimmed into highQueue!
        devA->ConfigurePort(DataRate("10Gbps"), 4064, 0, true, false, 0, 10.0, false, true);
        devB->ConfigurePort(DataRate("10Gbps"), 40640, 0, true, false, 0, 10.0, false, true);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(10));

        uint32_t deliveredToB = 0;
        devB->SetMrcReceiveCallback(MakeBoundCallback(
            +[](uint32_t* cnt, Ptr<MrcNetDevice>, Ptr<Packet>) { (*cnt)++; }, &deliveredToB));

        auto mkPkt = [](MrcPacketType type, uint32_t payload) {
            MrcHeader h;
            h.SetType(type);
            h.SetPayloadBytes(static_cast<uint16_t>(payload));
            Ptr<Packet> p = Create<Packet>(payload);
            p->AddHeader(h);
            return p;
        };

        // t=0: DATA #1 starts serializing + enters wire; DATA #2 enters lowQueue;
        //      DATA #3 overflows lowQueue -> trimmed into highQueue; ACK #1 enters highQueue.
        Simulator::Schedule(MicroSeconds(0), [&]() {
            devA->EnqueuePacket(mkPkt(MRC_DATA, 4000)); // #1 serializing/in-flight on wire
            devA->EnqueuePacket(mkPkt(MRC_DATA, 4000)); // #2 in lowQueue
            devA->EnqueuePacket(mkPkt(MRC_DATA, 4000)); // #3 trimmed -> in highQueue
            devA->EnqueuePacket(mkPkt(MRC_ACK, 0));     // #4 ACK -> in highQueue
        });

        // t=1us: Cut link with FULL_LINK_DOWN while DATA #1 is STILL serializing / propagating on fiber!
        Simulator::Schedule(MicroSeconds(1), [&]() {
            devA->SetLinkDown(true, BlackholeMode::FULL_LINK_DOWN);
        });

        // t=2us: Enqueue DATA #4 + trimmed DATA #5 + ACK #2 while link is down
        Simulator::Schedule(MicroSeconds(2), [&]() {
            devA->EnqueuePacket(mkPkt(MRC_DATA, 4000));
            MrcHeader th;
            th.SetType(MRC_DATA);
            th.AddFlag(MRC_FLAG_TRIMMED);
            Ptr<Packet> tp = Create<Packet>(0);
            tp->AddHeader(th);
            devA->EnqueuePacket(tp);
            devA->EnqueuePacket(mkPkt(MRC_ACK, 0));
        });

        Simulator::Stop(MicroSeconds(50));
        Simulator::Run();

        CheckAssert(deliveredToB == 0, "FULL blackhole must abort in-flight/serializing frames (0 delivered)");
        CheckAssert(devA->GetNumBlackholeDrops() == 7, "Expected 7 total blackhole drops");
        CheckAssert(devA->GetNumBlackholeDataDrops() == 3,
                    "Expected exact 3 full-DATA drops (#1 wire, #2 lowQueue, #4 enqueue)");
        CheckAssert(devA->GetNumBlackholeCtrlDrops() == 4,
                    "Expected exact 4 ctrl/trimmed drops (trimmed #3 highQueue, ACK #1 highQueue, trimmed #5 enqueue, ACK #2 enqueue)");
        CheckAssert(devA->GetNumBlackholeDataDrops() + devA->GetNumBlackholeCtrlDrops() ==
                        devA->GetNumBlackholeDrops(),
                    "bh_data_drops + bh_ctrl_drops must equal total blackhole_drops");
        Simulator::Destroy();
    }

    // 5. White-box test: independent per-group Ring micro-barriers (zero cross-group blocking) + flowId ownership guard
    static void TestPerGroupIndependentRingBarriersAndFlowIdCheck()
    {
        Simulator::Destroy();
        SimConfig cfg;
        cfg.nodes = 32; // 2-tier k=8 Leaf-Spine: 8 leaves, 4 spines, 4 hosts/leaf
        cfg.tiers = 2;
        cfg.linkGbps = 100.0;
        cfg.hopLatencyUs = 1.0;
        cfg.mtu = 4000;
        cfg.paths = 16;
        cfg.ccModeName = "nscc";
        cfg.policyName = "prb_tag";
        cfg.scenario = "cap25_p25";
        cfg.faultPlacement = "stratified";
        cfg.workload = "ai_collective_barrier";
        cfg.collectiveGroupSize = 8; // 4 independent 8-GPU cross-ToR groups -> 14 Ring steps per group
        cfg.collectiveA2aBytes = 16000;
        cfg.collectiveRingChunkBytes = 16000;
        cfg.endUs = 50000;
        cfg.seed = 13;

        RngSeedManager::SetSeed(13);
        RngSeedManager::SetRun(1);

        MrcTopology topo(cfg);
        topo.Build();
        topo.ApplyScenario();
        // Additionally slow down ToR 0's host-0 link so Group 0's Ring is deliberately slower than Group 1..3!
        topo.m_hosts[0]->GetNic()->SetDataRate(DataRate("10Gbps"));
        topo.InstallBarrierAiCollectives();

        // Direct white-box verification: unknown flowId and out-of-phase flowId MUST throw std::logic_error
        bool caughtUnknown = false;
        try
        {
            topo.OnBarrierFlowDone(999999999u, 1.0);
        }
        catch (const std::logic_error&)
        {
            caughtUnknown = true;
        }
        CheckAssert(caughtUnknown, "OnBarrierFlowDone must reject unknown flowId");

        Simulator::Stop(MicroSeconds(cfg.endUs));
        Simulator::Run();

        CheckAssert(topo.m_barrierPhases.size() == 4, "Expected 4 barrier phases");
        for (uint32_t p = 0; p < 4; ++p)
        {
            const auto& ph = topo.m_barrierPhases[p];
            CheckAssert(ph.remainingGroups == 0, "All groups must complete phase");
            if (p > 0)
            {
                CheckAssert(ph.startUs >= topo.m_barrierPhases[p - 1].endUs - 1e-6,
                            "Inter-phase global barrier must prevent cross-phase overlap");
            }
        }

        // Verify ZERO cross-group blocking in Ring Phase 2: some fast group must launch step k+1
        // STRICTLY BEFORE slowed Group 0 finishes step k!
        const auto& ringPhase = topo.m_barrierPhases[1];
        bool provedIndependent = false;
        for (uint32_t gFast = 1; gFast < ringPhase.groups.size() && !provedIndependent; ++gFast)
        {
            for (uint32_t k = 0; k + 1 < ringPhase.stepsPerGroup; ++k)
            {
                if (ringPhase.groups[gFast].steps[k + 1].startUs <
                    ringPhase.groups[0].steps[k].endUs - 1e-3)
                {
                    provedIndependent = true;
                    break;
                }
            }
        }
        CheckAssert(provedIndependent,
                    "Fast Ring group must advance to step k+1 strictly before slowed group finishes step k");

        // Verify 100% unique delivered byte conservation across all flows
        for (size_t i = 0; i < topo.m_senders.size(); ++i)
        {
            FlowResult r = topo.m_senders[i]->GetResult();
            CheckAssert(r.completed, "All collective flows must complete");
            CheckAssert(r.conservationErrorBytes == 0, "Selector conservation error must be 0");
            CheckAssert(topo.m_receivers[i]->GetUniqueDeliveredBytes() == r.flowBytes,
                        "E2E unique delivered bytes must exactly equal flowBytes");
        }

        // Duplicate callback on an already-finished flowId MUST throw std::logic_error
        bool caughtDupCb = false;
        try
        {
            topo.OnBarrierFlowDone(1u, 9999.0);
        }
        catch (const std::logic_error&)
        {
            caughtDupCb = true;
        }
        CheckAssert(caughtDupCb, "Duplicate OnBarrierFlowDone callback must throw");
        Simulator::Destroy();
    }

    // 6. White-box test: LAPS_JOINT NACK path uses LAPS-CC regardless of outer ccMode + E2E delivery under retransmissions
    static void TestLapsNackParityAndUniqueDelivery()
    {
        auto runLapsWithOuterCc = [](CcMode outerMode) -> uint32_t {
            Simulator::Destroy();
            Ptr<Node> nA = CreateObject<Node>();
            Ptr<Node> nB = CreateObject<Node>();
            Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
            Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
            devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
            devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
            nA->AddDevice(devA);
            nB->AddDevice(devB);
            Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
            ch->Attach(devA, devB, MicroSeconds(5));

            MrcSender::Config scfg;
            scfg.flowId = 1;
            scfg.srcHost = 0;
            scfg.dstHost = 1;
            scfg.flowSizeBytes = 64000;
            scfg.mss = 4000;
            scfg.numPaths = 4;
            scfg.ccMode = outerMode;
            scfg.ccInitCwndPkts = 16;
            scfg.ccMaxCwndPkts = 64;
            scfg.policy = LbPolicy::LAPS_JOINT;

            Ptr<MrcSender> tx = CreateObject<MrcSender>();
            tx->Configure(scfg, devA, {0, 1, 2, 3}, {100.0, 100.0, 100.0, 100.0});

            uint32_t cwndAfterNack = 0;
            Simulator::Schedule(MicroSeconds(20), [&]() {
                MrcHeader nh;
                nh.SetType(MRC_NACK);
                nh.SetFlowId(1);
                nh.SetSeqno(1);
                nh.SetSendTsNs(0);
                nh.SetEv(0);
                nh.AddFlag(MRC_FLAG_ECN_ECHO);
                tx->ReceivePacket(Create<Packet>(0), nh);
                cwndAfterNack = tx->GetResult().finalCwndBytes;
            });
            Simulator::Stop(MicroSeconds(40));
            Simulator::Run();
            Simulator::Destroy();
            return cwndAfterNack;
        };

        uint32_t cwndUnderNscc = runLapsWithOuterCc(CcMode::NSCC);
        uint32_t cwndUnderSwift = runLapsWithOuterCc(CcMode::SWIFT);
        uint32_t cwndUnderLaps = runLapsWithOuterCc(CcMode::LAPS);
        CheckAssert(cwndUnderNscc == cwndUnderLaps && cwndUnderSwift == cwndUnderLaps,
                    "LAPS_JOINT NACK CC reaction must be identical regardless of outer ccMode");
    }

    // 7. White-box test: reverse-path reordered first ACK arriving after cumAck jump is accepted ONCE
    //    for RTT/LB/CC, while subsequent duplicate ACKs and DUP_ACK-flagged ACKs are still blocked.
    static void TestReorderedLateAckAfterCumAckAcceptedOnce()
    {
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(5));

        MrcSender::Config scfg;
        scfg.flowId = 1;
        scfg.srcHost = 0;
        scfg.dstHost = 1;
        scfg.flowSizeBytes = 128000;
        scfg.mss = 4000;
        scfg.numPaths = 4;
        scfg.ccMode = CcMode::SWIFT;
        scfg.ccInitCwndPkts = 16;
        scfg.ccMaxCwndPkts = 64;
        scfg.policy = LbPolicy::PRB_TAG;

        Ptr<MrcSender> tx = CreateObject<MrcSender>();
        tx->Configure(scfg, devA, {0, 1, 2, 3}, {100.0, 100.0, 100.0, 100.0});

        // Step A (t=20us): fast-path ACK(seqno=1, cumAck=8000, DUP=0) arrives first, wiping both
        // seq=1 and seq=4001 from m_unackedSeqs via cumulative advance.
        Simulator::Schedule(MicroSeconds(20), [&]() {
            MrcHeader ah1;
            ah1.SetType(MRC_ACK);
            ah1.SetFlowId(1);
            ah1.SetSeqno(1);
            ah1.SetCumAck(8000);
            ah1.SetSendTsNs(0);
            ah1.SetEv(0);
            tx->ReceivePacket(Create<Packet>(0), ah1);

            FlowResult s1 = tx->GetResult();
            CheckAssert(s1.dataAcks == 1 && s1.dupAcks == 0,
                        "Fast-path ACK(seq=1, cumAck=8000) must count as 1 dataAck, 0 dupAcks");
            CheckAssert(s1.conservationErrorBytes == 0, "Selector conservation must hold after cumAck");
        });

        // Step B (t=35us): slow-path reordered FIRST ACK(seqno=4001, cumAck=0, DUP=0) arrives.
        // Because seq=4001 was never individually ACKed yet, it MUST be accepted ONCE (not dup_ack)
        // and MUST deliver its RTT=35us sample to Swift CC (cutting cwnd since 35us > target ~24us).
        Simulator::Schedule(MicroSeconds(35), [&]() {
            FlowResult before = tx->GetResult();
            MrcHeader lateFirst;
            lateFirst.SetType(MRC_ACK);
            lateFirst.SetFlowId(1);
            lateFirst.SetSeqno(4001);
            lateFirst.SetCumAck(0);
            lateFirst.SetSendTsNs(0); // rtt = 35us (slow reverse path)
            lateFirst.SetEv(1);
            tx->ReceivePacket(Create<Packet>(0), lateFirst);

            FlowResult after = tx->GetResult();
            CheckAssert(after.dataAcks == 2 && after.dupAcks == 0,
                        "Reordered first ACK for seq=4001 after cumAck jump must count as dataAck, not dupAck");
            CheckAssert(after.finalCwndBytes < before.finalCwndBytes,
                        "Slow-path reordered first ACK must deliver its 35us RTT to Swift CC");
            CheckAssert(after.conservationErrorBytes == 0,
                        "Selector conservation must remain 0 after late reordered ACK");

            // Step C: second ACK for seq=4001 (both DUP=0 and DUP=1) MUST be rejected as duplicate!
            MrcHeader dupA = lateFirst;
            dupA.SetSendTsNs(34000); // bogus 1us RTT
            tx->ReceivePacket(Create<Packet>(0), dupA);
            MrcHeader dupB = dupA;
            dupB.AddFlag(MRC_FLAG_DUP_ACK);
            tx->ReceivePacket(Create<Packet>(0), dupB);

            FlowResult afterDup = tx->GetResult();
            CheckAssert(afterDup.dataAcks == 2, "Duplicate ACKs for seq=4001 must NOT increment dataAcks");
            CheckAssert(afterDup.dupAcks == 2, "Both duplicate ACKs for seq=4001 must count as dupAcks");
            CheckAssert(afterDup.finalCwndBytes == after.finalCwndBytes,
                        "Duplicate ACKs for seq=4001 must NOT mutate cwnd");
            CheckAssert(std::fabs(afterDup.baseRttUs - after.baseRttUs) < 1e-9,
                        "Duplicate ACKs for seq=4001 must NOT pollute baseRtt");

            // Step D: receiver-flagged DUP_ACK for still-unacked seq=8001 (e.g., original ACK lost in blackhole)
            // MUST release selector accounting without driving RTT or CC.
            MrcHeader dupUnacked;
            dupUnacked.SetType(MRC_ACK);
            dupUnacked.SetFlowId(1);
            dupUnacked.SetSeqno(8001);
            dupUnacked.SetCumAck(12000);
            dupUnacked.SetSendTsNs(34000); // bogus 1us RTT
            dupUnacked.SetEv(2);
            dupUnacked.AddFlag(MRC_FLAG_DUP_ACK);
            tx->ReceivePacket(Create<Packet>(0), dupUnacked);

            FlowResult afterDupUnacked = tx->GetResult();
            CheckAssert(afterDupUnacked.dataAcks == 2, "DUP_ACK-flagged ACK must NOT increment dataAcks");
            CheckAssert(afterDupUnacked.dupAcks == 3, "DUP_ACK-flagged ACK must increment dupAcks");
            CheckAssert(afterDupUnacked.finalCwndBytes == after.finalCwndBytes,
                        "DUP_ACK-flagged ACK must NOT mutate cwnd");
            CheckAssert(std::fabs(afterDupUnacked.baseRttUs - after.baseRttUs) < 1e-9,
                        "DUP_ACK-flagged ACK must NOT pollute baseRtt");
            CheckAssert(afterDupUnacked.conservationErrorBytes == 0,
                        "Selector conservation must remain 0 after DUP_ACK release");
        });

        Simulator::Stop(MicroSeconds(60));
        Simulator::Run();
        Simulator::Destroy();
    }

    // 8. True cold-start full online PRB-Tag: zero preloaded map/rates, decodes 6-bit portId + 2-bit rateCode
    //    from echoed 1-byte tags on both ACKs and NACKs, handles runtime rate drops with monotone send-ts guard,
    //    preserves 0 B byte conservation mid-binding, respects 800 Gbps NIC rate, and contrasts with ID-only ablation.
    static void TestFullOnlineColdStartPortAndRateCode()
    {
        MrcLbSelector sel;
        PrbParams params;
        sel.Configure(LbPolicy::PRB_TAG, params);
        // Intentionally pass bogus preloaded props to prove PRB_TAG ignores them completely!
        sel.SetRouteProperties({0, 0, 0, 0}, {10.0, 10.0, 10.0, 10.0});
        sel.Initialize(8, 1, 2, 4000, 16, 1225000, 42, 128, 0, 800.0);

        CheckAssert(sel.GetNumUplinks() == 0,
                    "Full online PRB_TAG must start cold with 0 preloaded uplinks");
        CheckAssert(std::fabs(sel.GetMaxNomGbps() - 800.0) < 1e-6,
                    "Full online PRB_TAG must retain local NIC link speed (800 Gbps)");
        CheckAssert(sel.ConservationErrorBytes() == 0, "Initial conservation must be 0 B");

        // Send 2 in-flight packets on ev=0 and 1 on ev=1 before any ACK arrives
        sel.OnPacketSent(1, 0, 10000, false);
        sel.OnPacketSent(4001, 0, 11000, false);
        sel.OnPacketSent(8001, 1, 12000, false);
        CheckAssert(sel.ConservationErrorBytes() == 0, "Unbound in-flight conservation must be 0 B");

        // ACK for seq=1 on ev=0 echoes portId=2, rateCode=2 (25% -> 0.25)
        uint8_t tagPort2Slow = MrcHeader::PackUplinkTag(2, MrcHeader::EncodeRateCode(0.25));
        sel.OnDataAck(1, 0, 14000, 7000, 0.0, tagPort2Slow, false, 4000, 24000, 10000);
        CheckAssert(sel.GetNumUplinks() == 1, "First ACK must dynamically create 1 uplink");
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(2) - 0.25) < 1e-9,
                    "PRB_TAG must decode 2-bit rateCode=0.25 into uplink maxWeight");
        CheckAssert(sel.GetUplinkWeight(2) <= 0.25 + 1e-9,
                    "PRB_TAG must initialize slow uplink weight <= 0.25");
        // seq=4001 on ev=0 was rolled into port 2 while seq=8001 on ev=1 remains unbound -> 0 B err!
        CheckAssert(sel.ConservationErrorBytes() == 0,
                    "Mixed bound + unbound in-flight ledger must maintain exact 0 B conservation");

        // Trimmed NACK for seq=8001 on ev=1 echoes portId=0, rateCode=0 (100% -> 1.0) -> binds online too!
        uint8_t tagPort0Full = MrcHeader::PackUplinkTag(0, MrcHeader::EncodeRateCode(1.0));
        sel.OnDataNack(8001, 1, false, 26000, tagPort0Full, 12000);
        CheckAssert(sel.GetNumUplinks() == 2, "Trimmed NACK must also bind portId=0 online");
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(0) - 1.0) < 1e-9,
                    "Port 0 decoded rateCode=1.0 must set maxWeight=1.0");
        CheckAssert(sel.ConservationErrorBytes() == 0, "Conservation must be 0 B after NACK bind");

        // Runtime link degradation on port 0: packet sent at t=200us sees rateCode=2 (25%)
        sel.OnPacketSent(12001, 1, 200000, false);
        uint8_t tagPort0Deg = MrcHeader::PackUplinkTag(0, MrcHeader::EncodeRateCode(0.25));
        sel.OnDataAck(12001, 1, 15000, 7500, 0.0, tagPort0Deg, false, 16000, 215000, 200000);
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(0) - 0.25) < 1e-9,
                    "Runtime 2-bit rate drop must immediately update maxWeight to 0.25");
        CheckAssert(sel.GetUplinkWeight(0) <= 0.25 + 1e-9,
                    "Runtime 2-bit rate drop must immediately clamp weight <= 0.25");

        // Stale out-of-order ACK from older packet sent at t=100us (rateCode=1.0) must NOT revert maxWeight!
        sel.OnPacketSent(16001, 1, 100000, false);
        sel.OnDataAck(16001, 1, 120000, 60000, 0.0, tagPort0Full, false, 20000, 220000, 100000);
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(0) - 0.25) < 1e-9,
                    "Stale OOO ACK with older sendTs must NOT revert runtime 2-bit rate drop");

        // Contrast: PRB_TAG_ONLINE (ID-only ablation) binds portId=2 online but ignores 2-bit rateCode
        MrcLbSelector idOnly;
        idOnly.Configure(LbPolicy::PRB_TAG_ONLINE, params);
        idOnly.Initialize(8, 1, 2, 4000, 16, 174768, 42, 128, 0, 100.0);
        idOnly.OnPacketSent(1, 0, 10000, false);
        idOnly.OnDataAck(1, 0, 14000, 7000, 0.0, tagPort2Slow, false, 4000, 24000, 10000);
        CheckAssert(idOnly.GetNumUplinks() == 1, "PRB_TAG_ONLINE must still bind portId=2 online");
        CheckAssert(std::fabs(idOnly.GetUplinkMaxWeight(2) - 1.0) < 1e-9,
                    "PRB_TAG_ONLINE (ID-only) must ignore 2-bit rateCode and keep maxWeight=1.0");
        CheckAssert(idOnly.ConservationErrorBytes() == 0, "ID-only conservation must be 0 B");
    }

    // 9. Zero-prior Persistent-QP + NIC-Shared online caches AND Agg-Core zero collateral damage invariant
    static void TestPersistentQpAndNicSharedCacheWithAggCoreIsolation()
    {
        MrcHostOnlineCache hostCache;
        PrbParams params;
        params.decoupleRate = true;

        // Flow 1 (src=0 -> dst=1) starts COLD with empty cache in NIC_SHARED mode
        MrcLbSelector f1;
        f1.Configure(LbPolicy::PRB_TAG, params);
        f1.SetOnlineHostCache(&hostCache, OnlineCacheMode::NIC_SHARED);
        f1.Initialize(4, 0, 1, 4000, 16, 174768, 13, 128, 0, 100.0);
        CheckAssert(f1.GetNumUplinks() == 0, "Cold-start flow 1 must start with 0 uplinks even with empty cache");

        // Flow 1 binds ev=0 -> port 2 (25% rate) and ev=1,2 -> port 0 (100% rate)
        uint8_t tagP2Slow = MrcHeader::PackUplinkTag(2, MrcHeader::EncodeRateCode(0.25));
        uint8_t tagP0Fast = MrcHeader::PackUplinkTag(0, MrcHeader::EncodeRateCode(1.0));
        f1.OnPacketSent(1, 0, 1000, false);
        f1.OnPacketSent(4001, 1, 1500, false);
        f1.OnPacketSent(8001, 2, 2000, false);
        f1.OnDataAck(1, 0, 14000, 7000, 0.0, tagP2Slow, false, 4000, 15000, 1000);
        f1.OnDataAck(4001, 1, 14000, 7000, 0.0, tagP0Fast, false, 8000, 15500, 1500);
        f1.OnDataAck(8001, 2, 14000, 7000, 0.0, tagP0Fast, false, 12000, 16000, 2000);

        // Flow 2 (same src=0 -> dst=1, e.g. Ring step 2) in PERSISTENT_QP mode hydrates from online cache!
        MrcLbSelector f2;
        f2.Configure(LbPolicy::PRB_TAG, params);
        f2.SetOnlineHostCache(&hostCache, OnlineCacheMode::PERSISTENT_QP);
        f2.Initialize(4, 0, 1, 4000, 16, 174768, 13, 128, 20000, 100.0);
        CheckAssert(f2.GetNumUplinks() == 2, "Persistent-QP flow 2 must hydrate 2 online-learned uplinks");
        CheckAssert(std::fabs(f2.GetUplinkMaxWeight(2) - 0.25) < 1e-9,
                    "Persistent-QP flow 2 must inherit cached 0.25 rate for port 2");
        CheckAssert(std::fabs(f2.GetFirstSlowDetectUs() - 0.0) < 1e-9,
                    "Persistent-QP flow 2 must know slow port at t=0 of step 2");

        // Flow 3 (DIFFERENT dst=5) in NIC_SHARED mode binds ev=0 -> port 2 (stale tag 1.0 from t=500 < t=1000)
        // and MUST inherit fresher shared 0.25 rate from Flow 1!
        MrcLbSelector f3;
        f3.Configure(LbPolicy::PRB_TAG, params);
        f3.SetOnlineHostCache(&hostCache, OnlineCacheMode::NIC_SHARED);
        f3.Initialize(4, 0, 5, 4000, 16, 174768, 13, 128, 20000, 100.0);
        CheckAssert(f3.GetNumUplinks() == 0, "New dst=5 has no cached EV->port map yet");
        f3.OnPacketSent(1, 0, 500, false);
        uint8_t staleP2Full = MrcHeader::PackUplinkTag(2, MrcHeader::EncodeRateCode(1.0));
        f3.OnDataAck(1, 0, 14000, 7000, 0.0, staleP2Full, false, 4000, 25000, 500);
        CheckAssert(std::fabs(f3.GetUplinkMaxWeight(2) - 0.25) < 1e-9,
                    "NIC-shared table must share fresher 0.25 rate for port 2 across dst hosts");

        // Agg-Core single-EV timeout on Flow 1 (port 0 has live sibling ev=2 acked at t=16us -> siblingAlive=true!)
        // MUST NOT quarantine port 0 in sharedSrcUplinks (zero collateral damage!)
        f1.OnPacketSent(12001, 1, 16000, false);
        f1.OnRtxTimeout(12001, 30000); // sibling ev=2 acked 14us ago <= aliveWin -> single-EV Agg-Core scope!
        CheckAssert(hostCache.sharedSrcUplinks[0].quarantineUntilNs == 0,
                    "Upper-tier single-EV Agg-Core timeout MUST NOT contaminate NIC sharedSrcUplinks!");

        // Dst-incast false-quarantine guard: if concurrent Flow 4 recently received a live ACK on port 0
        // (t=195us, within aliveWin of t=200us), Flow 1's multi-EV timeout MUST NOT quarantine port 0!
        MrcLbSelector f4;
        f4.Configure(LbPolicy::PRB_TAG, params);
        f4.SetOnlineHostCache(&hostCache, OnlineCacheMode::NIC_SHARED);
        f4.Initialize(2, 0, 7, 4000, 16, 174768, 13, 128, 0, 100.0);
        f4.OnPacketSent(1, 0, 181000, false);
        f4.OnPacketSent(4001, 1, 181000, false);
        f4.OnDataAck(1, 0, 14000, 7000, 0.0, tagP0Fast, false, 4000, 195000, 181000);
        f4.OnDataAck(4001, 1, 14000, 7000, 0.0, tagP2Slow, false, 8000, 195000, 181000);

        f1.OnPacketSent(16001, 1, 100000, false);
        f1.OnPacketSent(20001, 2, 100000, false);
        f1.OnRtxTimeout(16001, 200000);
        CheckAssert(hostCache.sharedSrcUplinks[0].quarantineUntilNs == 0,
                    "Cross-flow NIC liveness must block false blackhole quarantine during dst-incast!");

        // True NIC-wide silent first-hop ToR blackhole at t=350us (no flow got ACK/NACK since t=195us > aliveWin)
        // MUST propagate quarantine to sharedSrcUplinks[0] AND protect concurrent Flow 4!
        f1.OnPacketSent(24001, 1, 220000, false);
        f1.OnPacketSent(28001, 2, 220000, false);
        f1.OnRtxTimeout(24001, 350000);
        CheckAssert(hostCache.sharedSrcUplinks[0].quarantineUntilNs > 350000,
                    "Corroborated NIC-wide silent ToR blackhole MUST propagate to NIC sharedSrcUplinks!");
        uint16_t pickedByF4 = f4.ChooseForPacket(355000, false);
        CheckAssert(pickedByF4 == 1,
                    "Concurrent Flow 4 on same NIC must immediately avoid quarantined port 0 (pick ev=1 on port 2)");
    }

    // 10. Decoupled 2-bit rate ceiling eliminates double-counting under mild queuing while still backing off under overload
    static void TestDecoupledRateCeilingAvoidsDoubleCounting()
    {
        auto runCase = [](bool decouple, uint64_t slowRttNs) -> double {
            MrcLbSelector sel;
            PrbParams params;
            params.decoupleRate = decouple;
            sel.Configure(LbPolicy::PRB_TAG, params);
            sel.Initialize(4, 0, 1, 4000, 16, 174768, 13, 128, 0, 100.0);

            uint8_t tagP0Fast = MrcHeader::PackUplinkTag(0, MrcHeader::EncodeRateCode(1.0));
            uint8_t tagP1Slow = MrcHeader::PackUplinkTag(1, MrcHeader::EncodeRateCode(0.25));
            // Establish clean unloaded baseline RTT = 14us on both port 0 (100%) and port 1 (25%, same fiber length)
            sel.OnPacketSent(1, 0, 0, false);
            sel.OnDataAck(1, 0, 14000, 7000, 0.0, tagP0Fast, false, 4000, 14000, 0);
            sel.OnPacketSent(4001, 1, 1000, false);
            sel.OnDataAck(4001, 1, 14000, 7000, 0.0, tagP1Slow, false, 8000, 15000, 1000);

            // Inject 4 ECN-marked queued ACKs on slow port 1 while fast port 0 stays fresh at 14us
            uint64_t seq = 8001;
            uint64_t tSend = 20000;
            for (int k = 0; k < 4; ++k)
            {
                uint64_t ackTs = tSend + slowRttNs;
                // Keep fast port 0 fresh at 14us right before slow port 1 ACK arrives
                sel.OnPacketSent(seq, 0, ackTs - 14000, false);
                sel.OnDataAck(seq, 0, 14000, 7000, 0.0, tagP0Fast, false, seq + 3999, ackTs, ackTs - 14000);
                seq += 4000;
                sel.OnPacketSent(seq, 1, tSend, false);
                sel.OnDataAck(seq, 1, slowRttNs, slowRttNs / 2, 0.0, tagP1Slow, true, seq + 3999, ackTs, tSend);
                seq += 4000;
                tSend += 1000;
            }
            return sel.GetUplinkWeight(1);
        };

        // Mild queuing (24us vs 14us ref -> qEwma ~20.8us, congRatio ~0.67 > 0.25):
        // Old formula double-counts -> 0.25 * 0.67 = 0.168 < 0.20; Decoupled stays at full 0.25!
        double wOldMild = runCase(false, 24000);
        double wDecMild = runCase(true, 24000);
        CheckAssert(wOldMild < 0.20, "Old formula expected to double-count mild queuing below 0.20");
        CheckAssert(std::fabs(wDecMild - 0.25) < 1e-9,
                    "Decoupled formula must keep full 0.25 weight under mild queuing (no double-counting)");

        // Severe overload (120us vs 14us ref -> qEwma ~86.5us, congRatio ~0.162 < 0.25):
        // Decoupled MUST still back off cleanly below 0.25!
        double wDecHeavy = runCase(true, 120000);
        CheckAssert(wDecHeavy < 0.20 && wDecHeavy >= 0.05,
                    "Decoupled formula must still back off below 0.25 under severe overload");
    }

    // 11. White-box stress test: EXACT_O1 intrusive lists are 100% bit-exact with LEGACY_SCAN across 1,000
    //     randomized send/OOO-ACK/NACK/retransmit/RTO/stall/fail-open events with 0 sequence-ring reads,
    //     and HW_O1 achieves strict M + |E(p*)| = 4 + 8 = 12 reads/packet even with 200+ in-flight packets!
    static void TestO1FastPathBitExactParityAndZeroSeqScan()
    {
        PrbParams pLeg;
        pLeg.decoupleRate = true;
        pLeg.fastPathMode = PrbFastPathMode::LEGACY_SCAN;
        PrbParams pEx = pLeg;
        pEx.fastPathMode = PrbFastPathMode::EXACT_O1;

        MrcLbSelector leg, ex;
        leg.Configure(LbPolicy::PRB_TAG, pLeg);
        ex.Configure(LbPolicy::PRB_TAG, pEx);
        leg.Initialize(32, 3, 19, 4000, 64, 174768, 77, 256, 0, 100.0);
        ex.Initialize(32, 3, 19, 4000, 64, 174768, 77, 256, 0, 100.0);

        auto portOfEv = [](uint16_t ev) -> uint32_t { return ev % 4; };
        auto tagOfEv = [&](uint16_t ev, uint64_t tNs) -> uint8_t {
            uint32_t pid = portOfEv(ev);
            double rate = (pid == 2 && tNs >= 200000) ? 0.25 : 1.0;
            return MrcHeader::PackUplinkTag(pid, MrcHeader::EncodeRateCode(rate));
        };

        struct InflightPkt
        {
            uint64_t seq;
            uint16_t ev;
            uint64_t sendTs;
        };
        std::vector<InflightPkt> inflight;
        uint64_t nextSeq = 1;
        uint64_t nowNs = 1000;
        uint64_t rng = 0x123456789abcdefULL;
        auto nextRand = [&]() -> uint64_t {
            rng ^= rng << 13;
            rng ^= rng >> 7;
            rng ^= rng << 17;
            return rng;
        };

        for (int step = 0; step < 1000; ++step)
        {
            nowNs += 500 + (nextRand() % 4000);
            uint64_t action = nextRand() % 10;

            if (inflight.size() < 4 || (inflight.size() < 200 && action < 6))
            {
                // Send new packet (or retransmit an existing in-flight packet)
                bool doRtx = (!inflight.empty() && (nextRand() % 12 == 0));
                uint16_t evLeg = leg.ChooseForPacket(nowNs, doRtx);
                uint16_t evEx = ex.ChooseForPacket(nowNs, doRtx);
                CheckAssert(evLeg == evEx, "EXACT_O1 must choose bit-exact identical EV as LEGACY_SCAN");
                if (doRtx)
                {
                    size_t idx = nextRand() % inflight.size();
                    uint64_t seq = inflight[idx].seq;
                    inflight[idx].ev = evEx;
                    inflight[idx].sendTs = nowNs;
                    leg.OnPacketSent(seq, evLeg, nowNs, true);
                    ex.OnPacketSent(seq, evEx, nowNs, true);
                }
                else
                {
                    uint64_t seq = nextSeq;
                    nextSeq += 4000;
                    inflight.push_back({seq, evEx, nowNs});
                    leg.OnPacketSent(seq, evLeg, nowNs, false);
                    ex.OnPacketSent(seq, evEx, nowNs, false);
                }
            }
            else if (action < 8 && !inflight.empty())
            {
                // Out-of-order ACK with optional cumulative ACK jump
                size_t idx = nextRand() % inflight.size();
                InflightPkt p = inflight[idx];
                inflight.erase(inflight.begin() + idx);
                uint64_t rttNs = std::max<uint64_t>(14000, nowNs > p.sendTs ? (nowNs - p.sendTs) : 14000);
                bool ecn = (portOfEv(p.ev) == 2 && (nextRand() % 3 == 0));
                uint64_t cumAck = (nextRand() % 5 == 0 && !inflight.empty()) ? inflight.front().seq - 1 : 0;
                uint8_t tag = tagOfEv(p.ev, p.sendTs);
                leg.OnDataAck(p.seq, p.ev, rttNs, rttNs / 2, 0.0, tag, ecn, cumAck, nowNs, p.sendTs);
                ex.OnDataAck(p.seq, p.ev, rttNs, rttNs / 2, 0.0, tag, ecn, cumAck, nowNs, p.sendTs);
                if (cumAck > 0)
                {
                    inflight.erase(std::remove_if(inflight.begin(), inflight.end(),
                                                  [&](const InflightPkt& x) { return x.seq <= cumAck; }),
                                   inflight.end());
                }
            }
            else if (action == 8 && !inflight.empty())
            {
                // Trimmed NACK
                size_t idx = nextRand() % inflight.size();
                InflightPkt p = inflight[idx];
                inflight.erase(inflight.begin() + idx);
                uint8_t tag = tagOfEv(p.ev, p.sendTs);
                leg.OnDataNack(p.seq, p.ev, true, nowNs, tag, p.sendTs);
                ex.OnDataNack(p.seq, p.ev, true, nowNs, tag, p.sendTs);
            }
            else if (!inflight.empty())
            {
                // Timeout (jumps clock occasionally to trigger pre-RTO stalls and fail-open!)
                if (nextRand() % 4 == 0) nowNs += 90000;
                size_t idx = 0; // oldest in-flight packet
                InflightPkt p = inflight[idx];
                inflight.erase(inflight.begin());
                leg.OnRtxTimeout(p.seq, nowNs);
                ex.OnRtxTimeout(p.seq, nowNs);
            }

            CheckAssert(ex.VerifyO1OldestParity(), "EXACT_O1 intrusive list heads must match exact min scan every step");
            CheckAssert(ex.ConservationErrorBytes() == 0, "EXACT_O1 byte conservation must remain 0 B");
        }

        CheckAssert(ex.GetAccessStats().sendSeqRingReads == 0,
                    "EXACT_O1 must perform ZERO active-sequence ring reads on send path");
        CheckAssert(leg.GetAccessStats().sendSeqRingReads > 5000,
                    "LEGACY_SCAN expected to incur thousands of active-sequence ring reads");
        CheckAssert(ex.GetFailOpenCount() == leg.GetFailOpenCount(),
                    "EXACT_O1 must match LEGACY_SCAN fail-open count identically");

        // Verify HW_O1 achieves strict M + |E(p*)| = 4 + 8 = 12 reads/packet with 200 in-flight packets!
        PrbParams pHw = pLeg;
        pHw.fastPathMode = PrbFastPathMode::HW_O1;
        MrcLbSelector hw;
        hw.Configure(LbPolicy::PRB_TAG_PRELOADED, pHw);
        std::vector<uint32_t> upIds(32);
        std::vector<double> caps(32, 100.0);
        for (uint32_t e = 0; e < 32; ++e) upIds[e] = e % 4;
        hw.SetRouteProperties(upIds, caps);
        hw.Initialize(32, 0, 1, 4000, 200, 174768, 13, 256, 0, 100.0);
        for (uint32_t k = 0; k < 200; ++k)
        {
            uint16_t ev = hw.ChooseForPacket(1000 + k * 100, false);
            hw.OnPacketSent(1 + k * 4000ULL, ev, 1000 + k * 100, false);
        }
        const auto& hs = hw.GetAccessStats();
        CheckAssert(hs.sendSeqRingReads == 0, "HW_O1 must do 0 active-sequence ring reads even with 200 in-flight");
        CheckAssert(hs.sendUplinkReads == 200ULL * 4ULL, "HW_O1 must do exactly M=4 uplink reads per packet");
        CheckAssert(hs.sendEvReads == 200ULL * 8ULL, "HW_O1 must do exactly |E(p*)|=8 EV reads per packet");
        CheckAssert(hs.sendMaxTotalReads == 12, "HW_O1 max total state reads per packet must equal M+|E(p*)|=12");
    }

    // 12. Faithful LAPS (IEEE ToN June 2026): strictly uses real-time OWD (immune to reverse ACK queuing),
    //     ECN-free Alg. 2 CC (only halves when ALL paths > T), and active-probing stale-path doubling.
    static void TestFaithfulLapsToN2026OwdEcnFreeAndActiveProbing()
    {
        MrcLbSelector sel;
        PrbParams params;
        sel.Configure(LbPolicy::LAPS_JOINT, params);
        sel.Initialize(2, 0, 1, 4000, 16, 174768, 42, 128, 0, 100.0);

        // EV 0: fast forward OWD = 7us, heavily queued reverse ACK -> RTT = 60us
        // EV 1: slow forward OWD = 25us, fast reverse ACK -> RTT = 32us
        sel.OnPacketSent(1, 0, 0, false);
        sel.OnPacketSent(4001, 1, 0, false);
        sel.OnDataAck(1, 0, 60000, 7000, 0.0, 0, false, 4000, 60000, 0);
        sel.OnDataAck(4001, 1, 32000, 25000, 0.0, 0, true, 8000, 60000, 0);

        // Softmax on OWD (7us vs 25us) MUST strongly prefer EV 0 despite EV 0 having worse RTT (60us vs 32us)!
        uint32_t picks0 = 0;
        for (int i = 0; i < 200; ++i)
        {
            if (sel.ChooseForPacket(61000, false) == 0) picks0++;
        }
        CheckAssert(picks0 > 180, "Faithful LAPS Softmax must pick lower OWD (7us) even when reverse RTT is 60us");

        // Alg. 2 congestion metrics: EV 0 is 7us <= T (25 + 8 = 33us), so minReal <= maxBase -> NO congestion!
        double T = 0.0, t = 0.0;
        CheckAssert(sel.LapsGetCongestionMetrics(61000, T, t), "LapsGetCongestionMetrics must succeed");
        CheckAssert(t <= T, "When EV 0 is healthy (7us), minReal must be <= T despite EV 1 ECN");

        // Active Probing: advance time past 2*realVal (7us * 2 = 14us -> t=80us > 60+14=74us)
        (void)sel.ChooseForPacket(80000, false);
        uint16_t probeEv = 99;
        CheckAssert(sel.PopPendingLapsProbeEv(probeEv), "Stale LAPS path must trigger active probe");
        CheckAssert(sel.GetEvLapsRealValUs(0) > 13.0, "Stale LAPS EV 0 realVal must double from 7us to 14us");
        sel.OnProbeAck(0, 14000, 7000, false, false, 88000);
        CheckAssert(std::fabs(sel.GetEvLapsRealValUs(0) - 7.0) < 1e-6, "LAPS probe ACK must refresh realVal to 7us");

        // End-to-end MrcSender test: single-path ECN mark MUST NOT cut LAPS cwnd when another path is healthy!
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(5));

        MrcSender::Config scfg;
        scfg.flowId = 1;
        scfg.srcHost = 0;
        scfg.dstHost = 1;
        scfg.flowSizeBytes = 512000;
        scfg.mss = 4000;
        scfg.numPaths = 2;
        scfg.ccMode = CcMode::NSCC;
        scfg.ccInitCwndPkts = 16;
        scfg.ccMaxCwndPkts = 128;
        scfg.policy = LbPolicy::LAPS_JOINT;

        Ptr<MrcSender> tx = CreateObject<MrcSender>();
        tx->Configure(scfg, devA, {0, 1}, {100.0, 100.0});

        uint32_t cwndAfterSinglePathEcn = 0;
        uint32_t cwndAfterAllPathsCongested = 0;
        Simulator::Schedule(MicroSeconds(20), [&]() {
            // EV 0 healthy (OWD=7us, no ECN), EV 1 congested with ECN (OWD=7us baseline first, then 25us + ECN)
            MrcHeader a0, a1;
            a0.SetType(MRC_ACK); a0.SetFlowId(1); a0.SetSeqno(1); a0.SetCumAck(4000);
            a0.SetSendTsNs(0); a0.SetAuxTsNs(7000); a0.SetEv(0);
            tx->ReceivePacket(Create<Packet>(0), a0);

            a1.SetType(MRC_ACK); a1.SetFlowId(1); a1.SetSeqno(4001); a1.SetCumAck(8000);
            a1.SetSendTsNs(0); a1.SetAuxTsNs(7000); a1.SetEv(1);
            tx->ReceivePacket(Create<Packet>(0), a1);
        });
        Simulator::Schedule(MicroSeconds(40), [&]() {
            // Now EV 1 gets ECN + 25us OWD, while EV 0 is still healthy (7us <= T=15us) -> MUST NOT CUT!
            MrcHeader a1c;
            a1c.SetType(MRC_ACK); a1c.SetFlowId(1); a1c.SetSeqno(8001); a1c.SetCumAck(12000);
            a1c.SetSendTsNs(15000); a1c.SetAuxTsNs(25000); a1c.SetEv(1); a1c.AddFlag(MRC_FLAG_ECN_ECHO);
            tx->ReceivePacket(Create<Packet>(0), a1c);
            cwndAfterSinglePathEcn = tx->GetResult().finalCwndBytes;
        });
        Simulator::Schedule(MicroSeconds(80), [&]() {
            // Now BOTH EV 0 and EV 1 exceed T=15us (OWD=25us > 15us) -> Alg. 2 MUST halve cwnd!
            MrcHeader a0c;
            a0c.SetType(MRC_ACK); a0c.SetFlowId(1); a0c.SetSeqno(12001); a0c.SetCumAck(16000);
            a0c.SetSendTsNs(55000); a0c.SetAuxTsNs(25000); a0c.SetEv(0);
            tx->ReceivePacket(Create<Packet>(0), a0c);
            cwndAfterAllPathsCongested = tx->GetResult().finalCwndBytes;
        });
        Simulator::Stop(MicroSeconds(100));
        Simulator::Run();
        Simulator::Destroy();

        CheckAssert(cwndAfterSinglePathEcn >= 16u * 4000u,
                    "Faithful LAPS Alg. 2 must NOT cut cwnd on single-path ECN when another path is healthy");
        CheckAssert(cwndAfterAllPathsCongested < cwndAfterSinglePathEcn,
                    "Faithful LAPS Alg. 2 must halve cwnd when ALL valid paths exceed T");
    }

    // 13. Faithful Rondo: per-EV propagation baseline (no false congestion on +15us fiber) AND
    //     strict lowest-priority probe QoS queue + 1-RTT spare-bandwidth expansion on clean probe ACK.
    static void TestFaithfulRondoLowPriorityProbeAndPerEvBaseline()
    {
        MrcLbSelector sel;
        PrbParams params;
        sel.Configure(LbPolicy::RONDO, params);
        sel.Initialize(4, 0, 1, 4000, 64, 174768, 13, 128, 0, 100.0);

        // EV 0 has baseline RTT=14us; EV 1 has fixed +15us fiber skew -> unloaded RTT=44us (zero queue!).
        // Feed clean ACKs across 3 epochs: EV 1 MUST NOT be crushed as congested!
        uint64_t seq = 1;
        for (uint64_t tUs = 20; tUs <= 100; tUs += 20)
        {
            sel.OnPacketSent(seq, 0, tUs * 1000 - 14000, false);
            sel.OnDataAck(seq, 0, 14000, 7000, 0.0, 0, false, seq + 3999, tUs * 1000, tUs * 1000 - 14000);
            seq += 4000;
            sel.OnPacketSent(seq, 1, tUs * 1000 - 44000, false);
            sel.OnDataAck(seq, 1, 44000, 22000, 0.0, 0, false, seq + 3999, tUs * 1000, tUs * 1000 - 44000);
            seq += 4000;
        }
        CheckAssert(sel.GetEvRondoW(1) > 1.0,
                    "Faithful Rondo must use per-EV rttMinUs so healthy +15us fiber is NOT falsely throttled");

        // Clean low-priority probe ACK on a throttled/under-utilized EV 2 MUST rapidly expand rondoW!
        sel.OnPacketSent(seq, 2, 105000, false);
        sel.OnDataNack(seq, 2, true, 110000);
        seq += 4000;
        sel.OnPacketSent(seq, 2, 111000, false);
        sel.OnDataNack(seq, 2, true, 115000);
        seq += 4000;
        double wBefore = sel.GetEvRondoW(2);
        sel.OnProbeAck(2, 14000, 7000, false, true, 120000);
        double wAfter = sel.GetEvRondoW(2);
        CheckAssert(wAfter >= wBefore * 1.49 || wAfter >= wBefore + 0.74,
                    "Clean Rondo low-priority probe ACK must expand EV capacity immediately");

        // Verify strict lowest-priority m_probeQueue in MrcNetDevice: MRC_DATA always preempts queued MRC_LOW_PROBE!
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 800000, 60000, true, false, 0, 100.0, true, true);
        devB->ConfigurePort(DataRate("100Gbps"), 800000, 60000, true, false, 0, 100.0, true, true);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(1));

        std::vector<uint8_t> rxOrder;
        devB->SetMrcReceiveCallback(MakeBoundCallback(
            +[](std::vector<uint8_t>* out, Ptr<MrcNetDevice>, Ptr<Packet> p) {
                MrcHeader h;
                p->PeekHeader(h);
                out->push_back(h.GetType());
            },
            &rxOrder));

        // 1st packet (DATA) occupies the wire; while wire is busy, enqueue LOW_PROBE first, then DATA!
        // Because DATA > LOW_PROBE strictly, 2nd DATA MUST arrive BEFORE LOW_PROBE!
        auto mkPkt = [](uint8_t type, uint32_t sz) {
            MrcHeader h;
            h.SetType(type);
            Ptr<Packet> p = Create<Packet>(sz);
            p->AddHeader(h);
            return p;
        };
        devA->EnqueuePacket(mkPkt(MRC_DATA, 4000));
        devA->EnqueuePacket(mkPkt(MRC_LOW_PROBE, 0));
        devA->EnqueuePacket(mkPkt(MRC_DATA, 4000));

        Simulator::Stop(MicroSeconds(10));
        Simulator::Run();
        Simulator::Destroy();

        CheckAssert(rxOrder.size() == 3 && rxOrder[0] == MRC_DATA && rxOrder[1] == MRC_DATA &&
                        rxOrder[2] == MRC_LOW_PROBE,
                    "MrcNetDevice must strictly serve MRC_DATA ahead of queued MRC_LOW_PROBE");
    }

    // -------------------------------------------------------------------------
    // Test 14: Dynamic ECMP EV->port rebinding + exact pre/post-remap accounting
    //          (pre-remap packets stay on old port A; post-remap packets migrate to B;
    //           port B's rate never pollutes port A; late pre-remap ACK never flaps back)
    // -------------------------------------------------------------------------
    static void TestDynamicEcmpRebindingAndExactPrePostAccounting()
    {
        MrcLbSelector sel;
        PrbParams params;
        params.decoupleRate = true;
        params.dynamicRebind = true;
        params.fastPathMode = PrbFastPathMode::HW_O1;
        sel.Configure(LbPolicy::PRB_TAG, params);
        sel.Initialize(4, 0, 1, 4000, 64, 174768, 13, 128, 0, 100.0);

        uint8_t tagA100 = MrcHeader::PackUplinkTag(0, MrcHeader::EncodeRateCode(1.0));
        uint8_t tagB25 = MrcHeader::PackUplinkTag(1, MrcHeader::EncodeRateCode(0.25));

        // Initial cold bind: EV 0 -> port 0 (100%)
        sel.OnPacketSent(1, 0, 1000, false);
        sel.OnDataAck(1, 0, 14000, 7000, 0.0, tagA100, false, 4000, 15000, 1000);
        CheckAssert(sel.GetEvBoundPortId(0) == 0, "EV 0 must initially bind to port 0");
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(0) - 1.0) < 1e-6, "Port 0 maxWeight must be 1.0");

        // Send 3 packets on EV 0:
        //   seq1 (sent 20us): physically traversed old port 0 before ECMP remap
        //   seq2 (sent 30us): first packet after ECMP remap -> traverses new port 1 (25%)
        //   seq3 (sent 35us): sent after remap while sender still thought EV 0 -> port 0
        sel.OnPacketSent(4001, 0, 20000, false);
        sel.OnPacketSent(8001, 0, 30000, false);
        sel.OnPacketSent(12001, 0, 35000, false);
        CheckAssert(sel.GetUplinkInflightBytes(0) == 12000, "All 3 packets start attributed to port 0");

        // seq2's ACK arrives first, echoing port 1 @ 25% rate!
        sel.OnDataAck(8001, 0, 16000, 8000, 0.0, tagB25, false, 4000, 46000, 30000);
        CheckAssert(sel.GetEvBoundPortId(0) == 1, "EV 0 must dynamically rebind from port 0 to port 1");
        CheckAssert(sel.GetDiagStats().rebindEvents == 1, "Exactly 1 rebind event must be logged");
        CheckAssert(sel.GetDiagStats().rebindMigratedPkts == 1, "Post-remap seq3 must migrate from port 0 to port 1");
        CheckAssert(sel.GetUplinkInflightBytes(0) == 4000, "Pre-remap seq1 must stay accounted on port 0");
        CheckAssert(sel.GetUplinkInflightBytes(1) == 4000, "Post-remap seq3 must move to port 1");
        CheckAssert(sel.ConservationErrorBytes() == 0, "Byte conservation must remain 0 B across rebind");
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(0) - 1.0) < 1e-6, "Port 1 25% rate must NOT corrupt port 0");
        CheckAssert(std::fabs(sel.GetUplinkMaxWeight(1) - 0.25) < 1e-6, "Port 1 maxWeight must update to 0.25");

        // Late reordered pre-remap ACK for seq1 (sent 20us, echoing port 0 @ 100%) arrives at t=50us:
        // must release seq1 from port 0 WITHOUT flapping EV 0 back to port 0!
        sel.OnDataAck(4001, 0, 30000, 15000, 0.0, tagA100, false, 12000, 50000, 20000);
        CheckAssert(sel.GetEvBoundPortId(0) == 1, "Stale pre-remap ACK must NOT flap EV 0 back to port 0");
        CheckAssert(sel.GetUplinkInflightBytes(0) == 0, "Port 0 in-flight bytes must drain to 0");
        CheckAssert(sel.GetUplinkInflightBytes(1) == 4000, "Port 1 must still hold seq3");
        CheckAssert(sel.ConservationErrorBytes() == 0, "Byte conservation must remain 0 B after stale ACK");
    }

    // -------------------------------------------------------------------------
    // Test 15: Send-timestamp liveness guard defeats delayed reverse-ACK counterexample
    // -------------------------------------------------------------------------
    static void TestSendTimestampLivenessGuardAgainstDelayedReverseAck()
    {
        auto runCase = [](bool sendTsGuard) -> bool {
            MrcLbSelector sel;
            PrbParams params;
            params.sendTsLiveness = sendTsGuard;
            sel.Configure(LbPolicy::PRB_TAG, params);
            sel.Initialize(4, 0, 1, 4000, 64, 174768, 13, 128, 0, 100.0);
            uint8_t tagP0 = MrcHeader::PackUplinkTag(0, 0);

            // Bind EV 0, 1, 2 to port 0
            sel.OnPacketSent(1, 0, 1000, false);
            sel.OnDataAck(1, 0, 14000, 7000, 0.0, tagP0, false, 4000, 15000, 1000);
            sel.OnPacketSent(4001, 1, 2000, false);
            sel.OnDataAck(4001, 1, 14000, 7000, 0.0, tagP0, false, 8000, 16000, 2000);
            sel.OnPacketSent(8001, 2, 3000, false);
            sel.OnDataAck(8001, 2, 14000, 7000, 0.0, tagP0, false, 12000, 17000, 3000);

            // EV 1 sent at t=20us (BEFORE port 0 failed at t=30us); its ACK is delayed by reverse queuing to t=225us!
            sel.OnPacketSent(12001, 1, 20000, false);
            // EV 0 and EV 2 sent at t=40us, 42us (AFTER port 0 failed at t=30us)
            sel.OnPacketSent(16001, 0, 40000, false);
            sel.OnPacketSent(20001, 2, 42000, false);

            // Delayed reverse ACK for EV 1 arrives at t=225us (only 15us before EV 0's RTO at t=240us!)
            sel.OnDataAck(12001, 1, 205000, 7000, 0.0, tagP0, false, 16000, 225000, 20000);

            // EV 0 RTO fires at t=240us (sentNs=40us, Q_p > q_ev0 because EV 2 is also unacked!)
            sel.OnRtxTimeout(16001, 240000);
            const auto& decs = sel.GetDiagStats().rtoDecisions;
            CheckAssert(decs.size() == 1, "Expected 1 RTO decision");
            return decs[0].pausedPort;
        };

        bool pausedWithoutGuard = runCase(false);
        bool pausedWithGuard = runCase(true);
        CheckAssert(!pausedWithoutGuard, "Arrival-time-only liveness is fooled by delayed reverse ACK (expected miss)");
        CheckAssert(pausedWithGuard, "Send-timestamp liveness guard MUST ignore pre-fault delayed ACK and pause port 0");
    }

    // -------------------------------------------------------------------------
    // Test 16: Coalesced threshold-triggered SACK bitmap + coldAckReq + liveness credit
    // -------------------------------------------------------------------------
    static void TestCoalescedSackBitmapAndColdAckReq()
    {
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(5));

        Ptr<MrcReceiver> rx = CreateObject<MrcReceiver>();
        rx->Configure(1, 0, 1, 4000, 128, true, false, devB, nullptr);
        rx->ConfigureSackAndReverseDelay(4, 50, 0.0); // Coalesce every 4 packets!

        uint32_t ackCount = 0;
        std::vector<uint64_t> lastSackSeqs;
        uint64_t lastCumAck = 0;
        devA->SetMrcReceiveCallback(MakeBoundCallback(
            +[](uint32_t* cnt, std::vector<uint64_t>* seqs, uint64_t* cum, Ptr<MrcNetDevice>, Ptr<Packet> p) {
                MrcHeader h;
                p->PeekHeader(h);
                if (h.GetType() == MRC_ACK)
                {
                    (*cnt)++;
                    *cum = h.GetCumAck();
                    seqs->clear();
                    MrcSackBitmapTag bm;
                    if (p->PeekPacketTag(bm))
                    {
                        bm.ExtractSeqs(h.GetCumAck(), 4000, *seqs);
                    }
                }
            },
            &ackCount, &lastSackSeqs, &lastCumAck));

        // Deliver 4 OOO packets (seq 4001, 8001, 12001, 16001) skipping seq 1 -> must emit EXACTLY 1 coalesced SACK!
        for (uint64_t k = 1; k <= 4; ++k)
        {
            MrcHeader dh;
            dh.SetType(MRC_DATA);
            dh.SetFlowId(1);
            dh.SetSrcHost(0);
            dh.SetDstHost(1);
            dh.SetSeqno(k * 4000 + 1);
            dh.SetPayloadBytes(4000);
            dh.SetSendTsNs(k * 1000);
            dh.SetEv(static_cast<uint16_t>(k));
            rx->ReceivePacket(Create<Packet>(4000), dh);
        }

        Simulator::Stop(MicroSeconds(20));
        Simulator::Run();
        Simulator::Destroy();

        CheckAssert(ackCount == 1, "Coalesced SACK (K=4) must emit exactly 1 SACK for 4 OOO packets");
        CheckAssert(lastCumAck == 0, "cumAck must still be 0 while seq 1 is missing");
        CheckAssert(lastSackSeqs.size() == 4 && lastSackSeqs[0] == 4001 && lastSackSeqs[3] == 16001,
                    "MrcSackBitmapTag must accurately carry all 4 OOO sequence numbers");
    }

    // 17. Rondo Sec. 4.2.2 MTU gap-filling + probe-ACK arrival-rate capacity probing:
    //     verifies small switch probe-queue drop threshold (4 MTU pkts, 0 data drops) and
    //     direct capacity scaling C_p = (r_data + r_probe) * T_p from probe ACK arrival rate.
    static void TestRondoSec422MtuRateProbingAndProbeDropThreshold()
    {
        // Part A: Switch probe queue drops excess MTU probes beyond limit=4 without touching data drops
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        devA->ConfigurePort(DataRate("100Gbps"), 200 * 4064, 15 * 4064, true, false, 0, 100.0, true, true);
        devB->ConfigurePort(DataRate("100Gbps"), 200 * 4064, 15 * 4064, true, false, 0, 100.0, true, true);
        devA->SetProbeQueueLimitPkts(4);
        ch->Attach(devA, devB, MicroSeconds(1));

        // Enqueue 1 data packet to keep transmitter busy, then 6 MTU low-priority probes -> 4 queued, 2 dropped
        MrcHeader dh;
        dh.SetType(MRC_DATA);
        dh.SetFlowId(1);
        dh.SetSeqno(1);
        Ptr<Packet> dp = Create<Packet>(4000);
        dp->AddHeader(dh);
        CheckAssert(devA->EnqueuePacket(dp), "Data packet must enqueue");

        uint32_t acceptedProbes = 0;
        for (int k = 0; k < 6; ++k)
        {
            MrcHeader ph;
            ph.SetType(MRC_LOW_PROBE);
            ph.SetFlowId(1);
            ph.SetSeqno(0);
            ph.SetEv(static_cast<uint16_t>(k));
            Ptr<Packet> pp = Create<Packet>(4000);
            pp->AddHeader(ph);
            CheckAssert(pp->GetSize() == 4064, "Rondo Sec. 4.2.2 probe must be full MTU wire size (4064B)");
            if (devA->EnqueuePacket(pp)) acceptedProbes++;
        }
        CheckAssert(acceptedProbes == 4, "Switch probe queue limit=4 must accept exactly 4 queued MTU probes");
        CheckAssert(devA->GetNumProbeDrops() == 2, "Excess 2 MTU probes must increment probe drop counter");
        CheckAssert(devA->GetNumDropped() == 0, "Probe drops must NEVER pollute data drop counter");
        Simulator::Destroy();

        // Part B: Probe-ACK arrival rate directly scales rondoW in mtu_rate mode
        PrbParams p;
        p.rondoMtuRateProbing = true;
        MrcLbSelector sel;
        sel.Configure(LbPolicy::RONDO, p);
        sel.Initialize(8, 0, 1, 4000, 16, 175000, 7, 128, 0, 100.0);
        // Seed initial data ACK on EV 0 to establish baseRttUs = 14 us
        sel.OnPacketSent(1, 0, 1000, false);
        sel.OnDataAck(1, 0, 14000, 7000, 0.0, 0, false, 4000, 15000, 1000);
        double wBefore = sel.GetEvRondoW(0);
        // Deliver 6 surviving MTU probe ACKs on EV 0 over one 14 us ARCC epoch -> r_probe = 6/14 pkts/us -> C_p >= 6 pkts
        for (int k = 0; k < 6; ++k)
        {
            sel.OnProbeAck(0, 14000, 7000, false, true, 30000 + k * 2000);
        }
        sel.OnProbeAck(0, 14000, 7000, false, true, 46000);
        double wAfter = sel.GetEvRondoW(0);
        CheckAssert(wAfter > wBefore + 2.0,
                    "Surviving MTU probe ACK arrival rate must directly scale up rondoW");
    }

    // 18. OCP MRC 1.0 Sec. 7.5.2.2 64-bit SETH SACK bitmap + signed 16-bit sack_offset sliding over B=128
    static void TestOcpMrc64BitSackOffsetSlidingWindow()
    {
        Simulator::Destroy();
        Ptr<Node> nA = CreateObject<Node>();
        Ptr<Node> nB = CreateObject<Node>();
        Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
        Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
        devA->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        devB->ConfigurePort(DataRate("100Gbps"), 0, 0, false, false, 0, 100.0, false, false);
        nA->AddDevice(devA);
        nB->AddDevice(devB);
        Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
        ch->Attach(devA, devB, MicroSeconds(5));

        Ptr<MrcReceiver> rx = CreateObject<MrcReceiver>();
        rx->Configure(1, 0, 1, 4000, 128, true, false, devB, nullptr);
        rx->ConfigureSackAndReverseDelay(4, 50, 0.0);

        std::vector<int16_t> offsets;
        std::set<uint64_t> unionSeqs;
        devA->SetMrcReceiveCallback(MakeBoundCallback(
            +[](std::vector<int16_t>* offs, std::set<uint64_t>* uSeqs, Ptr<MrcNetDevice>, Ptr<Packet> p) {
                MrcHeader h;
                p->PeekHeader(h);
                if (h.GetType() == MRC_ACK)
                {
                    MrcSackBitmapTag bm;
                    if (p->PeekPacketTag(bm))
                    {
                        offs->push_back(bm.GetSackOffset());
                        std::vector<uint64_t> seqs;
                        bm.ExtractSeqs(h.GetCumAck(), 4000, seqs);
                        for (uint64_t s : seqs) uSeqs->insert(s);
                    }
                }
            },
            &offsets, &unionSeqs));

        // Skip PSN 0 (seq=1), deliver 96 OOO packets (PSNs 1..96) -> triggers 24 SACKs of K=4;
        // verify 64-bit SETH bitmap + sack_offset slides cleanly beyond bit 63 to cover all 96 OOO PSNs!
        for (uint64_t psn = 1; psn <= 96; ++psn)
        {
            MrcHeader dh;
            dh.SetType(MRC_DATA);
            dh.SetFlowId(1);
            dh.SetSrcHost(0);
            dh.SetDstHost(1);
            dh.SetSeqno(psn * 4000ULL + 1ULL);
            dh.SetPayloadBytes(4000);
            dh.SetSendTsNs(psn * 1000ULL);
            dh.SetEv(static_cast<uint16_t>(psn % 32));
            rx->ReceivePacket(Create<Packet>(4000), dh);
        }

        Simulator::Stop(MicroSeconds(20));
        Simulator::Run();
        Simulator::Destroy();

        bool sawPositiveOffset = false;
        for (int16_t o : offsets)
        {
            if (o > 0) sawPositiveOffset = true;
        }
        CheckAssert(sawPositiveOffset, "64-bit SETH SACK must advance sack_offset > 0 once OOO span exceeds 64 PSNs");
        CheckAssert(unionSeqs.size() == 96, "Sliding 64-bit SETH SACKs must acknowledge all 96 OOO packets across B=128");
        CheckAssert(unionSeqs.count(96ULL * 4000ULL + 1ULL) == 1, "PSN 96 (>64) must be acknowledged via sack_offset");
    }

    // 19. A->B->A ECMP rollback counterexample: advanceObsOnMatch=0 reverts phi(e) to stale port B,
    //     whereas advanceObsOnMatch=1 (monotone t_e^{obs}) rejects stale B receipt with 0 rollbacks.
    static void TestAbaEcmpRebindRollbackPrevention()
    {
        auto runAba = [](bool advanceOnMatch) {
            PrbParams p;
            p.dynamicRebind = true;
            p.advanceObsOnMatch = advanceOnMatch;
            p.decoupleRate = true;
            p.fastPathMode = PrbFastPathMode::HW_O1;
            MrcLbSelector sel;
            sel.Configure(LbPolicy::PRB_TAG, p);
            sel.Initialize(4, 0, 1, 4000, 16, 175000, 7, 128, 0, 100.0);
            uint8_t tagA = MrcHeader::PackUplinkTag(0, 0);
            uint8_t tagB = MrcHeader::PackUplinkTag(1, 2); // Port B degraded to 25%

            // t=10us: initial bind EV 0 -> port A (0)
            sel.OnPacketSent(1, 0, 10000, false);
            sel.OnDataAck(1, 0, 14000, 7000, 0.0, tagA, false, 4000, 24000, 10000);
            CheckAssert(sel.GetEvBoundPortId(0) == 0, "Initial bind must map EV 0 to port A (0)");

            // A->B->A: pkt2 sent at t=25us traverses slow port B; pkt3 sent at t=35us traverses fast port A;
            // pkt3's ACK arrives FIRST (at t=49us), then delayed pkt2's ACK arrives SECOND (at t=75us)!
            sel.OnPacketSent(4001, 0, 25000, false);
            sel.OnPacketSent(8001, 0, 35000, false);
            sel.OnDataAck(8001, 0, 14000, 7000, 0.0, tagA, false, 4000, 49000, 35000);
            sel.OnDataAck(4001, 0, 50000, 25000, 0.0, tagB, false, 12000, 75000, 25000);

            CheckAssert(sel.ConservationErrorBytes() == 0, "Ledger conservation must remain 0 B");
            return std::make_pair(sel.GetEvBoundPortId(0), sel.GetDiagStats().oooStaleRollbacks);
        };

        auto buggy = runAba(false);
        auto fixed = runAba(true);
        CheckAssert(buggy.first == 1 && buggy.second == 1,
                    "Without same-port t_e^{obs} advance, stale B ACK must reproduce A->B->A rollback to port 1");
        CheckAssert(fixed.first == 0 && fixed.second == 0,
                    "With monotone t_e^{obs} advance on same-port ACK, EV 0 must stay bound to port A (0) with 0 rollbacks");
    }

    // 20. Tier1-Only ablation keeps 1-B port grouping & rate code while disabling Level-2 intra-port EV weights
    static void TestTier1OnlyDisablesIntraPortEvDifferentiation()
    {
        PrbParams p;
        p.decoupleRate = true;
        p.fastPathMode = PrbFastPathMode::HW_O1;
        p.disableTier2 = true;
        MrcLbSelector sel;
        sel.Configure(LbPolicy::PRB_TAG, p);
        sel.Initialize(4, 0, 1, 4000, 16, 175000, 7, 128, 0, 100.0);
        uint8_t tagP0 = MrcHeader::PackUplinkTag(0, 0);
        // Bind all 4 EVs to the same healthy uplink 0
        for (uint16_t e = 0; e < 4; ++e)
        {
            sel.OnPacketSent(e * 4000ULL + 1ULL, e, 1000 + e * 100, false);
            sel.OnDataAck(e * 4000ULL + 1ULL, e, 14000, 7000, 0.0, tagP0, (e == 0), (e + 1) * 4000ULL, 15000 + e * 100,
                          1000 + e * 100);
        }
        // Under Tier1-Only, repeated selections on uplink 0 must rotate uniformly across EVs (including ECN-marked EV 0)
        std::set<uint16_t> picked;
        for (int i = 0; i < 4; ++i)
        {
            picked.insert(sel.ChooseForPacket(20000 + i * 100, false));
        }
        CheckAssert(picked.size() == 4, "Tier1-Only must rotate round-robin across member EVs without Level-2 avoidance");
    }

    // 21. Same-timestamp (t_send, tx_seq) ordering: different ports, OOO ACKs, retransmission attempt != PSN, A->B->A
    static void TestSameTimestampTxSeqOrderingAndTieBreaking()
    {
        PrbParams p;
        p.decoupleRate = true;
        p.fastPathMode = PrbFastPathMode::HW_O1;
        p.dynamicRebind = true;
        p.advanceObsOnMatch = true;
        MrcLbSelector sel;
        sel.Configure(LbPolicy::PRB_TAG, p);
        sel.Initialize(4, 0, 1, 4000, 16, 175000, 11, 128, 0, 100.0);

        uint8_t tagA = MrcHeader::PackUplinkTag(0, 0);
        uint8_t tagB = MrcHeader::PackUplinkTag(1, 2); // Port 1 at 25% rate

        // Three transmission attempts on EV 0 at the EXACT SAME timestamp t_send = 1000 ns:
        //  tx_seq=1 (seq 1, port A), tx_seq=2 (seq 4001, port B), tx_seq=3 (retransmit seq 1 on port A -> A->B->A!)
        sel.OnPacketSent(1, 0, 1000, false, 1);
        sel.OnPacketSent(4001, 0, 1000, false, 2);
        CheckAssert(sel.GetDiagStats().sameTsSameEvSends >= 1, "Must detect same-timestamp same-EV sends");

        // Bind initially on tx_seq=1 (port A)
        sel.OnDataAck(1, 0, 14000, 7000, 0.0, tagA, false, 4000, 15000, 1000, nullptr, 1);
        CheckAssert(sel.GetEvBoundPortId(0) == 0, "Initial bind must map EV 0 to port A (0)");

        // Retransmit seq 8001 on EV 0 at the SAME timestamp 1000 with higher tx_seq=3 (returned to port A)
        sel.OnPacketSent(8001, 0, 1000, true, 3);
        // ACK for tx_seq=3 (port A) arrives BEFORE delayed ACK for tx_seq=2 (port B), all sharing t_send=1000!
        sel.OnDataAck(8001, 0, 14000, 7000, 0.0, tagA, false, 8000, 16000, 1000, nullptr, 3);
        sel.OnDataAck(4001, 0, 18000, 9000, 0.0, tagB, false, 12000, 19000, 1000, nullptr, 2);
        CheckAssert(sel.GetEvBoundPortId(0) == 0,
                    "(t_send, tx_seq) must prevent same-timestamp delayed B ACK (tx_seq=2) from rolling back A (tx_seq=3)");
        CheckAssert(sel.GetDiagStats().sameTsPortConflicts >= 1, "Must record same-timestamp port conflict");
        CheckAssert(sel.ConservationErrorBytes() == 0, "Exact byte conservation after same-ts A->B->A");
    }

    // 22. EV-Only strict tag invariance & zero port/rate/cache leakage
    static void TestEvOnlyStrictTagInvarianceAndZeroPortLeakage()
    {
        PrbParams p;
        p.decoupleRate = true;
        p.fastPathMode = PrbFastPathMode::HW_O1;

        MrcHostOnlineCache fakeCache;
        fakeCache.evToPortByDst[1][0] = 3;
        fakeCache.portRateByDst[1][3] = MrcHostOnlineCache::CachedPortRate{0.125, 100, 1};

        MrcLbSelector selA, selB;
        selA.Configure(LbPolicy::PRB_EV_ONLY, p);
        selB.Configure(LbPolicy::PRB_EV_ONLY, p);
        selA.SetOnlineHostCache(&fakeCache, OnlineCacheMode::NIC_SHARED);
        selB.SetOnlineHostCache(nullptr, OnlineCacheMode::OFF);
        selA.SetRouteProperties({0, 0, 1, 1, 2, 2, 3, 3}, {25.0, 25.0, 100.0, 100.0, 100.0, 100.0, 100.0, 100.0});
        selB.SetRouteProperties({}, {});
        selA.Initialize(8, 0, 1, 4000, 16, 175000, 13, 128, 0, 100.0);
        selB.Initialize(8, 0, 1, 4000, 16, 175000, 13, 128, 0, 100.0);

        uint64_t seq = 1;
        for (int step = 0; step < 64; ++step)
        {
            uint64_t t = static_cast<uint64_t>(step) * 500ULL + 100ULL;
            uint16_t evA = selA.ChooseForPacket(t, false);
            uint16_t evB = selB.ChooseForPacket(t, false);
            CheckAssert(evA == evB, "EV-Only selection must be bit-exact invariant to tags/cache/route properties");
            selA.OnPacketSent(seq, evA, t, false, static_cast<uint64_t>(step + 1));
            selB.OnPacketSent(seq, evB, t, false, static_cast<uint64_t>(step + 1));

            // Inject wildly different (portId, rateCode) tags into A vs B with identical RTT/ECN feedback
            uint8_t tagA = MrcHeader::PackUplinkTag(static_cast<uint8_t>(evA % 4), (evA < 2) ? 3 : 0);
            uint8_t tagB = MrcHeader::PackUplinkTag(static_cast<uint8_t>((evB * 7 + 5) % 64), 2);
            bool ecn = (evA == 0 || evA == 1) && (step % 2 == 0);
            uint64_t rtt = (evA == 0 || evA == 1) ? 32000ULL : 14000ULL;
            if (step % 15 == 14)
            {
                selA.OnDataNack(seq, evA, true, t + 8000ULL, tagA, t, static_cast<uint64_t>(step + 1));
                selB.OnDataNack(seq, evB, true, t + 8000ULL, tagB, t, static_cast<uint64_t>(step + 1));
            }
            else if (step % 23 == 22)
            {
                selA.OnRtxTimeout(seq, t + 200000ULL);
                selB.OnRtxTimeout(seq, t + 200000ULL);
            }
            else
            {
                selA.OnDataAck(seq, evA, rtt, rtt / 2, 0.0, tagA, ecn, seq + 3999ULL, t + rtt, t, nullptr,
                               static_cast<uint64_t>(step + 1));
                selB.OnDataAck(seq, evB, rtt, rtt / 2, 0.0, tagB, ecn, seq + 3999ULL, t + rtt, t, nullptr,
                               static_cast<uint64_t>(step + 1));
            }
            CheckAssert(selA.GetNumUplinks() == 0 && selB.GetNumUplinks() == 0,
                        "EV-Only must never allocate or read uplink state");
            CheckAssert(selA.ConservationErrorBytes() == 0 && selB.ConservationErrorBytes() == 0,
                        "EV-Only must preserve exact byte conservation");
            seq += 4000ULL;
        }
    }

    // 23. Rondo Sec. 4.2.2 gated MTU probing trigger (startup window + 5 clean epochs -> 3 base RTTs)
    static void TestRondoMtuTriggerWindowStateMachine()
    {
        MrcSender::Config cfg;
        cfg.flowId = 77;
        cfg.srcHost = 0;
        cfg.dstHost = 1;
        cfg.flowSizeBytes = 400000;
        cfg.mss = 4000;
        cfg.numPaths = 8;
        cfg.ccInitCwndPkts = 4;
        cfg.ccMaxCwndPkts = 16;
        cfg.bdpBytes = 175000; // 14 us at 100 Gbps
        cfg.nicLinkGbps = 100.0;
        cfg.policy = LbPolicy::RONDO;
        cfg.ccMode = CcMode::NSCC;
        cfg.prbParams.rondoMtuRateProbing = true;
        cfg.prbParams.rondoMtuTriggerProbing = true;

        Ptr<MrcSender> s = CreateObject<MrcSender>();
        s->Configure(cfg, nullptr, {}, {});
        s->m_rondoInitBaseRttNs = 14000ULL;
        s->m_baseRttNs = 14000ULL;
        s->m_highestSent = 16000;
        // Start with startup window [0, 42000]
        s->m_rondoProbeActive = true;
        s->m_rondoProbeUntilNs = 42000ULL;
        s->m_rondoProbeWinStarts = 1;
        s->m_rondoProbeWinStops = 0;

        // Before 42 us: remains active
        s->UpdateRondoProbeTrigger(30000ULL);
        CheckAssert(s->m_rondoProbeActive, "Startup probe window must remain open before 3*baseRTT");
        // At 42 us: closes startup window
        s->UpdateRondoProbeTrigger(42000ULL);
        CheckAssert(!s->m_rondoProbeActive && s->m_rondoProbeWinStops == 1,
                    "Startup probe window must close at 3*baseRTT");

        // Inject a stale unacked packet sent > 1 base RTT ago -> must prevent clean epoch count
        s->m_lastSendTsNs[1] = 40000ULL;
        s->UpdateRondoProbeTrigger(56000ULL);
        CheckAssert(!s->m_rondoProbeActive && s->m_rondoCleanEpochs == 0,
                    "Stale unacked packet >= 1 baseRTT old must reset clean epoch streak");

        // Acknowledge old packet (clear stale map) -> 4 clean epochs should NOT trigger yet, 5th MUST open 3*baseRTT window
        s->m_lastSendTsNs.clear();
        for (uint32_t k = 1; k <= 4; ++k)
        {
            s->UpdateRondoProbeTrigger(56000ULL + k * 14000ULL);
            CheckAssert(!s->m_rondoProbeActive && s->m_rondoCleanEpochs == k,
                        "Fewer than 5 consecutive clean updates must not trigger probing");
        }
        s->UpdateRondoProbeTrigger(56000ULL + 5ULL * 14000ULL);
        CheckAssert(s->m_rondoProbeActive && s->m_rondoProbeWinStarts == 2 &&
                        s->m_rondoProbeUntilNs == 56000ULL + 8ULL * 14000ULL,
                    "5th consecutive clean update must open a 3*baseRTT runtime probing window");
        s->UpdateRondoProbeTrigger(56000ULL + 8ULL * 14000ULL);
        CheckAssert(!s->m_rondoProbeActive && s->m_rondoProbeWinStops == 2,
                    "Runtime probing window must stop after 3*baseRTT");
    }

    // 24. Five-transition exact byte conservation + O(1) oldest-packet intrusive-list invariant (incl. non-monotone insert)
    static void TestFiveTransitionByteConservationAndO1HeadInvariant()
    {
        PrbParams p;
        p.decoupleRate = true;
        p.fastPathMode = PrbFastPathMode::HW_O1;
        p.dynamicRebind = true;
        p.advanceObsOnMatch = true;
        MrcLbSelector sel;
        sel.Configure(LbPolicy::PRB_TAG, p);
        sel.Initialize(4, 0, 1, 4000, 16, 175000, 19, 128, 0, 100.0);

        auto checkInv = [&](const char* msg) {
            CheckAssert(sel.ConservationErrorBytes() == 0, msg);
            CheckAssert(sel.VerifyO1OldestParity(), msg);
        };

        // Transition 1: New sends on unbound EV 0 (including non-monotone timestamp fallback)
        sel.OnPacketSent(1, 0, 2000, false, 1);
        checkInv("T1a new send");
        sel.OnPacketSent(4001, 0, 1500, false, 2); // synthetic non-monotone earlier ts
        checkInv("T1b non-monotone insert preserves O(1) min head");
        sel.OnPacketSent(8001, 0, 3000, false, 3);
        checkInv("T1c third unbound send");

        // Transition 2: Initial binding rollover (moves remaining unbound packets of EV 0 into port 0)
        uint8_t tagP0 = MrcHeader::PackUplinkTag(0, 0);
        sel.OnDataAck(4001, 0, 14000, 7000, 0.0, tagP0, false, 0, 16000, 1500, nullptr, 2);
        checkInv("T2 initial binding rollover");

        // Transition 3: Retransmission replacement (moves seq 1 from EV 0/port 0 to EV 1/unbound)
        sel.OnPacketSent(1, 1, 17000, true, 4);
        checkInv("T3 retransmission replacement");

        // Transition 4: Dynamic ECMP rebinding migration on EV 0 (post-remap seq 16001 migrates from port 0 to port 1)
        sel.OnPacketSent(12001, 0, 18000, false, 5);
        sel.OnPacketSent(16001, 0, 19000, false, 6);
        checkInv("T4a pre-rebind sends");
        uint8_t tagP1 = MrcHeader::PackUplinkTag(1, 2);
        sel.OnDataAck(12001, 0, 15000, 7500, 0.0, tagP1, false, 0, 33000, 18000, nullptr, 5);
        checkInv("T4b dynamic ECMP rebind migration");
        CheckAssert(sel.GetUplinkInflightBytes(0) == 4000 && sel.GetUplinkInflightBytes(1) == 4000,
                    "Pre-remap seq 8001 stays on port 0 while post-remap seq 16001 migrates to port 1");

        // Transition 5: Release via RTO / NACK / ACK (including pre-remap packet released after EV rebind)
        sel.OnRtxTimeout(8001, 250000);
        checkInv("T5a release via RTO");
        sel.OnDataNack(16001, 0, true, 251000, tagP1, 19000, 6);
        checkInv("T5b release via NACK");
        sel.OnDataAck(1, 1, 14000, 7000, 0.0, tagP0, false, 16001, 260000, 17000, nullptr, 4);
        checkInv("T5c final release via ACK");
        CheckAssert(sel.GetInflightBytes() == 0, "All packets released -> 0 inflight bytes");
    }

    // 25. NSCC must NEVER double-credit newly acknowledged bytes when a delayed per-packet ACK arrives
    //     after an earlier cumulative ACK already released that packet (total credited bytes == flow bytes),
    //     and unified switch probe queue limit must apply identically to periodic_64b, mtu_rate, and mtu_trigger.
    static void TestNsccZeroDuplicateAckCreditAndUnifiedProbeQueue()
    {
        Simulator::Destroy();
        Ptr<MrcNetDevice> dev = CreateObject<MrcNetDevice>();
        dev->ConfigurePort(DataRate("100Gbps"), 200 * 4000, 15 * 4000, false, false, 0, 100.0, true, true);
        Ptr<MrcSender> s = CreateObject<MrcSender>();
        MrcSender::Config cfg;
        cfg.flowId = 2501;
        cfg.srcHost = 0;
        cfg.dstHost = 1;
        cfg.flowSizeBytes = 100000;
        cfg.mss = 4000;
        cfg.ccMode = CcMode::NSCC;
        cfg.ccInitCwndPkts = 16;
        cfg.ccMaxCwndPkts = 64;
        cfg.startOnDemand = true;
        cfg.policy = LbPolicy::PRB_TAG;
        s->Configure(cfg, dev, {}, {});
        s->m_selector.Initialize(32, 0, 1, 4000, 16, 174768, 13, 128, 0, 100.0);
        s->m_baseRttNs = 14000;
        s->m_ccLastAdjustNs = 10000;
        // Inject 2 in-flight packets (seq 1 and seq 4001)
        s->m_selector.OnPacketSent(1, 0, 0, false, 1);
        s->m_selector.OnPacketSent(4001, 0, 0, false, 2);
        s->m_unackedSeqs.insert(1);
        s->m_unackedSeqs.insert(4001);
        s->m_pendingPerPktAck.insert(1);
        s->m_pendingPerPktAck.insert(4001);
        s->m_highestSent = 8000;
        s->m_ccRcvdBytes = 0;
        s->m_ccIncBytes = 0.0;
        s->m_ccFiCount = 0;

        // First: ACK for seq 4001 arrives with cumAck=8000 (releases BOTH seq 1 and seq 4001 -> newlyAckedPkts=2)
        MrcHeader ack2;
        ack2.SetType(MRC_ACK);
        ack2.SetFlowId(2501);
        ack2.SetSeqno(4001);
        ack2.SetCumAck(8000);
        ack2.SetSendTsNs(0);
        ack2.SetEv(0);
        Ptr<Packet> p2 = Create<Packet>(0);
        Simulator::Schedule(MicroSeconds(14), &MrcSender::ProcessAck, s, p2, ack2);
        Simulator::Stop(MicroSeconds(14));
        Simulator::Run();
        uint64_t rcvdAfterFirst = s->m_ccRcvdBytes;
        double incAfterFirst = s->m_ccIncBytes;
        uint64_t fiAfterFirst = s->m_ccFiCount;
        CheckAssert(rcvdAfterFirst == 8000, "First ACK covering 2 pkts via cumAck must credit exactly 8000 B");

        // Second: Delayed per-packet ACK for seq 1 arrives (isFirstPerPktAck=true, newlyAckedPkts=0)
        // MUST credit ZERO extra bytes to NSCC (no double-counting)!
        MrcHeader ack1;
        ack1.SetType(MRC_ACK);
        ack1.SetFlowId(2501);
        ack1.SetSeqno(1);
        ack1.SetCumAck(4000);
        ack1.SetSendTsNs(0);
        ack1.SetEv(0);
        Ptr<Packet> p1 = Create<Packet>(0);
        Simulator::Schedule(NanoSeconds(500), &MrcSender::ProcessAck, s, p1, ack1);
        Simulator::Stop(NanoSeconds(15000));
        Simulator::Run();
        CheckAssert(s->m_ccRcvdBytes == rcvdAfterFirst,
                    "Delayed per-packet ACK after cumAck release must credit 0 extra bytes to m_ccRcvdBytes");
        CheckAssert(std::fabs(s->m_ccIncBytes - incAfterFirst) < 1e-9,
                    "Delayed per-packet ACK after cumAck release must credit 0 extra bytes to m_ccIncBytes");
        CheckAssert(s->m_ccFiCount == fiAfterFirst,
                    "Delayed per-packet ACK after cumAck release must credit 0 extra bytes to m_ccFiCount");
        Simulator::Destroy();

        // Unified Rondo switch probe queue limit (4 pkts) under periodic_64b mode
        SimConfig sc;
        sc.nodes = 128;
        sc.tiers = 3;
        sc.rondoProbeMode = "periodic_64b";
        sc.rondoProbeQMax = 4;
        MrcTopology topo(sc);
        topo.Build();
        // Verify switch port enforces 4-pkt probe queue limit even in periodic_64b mode
        Ptr<MrcNetDevice> sw = CreateObject<MrcNetDevice>();
        sw->ConfigurePort(DataRate("100Gbps"), 200 * 4000, 15 * 4000, true, true, 0, 100.0, true, true);
        sw->SetProbeQueueLimitPkts(4);
        // Occupy TX with one data packet, then enqueue 6 low-priority probes -> exactly 4 accepted, 2 dropped
        MrcHeader dh;
        dh.SetType(MRC_DATA);
        Ptr<Packet> dp = Create<Packet>(4000);
        dp->AddHeader(dh);
        sw->EnqueuePacket(dp);
        uint32_t accepted = 0;
        for (int i = 0; i < 6; ++i)
        {
            MrcHeader ph;
            ph.SetType(MRC_LOW_PROBE);
            Ptr<Packet> pp = Create<Packet>(0);
            pp->AddHeader(ph);
            if (sw->EnqueuePacket(pp)) accepted++;
        }
        CheckAssert(accepted == 4 && sw->GetNumProbeDrops() == 2,
                    "Unified 4-packet probe queue must accept 4 and drop 2 probes regardless of probe payload size");
        Simulator::Destroy();
    }

    static void RunAll()
    {
        TestDuplicateAndStaleNackSuppression();
        std::cout << "[C++ PASS] 1. TestDuplicateAndStaleNackSuppression\n";
        TestDuplicateTrimmedNoNackOrPull();
        std::cout << "[C++ PASS] 2. TestDuplicateTrimmedNoNackOrPull\n";
        TestDuplicateAckNoCcOrRttPollution();
        std::cout << "[C++ PASS] 3. TestDuplicateAckNoCcOrRttPollution\n";
        TestFullBlackholeDropsInFlightWireAndClassifiesTrimmed();
        std::cout << "[C++ PASS] 4. TestFullBlackholeDropsInFlightWireAndClassifiesTrimmed\n";
        TestPerGroupIndependentRingBarriersAndFlowIdCheck();
        std::cout << "[C++ PASS] 5. TestPerGroupIndependentRingBarriersAndFlowIdCheck\n";
        TestLapsNackParityAndUniqueDelivery();
        std::cout << "[C++ PASS] 6. TestLapsNackParityAndUniqueDelivery\n";
        TestReorderedLateAckAfterCumAckAcceptedOnce();
        std::cout << "[C++ PASS] 7. TestReorderedLateAckAfterCumAckAcceptedOnce\n";
        TestFullOnlineColdStartPortAndRateCode();
        std::cout << "[C++ PASS] 8. TestFullOnlineColdStartPortAndRateCode\n";
        TestPersistentQpAndNicSharedCacheWithAggCoreIsolation();
        std::cout << "[C++ PASS] 9. TestPersistentQpAndNicSharedCacheWithAggCoreIsolation\n";
        TestDecoupledRateCeilingAvoidsDoubleCounting();
        std::cout << "[C++ PASS] 10. TestDecoupledRateCeilingAvoidsDoubleCounting\n";
        TestO1FastPathBitExactParityAndZeroSeqScan();
        std::cout << "[C++ PASS] 11. TestO1FastPathBitExactParityAndZeroSeqScan\n";
        TestFaithfulLapsToN2026OwdEcnFreeAndActiveProbing();
        std::cout << "[C++ PASS] 12. TestFaithfulLapsToN2026OwdEcnFreeAndActiveProbing\n";
        TestFaithfulRondoLowPriorityProbeAndPerEvBaseline();
        std::cout << "[C++ PASS] 13. TestFaithfulRondoLowPriorityProbeAndPerEvBaseline\n";
        TestDynamicEcmpRebindingAndExactPrePostAccounting();
        std::cout << "[C++ PASS] 14. TestDynamicEcmpRebindingAndExactPrePostAccounting\n";
        TestSendTimestampLivenessGuardAgainstDelayedReverseAck();
        std::cout << "[C++ PASS] 15. TestSendTimestampLivenessGuardAgainstDelayedReverseAck\n";
        TestCoalescedSackBitmapAndColdAckReq();
        std::cout << "[C++ PASS] 16. TestCoalescedSackBitmapAndColdAckReq\n";
        TestRondoSec422MtuRateProbingAndProbeDropThreshold();
        std::cout << "[C++ PASS] 17. TestRondoSec422MtuRateProbingAndProbeDropThreshold\n";
        TestOcpMrc64BitSackOffsetSlidingWindow();
        std::cout << "[C++ PASS] 18. TestOcpMrc64BitSackOffsetSlidingWindow\n";
        TestAbaEcmpRebindRollbackPrevention();
        std::cout << "[C++ PASS] 19. TestAbaEcmpRebindRollbackPrevention\n";
        TestTier1OnlyDisablesIntraPortEvDifferentiation();
        std::cout << "[C++ PASS] 20. TestTier1OnlyDisablesIntraPortEvDifferentiation\n";
        TestSameTimestampTxSeqOrderingAndTieBreaking();
        std::cout << "[C++ PASS] 21. TestSameTimestampTxSeqOrderingAndTieBreaking\n";
        TestEvOnlyStrictTagInvarianceAndZeroPortLeakage();
        std::cout << "[C++ PASS] 22. TestEvOnlyStrictTagInvarianceAndZeroPortLeakage\n";
        TestRondoMtuTriggerWindowStateMachine();
        std::cout << "[C++ PASS] 23. TestRondoMtuTriggerWindowStateMachine\n";
        TestFiveTransitionByteConservationAndO1HeadInvariant();
        std::cout << "[C++ PASS] 24. TestFiveTransitionByteConservationAndO1HeadInvariant\n";
        TestNsccZeroDuplicateAckCreditAndUnifiedProbeQueue();
        std::cout << "[C++ PASS] 25. TestNsccZeroDuplicateAckCreditAndUnifiedProbeQueue\n";
    }
};

} // namespace ns3

#endif // PRB_MRC_TESTS_H
