#include "mrc-transport.h"

#include "ns3/simulator.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(MrcPullPacer);
NS_OBJECT_ENSURE_REGISTERED(MrcSender);
NS_OBJECT_ENSURE_REGISTERED(MrcReceiver);
NS_OBJECT_ENSURE_REGISTERED(MrcHost);

CcMode
ParseCcMode(const std::string& name)
{
    if (name == "fixed") return CcMode::FIXED;
    if (name == "nscc") return CcMode::NSCC;
    if (name == "swift") return CcMode::SWIFT;
    if (name == "dcqcn") return CcMode::DCQCN;
    if (name == "laps") return CcMode::LAPS;
    throw std::invalid_argument("Unknown cc_mode: " + name);
}

// -----------------------------------------------------------------------------
// MrcPullPacer
// -----------------------------------------------------------------------------
TypeId
MrcPullPacer::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcPullPacer")
                            .SetParent<Object>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcPullPacer>();
    return tid;
}

MrcPullPacer::MrcPullPacer() = default;

void
MrcPullPacer::DoDispose()
{
    if (m_nextEvent.IsPending())
    {
        Simulator::Cancel(m_nextEvent);
    }
    m_queue.clear();
    m_nicDev = nullptr;
    Object::DoDispose();
}

void
MrcPullPacer::Configure(Ptr<MrcNetDevice> nicDev, DataRate linkRate, uint32_t mss, double linkUtil)
{
    m_nicDev = nicDev;
    uint64_t bps = linkRate.GetBitRate();
    double wireBytes = static_cast<double>(mss + MrcHeader::HEADER_BYTES);
    double drainNs = (bps > 0) ? (wireBytes * 8.0 * 1e9 / (static_cast<double>(bps) * linkUtil)) : 320.0;
    m_pktDrainTime = NanoSeconds(std::max<uint64_t>(1, static_cast<uint64_t>(std::round(drainNs))));
}

void
MrcPullPacer::EnqueuePull(Ptr<Packet> pullPkt)
{
    m_queue.push_back(pullPkt);
    if (!m_active)
    {
        Time now = Simulator::Now();
        Time nextAllowed = m_lastPullTime + m_pktDrainTime;
        m_active = true;
        if (now >= nextAllowed)
        {
            m_nextEvent = Simulator::ScheduleNow(&MrcPullPacer::SendNextPull, this);
        }
        else
        {
            m_nextEvent = Simulator::Schedule(nextAllowed - now, &MrcPullPacer::SendNextPull, this);
        }
    }
}

void
MrcPullPacer::SendNextPull()
{
    if (m_queue.empty())
    {
        m_active = false;
        return;
    }
    Ptr<Packet> pkt = m_queue.front();
    m_queue.pop_front();
    m_lastPullTime = Simulator::Now();
    if (m_nicDev)
    {
        m_nicDev->EnqueuePacket(pkt);
    }
    if (!m_queue.empty())
    {
        m_nextEvent = Simulator::Schedule(m_pktDrainTime, &MrcPullPacer::SendNextPull, this);
    }
    else
    {
        m_active = false;
    }
}

// -----------------------------------------------------------------------------
// MrcSender
// -----------------------------------------------------------------------------
TypeId
MrcSender::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcSender")
                            .SetParent<Object>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcSender>();
    return tid;
}

MrcSender::MrcSender() = default;

void
MrcSender::DoDispose()
{
    if (m_rondoProbeActive)
    {
        m_rondoProbeActive = false;
        m_rondoProbeWinStops++;
    }
    if (m_rtoEvent.IsPending()) Simulator::Cancel(m_rtoEvent);
    if (m_startEvent.IsPending()) Simulator::Cancel(m_startEvent);
    if (m_probeEvent.IsPending()) Simulator::Cancel(m_probeEvent);
    m_nicDev = nullptr;
    Object::DoDispose();
}

void
MrcSender::Configure(const Config& cfg,
                     Ptr<MrcNetDevice> nicDev,
                     const std::vector<uint32_t>& uplinkIds,
                     const std::vector<double>& localUplinkGbps)
{
    m_cfg = cfg;
    m_nicDev = nicDev;
    m_selector.Configure(cfg.policy, cfg.prbParams);
    m_selector.SetOnlineHostCache(cfg.hostCache, cfg.onlineCacheMode);
    m_selector.SetRouteProperties(uplinkIds, localUplinkGbps);
    if (!cfg.lapsBaseValUs.empty())
    {
        m_selector.SetLapsBaseDelays(cfg.lapsBaseValUs, cfg.lapsProbeSerialCompUs);
    }

    uint32_t initPkts = SenderCcEnabled() ? cfg.ccInitCwndPkts : cfg.cwndPkts;
    m_cwndBytes = initPkts * cfg.mss;
    m_ccCwndD = static_cast<double>(m_cwndBytes);
    m_rtoNs = static_cast<uint64_t>(cfg.minRtoUs) * 1000ULL;

    if (!cfg.startOnDemand)
    {
        m_startEvent = Simulator::Schedule(cfg.startTime, &MrcSender::Start, this);
    }
}

void
MrcSender::TriggerStart()
{
    if (m_started || m_completed) return;
    Start();
}

void
MrcSender::Start()
{
    if (m_started || m_completed) return;
    m_started = true;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    m_actualStartUs = static_cast<double>(nowNs) * 1e-3;
    m_lastProgressNs = nowNs;
    uint32_t initPkts = SenderCcEnabled() ? m_cfg.ccInitCwndPkts : m_cfg.cwndPkts;
    m_selector.Initialize(m_cfg.numPaths,
                          m_cfg.srcHost,
                          m_cfg.dstHost,
                          m_cfg.mss,
                          initPkts,
                          m_cfg.bdpBytes,
                          m_cfg.seed,
                          m_cfg.oooBufCap,
                          nowNs,
                          m_cfg.nicLinkGbps);
    m_ccRttEpochNs = nowNs;
    m_ccLastAdjustNs = nowNs;
    uint32_t maxBytes = std::max<uint32_t>(2u * m_cfg.mss, m_cfg.ccMaxCwndPkts * m_cfg.mss);
    m_lapsExpCwnd = static_cast<double>(maxBytes);
    m_lapsNxtDecNs = nowNs;
    m_lapsNxtIncNs = nowNs;
    m_lapsIncStage = 0;

    // Schedule periodic RTO scanner (9 us granularity)
    m_rtoEvent = Simulator::Schedule(MicroSeconds(9), &MrcSender::RtoScanEvent, this);

    // Rondo (Sec. 4.2.2): schedule low-priority active probing (periodic 64B, MTU gap-filling, or gated trigger)
    if (m_cfg.policy == LbPolicy::RONDO)
    {
        if (m_cfg.prbParams.rondoMtuRateProbing)
        {
            double initRttUs = (m_cfg.bdpBytes > 0 && m_cfg.nicLinkGbps > 0.0)
                                   ? (static_cast<double>(m_cfg.bdpBytes) / (m_cfg.nicLinkGbps * 125.0))
                                   : 14.0;
            m_rondoInitBaseRttNs =
                std::max<uint64_t>(10000ULL, static_cast<uint64_t>(std::llround(initRttUs * 1000.0)));
            if (m_cfg.prbParams.rondoMtuTriggerProbing)
            {
                // Rondo Sec. 4.2.2 startup probing window (3 base RTTs)
                m_rondoProbeActive = true;
                m_rondoProbeUntilNs = nowNs + 3ULL * m_rondoInitBaseRttNs;
                m_rondoLastTriggerCheckNs = nowNs;
                m_rondoCleanEpochs = 0;
                m_rondoProbeWinStarts = 1;
                m_rondoProbeWinStops = 0;
            }
            double wireBits = static_cast<double>(m_cfg.mss + MrcHeader::HEADER_BYTES) * 8.0;
            uint64_t tMtuNs = std::max<uint64_t>(
                50ULL, static_cast<uint64_t>(std::ceil(wireBits / std::max(1.0, m_cfg.nicLinkGbps))));
            m_probeEvent = Simulator::Schedule(NanoSeconds(tMtuNs), &MrcSender::RondoProbeEvent, this);
        }
        else
        {
            m_probeEvent = Simulator::Schedule(MicroSeconds(1), &MrcSender::RondoProbeEvent, this);
        }
    }

    // Send initial window burst
    SendCcWindow();
}

