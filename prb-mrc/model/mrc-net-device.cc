#include "mrc-net-device.h"

#include "ns3/simulator.h"
#include <algorithm>

namespace ns3
{

NS_OBJECT_ENSURE_REGISTERED(MrcChannel);
NS_OBJECT_ENSURE_REGISTERED(MrcNetDevice);

TypeId
MrcChannel::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcChannel")
                            .SetParent<Channel>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcChannel>();
    return tid;
}

MrcChannel::MrcChannel()
{
    m_delay[0] = MicroSeconds(1);
    m_delay[1] = MicroSeconds(1);
}

void
MrcChannel::Attach(Ptr<MrcNetDevice> devA, Ptr<MrcNetDevice> devB, Time delay)
{
    m_dev[0] = devA;
    m_dev[1] = devB;
    m_delay[0] = delay;
    m_delay[1] = delay;
    devA->AttachChannel(this);
    devB->AttachChannel(this);
}

void
MrcChannel::SetDelay(Time delay)
{
    m_delay[0] = delay;
    m_delay[1] = delay;
}

void
MrcChannel::SetDirectionalDelay(Ptr<MrcNetDevice> srcDev, Time delay)
{
    if (srcDev == m_dev[0])
    {
        m_delay[0] = delay;
    }
    else if (srcDev == m_dev[1])
    {
        m_delay[1] = delay;
    }
}

Time
MrcChannel::GetDelay(Ptr<MrcNetDevice> srcDev) const
{
    return (srcDev == m_dev[0]) ? m_delay[0] : m_delay[1];
}

void
MrcChannel::DoDispose()
{
    for (uint32_t w = 0; w < 2; ++w)
    {
        for (auto& kv : m_inFlight[w])
        {
            if (kv.second.ev.IsPending())
            {
                Simulator::Cancel(kv.second.ev);
            }
        }
        m_inFlight[w].clear();
        m_dev[w] = nullptr;
    }
    Channel::DoDispose();
}

bool
MrcChannel::TransmitStart(Ptr<Packet> p, Ptr<MrcNetDevice> srcDev, Time txTime)
{
    uint32_t wire = (srcDev == m_dev[0]) ? 0u : 1u;
    Ptr<MrcNetDevice> dstDev = m_dev[1u - wire];
    if (!dstDev)
    {
        return false;
    }
    uint64_t fid = m_nextFrameId++;
    // Store-and-forward arrival at remote end after txTime + directional propagation delay
    EventId ev = Simulator::Schedule(txTime + m_delay[wire],
                                     &MrcChannel::DeliverFrame,
                                     this,
                                     wire,
                                     fid,
                                     dstDev,
                                     p);
    m_inFlight[wire][fid] = InFlightFrame{ev, p};
    return true;
}

void
MrcChannel::DeliverFrame(uint32_t wire, uint64_t frameId, Ptr<MrcNetDevice> dstDev, Ptr<Packet> p)
{
    if (m_inFlight[wire].erase(frameId) == 0)
    {
        return; // Aborted by physical link blackhole
    }
    if (dstDev)
    {
        dstDev->ReceiveFromChannel(p);
    }
}

void
MrcChannel::AbortInFlightFrom(Ptr<MrcNetDevice> srcDev)
{
    uint32_t wire = (srcDev == m_dev[0]) ? 0u : 1u;
    for (auto& kv : m_inFlight[wire])
    {
        if (kv.second.ev.IsPending())
        {
            Simulator::Cancel(kv.second.ev);
        }
        if (srcDev && kv.second.pkt)
        {
            srcDev->RecordBlackholeDrop(kv.second.pkt);
        }
    }
    m_inFlight[wire].clear();
}

std::size_t
MrcChannel::GetNDevices() const
{
    return (m_dev[0] && m_dev[1]) ? 2 : 0;
}

Ptr<NetDevice>
MrcChannel::GetDevice(std::size_t i) const
{
    return (i < 2) ? m_dev[i] : nullptr;
}

// -----------------------------------------------------------------------------
// MrcNetDevice
// -----------------------------------------------------------------------------

TypeId
MrcNetDevice::GetTypeId()
{
    static TypeId tid = TypeId("ns3::MrcNetDevice")
                            .SetParent<NetDevice>()
                            .SetGroupName("PrbMrc")
                            .AddConstructor<MrcNetDevice>();
    return tid;
}

MrcNetDevice::MrcNetDevice() = default;

MrcNetDevice::~MrcNetDevice() = default;

