#include "mrc-switch.h"

#include "ns3/simulator.h"
#include <algorithm>
#include <cmath>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(MrcSwitch);

TypeId
MrcSwitch::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcSwitch")
                            .SetParent<Object>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcSwitch>();
    return tid;
}

MrcSwitch::MrcSwitch() = default;

MrcSwitch::~MrcSwitch() = default;

void
MrcSwitch::DoDispose()
{
    if (m_dreEvent.IsPending())
    {
        Simulator::Cancel(m_dreEvent);
    }
    for (auto& kv : m_cwVoqMap)
    {
        if (kv.second.flushEvent.IsPending())
        {
            Simulator::Cancel(kv.second.flushEvent);
        }
        kv.second.fifo.clear();
    }
    m_cwVoqMap.clear();
    m_downPorts.clear();
    m_upPorts.clear();
    Object::DoDispose();
}

void
MrcSwitch::ConfigureTopology(SwitchTier tier,
                             uint32_t switchId,
                             uint32_t tiers,
                             uint32_t hostsPerTor,
                             uint32_t torsPerPod,
                             uint32_t aggsPerPod,
                             uint32_t numTors,
                             uint32_t numAggs,
                             uint32_t numCores,
                             uint64_t ecmpSeed,
                             SwitchLbMode lbMode,
                             double baseRttUs)
{
    m_tier = tier;
    m_switchId = switchId;
    m_tiers = tiers;
    m_hostsPerTor = hostsPerTor;
    m_torsPerPod = torsPerPod;
    m_aggsPerPod = aggsPerPod;
    m_numTors = numTors;
    m_numAggs = numAggs;
    m_numCores = numCores;
    m_ecmpSeed = ecmpSeed;
    m_lbMode = lbMode;
    m_baseRttUs = baseRttUs > 0.0 ? baseRttUs : 14.0;
    m_rngState = ecmpSeed ^ (static_cast<uint64_t>(switchId + 1) << 32) ^
                 (static_cast<uint64_t>(static_cast<uint8_t>(tier) + 7) << 16) ^
                 0x9e3779b97f4a7c15ULL;
    if (m_rngState == 0)
    {
        m_rngState = 1;
    }
    // Scale ConWeave VOQ/reply timers cleanly for high-RTT environments
    if (m_baseRttUs > 30.0)
    {
        m_cwDefaultVoqWait = MicroSeconds(static_cast<uint64_t>(3.0 * m_baseRttUs));
        m_cwTxExpiry = MicroSeconds(static_cast<uint64_t>(6.0 * m_baseRttUs));
        m_cwExtraReplyDeadline = MicroSeconds(static_cast<uint64_t>(0.3 * m_baseRttUs));
    }
}

void
MrcSwitch::AddDownPort(Ptr<MrcNetDevice> dev)
{
    dev->SetMrcReceiveCallback(MakeCallback(&MrcSwitch::ReceivePacket, this));
    m_downPorts.push_back(dev);
    m_dreDownBytes.push_back(0.0);
}

void
MrcSwitch::AddUpPort(Ptr<MrcNetDevice> dev)
{
    dev->SetMrcReceiveCallback(MakeCallback(&MrcSwitch::ReceivePacket, this));
    m_upPorts.push_back(dev);
    m_dreUpBytes.push_back(0.0);
}

uint64_t
MrcSwitch::Mix64(uint64_t x)
{
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x = x ^ (x >> 31);
    return x;
}

uint32_t
MrcSwitch::ComputeEcmpPathIndex(uint64_t seed,
                                uint16_t srcHost,
                                uint16_t dstHost,
                                uint16_t ev,
                                uint32_t numPaths)
{
    if (numPaths <= 1)
    {
        return 0;
    }
    uint64_t h = seed ^ (static_cast<uint64_t>(srcHost) << 32) ^
                 (static_cast<uint64_t>(dstHost) << 16) ^ static_cast<uint64_t>(ev) ^
                 0x9e3779b97f4a7c15ULL;
    return static_cast<uint32_t>(Mix64(h) % numPaths);
}

uint32_t
MrcSwitch::RandInt(uint32_t bound)
{
    if (bound <= 1)
    {
        return 0;
    }
    uint64_t x = m_rngState;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    m_rngState = x;
    uint64_t v = x * 2685821657736338717ULL;
    return static_cast<uint32_t>(v % bound);
}