uint64_t
MrcSender::MprUpperBytes() const
{
    uint64_t mprLim = m_lastAcked + static_cast<uint64_t>(m_cfg.mprPkts) * static_cast<uint64_t>(m_cfg.mss);
    if (m_cfg.flowSizeBytes > 0 && mprLim > m_cfg.flowSizeBytes)
    {
        return m_cfg.flowSizeBytes;
    }
    return mprLim;
}

bool
MrcSender::CanSendNewUnderMpr() const
{
    if (m_cfg.flowSizeBytes > 0 && m_highestSent >= m_cfg.flowSizeBytes && m_skippedPsns.empty())
    {
        return false;
    }
    if (!MprActive())
    {
        return true;
    }
    if (!m_skippedPsns.empty())
    {
        return true;
    }
    return m_highestSent < MprUpperBytes();
}

void
MrcSender::NoteMprStall(uint64_t nowNs)
{
    uint64_t mprBytes = static_cast<uint64_t>(m_cfg.mprPkts) * static_cast<uint64_t>(m_cfg.mss);
    uint64_t flightBytes = static_cast<uint64_t>(m_unackedSeqs.size()) * m_cfg.mss;
    if (flightBytes + m_cfg.mss > mprBytes)
    {
        return; // Pipe 100% full at MPR capacity (normal rwnd pacing, not HOL stall)
    }
    m_mprStallBlocked++;
    if (!m_mprStalled)
    {
        m_mprStalled = true;
        m_mprStallStartNs = nowNs;
        m_mprStallEvents++;
    }
}

void
MrcSender::MaybeEndMprStall(uint64_t nowNs, bool force)
{
    if (m_mprStalled &&
        (force || CanSendNewUnderMpr() ||
         (m_cfg.flowSizeBytes > 0 && m_highestSent >= m_cfg.flowSizeBytes && m_skippedPsns.empty())))
    {
        if (nowNs > m_mprStallStartNs)
        {
            m_mprStallTimeNs += (nowNs - m_mprStallStartNs);
        }
        m_mprStalled = false;
    }
}

uint64_t
MrcSender::SelectNextNewSeqno(uint16_t chosenEv, uint64_t nowNs)
{
    uint64_t limit = m_cfg.flowSizeBytes;
    if (MprActive())
    {
        uint64_t mprLim = m_lastAcked + static_cast<uint64_t>(m_cfg.mprPkts) * static_cast<uint64_t>(m_cfg.mss);
        limit = (limit > 0) ? std::min(limit, mprLim) : mprLim;
    }
    if (!m_selector.UsesPsnSkip())
    {
        if (limit > 0 && m_highestSent >= limit) return 0;
        uint64_t seq = m_highestSent + 1;
        m_highestSent += m_cfg.mss;
        return seq;
    }

    uint64_t remFresh = (m_highestSent < limit) ? ((limit - m_highestSent + m_cfg.mss - 1) / m_cfg.mss) : 0;
    uint64_t totalAvail = static_cast<uint64_t>(m_skippedPsns.size()) + remFresh;
    if (totalAvail == 0) return 0;

    uint32_t skip = m_selector.PsnSkipForEv(chosenEv, nowNs);
    if (static_cast<uint64_t>(skip) >= totalAvail)
    {
        skip = static_cast<uint32_t>(totalAvail - 1);
    }

    if (skip < m_skippedPsns.size())
    {
        auto it = m_skippedPsns.begin();
        std::advance(it, skip);
        uint64_t seq = *it;
        m_skippedPsns.erase(it);
        return seq;
    }
    uint32_t needSkip = skip - static_cast<uint32_t>(m_skippedPsns.size());
    for (uint32_t k = 0; k < needSkip && m_highestSent + m_cfg.mss < limit; ++k)
    {
        m_skippedPsns.insert(m_highestSent + 1);
        m_highestSent += m_cfg.mss;
    }
    if (m_highestSent < limit)
    {
        uint64_t seq = m_highestSent + 1;
        m_highestSent += m_cfg.mss;
        return seq;
    }
    auto it = m_skippedPsns.begin();
    uint64_t seq = *it;
    m_skippedPsns.erase(it);
    return seq;
}

void
MrcSender::SendOnePacket(uint64_t seqno, uint16_t ev, bool retransmit, uint32_t pacerNo)
{
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint64_t remaining = (m_cfg.flowSizeBytes >= seqno) ? (m_cfg.flowSizeBytes - seqno + 1) : m_cfg.mss;
    uint16_t payloadBytes = static_cast<uint16_t>(std::min<uint64_t>(m_cfg.mss, remaining));
    bool lastPkt = (seqno + m_cfg.mss - 1 >= m_cfg.flowSizeBytes);

    MrcHeader hdr;
    hdr.SetType(MRC_DATA);
    hdr.SetFlowId(m_cfg.flowId);
    hdr.SetSrcHost(m_cfg.srcHost);
    hdr.SetDstHost(m_cfg.dstHost);
    hdr.SetSeqno(seqno);
    hdr.SetSendTsNs(nowNs);
    hdr.SetPacerNo(pacerNo);
    hdr.SetEv(ev);
    hdr.SetPayloadBytes(payloadBytes);
    if (lastPkt) hdr.AddFlag(MRC_FLAG_LAST);
    if (retransmit) hdr.AddFlag(MRC_FLAG_RETX);
    if (m_cfg.coldAckReq && m_selector.HasUnboundEvs()) hdr.SetAckReq(true);

    uint64_t txSeq = m_cfg.prbParams.useTxSeq ? (++m_txSeqCounter) : 0ULL;
    m_selector.OnPacketSent(seqno, ev, nowNs, retransmit, txSeq);
    m_unackedSeqs.insert(seqno);
    if (!retransmit)
    {
        m_pendingPerPktAck.insert(seqno);
    }
    m_lastProgressNs = nowNs;

    uint64_t feederDrainNs = m_nicDev ? m_nicDev->GetQueueDrainNs() : 0;
    m_sentTimesNs[seqno] = nowNs + feederDrainNs;
    m_lastSendTsNs[seqno] = nowNs;

    if (retransmit)
    {
        m_rtxPackets++;
    }
    else
    {
        m_newPackets++;
    }

    Ptr<Packet> pkt = Create<Packet>(payloadBytes);
    pkt->AddHeader(hdr);
    MrcTxSeqTag txTag;
    txTag.SetTxSeq(txSeq);
    pkt->AddPacketTag(txTag);
    if (m_nicDev)
    {
        m_nicDev->EnqueuePacket(pkt);
    }

    // Faithful LAPS (ToN 2026 Alg. 1 / Sec. III-H): emit at most 1 active probe if ChooseLaps flagged an outdated path
    if (m_cfg.policy == LbPolicy::LAPS_JOINT)
    {
        uint16_t probeEv = 0;
        if (m_selector.PopPendingLapsProbeEv(probeEv))
        {
            SendProbe(probeEv, false);
        }
    }
}

void
MrcSender::SendProbe(uint16_t ev, bool lowPriority, uint32_t payloadBytes)
{
    if (m_completed || !m_nicDev) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    MrcHeader ph;
    ph.SetType(lowPriority ? MRC_LOW_PROBE : MRC_PROBE);
    ph.SetFlowId(m_cfg.flowId);
    ph.SetSrcHost(m_cfg.srcHost);
    ph.SetDstHost(m_cfg.dstHost);
    ph.SetSeqno(0);
    ph.SetSendTsNs(nowNs);
    ph.SetEv(ev);
    ph.SetPacerNo(lowPriority ? 1u : 0u);
    Ptr<Packet> pkt = Create<Packet>(payloadBytes);
    pkt->AddHeader(ph);
    if (lowPriority)
    {
        m_rondoProbePkts++;
        m_rondoProbeBytes += pkt->GetSize();
    }
    m_nicDev->EnqueuePacket(pkt);
}

void
MrcSender::UpdateRondoProbeTrigger(uint64_t nowNs)
{
    uint64_t baseRttNs = (m_baseRttNs > 0) ? m_baseRttNs : m_rondoInitBaseRttNs;
    if (baseRttNs < 1000ULL) baseRttNs = 14000ULL;

    if (m_rondoProbeActive)
    {
        if (nowNs >= m_rondoProbeUntilNs)
        {
            m_rondoProbeActive = false;
            m_rondoProbeWinStops++;
            m_rondoLastTriggerCheckNs = nowNs;
            m_rondoCleanEpochs = 0;
        }
        return;
    }

    if (nowNs < m_rondoLastTriggerCheckNs + baseRttNs) return;
    m_rondoLastTriggerCheckNs = nowNs;

    // Rondo Sec. 4.2.2 runtime trigger: all data packets sent at least one base RTT ago are acknowledged
    bool allOlderAcked = (m_highestSent > 0);
    for (const auto& kv : m_lastSendTsNs)
    {
        if (nowNs >= kv.second + baseRttNs)
        {
            allOlderAcked = false;
            break;
        }
    }
    if (allOlderAcked)
    {
        m_rondoCleanEpochs++;
        if (m_rondoCleanEpochs >= 5u)
        {
            m_rondoProbeActive = true;
            m_rondoProbeUntilNs = nowNs + 3ULL * baseRttNs;
            m_rondoCleanEpochs = 0;
            m_rondoProbeWinStarts++;
        }
    }
    else
    {
        m_rondoCleanEpochs = 0;
    }
}