void
MrcNetDevice::DoDispose()
{
    if (m_txCompleteEvent.IsPending())
    {
        Simulator::Cancel(m_txCompleteEvent);
    }
    m_highQueue.clear();
    m_lowQueue.clear();
    m_probeQueue.clear();
    m_highQueueBytes = 0;
    m_lowQueueBytes = 0;
    m_probeQueueBytes = 0;
    m_node = nullptr;
    m_channel = nullptr;
    NetDevice::DoDispose();
}

void
MrcNetDevice::ConfigurePort(DataRate rate,
                            uint64_t maxLowBytes,
                            uint64_t ecnThreshBytes,
                            bool isSwitchPort,
                            bool isSrcTorUplink,
                            uint8_t localPortId,
                            double nomGbps,
                            bool enableEcn,
                            bool enableTrim)
{
    m_bps = rate;
    m_maxLowBytes = maxLowBytes;
    m_ecnThreshBytes = ecnThreshBytes;
    m_isSwitchPort = isSwitchPort;
    m_isSrcTorUplink = isSrcTorUplink;
    m_localPortId = localPortId;
    m_nomGbps = nomGbps > 0.0 ? nomGbps : 100.0;
    m_enableEcn = enableEcn;
    m_enableTrim = enableTrim;
}

void
MrcNetDevice::SetDataRate(DataRate rate)
{
    m_bps = rate;
}

void
MrcNetDevice::RecordBlackholeDrop(Ptr<Packet> pkt)
{
    m_numBlackholeDrops++;
    MrcHeader hdr;
    pkt->PeekHeader(hdr);
    // Unified classification across all drop paths (enqueue, low/high queue flush, wire abort):
    // full payload DATA -> bh_data_drops; control packets & trimmed headers -> bh_ctrl_drops.
    if (hdr.GetType() == MRC_DATA && !hdr.HasFlag(MRC_FLAG_TRIMMED))
    {
        m_numBlackholeDataDrops++;
    }
    else
    {
        m_numBlackholeCtrlDrops++;
    }
}

void
MrcNetDevice::SetLinkDown(bool down, BlackholeMode mode)
{
    m_linkDown = down;
    m_blackholeMode = mode;
    if (down && mode == BlackholeMode::FULL_LINK_DOWN)
    {
        // True physical blackhole:
        // 1. Cancel currently serializing transmitter event
        if (m_txCompleteEvent.IsPending())
        {
            Simulator::Cancel(m_txCompleteEvent);
        }
        m_txBusy = false;
        // 2. Abort and drop all frames currently serializing or propagating on the wire
        if (m_channel)
        {
            m_channel->AbortInFlightFrom(this);
        }
        // 3. Flush all already-queued data and control/trimmed frames with unified classification
        while (!m_lowQueue.empty())
        {
            Ptr<Packet> pkt = m_lowQueue.front();
            m_lowQueue.pop_front();
            RecordBlackholeDrop(pkt);
        }
        while (!m_highQueue.empty())
        {
            Ptr<Packet> pkt = m_highQueue.front();
            m_highQueue.pop_front();
            RecordBlackholeDrop(pkt);
        }
        while (!m_probeQueue.empty())
        {
            Ptr<Packet> pkt = m_probeQueue.front();
            m_probeQueue.pop_front();
            RecordBlackholeDrop(pkt);
        }
        m_lowQueueBytes = 0;
        m_highQueueBytes = 0;
        m_probeQueueBytes = 0;
    }
}

uint64_t
MrcNetDevice::GetQueueDrainNs() const
{
    uint64_t bps = m_bps.GetBitRate();
    if (bps == 0)
    {
        return 0;
    }
    double ns = static_cast<double>(m_lowQueueBytes) * 8.0 * 1e9 / static_cast<double>(bps);
    return static_cast<uint64_t>(ns);
}

Ptr<Packet>
MrcNetDevice::TrimPacket(Ptr<Packet> pkt, MrcHeader& hdr)
{
    hdr.AddFlag(MRC_FLAG_TRIMMED);
    Ptr<Packet> trimmed = Create<Packet>(0);
    trimmed->AddHeader(hdr);
    m_numTrimmed++;
    return trimmed;
}