uint32_t
MrcSwitch::NumPathsBetweenTors(uint32_t srcTor, uint32_t dstTor) const
{
    if (srcTor == dstTor)
    {
        return 1;
    }
    if (m_tiers == 2)
    {
        return m_numAggs; // all spines
    }
    if (TorToPod(srcTor) == TorToPod(dstTor))
    {
        return m_aggsPerPod; // same pod: 1 hop via local Agg
    }
    return m_aggsPerPod * m_aggsPerPod; // cross-pod: (k/2)*(k/2) paths
}

void
MrcSwitch::DecodePathId(uint32_t srcTor,
                        uint32_t dstTor,
                        uint16_t pathId,
                        uint32_t& torUp,
                        uint32_t& aggUp) const
{
    if (m_tiers == 2)
    {
        torUp = pathId % m_numAggs;
        aggUp = 0;
        return;
    }
    if (TorToPod(srcTor) == TorToPod(dstTor))
    {
        torUp = pathId % m_aggsPerPod;
        aggUp = 0;
        return;
    }
    // pathId in [0, aggsPerPod * aggsPerPod) -> torUp = pathId / aggsPerPod, aggUp = pathId % aggsPerPod
    torUp = (pathId / m_aggsPerPod) % m_aggsPerPod;
    aggUp = pathId % m_aggsPerPod;
}

void
MrcSwitch::ForwardDownward(Ptr<Packet> pkt, const MrcHeader& hdr)
{
    uint16_t dstHost = hdr.GetDstHost();
    uint32_t dstTor = HostToTor(dstHost);

    if (m_tier == SwitchTier::TOR)
    {
        uint32_t hostIdx = dstHost % m_hostsPerTor;
        m_downPorts[hostIdx]->EnqueuePacket(pkt);
        return;
    }
    if (m_tier == SwitchTier::AGG)
    {
        if (m_tiers == 2)
        {
            m_downPorts[dstTor]->EnqueuePacket(pkt);
        }
        else
        {
            uint32_t torInPod = dstTor % m_torsPerPod;
            m_downPorts[torInPod]->EnqueuePacket(pkt);
        }
        return;
    }
    // CORE switch: downPort[pod] connects to Agg(pod * aggsPerPod + core % aggsPerPod)
    uint32_t dstPod = TorToPod(dstTor);
    m_downPorts[dstPod]->EnqueuePacket(pkt);
}

void
MrcSwitch::ForwardEcmp(Ptr<Packet> pkt, const MrcHeader& hdr)
{
    uint16_t srcHost = hdr.GetSrcHost();
    uint16_t dstHost = hdr.GetDstHost();
    uint32_t srcTor = HostToTor(srcHost);
    uint32_t dstTor = HostToTor(dstHost);

    if (m_tier == SwitchTier::TOR)
    {
        if (m_switchId == dstTor)
        {
            ForwardDownward(pkt, hdr);
            return;
        }
        // Going UP from source ToR
        uint32_t numPaths = NumPathsBetweenTors(srcTor, dstTor);
        uint32_t pIdx = ComputeEcmpPathIndex(m_ecmpSeed, srcHost, dstHost, hdr.GetEv(), numPaths);
        uint32_t torUp = 0;
        uint32_t aggUp = 0;
        DecodePathId(srcTor, dstTor, static_cast<uint16_t>(pIdx), torUp, aggUp);
        m_upPorts[torUp]->EnqueuePacket(pkt);
        return;
    }

    if (m_tier == SwitchTier::AGG)
    {
        if (m_tiers == 2)
        {
            // Spine always forwards down to dstLeaf
            ForwardDownward(pkt, hdr);
            return;
        }
        uint32_t myPod = m_switchId / m_aggsPerPod;
        uint32_t dstPod = TorToPod(dstTor);
        if (myPod == dstPod)
        {
            ForwardDownward(pkt, hdr);
            return;
        }
        // Cross-pod going UP from Agg to Core
        uint32_t numPaths = NumPathsBetweenTors(srcTor, dstTor);
        uint32_t pIdx = ComputeEcmpPathIndex(m_ecmpSeed, srcHost, dstHost, hdr.GetEv(), numPaths);
        uint32_t torUp = 0;
        uint32_t aggUp = 0;
        DecodePathId(srcTor, dstTor, static_cast<uint16_t>(pIdx), torUp, aggUp);
        m_upPorts[aggUp]->EnqueuePacket(pkt);
        return;
    }

    // CORE always forwards down to dstPod
    ForwardDownward(pkt, hdr);
}