void
MrcSender::RondoProbeEvent()
{
    if (m_completed) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    if (m_cfg.prbParams.rondoMtuRateProbing)
    {
        // Rondo Sec. 4.2.2 capacity probing: either continuous idle-slot gap-filling (mtu_rate)
        // or gated startup + 5-clean-epoch -> 3-base-RTT runtime probing (mtu_trigger).
        if (m_highestSent >= m_cfg.flowSizeBytes && m_skippedPsns.empty() && m_rtxQueue.empty())
        {
            return;
        }
        bool triggerAllowed = true;
        if (m_cfg.prbParams.rondoMtuTriggerProbing)
        {
            UpdateRondoProbeTrigger(nowNs);
            triggerAllowed = m_rondoProbeActive;
        }
        bool dataBlocked =
            (static_cast<uint64_t>(m_unackedSeqs.size()) * m_cfg.mss + m_cfg.mss > m_cwndBytes) ||
            !CanSendNewUnderMpr();
        bool nicIdleForProbe =
            (m_nicDev != nullptr && m_nicDev->GetLowQueueBytes() == 0 && m_nicDev->GetProbeQueueCount() == 0);
        if (triggerAllowed && dataBlocked && nicIdleForProbe)
        {
            uint16_t ev = m_selector.NextRondoMtuProbeEv(nowNs);
            SendProbe(ev, true, m_cfg.mss);
        }
        double wireBits = static_cast<double>(m_cfg.mss + MrcHeader::HEADER_BYTES) * 8.0;
        uint64_t tMtuNs = std::max<uint64_t>(
            50ULL, static_cast<uint64_t>(std::ceil(wireBits / std::max(1.0, m_cfg.nicLinkGbps))));
        m_probeEvent = Simulator::Schedule(NanoSeconds(tMtuNs), &MrcSender::RondoProbeEvent, this);
        return;
    }

    std::vector<uint16_t> evs;
    m_selector.PopRondoProbeEvs(nowNs, evs, 4u);
    for (uint16_t ev : evs)
    {
        SendProbe(ev, true, 0u);
    }
    uint64_t periodNs = (m_baseRttNs > 0) ? std::max<uint64_t>(m_baseRttNs, 14000ULL) : 14000ULL;
    m_probeEvent = Simulator::Schedule(NanoSeconds(periodNs), &MrcSender::RondoProbeEvent, this);
}

void
MrcSender::ProcessProbeAck(const MrcHeader& hdr)
{
    if (m_completed) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint64_t sendTsNs = hdr.GetSendTsNs();
    uint64_t rttNs = (nowNs > sendTsNs) ? (nowNs - sendTsNs) : 1000ULL;
    uint64_t fwdDelayNs = hdr.GetAuxTsNs();
    bool ecnMarked = hdr.HasFlag(MRC_FLAG_ECN_ECHO);
    bool isLowProbe = (hdr.GetPacerNo() == 1u);
    if (isLowProbe)
    {
        m_rondoProbeAcks++;
    }

    m_selector.OnProbeAck(hdr.GetEv(), rttNs, fwdDelayNs, ecnMarked, isLowProbe, nowNs);
    if (SenderCcEnabled())
    {
        UpdateCcOnAck(rttNs, ecnMarked);
        SendCcWindow();
    }
}

void
MrcSender::SendCcWindow()
{
    if (m_completed) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());

    while (static_cast<uint64_t>(m_unackedSeqs.size()) * m_cfg.mss + m_cfg.mss <= m_cwndBytes)
    {
        if (!m_rtxQueue.empty())
        {
            uint64_t seqno = m_rtxQueue.front();
            m_rtxQueue.pop_front();
            m_rtxInQueue.erase(seqno);
            if (seqno <= m_lastAcked) continue;
            uint16_t ev = m_selector.ChooseForPacket(nowNs, true);
            SendOnePacket(seqno, ev, true, 0);
            continue;
        }
        if (m_highestSent >= m_cfg.flowSizeBytes && m_skippedPsns.empty())
        {
            break;
        }
        if (!CanSendNewUnderMpr())
        {
            NoteMprStall(nowNs);
            break;
        }
        uint16_t ev = m_selector.ChooseForPacket(nowNs, false);
        uint64_t nextSeq = SelectNextNewSeqno(ev, nowNs);
        if (nextSeq == 0) break;
        SendOnePacket(nextSeq, ev, false, 0);
    }
}

void
MrcSender::DrainBankedPulls()
{
    if (m_completed || SenderCcEnabled()) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());

    while (m_bankedPulls > 0)
    {
        if (!m_rtxQueue.empty())
        {
            uint64_t seqno = m_rtxQueue.front();
            m_rtxQueue.pop_front();
            m_rtxInQueue.erase(seqno);
            if (seqno <= m_lastAcked) continue;
            m_bankedPulls--;
            uint16_t ev = m_selector.ChooseForPacket(nowNs, true);
            SendOnePacket(seqno, ev, true, 0);
            continue;
        }
        if (m_highestSent >= m_cfg.flowSizeBytes && m_skippedPsns.empty())
        {
            m_bankedPulls = 0;
            break;
        }
        if (!CanSendNewUnderMpr())
        {
            NoteMprStall(nowNs);
            break;
        }
        if (static_cast<uint64_t>(m_unackedSeqs.size()) * m_cfg.mss + m_cfg.mss > m_cwndBytes)
        {
            break;
        }
        m_bankedPulls--;
        uint16_t ev = m_selector.ChooseForPacket(nowNs, false);
        uint64_t nextSeq = SelectNextNewSeqno(ev, nowNs);
        if (nextSeq == 0) break;
        SendOnePacket(nextSeq, ev, false, 0);
    }
}

void
MrcSender::ProcessPull(const MrcHeader& hdr)
{
    (void)hdr;
    if (m_completed || SenderCcEnabled()) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    m_lastProgressNs = nowNs;

    if (!m_rtxQueue.empty())
    {
        while (!m_rtxQueue.empty())
        {
            uint64_t seqno = m_rtxQueue.front();
            m_rtxQueue.pop_front();
            m_rtxInQueue.erase(seqno);
            if (seqno <= m_lastAcked) continue;
            uint16_t ev = m_selector.ChooseForPacket(nowNs, true);
            SendOnePacket(seqno, ev, true, 0);
            return;
        }
    }

    if (m_highestSent >= m_cfg.flowSizeBytes && m_skippedPsns.empty())
    {
        return;
    }
    if (!CanSendNewUnderMpr())
    {
        NoteMprStall(nowNs);
        if (m_bankedPulls < m_cfg.cwndPkts) m_bankedPulls++;
        return;
    }
    if (static_cast<uint64_t>(m_unackedSeqs.size()) * m_cfg.mss + m_cfg.mss > m_cwndBytes)
    {
        if (m_bankedPulls < m_cfg.cwndPkts) m_bankedPulls++;
        return;
    }
    uint16_t ev = m_selector.ChooseForPacket(nowNs, false);
    uint64_t nextSeq = SelectNextNewSeqno(ev, nowNs);
    if (nextSeq != 0)
    {
        SendOnePacket(nextSeq, ev, false, 0);
    }
}