bool
MrcNetDevice::EnqueuePacket(Ptr<Packet> packet)
{
    MrcHeader hdr;
    packet->PeekHeader(hdr);

    const bool isData = (hdr.GetType() == MRC_DATA && !hdr.HasFlag(MRC_FLAG_TRIMMED));
    const bool isInbandProbe = (hdr.GetType() == MRC_PROBE);
    const bool isLowProbe = (hdr.GetType() == MRC_LOW_PROBE);

    // Blackhole / gray-failure injection on impaired fabric link
    if (m_linkDown)
    {
        if (m_blackholeMode == BlackholeMode::FULL_LINK_DOWN)
        {
            RecordBlackholeDrop(packet);
            return false;
        }
        if (isData || isInbandProbe || isLowProbe)
        {
            RecordBlackholeDrop(packet);
            return false;
        }
    }

    if (m_intermittentLossPct > 0 && isData)
    {
        uint64_t h = (static_cast<uint64_t>(hdr.GetFlowId()) * 0x9e3779b97f4a7c15ULL) ^
                     (hdr.GetSeqno() * 0xbf58476d1ce4e5b9ULL) ^ (++m_grayDropSeq * 0x94d049bb133111ebULL);
        h ^= (h >> 30);
        if ((h % 100ULL) < m_intermittentLossPct)
        {
            RecordBlackholeDrop(packet);
            return false;
        }
    }

    if (m_isSwitchPort && isData)
    {
        bool modifiedHdr = false;
        // 1. Fabric-wide multi-hop INT queue drain delay stamping (for DFS)
        uint64_t bps = m_bps.GetBitRate();
        if (bps > 0)
        {
            uint32_t qdNs = static_cast<uint32_t>(
                std::min<double>(1e9, static_cast<double>(m_lowQueueBytes) * 8.0 * 1e9 / static_cast<double>(bps)));
            if (qdNs > hdr.GetIntQdelayNs())
            {
                hdr.SetIntQdelayNs(qdNs);
                modifiedHdr = true;
            }
        }
        // 2. Stateless 1-byte source-ToR uplink tag write (ONLY local port ID + local rate)
        if (m_isSrcTorUplink)
        {
            double ratio = (static_cast<double>(m_bps.GetBitRate()) / 1e9) / m_nomGbps;
            uint8_t tag = MrcHeader::PackUplinkTag(m_localPortId, MrcHeader::EncodeRateCode(ratio));
            if (hdr.GetUplinkTag() != tag)
            {
                hdr.SetUplinkTag(tag);
                modifiedHdr = true;
            }
        }
        if (modifiedHdr)
        {
            MrcHeader tmp;
            packet->RemoveHeader(tmp);
            packet->AddHeader(hdr);
        }
    }

    uint32_t pktSize = packet->GetSize();

    if (isData)
    {
        if (m_isSwitchPort && m_maxLowBytes > 0 && m_lowQueueBytes + pktSize > m_maxLowBytes)
        {
            if (m_enableTrim)
            {
                Ptr<Packet> trimmed = TrimPacket(packet, hdr);
                uint64_t highLimit = 2 * m_maxLowBytes;
                if (m_highQueueBytes + trimmed->GetSize() <= highLimit)
                {
                    m_highQueue.push_back(trimmed);
                    m_highQueueBytes += trimmed->GetSize();
                }
                else
                {
                    m_numDropped++;
                    return false;
                }
            }
            else
            {
                m_numDropped++;
                return false;
            }
        }
        else
        {
            if (m_isSwitchPort && pktSize > 0)
            {
                if (m_qHistPkts.empty()) m_qHistPkts.assign(257, 0);
                double qPkts = static_cast<double>(m_lowQueueBytes) / static_cast<double>(pktSize);
                m_qSampleCount++;
                m_qSampleSumPkts += qPkts;
                size_t bin = static_cast<size_t>(std::min<double>(256.0, std::floor(qPkts + 1e-9)));
                m_qHistPkts[bin]++;
            }
            m_lowQueue.push_back(packet);
            m_lowQueueBytes += pktSize;
        }
    }
    else if (isInbandProbe)
    {
        // LAPS in-band active probe shares the data queue to sample true forwarding-path OWD
        // without incrementing data-drop audit counters or port data-byte stats.
        if (m_isSwitchPort && m_maxLowBytes > 0 && m_lowQueueBytes + pktSize > m_maxLowBytes)
        {
            return false;
        }
        m_lowQueue.push_back(packet);
        m_lowQueueBytes += pktSize;
    }
    else if (isLowProbe)
    {
        // Rondo strict lowest-priority QoS probe queue (Sec. 4.2.2):
        // only transmitted when both high-priority ctrl and data queues are empty;
        // bounded to m_probeQueueLimitPkts so saturated links silently discard probes without data drops.
        if (m_probeQueue.size() >= m_probeQueueLimitPkts)
        {
            m_numProbeDrops++;
            return false;
        }
        m_probeQueue.push_back(packet);
        m_probeQueueBytes += pktSize;
    }
    else
    {
        // High-priority queue for ACK, NACK, PULL, PROBE_ACK, trimmed headers, ConWeave REPLY/NOTIFY
        uint64_t highLimit = (m_isSwitchPort && m_maxLowBytes > 0) ? (2 * m_maxLowBytes) : UINT64_MAX;
        if (m_highQueueBytes + pktSize > highLimit)
        {
            m_numDropped++;
            return false;
        }
        m_highQueue.push_back(packet);
        m_highQueueBytes += pktSize;
    }

    if (!m_txBusy)
    {
        StartTransmitNext();
    }
    return true;
}

