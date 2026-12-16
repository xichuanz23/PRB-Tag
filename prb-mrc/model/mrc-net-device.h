#ifndef MRC_NET_DEVICE_H
#define MRC_NET_DEVICE_H

#include "mrc-header.h"

#include "ns3/callback.h"
#include "ns3/channel.h"
#include "ns3/data-rate.h"
#include "ns3/event-id.h"
#include "ns3/mac48-address.h"
#include "ns3/net-device.h"
#include "ns3/node.h"
#include "ns3/nstime.h"
#include "ns3/packet.h"

#include <deque>
#include <map>
#include <vector>

namespace ns3
{

class MrcNetDevice;

/**
 * \brief Full-duplex point-to-point channel with independent directional delays
 *        and physical link-cut abort of in-flight frames.
 */
class MrcChannel : public Channel
{
  public:
    static TypeId GetTypeId();
    MrcChannel();
    ~MrcChannel() override = default;

    void Attach(Ptr<MrcNetDevice> devA, Ptr<MrcNetDevice> devB, Time delay);
    void SetDelay(Time delay);
    void SetDirectionalDelay(Ptr<MrcNetDevice> srcDev, Time delay);
    Time GetDelay(Ptr<MrcNetDevice> srcDev) const;

    bool TransmitStart(Ptr<Packet> p, Ptr<MrcNetDevice> srcDev, Time txTime);
    void AbortInFlightFrom(Ptr<MrcNetDevice> srcDev);

    std::size_t GetNDevices() const override;
    Ptr<NetDevice> GetDevice(std::size_t i) const override;

  protected:
    void DoDispose() override;

  private:
    struct InFlightFrame
    {
        EventId ev;
        Ptr<Packet> pkt;
    };

    void DeliverFrame(uint32_t wire, uint64_t frameId, Ptr<MrcNetDevice> dstDev, Ptr<Packet> p);

    Ptr<MrcNetDevice> m_dev[2];
    Time m_delay[2];
    uint64_t m_nextFrameId{1};
    std::map<uint64_t, InFlightFrame> m_inFlight[2];
};

enum class BlackholeMode : uint8_t
{
    FULL_LINK_DOWN = 0, // Drops ALL packets (DATA/ACK/NACK/PULL/CW ctrl) and flushes queued frames
    DATA_ONLY = 1       // Gray-failure silent data-plane drop (drops only new MRC_DATA; ctrl survives)
};

/**
 * \brief Dual-priority ECN + Payload-Trimming NetDevice for OCP MRC / UEC switches and NICs.
 *
 * Models:
 *  - Real store-and-forward serialization at DataRate m_bps (dynamically mutable mid-run)
 *  - High-priority queue for control (ACK/NACK/PULL/ConWeave ctrl) & trimmed headers
 *  - Low-priority queue for full DATA packets with ECN marking on dequeue and
 *    NDP/UEC payload trimming on low-queue overflow
 *  - Real switch multi-hop INT queue drain delay stamping (for DFS)
 *  - Stateless 1-byte source-ToR egress uplink tag stamping (for PRB-Tag)
 *  - Dynamic physical link blackhole or data-plane gray-failure injection (SetLinkDown)
 */
class MrcNetDevice : public NetDevice
{
  public:
    using MrcRxCallback = Callback<void, Ptr<MrcNetDevice>, Ptr<Packet>>;

    static TypeId GetTypeId();
    MrcNetDevice();
    ~MrcNetDevice() override;

    void ConfigurePort(DataRate rate,
                       uint64_t maxLowBytes,
                       uint64_t ecnThreshBytes,
                       bool isSwitchPort,
                       bool isSrcTorUplink,
                       uint8_t localPortId,
                       double nomGbps,
                       bool enableEcn = true,
                       bool enableTrim = true);

    void SetDataRate(DataRate rate);
    DataRate GetDataRate() const { return m_bps; }
    double GetGbps() const { return static_cast<double>(m_bps.GetBitRate()) / 1e9; }

    void SetLinkDown(bool down, BlackholeMode mode = BlackholeMode::FULL_LINK_DOWN);
    void SetIntermittentLossPct(uint32_t pct) { m_intermittentLossPct = (pct > 100u) ? 100u : pct; }
    void SetProbeQueueLimitPkts(uint32_t limit) { m_probeQueueLimitPkts = (limit > 0u) ? limit : 1u; }
    bool IsLinkDown() const { return m_linkDown; }
    BlackholeMode GetBlackholeMode() const { return m_blackholeMode; }
    void RecordBlackholeDrop(Ptr<Packet> pkt);

    void AttachChannel(Ptr<MrcChannel> ch) { m_channel = ch; }
    Ptr<MrcChannel> GetMrcChannel() const { return m_channel; }

    void SetMrcReceiveCallback(MrcRxCallback cb) { m_mrcRxCb = cb; }

    // Enqueue and send an MrcHeader-bearing packet
    bool EnqueuePacket(Ptr<Packet> packet);

    // Called by MrcChannel when packet finishes propagating from remote end
    void ReceiveFromChannel(Ptr<Packet> packet);

    // Estimated queueing + in-service drain time in nanoseconds (for feeder & INT)
    uint64_t GetLowQueueBytes() const { return m_lowQueueBytes; }
    uint32_t GetProbeQueueCount() const { return static_cast<uint32_t>(m_probeQueue.size()); }
    bool IsTxBusy() const { return m_txBusy; }
    uint64_t GetQueueDrainNs() const;