void
MrcSender::ProcessAck(Ptr<Packet> pkt, const MrcHeader& hdr)
{
    if (m_completed) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint64_t ackno = hdr.GetSeqno();
    uint64_t cumAck = hdr.GetCumAck();
    uint64_t rttNs = (nowNs > hdr.GetSendTsNs()) ? (nowNs - hdr.GetSendTsNs()) : 1000ULL;
    bool ecnMarked = hdr.HasFlag(MRC_FLAG_ECN_ECHO);
    bool isDupFlag = hdr.HasFlag(MRC_FLAG_DUP_ACK);

    std::vector<uint64_t> sackSeqs;
    uint64_t pktTxSeq = 0;
    if (pkt)
    {
        MrcSackBitmapTag bmTag;
        if (pkt->PeekPacketTag(bmTag) && bmTag.HasAny())
        {
            bmTag.ExtractSeqs(cumAck, m_cfg.mss, sackSeqs);
        }
        MrcTxSeqTag txTag;
        if (pkt->PeekPacketTag(txTag))
        {
            pktTxSeq = txTag.GetTxSeq();
        }
    }

    // Strictly separate:
    //  1) Outstanding-window release (m_unackedSeqs, batch-cleared by cumAck + SACK bitmap for window/MPR/RTO)
    //  2) Per-packet ACK telemetry deduplication (m_pendingPerPktAck, cleared ONLY by ackno's own
    //     non-duplicate ACK so reverse-path reordered ACKs arriving after a cumAck jump are NOT
    //     misclassified as duplicates and still deliver their single genuine RTT/ECN/LB/CC sample)
    uint32_t newlyAckedPkts = 0;
    bool wasUnacked = (m_unackedSeqs.erase(ackno) > 0);
    if (wasUnacked) newlyAckedPkts++;
    bool cumAdvanced = (cumAck > m_lastAcked);
    bool isFirstPerPktAck = (!isDupFlag && (m_pendingPerPktAck.erase(ackno) > 0));

    m_sentTimesNs.erase(ackno);
    m_lastSendTsNs.erase(ackno);
    m_seqRetxCount.erase(ackno);

    bool sackReleasedAny = false;
    for (uint64_t s : sackSeqs)
    {
        if (m_unackedSeqs.erase(s) > 0)
        {
            newlyAckedPkts++;
            sackReleasedAny = true;
        }
        m_sentTimesNs.erase(s);
        m_lastSendTsNs.erase(s);
        m_seqRetxCount.erase(s);
    }

    if (cumAdvanced)
    {
        m_lastAcked = cumAck;
        while (!m_sentTimesNs.empty() && m_sentTimesNs.begin()->first <= m_lastAcked)
        {
            m_sentTimesNs.erase(m_sentTimesNs.begin());
        }
        while (!m_lastSendTsNs.empty() && m_lastSendTsNs.begin()->first <= m_lastAcked)
        {
            m_lastSendTsNs.erase(m_lastSendTsNs.begin());
        }
        while (!m_unackedSeqs.empty() && *m_unackedSeqs.begin() <= m_lastAcked)
        {
            m_unackedSeqs.erase(m_unackedSeqs.begin());
            newlyAckedPkts++;
        }
        while (!m_seqRetxCount.empty() && m_seqRetxCount.begin()->first <= m_lastAcked)
        {
            m_seqRetxCount.erase(m_seqRetxCount.begin());
        }
    }

    if (!isFirstPerPktAck && !wasUnacked && !cumAdvanced && !sackReleasedAny)
    {
        // Pure duplicate ACK: no new delivery or telemetry information -> NEVER re-drive RTT, CC, or LB
        m_dupAcks++;
        return;
    }

    m_lastProgressNs = nowNs;

    const std::vector<uint64_t>* sackPtr = sackSeqs.empty() ? nullptr : &sackSeqs;
    if (isFirstPerPktAck)
    {
        // Strictly first-ever non-duplicate ACK for ackno (including reverse-path reordered ACKs
        // whose seqno was already covered by an earlier cumAck) -> drive RTT, LB, and CC exactly once
        m_dataAcks++;
        if (m_baseRttNs == 0 || rttNs < m_baseRttNs)
        {
            m_baseRttNs = rttNs;
        }
        if (m_srttNs == 0)
        {
            m_srttNs = rttNs;
            m_rttVarNs = rttNs / 2;
        }
        else
        {
            uint64_t diff = (rttNs > m_srttNs) ? (rttNs - m_srttNs) : (m_srttNs - rttNs);
            m_rttVarNs = (3 * m_rttVarNs + diff) / 4;
            m_srttNs = (7 * m_srttNs + rttNs) / 8;
        }
        uint64_t minRtoNs = static_cast<uint64_t>(m_cfg.minRtoUs) * 1000ULL;
        m_rtoNs = std::max(minRtoNs, m_srttNs + 4 * m_rttVarNs);

        double intQdUs = static_cast<double>(hdr.GetIntQdelayNs()) * 1e-3;
        m_selector.OnDataAck(ackno,
                             hdr.GetEv(),
                             rttNs,
                             hdr.GetAuxTsNs(),
                             intQdUs,
                             hdr.GetUplinkTag(),
                             ecnMarked,
                             m_lastAcked,
                             nowNs,
                             hdr.GetSendTsNs(),
                             sackPtr,
                             pktTxSeq);
    }
    else
    {
        // Duplicate-flagged ACK releasing an unacked seqno (e.g. original ACK lost in physical blackhole)
        // or duplicate ACK carrying a cumulative/SACK advance: release selector accounting cleanly without
        // injecting duplicate RTT/ECN/LB/CC feedback
        m_dupAcks++;
        m_selector.OnDuplicateAckRelease(wasUnacked ? ackno : 0, m_lastAcked, nowNs, sackPtr);
    }

    if (m_lastAcked >= m_cfg.flowSizeBytes)
    {
        FinishFlow(nowNs);
        return;
    }

    MaybeEndMprStall(nowNs, false);

    if (SenderCcEnabled())
    {
        if (isFirstPerPktAck)
        {
            UpdateCcOnAck(rttNs, ecnMarked, newlyAckedPkts);
        }
        SendCcWindow();
    }
    else
    {
        DrainBankedPulls();
    }
}

void
MrcSender::ProcessNack(Ptr<Packet> pkt, const MrcHeader& hdr)
{
    if (m_completed) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint64_t seqno = hdr.GetSeqno();
    bool ecnMarked = hdr.HasFlag(MRC_FLAG_ECN_ECHO);
    uint64_t pktTxSeq = 0;
    if (pkt)
    {
        MrcTxSeqTag txTag;
        if (pkt->PeekPacketTag(txTag)) pktTxSeq = txTag.GetTxSeq();
    }

    // 1. Reject stale NACK for already-acknowledged or non-outstanding seqno
    if (seqno <= m_lastAcked || m_unackedSeqs.find(seqno) == m_unackedSeqs.end())
    {
        m_dupNacks++;
        return;
    }
    // 2. Reject stale NACK from an earlier transmission after seqno was already retransmitted
    auto itTs = m_lastSendTsNs.find(seqno);
    if (itTs != m_lastSendTsNs.end() && hdr.GetSendTsNs() != itTs->second)
    {
        m_dupNacks++;
        return;
    }
    // 3. Reject duplicate NACK if seqno is already queued for retransmission
    if (m_rtxInQueue.find(seqno) != m_rtxInQueue.end())
    {
        m_dupNacks++;
        return;
    }

    // Genuine first NACK for the active transmission of seqno
    m_dataNacks++;
    m_lastProgressNs = nowNs;
    m_sentTimesNs.erase(seqno);
    m_lastSendTsNs.erase(seqno);
    m_unackedSeqs.erase(seqno);
    m_selector.OnDataNack(seqno, hdr.GetEv(), ecnMarked, nowNs, hdr.GetUplinkTag(), hdr.GetSendTsNs(), pktTxSeq);

    m_rtxQueue.push_back(seqno);
    m_rtxInQueue.insert(seqno);

    if (SenderCcEnabled())
    {
        UpdateCcOnNack(ecnMarked);
        SendCcWindow();
    }
    else
    {
        DrainBankedPulls();
    }
}

