#ifndef MRC_SWITCH_H
#define MRC_SWITCH_H

#include "mrc-header.h"
#include "mrc-net-device.h"

#include "ns3/event-id.h"
#include "ns3/nstime.h"
#include "ns3/object.h"
#include "ns3/packet.h"

#include <cstdint>
#include <deque>
#include <map>
#include <unordered_map>
#include <vector>

namespace ns3
{

enum class SwitchLbMode : uint8_t
{
    ECMP = 0,     // Standard stateless ECMP (used by host-side PRB-Tag, REPS, Rondo, LAPS, DFS, PRIME, RR, WCMP)
    LETFLOW = 1,  // Adapted NS-3 LetFlow switch-side flowlet switching (from conweave-project/conweave-ns3)
    CONGA = 2,    // Adapted NS-3 CONGA switch-side DRE + ToR-to-ToR feedback (from conweave-project/conweave-ns3)
    CONWEAVE = 3  // Adapted NS-3 ConWeave switch-side epoch/TAIL/REPLY/NOTIFY + RxToR VOQ (from conweave-project/conweave-ns3)
};

enum class SwitchTier : uint8_t
{
    TOR = 0,
    AGG = 1,
    CORE = 2
};

/**
 * \brief Programmable datacenter switch supporting ECMP, PRB-Tag 1-hop tagging,
 *        fabric-wide INT, and open-source NS-3 LetFlow / CONGA / ConWeave+VOQ.
 */
class MrcSwitch : public Object
{
  public:
    static TypeId GetTypeId();
    MrcSwitch();
    ~MrcSwitch() override;

    void ConfigureTopology(SwitchTier tier,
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
                           double baseRttUs);

    void AddDownPort(Ptr<MrcNetDevice> dev);
    void AddUpPort(Ptr<MrcNetDevice> dev);
    void SetEcmpSeed(uint64_t newSeed) { m_ecmpSeed = newSeed; }

    Ptr<MrcNetDevice> GetUpPort(uint32_t idx) const { return m_upPorts.at(idx); }
    Ptr<MrcNetDevice> GetDownPort(uint32_t idx) const { return m_downPorts.at(idx); }
    uint32_t GetNumUpPorts() const { return static_cast<uint32_t>(m_upPorts.size()); }
    uint32_t GetNumDownPorts() const { return static_cast<uint32_t>(m_downPorts.size()); }

    // Packet entry point called by MrcNetDevice::ReceiveFromChannel
    void ReceivePacket(Ptr<MrcNetDevice> inDev, Ptr<Packet> pkt);

    // Deterministic independent ECMP path hash (shared with endpoint map builder for equal-info WCMP/PRB-Tag)
    static uint64_t Mix64(uint64_t x);
    static uint32_t ComputeEcmpPathIndex(uint64_t seed,
                                         uint16_t srcHost,
                                         uint16_t dstHost,
                                         uint16_t ev,
                                         uint32_t numPaths);

    // Switch-side LB telemetry
    uint64_t GetConweaveReroutes() const { return m_cwReroutes; }
    uint64_t GetConweaveVoqFlushes() const { return m_cwVoqFlushes; }
    uint64_t GetConweaveVoqTimeouts() const { return m_cwVoqTimeouts; }
    uint64_t GetFlowletSwitches() const { return m_flowletSwitches; }

    // Ground-truth query for source-ToR physical ECMP egress port (audit-only; zero impact on forwarding)
    int32_t QuerySrcUplinkPort(uint16_t srcHost, uint16_t dstHost, uint16_t ev) const
    {
        return QuerySrcUplinkPortWithSeed(m_ecmpSeed, srcHost, dstHost, ev);
    }
    int32_t QuerySrcUplinkPortWithSeed(uint64_t seed, uint16_t srcHost, uint16_t dstHost, uint16_t ev) const
    {
        uint32_t srcTor = HostToTor(srcHost);
        uint32_t dstTor = HostToTor(dstHost);
        if (srcTor == dstTor) return -1;
        uint32_t numPaths = NumPathsBetweenTors(srcTor, dstTor);
        uint32_t pIdx = ComputeEcmpPathIndex(seed, srcHost, dstHost, ev, numPaths);
        uint32_t torUp = 0;
        uint32_t aggUp = 0;
        DecodePathId(srcTor, dstTor, static_cast<uint16_t>(pIdx), torUp, aggUp);
        return static_cast<int32_t>(torUp);
    }

  protected:
    void DoDispose() override;

  private:
    uint32_t HostToTor(uint16_t host) const { return host / m_hostsPerTor; }
    uint32_t TorToPod(uint32_t tor) const { return (m_tiers == 3) ? (tor / m_torsPerPod) : 0u; }
    uint32_t NumPathsBetweenTors(uint32_t srcTor, uint32_t dstTor) const;
    void DecodePathId(uint32_t srcTor, uint32_t dstTor, uint16_t pathId, uint32_t& torUp, uint32_t& aggUp) const;
    uint32_t RandInt(uint32_t bound);