void
MrcNetDevice::StartTransmitNext()
{
    if (m_txBusy)
    {
        return;
    }
    Ptr<Packet> pkt;
    bool fromLow = false;
    bool fromProbe = false;
    if (!m_highQueue.empty() && (m_lowQueue.empty() || m_highStreak < 64))
    {
        pkt = m_highQueue.front();
        m_highQueue.pop_front();
        m_highQueueBytes -= pkt->GetSize();
        m_highStreak++;
        fromLow = false;
    }
    else if (!m_lowQueue.empty())
    {
        pkt = m_lowQueue.front();
        m_lowQueue.pop_front();
        m_lowQueueBytes -= pkt->GetSize();
        MrcHeader pHdr;
        pkt->PeekHeader(pHdr);
        if (pHdr.GetType() == MRC_DATA)
        {
            m_txDataBytes += pkt->GetSize();
        }
        m_highStreak = 0;
        fromLow = true;
    }
    else if (!m_highQueue.empty())
    {
        pkt = m_highQueue.front();
        m_highQueue.pop_front();
        m_highQueueBytes -= pkt->GetSize();
        m_highStreak = 1;
        fromLow = false;
    }
    else if (!m_probeQueue.empty())
    {
        // Strict lowest priority: only served when both high-priority ctrl and data queues are empty!
        pkt = m_probeQueue.front();
        m_probeQueue.pop_front();
        m_probeQueueBytes -= pkt->GetSize();
        m_txProbeBytes += pkt->GetSize();
        m_highStreak = 0;
        fromProbe = true;
    }
    else
    {
        return;
    }

    // ECN marking on dequeue at switch ports (checks remaining low-queue occupancy)
    if (m_isSwitchPort && m_enableEcn && m_ecnThreshBytes > 0)
    {
        bool mark = false;
        if (fromLow)
        {
            // Check queue occupancy including packet just dequeued
            mark = (m_lowQueueBytes + pkt->GetSize() > m_ecnThreshBytes);
        }
        else if (fromProbe)
        {
            mark = (m_lowQueueBytes > m_ecnThreshBytes);
        }
        else
        {
            // Trimmed data headers also inherit ECN if low queue is above threshold
            MrcHeader peekHdr;
            pkt->PeekHeader(peekHdr);
            if (peekHdr.GetType() == MRC_DATA && peekHdr.HasFlag(MRC_FLAG_TRIMMED))
            {
                mark = (m_lowQueueBytes > m_ecnThreshBytes);
            }
        }
        if (mark)
        {
            MrcHeader hdr;
            pkt->RemoveHeader(hdr);
            if (!hdr.HasFlag(MRC_FLAG_ECN))
            {
                hdr.AddFlag(MRC_FLAG_ECN);
                if (!fromProbe) m_numEcnMarked++;
            }
            pkt->AddHeader(hdr);
        }
    }

    m_txBusy = true;
    m_numTxPackets++;
    Time txTime = m_bps.CalculateBytesTxTime(pkt->GetSize());
    if (txTime.IsZero())
    {
        txTime = NanoSeconds(1);
    }

    if (m_channel)
    {
        m_channel->TransmitStart(pkt, this, txTime);
    }
    m_txCompleteEvent = Simulator::Schedule(txTime, &MrcNetDevice::TransmitComplete, this);
}

void
MrcNetDevice::TransmitComplete()
{
    m_txBusy = false;
    if (!m_highQueue.empty() || !m_lowQueue.empty() || !m_probeQueue.empty())
    {
        StartTransmitNext();
    }
}

void
MrcNetDevice::ReceiveFromChannel(Ptr<Packet> packet)
{
    if (!m_mrcRxCb.IsNull())
    {
        m_mrcRxCb(this, packet);
    }
}

bool
MrcNetDevice::Send(Ptr<Packet> packet, const Address& dest, uint16_t protocolNumber)
{
    return EnqueuePacket(packet);
}

bool
MrcNetDevice::SendFrom(Ptr<Packet> packet,
                       const Address& source,
                       const Address& dest,
                       uint16_t protocolNumber)
{
    return EnqueuePacket(packet);
}

} // namespace ns3