void
MrcSender::UpdateCcOnAck(uint64_t rttNs, bool ecnMarked, uint32_t ackedPkts)
{
    if (!SenderCcEnabled() || rttNs == 0) return;
    uint32_t nPkts = ackedPkts;
    uint64_t ackedBytes = static_cast<uint64_t>(nPkts) * m_cfg.mss;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint32_t minBytes = 2u * m_cfg.mss;
    uint32_t maxBytes = std::max<uint32_t>(minBytes, m_cfg.ccMaxCwndPkts * m_cfg.mss);

    // Rondo native multipath ARCC window controller
    if (m_cfg.policy == LbPolicy::RONDO)
    {
        m_cwndBytes = m_selector.RondoTargetCwndBytes(minBytes, maxBytes);
        m_ccCwndD = static_cast<double>(m_cwndBytes);
        m_selector.SetCwndPkts(std::max<uint32_t>(1, m_cwndBytes / m_cfg.mss));
        return;
    }

    uint64_t baseRttNs = (m_baseRttNs > 0) ? m_baseRttNs : rttNs;
    uint64_t qdelayNs = (rttNs > baseRttNs) ? (rttNs - baseRttNs) : 0;
    double rttUs = static_cast<double>(rttNs) * 1e-3;
    double baseUs = std::max(1.0, static_cast<double>(baseRttNs) * 1e-3);

    CcMode effMode = m_cfg.ccMode;
    if (m_cfg.policy == LbPolicy::LAPS_JOINT) effMode = CcMode::LAPS;

    if (effMode == CcMode::NSCC)
    {
        // UEC NSCC (SMaRTT)
        uint64_t targetQNs = std::max<uint64_t>(baseRttNs / 2, 6000ULL);
        m_ccAvgDelayNs = (m_ccAvgDelayNs == 0) ? qdelayNs : ((7 * m_ccAvgDelayNs + qdelayNs) / 8);
        m_ccRcvdBytes += ackedBytes;

        if (!ecnMarked && qdelayNs >= targetQNs)
        {
            m_ccIncBytes += static_cast<double>(nPkts) * static_cast<double>(m_cfg.mss) * static_cast<double>(m_cfg.mss);
            m_ccFiCount = 0;
            m_ccFastInc = false;
        }
        else if (!ecnMarked && qdelayNs < targetQNs)
        {
            if (qdelayNs < 1000ULL)
            {
                m_ccFiCount += ackedBytes;
                if (m_ccFiCount > m_cwndBytes || m_ccFastInc)
                {
                    m_ccCwndD += 0.25 * static_cast<double>(ackedBytes);
                    m_ccFastInc = true;
                }
            }
            else
            {
                m_ccFiCount = 0;
                m_ccFastInc = false;
            }
            if (!m_ccFastInc)
            {
                double frac = static_cast<double>(targetQNs - qdelayNs) / std::max(1.0, static_cast<double>(targetQNs));
                m_ccIncBytes += static_cast<double>(nPkts) * (1.0 + 3.0 * frac) * static_cast<double>(m_cfg.mss) *
                                static_cast<double>(m_cfg.mss);
            }
        }
        else if (ecnMarked && qdelayNs >= targetQNs)
        {
            m_ccFiCount = 0;
            m_ccFastInc = false;
            if (m_ccAvgDelayNs > targetQNs && nowNs >= m_ccLastDecNs + baseRttNs)
            {
                double gamma = 0.8;
                double dec = 1.0 - gamma * static_cast<double>(m_ccAvgDelayNs - targetQNs) /
                                       std::max(1.0, static_cast<double>(m_ccAvgDelayNs));
                m_ccCwndD *= std::max(dec, 0.5);
                m_ccLastDecNs = nowNs;
            }
        }
        if (m_ccRcvdBytes >= m_cwndBytes || nowNs >= m_ccLastAdjustNs + baseRttNs)
        {
            m_ccCwndD += m_ccIncBytes / std::max(static_cast<double>(m_cfg.mss), m_ccCwndD);
            m_ccIncBytes = 0.0;
            m_ccRcvdBytes = 0;
            m_ccLastAdjustNs = nowNs;
        }
    }
    else if (effMode == CcMode::SWIFT)
    {
        // Swift (SIGCOMM'20 + NASA-NJU/PrioPlus RoCEv2Swift): delay-based AIMD with flow-scaling target
        double cwndPkts = std::max(1.0, m_ccCwndD / static_cast<double>(m_cfg.mss));
        double fsDelay = std::min(12.0, std::max(0.0, 12.0 / std::sqrt(cwndPkts) - 1.5));
        double targetUs = baseUs + 4.0 + fsDelay;
        if (rttUs < targetUs)
        {
            m_ccCwndD += static_cast<double>(m_cfg.mss) / cwndPkts;
        }
        else if (nowNs >= m_ccLastDecNs + rttNs)
        {
            double dec = 1.0 - 0.8 * (rttUs - targetUs) / std::max(rttUs, 1.0);
            m_ccCwndD *= std::max(dec, 0.5);
            m_ccLastDecNs = nowNs;
        }
    }
    else if (effMode == CcMode::DCQCN)
    {
        // DCQCN (SIGCOMM'15 + NASA-NJU/PrioPlus RoCEv2Dcqcn): ECN-alpha EWMA + multiplicative cut
        m_ccRttAcks++;
        if (ecnMarked) m_ccRttEcns++;
        if (nowNs >= m_ccRttEpochNs + baseRttNs && m_ccRttAcks > 0)
        {
            double f = static_cast<double>(m_ccRttEcns) / static_cast<double>(m_ccRttAcks);
            const double g = 1.0 / 16.0;
            m_ccDcqcnAlpha = (1.0 - g) * m_ccDcqcnAlpha + g * f;
            if (m_ccRttEcns > 0)
            {
                m_ccCwndD *= std::max(0.5, 1.0 - m_ccDcqcnAlpha * 0.5);
            }
            else
            {
                m_ccCwndD += static_cast<double>(m_cfg.mss);
            }
            m_ccRttAcks = 0;
            m_ccRttEcns = 0;
            m_ccRttEpochNs = nowNs;
        }
    }
    else if (effMode == CcMode::LAPS)
    {
        // Faithful LAPS (IEEE ToN June 2026 Algorithm 2, p.5990):
        // Strictly ECN-FREE, driven exclusively by real-time ONE-WAY path delays across all valid paths.
        //   T = max_p baseVal(p),  t = min_p realVal(p)
        //   Only cuts cwnd when ALL valid paths exceed T (t > T), once per 2*max(t,T) window;
        //   otherwise AIMD + Hyper Rate Increase (HAI) after N=5 consecutive increases.
        if (m_lapsExpCwnd <= 0.0)
        {
            double bdpInit = std::max(static_cast<double>(minBytes), static_cast<double>(m_cfg.bdpBytes));
            m_lapsExpCwnd = std::min(static_cast<double>(maxBytes), bdpInit);
        }
        double T = 0.0;
        double t = 0.0;
        if (m_selector.LapsGetCongestionMetrics(nowNs, T, t))
        {
            uint64_t winNs = static_cast<uint64_t>(std::max(2.0 * std::max(t, T), 2.0) * 1000.0);
            if (t > T && nowNs >= m_lapsNxtDecNs)
            {
                m_lapsExpCwnd = m_ccCwndD;
                m_ccCwndD = std::max(static_cast<double>(minBytes), 0.5 * m_ccCwndD);
                m_lapsNxtDecNs = nowNs + winNs;
                m_lapsNxtIncNs = std::max(m_lapsNxtIncNs, nowNs + winNs);
                m_lapsIncStage = 0;
            }
            else if (t <= T && nowNs >= m_lapsNxtIncNs)
            {
                m_lapsIncStage++;
                if (m_lapsIncStage > 5u)
                {
                    m_lapsExpCwnd = std::min(static_cast<double>(maxBytes), 2.0 * m_lapsExpCwnd);
                }
                m_ccCwndD = std::min(static_cast<double>(maxBytes), 0.5 * (m_lapsExpCwnd + m_ccCwndD));
                m_lapsNxtIncNs = nowNs + winNs;
            }
        }
    }

    m_ccCwndD = std::max(static_cast<double>(minBytes), std::min(static_cast<double>(maxBytes), m_ccCwndD));
    m_cwndBytes = static_cast<uint32_t>(m_ccCwndD);
    m_selector.SetCwndPkts(std::max<uint32_t>(1, m_cwndBytes / m_cfg.mss));
}

void
MrcSender::UpdateCcOnNack(bool ecnMarked)
{
    if (!SenderCcEnabled()) return;
    uint32_t minBytes = 2u * m_cfg.mss;
    uint32_t maxBytes = std::max<uint32_t>(minBytes, m_cfg.ccMaxCwndPkts * m_cfg.mss);
    if (m_cfg.policy == LbPolicy::RONDO)
    {
        m_cwndBytes = m_selector.RondoTargetCwndBytes(minBytes, maxBytes);
        m_ccCwndD = static_cast<double>(m_cwndBytes);
        m_selector.SetCwndPkts(std::max<uint32_t>(1, m_cwndBytes / m_cfg.mss));
        return;
    }
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint64_t baseRttNs = (m_baseRttNs > 0) ? m_baseRttNs : 14000ULL;
    CcMode effMode = (m_cfg.policy == LbPolicy::LAPS_JOINT) ? CcMode::LAPS : m_cfg.ccMode;
    if (effMode == CcMode::NSCC)
    {
        m_ccCwndD = std::max(static_cast<double>(minBytes), m_ccCwndD - static_cast<double>(m_cfg.mss));
    }
    else if (effMode == CcMode::LAPS)
    {
        // Faithful LAPS does not use ECN; on real trimmed overflow NACK, reduce gently once per RTT
        if (nowNs >= m_lapsNxtDecNs)
        {
            m_ccCwndD = std::max(static_cast<double>(minBytes), m_ccCwndD - static_cast<double>(m_cfg.mss));
            m_lapsNxtDecNs = nowNs + baseRttNs;
            m_lapsIncStage = 0;
        }
    }
    else if (ecnMarked && nowNs >= m_ccLastDecNs + baseRttNs)
    {
        m_ccCwndD = std::max(static_cast<double>(minBytes), m_ccCwndD * 0.7);
        m_ccLastDecNs = nowNs;
    }
    else
    {
        m_ccCwndD = std::max(static_cast<double>(minBytes), m_ccCwndD - 0.5 * static_cast<double>(m_cfg.mss));
    }
    m_cwndBytes = static_cast<uint32_t>(m_ccCwndD);
    m_selector.SetCwndPkts(std::max<uint32_t>(1, m_cwndBytes / m_cfg.mss));
}