    void ForwardEcmp(Ptr<Packet> pkt, const MrcHeader& hdr);
    void ForwardDownward(Ptr<Packet> pkt, const MrcHeader& hdr);
    void ForwardByPathId(Ptr<Packet> pkt, MrcHeader& hdr, uint16_t pathId);

    // LetFlow (ported from conweave-project/conweave-ns3 letflow-routing.cc)
    void HandleLetflow(Ptr<Packet> pkt, MrcHeader& hdr);

    // CONGA (ported from conweave-project/conweave-ns3 conga-routing.cc)
    void HandleConga(Ptr<Packet> pkt, MrcHeader& hdr);
    void CongaDreDecayEvent();
    uint8_t CongaUpdateAndQuantizeDre(uint32_t portIdx, uint32_t pktBytes, Ptr<MrcNetDevice> outDev);
    uint8_t CongaQuantizePort(uint32_t portIdx, Ptr<MrcNetDevice> outDev) const;
    uint16_t CongaSelectBestPath(uint32_t dstTor, uint32_t numPaths);

    // ConWeave + ConWeaveVOQ (ported from conweave-project/conweave-ns3 conweave-routing.cc & conweave-voq.cc)
    void HandleConweave(Ptr<Packet> pkt, MrcHeader& hdr);
    void ConweaveSendReply(const MrcHeader& dataHdr, uint8_t replyPhase, uint16_t epoch);
    void ConweaveSendNotify(const MrcHeader& dataHdr, uint16_t congestedPathId);
    void ConweaveFlushVoq(uint32_t flowId, bool byTimeout);

    SwitchTier m_tier{SwitchTier::TOR};
    uint32_t m_switchId{0};
    uint32_t m_tiers{3};
    uint32_t m_hostsPerTor{4};
    uint32_t m_torsPerPod{4};
    uint32_t m_aggsPerPod{4};
    uint32_t m_numTors{32};
    uint32_t m_numAggs{32};
    uint32_t m_numCores{16};
    uint64_t m_ecmpSeed{13};
    SwitchLbMode m_lbMode{SwitchLbMode::ECMP};
    double m_baseRttUs{14.0};
    uint64_t m_rngState{1};

    std::vector<Ptr<MrcNetDevice>> m_downPorts;
    std::vector<Ptr<MrcNetDevice>> m_upPorts;

    // LetFlow state
    struct FlowletEntry
    {
        uint16_t pathId{0};
        Time activeTime{Seconds(0)};
    };
    std::unordered_map<uint32_t, FlowletEntry> m_letflowTable;
    Time m_letflowTimeout{MicroSeconds(25)};

    // CONGA state
    std::vector<double> m_dreUpBytes;
    std::vector<double> m_dreDownBytes;
    EventId m_dreEvent;
    Time m_dreInterval{MicroSeconds(20)};
    double m_dreAlpha{0.2};
    std::unordered_map<uint32_t, FlowletEntry> m_congaFlowlets;
    // m_congaToLeaf[dstTor][pathId] = remote CE (0..15)
    std::unordered_map<uint32_t, std::unordered_map<uint16_t, uint8_t>> m_congaToLeaf;
    // m_congaFromLeaf[srcTor][pathId] = measured CE to echo back
    std::unordered_map<uint32_t, std::unordered_map<uint16_t, uint8_t>> m_congaFromLeaf;
    Time m_congaFlowletTimeout{MicroSeconds(25)};

    // ConWeave TxToR state
    struct CwTxEntry
    {
        uint16_t epoch{0};
        uint8_t phase{0};
        uint16_t pathId{0xFFFF};
        Time activeTime{Seconds(0)};
        Time replyTimer{Seconds(100)};
        Time tailTime{Seconds(0)};
        bool stabilized{false};
        bool initialized{false};
    };
    struct CwRxEntry
    {
        uint16_t epoch{0};
        uint8_t phase{0};
        Time activeTime{Seconds(0)};
        Time phase0TxTime{Seconds(0)};
        Time phase0RxTime{Seconds(0)};
        Time tailTime{Seconds(0)};
        bool phase0Cache{false};
        bool reordering{false};
    };
    struct CwVoq
    {
        std::deque<Ptr<Packet>> fifo;
        EventId flushEvent;
    };

    std::unordered_map<uint32_t, CwTxEntry> m_cwTxTable;
    std::unordered_map<uint32_t, CwRxEntry> m_cwRxTable;
    std::unordered_map<uint32_t, CwVoq> m_cwVoqMap;
    std::unordered_map<uint32_t, Time> m_cwPathPauseUntil; // key = (dstTor << 16) | pathId

    Time m_cwExtraReplyDeadline{MicroSeconds(4)};
    Time m_cwExtraVoqFlushTime{MicroSeconds(8)};
    Time m_cwTxExpiry{MicroSeconds(150)};
    Time m_cwDefaultVoqWait{MicroSeconds(40)};
    Time m_cwPathPauseTime{MicroSeconds(8)};
    uint32_t m_cwVoqMaxPkts{64};

    uint64_t m_cwReroutes{0};
    uint64_t m_cwVoqFlushes{0};
    uint64_t m_cwVoqTimeouts{0};
    uint64_t m_flowletSwitches{0};
};

} // namespace ns3

#endif // MRC_SWITCH_H