void
MrcSwitch::ForwardByPathId(Ptr<Packet> pkt, MrcHeader& hdr, uint16_t pathId)
{
    uint32_t srcTor = HostToTor(hdr.GetSrcHost());
    uint32_t dstTor = HostToTor(hdr.GetDstHost());
    uint32_t torUp = 0;
    uint32_t aggUp = 0;
    DecodePathId(srcTor, dstTor, pathId, torUp, aggUp);

    if (m_tier == SwitchTier::TOR)
    {
        if (m_switchId == dstTor)
        {
            ForwardDownward(pkt, hdr);
        }
        else
        {
            m_upPorts[torUp]->EnqueuePacket(pkt);
        }
        return;
    }
    if (m_tier == SwitchTier::AGG)
    {
        if (m_tiers == 2)
        {
            ForwardDownward(pkt, hdr);
            return;
        }
        uint32_t myPod = m_switchId / m_aggsPerPod;
        if (myPod == TorToPod(dstTor))
        {
            ForwardDownward(pkt, hdr);
        }
        else
        {
            m_upPorts[aggUp]->EnqueuePacket(pkt);
        }
        return;
    }
    ForwardDownward(pkt, hdr);
}

// -----------------------------------------------------------------------------
// LetFlow (ported from conweave-project/conweave-ns3 letflow-routing.cc)
// -----------------------------------------------------------------------------
void
MrcSwitch::HandleLetflow(Ptr<Packet> pkt, MrcHeader& hdr)
{
    if (hdr.GetType() != MRC_DATA)
    {
        ForwardEcmp(pkt, hdr);
        return;
    }
    uint32_t srcTor = HostToTor(hdr.GetSrcHost());
    uint32_t dstTor = HostToTor(hdr.GetDstHost());
    if (srcTor == dstTor)
    {
        ForwardDownward(pkt, hdr);
        return;
    }

    if (m_tier == SwitchTier::TOR && m_switchId == srcTor)
    {
        Time now = Simulator::Now();
        uint32_t numPaths = NumPathsBetweenTors(srcTor, dstTor);
        auto it = m_letflowTable.find(hdr.GetFlowId());
        uint16_t chosenPath = 0;
        if (it != m_letflowTable.end() && (now - it->second.activeTime) <= m_letflowTimeout &&
            !hdr.HasFlag(MRC_FLAG_RETX))
        {
            it->second.activeTime = now;
            chosenPath = it->second.pathId;
        }
        else
        {
            chosenPath = static_cast<uint16_t>(RandInt(numPaths));
            if (it != m_letflowTable.end())
            {
                m_flowletSwitches++;
                it->second.pathId = chosenPath;
                it->second.activeTime = now;
            }
            else
            {
                m_letflowTable[hdr.GetFlowId()] = FlowletEntry{chosenPath, now};
            }
        }
        MrcHeader tmp;
        pkt->RemoveHeader(tmp);
        hdr.SetPathId(chosenPath);
        hdr.SetHopCount(0);
        pkt->AddHeader(hdr);
        ForwardByPathId(pkt, hdr, chosenPath);
        return;
    }

    if (m_tier == SwitchTier::TOR && m_switchId == dstTor)
    {
        ForwardDownward(pkt, hdr);
        return;
    }

    // Agg/Core follow LetFlow pathId
    ForwardByPathId(pkt, hdr, hdr.GetPathId());
}

// -----------------------------------------------------------------------------
// CONGA (ported from conweave-project/conweave-ns3 conga-routing.cc)
// -----------------------------------------------------------------------------
void
MrcSwitch::CongaDreDecayEvent()
{
    for (double& x : m_dreUpBytes)
    {
        x *= (1.0 - m_dreAlpha);
    }
    for (double& x : m_dreDownBytes)
    {
        x *= (1.0 - m_dreAlpha);
    }
    m_dreEvent = Simulator::Schedule(m_dreInterval, &MrcSwitch::CongaDreDecayEvent, this);
}

uint8_t
MrcSwitch::CongaQuantizePort(uint32_t portIdx, Ptr<MrcNetDevice> outDev) const
{
    double dreX = (portIdx < m_dreUpBytes.size()) ? m_dreUpBytes[portIdx] : 0.0;
    uint64_t bps = outDev->GetDataRate().GetBitRate();
    if (bps == 0)
    {
        return 15;
    }
    double denom = static_cast<double>(bps) * m_dreInterval.GetSeconds() / m_dreAlpha;
    double dreRatio = (denom > 0.0) ? ((dreX * 8.0) / denom) : 0.0;
    double qDrainUs = static_cast<double>(outDev->GetQueueDrainNs()) / 1000.0;
    double qRatio = std::min(1.0, qDrainUs / std::max(1.0, m_baseRttUs));
    double combined = std::max(dreRatio, qRatio);
    int q = static_cast<int>(std::round(combined * 15.0));
    return static_cast<uint8_t>(std::max(0, std::min(15, q)));
}