void
MrcSender::UpdateCcOnRto()
{
    if (!SenderCcEnabled()) return;
    uint32_t minBytes = 2u * m_cfg.mss;
    uint32_t maxBytes = std::max<uint32_t>(minBytes, m_cfg.ccMaxCwndPkts * m_cfg.mss);
    if (m_cfg.policy == LbPolicy::RONDO)
    {
        m_cwndBytes = m_selector.RondoTargetCwndBytes(minBytes, maxBytes);
        m_ccCwndD = static_cast<double>(m_cwndBytes);
        m_selector.SetCwndPkts(std::max<uint32_t>(1, m_cwndBytes / m_cfg.mss));
        return;
    }
    m_ccCwndD = std::max(static_cast<double>(minBytes), m_ccCwndD * 0.5);
    m_cwndBytes = static_cast<uint32_t>(m_ccCwndD);
    m_ccLastDecNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    m_selector.SetCwndPkts(std::max<uint32_t>(1, m_cwndBytes / m_cfg.mss));
}

void
MrcSender::RtoScanEvent()
{
    if (m_completed) return;
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    uint64_t capNs = static_cast<uint64_t>(m_cfg.rtoBackoffCapUs) * 1000ULL;

    std::vector<uint64_t> due;
    for (const auto& kv : m_sentTimesNs)
    {
        if (kv.second + m_rtoNs <= nowNs)
        {
            due.push_back(kv.first);
        }
    }

    if (!due.empty())
    {
        for (uint64_t seqno : due)
        {
            m_sentTimesNs.erase(seqno);
            m_seqRetxCount[seqno]++;
            m_selector.OnRtxTimeout(seqno, nowNs);
            uint16_t ev = m_selector.ChooseForPacket(nowNs, true);
            SendOnePacket(seqno, ev, true, 0);
        }
        // RFC 6298 flow-level exponential RTO backoff (reset on next ACK RTT sample)
        m_rtoNs = std::min(capNs, m_rtoNs * 2ULL);
        if (SenderCcEnabled())
        {
            UpdateCcOnRto();
            SendCcWindow();
        }
        else
        {
            // Under full physical blackholes, MRC_PULL tokens can be lost on the broken link;
            // restore pull credits up to cwnd on RTO so pull-paced FIXED flows never deadlock.
            uint32_t inFlight = static_cast<uint32_t>(m_unackedSeqs.size());
            if (inFlight + m_bankedPulls < m_cfg.cwndPkts)
            {
                uint32_t deficit = m_cfg.cwndPkts - (inFlight + m_bankedPulls);
                m_bankedPulls += std::min<uint32_t>(static_cast<uint32_t>(due.size()), deficit);
            }
            DrainBankedPulls();
        }
    }
    else if (!SenderCcEnabled() && m_unackedSeqs.empty() && m_bankedPulls == 0 &&
             (m_highestSent < m_cfg.flowSizeBytes || !m_skippedPsns.empty()) &&
             nowNs >= m_lastProgressNs + m_rtoNs)
    {
        // Watchdog for FIXED mode if all in-flight packets were ACKed while their PULLs were dropped
        m_bankedPulls = m_cfg.cwndPkts;
        m_lastProgressNs = nowNs;
        DrainBankedPulls();
    }

    if (!m_completed)
    {
        m_rtoEvent = Simulator::Schedule(MicroSeconds(9), &MrcSender::RtoScanEvent, this);
    }
}

void
MrcSender::FinishFlow(uint64_t nowNs)
{
    m_completed = true;
    m_endUs = static_cast<double>(nowNs) * 1e-3;
    MaybeEndMprStall(nowNs, true);
    m_selector.FinalizeDiagnostics(nowNs);
    m_sentTimesNs.clear();
    m_lastSendTsNs.clear();
    m_unackedSeqs.clear();
    m_pendingPerPktAck.clear();
    m_rtxQueue.clear();
    m_rtxInQueue.clear();
    if (m_rondoProbeActive)
    {
        m_rondoProbeActive = false;
        m_rondoProbeWinStops++;
    }
    if (m_rtoEvent.IsPending())
    {
        Simulator::Cancel(m_rtoEvent);
    }
    if (m_probeEvent.IsPending())
    {
        Simulator::Cancel(m_probeEvent);
    }
    if (!m_doneCb.IsNull())
    {
        m_doneCb(m_cfg.flowId, m_endUs);
    }
}

void
MrcSender::ReceivePacket(Ptr<Packet> pkt, const MrcHeader& hdr)
{
    if (hdr.GetType() == MRC_ACK)
    {
        ProcessAck(pkt, hdr);
    }
    else if (hdr.GetType() == MRC_NACK)
    {
        ProcessNack(pkt, hdr);
    }
    else if (hdr.GetType() == MRC_PULL)
    {
        ProcessPull(hdr);
    }
    else if (hdr.GetType() == MRC_PROBE_ACK)
    {
        ProcessProbeAck(hdr);
    }
}

FlowResult
MrcSender::GetResult() const
{
    FlowResult r;
    r.flowId = m_cfg.flowId;
    r.srcHost = m_cfg.srcHost;
    r.dstHost = m_cfg.dstHost;
    r.startUs = m_started ? m_actualStartUs : m_cfg.startTime.GetMicroSeconds();
    r.endUs = m_endUs;
    r.flowBytes = m_cfg.flowSizeBytes;
    r.finalCwndBytes = m_cwndBytes;
    r.flightEndBytes = static_cast<uint64_t>(m_unackedSeqs.size()) * m_cfg.mss;
    r.newPackets = m_newPackets;
    r.rtxPackets = m_rtxPackets;
    r.dataAcks = m_dataAcks;
    r.dupAcks = m_dupAcks;
    r.dataNacks = m_dataNacks;
    r.dupNacks = m_dupNacks;
    r.rondoProbePkts = m_rondoProbePkts;
    r.rondoProbeBytes = m_rondoProbeBytes;
    r.rondoProbeAcks = m_rondoProbeAcks;
    r.rondoProbeWinStarts = m_rondoProbeWinStarts;
    r.rondoProbeWinStops = m_rondoProbeWinStops;
    r.highestSent = m_highestSent;
    r.mprStallEvents = m_mprStallEvents;
    r.mprStallBlocked = m_mprStallBlocked;
    r.mprStallUs = static_cast<double>(m_mprStallTimeNs) * 1e-3;
    r.failOpen = m_selector.GetFailOpenCount();
    r.inflightEnd = m_selector.GetInflightBytes();
    r.seqMapEnd = m_selector.GetSeqMapSize();
    r.conservationErrorBytes = m_selector.ConservationErrorBytes();
    r.baseRttUs = m_selector.GetBaseRttUs();
    r.firstSlowDetectUs = m_selector.GetFirstSlowDetectUs();
    r.accessStats = m_selector.GetAccessStats();
    r.diagStats = m_selector.GetDiagStats();
    r.completed = m_completed;
    return r;
}

// -----------------------------------------------------------------------------
// MrcReceiver
// -----------------------------------------------------------------------------
TypeId
MrcReceiver::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcReceiver")
                            .SetParent<Object>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcReceiver>();
    return tid;
}

MrcReceiver::MrcReceiver() = default;

void
MrcReceiver::DoDispose()
{
    if (m_sackFlushEvent.IsPending())
    {
        Simulator::Cancel(m_sackFlushEvent);
    }
    m_receivedOoo.clear();
    m_lowestUnsackedPsn = 0;
    m_hasLowestUnsacked = false;
    m_lastTrimSendTsNs.clear();
    m_nicDev = nullptr;
    m_pullPacer = nullptr;
    Object::DoDispose();
}