    // Port telemetry counters
    uint64_t GetNumEcnMarked() const { return m_numEcnMarked; }
    uint64_t GetNumTrimmed() const { return m_numTrimmed; }
    uint64_t GetNumDropped() const { return m_numDropped; }
    uint64_t GetNumProbeDrops() const { return m_numProbeDrops; }
    uint64_t GetTxProbeBytes() const { return m_txProbeBytes; }
    uint64_t GetNumBlackholeDrops() const { return m_numBlackholeDrops; }
    uint64_t GetNumBlackholeDataDrops() const { return m_numBlackholeDataDrops; }
    uint64_t GetNumBlackholeCtrlDrops() const { return m_numBlackholeCtrlDrops; }
    uint64_t GetNumTxPackets() const { return m_numTxPackets; }
    uint64_t GetTxDataBytes() const { return m_txDataBytes; }
    uint64_t GetQueueSampleCount() const { return m_qSampleCount; }
    double GetQueueSampleSumPkts() const { return m_qSampleSumPkts; }
    const std::vector<uint64_t>& GetQueueHistPkts() const { return m_qHistPkts; }

    // Standard ns3::NetDevice overrides
    void SetIfIndex(const uint32_t index) override { m_ifIndex = index; }
    uint32_t GetIfIndex() const override { return m_ifIndex; }
    Ptr<Channel> GetChannel() const override { return m_channel; }
    void SetAddress(Address address) override { m_address = Mac48Address::ConvertFrom(address); }
    Address GetAddress() const override { return m_address; }
    bool SetMtu(const uint16_t mtu) override { m_mtu = mtu; return true; }
    uint16_t GetMtu() const override { return m_mtu; }
    bool IsLinkUp() const override { return !m_linkDown; }
    void AddLinkChangeCallback(Callback<void> callback) override {}
    bool IsBroadcast() const override { return false; }
    Address GetBroadcast() const override { return Mac48Address("ff:ff:ff:ff:ff:ff"); }
    bool IsMulticast() const override { return false; }
    Address GetMulticast(Ipv4Address multicastGroup) const override { return Mac48Address::GetBroadcast(); }
    Address GetMulticast(Ipv6Address addr) const override { return Mac48Address::GetBroadcast(); }
    bool IsBridge() const override { return false; }
    bool IsPointToPoint() const override { return true; }
    bool Send(Ptr<Packet> packet, const Address& dest, uint16_t protocolNumber) override;
    bool SendFrom(Ptr<Packet> packet, const Address& source, const Address& dest, uint16_t protocolNumber) override;
    Ptr<Node> GetNode() const override { return m_node; }
    void SetNode(Ptr<Node> node) override { m_node = node; }
    bool NeedsArp() const override { return false; }
    void SetReceiveCallback(ReceiveCallback cb) override { m_rxCallback = cb; }
    void SetPromiscReceiveCallback(PromiscReceiveCallback cb) override {}
    bool SupportsSendFrom() const override { return false; }

  protected:
    void DoDispose() override;

  private:
    void StartTransmitNext();
    void TransmitComplete();
    Ptr<Packet> TrimPacket(Ptr<Packet> pkt, MrcHeader& hdr);

    Ptr<Node> m_node;
    Ptr<MrcChannel> m_channel;
    MrcRxCallback m_mrcRxCb;
    ReceiveCallback m_rxCallback;
    Mac48Address m_address;
    uint32_t m_ifIndex{0};
    uint16_t m_mtu{4000};

    DataRate m_bps{DataRate("100Gbps")};
    uint64_t m_maxLowBytes{800000};
    uint64_t m_ecnThreshBytes{160000};
    bool m_isSwitchPort{false};
    bool m_isSrcTorUplink{false};
    uint8_t m_localPortId{0};
    double m_nomGbps{100.0};
    bool m_enableEcn{true};
    bool m_enableTrim{true};
    bool m_linkDown{false};
    uint32_t m_intermittentLossPct{0};
    uint64_t m_grayDropSeq{0};
    BlackholeMode m_blackholeMode{BlackholeMode::FULL_LINK_DOWN};

    std::deque<Ptr<Packet>> m_highQueue;
    std::deque<Ptr<Packet>> m_lowQueue;
    std::deque<Ptr<Packet>> m_probeQueue; // Strict lowest-priority QoS queue for Rondo active probes
    uint64_t m_highQueueBytes{0};
    uint64_t m_lowQueueBytes{0};
    uint64_t m_probeQueueBytes{0};
    bool m_txBusy{false};
    EventId m_txCompleteEvent;
    uint32_t m_highStreak{0};

    uint64_t m_numEcnMarked{0};
    uint64_t m_numTrimmed{0};
    uint64_t m_numDropped{0};
    uint64_t m_numProbeDrops{0};
    uint64_t m_txProbeBytes{0};
    uint32_t m_probeQueueLimitPkts{64};
    uint64_t m_numBlackholeDrops{0};
    uint64_t m_numBlackholeDataDrops{0};
    uint64_t m_numBlackholeCtrlDrops{0};
    uint64_t m_numTxPackets{0};
    uint64_t m_txDataBytes{0};
    uint64_t m_qSampleCount{0};
    double m_qSampleSumPkts{0.0};
    std::vector<uint64_t> m_qHistPkts;
};

} // namespace ns3

#endif // MRC_NET_DEVICE_H