uint8_t
MrcSwitch::CongaUpdateAndQuantizeDre(uint32_t portIdx, uint32_t pktBytes, Ptr<MrcNetDevice> outDev)
{
    if (!m_dreEvent.IsPending())
    {
        m_dreEvent = Simulator::Schedule(m_dreInterval, &MrcSwitch::CongaDreDecayEvent, this);
    }
    if (portIdx < m_dreUpBytes.size())
    {
        m_dreUpBytes[portIdx] += static_cast<double>(pktBytes);
    }
    return CongaQuantizePort(portIdx, outDev);
}

uint16_t
MrcSwitch::CongaSelectBestPath(uint32_t dstTor, uint32_t numPaths)
{
    const auto& remoteMap = m_congaToLeaf[dstTor];
    uint8_t bestMetric = 255;
    std::vector<uint16_t> candidates;
    // Sample all candidate paths up to 16 (min-max local uplink CE + remote feedback CE)
    uint32_t nSample = std::min<uint32_t>(numPaths, 16u);
    uint32_t start = RandInt(numPaths);
    for (uint32_t off = 0; off < nSample; ++off)
    {
        uint16_t pid = static_cast<uint16_t>((start + off) % numPaths);
        uint32_t torUp = 0;
        uint32_t aggUp = 0;
        DecodePathId(m_switchId, dstTor, pid, torUp, aggUp);
        uint8_t localCe = CongaQuantizePort(torUp, m_upPorts[torUp]);
        uint8_t remoteCe = 0;
        auto it = remoteMap.find(pid);
        if (it != remoteMap.end())
        {
            remoteCe = it->second;
        }
        uint8_t metric = std::max(localCe, remoteCe);
        if (metric < bestMetric)
        {
            bestMetric = metric;
            candidates.clear();
            candidates.push_back(pid);
        }
        else if (metric == bestMetric)
        {
            candidates.push_back(pid);
        }
    }
    return candidates[RandInt(static_cast<uint32_t>(candidates.size()))];
}

