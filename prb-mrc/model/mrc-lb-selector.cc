#include "mrc-lb-selector.h"
#include "mrc-header.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace ns3
{

static inline uint64_t
UsToNs(double us)
{
    return (us <= 0.0) ? 0ULL : static_cast<uint64_t>(us * 1000.0);
}

static inline double
NsToUs(uint64_t ns)
{
    return static_cast<double>(ns) * 1e-3;
}

static inline bool
IsNewerObs(uint64_t tsA, uint64_t seqA, uint64_t tsB, uint64_t seqB)
{
    return (tsA > tsB) || (tsA == tsB && seqA > seqB);
}

static inline bool
IsNewerOrEqObs(uint64_t tsA, uint64_t seqA, uint64_t tsB, uint64_t seqB)
{
    return (tsA > tsB) || (tsA == tsB && seqA >= seqB);
}

OnlineCacheMode
ParseOnlineCacheMode(const std::string& name)
{
    if (name == "off" || name == "none" || name == "0") return OnlineCacheMode::OFF;
    if (name == "qp" || name == "persistent_qp" || name == "1") return OnlineCacheMode::PERSISTENT_QP;
    if (name == "nic" || name == "nic_shared" || name == "2") return OnlineCacheMode::NIC_SHARED;
    throw std::invalid_argument("Unknown onlineCacheMode: " + name + " (expected off|qp|nic)");
}

PrbFastPathMode
ParseFastPathMode(const std::string& name)
{
    if (name == "legacy" || name == "legacy_scan" || name == "0") return PrbFastPathMode::LEGACY_SCAN;
    if (name == "exact_o1" || name == "exact" || name == "1") return PrbFastPathMode::EXACT_O1;
    if (name == "hw_o1" || name == "hw" || name == "2") return PrbFastPathMode::HW_O1;
    throw std::invalid_argument("Unknown prbFastPathMode: " + name + " (expected legacy|exact_o1|hw_o1)");
}

std::string
FastPathModeName(PrbFastPathMode mode)
{
    switch (mode)
    {
    case PrbFastPathMode::LEGACY_SCAN: return "legacy";
    case PrbFastPathMode::EXACT_O1: return "exact_o1";
    case PrbFastPathMode::HW_O1: return "hw_o1";
    }
    return "unknown";
}

LbPolicy
MrcLbSelector::ParsePolicy(const std::string& name)
{
    if (name == "prb_tag") return LbPolicy::PRB_TAG;
    if (name == "prb_tag_preloaded") return LbPolicy::PRB_TAG_PRELOADED;
    if (name == "prb_tag_static") return LbPolicy::PRB_TAG_STATIC;
    if (name == "prb_tag_nocap") return LbPolicy::PRB_TAG_NOCAP;
    if (name == "prb_tag_online" || name == "prb_tag_id_only") return LbPolicy::PRB_TAG_ONLINE;
    if (name == "prb_ev_only" || name == "ev_only") return LbPolicy::PRB_EV_ONLY;
    if (name == "wcmp_phys") return LbPolicy::WCMP_PHYS;
    if (name == "conga_tag") return LbPolicy::CONGA_TAG;
    if (name == "letflow") return LbPolicy::LETFLOW;
    if (name == "conweave") return LbPolicy::CONWEAVE;
    if (name == "dfs_int") return LbPolicy::DFS_INT;
    if (name == "reps_official") return LbPolicy::REPS_OFFICIAL;
    if (name == "rondo") return LbPolicy::RONDO;
    if (name == "prime") return LbPolicy::PRIME;
    if (name == "laps_joint") return LbPolicy::LAPS_JOINT;
    if (name == "rr_fixed") return LbPolicy::RR_FIXED;
    throw std::invalid_argument("Unknown NS-3 LB policy: " + name);
}

std::string
MrcLbSelector::PolicyName(LbPolicy policy)
{
    switch (policy)
    {
    case LbPolicy::PRB_TAG: return "prb_tag";
    case LbPolicy::PRB_TAG_PRELOADED: return "prb_tag_preloaded";
    case LbPolicy::PRB_TAG_STATIC: return "prb_tag_static";
    case LbPolicy::PRB_TAG_NOCAP: return "prb_tag_nocap";
    case LbPolicy::PRB_TAG_ONLINE: return "prb_tag_online";
    case LbPolicy::PRB_EV_ONLY: return "prb_ev_only";
    case LbPolicy::WCMP_PHYS: return "wcmp_phys";
    case LbPolicy::CONGA_TAG: return "conga_tag";
    case LbPolicy::LETFLOW: return "letflow";
    case LbPolicy::CONWEAVE: return "conweave";
    case LbPolicy::DFS_INT: return "dfs_int";
    case LbPolicy::REPS_OFFICIAL: return "reps_official";
    case LbPolicy::RONDO: return "rondo";
    case LbPolicy::PRIME: return "prime";
    case LbPolicy::LAPS_JOINT: return "laps_joint";
    case LbPolicy::RR_FIXED: return "rr_fixed";
    }
    return "unknown";
}

bool
MrcLbSelector::IsSwitchSidePolicy(LbPolicy policy)
{
    return policy == LbPolicy::LETFLOW || policy == LbPolicy::CONGA_TAG ||
           policy == LbPolicy::CONWEAVE;
}

bool
MrcLbSelector::IsOnlineBindingPolicy(LbPolicy policy)
{
    return policy == LbPolicy::PRB_TAG || policy == LbPolicy::PRB_TAG_ONLINE;
}

bool
MrcLbSelector::UsesEchoedRateCode(LbPolicy policy)
{
    return policy == LbPolicy::PRB_TAG;
}

bool
MrcLbSelector::IsPrbFamily(LbPolicy policy)
{
    return policy == LbPolicy::PRB_TAG || policy == LbPolicy::PRB_TAG_PRELOADED ||
           policy == LbPolicy::PRB_TAG_STATIC || policy == LbPolicy::PRB_TAG_NOCAP ||
           policy == LbPolicy::PRB_TAG_ONLINE || policy == LbPolicy::PRB_EV_ONLY;
}

double
MrcLbSelector::GetUplinkMaxWeight(uint32_t portId) const
{
    auto it = m_portToUplinkIdx.find(portId);
    if (it == m_portToUplinkIdx.end() || it->second >= m_uplinks.size()) return -1.0;
    return m_uplinks[it->second].maxWeight;
}

double
MrcLbSelector::GetUplinkWeight(uint32_t portId) const
{
    auto it = m_portToUplinkIdx.find(portId);
    if (it == m_portToUplinkIdx.end() || it->second >= m_uplinks.size()) return -1.0;
    return m_uplinks[it->second].weight;
}

int32_t
MrcLbSelector::GetEvBoundPortId(uint16_t ev) const
{
    if (ev >= m_evs.size()) return -1;
    int32_t uidx = m_evs[ev].uplinkIdx;
    if (uidx < 0 || static_cast<size_t>(uidx) >= m_uplinks.size()) return -1;
    return static_cast<int32_t>(m_uplinks[uidx].truePortId);
}

uint64_t
MrcLbSelector::GetUplinkInflightBytes(uint32_t portId) const
{
    auto it = m_portToUplinkIdx.find(portId);
    if (it == m_portToUplinkIdx.end() || it->second >= m_uplinks.size()) return 0;
    return m_uplinks[it->second].qBytes;
}

void
MrcLbSelector::CloseUplinkPauseInterval(UplinkState& u, uint64_t closeNs)
{
    if (!u.hasActivePause) return;
    uint64_t effEnd = std::min(closeNs, u.quarantineUntilNs);
    if (effEnd > u.activePauseStartNs)
    {
        m_diagStats.portPauses.push_back(PortPauseInterval{u.truePortId, u.activePauseStartNs, effEnd});
    }
    u.hasActivePause = false;
    u.activePauseStartNs = 0;
}

void
MrcLbSelector::FinalizeDiagnostics(uint64_t endNs)
{
    for (auto& u : m_uplinks)
    {
        CloseUplinkPauseInterval(u, endNs);
    }
    m_diagStats.unboundRemaining = m_unboundEvCount;
}

void
MrcLbSelector::Configure(LbPolicy policy, const PrbParams& params)
{
    m_policy = policy;
    m_params = params;
}

void
MrcLbSelector::SetRouteProperties(const std::vector<uint32_t>& uplinkIds,
                                  const std::vector<double>& localUplinkGbps)
{
    m_initUplinkIds = uplinkIds;
    m_initCapacities = localUplinkGbps;
}

void
MrcLbSelector::SetLapsBaseDelays(const std::vector<double>& baseValUs, double probeSerialCompUs)
{
    m_initLapsBaseValUs = baseValUs;
    m_lapsProbeSerialCompUs = std::max(0.0, probeSerialCompUs);
}

double
MrcLbSelector::RandUnit()
{
    uint64_t x = m_rngState;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    m_rngState = x;
    uint64_t val = x * 2685821657736338717ULL;
    return static_cast<double>(val >> 11) * (1.0 / 9007199254740992.0);
}

uint32_t
MrcLbSelector::RandInt(uint32_t bound)
{
    if (bound <= 1) return 0;
    uint32_t v = static_cast<uint32_t>(RandUnit() * static_cast<double>(bound));
    return v >= bound ? (bound - 1) : v;
}

void
MrcLbSelector::Initialize(uint32_t pathCount,
                          uint32_t srcHost,
                          uint32_t dstHost,
                          uint32_t pktBytes,
                          uint32_t cwndPkts,
                          uint64_t bdpBytes,
                          uint64_t seed,
                          uint32_t oooBufCap,
                          uint64_t nowNs,
                          double nicLinkGbps)
{
    m_evs.assign(pathCount, EvState{});
    m_uplinks.clear();
    m_portToUplinkIdx.clear();
    m_seqToEv.clear();
    m_recentEcn.clear();
    m_recentEcnSum = 0;

    m_srcHost = srcHost;
    m_dstHost = dstHost;
    m_pktBytes = pktBytes;
    m_cwndPkts = std::max<uint32_t>(cwndPkts, 1);
    m_bdpBytes = bdpBytes > 0 ? bdpBytes : 174768;
    m_oooBufCap = oooBufCap;
    m_rngState = seed ^ (static_cast<uint64_t>(srcHost) << 32) ^ static_cast<uint64_t>(dstHost) ^
                 0x9e3779b97f4a7c15ULL;
    if (m_rngState == 0) m_rngState = 1;
    m_rrCursor = (srcHost * 31 + dstHost) % pathCount;
    m_uplinkCursor = 0;
    m_baseRttUs = 0.0;
    m_failOpenCount = 0;
    m_totalSent = 0;
    m_unboundEvCount = pathCount;
    m_accessStats = SelectorAccessStats{};
    m_diagStats = SelectorDiagStats{};
    m_initNs = nowNs;
    m_firstSlowDetectUs = -1.0;

    // Sender NIC always knows its own local line rate (100/400/800 Gbps), without any network prior.
    m_maxNomGbps = (nicLinkGbps > 0.0) ? nicLinkGbps : 100.0;
    if (m_policy != LbPolicy::PRB_EV_ONLY)
    {
        for (double c : m_initCapacities)
        {
            if (c > m_maxNomGbps) m_maxNomGbps = c;
        }
    }

    bool preloadUplinks = (m_policy == LbPolicy::PRB_TAG_PRELOADED || m_policy == LbPolicy::PRB_TAG_NOCAP ||
                           m_policy == LbPolicy::PRB_TAG_STATIC || m_policy == LbPolicy::WCMP_PHYS);
    bool initNomCap = (m_policy == LbPolicy::PRB_TAG_PRELOADED || m_policy == LbPolicy::PRB_TAG_STATIC ||
                       m_policy == LbPolicy::WCMP_PHYS);

    if (preloadUplinks)
    {
        for (uint32_t ev = 0; ev < pathCount; ++ev)
        {
            uint32_t pid = (ev < m_initUplinkIds.size()) ? m_initUplinkIds[ev] : ev;
            auto it = m_portToUplinkIdx.find(pid);
            uint32_t idx = 0;
            if (it == m_portToUplinkIdx.end())
            {
                idx = static_cast<uint32_t>(m_uplinks.size());
                m_portToUplinkIdx[pid] = idx;
                UplinkState us;
                us.truePortId = pid;
                us.nomCapGbps = (ev < m_initCapacities.size() && m_initCapacities[ev] > 0.0)
                                    ? m_initCapacities[ev]
                                    : m_maxNomGbps;
                us.maxWeight = initNomCap ? std::max(0.05, us.nomCapGbps / m_maxNomGbps) : 1.0;
                us.weight = us.maxWeight;
                us.lastRecoverNs = nowNs;
                us.innerCursor = (srcHost + dstHost + idx) % pathCount;
                m_uplinks.push_back(us);
                if (us.maxWeight < 0.75 && m_firstSlowDetectUs < 0.0)
                {
                    m_firstSlowDetectUs = 0.0;
                }
            }
            else
            {
                idx = it->second;
            }
            m_evs[ev].uplinkIdx = static_cast<int32_t>(idx);
            m_evs[ev].lastRecoverNs = nowNs;
            m_uplinks[idx].memberEvs.push_back(static_cast<uint16_t>(ev));
            if (m_unboundEvCount > 0) m_unboundEvCount--;
        }
        if (!m_uplinks.empty())
        {
            m_uplinkCursor = (srcHost * 17 + dstHost) % static_cast<uint32_t>(m_uplinks.size());
        }
    }
    else if (IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr && m_cacheMode != OnlineCacheMode::OFF)
    {
        // Zero-prior online cache hydration: ONLY restores EV->portId and port rate/health
        // previously observed via echoed 1-byte tags on earlier flows/steps (empty at job t=0!).
        auto itDst = m_hostCache->evToPortByDst.find(static_cast<uint16_t>(dstHost));
        if (itDst != m_hostCache->evToPortByDst.end())
        {
            bool useRate = UsesEchoedRateCode(m_policy);
            const auto itRateMap = m_hostCache->portRateByDst.find(static_cast<uint16_t>(dstHost));
            for (const auto& kv : itDst->second)
            {
                uint16_t ev = kv.first;
                uint32_t pid = kv.second;
                if (ev >= pathCount) continue;
                auto it = m_portToUplinkIdx.find(pid);
                uint32_t idx = 0;
                if (it == m_portToUplinkIdx.end())
                {
                    idx = static_cast<uint32_t>(m_uplinks.size());
                    m_portToUplinkIdx[pid] = idx;
                    UplinkState us;
                    us.truePortId = pid;
                    double initRatio = 1.0;
                    uint64_t rateTs = 0;
                    uint64_t rateSeq = 0;
                    if (useRate && itRateMap != m_hostCache->portRateByDst.end())
                    {
                        auto rIt = itRateMap->second.find(pid);
                        if (rIt != itRateMap->second.end())
                        {
                            initRatio = std::max(0.05, rIt->second.ratio);
                            rateTs = rIt->second.lastSendTsNs;
                            rateSeq = rIt->second.lastTxSeq;
                        }
                    }
                    if (m_cacheMode == OnlineCacheMode::NIC_SHARED)
                    {
                        auto sIt = m_hostCache->sharedSrcUplinks.find(pid);
                        if (sIt != m_hostCache->sharedSrcUplinks.end())
                        {
                            if (useRate && sIt->second.hasRate &&
                                IsNewerOrEqObs(sIt->second.lastSendTsNs, sIt->second.lastTxSeq, rateTs, rateSeq))
                            {
                                initRatio = std::max(0.05, sIt->second.ratio);
                                rateTs = sIt->second.lastSendTsNs;
                                rateSeq = sIt->second.lastTxSeq;
                            }
                            if (sIt->second.quarantineUntilNs > nowNs)
                            {
                                us.quarantineUntilNs = sIt->second.quarantineUntilNs;
                            }
                        }
                    }
                    us.nomCapGbps = m_maxNomGbps * initRatio;
                    us.maxWeight = useRate ? initRatio : 1.0;
                    us.weight = us.maxWeight;
                    us.lastRecoverNs = nowNs;
                    us.lastRateSendTsNs = rateTs;
                    us.lastRateTxSeq = rateSeq;
                    us.innerCursor = (srcHost + dstHost + idx) % pathCount;
                    m_uplinks.push_back(us);
                    if (us.maxWeight < 0.75 && m_firstSlowDetectUs < 0.0)
                    {
                        m_firstSlowDetectUs = 0.0;
                    }
                }
                else
                {
                    idx = it->second;
                }
                if (m_evs[ev].uplinkIdx < 0 && m_unboundEvCount > 0) m_unboundEvCount--;
                m_evs[ev].uplinkIdx = static_cast<int32_t>(idx);
                m_evs[ev].lastRecoverNs = nowNs;
                m_uplinks[idx].memberEvs.push_back(ev);
            }
            if (!m_uplinks.empty())
            {
                m_uplinkCursor = (srcHost * 17 + dstHost) % static_cast<uint32_t>(m_uplinks.size());
            }
        }
    }
    if (m_unboundEvCount == 0)
    {
        m_diagStats.allBoundUs = 0.0;
    }

    m_curEv = static_cast<uint16_t>(m_rrCursor);
    m_dfsSwitchesInRtt = 0;
    m_dfsRttEpochStartNs = nowNs;

    // Official SPCL CircularBufferREPS (size = 8, explore = max(16, BDP_pkts))
    m_repsBuf.assign(8, RepsSlot{});
    m_repsHead = 0;
    m_repsCount = 0;
    m_repsFresh = 0;
    m_repsHeadFrozen = 0;
    uint64_t bdpPkts = (m_bdpBytes + m_pktBytes - 1) / m_pktBytes;
    m_repsExploreCounter = std::max<uint64_t>(16, bdpPkts);
    m_repsFrozen = false;
    m_repsExitFreezeNs = 0;

    // Rondo ARCC & active-probing state + LAPS pre-initialized PIT[pid].baseVal
    double initW = std::max(1.0, static_cast<double>(m_cwndPkts) / static_cast<double>(pathCount));
    for (uint32_t i = 0; i < m_evs.size(); ++i)
    {
        auto& e = m_evs[i];
        e.rondoW = initW;
        e.rondoQMargin = 0.5;
        e.rondoProbeMinRttUs = 0.0;
        e.rondoStableMinRttUs = 0.0;
        e.rondoCleanStableCnt = 0;
        e.rondoLastProbeNs = 0;
        e.fwdMinUs = 0.0;
        e.lapsBaseValUs = (i < m_initLapsBaseValUs.size() && m_initLapsBaseValUs[i] > 0.0)
                              ? m_initLapsBaseValUs[i]
                              : 0.0;
        e.lapsRealValUs = 0.0;
        e.lapsLastUpdateNs = 0;
    }
    m_rondoLastUpdateNs = nowNs;
    m_rondoLastProbeEpochNs = nowNs;
    m_rondoProbeCursor = (srcHost * 13 + dstHost) % pathCount;
    m_rondoInitialized = false;
    m_pendingLapsProbeEv = -1;

    // PRIME permutation
    m_primePerm.resize(pathCount);
    std::iota(m_primePerm.begin(), m_primePerm.end(), 0);
    for (uint32_t i = pathCount; i > 1; --i)
    {
        std::swap(m_primePerm[i - 1], m_primePerm[RandInt(i)]);
    }
    m_primeIdx = 0;
    m_primeSentBytes = 0;
}

uint64_t
MrcLbSelector::GetInflightBytes() const
{
    uint64_t sum = 0;
    for (const auto& e : m_evs) sum += e.qBytes;
    return sum;
}

uint64_t
MrcLbSelector::ConservationErrorBytes() const
{
    uint64_t evSum = 0;
    for (const auto& e : m_evs) evSum += e.qBytes;
    uint64_t expected = static_cast<uint64_t>(m_seqToEv.size()) * m_pktBytes;
    uint64_t err1 = (evSum > expected) ? (evSum - expected) : (expected - evSum);
    if (!m_uplinks.empty())
    {
        uint64_t boundExpected = 0;
        for (const auto& kv : m_seqToEv)
        {
            if (kv.second.uplinkIdx >= 0) boundExpected += m_pktBytes;
        }
        uint64_t upSum = 0;
        for (const auto& u : m_uplinks) upSum += u.qBytes;
        uint64_t err2 = (upSum > boundExpected) ? (upSum - boundExpected) : (boundExpected - upSum);
        return std::max(err1, err2);
    }
    return err1;
}

void
MrcLbSelector::AuditConservation() const
{
    if (ConservationErrorBytes() != 0)
    {
        throw std::logic_error("MrcLbSelector exact byte conservation violation");
    }
}

void
MrcLbSelector::LinkSeqIntoEv(SeqEntry* node, uint16_t ev)
{
    if (!node || ev >= m_evs.size()) return;
    EvState& st = m_evs[ev];
    node->evPrev = nullptr;
    node->evNext = nullptr;
    if (!st.inflightTail)
    {
        st.inflightHead = node;
        st.inflightTail = node;
        return;
    }
    // Fast O(1) path in monotonic simulation time: append at tail
    if (st.inflightTail->sentNs <= node->sentNs)
    {
        node->evPrev = st.inflightTail;
        st.inflightTail->evNext = node;
        st.inflightTail = node;
        return;
    }
    // Rare non-monotone synthetic timestamp fallback: keep head == exact min(sentNs)
    SeqEntry* cur = st.inflightTail;
    while (cur && cur->sentNs > node->sentNs)
    {
        cur = cur->evPrev;
    }
    if (!cur)
    {
        node->evNext = st.inflightHead;
        st.inflightHead->evPrev = node;
        st.inflightHead = node;
    }
    else
    {
        node->evPrev = cur;
        node->evNext = cur->evNext;
        if (cur->evNext) cur->evNext->evPrev = node;
        cur->evNext = node;
    }
}

void
MrcLbSelector::UnlinkSeqFromEv(SeqEntry* node)
{
    if (!node || node->ev >= m_evs.size()) return;
    EvState& st = m_evs[node->ev];
    if (node->evPrev)
    {
        node->evPrev->evNext = node->evNext;
    }
    else if (st.inflightHead == node)
    {
        st.inflightHead = node->evNext;
    }
    if (node->evNext)
    {
        node->evNext->evPrev = node->evPrev;
    }
    else if (st.inflightTail == node)
    {
        st.inflightTail = node->evPrev;
    }
    node->evPrev = nullptr;
    node->evNext = nullptr;
}

void
MrcLbSelector::LinkSeqIntoUplink(SeqEntry* node, int32_t upIdx)
{
    if (!node || upIdx < 0 || static_cast<size_t>(upIdx) >= m_uplinks.size()) return;
    UplinkState& u = m_uplinks[upIdx];
    node->upPrev = nullptr;
    node->upNext = nullptr;
    if (!u.inflightTail)
    {
        u.inflightHead = node;
        u.inflightTail = node;
        return;
    }
    if (u.inflightTail->sentNs <= node->sentNs)
    {
        node->upPrev = u.inflightTail;
        u.inflightTail->upNext = node;
        u.inflightTail = node;
        return;
    }
    SeqEntry* cur = u.inflightTail;
    while (cur && cur->sentNs > node->sentNs)
    {
        cur = cur->upPrev;
    }
    if (!cur)
    {
        node->upNext = u.inflightHead;
        u.inflightHead->upPrev = node;
        u.inflightHead = node;
    }
    else
    {
        node->upPrev = cur;
        node->upNext = cur->upNext;
        if (cur->upNext) cur->upNext->upPrev = node;
        cur->upNext = node;
    }
}

void
MrcLbSelector::UnlinkSeqFromUplink(SeqEntry* node)
{
    if (!node || node->uplinkIdx < 0 || static_cast<size_t>(node->uplinkIdx) >= m_uplinks.size()) return;
    UplinkState& u = m_uplinks[node->uplinkIdx];
    if (node->upPrev)
    {
        node->upPrev->upNext = node->upNext;
    }
    else if (u.inflightHead == node)
    {
        u.inflightHead = node->upNext;
    }
    if (node->upNext)
    {
        node->upNext->upPrev = node->upPrev;
    }
    else if (u.inflightTail == node)
    {
        u.inflightTail = node->upPrev;
    }
    node->upPrev = nullptr;
    node->upNext = nullptr;
}

void
MrcLbSelector::RefreshUplinkCachedMinEv(UplinkState& u, uint64_t nowNs, double ref)
{
    uint64_t evFreshWinNs = UsToNs(2.0 * ref);
    double bestEx = 1e18;
    uint64_t bestAckNs = 0;
    uint64_t bestQuarNs = 0;
    for (uint16_t mEv : u.memberEvs)
    {
        const EvState& ms = m_evs[mEv];
        if (ms.ackCount > 0 && nowNs >= ms.quarantineUntilNs && ms.rttEwmaUs > 0.0 &&
            nowNs >= ms.lastAckNs && (nowNs - ms.lastAckNs) <= evFreshWinNs)
        {
            double ex = (ms.rttMinUs > 0.0 && ms.rttEwmaUs > ms.rttMinUs) ? (ms.rttEwmaUs - ms.rttMinUs) : 0.0;
            if (ex < bestEx)
            {
                bestEx = ex;
                bestAckNs = ms.lastAckNs;
                bestQuarNs = ms.quarantineUntilNs;
            }
        }
    }
    u.cachedMinEvExcessUs = bestEx;
    u.cachedMinEvAckNs = bestAckNs;
    u.cachedMinEvQuarNs = bestQuarNs;
}

bool
MrcLbSelector::VerifyO1OldestParity() const
{
    const uint32_t m = static_cast<uint32_t>(m_uplinks.size());
    const uint32_t n = static_cast<uint32_t>(m_evs.size());
    std::vector<uint64_t> scanUp(m, 0);
    std::vector<uint64_t> scanEv(n, 0);
    for (const auto& kv : m_seqToEv)
    {
        int32_t up = kv.second.uplinkIdx;
        uint16_t kev = kv.second.ev;
        if (up >= 0 && static_cast<uint32_t>(up) < m)
        {
            if (scanUp[up] == 0 || kv.second.sentNs < scanUp[up]) scanUp[up] = kv.second.sentNs;
        }
        if (kev < n)
        {
            if (scanEv[kev] == 0 || kv.second.sentNs < scanEv[kev]) scanEv[kev] = kv.second.sentNs;
        }
    }
    for (uint32_t i = 0; i < m; ++i)
    {
        uint64_t o1 = m_uplinks[i].inflightHead ? m_uplinks[i].inflightHead->sentNs : 0ULL;
        if (o1 != scanUp[i]) return false;
    }
    for (uint32_t i = 0; i < n; ++i)
    {
        uint64_t o1 = m_evs[i].inflightHead ? m_evs[i].inflightHead->sentNs : 0ULL;
        if (o1 != scanEv[i]) return false;
    }
    return true;
}

void
MrcLbSelector::OnPacketSent(uint64_t seqno, uint16_t ev, uint64_t nowNs, bool retransmit, uint64_t pktTxSeq)
{
    (void)retransmit;
    if (ev >= m_evs.size()) return;
    m_totalSent++;
    m_primeSentBytes += m_pktBytes;
    if (m_evs[ev].hasSent && m_evs[ev].lastSentNs == nowNs)
    {
        m_diagStats.sameTsSameEvSends++;
    }
    m_evs[ev].lastSentNs = nowNs;
    m_evs[ev].hasSent = true;

    int32_t newUp = m_evs[ev].uplinkIdx;
    auto it = m_seqToEv.find(seqno);
    SeqEntry* entry = nullptr;
    if (it != m_seqToEv.end())
    {
        entry = &it->second;
        uint16_t oldEv = entry->ev;
        int32_t oldUp = entry->uplinkIdx;
        UnlinkSeqFromEv(entry);
        UnlinkSeqFromUplink(entry);
        if (oldEv < m_evs.size())
            m_evs[oldEv].qBytes -= std::min(m_evs[oldEv].qBytes, static_cast<uint64_t>(m_pktBytes));
        if (oldUp >= 0 && static_cast<size_t>(oldUp) < m_uplinks.size())
            m_uplinks[oldUp].qBytes -= std::min(m_uplinks[oldUp].qBytes, static_cast<uint64_t>(m_pktBytes));
        entry->ev = ev;
        entry->uplinkIdx = newUp;
        entry->sentNs = nowNs;
        entry->txSeq = pktTxSeq;
    }
    else
    {
        auto res = m_seqToEv.emplace(seqno, SeqEntry{ev, newUp, nowNs, pktTxSeq, nullptr, nullptr, nullptr, nullptr});
        entry = &res.first->second;
    }
    LinkSeqIntoEv(entry, ev);
    LinkSeqIntoUplink(entry, newUp);
    m_evs[ev].qBytes += m_pktBytes;
    if (newUp >= 0 && static_cast<size_t>(newUp) < m_uplinks.size())
    {
        m_uplinks[newUp].qBytes += m_pktBytes;
        if (IsOnlineBindingPolicy(m_policy))
        {
            m_diagStats.boundPktsSent++;
            if (m_truePortQuery)
            {
                int32_t gtPort = m_truePortQuery(ev);
                if (gtPort >= 0 && static_cast<uint32_t>(gtPort) != m_uplinks[newUp].truePortId)
                {
                    m_diagStats.gtSendMisattrPkts++;
                }
            }
        }
    }
    AuditConservation();
}

void
MrcLbSelector::ReleaseSeq(uint64_t seqno, bool creditLiveness, uint64_t nowNs)
{
    auto it = m_seqToEv.find(seqno);
    if (it == m_seqToEv.end()) return;
    SeqEntry* entry = &it->second;
    uint16_t ev = entry->ev;
    int32_t up = entry->uplinkIdx;
    uint64_t pktSentNs = entry->sentNs;
    UnlinkSeqFromEv(entry);
    UnlinkSeqFromUplink(entry);
    if (ev < m_evs.size())
    {
        m_evs[ev].qBytes -= std::min(m_evs[ev].qBytes, static_cast<uint64_t>(m_pktBytes));
        if (creditLiveness && nowNs > 0)
        {
            // Under threshold-triggered coalesced SACK, releasing a packet via cumAck or SACK bitmap
            // proves delivery on entry->ev / entry->uplinkIdx with send timestamp pktSentNs,
            // preserving co-uplink liveness without extra wire tags (keeps unbound EV exploration intact).
            if (m_evs[ev].uplinkIdx >= 0)
            {
                m_evs[ev].lastAckNs = std::max(m_evs[ev].lastAckNs, nowNs);
                m_evs[ev].lastAckSendTsNs = std::max(m_evs[ev].lastAckSendTsNs, pktSentNs);
                if (m_evs[ev].timeoutStreak > 0)
                {
                    m_evs[ev].timeoutStreak = 0;
                    m_evs[ev].quarantineUntilNs = 0;
                }
            }
        }
    }
    if (up >= 0 && static_cast<size_t>(up) < m_uplinks.size())
    {
        UplinkState& u = m_uplinks[up];
        u.qBytes -= std::min(u.qBytes, static_cast<uint64_t>(m_pktBytes));
        if (creditLiveness && nowNs > 0)
        {
            u.lastAckNs = std::max(u.lastAckNs, nowNs);
            u.lastAckSendTsNs = std::max(u.lastAckSendTsNs, pktSentNs);
            if (u.timeoutStreak > 0)
            {
                CloseUplinkPauseInterval(u, nowNs);
                u.timeoutStreak = 0;
                u.quarantineUntilNs = 0;
                u.weight = std::min(u.maxWeight, std::max(u.weight, 0.25 * u.maxWeight));
            }
        }
    }
    m_seqToEv.erase(it);
}

void
MrcLbSelector::ReleaseCumulative(uint64_t cumAck, bool creditLiveness, uint64_t nowNs)
{
    while (!m_seqToEv.empty() && m_seqToEv.begin()->first <= cumAck)
    {
        ReleaseSeq(m_seqToEv.begin()->first, creditLiveness, nowNs);
    }
}

double
MrcLbSelector::PrbRefRttUs(uint64_t nowNs) const
{
    double best = 1e18;
    double initRtt = (m_baseRttUs > 0.0)
                         ? m_baseRttUs
                         : std::max(1.0, static_cast<double>(m_bdpBytes) / (m_maxNomGbps * 125.0));
    uint64_t freshNs = UsToNs(std::max(4.0 * initRtt, 1.0));
    for (const auto& u : m_uplinks)
    {
        if (u.rttEwmaUs > 0.0 && u.lastAckNs > 0 && nowNs >= u.lastAckNs &&
            (nowNs - u.lastAckNs) <= freshNs && nowNs >= u.quarantineUntilNs)
        {
            best = std::min(best, u.rttEwmaUs);
        }
    }
    if (best >= 1e17)
    {
        for (const auto& u : m_uplinks)
            if (u.rttEwmaUs > 0.0) best = std::min(best, u.rttEwmaUs);
    }
    if (best >= 1e17)
    {
        for (const auto& e : m_evs)
            if (e.rttEwmaUs > 0.0) best = std::min(best, e.rttEwmaUs);
    }
    return (best < 1e17) ? best : initRtt;
}

double
MrcLbSelector::PrbGlobalMinRttUs() const
{
    double best = 1e18;
    for (const auto& u : m_uplinks)
    {
        if (u.rttMinUs > 0.0) best = std::min(best, u.rttMinUs);
    }
    if (best < 1e17) return best;
    return (m_baseRttUs > 0.0)
               ? m_baseRttUs
               : std::max(1.0, static_cast<double>(m_bdpBytes) / (m_maxNomGbps * 125.0));
}

double
MrcLbSelector::PrbEvOnlyRefRttUs(uint64_t nowNs) const
{
    double best = 1e18;
    double initRtt = (m_baseRttUs > 0.0)
                         ? m_baseRttUs
                         : std::max(1.0, static_cast<double>(m_bdpBytes) / (m_maxNomGbps * 125.0));
    uint64_t freshNs = UsToNs(std::max(4.0 * initRtt, 1.0));
    for (const auto& e : m_evs)
    {
        if (e.rttEwmaUs > 0.0 && e.lastAckNs > 0 && nowNs >= e.lastAckNs &&
            (nowNs - e.lastAckNs) <= freshNs && nowNs >= e.quarantineUntilNs)
        {
            best = std::min(best, e.rttEwmaUs);
        }
    }
    if (best >= 1e17)
    {
        for (const auto& e : m_evs)
            if (e.rttEwmaUs > 0.0) best = std::min(best, e.rttEwmaUs);
    }
    return (best < 1e17) ? best : initRtt;
}

double
MrcLbSelector::PrbEvOnlyGlobalMinRttUs() const
{
    double best = 1e18;
    for (const auto& e : m_evs)
    {
        if (e.rttMinUs > 0.0) best = std::min(best, e.rttMinUs);
    }
    if (best < 1e17) return best;
    return (m_baseRttUs > 0.0)
               ? m_baseRttUs
               : std::max(1.0, static_cast<double>(m_bdpBytes) / (m_maxNomGbps * 125.0));
}

double
MrcLbSelector::PrbGlobalEcnFrac() const
{
    return m_recentEcn.empty() ? 0.0 : (static_cast<double>(m_recentEcnSum) / static_cast<double>(m_recentEcn.size()));
}

void
MrcLbSelector::BindOrUpdateFromTag(uint16_t ev,
                                   uint8_t echoedUplinkTag,
                                   uint64_t pktSendTsNs,
                                   uint64_t nowNs,
                                   uint64_t pktTxSeq)
{
    if (ev >= m_evs.size()) return;
    uint32_t portId = MrcHeader::UnpackPortId(echoedUplinkTag);
    double decodedRatio = std::max(0.05, MrcHeader::DecodeRateCode(MrcHeader::UnpackRateCode(echoedUplinkTag)));
    bool useRate = UsesEchoedRateCode(m_policy);

    auto getOrCreateUplink = [&](uint32_t pid) -> uint32_t {
        auto it = m_portToUplinkIdx.find(pid);
        if (it != m_portToUplinkIdx.end()) return it->second;
        uint32_t idx = static_cast<uint32_t>(m_uplinks.size());
        m_portToUplinkIdx[pid] = idx;
        UplinkState us;
        us.truePortId = pid;
        us.nomCapGbps = useRate ? (m_maxNomGbps * decodedRatio) : m_maxNomGbps;
        us.maxWeight = useRate ? decodedRatio : 1.0;
        us.weight = us.maxWeight;
        us.lastRecoverNs = nowNs;
        us.lastRateSendTsNs = pktSendTsNs;
        us.lastRateTxSeq = pktTxSeq;
        us.innerCursor = (m_srcHost + m_dstHost + idx) % std::max<size_t>(1, m_evs.size());
        m_uplinks.push_back(us);
        return idx;
    };

    uint64_t prevMaxSeen = m_evs[ev].maxSeenSendTsNs;
    uint64_t prevMaxSeq = m_evs[ev].maxSeenTxSeq;
    if (IsNewerObs(pktSendTsNs, pktTxSeq, m_evs[ev].maxSeenSendTsNs, m_evs[ev].maxSeenTxSeq))
    {
        m_evs[ev].maxSeenSendTsNs = pktSendTsNs;
        m_evs[ev].maxSeenTxSeq = pktTxSeq;
    }

    if (IsOnlineBindingPolicy(m_policy) && m_evs[ev].uplinkIdx < 0)
    {
        uint32_t idx = getOrCreateUplink(portId);
        m_evs[ev].uplinkIdx = static_cast<int32_t>(idx);
        m_evs[ev].lastBindSendTsNs = pktSendTsNs;
        m_evs[ev].lastBindTxSeq = pktTxSeq;
        if (m_truePortQuery)
        {
            m_diagStats.bindHistory.emplace_back(nowNs, ev, portId);
        }
        if (m_unboundEvCount > 0)
        {
            m_unboundEvCount--;
            if (m_unboundEvCount == 0 && m_diagStats.allBoundUs < 0.0 && nowNs >= m_initNs)
            {
                m_diagStats.allBoundUs = NsToUs(nowNs - m_initNs);
            }
        }
        m_uplinks[idx].memberEvs.push_back(ev);
        // Roll over ONLY in-flight packets belonging to this EV via its O(1) intrusive list
        for (SeqEntry* node = m_evs[ev].inflightHead; node != nullptr; node = node->evNext)
        {
            if (node->uplinkIdx < 0)
            {
                node->uplinkIdx = static_cast<int32_t>(idx);
                m_uplinks[idx].qBytes += m_pktBytes;
                LinkSeqIntoUplink(node, static_cast<int32_t>(idx));
                m_accessStats.bindRolloverSteps++;
            }
        }
    }
    else if (IsOnlineBindingPolicy(m_policy) && m_evs[ev].uplinkIdx >= 0 &&
             static_cast<size_t>(m_evs[ev].uplinkIdx) < m_uplinks.size())
    {
        uint32_t oldIdx = static_cast<uint32_t>(m_evs[ev].uplinkIdx);
        uint32_t oldPortId = m_uplinks[oldIdx].truePortId;
        if (portId != oldPortId)
        {
            m_diagStats.portMismatchAcks++;
            if (pktSendTsNs == m_evs[ev].lastBindSendTsNs)
            {
                m_diagStats.sameTsPortConflicts++;
            }
            if (m_params.dynamicRebind &&
                IsNewerObs(pktSendTsNs, pktTxSeq, m_evs[ev].lastBindSendTsNs, m_evs[ev].lastBindTxSeq))
            {
                if (IsNewerObs(prevMaxSeen, prevMaxSeq, pktSendTsNs, pktTxSeq))
                {
                    m_diagStats.oooStaleRollbacks++;
                }
                if (m_truePortQuery)
                {
                    int32_t gtCur = m_truePortQuery(ev);
                    if (gtCur >= 0 && static_cast<uint32_t>(gtCur) == oldPortId &&
                        static_cast<uint32_t>(gtCur) != portId)
                    {
                        m_diagStats.gtStaleRollbacks++;
                    }
                    m_diagStats.bindHistory.emplace_back(nowNs, ev, portId);
                }
                uint32_t newIdx = getOrCreateUplink(portId);
                // Re-read oldIdx reference safely after possible push_back reallocation
                auto& oldMembers = m_uplinks[oldIdx].memberEvs;
                for (size_t mi = 0; mi < oldMembers.size(); ++mi)
                {
                    if (oldMembers[mi] == ev)
                    {
                        oldMembers[mi] = oldMembers.back();
                        oldMembers.pop_back();
                        break;
                    }
                }
                m_uplinks[newIdx].memberEvs.push_back(ev);
                m_evs[ev].uplinkIdx = static_cast<int32_t>(newIdx);
                m_evs[ev].lastBindSendTsNs = pktSendTsNs;
                m_evs[ev].lastBindTxSeq = pktTxSeq;
                m_diagStats.rebindEvents++;

                // Exact pre- vs post-remap in-flight accounting across arbitrary multi-remap chains:
                //  - Pre-remap packets ((sentNs,txSeq) <= (pktSendTsNs,pktTxSeq)) keep their stored uplink until released
                //  - Post-remap packets ((sentNs,txSeq) > (pktSendTsNs,pktTxSeq)) migrate cleanly to newIdx
                for (SeqEntry* node = m_evs[ev].inflightHead; node != nullptr; node = node->evNext)
                {
                    if (IsNewerObs(node->sentNs, node->txSeq, pktSendTsNs, pktTxSeq) && node->uplinkIdx >= 0 &&
                        node->uplinkIdx != static_cast<int32_t>(newIdx) &&
                        static_cast<size_t>(node->uplinkIdx) < m_uplinks.size())
                    {
                        uint32_t prevUp = static_cast<uint32_t>(node->uplinkIdx);
                        UnlinkSeqFromUplink(node);
                        m_uplinks[prevUp].qBytes -=
                            std::min(m_uplinks[prevUp].qBytes, static_cast<uint64_t>(m_pktBytes));
                        node->uplinkIdx = static_cast<int32_t>(newIdx);
                        m_uplinks[newIdx].qBytes += m_pktBytes;
                        LinkSeqIntoUplink(node, static_cast<int32_t>(newIdx));
                        m_diagStats.rebindMigratedPkts++;
                    }
                }
                double ref = PrbRefRttUs(nowNs);
                RefreshUplinkCachedMinEv(m_uplinks[oldIdx], nowNs, ref);
                RefreshUplinkCachedMinEv(m_uplinks[newIdx], nowNs, ref);
            }
        }
        else if (m_params.advanceObsOnMatch &&
                 IsNewerObs(pktSendTsNs, pktTxSeq, m_evs[ev].lastBindSendTsNs, m_evs[ev].lastBindTxSeq))
        {
            m_evs[ev].lastBindSendTsNs = pktSendTsNs;
            m_evs[ev].lastBindTxSeq = pktTxSeq;
        }
    }

    int32_t rateUidx = m_evs[ev].uplinkIdx;
    if (IsOnlineBindingPolicy(m_policy) && m_params.dynamicRebind)
    {
        // Always attribute echoed rate code to the actual echoed portId (never write port B's rate into port A!)
        auto pit = m_portToUplinkIdx.find(portId);
        if (pit != m_portToUplinkIdx.end())
        {
            rateUidx = static_cast<int32_t>(pit->second);
        }
    }
    if (IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr && m_cacheMode != OnlineCacheMode::OFF)
    {
        if (!m_params.dynamicRebind ||
            IsNewerOrEqObs(pktSendTsNs, pktTxSeq, m_evs[ev].lastBindSendTsNs, m_evs[ev].lastBindTxSeq))
        {
            m_hostCache->evToPortByDst[static_cast<uint16_t>(m_dstHost)][ev] = portId;
        }
    }

    if (useRate && rateUidx >= 0 && static_cast<size_t>(rateUidx) < m_uplinks.size())
    {
        UplinkState& u = m_uplinks[rateUidx];
        // Monotone (t_send, tx_seq) guard: prevents older out-of-order ACKs from
        // reverting a freshly observed runtime link-rate change.
        if (IsNewerOrEqObs(pktSendTsNs, pktTxSeq, u.lastRateSendTsNs, u.lastRateTxSeq))
        {
            u.lastRateSendTsNs = pktSendTsNs;
            u.lastRateTxSeq = pktTxSeq;
            u.nomCapGbps = m_maxNomGbps * decodedRatio;
            u.maxWeight = decodedRatio;
            if (u.weight > u.maxWeight)
            {
                u.weight = u.maxWeight;
            }
            if (u.maxWeight < 0.75 && m_firstSlowDetectUs < 0.0 && nowNs >= m_initNs)
            {
                m_firstSlowDetectUs = NsToUs(nowNs - m_initNs);
            }
        }
        if (m_hostCache != nullptr && m_cacheMode != OnlineCacheMode::OFF)
        {
            auto& pr = m_hostCache->portRateByDst[static_cast<uint16_t>(m_dstHost)][portId];
            if (IsNewerOrEqObs(pktSendTsNs, pktTxSeq, pr.lastSendTsNs, pr.lastTxSeq))
            {
                pr.ratio = decodedRatio;
                pr.lastSendTsNs = pktSendTsNs;
                pr.lastTxSeq = pktTxSeq;
            }
            if (m_cacheMode == OnlineCacheMode::NIC_SHARED)
            {
                auto& sh = m_hostCache->sharedSrcUplinks[portId];
                if (!sh.hasRate || IsNewerOrEqObs(pktSendTsNs, pktTxSeq, sh.lastSendTsNs, sh.lastTxSeq))
                {
                    sh.hasRate = true;
                    sh.ratio = decodedRatio;
                    sh.lastSendTsNs = pktSendTsNs;
                    sh.lastTxSeq = pktTxSeq;
                }
                else if (sh.hasRate &&
                         IsNewerObs(sh.lastSendTsNs, sh.lastTxSeq, u.lastRateSendTsNs, u.lastRateTxSeq))
                {
                    u.lastRateSendTsNs = sh.lastSendTsNs;
                    u.lastRateTxSeq = sh.lastTxSeq;
                    u.nomCapGbps = m_maxNomGbps * sh.ratio;
                    u.maxWeight = std::max(0.05, sh.ratio);
                    if (u.weight > u.maxWeight) u.weight = u.maxWeight;
                    if (u.maxWeight < 0.75 && m_firstSlowDetectUs < 0.0 && nowNs >= m_initNs)
                    {
                        m_firstSlowDetectUs = NsToUs(nowNs - m_initNs);
                    }
                }
            }
        }
    }
    AuditConservation();
}

void
MrcLbSelector::UpdatePrbTagAck(uint16_t ev,
                               uint64_t rttNs,
                               uint8_t echoedUplinkTag,
                               uint64_t pktSendTsNs,
                               bool ecnMarked,
                               uint64_t nowNs,
                               uint64_t pktTxSeq)
{
    double rttUs = NsToUs(rttNs);
    BindOrUpdateFromTag(ev, echoedUplinkTag, pktSendTsNs, nowNs, pktTxSeq);

    int32_t uidx = m_evs[ev].uplinkIdx;
    if (IsOnlineBindingPolicy(m_policy) && m_params.dynamicRebind)
    {
        uint32_t echoedPort = MrcHeader::UnpackPortId(echoedUplinkTag);
        auto pit = m_portToUplinkIdx.find(echoedPort);
        if (pit != m_portToUplinkIdx.end())
        {
            uidx = static_cast<int32_t>(pit->second);
        }
    }
    if (uidx < 0 || static_cast<size_t>(uidx) >= m_uplinks.size()) return;
    UplinkState& u = m_uplinks[uidx];
    EvState& st = m_evs[ev];
    u.lastAckNs = std::max(u.lastAckNs, nowNs);
    u.lastAckSendTsNs = std::max(u.lastAckSendTsNs, pktSendTsNs);
    if (IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr && m_cacheMode == OnlineCacheMode::NIC_SHARED)
    {
        auto& sh = m_hostCache->sharedSrcUplinks[u.truePortId];
        if (nowNs >= sh.lastAckNs)
        {
            sh.lastAckNs = nowNs;
            sh.quarantineUntilNs = 0; // Live ACK confirms source ToR uplink is healthy for all local flows
        }
        sh.lastAliveNs = std::max(sh.lastAliveNs, nowNs);
    }
    if (u.timeoutStreak > 0)
    {
        CloseUplinkPauseInterval(u, nowNs);
        u.timeoutStreak = 0;
        u.quarantineUntilNs = 0;
        u.weight = std::min(u.maxWeight, std::max(u.weight, 0.25 * u.maxWeight));
    }
    if (rttUs > 0.0)
    {
        u.rttMinUs = (u.rttMinUs == 0.0) ? rttUs : std::min(u.rttMinUs, rttUs);
        u.rttEwmaUs = (u.rttEwmaUs == 0.0)
                          ? rttUs
                          : ((1.0 - m_params.alpha) * u.rttEwmaUs + m_params.alpha * rttUs);
    }

    if (m_policy == LbPolicy::PRB_TAG_STATIC) return;

    m_accessStats.ackCalls++;
    m_accessStats.ackUplinkReads += m_uplinks.size();
    double ref = PrbRefRttUs(nowNs);
    bool globalIncast = (m_recentEcn.size() >= 16 && PrbGlobalEcnFrac() > m_params.incastThresh);
    if (globalIncast)
    {
        for (auto& item : m_uplinks)
            item.weight = std::min(item.maxWeight, item.weight + m_params.betaRec * (item.maxWeight - item.weight));
        for (auto& e : m_evs)
            e.evWeight = std::min(1.0, e.evWeight + m_params.betaRec * (1.0 - e.evWeight));
        RefreshUplinkCachedMinEv(u, nowNs, ref);
        m_accessStats.ackEvReads += m_evs.size();
        return;
    }

    double tPkt = static_cast<double>(m_pktBytes) / (m_maxNomGbps * 125.0);
    double congThresh = std::max(m_params.thetaCong * ref, ref + 2.0 * tPkt);
    double cleanThresh = std::max((1.0 + 0.5 * (m_params.thetaCong - 1.0)) * ref, ref + tPkt);
    uint64_t recIntervalNs = UsToNs(std::max(2.0 * ref, 4.0 * tPkt));
    double gMin = PrbGlobalMinRttUs();

    // Level-2 per-EV adaptation & co-uplink clean-ACK isolation (skipped in Tier1-Only ablation)
    double evProp = (st.rttMinUs > gMin) ? (st.rttMinUs - gMin) : 0.0;
    double qRttEv = std::max(ref, rttUs - evProp);
    double evEwmaBase = (st.rttEwmaUs > 0.0) ? st.rttEwmaUs : rttUs;
    double qEwmaEv = std::max(ref, evEwmaBase - evProp);
    uint32_t liveCleanSiblings = 0;
    uint32_t activeEvs = 0;
    double evWSum = 0.0;
    if (!m_params.disableTier2)
    {
        if (ecnMarked || qRttEv > congThresh)
        {
            st.lastCongNs = nowNs;
            double evTarget = std::max(0.05, std::min(1.0, ref / std::max(ref, qEwmaEv)));
            if (ecnMarked)
            {
                st.evWeight = std::min(st.evWeight, evTarget);
                uint64_t cd = nowNs + UsToNs(std::max(ref, evEwmaBase));
                st.ecnCooldownUntilNs = std::max(st.ecnCooldownUntilNs, cd);
            }
            else
            {
                st.evWeight = 0.5 * (st.evWeight + evTarget);
            }
            st.lastRecoverNs = nowNs;
        }
        else if (qRttEv <= cleanThresh)
        {
            st.lastCleanNs = nowNs;
            if (nowNs >= st.lastRecoverNs + recIntervalNs)
            {
                st.evWeight = std::min(1.0, st.evWeight + m_params.betaRec);
                st.lastRecoverNs = nowNs;
            }
        }

        // Co-uplink clean-ACK isolation (also piggybacks HW_O1 min fresh EV queuing excess cache at 0 extra reads)
        uint64_t activeWinNs = UsToNs(std::max(4.0 * ref, 8.0 * tPkt));
        uint64_t cleanWinNs = UsToNs(std::max(1.5 * ref, 4.0 * tPkt));
        uint64_t evFreshWinNs = UsToNs(2.0 * ref);
        double bestEx = 1e18;
        uint64_t bestAckNs = 0;
        uint64_t bestQuarNs = 0;
        m_accessStats.ackEvReads += 1 + u.memberEvs.size();
        for (uint16_t mEv : u.memberEvs)
        {
            const EvState& ms = m_evs[mEv];
            if (ms.ackCount > 0 && nowNs >= ms.lastAckNs && (nowNs - ms.lastAckNs) <= activeWinNs)
            {
                activeEvs++;
                evWSum += ms.evWeight;
                if (mEv != ev && nowNs >= ms.quarantineUntilNs && nowNs >= ms.ecnCooldownUntilNs &&
                    ms.lastCleanNs > ms.lastCongNs && nowNs >= ms.lastCleanNs &&
                    (nowNs - ms.lastCleanNs) <= cleanWinNs)
                {
                    liveCleanSiblings++;
                }
            }
            if (ms.ackCount > 0 && nowNs >= ms.quarantineUntilNs && ms.rttEwmaUs > 0.0 &&
                nowNs >= ms.lastAckNs && (nowNs - ms.lastAckNs) <= evFreshWinNs)
            {
                double ex = (ms.rttMinUs > 0.0 && ms.rttEwmaUs > ms.rttMinUs) ? (ms.rttEwmaUs - ms.rttMinUs) : 0.0;
                if (ex < bestEx)
                {
                    bestEx = ex;
                    bestAckNs = ms.lastAckNs;
                    bestQuarNs = ms.quarantineUntilNs;
                }
            }
        }
        u.cachedMinEvExcessUs = bestEx;
        u.cachedMinEvAckNs = bestAckNs;
        u.cachedMinEvQuarNs = bestQuarNs;
    }
    else
    {
        u.cachedMinEvExcessUs = 1e18;
        u.cachedMinEvAckNs = 0;
        u.cachedMinEvQuarNs = 0;
    }

    double portProp = (u.rttMinUs > gMin) ? (u.rttMinUs - gMin) : 0.0;
    double qRttP = std::max(ref, rttUs - portProp);
    double uEwmaBase = (u.rttEwmaUs > 0.0) ? u.rttEwmaUs : rttUs;
    double qEwmaP = std::max(ref, uEwmaBase - portProp);

    if (liveCleanSiblings == 0)
    {
        if (ecnMarked || qRttP > congThresh)
        {
            double congRatio = ref / std::max(ref, qEwmaP);
            double rawTarget = m_params.decoupleRate ? std::min(u.maxWeight, congRatio)
                                                     : (u.maxWeight * congRatio);
            double target = std::max(0.05, std::min(u.maxWeight, rawTarget));
            if (ecnMarked)
            {
                u.weight = std::min(u.weight, target);
                uint64_t cd = nowNs + UsToNs(std::max(ref, uEwmaBase));
                u.ecnCooldownUntilNs = std::max(u.ecnCooldownUntilNs, cd);
            }
            else
            {
                u.weight = 0.5 * (u.weight + target);
            }
            u.lastRecoverNs = nowNs;
        }
        else if (qRttP <= cleanThresh && nowNs >= u.lastRecoverNs + recIntervalNs)
        {
            u.weight = std::min(u.maxWeight, u.weight + m_params.betaRec * u.maxWeight);
            u.lastRecoverNs = nowNs;
        }
    }
    else
    {
        double meanEvW = (activeEvs > 0) ? (evWSum / static_cast<double>(activeEvs)) : 1.0;
        double portEff = u.maxWeight * std::max(0.05, std::min(1.0, meanEvW));
        if (ecnMarked || qRttEv > congThresh)
        {
            u.weight = std::max(0.05, std::min(u.maxWeight, 0.90 * u.weight + 0.10 * portEff));
            u.lastRecoverNs = nowNs;
        }
        else if (nowNs >= u.lastRecoverNs + recIntervalNs)
        {
            u.weight = std::min(u.maxWeight, u.weight + m_params.betaRec * u.maxWeight);
            u.lastRecoverNs = nowNs;
        }
    }
}

void
MrcLbSelector::UpdatePrbEvOnlyAck(uint16_t ev, uint64_t rttNs, bool ecnMarked, uint64_t nowNs)
{
    if (ev >= m_evs.size()) return;
    double rttUs = NsToUs(rttNs);
    EvState& st = m_evs[ev];

    m_accessStats.ackCalls++;
    double ref = PrbEvOnlyRefRttUs(nowNs);
    bool globalIncast = (m_recentEcn.size() >= 16 && PrbGlobalEcnFrac() > m_params.incastThresh);
    if (globalIncast)
    {
        for (auto& e : m_evs)
            e.evWeight = std::min(1.0, e.evWeight + m_params.betaRec * (1.0 - e.evWeight));
        m_accessStats.ackEvReads += m_evs.size();
        return;
    }

    double tPkt = static_cast<double>(m_pktBytes) / (m_maxNomGbps * 125.0);
    double congThresh = std::max(m_params.thetaCong * ref, ref + 2.0 * tPkt);
    double cleanThresh = std::max((1.0 + 0.5 * (m_params.thetaCong - 1.0)) * ref, ref + tPkt);
    uint64_t recIntervalNs = UsToNs(std::max(2.0 * ref, 4.0 * tPkt));
    double gMin = PrbEvOnlyGlobalMinRttUs();

    double evProp = (st.rttMinUs > gMin) ? (st.rttMinUs - gMin) : 0.0;
    double qRttEv = std::max(ref, rttUs - evProp);
    double evEwmaBase = (st.rttEwmaUs > 0.0) ? st.rttEwmaUs : rttUs;
    double qEwmaEv = std::max(ref, evEwmaBase - evProp);

    m_accessStats.ackEvReads += 1;
    if (ecnMarked || qRttEv > congThresh)
    {
        st.lastCongNs = nowNs;
        double evTarget = std::max(0.05, std::min(1.0, ref / std::max(ref, qEwmaEv)));
        if (ecnMarked)
        {
            st.evWeight = std::min(st.evWeight, evTarget);
            uint64_t cd = nowNs + UsToNs(std::max(ref, evEwmaBase));
            st.ecnCooldownUntilNs = std::max(st.ecnCooldownUntilNs, cd);
        }
        else
        {
            st.evWeight = 0.5 * (st.evWeight + evTarget);
        }
        st.lastRecoverNs = nowNs;
    }
    else if (qRttEv <= cleanThresh)
    {
        st.lastCleanNs = nowNs;
        if (nowNs >= st.lastRecoverNs + recIntervalNs)
        {
            st.evWeight = std::min(1.0, st.evWeight + m_params.betaRec);
            st.lastRecoverNs = nowNs;
        }
    }
}

void
MrcLbSelector::OnDataAck(uint64_t ackno,
                         uint16_t ev,
                         uint64_t rttNs,
                         uint64_t fwdDelayNs,
                         double intQdelayUs,
                         uint8_t echoedUplinkTag,
                         bool ecnMarked,
                         uint64_t cumulativeAck,
                         uint64_t nowNs,
                         uint64_t pktSendTsNs,
                         const std::vector<uint64_t>* sackSeqs,
                         uint64_t pktTxSeq)
{
    if (IsOnlineBindingPolicy(m_policy))
    {
        auto itAck = m_seqToEv.find(ackno);
        if (itAck != m_seqToEv.end() && itAck->second.uplinkIdx >= 0 &&
            static_cast<size_t>(itAck->second.uplinkIdx) < m_uplinks.size())
        {
            uint32_t actualPort = MrcHeader::UnpackPortId(echoedUplinkTag);
            if (m_uplinks[itAck->second.uplinkIdx].truePortId != actualPort)
            {
                m_diagStats.gtAckMisattrPkts++;
            }
        }
    }
    ReleaseSeq(ackno, true, nowNs);
    if (sackSeqs != nullptr)
    {
        for (uint64_t s : *sackSeqs)
        {
            ReleaseSeq(s, true, nowNs);
        }
    }
    ReleaseCumulative(cumulativeAck, true, nowNs);
    AuditConservation();

    if (ev >= m_evs.size()) return;
    EvState& st = m_evs[ev];
    st.ackCount++;
    st.lastAckNs = std::max(st.lastAckNs, nowNs);
    st.lastAckSendTsNs = std::max(st.lastAckSendTsNs, pktSendTsNs);
    if (st.timeoutStreak > 0)
    {
        st.timeoutStreak = 0;
        st.quarantineUntilNs = 0;
    }

    double rttUs = NsToUs(rttNs);
    if (rttUs > 0.0)
    {
        m_baseRttUs = (m_baseRttUs == 0.0) ? rttUs : std::min(m_baseRttUs, rttUs);
        st.rttMinUs = (st.rttMinUs == 0.0) ? rttUs : std::min(st.rttMinUs, rttUs);
        double a = IsPrbFamily(m_policy) ? m_params.alpha : 0.25;
        st.rttEwmaUs = (st.rttEwmaUs == 0.0) ? rttUs : ((1.0 - a) * st.rttEwmaUs + a * rttUs);
    }
    if (fwdDelayNs > 0)
    {
        double fwdUs = NsToUs(fwdDelayNs);
        st.fwdMinUs = (st.fwdMinUs == 0.0) ? fwdUs : std::min(st.fwdMinUs, fwdUs);
        if (st.fwdEwmaUs == 0.0)
        {
            st.fwdEwmaUs = fwdUs;
            st.fwdStableCnt = 1;
        }
        else
        {
            double diff = std::fabs(fwdUs - st.fwdEwmaUs);
            st.fwdEwmaUs = 0.80 * st.fwdEwmaUs + 0.20 * fwdUs;
            if (diff <= std::max(0.25 * st.fwdEwmaUs, 3.0))
                st.fwdStableCnt = std::min<uint32_t>(st.fwdStableCnt + 1, 16);
            else
                st.fwdStableCnt = 0;
        }
        if (m_policy == LbPolicy::LAPS_JOINT)
        {
            // Faithful LAPS (IEEE ToN June 2026 Alg. 2 lines 1-2): real-time OWD update
            st.lapsRealValUs = fwdUs;
            st.lapsLastUpdateNs = nowNs;
        }
    }
    else if (m_policy == LbPolicy::LAPS_JOINT && rttUs > 0.0)
    {
        double estOwd = 0.5 * rttUs;
        st.fwdMinUs = (st.fwdMinUs == 0.0) ? estOwd : std::min(st.fwdMinUs, estOwd);
        st.lapsRealValUs = estOwd;
        st.lapsLastUpdateNs = nowNs;
    }
    st.intQdelayUs = 0.5 * st.intQdelayUs + 0.5 * std::max(0.0, intQdelayUs);

    m_recentEcn.push_back(ecnMarked ? 1 : 0);
    m_recentEcnSum += ecnMarked ? 1 : 0;
    if (m_recentEcn.size() > 32)
    {
        m_recentEcnSum -= m_recentEcn.front();
        m_recentEcn.pop_front();
    }

    switch (m_policy)
    {
    case LbPolicy::PRB_TAG:
    case LbPolicy::PRB_TAG_PRELOADED:
    case LbPolicy::PRB_TAG_NOCAP:
    case LbPolicy::PRB_TAG_ONLINE:
    case LbPolicy::PRB_TAG_STATIC:
        UpdatePrbTagAck(ev, rttNs, echoedUplinkTag, pktSendTsNs, ecnMarked, nowNs, pktTxSeq);
        break;

    case LbPolicy::PRB_EV_ONLY:
        // Strictly ignores echoedUplinkTag, port ID, rate code, port cache, and sibling state
        UpdatePrbEvOnlyAck(ev, rttNs, ecnMarked, nowNs);
        break;

    case LbPolicy::REPS_OFFICIAL:
        // Exact port of ETH SPCL UecMpReps + CircularBufferREPS (buffer_reps.cpp)
        if (m_repsFrozen && nowNs > m_repsExitFreezeNs)
        {
            m_repsFrozen = false;
            for (auto& s : m_repsBuf) { s.ev = 0; s.isValid = false; }
            m_repsHead = 0;
            m_repsCount = 0;
            m_repsFresh = 0;
            m_repsHeadFrozen = 0;
            m_repsExploreCounter = 16;
        }
        if (!ecnMarked)
        {
            if (!m_repsBuf[m_repsHead].isValid) m_repsFresh++;
            m_repsBuf[m_repsHead].ev = ev;
            m_repsBuf[m_repsHead].isValid = true;
            m_repsHead = (m_repsHead + 1) % static_cast<uint32_t>(m_repsBuf.size());
            if (m_repsFresh > m_repsBuf.size()) m_repsFresh = static_cast<uint32_t>(m_repsBuf.size());
            if (m_repsCount < m_repsBuf.size()) m_repsCount++;
        }
        break;

    case LbPolicy::RONDO:
        st.rondoIntervalAcks++;
        if (ecnMarked)
        {
            st.rondoQMargin = std::max(0.15, st.rondoQMargin * 0.85);
            st.rondoProbeCleanStreak = 0;
            st.rondoCleanStableCnt = 0;
        }
        else if (rttUs > 0.0)
        {
            // Distinguish static longer fiber (low-jitter, zero-ECN RTT) from fluctuating standing queues
            if (st.rttEwmaUs > 0.0 && std::fabs(rttUs - st.rttEwmaUs) <= 2.0)
            {
                st.rondoCleanStableCnt = std::min<uint32_t>(st.rondoCleanStableCnt + 1, 16);
                if (st.rondoCleanStableCnt >= 3)
                {
                    st.rondoStableMinRttUs = (st.rondoStableMinRttUs == 0.0)
                                                 ? st.rttMinUs
                                                 : std::min(st.rondoStableMinRttUs, st.rttMinUs);
                }
            }
            else
            {
                st.rondoCleanStableCnt = 0;
            }
        }
        RondoMaybeUpdateArcc(nowNs);
        break;

    case LbPolicy::PRIME:
        if (ecnMarked && st.primePenalty == 0)
        {
            st.primePenalty = 4;
        }
        break;

    default:
        break;
    }
}

void
MrcLbSelector::OnDuplicateAckRelease(uint64_t ackno,
                                     uint64_t cumulativeAck,
                                     uint64_t nowNs,
                                     const std::vector<uint64_t>* sackSeqs)
{
    bool credit = (nowNs > 0);
    if (ackno > 0) ReleaseSeq(ackno, credit, nowNs);
    if (sackSeqs != nullptr)
    {
        for (uint64_t s : *sackSeqs)
        {
            ReleaseSeq(s, credit, nowNs);
        }
    }
    ReleaseCumulative(cumulativeAck, credit, nowNs);
    AuditConservation();
}

void
MrcLbSelector::OnDataNack(uint64_t seqno,
                          uint16_t ev,
                          bool ecnMarked,
                          uint64_t nowNs,
                          uint8_t echoedUplinkTag,
                          uint64_t pktSendTsNs,
                          uint64_t pktTxSeq)
{
    ReleaseSeq(seqno);
    AuditConservation();
    if (ev >= m_evs.size()) return;

    switch (m_policy)
    {
    case LbPolicy::PRB_TAG:
    case LbPolicy::PRB_TAG_PRELOADED:
    case LbPolicy::PRB_TAG_NOCAP:
    case LbPolicy::PRB_TAG_ONLINE:
    {
        if (IsOnlineBindingPolicy(m_policy))
        {
            BindOrUpdateFromTag(ev, echoedUplinkTag, pktSendTsNs, nowNs, pktTxSeq);
        }
        int32_t uidx = m_evs[ev].uplinkIdx;
        if (uidx >= 0 && static_cast<size_t>(uidx) < m_uplinks.size())
        {
            UplinkState& u = m_uplinks[uidx];
            if (IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr &&
                m_cacheMode == OnlineCacheMode::NIC_SHARED)
            {
                auto& sh = m_hostCache->sharedSrcUplinks[u.truePortId];
                // A trimmed NACK echoing truePortId proves the physical source-ToR uplink is UP (congested, not dead)
                sh.lastAliveNs = std::max(sh.lastAliveNs, nowNs);
            }
            double ref = PrbRefRttUs(nowNs);
            if (ecnMarked || (u.rttEwmaUs > 1.35 * ref + 4.0))
            {
                double congRatio = ref / std::max(ref, u.rttEwmaUs);
                double rawTarget = m_params.decoupleRate ? std::min(u.maxWeight, congRatio)
                                                         : (u.maxWeight * congRatio);
                double target = std::max(0.05, std::min(u.maxWeight, rawTarget));
                u.weight = std::min(u.weight, target);
                u.ecnCooldownUntilNs = std::max(u.ecnCooldownUntilNs, nowNs + UsToNs(std::max(ref, u.rttEwmaUs)));
            }
        }
        break;
    }
    case LbPolicy::PRB_EV_ONLY:
    {
        // Strictly ignores echoedUplinkTag; adjusts only the affected EV
        EvState& st = m_evs[ev];
        double ref = PrbEvOnlyRefRttUs(nowNs);
        if (ecnMarked || (st.rttEwmaUs > 1.35 * ref + 4.0))
        {
            double target = std::max(0.05, std::min(1.0, ref / std::max(ref, st.rttEwmaUs)));
            st.evWeight = std::min(st.evWeight, target);
            st.ecnCooldownUntilNs = std::max(st.ecnCooldownUntilNs, nowNs + UsToNs(std::max(ref, st.rttEwmaUs)));
        }
        break;
    }
    case LbPolicy::PRIME:
        m_evs[ev].primePenalty = 16;
        break;
    case LbPolicy::RONDO:
        if (ecnMarked)
        {
            m_evs[ev].rondoQMargin = std::max(0.10, m_evs[ev].rondoQMargin * 0.5);
            m_evs[ev].rondoW = std::max(0.25, m_evs[ev].rondoW * 0.75);
        }
        break;
    default:
        break;
    }
}

void
MrcLbSelector::OnProbeAck(uint16_t ev,
                          uint64_t rttNs,
                          uint64_t fwdDelayNs,
                          bool ecnMarked,
                          bool isLowProbe,
                          uint64_t nowNs)
{
    if (ev >= m_evs.size()) return;
    EvState& st = m_evs[ev];
    double rttUs = NsToUs(rttNs);
    double fwdUs = (fwdDelayNs > 0) ? NsToUs(fwdDelayNs) : (0.5 * rttUs);

    if (m_policy == LbPolicy::LAPS_JOINT && !isLowProbe)
    {
        // Faithful LAPS (IEEE ToN June 2026 Sec. III-D): refresh PIT[pid].realVal and time from probe ACK.
        // Compensate 64B probe vs MTU data serialization so probes and data share the same delay scale.
        st.ackCount++;
        st.lastAckNs = nowNs;
        st.timeoutStreak = 0;
        st.quarantineUntilNs = 0;
        if (fwdUs > 0.0)
        {
            double adjFwdUs = fwdUs + m_lapsProbeSerialCompUs;
            if (st.lapsBaseValUs <= 0.0)
            {
                st.fwdMinUs = (st.fwdMinUs == 0.0) ? adjFwdUs : std::min(st.fwdMinUs, adjFwdUs);
            }
            st.lapsRealValUs = adjFwdUs;
            st.lapsLastUpdateNs = nowNs;
        }
        return;
    }

    if (m_policy == LbPolicy::RONDO && isLowProbe)
    {
        st.timeoutStreak = 0;
        st.quarantineUntilNs = 0;

        if (m_params.rondoMtuRateProbing)
        {
            // Rondo Sec. 4.2.2 original MTU capacity probing: surviving low-priority MTU probe ACKs
            // measure spare bandwidth directly via their arrival rate inside RondoMaybeUpdateArcc().
            st.rondoIntervalProbeAcks++;
            RondoMaybeUpdateArcc(nowNs);
            return;
        }

        // 64B periodic low-priority probe adaptation:
        // track probe min RTT separately so 64B probes NEVER pollute 4KB data rttMinUs / m_baseRttUs!
        if (rttUs > 0.0)
        {
            st.rondoProbeMinRttUs = (st.rondoProbeMinRttUs == 0.0) ? rttUs
                                                                   : std::min(st.rondoProbeMinRttUs, rttUs);
        }

        double pBase = (st.rondoProbeMinRttUs > 0.0) ? st.rondoProbeMinRttUs : rttUs;
        double tPktUs = static_cast<double>(m_pktBytes) / (m_maxNomGbps * 125.0);
        double tauQUs = std::max(2.5, 10.0 * tPktUs);
        // Zero-backlog probe tolerance: because m_probeQueue is strictly lower priority than data,
        // even a tiny data queue delays the probe beyond pBase + probeCleanTolUs.
        double probeCleanTolUs = std::max(0.5, 4.0 * tPktUs);
        bool dataNotCongested = (st.rttEwmaUs <= 0.0 || st.rttMinUs <= 0.0 ||
                                 st.rttEwmaUs <= st.rttMinUs + tauQUs);

        if (!ecnMarked && rttUs > 0.0 && rttUs <= pBase + probeCleanTolUs &&
            m_recentEcnSum == 0 && dataNotCongested)
        {
            // Spare bandwidth discovered via zero-backlog low-priority probe: recover EV capacity
            // up to its BDP share without over-inflating total cwnd during incast or fixed-window runs.
            double perEvBdp = std::max(
                1.5, (static_cast<double>(m_bdpBytes) / static_cast<double>(m_pktBytes)) /
                         std::max<double>(1.0, static_cast<double>(m_evs.size())));
            double capEvW = std::max(2.0, 1.25 * perEvBdp);
            double q0Pkts = std::min(6.0, std::max(1.5, 0.5 * perEvBdp));
            if (st.rondoW < capEvW)
            {
                st.rondoW = std::min(capEvW, std::max(st.rondoW * 1.50, st.rondoW + 0.50));
            }
            st.rondoQMargin = std::min(q0Pkts, st.rondoQMargin + 0.25);
            m_rondoInitialized = true;
        }
        else if (ecnMarked)
        {
            st.rondoQMargin = std::max(0.15, st.rondoQMargin * 0.85);
        }
    }
}

void
MrcLbSelector::OnRtxTimeout(uint64_t seqno, uint64_t nowNs)
{
    uint32_t badEv = UINT32_MAX;
    int32_t badUp = -1;
    uint64_t sentNs = nowNs;
    auto it = m_seqToEv.find(seqno);
    if (it != m_seqToEv.end())
    {
        badEv = it->second.ev;
        badUp = it->second.uplinkIdx;
        sentNs = it->second.sentNs;
    }
    ReleaseSeq(seqno);
    AuditConservation();

    double ref = PrbRefRttUs(nowNs);
    switch (m_policy)
    {
    case LbPolicy::PRB_TAG:
    case LbPolicy::PRB_TAG_PRELOADED:
    case LbPolicy::PRB_TAG_NOCAP:
    case LbPolicy::PRB_TAG_ONLINE:
        if (badUp >= 0 && static_cast<size_t>(badUp) < m_uplinks.size() && badEv < m_evs.size())
        {
            UplinkState& u = m_uplinks[badUp];
            uint64_t rtoSpanNs = (nowNs > sentNs) ? (nowNs - sentNs) : UsToNs(16.0 * ref);
            double aliveWinUs = std::min(0.5 * NsToUs(rtoSpanNs), 3.0 * ref);
            uint64_t aliveWinNs = UsToNs(std::max(aliveWinUs, 1.0));
            bool siblingAlive = false;
            for (uint16_t mEv : u.memberEvs)
            {
                const EvState& ms = m_evs[mEv];
                bool isLive = m_params.sendTsLiveness
                                  ? (ms.lastAckSendTsNs > sentNs)
                                  : (nowNs >= ms.lastAckNs && (nowNs - ms.lastAckNs) <= aliveWinNs);
                if (mEv != badEv && (ms.ackCount > 0 || ms.lastAckNs > 0) && isLive)
                {
                    siblingAlive = true;
                    break;
                }
            }
            // Exact O(1) equivalence: Q_p > q_badEv iff at least one sibling EV on uplink p has unacked bytes
            bool siblingUnacked = (u.qBytes > m_evs[badEv].qBytes);
            bool recentSiblingRto = (u.lastTimeoutEv >= 0 &&
                                     static_cast<uint32_t>(u.lastTimeoutEv) != badEv &&
                                     nowNs >= u.lastTimeoutNs &&
                                     (nowNs - u.lastTimeoutNs) <= 2 * rtoSpanNs);
            bool nicPortAlive = false;
            if (IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr &&
                m_cacheMode == OnlineCacheMode::NIC_SHARED)
            {
                auto sIt = m_hostCache->sharedSrcUplinks.find(u.truePortId);
                if (sIt != m_hostCache->sharedSrcUplinks.end() && sIt->second.lastAliveNs > 0 &&
                    nowNs >= sIt->second.lastAliveNs && (nowNs - sIt->second.lastAliveNs) <= aliveWinNs)
                {
                    nicPortAlive = true;
                }
            }
            bool pausedPort = m_params.disableTier2 ? true : (!siblingAlive && (siblingUnacked || recentSiblingRto));
            m_diagStats.rtoDecisions.push_back(
                RtoDecisionEvent{u.truePortId, nowNs, sentNs, pausedPort, siblingAlive});
            if (pausedPort)
            {
                if (u.hasActivePause && nowNs >= u.quarantineUntilNs)
                {
                    CloseUplinkPauseInterval(u, u.quarantineUntilNs);
                }
                u.timeoutStreak = std::min<uint32_t>(u.timeoutStreak + 1, 5);
                double qUs = std::min(64.0 * ref, m_params.qMult * ref * static_cast<double>(1u << (u.timeoutStreak - 1)));
                if (!u.hasActivePause)
                {
                    u.hasActivePause = true;
                    u.activePauseStartNs = nowNs;
                }
                u.quarantineUntilNs = std::max(u.quarantineUntilNs, nowNs + UsToNs(qUs));
                u.weight = std::max(0.05, 0.25 * u.weight);
                // ONLY corroborated NIC-wide silent first-hop source-ToR uplink outage propagates to NIC shared table;
                // upper-tier Agg-Core single-EV timeouts AND live-port congestion RTOs NEVER touch sharedSrcUplinks!
                if (!nicPortAlive && IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr &&
                    m_cacheMode == OnlineCacheMode::NIC_SHARED)
                {
                    auto& sh = m_hostCache->sharedSrcUplinks[u.truePortId];
                    sh.quarantineUntilNs = std::max(sh.quarantineUntilNs, u.quarantineUntilNs);
                    sh.quarantineSetNs = std::max(sh.quarantineSetNs, nowNs);
                }
            }
            else
            {
                EvState& st = m_evs[badEv];
                st.timeoutStreak = std::min<uint32_t>(st.timeoutStreak + 1, 5);
                double qUs = std::min(64.0 * ref, m_params.qMult * ref * static_cast<double>(1u << (st.timeoutStreak - 1)));
                st.quarantineUntilNs = std::max(st.quarantineUntilNs, nowNs + UsToNs(qUs));
                st.evWeight = std::max(0.05, 0.25 * st.evWeight);
                u.lastTimeoutEv = static_cast<int32_t>(badEv);
                u.lastTimeoutNs = nowNs;
                RefreshUplinkCachedMinEv(u, nowNs, ref);
            }
        }
        else if (badEv < m_evs.size())
        {
            EvState& st = m_evs[badEv];
            st.timeoutStreak = std::min<uint32_t>(st.timeoutStreak + 1, 5);
            double qUs = std::min(64.0 * ref, m_params.qMult * ref * static_cast<double>(1u << (st.timeoutStreak - 1)));
            st.quarantineUntilNs = std::max(st.quarantineUntilNs, nowNs + UsToNs(qUs));
            st.evWeight = std::max(0.05, 0.25 * st.evWeight);
        }
        break;

    case LbPolicy::PRB_EV_ONLY:
        if (badEv < m_evs.size())
        {
            double evRef = PrbEvOnlyRefRttUs(nowNs);
            EvState& st = m_evs[badEv];
            st.timeoutStreak = std::min<uint32_t>(st.timeoutStreak + 1, 5);
            double qUs =
                std::min(64.0 * evRef, m_params.qMult * evRef * static_cast<double>(1u << (st.timeoutStreak - 1)));
            st.quarantineUntilNs = std::max(st.quarantineUntilNs, nowNs + UsToNs(qUs));
            st.evWeight = std::max(0.05, 0.25 * st.evWeight);
        }
        break;

    case LbPolicy::REPS_OFFICIAL:
        if (!m_repsFrozen && m_repsExploreCounter == 0)
        {
            m_repsFrozen = true;
            m_repsExitFreezeNs = nowNs + UsToNs(1000.0);
        }
        break;

    case LbPolicy::RONDO:
        if (badEv < m_evs.size())
        {
            EvState& st = m_evs[badEv];
            st.timeoutStreak = std::min<uint32_t>(st.timeoutStreak + 1, 5);
            double qUs = std::min(800.0, 120.0 * static_cast<double>(1u << (st.timeoutStreak - 1)));
            st.quarantineUntilNs = std::max(st.quarantineUntilNs, nowNs + UsToNs(qUs));
            st.rondoW = 0.25;
            st.rondoQMargin = 0.10;
            st.rondoDeficit = -1.0;
        }
        break;

    case LbPolicy::PRIME:
        if (badEv < m_evs.size())
        {
            m_evs[badEv].primePenalty = 32;
        }
        break;

    case LbPolicy::DFS_INT:
    case LbPolicy::LAPS_JOINT:
        if (badEv < m_evs.size())
        {
            m_evs[badEv].quarantineUntilNs = std::max(m_evs[badEv].quarantineUntilNs, nowNs + UsToNs(200.0));
            if (m_curEv == badEv)
            {
                m_curEv = static_cast<uint16_t>((badEv + 1) % m_evs.size());
            }
        }
        break;

    default:
        break;
    }
}

uint16_t
MrcLbSelector::ChoosePrbTag(uint64_t nowNs)
{
    const uint32_t n = static_cast<uint32_t>(m_evs.size());
    const bool useLegacy = (m_params.fastPathMode == PrbFastPathMode::LEGACY_SCAN);
    const bool useHwO1 = (m_params.fastPathMode == PrbFastPathMode::HW_O1);

    uint64_t callSeqReads = 0;
    uint64_t callUpReads = 0;
    uint64_t callEvReads = 0;
    auto recordAndReturn = [&](uint16_t ev) -> uint16_t {
        m_accessStats.sendCalls++;
        m_accessStats.sendSeqRingReads += callSeqReads;
        m_accessStats.sendUplinkReads += callUpReads;
        m_accessStats.sendEvReads += callEvReads;
        uint64_t tot = callSeqReads + callUpReads + callEvReads;
        if (tot > m_accessStats.sendMaxTotalReads)
        {
            m_accessStats.sendMaxTotalReads = tot;
        }
        return ev;
    };

    if (IsOnlineBindingPolicy(m_policy))
    {
        if (useLegacy || m_unboundEvCount > 0)
        {
            for (uint32_t off = 0; off < n; ++off)
            {
                uint32_t ev = (m_rrCursor + off) % n;
                callEvReads++;
                if (m_evs[ev].uplinkIdx < 0 && m_evs[ev].qBytes == 0 && m_evs[ev].ackCount == 0 &&
                    nowNs >= m_evs[ev].quarantineUntilNs)
                {
                    m_rrCursor = (ev + 1) % n;
                    return recordAndReturn(static_cast<uint16_t>(ev));
                }
            }
        }
        if (m_uplinks.empty())
        {
            uint32_t ev = m_rrCursor % n;
            m_rrCursor = (ev + 1) % n;
            return recordAndReturn(static_cast<uint16_t>(ev));
        }
    }

    const uint32_t m = static_cast<uint32_t>(m_uplinks.size());
    // Pull any fresher hardware 2-bit rate code or corroborated 1-hop quarantine from NIC-shared table
    if (IsOnlineBindingPolicy(m_policy) && m_hostCache != nullptr && m_cacheMode == OnlineCacheMode::NIC_SHARED)
    {
        bool useRate = UsesEchoedRateCode(m_policy);
        for (uint32_t uIdx = 0; uIdx < m; ++uIdx)
        {
            UplinkState& u = m_uplinks[uIdx];
            auto sIt = m_hostCache->sharedSrcUplinks.find(u.truePortId);
            if (sIt == m_hostCache->sharedSrcUplinks.end()) continue;
            const auto& sh = sIt->second;
            if (useRate && sh.hasRate &&
                IsNewerObs(sh.lastSendTsNs, sh.lastTxSeq, u.lastRateSendTsNs, u.lastRateTxSeq))
            {
                u.lastRateSendTsNs = sh.lastSendTsNs;
                u.lastRateTxSeq = sh.lastTxSeq;
                u.nomCapGbps = m_maxNomGbps * sh.ratio;
                u.maxWeight = std::max(0.05, sh.ratio);
                if (u.weight > u.maxWeight) u.weight = u.maxWeight;
                if (u.maxWeight < 0.75 && m_firstSlowDetectUs < 0.0 && nowNs >= m_initNs)
                {
                    m_firstSlowDetectUs = NsToUs(nowNs - m_initNs);
                }
            }
            if (sh.quarantineUntilNs > u.quarantineUntilNs && sh.quarantineUntilNs > nowNs &&
                u.lastAckNs < sh.quarantineSetNs)
            {
                u.quarantineUntilNs = sh.quarantineUntilNs;
            }
            else if (sh.lastAckNs > u.lastAckNs && u.quarantineUntilNs > nowNs && sh.quarantineUntilNs <= nowNs)
            {
                u.quarantineUntilNs = 0;
                u.timeoutStreak = 0;
            }
        }
    }

    bool adaptive = (m_policy != LbPolicy::PRB_TAG_STATIC);
    double ref = PrbRefRttUs(nowNs);
    double gMin = PrbGlobalMinRttUs();
    double cRefBPerUs = m_maxNomGbps * 125.0;
    uint64_t stallThreshNs = UsToNs(m_params.stallMult * ref);
    uint64_t ackRecencyNs = UsToNs(0.5 * m_params.stallMult * ref);
    uint64_t evFreshWinNs = UsToNs(2.0 * ref);

    auto getUpOldest = [&](uint32_t uIdx, const std::vector<uint64_t>& legacyUp) -> uint64_t {
        if (useLegacy) return legacyUp[uIdx];
        return m_uplinks[uIdx].inflightHead ? m_uplinks[uIdx].inflightHead->sentNs : 0ULL;
    };
    auto getEvOldest = [&](uint16_t ev, const std::vector<uint64_t>& legacyEv) -> uint64_t {
        if (useLegacy) return legacyEv[ev];
        return m_evs[ev].inflightHead ? m_evs[ev].inflightHead->sentNs : 0ULL;
    };

    std::vector<uint64_t> upOldestLegacy;
    std::vector<uint64_t> evOldestLegacy;
    if (useLegacy && adaptive)
    {
        upOldestLegacy.assign(m, 0);
        evOldestLegacy.assign(n, 0);
        for (const auto& kv : m_seqToEv)
        {
            callSeqReads++;
            int32_t up = kv.second.uplinkIdx;
            uint16_t kev = kv.second.ev;
            if (up >= 0 && static_cast<uint32_t>(up) < m)
            {
                if (upOldestLegacy[up] == 0 || kv.second.sentNs < upOldestLegacy[up])
                    upOldestLegacy[up] = kv.second.sentNs;
            }
            if (kev < n)
            {
                if (evOldestLegacy[kev] == 0 || kv.second.sentNs < evOldestLegacy[kev])
                    evOldestLegacy[kev] = kv.second.sentNs;
            }
        }
    }

    auto computeUplinkScore = [&](uint32_t uIdx, bool uRecentlyAcked, uint64_t uOldTs) -> double {
        const UplinkState& u = m_uplinks[uIdx];
        double w = std::max(0.05, u.weight);
        double drainUs = (static_cast<double>(u.qBytes) + static_cast<double>(m_pktBytes)) / (cRefBPerUs * w);
        double delayGuard = 1.0;
        double propOffsetUs = 0.0;
        if (adaptive)
        {
            if (u.rttMinUs > gMin) propOffsetUs = u.rttMinUs - gMin;
            double portQEwma = 1e18;
            if (!m_params.disableTier2)
            {
                if (useHwO1)
                {
                    // O(1) read of ACK-cached minimum fresh EV queuing excess (0 Level-1 EV table reads!)
                    if (u.cachedMinEvExcessUs < 1e17 && u.cachedMinEvAckNs > 0 && nowNs >= u.cachedMinEvAckNs &&
                        (nowNs - u.cachedMinEvAckNs) <= evFreshWinNs && nowNs >= u.cachedMinEvQuarNs)
                    {
                        portQEwma = std::max(ref, gMin + u.cachedMinEvExcessUs);
                    }
                }
                else
                {
                    for (uint16_t mev : u.memberEvs)
                    {
                        callEvReads++;
                        const EvState& ms = m_evs[mev];
                        if (ms.ackCount > 0 && nowNs >= ms.quarantineUntilNs && ms.rttEwmaUs > 0.0 &&
                            nowNs >= ms.lastAckNs && (nowNs - ms.lastAckNs) <= evFreshWinNs)
                        {
                            double mProp = (ms.rttMinUs > gMin) ? (ms.rttMinUs - gMin) : 0.0;
                            portQEwma = std::min(portQEwma, std::max(ref, ms.rttEwmaUs - mProp));
                        }
                    }
                }
            }
            if (portQEwma >= 1e17)
            {
                portQEwma = std::max(ref, (u.rttEwmaUs > 0.0 ? u.rttEwmaUs : ref) - propOffsetUs);
            }
            if (portQEwma > m_params.thetaCong * ref)
            {
                delayGuard = std::min(4.0, portQEwma / ref);
            }
            if (nowNs < u.ecnCooldownUntilNs)
            {
                delayGuard *= 1.5;
            }
            if (u.qBytes > 0 && uOldTs > 0 && nowNs > uOldTs && !uRecentlyAcked)
            {
                double age = NsToUs(nowNs - uOldTs);
                if (age > 0.5 * m_params.stallMult * ref)
                {
                    delayGuard = std::max(delayGuard, std::min(8.0, age / ref));
                }
            }
        }
        return propOffsetUs + drainUs * delayGuard;
    };

    auto pickBestEvOnUplink = [&](uint32_t uIdx, bool allowFailOpen) -> int {
        const UplinkState& chosenU = m_uplinks[uIdx];
        const auto& members = chosenU.memberEvs;
        uint32_t k = static_cast<uint32_t>(members.size());
        if (m_params.disableTier2)
        {
            if (k == 0) return -1;
            callEvReads++;
            return static_cast<int>(members[chosenU.innerCursor % k]);
        }
        int bestEv = -1;
        double bestEvScore = 1e18;
        int maxPasses = allowFailOpen ? 2 : 1;
        for (int epass = 0; epass < maxPasses && bestEv < 0; ++epass)
        {
            bool eFailOpen = (epass == 1);
            for (uint32_t off = 0; off < k; ++off)
            {
                uint16_t ev = members[(chosenU.innerCursor + off) % k];
                callEvReads++;
                const EvState& st = m_evs[ev];
                uint64_t eOldTs = adaptive ? getEvOldest(ev, evOldestLegacy) : 0ULL;
                if (adaptive && !eFailOpen)
                {
                    if (nowNs < st.quarantineUntilNs) continue;
                    if (st.qBytes > 0 && eOldTs > 0 && nowNs > eOldTs && (nowNs - eOldTs) > stallThreshNs)
                        continue;
                }
                double ew = adaptive ? std::max(0.05, st.evWeight) : 1.0;
                double evDrainUs =
                    (static_cast<double>(st.qBytes) + static_cast<double>(m_pktBytes)) / (cRefBPerUs * ew);
                double evPropResid = 0.0;
                double evDelayGuard = 1.0;
                if (adaptive)
                {
                    if (st.rttMinUs > chosenU.rttMinUs && chosenU.rttMinUs > 0.0)
                        evPropResid = st.rttMinUs - chosenU.rttMinUs;
                    double evPropG = (st.rttMinUs > gMin) ? (st.rttMinUs - gMin) : 0.0;
                    double qEwmaEv = std::max(ref, (st.rttEwmaUs > 0.0 ? st.rttEwmaUs : ref) - evPropG);
                    if (qEwmaEv > m_params.thetaCong * ref)
                        evDelayGuard = std::min(4.0, qEwmaEv / ref);
                    if (nowNs < st.ecnCooldownUntilNs)
                        evDelayGuard *= 1.5;
                    if (st.qBytes > 0 && eOldTs > 0 && nowNs > eOldTs)
                    {
                        double evAge = NsToUs(nowNs - eOldTs);
                        if (evAge > 0.5 * m_params.stallMult * ref)
                            evDelayGuard = std::max(evDelayGuard, std::min(8.0, evAge / ref));
                    }
                }
                double sc = evPropResid + evDrainUs * evDelayGuard;
                if (bestEv < 0 || sc < bestEvScore - 1e-12)
                {
                    bestEvScore = sc;
                    bestEv = static_cast<int>(ev);
                }
            }
        }
        return bestEv;
    };

    int bestUp = -1;
    int bestEv = -1;
    bool failOpen = false;

    if (useLegacy)
    {
        double bestScore = 0.0;
        for (int pass = 0; pass < 2 && bestUp < 0; ++pass)
        {
            failOpen = (pass == 1);
            for (uint32_t off = 0; off < m; ++off)
            {
                uint32_t uIdx = (m_uplinkCursor + off) % m;
                callUpReads++;
                const UplinkState& u = m_uplinks[uIdx];
                if (u.memberEvs.empty()) continue;

                bool uRecentlyAcked = (u.lastAckNs > 0 && nowNs >= u.lastAckNs &&
                                       (nowNs - u.lastAckNs) <= ackRecencyNs);
                uint64_t uOldTs = adaptive ? getUpOldest(uIdx, upOldestLegacy) : 0ULL;
                if (adaptive && !failOpen)
                {
                    if (nowNs < u.quarantineUntilNs) continue;
                    bool upStalled = (u.qBytes > 0 && uOldTs > 0 && nowNs > uOldTs &&
                                      (nowNs - uOldTs) > stallThreshNs && !uRecentlyAcked);
                    if (upStalled) continue;
                    bool anyEvReady = false;
                    for (uint16_t mev : u.memberEvs)
                    {
                        callEvReads++;
                        const EvState& ms = m_evs[mev];
                        uint64_t eOldTs = getEvOldest(mev, evOldestLegacy);
                        bool evStalled = (ms.qBytes > 0 && eOldTs > 0 && nowNs > eOldTs &&
                                          (nowNs - eOldTs) > stallThreshNs);
                        if (nowNs >= ms.quarantineUntilNs && !evStalled)
                        {
                            anyEvReady = true;
                            break;
                        }
                    }
                    if (!anyEvReady) continue;
                }
                double score = computeUplinkScore(uIdx, uRecentlyAcked, uOldTs);
                if (bestUp < 0 || score < bestScore - 1e-12)
                {
                    bestUp = static_cast<int>(uIdx);
                    bestScore = score;
                }
            }
        }
        if (bestUp < 0) bestUp = 0;
        if (failOpen) m_failOpenCount++;
        bestEv = pickBestEvOnUplink(static_cast<uint32_t>(bestUp), true);
    }
    else
    {
        // O(1)-oldest + Lazy Level-2 verification: evaluate all M uplinks ONCE without upfront anyEvReady scan
        std::vector<double> scores(m, 0.0);
        std::vector<uint8_t> eligible(m, 0);
        std::vector<uint8_t> hasScore(m, 0);
        for (uint32_t off = 0; off < m; ++off)
        {
            uint32_t uIdx = (m_uplinkCursor + off) % m;
            callUpReads++;
            const UplinkState& u = m_uplinks[uIdx];
            if (u.memberEvs.empty()) continue;

            bool uRecentlyAcked = (u.lastAckNs > 0 && nowNs >= u.lastAckNs &&
                                   (nowNs - u.lastAckNs) <= ackRecencyNs);
            uint64_t uOldTs = adaptive ? getUpOldest(uIdx, upOldestLegacy) : 0ULL;
            if (adaptive)
            {
                if (nowNs < u.quarantineUntilNs) continue;
                bool upStalled = (u.qBytes > 0 && uOldTs > 0 && nowNs > uOldTs &&
                                  (nowNs - uOldTs) > stallThreshNs && !uRecentlyAcked);
                if (upStalled) continue;
            }
            scores[uIdx] = computeUplinkScore(uIdx, uRecentlyAcked, uOldTs);
            hasScore[uIdx] = 1;
            eligible[uIdx] = 1;
        }

        // Pick best eligible uplink and lazily verify Level-2 readiness (0 retries in >99.9% of packets)
        while (true)
        {
            int candUp = -1;
            double candScore = 0.0;
            for (uint32_t off = 0; off < m; ++off)
            {
                uint32_t uIdx = (m_uplinkCursor + off) % m;
                if (!eligible[uIdx]) continue;
                if (candUp < 0 || scores[uIdx] < candScore - 1e-12)
                {
                    candUp = static_cast<int>(uIdx);
                    candScore = scores[uIdx];
                }
            }
            if (candUp < 0) break;
            int candEv = pickBestEvOnUplink(static_cast<uint32_t>(candUp), false);
            if (candEv >= 0)
            {
                bestUp = candUp;
                bestEv = candEv;
                break;
            }
            // All member EVs of candUp are quarantined/stalled -> exclude candUp and retry next-best
            eligible[candUp] = 0;
            m_accessStats.sendLazyRetries++;
        }

        // Fail-open pass only if every uplink was quarantined, stalled, or had zero ready EVs
        if (bestUp < 0)
        {
            failOpen = true;
            m_failOpenCount++;
            double bestScore = 0.0;
            for (uint32_t off = 0; off < m; ++off)
            {
                uint32_t uIdx = (m_uplinkCursor + off) % m;
                const UplinkState& u = m_uplinks[uIdx];
                if (u.memberEvs.empty()) continue;
                double score = 0.0;
                if (hasScore[uIdx])
                {
                    score = scores[uIdx];
                }
                else
                {
                    callUpReads++;
                    bool uRecentlyAcked = (u.lastAckNs > 0 && nowNs >= u.lastAckNs &&
                                           (nowNs - u.lastAckNs) <= ackRecencyNs);
                    uint64_t uOldTs = adaptive ? getUpOldest(uIdx, upOldestLegacy) : 0ULL;
                    score = computeUplinkScore(uIdx, uRecentlyAcked, uOldTs);
                }
                if (bestUp < 0 || score < bestScore - 1e-12)
                {
                    bestUp = static_cast<int>(uIdx);
                    bestScore = score;
                }
            }
            if (bestUp < 0) bestUp = 0;
            bestEv = pickBestEvOnUplink(static_cast<uint32_t>(bestUp), true);
        }
    }

    UplinkState& chosenU = m_uplinks[bestUp];
    m_uplinkCursor = (static_cast<uint32_t>(bestUp) + 1) % m;
    uint32_t k = static_cast<uint32_t>(chosenU.memberEvs.size());
    if (bestEv < 0) bestEv = static_cast<int>(chosenU.memberEvs[0]);
    chosenU.innerCursor = (chosenU.innerCursor + 1) % k;
    return recordAndReturn(static_cast<uint16_t>(bestEv));
}

uint16_t
MrcLbSelector::ChoosePrbEvOnly(uint64_t nowNs)
{
    const uint32_t n = static_cast<uint32_t>(m_evs.size());
    uint64_t callEvReads = 0;
    auto recordAndReturn = [&](uint16_t ev) -> uint16_t {
        m_accessStats.sendCalls++;
        m_accessStats.sendEvReads += callEvReads;
        if (callEvReads > m_accessStats.sendMaxTotalReads)
        {
            m_accessStats.sendMaxTotalReads = callEvReads;
        }
        return ev;
    };

    // Match PRB-Tag's cold-start cyclic exploration (1 packet per unexplored EV)
    for (uint32_t off = 0; off < n; ++off)
    {
        uint32_t ev = (m_rrCursor + off) % n;
        callEvReads++;
        if (m_evs[ev].qBytes == 0 && m_evs[ev].ackCount == 0 && nowNs >= m_evs[ev].quarantineUntilNs)
        {
            m_rrCursor = (ev + 1) % n;
            return recordAndReturn(static_cast<uint16_t>(ev));
        }
    }

    double ref = PrbEvOnlyRefRttUs(nowNs);
    double gMin = PrbEvOnlyGlobalMinRttUs();
    double cRefBPerUs = m_maxNomGbps * 125.0;
    uint64_t stallThreshNs = UsToNs(m_params.stallMult * ref);

    int bestEv = -1;
    double bestScore = 1e18;
    for (int pass = 0; pass < 2 && bestEv < 0; ++pass)
    {
        bool failOpen = (pass == 1);
        if (failOpen) m_failOpenCount++;
        for (uint32_t off = 0; off < n; ++off)
        {
            uint32_t ev = (m_rrCursor + off) % n;
            callEvReads++;
            const EvState& st = m_evs[ev];
            uint64_t eOldTs = st.inflightHead ? st.inflightHead->sentNs : 0ULL;
            if (!failOpen)
            {
                if (nowNs < st.quarantineUntilNs) continue;
                if (st.qBytes > 0 && eOldTs > 0 && nowNs > eOldTs && (nowNs - eOldTs) > stallThreshNs)
                    continue;
            }
            double ew = std::max(0.05, st.evWeight);
            double evDrainUs =
                (static_cast<double>(st.qBytes) + static_cast<double>(m_pktBytes)) / (cRefBPerUs * ew);
            // Eq. (5) relative propagation delay adapted to global minimum EV RTT (no uplink state)
            double evPropGlobal = (st.rttMinUs > gMin) ? (st.rttMinUs - gMin) : 0.0;
            double qEwmaEv = std::max(ref, (st.rttEwmaUs > 0.0 ? st.rttEwmaUs : ref) - evPropGlobal);
            double evDelayGuard = 1.0;
            if (qEwmaEv > m_params.thetaCong * ref)
                evDelayGuard = std::min(4.0, qEwmaEv / ref);
            if (nowNs < st.ecnCooldownUntilNs)
                evDelayGuard *= 1.5;
            if (st.qBytes > 0 && eOldTs > 0 && nowNs > eOldTs)
            {
                double evAge = NsToUs(nowNs - eOldTs);
                if (evAge > 0.5 * m_params.stallMult * ref)
                    evDelayGuard = std::max(evDelayGuard, std::min(8.0, evAge / ref));
            }
            double sc = evPropGlobal + evDrainUs * evDelayGuard;
            if (bestEv < 0 || sc < bestScore - 1e-12)
            {
                bestScore = sc;
                bestEv = static_cast<int>(ev);
            }
        }
    }
    if (bestEv < 0) bestEv = static_cast<int>(m_rrCursor % n);
    m_rrCursor = (static_cast<uint32_t>(bestEv) + 1) % n;
    return recordAndReturn(static_cast<uint16_t>(bestEv));
}

uint16_t
MrcLbSelector::ChooseWcmpPhys()
{
    uint32_t m = static_cast<uint32_t>(m_uplinks.size());
    double sumW = 0.0;
    for (const auto& u : m_uplinks) sumW += u.weight;
    if (sumW <= 0.0) sumW = 1.0;

    int bestUp = 0;
    double bestDef = -1e18;
    for (uint32_t off = 0; off < m; ++off)
    {
        uint32_t idx = (m_uplinkCursor + off) % m;
        m_uplinks[idx].wcmpDeficit += m_uplinks[idx].weight / sumW;
        if (m_uplinks[idx].wcmpDeficit > bestDef + 1e-12)
        {
            bestDef = m_uplinks[idx].wcmpDeficit;
            bestUp = static_cast<int>(idx);
        }
    }
    m_uplinks[bestUp].wcmpDeficit -= 1.0;
    m_uplinkCursor = (static_cast<uint32_t>(bestUp) + 1) % m;

    UplinkState& u = m_uplinks[bestUp];
    uint16_t ev = u.memberEvs[u.innerCursor % u.memberEvs.size()];
    u.innerCursor = (u.innerCursor + 1) % static_cast<uint32_t>(u.memberEvs.size());
    return ev;
}

uint16_t
MrcLbSelector::ChooseDfsInt(uint64_t nowNs, bool retransmit)
{
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    double base = (m_baseRttUs > 0.0) ? m_baseRttUs : 14.0;
    if (nowNs >= m_dfsRttEpochStartNs + UsToNs(std::max(base, 14.0)))
    {
        m_dfsRttEpochStartNs = nowNs;
        m_dfsSwitchesInRtt = 0;
    }

    double wSafe = (m_oooBufCap > 0) ? (0.70 * static_cast<double>(m_oooBufCap)) : 64.0;
    const double thCongUs = 2.0;

    if (m_totalSent < std::min<uint64_t>(n, m_cwndPkts))
    {
        uint16_t ev = static_cast<uint16_t>(m_rrCursor % n);
        m_rrCursor = (ev + 1) % n;
        m_curEv = ev;
        return ev;
    }

    double curInt = m_evs[m_curEv].intQdelayUs;
    double curRtt = (m_evs[m_curEv].rttEwmaUs > 0.0) ? m_evs[m_curEv].rttEwmaUs : base;
    bool curBad = (nowNs < m_evs[m_curEv].quarantineUntilNs) || retransmit;

    if (!curBad && curInt <= thCongUs && curRtt <= base + 3.5)
    {
        return m_curEv;
    }

    int best = -1;
    double bestScore = 1e18;
    for (uint32_t off = 0; off < n; ++off)
    {
        uint32_t ev = (m_rrCursor + off) % n;
        if (nowNs < m_evs[ev].quarantineUntilNs) continue;
        double dCur = (m_evs[m_curEv].rttEwmaUs > 0.0) ? m_evs[m_curEv].rttEwmaUs : base;
        double dEv = (m_evs[ev].rttEwmaUs > 0.0) ? m_evs[ev].rttEwmaUs : base;
        double estSkewPkts = std::fabs(dCur - dEv) * (m_maxNomGbps * 125.0) / static_cast<double>(m_pktBytes);
        double sc = m_evs[ev].intQdelayUs + 0.5 * (static_cast<double>(m_evs[ev].qBytes) / static_cast<double>(m_pktBytes));
        if (!curBad && estSkewPkts > wSafe && m_dfsSwitchesInRtt > 0)
        {
            sc += 100.0;
        }
        if (best < 0 || sc < bestScore - 1e-9)
        {
            bestScore = sc;
            best = static_cast<int>(ev);
        }
    }
    if (best < 0) best = static_cast<int>(m_curEv);
    if (static_cast<uint16_t>(best) != m_curEv)
    {
        m_curEv = static_cast<uint16_t>(best);
        m_dfsSwitchesInRtt++;
    }
    m_rrCursor = (m_curEv + 1) % n;
    return m_curEv;
}

uint16_t
MrcLbSelector::ChooseRepsOfficial(uint64_t nowNs)
{
    (void)nowNs;
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    uint32_t bufSz = static_cast<uint32_t>(m_repsBuf.size());

    if (m_repsExploreCounter > 0)
    {
        m_repsExploreCounter--;
        return static_cast<uint16_t>(RandInt(n));
    }

    if (m_repsFrozen)
    {
        if (m_repsCount == 0) return static_cast<uint16_t>(RandInt(n));
        uint16_t ev = m_repsBuf[m_repsHeadFrozen].ev;
        if (m_repsBuf[m_repsHeadFrozen].isValid && m_repsFresh > 0) m_repsFresh--;
        m_repsBuf[m_repsHeadFrozen].isValid = false;
        m_repsHeadFrozen = (m_repsHeadFrozen + 1) % m_repsCount;
        return static_cast<uint16_t>(ev % n);
    }

    if (m_repsCount == 0 || m_repsFresh == 0)
    {
        return static_cast<uint16_t>(RandInt(n));
    }
    int32_t offset = static_cast<int32_t>(m_repsHead) - static_cast<int32_t>(m_repsFresh);
    if (offset < 0) offset += static_cast<int32_t>(bufSz);
    uint16_t ev = m_repsBuf[static_cast<uint32_t>(offset)].ev;
    m_repsBuf[static_cast<uint32_t>(offset)].isValid = false;
    m_repsFresh--;
    return static_cast<uint16_t>(ev % n);
}

void
MrcLbSelector::RondoMaybeUpdateArcc(uint64_t nowNs)
{
    double baseT = (m_baseRttUs > 0.0) ? m_baseRttUs : 14.0;
    uint64_t tuNs = UsToNs(std::max(baseT, 14.0));
    if (nowNs < m_rondoLastUpdateNs + tuNs) return;
    double dtUs = std::max(1.0, NsToUs(nowNs - m_rondoLastUpdateNs));
    m_rondoLastUpdateNs = nowNs;

    double tPktUs = static_cast<double>(m_pktBytes) / (m_maxNomGbps * 125.0);
    double perEvBdp = std::max(
        1.5, (static_cast<double>(m_bdpBytes) / static_cast<double>(m_pktBytes)) /
                 std::max<double>(1.0, static_cast<double>(m_evs.size())));
    const double tauQUs = std::max(2.5, 10.0 * tPktUs);
    const double q0Pkts = std::min(6.0, std::max(1.5, 0.5 * perEvBdp));
    const double aiStep = std::max(0.25, 0.10 * q0Pkts);

    for (auto& e : m_evs)
    {
        uint32_t acks = e.rondoIntervalAcks;
        e.rondoIntervalAcks = 0;
        uint32_t probeAcks = e.rondoIntervalProbeAcks;
        e.rondoIntervalProbeAcks = 0;
        if (nowNs < e.quarantineUntilNs)
        {
            e.rondoW = 0.25;
            e.rondoProbeAckRate = 0.0;
            continue;
        }
        double inflPkts = static_cast<double>(e.qBytes) / static_cast<double>(m_pktBytes);
        if (acks == 0 && probeAcks == 0 && inflPkts < 0.5) continue;

        // Use per-EV propagation baseline ONLY when corroborated as zero-ECN low-jitter fiber
        // (avoids mistaking standing queues in incast / mixed arrivals for static propagation delay!).
        double eBase = (e.rondoStableMinRttUs > 0.0) ? e.rondoStableMinRttUs : baseT;
        double instRate = static_cast<double>(acks) / dtUs;
        e.rondoAckRate = (e.rondoAckRate == 0.0) ? instRate : (0.65 * e.rondoAckRate + 0.35 * instRate);
        double cP = e.rondoAckRate * eBase;
        double qEst = std::max(0.0, inflPkts - cP);

        if (m_params.rondoMtuRateProbing)
        {
            // Rondo Sec. 4.2.2: combine data ACK rate with surviving low-priority MTU probe ACK arrival rate
            // to directly estimate spare available pipe capacity C_p = (r_data + r_probe) * T_p.
            double instProbeRate = static_cast<double>(probeAcks) / dtUs;
            e.rondoProbeAckRate =
                (e.rondoProbeAckRate == 0.0) ? instProbeRate : (0.50 * e.rondoProbeAckRate + 0.50 * instProbeRate);
            double availRate = e.rondoAckRate + e.rondoProbeAckRate;
            double targetQPkts = std::max(0.35, availRate * tauQUs);
            bool lowDelay = (e.rttEwmaUs <= 0.0 || e.rttEwmaUs <= eBase + tauQUs);
            if (qEst <= targetQPkts && lowDelay)
            {
                e.rondoQMargin = std::min(q0Pkts, e.rondoQMargin + aiStep);
            }
            else
            {
                double excessRatio = lowDelay ? (targetQPkts / std::max(qEst, 1e-6))
                                              : ((eBase + tauQUs) / std::max(e.rttEwmaUs, 1.0));
                double ratio = std::max(0.5, std::min(1.0, excessRatio));
                e.rondoQMargin = std::max(0.10, e.rondoQMargin * ratio);
            }
            double cPAvail = lowDelay ? (availRate * eBase) : cP;
            double bdpPkts = std::max(4.0, static_cast<double>(m_bdpBytes) / static_cast<double>(m_pktBytes));
            double wStar = std::min(bdpPkts, std::max(0.25, cPAvail + e.rondoQMargin));
            e.rondoW = (cPAvail > e.rondoW || qEst > 2.0 * targetQPkts) ? wStar : (0.65 * e.rondoW + 0.35 * wStar);
            continue;
        }

        double targetQPkts = std::max(0.35, e.rondoAckRate * tauQUs);

        bool lowDelay = (e.rttEwmaUs <= 0.0 || e.rttEwmaUs <= eBase + tauQUs);
        if (qEst <= targetQPkts && lowDelay)
        {
            e.rondoQMargin = std::min(q0Pkts, e.rondoQMargin + aiStep);
        }
        else
        {
            double excessRatio = lowDelay ? (targetQPkts / std::max(qEst, 1e-6))
                                          : ((eBase + tauQUs) / std::max(e.rttEwmaUs, 1.0));
            double ratio = std::max(0.5, std::min(1.0, excessRatio));
            e.rondoQMargin = std::max(0.10, e.rondoQMargin * ratio);
        }

        double wStar = std::max(0.25, cP + e.rondoQMargin);
        e.rondoW = (qEst > 2.0 * targetQPkts) ? wStar : (0.65 * e.rondoW + 0.35 * wStar);
    }
    m_rondoInitialized = true;
}

void
MrcLbSelector::PopRondoProbeEvs(uint64_t nowNs, std::vector<uint16_t>& evsOut, uint32_t maxCount)
{
    evsOut.clear();
    if (m_policy != LbPolicy::RONDO || m_evs.empty()) return;
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    double baseT = (m_baseRttUs > 0.0) ? m_baseRttUs : 14.0;
    uint64_t minGapNs = UsToNs(std::max(baseT, 14.0));

    // Probe EVs that are capacity-throttled or idle (avoids flooding already-saturated EVs in W4a/W4c)
    double perEvBdp = std::max(
        1.5, (static_cast<double>(m_bdpBytes) / static_cast<double>(m_pktBytes)) /
                 std::max<double>(1.0, static_cast<double>(n)));
    uint64_t staleNs = UsToNs(std::max(4.0 * baseT, 56.0));
    for (uint32_t scanned = 0; scanned < n && evsOut.size() < maxCount; ++scanned)
    {
        uint32_t idx = (m_rondoProbeCursor + scanned) % n;
        EvState& st = m_evs[idx];
        if (nowNs < st.quarantineUntilNs) continue;
        if (st.rondoLastProbeNs > 0 && nowNs < st.rondoLastProbeNs + minGapNs) continue;
        bool needsProbe = (st.rondoW < 1.15 * perEvBdp) || (st.ackCount == 0) ||
                          (st.lastAckNs > 0 && nowNs > st.lastAckNs + staleNs);
        if (!needsProbe) continue;
        st.rondoLastProbeNs = nowNs;
        evsOut.push_back(static_cast<uint16_t>(idx));
    }
    m_rondoProbeCursor = (m_rondoProbeCursor + maxCount) % n;
    m_rondoLastProbeEpochNs = nowNs;
}

uint16_t
MrcLbSelector::NextRondoMtuProbeEv(uint64_t nowNs)
{
    if (m_evs.empty()) return 0;
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    for (uint32_t off = 0; off < n; ++off)
    {
        uint32_t idx = (m_rondoProbeCursor + off) % n;
        if (nowNs >= m_evs[idx].quarantineUntilNs)
        {
            m_rondoProbeCursor = (idx + 1) % n;
            return static_cast<uint16_t>(idx);
        }
    }
    uint32_t idx = m_rondoProbeCursor % n;
    m_rondoProbeCursor = (idx + 1) % n;
    return static_cast<uint16_t>(idx);
}

uint32_t
MrcLbSelector::RondoTargetCwndBytes(uint32_t minBytes, uint32_t maxBytes) const
{
    if (!m_rondoInitialized)
    {
        return std::max(minBytes, std::min(maxBytes, m_cwndPkts * m_pktBytes));
    }
    double sumW = 0.0;
    for (const auto& e : m_evs) sumW += e.rondoW;
    uint32_t target = static_cast<uint32_t>(std::round(sumW * static_cast<double>(m_pktBytes)));
    return std::max(minBytes, std::min(maxBytes, target));
}

uint16_t
MrcLbSelector::ChooseRondo(uint64_t nowNs)
{
    RondoMaybeUpdateArcc(nowNs);
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    if (m_totalSent < n)
    {
        uint16_t ev = static_cast<uint16_t>(m_rrCursor % n);
        m_rrCursor = (ev + 1) % n;
        return ev;
    }

    double sumW = 0.0;
    for (const auto& e : m_evs)
        if (nowNs >= e.quarantineUntilNs) sumW += e.rondoW;
    double scale = (sumW > 0.0) ? (static_cast<double>(m_cwndPkts) / sumW) : 1.0;

    std::vector<double> openW(n, 0.0);
    double sumOpen = 0.0;
    for (uint32_t i = 0; i < n; ++i)
    {
        if (nowNs < m_evs[i].quarantineUntilNs) continue;
        double wEff = m_evs[i].rondoW * scale;
        double infl = static_cast<double>(m_evs[i].qBytes) / static_cast<double>(m_pktBytes);
        openW[i] = std::max(0.0, wEff - infl);
        sumOpen += openW[i];
    }
    if (sumOpen <= 1e-9)
    {
        for (uint32_t i = 0; i < n; ++i)
        {
            if (nowNs < m_evs[i].quarantineUntilNs) continue;
            openW[i] = std::max(0.05, m_evs[i].rondoW);
            sumOpen += openW[i];
        }
    }
    if (sumOpen <= 1e-9)
    {
        uint16_t ev = static_cast<uint16_t>(m_rrCursor % n);
        m_rrCursor = (ev + 1) % n;
        return ev;
    }

    int best = -1;
    double bestDef = -1e18;
    for (uint32_t off = 0; off < n; ++off)
    {
        uint32_t i = (m_rrCursor + off) % n;
        if (nowNs < m_evs[i].quarantineUntilNs) continue;
        m_evs[i].rondoDeficit += openW[i] / sumOpen;
        if (best < 0 || m_evs[i].rondoDeficit > bestDef + 1e-12)
        {
            bestDef = m_evs[i].rondoDeficit;
            best = static_cast<int>(i);
        }
    }
    if (best < 0) best = static_cast<int>(m_rrCursor % n);
    m_evs[best].rondoDeficit -= 1.0;
    m_rrCursor = (static_cast<uint32_t>(best) + 1) % n;
    return static_cast<uint16_t>(best);
}

uint32_t
MrcLbSelector::PsnSkipForEv(uint16_t ev, uint64_t nowNs) const
{
    if (m_policy != LbPolicy::RONDO || ev >= m_evs.size()) return 0;
    const EvState& ep = m_evs[ev];
    if (ep.fwdEwmaUs <= 0.0 || ep.fwdStableCnt < 2) return 0;

    double sumW = 0.0;
    for (const auto& e : m_evs)
        if (nowNs >= e.quarantineUntilNs) sumW += e.rondoW;
    double scale = (sumW > 0.0) ? (static_cast<double>(m_cwndPkts) / sumW) : 1.0;

    double skipSum = 0.0;
    for (uint32_t j = 0; j < m_evs.size(); ++j)
    {
        if (j == ev || nowNs < m_evs[j].quarantineUntilNs) continue;
        const EvState& ej = m_evs[j];
        if (ej.fwdEwmaUs <= 0.0 || ej.rttEwmaUs <= 0.0) continue;
        double deltaD = ep.fwdEwmaUs - ej.fwdEwmaUs;
        if (deltaD <= 0.5) continue;
        double rateJ = (ej.rondoW * scale) / std::max(ej.rttEwmaUs, 1.0);
        skipSum += rateJ * deltaD;
    }
    uint32_t maxSkip = std::max<uint32_t>(1, m_cwndPkts);
    uint32_t skip = static_cast<uint32_t>(std::floor(std::max(0.0, skipSum)));
    return std::min(skip, maxSkip);
}

uint16_t
MrcLbSelector::ChoosePrime()
{
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    auto nextPrEv = [&]() -> uint16_t {
        uint16_t ev = m_primePerm[m_primeIdx++];
        if (m_primeIdx >= n)
        {
            m_primeIdx = 0;
            for (uint32_t i = n; i > 1; --i)
            {
                std::swap(m_primePerm[i - 1], m_primePerm[RandInt(i)]);
            }
        }
        return ev;
    };

    if (m_primeSentBytes < m_bdpBytes) return nextPrEv();

    uint16_t chosen = 0;
    bool foundClean = false;
    uint16_t bestFallback = 0;
    int32_t minPen = 1000000;
    for (uint32_t tries = 0; tries < n; ++tries)
    {
        uint16_t cand = nextPrEv();
        if (m_evs[cand].primePenalty <= 0)
        {
            chosen = cand;
            foundClean = true;
            break;
        }
        if (m_evs[cand].primePenalty < minPen)
        {
            minPen = m_evs[cand].primePenalty;
            bestFallback = cand;
        }
    }
    if (!foundClean) chosen = bestFallback;

    if (m_totalSent % std::max<uint32_t>(1, n / 4) == 0)
    {
        for (auto& e : m_evs)
            if (e.primePenalty > 0) e.primePenalty--;
    }
    return chosen;
}

bool
MrcLbSelector::PopPendingLapsProbeEv(uint16_t& evOut)
{
    if (m_pendingLapsProbeEv < 0) return false;
    evOut = static_cast<uint16_t>(m_pendingLapsProbeEv);
    m_pendingLapsProbeEv = -1;
    return true;
}

bool
MrcLbSelector::LapsGetCongestionMetrics(uint64_t nowNs, double& maxBaseUs, double& minRealUs) const
{
    // Faithful LAPS (IEEE ToN June 2026 Alg. 2 lines 4-5 & Sec. III-F p.5989):
    //   T = Max { p.baseVal | p in valid paths },  t = Min { p.realVal | p in valid paths }
    // where p.baseVal is initialized from the uncongested transmission delay + 5 packets/switch margin
    // (never poisoned by an initially-queued first ACK!).
    double tPktUs = static_cast<double>(m_pktBytes) / (m_maxNomGbps * 125.0);
    double marginUs = 25.0 * tPktUs;
    double T = 0.0;
    double t = 1e18;
    bool foundReal = false;
    for (const auto& st : m_evs)
    {
        if (nowNs < st.quarantineUntilNs) continue;
        double baseV = (st.lapsBaseValUs > 0.0) ? st.lapsBaseValUs
                                                : ((st.fwdMinUs > 0.0) ? (st.fwdMinUs + marginUs) : 0.0);
        if (baseV > 0.0)
        {
            T = std::max(T, baseV);
        }
        if (st.lapsRealValUs > 0.0)
        {
            t = std::min(t, st.lapsRealValUs);
            foundReal = true;
        }
    }
    if (!foundReal || T <= 0.0) return false;
    maxBaseUs = T;
    minRealUs = t;
    return true;
}

uint16_t
MrcLbSelector::ChooseLaps(uint64_t nowNs)
{
    uint32_t n = static_cast<uint32_t>(m_evs.size());
    for (uint32_t off = 0; off < n; ++off)
    {
        uint32_t ev = (m_rrCursor + off) % n;
        if (m_evs[ev].ackCount == 0 && m_evs[ev].qBytes == 0)
        {
            m_rrCursor = (ev + 1) % n;
            return static_cast<uint16_t>(ev);
        }
    }

    // Faithful LAPS (IEEE ToN June 2026 Alg. 1 lines 5-8 & Sec. III-H p.5991):
    // Find genuinely stale PIT entries (> 2 * realVal + 2 * rrCycleUs, or overdue in-flight packet > 2 * realVal),
    // pick ONE random stale path to actively probe, and double realVal + reset time for that probed path.
    // Adding 2 * n * tPktUs prevents false timeouts under k=32 EVs / 4KB MTU (where one RR pass takes 10.2us),
    // while reducing smoothly to 2 * realVal for small k (e.g. k=8, 1KB -> 0.64us).
    double tPktUs = static_cast<double>(m_pktBytes) / (m_maxNomGbps * 125.0);
    double rrCycleUs = static_cast<double>(n) * tPktUs;
    std::vector<uint16_t> outdated;
    for (uint32_t ev = 0; ev < n; ++ev)
    {
        const EvState& st = m_evs[ev];
        if (nowNs < st.quarantineUntilNs) continue;
        if (st.lapsRealValUs > 0.0 && st.lapsLastUpdateNs > 0)
        {
            uint64_t ageLimitNs = UsToNs(std::max(2.0 * st.lapsRealValUs + 2.0 * rrCycleUs, 10.0));
            bool recentInFlight = (st.inflightHead != nullptr && nowNs >= st.inflightHead->sentNs &&
                                   (nowNs - st.inflightHead->sentNs) <= UsToNs(std::max(2.0 * st.lapsRealValUs, 10.0)));
            if (!recentInFlight && nowNs > st.lapsLastUpdateNs + ageLimitNs)
            {
                outdated.push_back(static_cast<uint16_t>(ev));
            }
        }
    }
    if (!outdated.empty() && m_pendingLapsProbeEv < 0)
    {
        uint16_t chosenOut = outdated[RandInt(static_cast<uint32_t>(outdated.size()))];
        m_pendingLapsProbeEv = static_cast<int32_t>(chosenOut);
        m_evs[chosenOut].lapsRealValUs = std::min(m_evs[chosenOut].lapsRealValUs * 2.0, 2000.0);
        m_evs[chosenOut].lapsLastUpdateNs = nowNs;
    }

    // Softmax spraying strictly on real-time ONE-WAY path delay (Eq. 1, ToN 2026 p.5988)
    double minD = 1e18;
    for (uint32_t ev = 0; ev < n; ++ev)
    {
        if (nowNs < m_evs[ev].quarantineUntilNs) continue;
        if (m_evs[ev].lapsRealValUs > 0.0 && m_evs[ev].lapsRealValUs < minD)
            minD = m_evs[ev].lapsRealValUs;
    }
    if (minD >= 1e17)
    {
        uint16_t ev = static_cast<uint16_t>(m_rrCursor % n);
        m_rrCursor = (ev + 1) % n;
        return ev;
    }
    const double beta = (m_params.lapsBeta > 0.0) ? m_params.lapsBeta : 0.15;
    std::vector<double> probs(n, 0.0);
    double total = 0.0;
    for (uint32_t ev = 0; ev < n; ++ev)
    {
        if (nowNs < m_evs[ev].quarantineUntilNs) continue;
        double d = (m_evs[ev].lapsRealValUs > 0.0) ? m_evs[ev].lapsRealValUs : minD;
        double val = std::exp(-beta * std::min(d - minD, 60.0));
        probs[ev] = val;
        total += val;
    }
    if (total <= 0.0) return static_cast<uint16_t>(m_rrCursor % n);
    double draw = RandUnit() * total;
    double cum = 0.0;
    for (uint32_t ev = 0; ev < n; ++ev)
    {
        cum += probs[ev];
        if (draw <= cum) return static_cast<uint16_t>(ev);
    }
    return static_cast<uint16_t>(n - 1);
}

uint16_t
MrcLbSelector::ChooseForPacket(uint64_t nowNs, bool retransmit)
{
    switch (m_policy)
    {
    case LbPolicy::PRB_TAG:
    case LbPolicy::PRB_TAG_PRELOADED:
    case LbPolicy::PRB_TAG_STATIC:
    case LbPolicy::PRB_TAG_NOCAP:
    case LbPolicy::PRB_TAG_ONLINE:
        return ChoosePrbTag(nowNs);
    case LbPolicy::PRB_EV_ONLY:
        return ChoosePrbEvOnly(nowNs);
    case LbPolicy::WCMP_PHYS:
        return ChooseWcmpPhys();
    case LbPolicy::DFS_INT:
        return ChooseDfsInt(nowNs, retransmit);
    case LbPolicy::REPS_OFFICIAL:
        return ChooseRepsOfficial(nowNs);
    case LbPolicy::RONDO:
        return ChooseRondo(nowNs);
    case LbPolicy::PRIME:
        return ChoosePrime();
    case LbPolicy::LAPS_JOINT:
        return ChooseLaps(nowNs);
    case LbPolicy::RR_FIXED:
    {
        uint16_t ev = static_cast<uint16_t>(m_rrCursor % m_evs.size());
        m_rrCursor = (ev + 1) % static_cast<uint32_t>(m_evs.size());
        return ev;
    }
    case LbPolicy::CONGA_TAG:
    case LbPolicy::LETFLOW:
    case LbPolicy::CONWEAVE:
        // Switch-side LB selects path at TxToR; host uses fixed single EV
        return 0;
    }
    return 0;
}

} // namespace ns3