void
MrcReceiver::Configure(uint32_t flowId,
                       uint16_t srcHost,
                       uint16_t dstHost,
                       uint32_t mss,
                       uint32_t oooBufCap,
                       bool oooSilentDrop,
                       bool pullEnabled,
                       Ptr<MrcNetDevice> nicDev,
                       Ptr<MrcPullPacer> pullPacer)
{
    m_flowId = flowId;
    m_srcHost = srcHost;
    m_dstHost = dstHost;
    m_mss = mss;
    m_oooBufCap = oooBufCap;
    m_oooSilentDrop = oooSilentDrop;
    m_pullEnabled = pullEnabled;
    m_nicDev = nicDev;
    m_pullPacer = pullPacer;
}

void
MrcReceiver::ConfigureSackAndReverseDelay(uint32_t sackEveryK,
                                          uint32_t sackDelayUs,
                                          double revAckDelayUs,
                                          uint32_t revAckDelayStartUs)
{
    m_sackEveryK = std::max<uint32_t>(1u, sackEveryK);
    m_sackDelayUs = std::max<uint32_t>(1u, sackDelayUs);
    m_revAckDelayUs = std::max(0.0, revAckDelayUs);
    m_revAckDelayStartNs = static_cast<uint64_t>(revAckDelayStartUs) * 1000ULL;
}

void
MrcReceiver::DeliverDelayedAck(Ptr<Packet> ack)
{
    if (m_nicDev) m_nicDev->EnqueuePacket(ack);
}

void
MrcReceiver::FlushCoalescedSack()
{
    if (!m_hasPendingSack) return;
    MrcHeader h = m_pendingAckHdr;
    if (m_sackPendingEcn) h.AddFlag(MRC_FLAG_ECN);
    uint64_t fwd = m_pendingFwdDelayNs;
    uint64_t txSeq = m_pendingAckTxSeq;
    m_hasPendingSack = false;
    m_sackPendingCount = 0;
    m_sackPendingEcn = false;
    m_pendingAckTxSeq = 0;
    SendAck(h, fwd, false, txSeq);
}

void
MrcReceiver::SendAck(const MrcHeader& dataHdr, uint64_t fwdDelayNs, bool isDup, uint64_t pktTxSeq)
{
    MrcHeader ah;
    ah.SetType(MRC_ACK);
    ah.SetFlowId(m_flowId);
    ah.SetSrcHost(m_dstHost);
    ah.SetDstHost(m_srcHost);
    ah.SetSeqno(dataHdr.GetSeqno());
    ah.SetCumAck(m_cumAck);
    ah.SetSendTsNs(dataHdr.GetSendTsNs());
    ah.SetAuxTsNs(fwdDelayNs);
    ah.SetIntQdelayNs(dataHdr.GetIntQdelayNs());
    ah.SetUplinkTag(dataHdr.GetUplinkTag());
    ah.SetEv(dataHdr.GetEv());
    if (dataHdr.HasFlag(MRC_FLAG_ECN)) ah.AddFlag(MRC_FLAG_ECN_ECHO);
    if (isDup) ah.AddFlag(MRC_FLAG_DUP_ACK);

    Ptr<Packet> ack = Create<Packet>(0);
    ack->AddHeader(ah);
    if (pktTxSeq > 0)
    {
        MrcTxSeqTag txTag;
        txTag.SetTxSeq(pktTxSeq);
        ack->AddPacketTag(txTag);
    }
    if (m_sackEveryK > 1 && !m_receivedOoo.empty())
    {
        // OCP MRC 1.0 Sec. 7.5.2.2 SACK Bitmap Calculation:
        //   sack_base = lowest_unsacked_psn
        //   if sack_base + 64 >= max_rcv_psn: sack_base = max(max_rcv_psn - 64, cack_psn)
        //   sack_offset = sack_base - cack_psn (signed 16-bit); populate 64 bits from sack_base;
        //   lowest_unsacked_psn = sack_base + 64
        uint64_t cackPsn = m_cumAck / m_mss;
        uint64_t maxRcvPsn = ((*m_receivedOoo.rbegin() - 1ULL) / m_mss) + 1ULL;
        uint64_t sackBase = m_hasLowestUnsacked ? std::max(cackPsn, m_lowestUnsackedPsn) : cackPsn;
        if (sackBase + 64ULL >= maxRcvPsn)
        {
            sackBase = (maxRcvPsn > 64ULL) ? std::max(maxRcvPsn - 64ULL, cackPsn) : cackPsn;
        }
        if (m_oooBufCap >= 64u)
        {
            uint64_t maxBase = cackPsn + static_cast<uint64_t>(m_oooBufCap - 64u);
            if (sackBase > maxBase) sackBase = maxBase;
        }
        int64_t off = static_cast<int64_t>(sackBase) - static_cast<int64_t>(cackPsn);
        MrcSackBitmapTag bm;
        bm.SetSackOffset(static_cast<int16_t>(off));
        uint64_t winStartSeq = sackBase * m_mss + 1ULL;
        for (auto it = m_receivedOoo.lower_bound(winStartSeq); it != m_receivedOoo.end(); ++it)
        {
            uint64_t psn = (*it - 1ULL) / m_mss;
            if (psn >= sackBase + 64ULL) break;
            bm.SetBit(static_cast<uint32_t>(psn - sackBase));
        }
        m_lowestUnsackedPsn = (sackBase + 64ULL < maxRcvPsn) ? (sackBase + 64ULL) : maxRcvPsn;
        m_hasLowestUnsacked = true;
        if (bm.HasAny())
        {
            ack->AddPacketTag(bm);
        }
    }
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    if (m_revAckDelayUs > 0.0 && nowNs >= m_revAckDelayStartNs)
    {
        uint64_t dNs = static_cast<uint64_t>(std::llround(m_revAckDelayUs * 1000.0));
        Simulator::Schedule(NanoSeconds(dNs), &MrcReceiver::DeliverDelayedAck, this, ack);
    }
    else if (m_nicDev)
    {
        m_nicDev->EnqueuePacket(ack);
    }
}

void
MrcReceiver::SendNack(const MrcHeader& dataHdr, uint64_t pktTxSeq)
{
    MrcHeader nh;
    nh.SetType(MRC_NACK);
    nh.SetFlowId(m_flowId);
    nh.SetSrcHost(m_dstHost);
    nh.SetDstHost(m_srcHost);
    nh.SetSeqno(dataHdr.GetSeqno());
    nh.SetCumAck(m_cumAck);
    nh.SetSendTsNs(dataHdr.GetSendTsNs());
    nh.SetUplinkTag(dataHdr.GetUplinkTag());
    nh.SetEv(dataHdr.GetEv());
    if (dataHdr.HasFlag(MRC_FLAG_ECN)) nh.AddFlag(MRC_FLAG_ECN_ECHO);

    Ptr<Packet> nack = Create<Packet>(0);
    nack->AddHeader(nh);
    if (pktTxSeq > 0)
    {
        MrcTxSeqTag txTag;
        txTag.SetTxSeq(pktTxSeq);
        nack->AddPacketTag(txTag);
    }
    if (m_nicDev) m_nicDev->EnqueuePacket(nack);
}

void
MrcReceiver::EnqueuePull(const MrcHeader& dataHdr)
{
    if (!m_pullEnabled || !m_pullPacer) return;
    MrcHeader ph;
    ph.SetType(MRC_PULL);
    ph.SetFlowId(m_flowId);
    ph.SetSrcHost(m_dstHost);
    ph.SetDstHost(m_srcHost);
    ph.SetPacerNo(++m_pullSeq);
    ph.SetEv(dataHdr.GetEv());
    Ptr<Packet> pull = Create<Packet>(0);
    pull->AddHeader(ph);
    m_pullPacer->EnqueuePull(pull);
}