void
MrcSwitch::HandleConga(Ptr<Packet> pkt, MrcHeader& hdr)
{
    uint32_t srcTor = HostToTor(hdr.GetSrcHost());
    uint32_t dstTor = HostToTor(hdr.GetDstHost());

    // Reverse ACK/NACK piggybacks ToR-to-ToR CONGA feedback from DstToR -> SrcToR
    if (hdr.GetType() != MRC_DATA)
    {
        if (m_tier == SwitchTier::TOR && srcTor != dstTor)
        {
            if (m_switchId == srcTor)
            {
                // Reverse packet entering fabric at original receiver's ToR: piggyback feedback for dstTor
                auto itTor = m_congaFromLeaf.find(dstTor);
                if (itTor != m_congaFromLeaf.end() && !itTor->second.empty())
                {
                    uint32_t pick = RandInt(static_cast<uint32_t>(itTor->second.size()));
                    auto itEntry = itTor->second.begin();
                    std::advance(itEntry, pick);
                    MrcHeader tmp;
                    pkt->RemoveHeader(tmp);
                    hdr.SetCongaFbPath(static_cast<uint8_t>(itEntry->first & 0xFFu));
                    hdr.SetCongaFbCe(itEntry->second);
                    pkt->AddHeader(hdr);
                }
            }
            else if (m_switchId == dstTor)
            {
                // Reverse packet arriving at original sender's ToR: consume piggybacked feedback
                if (hdr.GetCongaFbPath() != 0xFFu && hdr.GetCongaFbCe() != 0xFFu)
                {
                    m_congaToLeaf[srcTor][hdr.GetCongaFbPath()] = hdr.GetCongaFbCe();
                }
            }
        }
        ForwardEcmp(pkt, hdr);
        return;
    }

    if (srcTor == dstTor)
    {
        ForwardDownward(pkt, hdr);
        return;
    }

    if (m_tier == SwitchTier::TOR && m_switchId == srcTor)
    {
        Time now = Simulator::Now();
        uint32_t numPaths = NumPathsBetweenTors(srcTor, dstTor);
        auto it = m_congaFlowlets.find(hdr.GetFlowId());
        uint16_t chosenPath = 0;
        if (it != m_congaFlowlets.end() && (now - it->second.activeTime) <= m_congaFlowletTimeout &&
            !hdr.HasFlag(MRC_FLAG_RETX))
        {
            it->second.activeTime = now;
            chosenPath = it->second.pathId;
        }
        else
        {
            chosenPath = CongaSelectBestPath(dstTor, numPaths);
            if (it != m_congaFlowlets.end())
            {
                m_flowletSwitches++;
                it->second.pathId = chosenPath;
                it->second.activeTime = now;
            }
            else
            {
                m_congaFlowlets[hdr.GetFlowId()] = FlowletEntry{chosenPath, now};
            }
        }
        uint32_t torUp = 0;
        uint32_t aggUp = 0;
        DecodePathId(srcTor, dstTor, chosenPath, torUp, aggUp);
        uint8_t localCe = CongaUpdateAndQuantizeDre(torUp, pkt->GetSize(), m_upPorts[torUp]);
        MrcHeader tmp;
        pkt->RemoveHeader(tmp);
        hdr.SetPathId(chosenPath);
        hdr.SetCongaCe(localCe);
        pkt->AddHeader(hdr);
        m_upPorts[torUp]->EnqueuePacket(pkt);
        return;
    }

    if (m_tier == SwitchTier::TOR && m_switchId == dstTor)
    {
        // Record max-hop congestion metric seen along pathId from srcTor
        m_congaFromLeaf[srcTor][hdr.GetPathId()] = hdr.GetCongaCe();
        ForwardDownward(pkt, hdr);
        return;
    }

    // Agg / Core: update max-hop CE along path
    uint32_t torUp = 0;
    uint32_t aggUp = 0;
    DecodePathId(srcTor, dstTor, hdr.GetPathId(), torUp, aggUp);
    if (m_tier == SwitchTier::AGG)
    {
        if (m_tiers == 2)
        {
            // Spine downlink to dstLeaf
            Ptr<MrcNetDevice> outDev = m_downPorts[dstTor];
            double qDrainUs = static_cast<double>(outDev->GetQueueDrainNs()) / 1000.0;
            uint8_t downCe = static_cast<uint8_t>(std::min(15.0, std::round(15.0 * qDrainUs / std::max(1.0, m_baseRttUs))));
            if (downCe > hdr.GetCongaCe())
            {
                MrcHeader tmp;
                pkt->RemoveHeader(tmp);
                hdr.SetCongaCe(downCe);
                pkt->AddHeader(hdr);
            }
            outDev->EnqueuePacket(pkt);
            return;
        }
        uint32_t myPod = m_switchId / m_aggsPerPod;
        if (myPod == TorToPod(dstTor))
        {
            uint32_t torInPod = dstTor % m_torsPerPod;
            Ptr<MrcNetDevice> outDev = m_downPorts[torInPod];
            double qDrainUs = static_cast<double>(outDev->GetQueueDrainNs()) / 1000.0;
            uint8_t downCe = static_cast<uint8_t>(std::min(15.0, std::round(15.0 * qDrainUs / std::max(1.0, m_baseRttUs))));
            if (downCe > hdr.GetCongaCe())
            {
                MrcHeader tmp;
                pkt->RemoveHeader(tmp);
                hdr.SetCongaCe(downCe);
                pkt->AddHeader(hdr);
            }
            outDev->EnqueuePacket(pkt);
        }
        else
        {
            uint8_t localCe = CongaUpdateAndQuantizeDre(aggUp, pkt->GetSize(), m_upPorts[aggUp]);
            if (localCe > hdr.GetCongaCe())
            {
                MrcHeader tmp;
                pkt->RemoveHeader(tmp);
                hdr.SetCongaCe(localCe);
                pkt->AddHeader(hdr);
            }
            m_upPorts[aggUp]->EnqueuePacket(pkt);
        }
        return;
    }

    // CORE downlink to dstPod
    uint32_t dstPod = TorToPod(dstTor);
    Ptr<MrcNetDevice> outDev = m_downPorts[dstPod];
    double qDrainUs = static_cast<double>(outDev->GetQueueDrainNs()) / 1000.0;
    uint8_t downCe = static_cast<uint8_t>(std::min(15.0, std::round(15.0 * qDrainUs / std::max(1.0, m_baseRttUs))));
    if (downCe > hdr.GetCongaCe())
    {
        MrcHeader tmp;
        pkt->RemoveHeader(tmp);
        hdr.SetCongaCe(downCe);
        pkt->AddHeader(hdr);
    }
    outDev->EnqueuePacket(pkt);
}

