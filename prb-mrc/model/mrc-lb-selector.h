#ifndef MRC_LB_SELECTOR_H
#define MRC_LB_SELECTOR_H

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace ns3
{

enum class LbPolicy : uint8_t
{
    PRB_TAG = 0,       // Main scheme: true cold-start full online (6-bit portId + 2-bit rateCode)
    PRB_TAG_PRELOADED, // Ablation: warm-start / preloaded local ToR EV->port map & initial rates
    PRB_TAG_STATIC,    // Ablation: preloaded static capacity budgeting without online adaptation
    PRB_TAG_NOCAP,     // Ablation: preloaded EV->port map without rate ceiling
    PRB_TAG_ONLINE,    // Ablation: cold-start online 6-bit portId only (ignores 2-bit rateCode)
    PRB_EV_ONLY,       // Ablation: pure Level-2 EV scoring without port ID, rate code, port cache, or sibling state
    WCMP_PHYS,
    CONGA_TAG,
    LETFLOW,
    CONWEAVE,
    DFS_INT,
    REPS_OFFICIAL,
    RONDO,
    PRIME,
    LAPS_JOINT,
    RR_FIXED
};

enum class OnlineCacheMode : uint8_t
{
    OFF = 0,           // Per-flow cold-start (no state shared across flows/steps)
    PERSISTENT_QP = 1, // Zero-prior cold-start cached per (srcHost, dstHost) persistent QP
    NIC_SHARED = 2     // Persistent QP + NIC-local M-entry shared source-ToR uplink rate/health table
};

OnlineCacheMode ParseOnlineCacheMode(const std::string& name);

enum class PrbFastPathMode : uint8_t
{
    LEGACY_SCAN = 0, // Original simulator scan: O(W_max) m_seqToEv + O(N) Level-1 EV loops
    EXACT_O1 = 1,    // O(1) intrusive per-port/per-EV oldest-ts lists + lazy Level-2 (bit-exact with legacy)
    HW_O1 = 2        // Full hardware O(M + |E(p*)|): EXACT_O1 + ACK-cached port queuing excess (0 Level-1 EV reads)
};

PrbFastPathMode ParseFastPathMode(const std::string& name);
std::string FastPathModeName(PrbFastPathMode mode);

struct SelectorAccessStats
{
    uint64_t sendCalls = 0;
    uint64_t sendSeqRingReads = 0;
    uint64_t sendUplinkReads = 0;
    uint64_t sendEvReads = 0;
    uint64_t sendMaxTotalReads = 0;
    uint64_t sendLazyRetries = 0;
    uint64_t ackCalls = 0;
    uint64_t ackUplinkReads = 0;
    uint64_t ackEvReads = 0;
    uint64_t bindRolloverSteps = 0;
};

struct MrcHostOnlineCache
{
    struct CachedPortRate
    {
        double ratio = 1.0;
        uint64_t lastSendTsNs = 0;
        uint64_t lastTxSeq = 0;
    };
    struct SharedUplinkState
    {
        double ratio = 1.0;
        uint64_t lastSendTsNs = 0;
        uint64_t lastTxSeq = 0;
        uint64_t quarantineUntilNs = 0; // ONLY corroborated first-hop ToR uplink outage
        uint64_t quarantineSetNs = 0;
        uint64_t lastAckNs = 0;
        uint64_t lastAliveNs = 0; // Live ACK or trimmed NACK proving first-hop port is physically UP
        bool hasRate = false;
    };
    std::unordered_map<uint16_t, std::unordered_map<uint16_t, uint32_t>> evToPortByDst;
    std::unordered_map<uint16_t, std::unordered_map<uint32_t, CachedPortRate>> portRateByDst;
    std::unordered_map<uint32_t, SharedUplinkState> sharedSrcUplinks;
};

struct PortPauseInterval
{
    uint32_t portId = 0;
    uint64_t startNs = 0;
    uint64_t endNs = 0;
};

struct RtoDecisionEvent
{
    uint32_t portId = 0;
    uint64_t rtoNs = 0;
    uint64_t sentNs = 0;
    bool pausedPort = false;
    bool siblingAlive = false;
};

struct SelectorDiagStats
{
    uint64_t rebindEvents = 0;
    uint64_t rebindMigratedPkts = 0;
    uint64_t portMismatchAcks = 0;
    uint64_t boundPktsSent = 0;
    uint64_t gtSendMisattrPkts = 0;
    uint64_t gtAckMisattrPkts = 0;
    uint64_t gtStaleRollbacks = 0;
    uint64_t oooStaleRollbacks = 0;
    uint64_t sameTsSameEvSends = 0;
    uint64_t sameTsPortConflicts = 0;
    double allBoundUs = -1.0;
    uint32_t unboundRemaining = 0;
    std::vector<PortPauseInterval> portPauses;
    std::vector<RtoDecisionEvent> rtoDecisions;
    std::vector<std::tuple<uint64_t, uint16_t, uint32_t>> bindHistory; // (nowNs, ev, portId)
};

struct PrbParams
{
    double alpha = 0.25;
    double thetaCong = 1.35;
    double betaRec = 0.02;
    double stallMult = 4.5;
    double qMult = 8.0;
    double incastThresh = 0.75;
    bool decoupleRate = false; // If true, avoid maxWeight * (ref/qEwmaP) double-counting
    PrbFastPathMode fastPathMode = PrbFastPathMode::EXACT_O1;
    double lapsBeta = 0.15;    // LAPS Softmax inverse-temperature beta (1/us, calibrated for zero herd oscillation)
    bool dynamicRebind = true; // Monotone send-ts guarded dynamic ECMP EV->port rebinding
    bool advanceObsOnMatch = true; // Advance t_e^{obs} on same-port receipts (prevents A->B->A OOO rollback)
    bool disableTier2 = false; // Ablation: keep 1-B feedback + Level-1 + CC, disable Level-2 intra-port EV control
    bool sendTsLiveness = true; // Require sibling lastAckSendTsNs > rtoSentNs to guard against delayed reverse ACKs
    bool rondoMtuRateProbing = false; // Rondo Sec. 4.2.2 MTU gap-filling + probe-ACK arrival-rate capacity probing
    bool rondoMtuTriggerProbing = false; // Rondo Sec. 4.2.2 gated startup + 5-clean-epoch -> 3-RTT runtime probing
    bool useTxSeq = true; // Use per-QP monotonic tx_seq to break same-timestamp ties in (t_send, tx_seq) ordering
};

/**
 * \brief Unified endpoint EV selector for NS-3 OCP MRC transport.
 *
 * Implements:
 *  - PRB-Tag (Alg. 1) + ablations (Static, NoCap, Online)
 *  - Official ETH SPCL CircularBufferREPS + True Freezing Mode (buffer_reps.cpp)
 *  - Equal-information physical WCMP (smooth deficit WRR over source-ToR uplinks)
 *  - Rondo (ARCC + capacity probe + deficit selection + non-FIFO PSN skip scheduler)
 *  - LAPS (RTT Softmax spraying coupled with LAPS joint CC)
 *  - DFS (real multi-hop NS-3 switch INT max-hop queue delay + OOO budget dual-mode)
 *  - PRIME (pseudo-random permutation RR + severity-weighted congestion history + decay)
 *  - Round-Robin (deterministic EV spraying)
 *  - Pass-through for switch-side NS-3 ConWeave / CONGA / LetFlow
 */
class MrcLbSelector
{
  public:
    static LbPolicy ParsePolicy(const std::string& name);
    static std::string PolicyName(LbPolicy policy);
    static bool IsSwitchSidePolicy(LbPolicy policy);
    static bool IsOnlineBindingPolicy(LbPolicy policy);
    static bool UsesEchoedRateCode(LbPolicy policy);
    static bool IsPrbFamily(LbPolicy policy);

    void Configure(LbPolicy policy, const PrbParams& params);
    void SetOnlineHostCache(MrcHostOnlineCache* cache, OnlineCacheMode mode)
    {
        m_hostCache = cache;
        m_cacheMode = mode;
    }
    // Optional ground-truth switch egress port query (audit-only during ECMP remapping experiments)
    void SetGroundTruthPortQuery(std::function<int32_t(uint16_t)> fn) { m_truePortQuery = std::move(fn); }
    LbPolicy GetPolicy() const { return m_policy; }

    void SetRouteProperties(const std::vector<uint32_t>& uplinkIds,
                            const std::vector<double>& localUplinkGbps);
    void SetLapsBaseDelays(const std::vector<double>& baseValUs, double probeSerialCompUs);

    void Initialize(uint32_t pathCount,
                    uint32_t srcHost,
                    uint32_t dstHost,
                    uint32_t pktBytes,
                    uint32_t cwndPkts,
                    uint64_t bdpBytes,
                    uint64_t seed,
                    uint32_t oooBufCap,
                    uint64_t nowNs,
                    double nicLinkGbps = 100.0);

    void SetCwndPkts(uint32_t cwndPkts) { m_cwndPkts = cwndPkts > 0 ? cwndPkts : 1; }

    uint16_t ChooseForPacket(uint64_t nowNs, bool retransmit);
    void OnPacketSent(uint64_t seqno, uint16_t ev, uint64_t nowNs, bool retransmit, uint64_t pktTxSeq = 0);
    void OnDataAck(uint64_t ackno,
                   uint16_t ev,
                   uint64_t rttNs,
                   uint64_t fwdDelayNs,
                   double intQdelayUs,
                   uint8_t echoedUplinkTag,
                   bool ecnMarked,
                   uint64_t cumulativeAck,
                   uint64_t nowNs,
                   uint64_t pktSendTsNs = 0,
                   const std::vector<uint64_t>* sackSeqs = nullptr,
                   uint64_t pktTxSeq = 0);
    void OnDuplicateAckRelease(uint64_t ackno,
                               uint64_t cumulativeAck,
                               uint64_t nowNs = 0,
                               const std::vector<uint64_t>* sackSeqs = nullptr);
    void OnDataNack(uint64_t seqno,
                    uint16_t ev,
                    bool ecnMarked,
                    uint64_t nowNs,
                    uint8_t echoedUplinkTag = 0,
                    uint64_t pktSendTsNs = 0,
                    uint64_t pktTxSeq = 0);
    void OnProbeAck(uint16_t ev,
                    uint64_t rttNs,
                    uint64_t fwdDelayNs,
                    bool ecnMarked,
                    bool isLowProbe,
                    uint64_t nowNs);
    void OnRtxTimeout(uint64_t seqno, uint64_t nowNs);

    // Rondo non-FIFO PSN skip, native ARCC window, and low-priority active probe hooks
    bool UsesPsnSkip() const { return m_policy == LbPolicy::RONDO; }
    uint32_t PsnSkipForEv(uint16_t ev, uint64_t nowNs) const;
    uint32_t RondoTargetCwndBytes(uint32_t minBytes, uint32_t maxBytes) const;
    void PopRondoProbeEvs(uint64_t nowNs, std::vector<uint16_t>& evsOut, uint32_t maxCount = 4);
    uint16_t NextRondoMtuProbeEv(uint64_t nowNs);

    // Faithful LAPS (IEEE ToN June 2026) OWD active-probing & ECN-free Alg. 2 congestion hooks
    bool PopPendingLapsProbeEv(uint16_t& evOut);
    bool LapsGetCongestionMetrics(uint64_t nowNs, double& maxBaseUs, double& minRealUs) const;
    double GetEvLapsRealValUs(uint16_t ev) const { return (ev < m_evs.size()) ? m_evs[ev].lapsRealValUs : 0.0; }
    double GetEvRondoW(uint16_t ev) const { return (ev < m_evs.size()) ? m_evs[ev].rondoW : 0.0; }

    // Exact byte-conservation ledger audit & white-box inspection
    uint64_t ConservationErrorBytes() const;
    uint64_t GetInflightBytes() const;
    uint64_t GetSeqMapSize() const { return m_seqToEv.size(); }
    uint64_t GetFailOpenCount() const { return m_failOpenCount; }
    uint32_t GetNumUplinks() const { return static_cast<uint32_t>(m_uplinks.size()); }
    double GetBaseRttUs() const { return m_baseRttUs; }
    double GetMaxNomGbps() const { return m_maxNomGbps; }
    double GetFirstSlowDetectUs() const { return m_firstSlowDetectUs; }
    double GetUplinkMaxWeight(uint32_t portId) const;
    double GetUplinkWeight(uint32_t portId) const;
    int32_t GetEvBoundPortId(uint16_t ev) const;
    uint64_t GetUplinkInflightBytes(uint32_t portId) const;
    bool HasUnboundEvs() const { return m_unboundEvCount > 0; }
    void FinalizeDiagnostics(uint64_t endNs);
    const SelectorDiagStats& GetDiagStats() const { return m_diagStats; }
    const SelectorAccessStats& GetAccessStats() const { return m_accessStats; }
    bool VerifyO1OldestParity() const;

  private:
    struct SeqEntry;
    struct UplinkState;
    double RandUnit();
    uint32_t RandInt(uint32_t bound);
    void LinkSeqIntoEv(SeqEntry* node, uint16_t ev);
    void UnlinkSeqFromEv(SeqEntry* node);
    void LinkSeqIntoUplink(SeqEntry* node, int32_t upIdx);
    void UnlinkSeqFromUplink(SeqEntry* node);
    void RefreshUplinkCachedMinEv(UplinkState& u, uint64_t nowNs, double ref);
    void CloseUplinkPauseInterval(UplinkState& u, uint64_t closeNs);
    void ReleaseSeq(uint64_t seqno, bool creditLiveness = false, uint64_t nowNs = 0);
    void ReleaseCumulative(uint64_t cumAck, bool creditLiveness = false, uint64_t nowNs = 0);
    void AuditConservation() const;

    double PrbRefRttUs(uint64_t nowNs) const;
    double PrbGlobalMinRttUs() const;
    double PrbEvOnlyRefRttUs(uint64_t nowNs) const;
    double PrbEvOnlyGlobalMinRttUs() const;
    double PrbGlobalEcnFrac() const;
    uint16_t ChoosePrbTag(uint64_t nowNs);
    uint16_t ChoosePrbEvOnly(uint64_t nowNs);
    void BindOrUpdateFromTag(uint16_t ev,
                             uint8_t echoedUplinkTag,
                             uint64_t pktSendTsNs,
                             uint64_t nowNs,
                             uint64_t pktTxSeq = 0);
    void UpdatePrbTagAck(uint16_t ev,
                         uint64_t rttNs,
                         uint8_t echoedUplinkTag,
                         uint64_t pktSendTsNs,
                         bool ecnMarked,
                         uint64_t nowNs,
                         uint64_t pktTxSeq = 0);
    void UpdatePrbEvOnlyAck(uint16_t ev, uint64_t rttNs, bool ecnMarked, uint64_t nowNs);

    uint16_t ChooseWcmpPhys();
    uint16_t ChooseDfsInt(uint64_t nowNs, bool retransmit);
    uint16_t ChooseRepsOfficial(uint64_t nowNs);
    uint16_t ChooseRondo(uint64_t nowNs);
    uint16_t ChoosePrime();
    uint16_t ChooseLaps(uint64_t nowNs);
    void RondoMaybeUpdateArcc(uint64_t nowNs);

    struct EvState
    {
        uint64_t qBytes = 0;
        int32_t uplinkIdx = -1;
        double rttEwmaUs = 0.0;
        double rttMinUs = 0.0;
        double fwdEwmaUs = 0.0;
        double fwdMinUs = 0.0;
        uint32_t fwdStableCnt = 0;
        double intQdelayUs = 0.0;
        double evWeight = 1.0;
        uint64_t lastAckNs = 0;
        uint64_t lastAckSendTsNs = 0;
        uint64_t lastBindSendTsNs = 0;
        uint64_t lastBindTxSeq = 0;
        uint64_t maxSeenSendTsNs = 0; // Diagnostic ground-truth max sendTs observed on this EV
        uint64_t maxSeenTxSeq = 0;
        uint64_t lastSentNs = 0;
        bool hasSent = false;
        uint64_t lastRecoverNs = 0;
        uint64_t lastCleanNs = 0;
        uint64_t lastCongNs = 0;
        uint64_t ecnCooldownUntilNs = 0;
        uint64_t quarantineUntilNs = 0;
        uint32_t timeoutStreak = 0;
        uint64_t ackCount = 0;

        // Faithful LAPS (IEEE ToN June 2026): pre-initialized baseVal, real-time OWD & active-probing freshness
        double lapsBaseValUs = 0.0;
        double lapsRealValUs = 0.0;
        uint64_t lapsLastUpdateNs = 0;

        // Rondo ARCC + low-priority active probing (separate probe min RTT avoids 64B vs 4KB serialization bias)
        double rondoW = 2.0;
        double rondoQMargin = 0.5;
        double rondoAckRate = 0.0;
        double rondoProbeAckRate = 0.0;
        double rondoDeficit = 0.0;
        double rondoProbeMinRttUs = 0.0;
        double rondoStableMinRttUs = 0.0;
        uint32_t rondoCleanStableCnt = 0;
        uint32_t rondoIntervalProbeAcks = 0;
        uint32_t rondoIntervalAcks = 0;
        uint32_t rondoProbeCleanStreak = 0;
        uint64_t rondoLastProbeNs = 0;

        // PRIME
        int32_t primePenalty = 0;

        // Exact O(1) intrusive doubly-linked list of in-flight packets on this EV (sorted by sentNs)
        SeqEntry* inflightHead = nullptr;
        SeqEntry* inflightTail = nullptr;
    };

    struct UplinkState
    {
        uint32_t truePortId = 0;
        uint64_t qBytes = 0;
        double nomCapGbps = 100.0;
        double maxWeight = 1.0;
        double weight = 1.0;
        double rttEwmaUs = 0.0;
        double rttMinUs = 0.0;
        uint64_t lastRecoverNs = 0;
        uint64_t lastRateSendTsNs = 0;
        uint64_t lastRateTxSeq = 0;
        double wcmpDeficit = 0.0;
        uint64_t lastAckNs = 0;
        uint64_t lastAckSendTsNs = 0;
        uint64_t ecnCooldownUntilNs = 0;
        uint64_t quarantineUntilNs = 0;
        uint64_t activePauseStartNs = 0;
        bool hasActivePause = false;
        uint32_t timeoutStreak = 0;
        int32_t lastTimeoutEv = -1;
        uint64_t lastTimeoutNs = 0;
        uint32_t innerCursor = 0;
        std::vector<uint16_t> memberEvs;

        // Exact O(1) intrusive doubly-linked list of in-flight packets on this uplink (sorted by sentNs)
        SeqEntry* inflightHead = nullptr;
        SeqEntry* inflightTail = nullptr;

        // HW_O1 ACK-cached minimum fresh EV queuing excess (rttEwmaUs - rttMinUs)
        double cachedMinEvExcessUs = 1e18;
        uint64_t cachedMinEvAckNs = 0;
        uint64_t cachedMinEvQuarNs = 0;
    };

    struct SeqEntry
    {
        uint16_t ev = 0;
        int32_t uplinkIdx = -1;
        uint64_t sentNs = 0;
        uint64_t txSeq = 0;
        SeqEntry* upPrev = nullptr;
        SeqEntry* upNext = nullptr;
        SeqEntry* evPrev = nullptr;
        SeqEntry* evNext = nullptr;
    };

    // Official SPCL CircularBufferREPS slot
    struct RepsSlot
    {
        uint16_t ev = 0;
        bool isValid = false;
    };

    LbPolicy m_policy{LbPolicy::PRB_TAG};
    PrbParams m_params;
    MrcHostOnlineCache* m_hostCache{nullptr};
    OnlineCacheMode m_cacheMode{OnlineCacheMode::OFF};
    uint64_t m_initNs{0};
    double m_firstSlowDetectUs{-1.0};
    std::vector<uint32_t> m_initUplinkIds;
    std::vector<double> m_initCapacities;
    std::vector<EvState> m_evs;
    std::vector<UplinkState> m_uplinks;
    std::map<uint32_t, uint32_t> m_portToUplinkIdx;
    std::map<uint64_t, SeqEntry> m_seqToEv;

    uint32_t m_srcHost{0};
    uint32_t m_dstHost{0};
    uint32_t m_pktBytes{4000};
    uint32_t m_cwndPkts{50};
    uint64_t m_bdpBytes{174768};
    uint32_t m_oooBufCap{64};
    uint64_t m_rngState{1};
    uint32_t m_rrCursor{0};
    uint32_t m_uplinkCursor{0};
    double m_baseRttUs{0.0};
    double m_maxNomGbps{100.0};

    std::deque<uint8_t> m_recentEcn;
    uint32_t m_recentEcnSum{0};
    uint64_t m_failOpenCount{0};
    uint64_t m_totalSent{0};
    uint32_t m_unboundEvCount{0};
    SelectorAccessStats m_accessStats;
    SelectorDiagStats m_diagStats;
    std::function<int32_t(uint16_t)> m_truePortQuery;

    // DFS state
    uint16_t m_curEv{0};
    uint32_t m_dfsSwitchesInRtt{0};
    uint64_t m_dfsRttEpochStartNs{0};

    // Official CircularBufferREPS state (exact port of buffer_reps.cpp)
    std::vector<RepsSlot> m_repsBuf;
    uint32_t m_repsHead{0};
    uint32_t m_repsCount{0};
    uint32_t m_repsFresh{0};
    uint32_t m_repsHeadFrozen{0};
    uint64_t m_repsExploreCounter{16};
    bool m_repsFrozen{false};
    uint64_t m_repsExitFreezeNs{0};

    // Rondo ARCC & active-probing state
    uint64_t m_rondoLastUpdateNs{0};
    uint64_t m_rondoLastProbeEpochNs{0};
    uint32_t m_rondoProbeCursor{0};
    bool m_rondoInitialized{false};

    // LAPS (IEEE ToN June 2026) active-probing trigger & pre-initialized baseVal table
    int32_t m_pendingLapsProbeEv{-1};
    std::vector<double> m_initLapsBaseValUs;
    double m_lapsProbeSerialCompUs{0.0};

    // PRIME state
    std::vector<uint16_t> m_primePerm;
    uint32_t m_primeIdx{0};
    uint64_t m_primeSentBytes{0};
};

} // namespace ns3

#endif // MRC_LB_SELECTOR_H