void
MrcReceiver::ReceivePacket(Ptr<Packet> pkt, const MrcHeader& hdr)
{
    uint64_t pktTxSeq = 0;
    if (pkt)
    {
        MrcTxSeqTag txTag;
        if (pkt->PeekPacketTag(txTag)) pktTxSeq = txTag.GetTxSeq();
    }
    uint64_t nowNs = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
    if (hdr.GetType() == MRC_PROBE || hdr.GetType() == MRC_LOW_PROBE)
    {
        uint64_t fwdDelayNs = (nowNs > hdr.GetSendTsNs()) ? (nowNs - hdr.GetSendTsNs()) : 0;
        MrcHeader pa;
        pa.SetType(MRC_PROBE_ACK);
        pa.SetFlowId(m_flowId);
        pa.SetSrcHost(m_dstHost);
        pa.SetDstHost(m_srcHost);
        pa.SetSendTsNs(hdr.GetSendTsNs());
        pa.SetAuxTsNs(fwdDelayNs);
        pa.SetEv(hdr.GetEv());
        pa.SetPacerNo(hdr.GetType() == MRC_LOW_PROBE ? 1u : 0u);
        if (hdr.HasFlag(MRC_FLAG_ECN)) pa.AddFlag(MRC_FLAG_ECN_ECHO);
        Ptr<Packet> p = Create<Packet>(0);
        p->AddHeader(pa);
        if (m_nicDev) m_nicDev->EnqueuePacket(p);
        return;
    }
    if (hdr.GetType() != MRC_DATA) return;

    uint64_t seqno = hdr.GetSeqno();
    uint64_t fwdDelayNs = (nowNs > hdr.GetSendTsNs()) ? (nowNs - hdr.GetSendTsNs()) : 0;

    // 1. Duplicate packet check FIRST (covers BOTH full DATA and trimmed headers):
    //    if seqno is already covered by cumAck or already buffered in OOO bitmap,
    //    never emit a spurious NACK or extra PULL credit—reply only with DUP_ACK.
    if (seqno <= m_cumAck || m_receivedOoo.find(seqno) != m_receivedOoo.end())
    {
        m_dupDataPkts++;
        SendAck(hdr, fwdDelayNs, true, pktTxSeq);
        return;
    }

    // 2. Trimmed header for an unreceived packet -> fast NACK (unless OOO overflow under MRC Sec. 6.3.1
    //    or duplicate/stale trimmed header from the same or an older transmission)
    if (hdr.HasFlag(MRC_FLAG_TRIMMED))
    {
        if (m_oooSilentDrop && m_oooBufCap > 0 && seqno > m_cumAck + 1)
        {
            uint64_t oooPkts = (seqno - (m_cumAck + 1)) / m_mss;
            if (oooPkts >= m_oooBufCap)
            {
                m_oooBufDrops++;
                return;
            }
        }
        auto itTr = m_lastTrimSendTsNs.find(seqno);
        if (itTr != m_lastTrimSendTsNs.end() && hdr.GetSendTsNs() <= itTr->second)
        {
            // Identical duplicate trimmed header or stale out-of-order trimmed header:
            // suppress spurious NACK and prevent extra PULL credit generation.
            m_dupDataPkts++;
            return;
        }
        m_lastTrimSendTsNs[seqno] = hdr.GetSendTsNs();
        SendNack(hdr, pktTxSeq);
        if (m_pullEnabled) EnqueuePull(hdr);
        return;
    }

    // 3. Full data packet out-of-window check (OCP MRC Sec. 6.3.1)
    if (seqno > m_cumAck + 1)
    {
        uint64_t oooPkts = (seqno - (m_cumAck + 1)) / m_mss;
        if (oooPkts >= 64) m_oooOver64++;
        if (oooPkts >= 128) m_oooOver128++;
        if (oooPkts >= 256) m_oooOver256++;
        if (m_oooBufCap > 0 && oooPkts >= m_oooBufCap)
        {
            m_oooBufDrops++;
            if (!m_oooSilentDrop)
            {
                SendNack(hdr);
                if (m_pullEnabled) EnqueuePull(hdr);
            }
            return;
        }
        if (oooPkts > m_maxOooPkts) m_maxOooPkts = oooPkts;
    }

    // 4. New in-window payload delivery accounting
    m_uniqueDeliveredBytes += hdr.GetPayloadBytes();
    m_uniqueDeliveredPkts++;
    m_lastTrimSendTsNs.erase(seqno);

    // Update contiguous cumulative ACK and OOO bitmap (tracking OCP MRC 1.0 Sec. 7.5.2.2 lowest_unsacked_psn)
    if (seqno == m_cumAck + 1)
    {
        m_cumAck += m_mss;
        while (!m_receivedOoo.empty() && *m_receivedOoo.begin() == m_cumAck + 1)
        {
            m_receivedOoo.erase(m_receivedOoo.begin());
            m_cumAck += m_mss;
        }
        while (!m_lastTrimSendTsNs.empty() && m_lastTrimSendTsNs.begin()->first <= m_cumAck)
        {
            m_lastTrimSendTsNs.erase(m_lastTrimSendTsNs.begin());
        }
        uint64_t cackPsn = m_cumAck / m_mss;
        if (m_receivedOoo.empty())
        {
            m_hasLowestUnsacked = false;
            m_lowestUnsackedPsn = cackPsn;
        }
        else if (!m_hasLowestUnsacked || m_lowestUnsackedPsn < cackPsn)
        {
            m_lowestUnsackedPsn = cackPsn;
            m_hasLowestUnsacked = true;
        }
    }
    else if (seqno > m_cumAck + 1)
    {
        m_receivedOoo.insert(seqno);
        uint64_t psn = (seqno - 1ULL) / m_mss;
        if (!m_hasLowestUnsacked || psn < m_lowestUnsackedPsn)
        {
            m_lowestUnsackedPsn = psn;
            m_hasLowestUnsacked = true;
        }
    }

    if (m_sackEveryK <= 1)
    {
        SendAck(hdr, fwdDelayNs, false, pktTxSeq);
    }
    else
    {
        m_sackPendingCount++;
        m_sackPendingEcn = m_sackPendingEcn || hdr.HasFlag(MRC_FLAG_ECN);
        m_pendingAckHdr = hdr;
        m_pendingFwdDelayNs = fwdDelayNs;
        m_pendingAckTxSeq = pktTxSeq;
        m_hasPendingSack = true;
        bool flushNow = (m_sackPendingCount >= m_sackEveryK) || hdr.HasFlag(MRC_FLAG_LAST) ||
                        hdr.HasFlag(MRC_FLAG_RETX) || hdr.GetAckReq();
        if (flushNow)
        {
            if (m_sackFlushEvent.IsPending())
            {
                Simulator::Cancel(m_sackFlushEvent);
            }
            FlushCoalescedSack();
        }
        else if (!m_sackFlushEvent.IsPending())
        {
            m_sackFlushEvent =
                Simulator::Schedule(MicroSeconds(m_sackDelayUs), &MrcReceiver::FlushCoalescedSack, this);
        }
    }
    if (m_pullEnabled) EnqueuePull(hdr);
}

// -----------------------------------------------------------------------------
// MrcHost
// -----------------------------------------------------------------------------
TypeId
MrcHost::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcHost")
                            .SetParent<Object>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcHost>();
    return tid;
}

MrcHost::MrcHost() = default;

void
MrcHost::DoDispose()
{
    m_senders.clear();
    m_receivers.clear();
    m_onlineCache.evToPortByDst.clear();
    m_onlineCache.portRateByDst.clear();
    m_onlineCache.sharedSrcUplinks.clear();
    m_pullPacer = nullptr;
    m_nicDev = nullptr;
    Object::DoDispose();
}

void
MrcHost::Configure(uint16_t hostId, Ptr<MrcNetDevice> nicDev, DataRate linkRate, uint32_t mss)
{
    m_hostId = hostId;
    m_nicDev = nicDev;
    m_nicDev->SetMrcReceiveCallback(MakeCallback(&MrcHost::OnNicReceive, this));
    m_pullPacer = CreateObject<MrcPullPacer>();
    m_pullPacer->Configure(nicDev, linkRate, mss, 0.99);
}

void
MrcHost::RegisterSender(uint32_t flowId, Ptr<MrcSender> sender)
{
    m_senders[flowId] = sender;
}

void
MrcHost::RegisterReceiver(uint32_t flowId, Ptr<MrcReceiver> receiver)
{
    m_receivers[flowId] = receiver;
}

void
MrcHost::OnNicReceive(Ptr<MrcNetDevice> dev, Ptr<Packet> pkt)
{
    (void)dev;
    MrcHeader hdr;
    pkt->PeekHeader(hdr);
    if (hdr.GetType() == MRC_DATA || hdr.GetType() == MRC_PROBE || hdr.GetType() == MRC_LOW_PROBE)
    {
        auto it = m_receivers.find(hdr.GetFlowId());
        if (it != m_receivers.end())
        {
            it->second->ReceivePacket(pkt, hdr);
        }
    }
    else
    {
        auto it = m_senders.find(hdr.GetFlowId());
        if (it != m_senders.end())
        {
            it->second->ReceivePacket(pkt, hdr);
        }
    }
}

} // namespace ns3
