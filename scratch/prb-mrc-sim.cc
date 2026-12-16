#include "ns3/command-line.h"
#include "ns3/mrc-topology.h"
#include "ns3/rng-seed-manager.h"
#include "ns3/simulator.h"

#include <iostream>
#include <stdexcept>

using namespace ns3;

int
main(int argc, char* argv[])
{
    SimConfig cfg;

    CommandLine cmd(__FILE__);
    cmd.AddValue("nodes", "Number of hosts (128 or 432)", cfg.nodes);
    cmd.AddValue("tiers", "Topology tiers (2=Leaf-Spine, 3=Fat-Tree)", cfg.tiers);
    cmd.AddValue("linkGbps", "Nominal link speed in Gbps", cfg.linkGbps);
    cmd.AddValue("hopLatencyUs", "Per-hop wire propagation delay in us", cfg.hopLatencyUs);
    cmd.AddValue("mtu", "MTU payload bytes", cfg.mtu);
    cmd.AddValue("paths", "Number of entropy values (EVs)", cfg.paths);
    cmd.AddValue("queuePkts", "Fabric switch port buffer in packets", cfg.queuePkts);
    cmd.AddValue("torDownQueuePkts", "ToR downlink buffer in packets", cfg.torDownQueuePkts);
    cmd.AddValue("ecnThreshFrac", "ECN threshold fraction if ecnThreshPkts==0", cfg.ecnThreshFrac);
    cmd.AddValue("ecnThreshPkts", "ECN threshold in packets (0=use fraction)", cfg.ecnThreshPkts);
    cmd.AddValue("cwnd", "Fixed window size in packets (CcMode::FIXED only)", cfg.cwndPkts);
    cmd.AddValue("ccInitCwnd", "Elastic CC initial window in packets", cfg.ccInitCwndPkts);
    cmd.AddValue("ccMaxCwnd", "Elastic CC max window in packets", cfg.ccMaxCwndPkts);
    cmd.AddValue("bdpBytes", "Nominal BDP in bytes (0=auto-compute exact physical 1-BDP from topology)", cfg.bdpBytes);
    cmd.AddValue("oooBufCap", "Receiver reorder bitmap width B in packets", cfg.oooBufCap);
    cmd.AddValue("mrcMpr", "Enable strict OCP MRC sender MPR gate", cfg.mprEnabled);
    cmd.AddValue("mprPkts", "Sender MPR cap in packets (0=bind to oooBufCap)", cfg.mprPkts);
    cmd.AddValue("oooSilentDrop", "Responder Sec.6.3.1 silent drop (-1=follow mrcMpr, 0=off, 1=on)", cfg.oooSilentDropMode);
    cmd.AddValue("minRtoUs", "Minimum RTO in microseconds", cfg.minRtoUs);
    cmd.AddValue("rtoBackoffCapUs", "Maximum RTO backoff cap in microseconds", cfg.rtoBackoffCapUs);
    cmd.AddValue("endUs", "Simulation stop time in microseconds", cfg.endUs);
    cmd.AddValue("seed", "Global random seed", cfg.seed);
    cmd.AddValue("aspraySeed", "Deterministic ECMP/selector seed", cfg.aspraySeed);
    cmd.AddValue("policy", "Load-balancing policy name", cfg.policyName);
    cmd.AddValue("scenario", "Network impairment scenario (strict whitelist)", cfg.scenario);
    cmd.AddValue("ccMode", "Congestion control mode (nscc|swift|dcqcn|laps|fixed)", cfg.ccModeName);
    cmd.AddValue("blackholeMode", "Blackhole semantics (full|data_only)", cfg.blackholeMode);
    cmd.AddValue("faultPlacement", "Fault link placement (stratified|clustered|fixed)", cfg.faultPlacement);
    cmd.AddValue("faultJitter", "Randomize dynamic fault trigger timestamps per seed (0|1)", cfg.faultJitter);
    cmd.AddValue("faultTriggerUs", "Explicit dynamic fault trigger timestamp in us (0=default jittered)", cfg.faultTriggerUs);
    cmd.AddValue("onlineCacheMode", "Zero-prior online tag cache scope (off|qp|nic)", cfg.onlineCacheMode);
    cmd.AddValue("workload", "Workload driver (matrix|ai_collective_barrier)", cfg.workload);
    cmd.AddValue("collectiveGroupSize", "GPUs per cross-ToR collective group (W4b)", cfg.collectiveGroupSize);
    cmd.AddValue("collectiveA2aBytes", "Per-peer flow bytes in All-to-All phase (W4b)", cfg.collectiveA2aBytes);
    cmd.AddValue("collectiveRingChunkBytes", "Per-step chunk bytes in Ring AllReduce phase (W4b)", cfg.collectiveRingChunkBytes);
    cmd.AddValue("tm", "Traffic matrix file path (when workload=matrix)", cfg.tmFile);
    cmd.AddValue("prbAlpha", "PRB-Tag EWMA alpha", cfg.prbParams.alpha);
    cmd.AddValue("prbThetaCong", "PRB-Tag queuing-RTT congestion threshold", cfg.prbParams.thetaCong);
    cmd.AddValue("prbBetaRec", "PRB-Tag additive recovery step", cfg.prbParams.betaRec);
    cmd.AddValue("prbStallMult", "PRB-Tag sub-RTO stall multiplier", cfg.prbParams.stallMult);
    cmd.AddValue("prbQMult", "PRB-Tag initial quarantine multiplier", cfg.prbParams.qMult);
    cmd.AddValue("prbIncastThresh", "PRB-Tag 32-ACK incast guard threshold", cfg.prbParams.incastThresh);
    cmd.AddValue("prbDecoupleRate", "Decouple 2-bit maxWeight ceiling from queuing ratio (0|1)", cfg.prbParams.decoupleRate);
    cmd.AddValue("prbFastPathMode", "PRB-Tag send fast-path mode (legacy|exact_o1|hw_o1)", cfg.prbFastPathMode);
    cmd.AddValue("prbDynamicRebind", "Enable monotone send-ts guarded dynamic ECMP EV->port rebinding (0|1)", cfg.prbParams.dynamicRebind);
    cmd.AddValue("prbAdvanceObsOnMatch", "Advance t_e^{obs} on same-port receipts to prevent A->B->A rollback (0|1)", cfg.prbParams.advanceObsOnMatch);
    cmd.AddValue("prbUseTxSeq", "Enable per-QP monotonic tx_seq tie-breaking in (t_send, tx_seq) ordering (0|1)", cfg.prbParams.useTxSeq);
    cmd.AddValue("prbDisableTier2", "Ablation: keep 1-B feedback + Level-1 + CC, disable Level-2 intra-port EV control (0|1)", cfg.prbParams.disableTier2);
    cmd.AddValue("prbSendTsLiveness", "Require sibling lastAckSendTsNs > rtoSentNs for co-uplink liveness (0|1)", cfg.prbParams.sendTsLiveness);
    cmd.AddValue("lapsBeta", "LAPS Softmax inverse temperature beta (1/us)", cfg.prbParams.lapsBeta);
    cmd.AddValue("ecmpRemapUs", "Trigger mid-run switch ECMP member rehash at timestamp (us, 0=off)", cfg.ecmpRemapUs);
    cmd.AddValue("ecmpRemapSchedule", "Comma-separated ECMP remap timestamps in us (e.g. 120,160,200)", cfg.ecmpRemapSchedule);
    cmd.AddValue("ecmpRemapPattern", "ECMP remap seed pattern (aba|cycle)", cfg.ecmpRemapPattern);
    cmd.AddValue("revAckDelayUs", "Extra reverse-path ACK queuing delay (us, 0=off)", cfg.revAckDelayUs);
    cmd.AddValue("revAckDelayStartUs", "Start timestamp for reverse-path ACK delay spike (us, 0=always)", cfg.revAckDelayStartUs);
    cmd.AddValue("sackEveryK", "Threshold-triggered coalesced SACK interval (1=per-packet)", cfg.sackEveryK);
    cmd.AddValue("sackDelayUs", "Max coalesced SACK flush timer (us)", cfg.sackDelayUs);
    cmd.AddValue("coldAckReq", "Set 1-bit immediate ACK request while unbound EVs remain (0|1)", cfg.coldAckReq);
    cmd.AddValue("rondoProbeMode", "Rondo low-priority probing mode (periodic_64b|mtu_rate|mtu_trigger)", cfg.rondoProbeMode);
    cmd.AddValue("rondoProbeQMax", "Switch probe queue drop threshold (pkts) in mtu_rate/mtu_trigger mode", cfg.rondoProbeQMax);
    cmd.Parse(argc, argv);
    cfg.prbParams.fastPathMode = ParseFastPathMode(cfg.prbFastPathMode);
    cfg.prbParams.rondoMtuRateProbing = (cfg.rondoProbeMode == "mtu_rate" || cfg.rondoProbeMode == "mtu_trigger");
    cfg.prbParams.rondoMtuTriggerProbing = (cfg.rondoProbeMode == "mtu_trigger");

    // Resolve independent oooSilentDropMode without clobbering explicit user override
    if (cfg.oooSilentDropMode < 0)
    {
        cfg.oooSilentDrop = cfg.mprEnabled;
    }
    else if (cfg.oooSilentDropMode == 0 || cfg.oooSilentDropMode == 1)
    {
        cfg.oooSilentDrop = (cfg.oooSilentDropMode == 1);
    }
    else
    {
        throw std::invalid_argument("Invalid --oooSilentDrop (expected -1, 0, or 1)");
    }

    if (cfg.mprEnabled && cfg.mprPkts == 0)
    {
        cfg.mprPkts = cfg.oooBufCap;
    }

    RngSeedManager::SetSeed(static_cast<uint32_t>(cfg.seed));
    RngSeedManager::SetRun(1);

    MrcTopology topo(cfg);
    topo.Build();
    topo.ApplyScenario();

    if (cfg.workload == "ai_collective_barrier")
    {
        topo.InstallBarrierAiCollectives();
    }
    else
    {
        auto flows = MrcTopology::LoadTrafficMatrix(cfg.tmFile, cfg.nodes);
        topo.InstallFlows(flows);
    }

    Simulator::Stop(MicroSeconds(cfg.endUs));
    Simulator::Run();
    topo.PrintResults();
    Simulator::Destroy();
    return 0;
}