// -----------------------------------------------------------------------------
// ConWeave + ConWeaveVOQ (ported from conweave-project/conweave-ns3)
// -----------------------------------------------------------------------------
void
MrcSwitch::ConweaveSendReply(const MrcHeader& dataHdr, uint8_t replyPhase, uint16_t epoch)
{
    MrcHeader rh;
    rh.SetType(MRC_CW_REPLY);
    rh.SetFlowId(dataHdr.GetFlowId());
    rh.SetSrcHost(dataHdr.GetDstHost());
    rh.SetDstHost(dataHdr.GetSrcHost());
    rh.SetCwEpoch(epoch);
    rh.SetCwPhase(replyPhase); // 0 = INIT reply, 1 = TAIL reply
    rh.SetEv(dataHdr.GetEv());
    Ptr<Packet> rp = Create<Packet>(0);
    rp->AddHeader(rh);
    ForwardEcmp(rp, rh);
}

void
MrcSwitch::ConweaveSendNotify(const MrcHeader& dataHdr, uint16_t congestedPathId)
{
    MrcHeader nh;
    nh.SetType(MRC_CW_NOTIFY);
    nh.SetFlowId(dataHdr.GetFlowId());
    nh.SetSrcHost(dataHdr.GetDstHost());
    nh.SetDstHost(dataHdr.GetSrcHost());
    nh.SetPathId(congestedPathId);
    nh.SetEv(dataHdr.GetEv());
    Ptr<Packet> np = Create<Packet>(0);
    np->AddHeader(nh);
    ForwardEcmp(np, nh);
}

void
MrcSwitch::ConweaveFlushVoq(uint32_t flowId, bool byTimeout)
{
    auto itVoq = m_cwVoqMap.find(flowId);
    if (itVoq == m_cwVoqMap.end())
    {
        return;
    }
    if (itVoq->second.flushEvent.IsPending())
    {
        Simulator::Cancel(itVoq->second.flushEvent);
    }
    m_cwVoqFlushes++;
    if (byTimeout)
    {
        m_cwVoqTimeouts++;
    }
    auto itRx = m_cwRxTable.find(flowId);
    if (itRx != m_cwRxTable.end())
    {
        itRx->second.reordering = false;
        itRx->second.phase = 1;
    }
    auto fifo = std::move(itVoq->second.fifo);
    m_cwVoqMap.erase(itVoq);
    while (!fifo.empty())
    {
        Ptr<Packet> p = fifo.front();
        fifo.pop_front();
        MrcHeader h;
        p->PeekHeader(h);
        ForwardDownward(p, h);
    }
}

