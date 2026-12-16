#ifndef MRC_TRANSPORT_H
#define MRC_TRANSPORT_H

#include "mrc-header.h"
#include "mrc-lb-selector.h"
#include "mrc-net-device.h"

#include "ns3/callback.h"
#include "ns3/data-rate.h"
#include "ns3/event-id.h"
#include "ns3/nstime.h"
#include "ns3/object.h"
#include "ns3/packet.h"

#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace ns3
{

enum class CcMode : uint8_t
{
    FIXED = 0,
    NSCC = 1,
    SWIFT = 2,
    DCQCN = 3,
    LAPS = 4
};

CcMode ParseCcMode(const std::string& name);

struct FlowResult
{
    uint32_t flowId = 0;
    uint16_t srcHost = 0;
    uint16_t dstHost = 0;
    double startUs = 0.0;
    double endUs = 0.0;
    uint64_t flowBytes = 0;
    uint32_t finalCwndBytes = 0;
    uint64_t flightEndBytes = 0;
    uint64_t newPackets = 0;
    uint64_t rtxPackets = 0;
    uint64_t dataAcks = 0;
    uint64_t dupAcks = 0;
    uint64_t dataNacks = 0;
    uint64_t dupNacks = 0;
    uint64_t rondoProbePkts = 0;
    uint64_t rondoProbeBytes = 0;
    uint64_t rondoProbeAcks = 0;
    uint64_t rondoProbeWinStarts = 0;
    uint64_t rondoProbeWinStops = 0;
    uint64_t highestSent = 0;
    uint64_t maxOooPkts = 0;
    uint64_t oooBufDrops = 0;
    uint64_t oooOver64 = 0;
    uint64_t oooOver128 = 0;
    uint64_t oooOver256 = 0;
    uint64_t mprStallEvents = 0;
    uint64_t mprStallBlocked = 0;
    double mprStallUs = 0.0;
    uint64_t failOpen = 0;
    uint64_t inflightEnd = 0;
    uint64_t seqMapEnd = 0;
    uint64_t conservationErrorBytes = 0;
    double baseRttUs = 0.0;
    double firstSlowDetectUs = -1.0;
    SelectorAccessStats accessStats;
    SelectorDiagStats diagStats;
    bool completed = false;
};

class MrcHost;

/**
 * \brief Per-receiver pull pacer (0.99 * line rate) for fixed-window NDP/MRC mode.
 */
class MrcPullPacer : public Object
{
  public:
    static TypeId GetTypeId();
    MrcPullPacer();
    ~MrcPullPacer() override = default;

    void Configure(Ptr<MrcNetDevice> nicDev, DataRate linkRate, uint32_t mss, double linkUtil = 0.99);
    void EnqueuePull(Ptr<Packet> pullPkt);

  protected:
    void DoDispose() override;

  private:
    void SendNextPull();

    Ptr<MrcNetDevice> m_nicDev;
    Time m_pktDrainTime{NanoSeconds(320)};
    Time m_lastPullTime{Seconds(0)};
    std::deque<Ptr<Packet>> m_queue;
    EventId m_nextEvent;
    bool m_active{false};
};

class MrcSender : public Object
{
    friend struct PrbMrcTestAccessor;

  public:
    static TypeId GetTypeId();
    MrcSender();
    ~MrcSender() override = default;

    struct Config
    {
        uint32_t flowId = 1;
        uint16_t srcHost = 0;
        uint16_t dstHost = 1;
        uint64_t flowSizeBytes = 0;
        Time startTime = Seconds(0);
        bool startOnDemand = false; // If true, started explicitly by BarrierCoordinator
        uint32_t mss = 4000;
        uint32_t numPaths = 32;
        uint32_t cwndPkts = 50;
        uint32_t ccInitCwndPkts = 16;
        uint32_t ccMaxCwndPkts = 64;
        uint64_t bdpBytes = 174768;
        uint32_t oooBufCap = 64;
        bool mprEnabled = true;
        uint32_t mprPkts = 64;
        uint32_t minRtoUs = 200;
        uint32_t rtoBackoffCapUs = 2000;
        double nicLinkGbps = 100.0;
        CcMode ccMode = CcMode::NSCC;
        LbPolicy policy = LbPolicy::PRB_TAG;
        PrbParams prbParams;
        OnlineCacheMode onlineCacheMode = OnlineCacheMode::OFF;
        MrcHostOnlineCache* hostCache = nullptr;
        uint64_t seed = 13;
        bool coldAckReq = false; // Set 1-bit ack_req while unbound EVs remain (for sparse coalesced SACK)
        std::vector<double> lapsBaseValUs;
        double lapsProbeSerialCompUs = 0.0;
    };

    using FlowDoneCallback = Callback<void, uint32_t, double>;

    void Configure(const Config& cfg,
                   Ptr<MrcNetDevice> nicDev,
                   const std::vector<uint32_t>& uplinkIds,
                   const std::vector<double>& localUplinkGbps);

    void SetFlowDoneCallback(FlowDoneCallback cb) { m_doneCb = cb; }
    void SetGroundTruthPortQuery(std::function<int32_t(uint16_t)> fn) { m_selector.SetGroundTruthPortQuery(std::move(fn)); }
    void TriggerStart();
    void Start();
    void ReceivePacket(Ptr<Packet> pkt, const MrcHeader& hdr);
    bool IsCompleted() const { return m_completed; }
    FlowResult GetResult() const;

  protected:
    void DoDispose() override;

  private:
    bool SenderCcEnabled() const { return m_cfg.ccMode != CcMode::FIXED; }
    bool MprActive() const { return m_cfg.mprEnabled && m_cfg.mprPkts > 0; }
    uint64_t MprUpperBytes() const;
    bool CanSendNewUnderMpr() const;
    void NoteMprStall(uint64_t nowNs);
    void MaybeEndMprStall(uint64_t nowNs, bool force);
    uint64_t SelectNextNewSeqno(uint16_t chosenEv, uint64_t nowNs);

    void SendCcWindow();
    void SendOnePacket(uint64_t seqno, uint16_t ev, bool retransmit, uint32_t pacerNo);
    void SendProbe(uint16_t ev, bool lowPriority, uint32_t payloadBytes = 0);
    void ProcessAck(Ptr<Packet> pkt, const MrcHeader& hdr);
    void ProcessNack(Ptr<Packet> pkt, const MrcHeader& hdr);
    void ProcessPull(const MrcHeader& hdr);
    void ProcessProbeAck(const MrcHeader& hdr);
    void DrainBankedPulls();
    void RondoProbeEvent();
    void UpdateRondoProbeTrigger(uint64_t nowNs);

    void UpdateCcOnAck(uint64_t rttNs, bool ecnMarked, uint32_t ackedPkts = 1);
    void UpdateCcOnNack(bool ecnMarked);
    void UpdateCcOnRto();

    void RtoScanEvent();
    void FinishFlow(uint64_t nowNs);

    Config m_cfg;
    Ptr<MrcNetDevice> m_nicDev;
    MrcLbSelector m_selector;

    uint32_t m_cwndBytes{200000};
    double m_ccCwndD{64000.0};
    uint64_t m_lastAcked{0};
    uint64_t m_highestSent{0};
    std::set<uint64_t> m_unackedSeqs;
    std::set<uint64_t> m_pendingPerPktAck; // Decoupled from cumAck wipe: tracks per-seqno first ACK telemetry
    std::set<uint64_t> m_skippedPsns;
    std::map<uint64_t, uint64_t> m_sentTimesNs;
    std::map<uint64_t, uint64_t> m_lastSendTsNs;
    std::map<uint64_t, uint32_t> m_seqRetxCount;
    std::deque<uint64_t> m_rtxQueue;
    std::set<uint64_t> m_rtxInQueue;
    uint32_t m_bankedPulls{0};

    // RTT / RTO estimator
    uint64_t m_baseRttNs{0};
    uint64_t m_srttNs{0};
    uint64_t m_rttVarNs{0};
    uint64_t m_rtoNs{200000};
    EventId m_rtoEvent;
    EventId m_startEvent;
    EventId m_probeEvent;

    // CC state (UEC NSCC SMaRTT / Swift / DCQCN / LAPS ToN 2026 Alg. 2)
    uint64_t m_ccAvgDelayNs{0};
    uint64_t m_ccRcvdBytes{0};
    uint64_t m_ccFiCount{0};
    bool m_ccFastInc{false};
    double m_ccIncBytes{0.0};
    uint64_t m_ccLastDecNs{0};
    uint64_t m_ccLastAdjustNs{0};
    uint32_t m_ccRttAcks{0};
    uint32_t m_ccRttEcns{0};
    uint64_t m_ccRttEpochNs{0};
    double m_ccDcqcnAlpha{0.0};
    double m_lapsExpCwnd{0.0};
    uint64_t m_lapsNxtDecNs{0};
    uint64_t m_lapsNxtIncNs{0};
    uint32_t m_lapsIncStage{0};

    // HOL MPR stall metrics
    bool m_mprStalled{false};
    uint64_t m_mprStallStartNs{0};
    uint64_t m_mprStallTimeNs{0};
    uint64_t m_mprStallEvents{0};
    uint64_t m_mprStallBlocked{0};

    // Packet stats
    uint64_t m_newPackets{0};
    uint64_t m_rtxPackets{0};
    uint64_t m_dataAcks{0};
    uint64_t m_dupAcks{0};
    uint64_t m_dataNacks{0};
    uint64_t m_dupNacks{0};
    uint64_t m_rondoProbePkts{0};
    uint64_t m_rondoProbeBytes{0};
    uint64_t m_rondoProbeAcks{0};
    uint64_t m_rondoProbeWinStarts{0};
    uint64_t m_rondoProbeWinStops{0};
    bool m_rondoProbeActive{false};
    uint64_t m_rondoProbeUntilNs{0};
    uint32_t m_rondoCleanEpochs{0};
    uint64_t m_rondoLastTriggerCheckNs{0};
    uint64_t m_rondoInitBaseRttNs{14000ULL};
    uint64_t m_txSeqCounter{0};
    uint64_t m_lastProgressNs{0};
    bool m_started{false};
    bool m_completed{false};
    double m_actualStartUs{0.0};
    double m_endUs{0.0};
    FlowDoneCallback m_doneCb;
};

class MrcReceiver : public Object
{
  public:
    static TypeId GetTypeId();
    MrcReceiver();
    ~MrcReceiver() override = default;

    void Configure(uint32_t flowId,
                   uint16_t srcHost,
                   uint16_t dstHost,
                   uint32_t mss,
                   uint32_t oooBufCap,
                   bool oooSilentDrop,
                   bool pullEnabled,
                   Ptr<MrcNetDevice> nicDev,
                   Ptr<MrcPullPacer> pullPacer);
    void ConfigureSackAndReverseDelay(uint32_t sackEveryK,
                                      uint32_t sackDelayUs,
                                      double revAckDelayUs,
                                      uint32_t revAckDelayStartUs = 0);

    void ReceivePacket(Ptr<Packet> pkt, const MrcHeader& hdr);

    uint64_t GetMaxOooPkts() const { return m_maxOooPkts; }
    uint64_t GetOooBufDrops() const { return m_oooBufDrops; }
    uint64_t GetOooOver64() const { return m_oooOver64; }
    uint64_t GetOooOver128() const { return m_oooOver128; }
    uint64_t GetOooOver256() const { return m_oooOver256; }
    uint64_t GetUniqueDeliveredBytes() const { return m_uniqueDeliveredBytes; }
    uint64_t GetUniqueDeliveredPkts() const { return m_uniqueDeliveredPkts; }
    uint64_t GetDupDataPkts() const { return m_dupDataPkts; }

  protected:
    void DoDispose() override;

  private:
    void SendAck(const MrcHeader& dataHdr, uint64_t fwdDelayNs, bool isDup, uint64_t pktTxSeq = 0);
    void DeliverDelayedAck(Ptr<Packet> ack);
    void FlushCoalescedSack();
    void SendNack(const MrcHeader& dataHdr, uint64_t pktTxSeq = 0);
    void EnqueuePull(const MrcHeader& dataHdr);

    uint32_t m_flowId{0};
    uint16_t m_srcHost{0};
    uint16_t m_dstHost{0};
    uint32_t m_mss{4000};
    uint32_t m_oooBufCap{64};
    bool m_oooSilentDrop{true};
    bool m_pullEnabled{false};
    uint32_t m_sackEveryK{1};
    uint32_t m_sackDelayUs{10};
    double m_revAckDelayUs{0.0};
    uint64_t m_revAckDelayStartNs{0};
    uint32_t m_sackPendingCount{0};
    bool m_sackPendingEcn{false};
    bool m_hasPendingSack{false};
    MrcHeader m_pendingAckHdr;
    uint64_t m_pendingFwdDelayNs{0};
    uint64_t m_pendingAckTxSeq{0};
    EventId m_sackFlushEvent;

    Ptr<MrcNetDevice> m_nicDev;
    Ptr<MrcPullPacer> m_pullPacer;

    uint64_t m_cumAck{0};
    uint64_t m_lowestUnsackedPsn{0};
    bool m_hasLowestUnsacked{false};
    std::set<uint64_t> m_receivedOoo;
    std::map<uint64_t, uint64_t> m_lastTrimSendTsNs;
    uint32_t m_pullSeq{0};

    uint64_t m_maxOooPkts{0};
    uint64_t m_oooBufDrops{0};
    uint64_t m_oooOver64{0};
    uint64_t m_oooOver128{0};
    uint64_t m_oooOver256{0};
    uint64_t m_uniqueDeliveredBytes{0};
    uint64_t m_uniqueDeliveredPkts{0};
    uint64_t m_dupDataPkts{0};
};

/**
 * \brief End-host demultiplexing NIC wrapper attached to an ns3::Node.
 */
class MrcHost : public Object
{
  public:
    static TypeId GetTypeId();
    MrcHost();
    ~MrcHost() override = default;

    void Configure(uint16_t hostId, Ptr<MrcNetDevice> nicDev, DataRate linkRate, uint32_t mss);
    void RegisterSender(uint32_t flowId, Ptr<MrcSender> sender);
    void RegisterReceiver(uint32_t flowId, Ptr<MrcReceiver> receiver);
    Ptr<MrcNetDevice> GetNic() const { return m_nicDev; }
    Ptr<MrcPullPacer> GetPullPacer() const { return m_pullPacer; }
    MrcHostOnlineCache* GetOnlineCache() { return &m_onlineCache; }

  protected:
    void DoDispose() override;

  private:
    void OnNicReceive(Ptr<MrcNetDevice> dev, Ptr<Packet> pkt);

    uint16_t m_hostId{0};
    Ptr<MrcNetDevice> m_nicDev;
    Ptr<MrcPullPacer> m_pullPacer;
    MrcHostOnlineCache m_onlineCache;
    std::unordered_map<uint32_t, Ptr<MrcSender>> m_senders;
    std::unordered_map<uint32_t, Ptr<MrcReceiver>> m_receivers;
};

} // namespace ns3

#endif // MRC_TRANSPORT_H
