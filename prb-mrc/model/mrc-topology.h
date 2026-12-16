#ifndef MRC_TOPOLOGY_H
#define MRC_TOPOLOGY_H

#include "mrc-lb-selector.h"
#include "mrc-net-device.h"
#include "mrc-switch.h"
#include "mrc-transport.h"

#include "ns3/node-container.h"

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace ns3
{

struct SimConfig
{
    uint32_t nodes = 128;
    uint32_t tiers = 3;
    double linkGbps = 100.0;
    double hopLatencyUs = 1.0;
    uint32_t mtu = 4000;
    uint32_t paths = 32;
    uint32_t queuePkts = 200;
    uint32_t torDownQueuePkts = 1000;
    double ecnThreshFrac = 0.20;
    uint32_t ecnThreshPkts = 15; // if > 0 overrides fraction on fabric links
    uint32_t cwndPkts = 50;      // Used ONLY in CcMode::FIXED
    uint32_t ccInitCwndPkts = 16;
    uint32_t ccMaxCwndPkts = 64;
    uint64_t bdpBytes = 0;       // 0 = auto-compute exact physical 1-BDP from topology RTT * linkGbps
    uint32_t oooBufCap = 64;
    bool mprEnabled = true;
    uint32_t mprPkts = 0;        // 0 = bind to oooBufCap (OCP MRC MPR = B)
    int32_t oooSilentDropMode = -1; // -1 = follow mprEnabled, 0 = force false, 1 = force true
    bool oooSilentDrop = true;   // Resolved effective value after argument parsing
    uint32_t minRtoUs = 200;
    uint32_t rtoBackoffCapUs = 2000;
    uint32_t endUs = 30000;
    uint64_t seed = 13;
    uint64_t aspraySeed = 1000016;
    std::string policyName = "prb_tag";
    std::string scenario = "symmetric";
    std::string ccModeName = "nscc";
    std::string blackholeMode = "full";        // full | data_only
    std::string faultPlacement = "stratified"; // stratified | clustered | fixed
    bool faultJitter = true;                   // Randomize dynamic fault trigger timestamps per seed
    uint32_t faultTriggerUs = 0;               // If > 0, explicit dynamic fault trigger timestamp (us)
    std::string onlineCacheMode = "off";       // off | qp | nic (zero-prior online cache scope)
    std::string prbFastPathMode = "exact_o1";  // legacy | exact_o1 | hw_o1
    std::string workload = "matrix";           // matrix | ai_collective_barrier
    uint32_t collectiveGroupSize = 16;         // GPUs per cross-ToR collective group
    uint64_t collectiveA2aBytes = 128000;      // Bytes per peer in All-to-All (15*128KB = 1.92MB/GPU)
    uint64_t collectiveRingChunkBytes = 64000; // Bytes per Ring step (30*64KB = 1.92MB/GPU)
    uint32_t ecmpRemapUs = 0;                  // If > 0, trigger mid-run switch ECMP member rehash at t=ecmpRemapUs
    std::string ecmpRemapSchedule;             // Optional comma-separated remap timestamps in us (e.g. "120,160,200")
    std::string ecmpRemapPattern = "aba";      // "aba" (A->B->A->B...) or "cycle" (A->B->C->D...)
    double revAckDelayUs = 0.0;                // Extra reverse-path ACK queuing delay (us)
    uint32_t revAckDelayStartUs = 0;           // Activation timestamp for reverse ACK delay spike (us)
    uint32_t sackEveryK = 1;                   // Threshold-triggered coalesced SACK interval (1=per-packet)
    uint32_t sackDelayUs = 10;                 // Max coalesced SACK flush timer (us)
    bool coldAckReq = false;                   // Request immediate ACK while unbound EVs remain
    std::string rondoProbeMode = "periodic_64b"; // periodic_64b | mtu_rate (Rondo Sec. 4.2.2 MTU gap-filling)
    uint32_t rondoProbeQMax = 4;               // Switch low-priority probe queue drop threshold in mtu_rate mode
    std::string tmFile;
    PrbParams prbParams;
};

struct FlowSpec
{
    uint16_t src = 0;
    uint16_t dst = 1;
    uint32_t flowId = 1;
    double startUs = 0.0;
    uint64_t sizeBytes = 3584000;
};

class MrcTopology
{
  public:
    friend struct PrbMrcTestAccessor;
    explicit MrcTopology(const SimConfig& cfg);
    void Build();
    void ApplyScenario();
    void InstallFlows(const std::vector<FlowSpec>& flows);
    void InstallBarrierAiCollectives();
    void PrintResults() const;

    double GetBaseRttUs() const { return m_baseRttUs; }
    uint64_t GetTrueBdpBytes() const { return m_trueBdpBytes; }
    uint64_t GetEffectiveBdpBytes() const { return m_effBdpBytes; }

    static std::vector<FlowSpec> LoadTrafficMatrix(const std::string& path, uint32_t expectedNodes);

  private:
    struct LinkPair
    {
        Ptr<MrcNetDevice> devA;
        Ptr<MrcNetDevice> devB;
        Ptr<MrcChannel> ch;
        uint32_t idxA = 0;
        uint32_t idxB = 0;
    };

    struct BarrierStep
    {
        std::vector<Ptr<MrcSender>> senders;
        std::set<uint32_t> activeFlowIds;
        double startUs = 0.0;
        double endUs = 0.0;
    };

    struct BarrierGroupState
    {
        uint32_t groupId = 0;
        std::vector<BarrierStep> steps;
        uint32_t curStep = 0;
        uint32_t completedSteps = 0;
        double startUs = -1.0;
        double endUs = 0.0;
        bool done = false;
    };

    struct BarrierPhaseState
    {
        uint32_t phaseId = 0;
        std::string kind;
        uint32_t stepsPerGroup = 0;
        uint32_t totalFlows = 0;
        uint32_t remainingGroups = 0;
        double startUs = -1.0;
        double endUs = 0.0;
        std::vector<BarrierGroupState> groups;
    };

    struct FlowBarrierOwner
    {
        uint32_t phaseIdx = 0;
        uint32_t groupIdx = 0;
        uint32_t stepIdx = 0;
    };

    LinkPair ConnectNodes(Ptr<Node> nodeA,
                          Ptr<Node> nodeB,
                          DataRate rate,
                          Time delay,
                          uint64_t maxBytesA,
                          uint64_t ecnBytesA,
                          bool swPortA,
                          bool srcTorUpA,
                          uint8_t localPortA,
                          uint64_t maxBytesB,
                          uint64_t ecnBytesB,
                          bool swPortB,
                          bool srcTorUpB,
                          uint8_t localPortB);

    void ComputeLocalUplinkProps(uint16_t srcHost,
                                 uint16_t dstHost,
                                 std::vector<uint32_t>& uplinkIds,
                                 std::vector<double>& localGbps) const;
    void ComputeLapsBaseDelays(uint16_t srcHost,
                               uint16_t dstHost,
                               std::vector<double>& baseValUs,
                               double& probeSerialCompUs) const;

    std::vector<bool> SelectFaultedLinks(const std::vector<LinkPair>& links,
                                         bool isTorAgg,
                                         double frac,
                                         uint32_t& minPerSw,
                                         uint32_t& maxPerSw) const;

    Ptr<MrcSender> CreateFlowPair(const FlowSpec& f, bool startOnDemand);
    void LaunchBarrierPhase(uint32_t phaseIdx);
    void LaunchGroupStep(uint32_t phaseIdx, uint32_t groupIdx, uint32_t stepIdx);
    void OnBarrierFlowDone(uint32_t flowId, double endUs);

    SimConfig m_cfg;
    LbPolicy m_policy{LbPolicy::PRB_TAG};
    CcMode m_ccMode{CcMode::NSCC};
    SwitchLbMode m_swLbMode{SwitchLbMode::ECMP};
    BlackholeMode m_bhMode{BlackholeMode::FULL_LINK_DOWN};

    uint32_t m_k{8};
    uint32_t m_hostsPerTor{4};
    uint32_t m_torsPerPod{4};
    uint32_t m_aggsPerPod{4};
    uint32_t m_numPods{8};
    uint32_t m_numTors{32};
    uint32_t m_numAggs{32};
    uint32_t m_numCores{16};

    double m_baseRttUs{13.98};
    uint64_t m_trueBdpBytes{174768};
    uint64_t m_effBdpBytes{174768};

    NodeContainer m_hostNodes;
    NodeContainer m_torNodes;
    NodeContainer m_aggNodes;
    NodeContainer m_coreNodes;

    std::vector<Ptr<MrcHost>> m_hosts;
    std::vector<Ptr<MrcSwitch>> m_tors;
    std::vector<Ptr<MrcSwitch>> m_aggs;
    std::vector<Ptr<MrcSwitch>> m_cores;

    // Indexed fabric link lists for exact scenario impairment injection
    std::vector<LinkPair> m_torAggLinks;  // (tor, agg)
    std::vector<LinkPair> m_aggCoreLinks; // (agg, core)
    std::vector<Ptr<MrcNetDevice>> m_allSwitchPorts;

    std::vector<Ptr<MrcSender>> m_senders;
    std::vector<Ptr<MrcReceiver>> m_receivers;

    // True event-driven BarrierCoordinator state (per-group independent Ring micro-barriers
    // + global inter-phase barriers + strict flowId ownership verification)
    bool m_barrierMode{false};
    std::vector<BarrierPhaseState> m_barrierPhases;
    std::unordered_map<uint32_t, FlowBarrierOwner> m_flowBarrierOwner;
    uint32_t m_curBarrierPhase{0};

    // Ground-truth physical source-ToR uplink down intervals: (torId, localPort) -> (startNs, endNs)
    std::map<std::pair<uint32_t, uint32_t>, std::pair<uint64_t, uint64_t>> m_downSrcPorts;
    // Ground-truth ECMP seed epochs: (startNs, ecmpSeed)
    std::vector<std::pair<uint64_t, uint64_t>> m_ecmpEpochs;
};

} // namespace ns3

#endif // MRC_TOPOLOGY_H