void
MrcSwitch::HandleConweave(Ptr<Packet> pkt, MrcHeader& hdr)
{
    uint32_t srcTor = HostToTor(hdr.GetSrcHost());
    uint32_t dstTor = HostToTor(hdr.GetDstHost());

    // ConWeave REPLY/NOTIFY control packets
    if (hdr.GetType() == MRC_CW_REPLY || hdr.GetType() == MRC_CW_NOTIFY)
    {
        if (m_tier == SwitchTier::TOR && m_switchId == dstTor)
        {
            // Arrived at original sender's ToR (dstTor of reverse control packet)
            Time now = Simulator::Now();
            if (hdr.GetType() == MRC_CW_REPLY)
            {
                auto it = m_cwTxTable.find(hdr.GetFlowId());
                if (it != m_cwTxTable.end())
                {
                    CwTxEntry& tx = it->second;
                    if (hdr.GetCwEpoch() == tx.epoch && hdr.GetCwPhase() == tx.phase)
                    {
                        if (hdr.GetCwPhase() == 0)
                        {
                            // Timely INIT reply -> path is uncongested, stabilize epoch
                            if (now < tx.replyTimer && tx.replyTimer < Seconds(50))
                            {
                                tx.stabilized = true;
                                tx.replyTimer = Seconds(100);
                            }
                        }
                        else
                        {
                            // TAIL reply -> reordering finished, ready for next epoch
                            tx.stabilized = true;
                            tx.replyTimer = Seconds(100);
                        }
                    }
                }
            }
            else
            {
                // ECN NOTIFY -> pause congested pathId toward srcTor (original receiver's ToR)
                uint32_t pkey = (srcTor << 16) | static_cast<uint32_t>(hdr.GetPathId());
                m_cwPathPauseUntil[pkey] = now + m_cwPathPauseTime;
            }
            return; // control packet consumed at TxToR
        }
        ForwardEcmp(pkt, hdr);
        return;
    }

    // Pure ACK / NACK / PULL -> high-priority ECMP
    if (hdr.GetType() != MRC_DATA)
    {
        ForwardEcmp(pkt, hdr);
        return;
    }

    if (srcTor == dstTor)
    {
        ForwardDownward(pkt, hdr);
        return;
    }

    // Source ToR (TxToR) ConWeave pipeline
    if (m_tier == SwitchTier::TOR && m_switchId == srcTor)
    {
        Time now = Simulator::Now();
        CwTxEntry& tx = m_cwTxTable[hdr.GetFlowId()];
        uint32_t numPaths = NumPathsBetweenTors(srcTor, dstTor);

        bool flagExpired = false;
        bool flagStabilized = false;
        bool flagReplyTimeout = false;

        if (!tx.initialized)
        {
            tx.initialized = true;
            tx.epoch = 0;
            tx.phase = 0;
            tx.pathId = 0xFFFF;
            tx.replyTimer = Seconds(100);
            flagExpired = true;
        }
        else if (tx.activeTime + m_cwTxExpiry < now || hdr.HasFlag(MRC_FLAG_RETX))
        {
            flagExpired = true;
            tx.stabilized = false;
        }
        else if (tx.stabilized)
        {
            flagStabilized = true;
            tx.stabilized = false;
        }
        tx.activeTime = now;

        Time baseRtt = MicroSeconds(static_cast<uint64_t>(m_baseRttUs));
        if (flagExpired || flagStabilized)
        {
            tx.replyTimer = now + baseRtt + m_cwExtraReplyDeadline;
        }
        else if (tx.replyTimer < now)
        {
            tx.replyTimer = Seconds(100);
            flagReplyTimeout = true;
        }

        if (flagExpired || flagStabilized)
        {
            tx.epoch = static_cast<uint16_t>(tx.epoch + 1);
            if (tx.epoch == 0) tx.epoch = 1;
            tx.phase = 0;
        }

        uint8_t pktPhase = tx.phase;
        if (flagReplyTimeout)
        {
            pktPhase = 0;
            tx.phase = 1;
        }

        // 2-choice path-aware candidate sampling (conweave-routing.cc lines 531-566)
        uint16_t r1 = static_cast<uint16_t>(RandInt(numPaths));
        uint16_t r2 = static_cast<uint16_t>(RandInt(numPaths));
        auto isGood = [&](uint16_t p) {
            auto it = m_cwPathPauseUntil.find((dstTor << 16) | static_cast<uint32_t>(p));
            return (it == m_cwPathPauseUntil.end() || it->second <= now);
        };
        bool foundGood = false;
        uint16_t goodPath = r1;
        if (isGood(r1))
        {
            foundGood = true;
            goodPath = r1;
        }
        else if (isGood(r2))
        {
            foundGood = true;
            goodPath = r2;
        }

        if (tx.pathId == 0xFFFF)
        {
            tx.pathId = goodPath;
        }

        uint16_t currPath = tx.pathId;
        if (flagExpired)
        {
            if (foundGood)
            {
                if (tx.pathId != goodPath) m_cwReroutes++;
                tx.pathId = goodPath;
            }
            currPath = tx.pathId;
            tx.tailTime = NanoSeconds(0);
        }
        else if (flagReplyTimeout)
        {
            currPath = tx.pathId; // TAIL travels on OLD path
            if (foundGood)
            {
                if (tx.pathId != goodPath) m_cwReroutes++;
                tx.pathId = goodPath; // next phase=1 packets take NEW path
            }
            tx.tailTime = now;
        }
        else if (flagStabilized)
        {
            tx.tailTime = NanoSeconds(0);
        }

        MrcHeader tmp;
        pkt->RemoveHeader(tmp);
        hdr.SetPathId(currPath);
        hdr.SetCwEpoch(tx.epoch);
        hdr.SetCwPhase(pktPhase);
        hdr.SetAuxTsNs(static_cast<uint64_t>(tx.tailTime.GetNanoSeconds()));
        if (flagExpired || flagStabilized)
        {
            hdr.AddFlag(MRC_FLAG_CW_INIT);
        }
        else if (flagReplyTimeout)
        {
            hdr.AddFlag(MRC_FLAG_CW_TAIL);
        }
        pkt->AddHeader(hdr);
        ForwardByPathId(pkt, hdr, currPath);
        return;
    }

    // Destination ToR (RxToR) ConWeave + ConWeaveVOQ pipeline
    if (m_tier == SwitchTier::TOR && m_switchId == dstTor)
    {
        Time now = Simulator::Now();
        uint32_t fid = hdr.GetFlowId();
        CwRxEntry& rx = m_cwRxTable[fid];
        rx.activeTime = now;

        // ECN NOTIFY feedback back to TxToR
        if (hdr.HasFlag(MRC_FLAG_ECN))
        {
            ConweaveSendNotify(hdr, hdr.GetPathId());
        }

        uint16_t pktEpoch = hdr.GetCwEpoch();
        uint8_t pktPhase = hdr.GetCwPhase();
        bool isInit = hdr.HasFlag(MRC_FLAG_CW_INIT);
        bool isTail = hdr.HasFlag(MRC_FLAG_CW_TAIL);

        // Reply to INIT or TAIL
        if (isInit)
        {
            ConweaveSendReply(hdr, 0, pktEpoch);
        }
        if (isTail)
        {
            ConweaveSendReply(hdr, 1, pktEpoch);
        }

        // Previous epoch -> pass immediately
        if (pktEpoch < rx.epoch)
        {
            ForwardDownward(pkt, hdr);
            return;
        }

        bool flagOoo = false;
        if (pktEpoch > rx.epoch)
        {
            // Flush any stale VOQ from an older epoch before advancing
            if (rx.reordering)
            {
                ConweaveFlushVoq(fid, true);
            }
            rx.epoch = pktEpoch;
            rx.phase = isTail ? 1 : 0;
            if (pktPhase > rx.phase)
            {
                flagOoo = true;
            }
            rx.phase0Cache = (pktPhase == 0);
        }
        else
        {
            if (isTail)
            {
                if (!rx.reordering)
                {
                    rx.phase = 1;
                }
            }
            else if (rx.phase < pktPhase)
            {
                flagOoo = true;
            }
            if (pktPhase == 0)
            {
                rx.phase0Cache = true;
            }
        }

        if (pktPhase == 0)
        {
            rx.phase0TxTime = NanoSeconds(hdr.GetSendTsNs());
            rx.phase0RxTime = now;
        }
        if (isTail || pktPhase == 1)
        {
            rx.tailTime = NanoSeconds(hdr.GetAuxTsNs());
        }

        // Phase 0 TAIL arrives while VOQ is reordering -> deliver TAIL then flush VOQ immediately!
        if (pktPhase == 0 && isTail && rx.reordering)
        {
            ForwardDownward(pkt, hdr);
            ConweaveFlushVoq(fid, false);
            return;
        }

        // Phase 1 out-of-order arrival -> hold in ConWeaveVOQ pause queue
        if (pktPhase == 1 && flagOoo)
        {
            CwVoq& voq = m_cwVoqMap[fid];
            if (!rx.reordering)
            {
                rx.reordering = true;
                Time waitDur = m_cwDefaultVoqWait;
                if (rx.phase0Cache && rx.tailTime >= rx.phase0TxTime)
                {
                    Time gap = rx.tailTime - rx.phase0TxTime;
                    Time predicted = rx.phase0RxTime + gap + m_cwExtraVoqFlushTime;
                    if (predicted > now)
                    {
                        waitDur = std::min(m_cwDefaultVoqWait, predicted - now);
                    }
                    else
                    {
                        waitDur = m_cwExtraVoqFlushTime;
                    }
                }
                voq.flushEvent = Simulator::Schedule(waitDur, &MrcSwitch::ConweaveFlushVoq, this, fid, true);
            }
            voq.fifo.push_back(pkt);
            if (voq.fifo.size() >= m_cwVoqMaxPkts)
            {
                ConweaveFlushVoq(fid, true);
            }
            return;
        }

        ForwardDownward(pkt, hdr);
        return;
    }

    // Agg / Core: follow ConWeave pathId
    ForwardByPathId(pkt, hdr, hdr.GetPathId());
}

void
MrcSwitch::ReceivePacket(Ptr<MrcNetDevice> inDev, Ptr<Packet> pkt)
{
    (void)inDev;
    MrcHeader hdr;
    pkt->PeekHeader(hdr);

    switch (m_lbMode)
    {
    case SwitchLbMode::ECMP:
        ForwardEcmp(pkt, hdr);
        break;
    case SwitchLbMode::LETFLOW:
        HandleLetflow(pkt, hdr);
        break;
    case SwitchLbMode::CONGA:
        HandleConga(pkt, hdr);
        break;
    case SwitchLbMode::CONWEAVE:
        HandleConweave(pkt, hdr);
        break;
    }
}

} // namespace ns3
