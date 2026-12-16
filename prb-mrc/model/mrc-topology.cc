#include "mrc-topology.h"

#include "ns3/simulator.h"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace ns3
{

MrcTopology::MrcTopology(const SimConfig& cfg)
    : m_cfg(cfg)
{
    m_policy = MrcLbSelector::ParsePolicy(cfg.policyName);
    m_ccMode = ParseCcMode(cfg.ccModeName);
    if (m_policy == LbPolicy::LETFLOW)
        m_swLbMode = SwitchLbMode::LETFLOW;
    else if (m_policy == LbPolicy::CONGA_TAG)
        m_swLbMode = SwitchLbMode::CONGA;
    else if (m_policy == LbPolicy::CONWEAVE)
        m_swLbMode = SwitchLbMode::CONWEAVE;
    else
        m_swLbMode = SwitchLbMode::ECMP;

    if (cfg.blackholeMode == "full")
        m_bhMode = BlackholeMode::FULL_LINK_DOWN;
    else if (cfg.blackholeMode == "data_only")
        m_bhMode = BlackholeMode::DATA_ONLY;
    else
        throw std::invalid_argument("Unknown blackholeMode (expected full|data_only): " + cfg.blackholeMode);

    if (cfg.faultPlacement != "stratified" && cfg.faultPlacement != "clustered" && cfg.faultPlacement != "fixed")
    {
        throw std::invalid_argument("Unknown faultPlacement (expected stratified|clustered|fixed): " +
                                    cfg.faultPlacement);
    }

    if (cfg.workload != "matrix" && cfg.workload != "ai_collective_barrier")
    {
        throw std::invalid_argument("Unknown workload (expected matrix|ai_collective_barrier): " + cfg.workload);
    }

    if (cfg.tiers == 3)
    {
        uint32_t k = 2;
        while ((k * k * k) / 4 < cfg.nodes) k += 2;
        if ((k * k * k) / 4 != cfg.nodes)
        {
            throw std::invalid_argument("Unsupported 3-tier Fat-Tree node count");
        }
        m_k = k;
        m_numPods = k;
        m_hostsPerTor = k / 2;
        m_torsPerPod = k / 2;
        m_aggsPerPod = k / 2;
        m_numTors = (k * k) / 2;
        m_numAggs = (k * k) / 2;
        m_numCores = (k * k) / 4;
    }
    else if (cfg.tiers == 2)
    {
        uint32_t k = 2;
        while ((k * k) / 2 < cfg.nodes) k += 2;
        if ((k * k) / 2 != cfg.nodes)
        {
            throw std::invalid_argument("Unsupported 2-tier Leaf-Spine node count");
        }
        m_k = k;
        m_numPods = 1;
        m_hostsPerTor = k / 2;
        m_torsPerPod = k;
        m_aggsPerPod = k / 2;
        m_numTors = k;
        m_numAggs = k / 2;
        m_numCores = 0;
    }
    else
    {
        throw std::invalid_argument("Only 2-tier or 3-tier topologies supported");
    }
}

MrcTopology::LinkPair
MrcTopology::ConnectNodes(Ptr<Node> nodeA,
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
                          uint8_t localPortB)
{
    Ptr<MrcNetDevice> devA = CreateObject<MrcNetDevice>();
    Ptr<MrcNetDevice> devB = CreateObject<MrcNetDevice>();
    devA->SetMtu(static_cast<uint16_t>(m_cfg.mtu));
    devB->SetMtu(static_cast<uint16_t>(m_cfg.mtu));
    devA->ConfigurePort(rate, maxBytesA, ecnBytesA, swPortA, srcTorUpA, localPortA, m_cfg.linkGbps, true, true);
    devB->ConfigurePort(rate, maxBytesB, ecnBytesB, swPortB, srcTorUpB, localPortB, m_cfg.linkGbps, true, true);
    if (swPortA) devA->SetProbeQueueLimitPkts(m_cfg.rondoProbeQMax);
    if (swPortB) devB->SetProbeQueueLimitPkts(m_cfg.rondoProbeQMax);
    nodeA->AddDevice(devA);
    nodeB->AddDevice(devB);

    Ptr<MrcChannel> ch = CreateObject<MrcChannel>();
    ch->Attach(devA, devB, delay);

    if (swPortA) m_allSwitchPorts.push_back(devA);
    if (swPortB) m_allSwitchPorts.push_back(devB);

    return LinkPair{devA, devB, ch, 0, 0};
}

void
MrcTopology::Build()
{
    m_hostNodes.Create(m_cfg.nodes);
    m_torNodes.Create(m_numTors);
    m_aggNodes.Create(m_numAggs);
    if (m_numCores > 0) m_coreNodes.Create(m_numCores);

    double pktWire = static_cast<double>(m_cfg.mtu + MrcHeader::HEADER_BYTES);
    double ackWire = static_cast<double>(MrcHeader::HEADER_BYTES);
    uint64_t linkBps = static_cast<uint64_t>(std::round(m_cfg.linkGbps * 1e9));
    DataRate rate(linkBps);
    Time hopDelay = NanoSeconds(static_cast<uint64_t>(std::round(m_cfg.hopLatencyUs * 1000.0)));

    uint64_t fabricMaxBytes = static_cast<uint64_t>(m_cfg.queuePkts) * static_cast<uint64_t>(pktWire);
    uint64_t torDownMaxBytes = static_cast<uint64_t>(m_cfg.torDownQueuePkts) * static_cast<uint64_t>(pktWire);
    uint64_t fabricEcnBytes = (m_cfg.ecnThreshPkts > 0)
                                  ? (static_cast<uint64_t>(m_cfg.ecnThreshPkts) * static_cast<uint64_t>(pktWire))
                                  : static_cast<uint64_t>(std::round(m_cfg.ecnThreshFrac * static_cast<double>(fabricMaxBytes)));
    uint64_t torDownEcnBytes = fabricEcnBytes;

    // Exact unloaded physical base RTT and true 1-BDP derived from topology
    uint32_t hopsOneWay = (m_cfg.tiers == 3) ? 6u : 4u;
    double dataSerUs = (pktWire * 8.0) / (m_cfg.linkGbps * 1e3);
    double ackSerUs = (ackWire * 8.0) / (m_cfg.linkGbps * 1e3);
    m_baseRttUs = 2.0 * hopsOneWay * m_cfg.hopLatencyUs + hopsOneWay * (dataSerUs + ackSerUs);
    m_trueBdpBytes = static_cast<uint64_t>(std::round(m_baseRttUs * m_cfg.linkGbps * 125.0));
    m_effBdpBytes = (m_cfg.bdpBytes > 0) ? m_cfg.bdpBytes : m_trueBdpBytes;

    uint32_t effMpr = (m_cfg.mprEnabled) ? ((m_cfg.mprPkts > 0) ? m_cfg.mprPkts : m_cfg.oooBufCap) : 0u;
    std::cout << std::fixed << std::setprecision(3)
              << "NS3_TOPO_META nodes " << m_cfg.nodes
              << " tiers " << m_cfg.tiers
              << " link_gbps " << m_cfg.linkGbps
              << " hop_us " << m_cfg.hopLatencyUs
              << " base_rtt_us " << m_baseRttUs
              << " true_bdp_bytes " << m_trueBdpBytes
              << " eff_bdp_bytes " << m_effBdpBytes
              << " mpr_pkts " << effMpr
              << " ooo_cap " << m_cfg.oooBufCap
              << " silent_drop " << (m_cfg.oooSilentDrop ? 1 : 0)
              << " init_cwnd_pkts " << ((m_ccMode == CcMode::FIXED) ? m_cfg.cwndPkts : m_cfg.ccInitCwndPkts)
              << " max_cwnd_pkts " << ((m_ccMode == CcMode::FIXED) ? m_cfg.cwndPkts : m_cfg.ccMaxCwndPkts)
              << std::endl;

    m_tors.resize(m_numTors);
    for (uint32_t t = 0; t < m_numTors; ++t)
    {
        m_tors[t] = CreateObject<MrcSwitch>();
        m_tors[t]->ConfigureTopology(SwitchTier::TOR, t, m_cfg.tiers, m_hostsPerTor,
                                     m_torsPerPod, m_aggsPerPod, m_numTors, m_numAggs,
                                     m_numCores, m_cfg.aspraySeed, m_swLbMode, m_baseRttUs);
        m_torNodes.Get(t)->AggregateObject(m_tors[t]);
    }
    m_aggs.resize(m_numAggs);
    for (uint32_t a = 0; a < m_numAggs; ++a)
    {
        m_aggs[a] = CreateObject<MrcSwitch>();
        m_aggs[a]->ConfigureTopology(SwitchTier::AGG, a, m_cfg.tiers, m_hostsPerTor,
                                     m_torsPerPod, m_aggsPerPod, m_numTors, m_numAggs,
                                     m_numCores, m_cfg.aspraySeed, m_swLbMode, m_baseRttUs);
        m_aggNodes.Get(a)->AggregateObject(m_aggs[a]);
    }
    m_cores.resize(m_numCores);
    for (uint32_t c = 0; c < m_numCores; ++c)
    {
        m_cores[c] = CreateObject<MrcSwitch>();
        m_cores[c]->ConfigureTopology(SwitchTier::CORE, c, m_cfg.tiers, m_hostsPerTor,
                                      m_torsPerPod, m_aggsPerPod, m_numTors, m_numAggs,
                                      m_numCores, m_cfg.aspraySeed, m_swLbMode, m_baseRttUs);
        m_coreNodes.Get(c)->AggregateObject(m_cores[c]);
    }

    // 1. Connect Hosts <-> ToR Switches
    m_hosts.resize(m_cfg.nodes);
    for (uint32_t t = 0; t < m_numTors; ++t)
    {
        for (uint32_t h = 0; h < m_hostsPerTor; ++h)
        {
            uint32_t hostId = t * m_hostsPerTor + h;
            LinkPair lp = ConnectNodes(m_hostNodes.Get(hostId),
                                       m_torNodes.Get(t),
                                       rate,
                                       hopDelay,
                                       0, 0, false, false, 0,                             // Host NIC (unbounded feeder)
                                       torDownMaxBytes, torDownEcnBytes, true, false, h); // ToR downlink
            m_tors[t]->AddDownPort(lp.devB);
            m_hosts[hostId] = CreateObject<MrcHost>();
            m_hosts[hostId]->Configure(static_cast<uint16_t>(hostId), lp.devA, rate, m_cfg.mtu);
            m_hostNodes.Get(hostId)->AggregateObject(m_hosts[hostId]);
        }
    }

    // 2. Connect ToR <-> Agg (3-tier) or Leaf <-> Spine (2-tier)
    for (uint32_t t = 0; t < m_numTors; ++t)
    {
        uint32_t pod = (m_cfg.tiers == 3) ? (t / m_torsPerPod) : 0u;
        uint32_t aggMin = (m_cfg.tiers == 3) ? (pod * m_aggsPerPod) : 0u;
        uint32_t aggMax = (m_cfg.tiers == 3) ? (aggMin + m_aggsPerPod) : m_numAggs;
        for (uint32_t a = aggMin; a < aggMax; ++a)
        {
            uint8_t localPort = static_cast<uint8_t>(a - aggMin);
            LinkPair lp = ConnectNodes(m_torNodes.Get(t),
                                       m_aggNodes.Get(a),
                                       rate,
                                       hopDelay,
                                       fabricMaxBytes, fabricEcnBytes, true, true, localPort, // Src ToR uplink!
                                       fabricMaxBytes, fabricEcnBytes, true, false, 0);       // Agg downlink
            lp.idxA = t;
            lp.idxB = a;
            m_tors[t]->AddUpPort(lp.devA);
            m_aggs[a]->AddDownPort(lp.devB);
            m_torAggLinks.push_back(lp);
        }
    }

    // 3. Connect Agg <-> Core (3-tier Fat-Tree)
    if (m_cfg.tiers == 3)
    {
        for (uint32_t a = 0; a < m_numAggs; ++a)
        {
            uint32_t podPos = a % m_aggsPerPod;
            for (uint32_t l = 0; l < m_aggsPerPod; ++l)
            {
                uint32_t c = podPos + m_aggsPerPod * l;
                LinkPair lp = ConnectNodes(m_aggNodes.Get(a),
                                           m_coreNodes.Get(c),
                                           rate,
                                           hopDelay,
                                           fabricMaxBytes, fabricEcnBytes, true, false, static_cast<uint8_t>(l),
                                           fabricMaxBytes, fabricEcnBytes, true, false, 0);
                lp.idxA = a;
                lp.idxB = c;
                m_aggs[a]->AddUpPort(lp.devA);
                m_cores[c]->AddDownPort(lp.devB);
                m_aggCoreLinks.push_back(lp);
            }
        }
    }
}

std::vector<bool>
MrcTopology::SelectFaultedLinks(const std::vector<LinkPair>& links,
                                bool isTorAgg,
                                double frac,
                                uint32_t& minPerSw,
                                uint32_t& maxPerSw) const
{
    std::vector<bool> mask(links.size(), false);
    minPerSw = 0;
    maxPerSw = 0;
    if (links.empty() || frac <= 0.0) return mask;

    // Group link indices by originating switch (idxA = ToR for ToR-Agg, or Agg for Agg-Core)
    std::unordered_map<uint32_t, std::vector<size_t>> bySw;
    std::vector<uint32_t> swOrder;
    for (size_t i = 0; i < links.size(); ++i)
    {
        uint32_t sw = links[i].idxA;
        if (bySw.find(sw) == bySw.end()) swOrder.push_back(sw);
        bySw[sw].push_back(i);
    }

    std::mt19937_64 rng(m_cfg.seed ^ 0x51a7f39b2c1d4e6fULL ^ (isTorAgg ? 0x1111ULL : 0x2222ULL));

    if (m_cfg.faultPlacement == "fixed")
    {
        uint32_t mod = (frac >= 0.49) ? 2u : 4u;
        for (size_t i = 0; i < links.size(); ++i)
        {
            bool hit = isTorAgg ? (((links[i].idxB + links[i].idxA) % mod) == 0) : ((i % mod) == 0);
            mask[i] = hit;
        }
    }
    else if (m_cfg.faultPlacement == "stratified")
    {
        // Balanced per-switch random selection: exact total target = round(N * frac),
        // randomly choosing which links fail on each switch (eliminates periodic alignment
        // while preventing degenerate total-island isolation of any single ToR/Agg).
        uint32_t totalTarget = static_cast<uint32_t>(std::round(static_cast<double>(links.size()) * frac));
        uint32_t numSw = static_cast<uint32_t>(swOrder.size());
        uint32_t basePerSw = totalTarget / numSw;
        uint32_t rem = totalTarget % numSw;

        std::vector<uint32_t> permSw = swOrder;
        std::shuffle(permSw.begin(), permSw.end(), rng);
        for (uint32_t k = 0; k < numSw; ++k)
        {
            auto cand = bySw[permSw[k]];
            std::shuffle(cand.begin(), cand.end(), rng);
            uint32_t take = std::min<uint32_t>(basePerSw + (k < rem ? 1u : 0u),
                                               static_cast<uint32_t>(cand.size() > 1 ? cand.size() - 1 : cand.size()));
            for (uint32_t j = 0; j < take; ++j)
            {
                mask[cand[j]] = true;
            }
        }
    }
    else // "clustered"
    {
        // Non-uniform clustered random selection: draw exact round(N * frac) links globally
        // across the fabric while keeping >= 1 healthy uplink per switch (so switches randomly
        // experience 0, 1, 2, ..., deg-1 simultaneous faults).
        uint32_t totalTarget = static_cast<uint32_t>(std::round(static_cast<double>(links.size()) * frac));
        std::vector<size_t> order(links.size());
        std::iota(order.begin(), order.end(), 0);
        std::shuffle(order.begin(), order.end(), rng);

        std::unordered_map<uint32_t, uint32_t> cntBySw;
        uint32_t chosen = 0;
        for (size_t idx : order)
        {
            if (chosen >= totalTarget) break;
            uint32_t sw = links[idx].idxA;
            uint32_t deg = static_cast<uint32_t>(bySw[sw].size());
            if (cntBySw[sw] + 1 < deg) // Keep at least 1 healthy uplink on every switch
            {
                mask[idx] = true;
                cntBySw[sw]++;
                chosen++;
            }
        }
    }

    minPerSw = UINT32_MAX;
    maxPerSw = 0;
    for (uint32_t sw : swOrder)
    {
        uint32_t c = 0;
        for (size_t idx : bySw[sw])
            if (mask[idx]) c++;
        minPerSw = std::min(minPerSw, c);
        maxPerSw = std::max(maxPerSw, c);
    }
    if (minPerSw == UINT32_MAX) minPerSw = 0;
    return mask;
}

void
MrcTopology::ApplyScenario()
{
    const std::string& sc = m_cfg.scenario;
    double nomGbps = m_cfg.linkGbps;
    uint64_t deg25Bps = static_cast<uint64_t>(std::round(0.25 * nomGbps * 1e9));
    uint64_t deg50Bps = static_cast<uint64_t>(std::round(0.50 * nomGbps * 1e9));
    Time extra15Us = MicroSeconds(15);

    std::mt19937_64 timeRng(m_cfg.seed ^ 0x9e3779b97f4a7c15ULL);
    uint32_t tDegUs = (m_cfg.faultTriggerUs > 0)
                          ? m_cfg.faultTriggerUs
                          : (m_cfg.faultJitter ? static_cast<uint32_t>(80 + (timeRng() % 101)) : 120u);
    uint32_t tBhStartUs = (m_cfg.faultTriggerUs > 0)
                              ? m_cfg.faultTriggerUs
                              : (m_cfg.faultJitter ? static_cast<uint32_t>(80 + (timeRng() % 81)) : 100u);
    uint32_t tBhEndUs = tBhStartUs + 250u;

    uint32_t minPerSw = 0, maxPerSw = 0, affected = 0;
    size_t totalLinks = 0;
    uint32_t trigStartUs = 0, trigEndUs = 0;

    if (sc == "symmetric")
    {
        totalLinks = m_torAggLinks.size();
    }
    else if (sc == "cap50_p25" || sc == "cap25_p25" || sc == "cap25_p50")
    {
        double frac = (sc == "cap25_p50") ? 0.50 : 0.25;
        DataRate degRate((sc == "cap50_p25") ? deg50Bps : deg25Bps);
        auto mask = SelectFaultedLinks(m_torAggLinks, true, frac, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                m_torAggLinks[i].devA->SetDataRate(degRate);
                m_torAggLinks[i].devB->SetDataRate(degRate);
                affected++;
            }
        }
    }
    else if (sc == "src_tor_cap25_p25" || sc == "src_tor_cap25_p50")
    {
        double frac = (sc == "src_tor_cap25_p50") ? 0.50 : 0.25;
        DataRate degRate(deg25Bps);
        auto mask = SelectFaultedLinks(m_torAggLinks, true, frac, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                m_torAggLinks[i].devA->SetDataRate(degRate); // ONLY source ToR -> Agg uplink degraded
                affected++;
            }
        }
    }
    else if (sc == "dst_down_cap25_p25")
    {
        DataRate degRate(deg25Bps);
        auto mask = SelectFaultedLinks(m_torAggLinks, true, 0.25, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                m_torAggLinks[i].devB->SetDataRate(degRate); // ONLY Agg -> DstToR downlink degraded
                affected++;
            }
        }
    }
    else if (sc == "dyn_degrade")
    {
        DataRate degRate(deg25Bps);
        auto mask = SelectFaultedLinks(m_torAggLinks, true, 0.25, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        trigStartUs = tDegUs;
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                Simulator::Schedule(MicroSeconds(tDegUs), &MrcNetDevice::SetDataRate, m_torAggLinks[i].devA, degRate);
                Simulator::Schedule(MicroSeconds(tDegUs), &MrcNetDevice::SetDataRate, m_torAggLinks[i].devB, degRate);
                affected++;
            }
        }
    }
    else if (sc == "dyn_blackhole")
    {
        auto mask = SelectFaultedLinks(m_torAggLinks, true, 0.25, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        trigStartUs = tBhStartUs;
        trigEndUs = tBhEndUs;
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                Simulator::Schedule(MicroSeconds(tBhStartUs), &MrcNetDevice::SetLinkDown, m_torAggLinks[i].devA, true, m_bhMode);
                Simulator::Schedule(MicroSeconds(tBhStartUs), &MrcNetDevice::SetLinkDown, m_torAggLinks[i].devB, true, m_bhMode);
                Simulator::Schedule(MicroSeconds(tBhEndUs), &MrcNetDevice::SetLinkDown, m_torAggLinks[i].devA, false, m_bhMode);
                Simulator::Schedule(MicroSeconds(tBhEndUs), &MrcNetDevice::SetLinkDown, m_torAggLinks[i].devB, false, m_bhMode);
                uint32_t torId = m_torAggLinks[i].idxA;
                uint32_t localPort = (m_cfg.tiers == 3) ? (m_torAggLinks[i].idxB % m_aggsPerPod) : m_torAggLinks[i].idxB;
                m_downSrcPorts[{torId, localPort}] = {static_cast<uint64_t>(tBhStartUs) * 1000ULL,
                                                      static_cast<uint64_t>(tBhEndUs) * 1000ULL};
                affected++;
            }
        }
    }
    else if (sc == "dyn_grayloss")
    {
        // Intermittent first-hop partial packet loss (30% silent data drops on 1/4 source-ToR uplinks)
        auto mask = SelectFaultedLinks(m_torAggLinks, true, 0.25, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        trigStartUs = tBhStartUs;
        trigEndUs = tBhEndUs;
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                Simulator::Schedule(MicroSeconds(tBhStartUs), &MrcNetDevice::SetIntermittentLossPct, m_torAggLinks[i].devA, 30u);
                Simulator::Schedule(MicroSeconds(tBhEndUs), &MrcNetDevice::SetIntermittentLossPct, m_torAggLinks[i].devA, 0u);
                uint32_t torId = m_torAggLinks[i].idxA;
                uint32_t localPort = (m_cfg.tiers == 3) ? (m_torAggLinks[i].idxB % m_aggsPerPod) : m_torAggLinks[i].idxB;
                m_downSrcPorts[{torId, localPort}] = {static_cast<uint64_t>(tBhStartUs) * 1000ULL,
                                                      static_cast<uint64_t>(tBhEndUs) * 1000ULL};
                affected++;
            }
        }
    }
    else if (sc == "prop_hetero")
    {
        auto mask = SelectFaultedLinks(m_torAggLinks, true, 0.25, minPerSw, maxPerSw);
        totalLinks = m_torAggLinks.size();
        for (size_t i = 0; i < m_torAggLinks.size(); ++i)
        {
            if (mask[i])
            {
                m_torAggLinks[i].ch->SetDelay(m_torAggLinks[i].ch->GetDelay(m_torAggLinks[i].devA) + extra15Us);
                affected++;
            }
        }
    }
    else if (sc == "agg_cap25_p25")
    {
        if (m_aggCoreLinks.empty()) throw std::invalid_argument("agg_cap25_p25 requires 3-tier topology");
        DataRate degRate(deg25Bps);
        auto mask = SelectFaultedLinks(m_aggCoreLinks, false, 0.25, minPerSw, maxPerSw);
        totalLinks = m_aggCoreLinks.size();
        for (size_t i = 0; i < m_aggCoreLinks.size(); ++i)
        {
            if (mask[i])
            {
                m_aggCoreLinks[i].devA->SetDataRate(degRate);
                m_aggCoreLinks[i].devB->SetDataRate(degRate);
                affected++;
            }
        }
    }
    else if (sc == "agg_dyn_degrade")
    {
        if (m_aggCoreLinks.empty()) throw std::invalid_argument("agg_dyn_degrade requires 3-tier topology");
        DataRate degRate(deg25Bps);
        auto mask = SelectFaultedLinks(m_aggCoreLinks, false, 0.25, minPerSw, maxPerSw);
        totalLinks = m_aggCoreLinks.size();
        trigStartUs = tDegUs;
        for (size_t i = 0; i < m_aggCoreLinks.size(); ++i)
        {
            if (mask[i])
            {
                Simulator::Schedule(MicroSeconds(tDegUs), &MrcNetDevice::SetDataRate, m_aggCoreLinks[i].devA, degRate);
                Simulator::Schedule(MicroSeconds(tDegUs), &MrcNetDevice::SetDataRate, m_aggCoreLinks[i].devB, degRate);
                affected++;
            }
        }
    }
    else if (sc == "agg_dyn_blackhole")
    {
        if (m_aggCoreLinks.empty()) throw std::invalid_argument("agg_dyn_blackhole requires 3-tier topology");
        auto mask = SelectFaultedLinks(m_aggCoreLinks, false, 0.25, minPerSw, maxPerSw);
        totalLinks = m_aggCoreLinks.size();
        trigStartUs = tBhStartUs;
        trigEndUs = tBhEndUs;
        for (size_t i = 0; i < m_aggCoreLinks.size(); ++i)
        {
            if (mask[i])
            {
                Simulator::Schedule(MicroSeconds(tBhStartUs), &MrcNetDevice::SetLinkDown, m_aggCoreLinks[i].devA, true, m_bhMode);
                Simulator::Schedule(MicroSeconds(tBhStartUs), &MrcNetDevice::SetLinkDown, m_aggCoreLinks[i].devB, true, m_bhMode);
                Simulator::Schedule(MicroSeconds(tBhEndUs), &MrcNetDevice::SetLinkDown, m_aggCoreLinks[i].devA, false, m_bhMode);
                Simulator::Schedule(MicroSeconds(tBhEndUs), &MrcNetDevice::SetLinkDown, m_aggCoreLinks[i].devB, false, m_bhMode);
                affected++;
            }
        }
    }
    else if (sc == "agg_prop_hetero")
    {
        if (m_aggCoreLinks.empty()) throw std::invalid_argument("agg_prop_hetero requires 3-tier topology");
        auto mask = SelectFaultedLinks(m_aggCoreLinks, false, 0.25, minPerSw, maxPerSw);
        totalLinks = m_aggCoreLinks.size();
        for (size_t i = 0; i < m_aggCoreLinks.size(); ++i)
        {
            if (mask[i])
            {
                m_aggCoreLinks[i].ch->SetDelay(m_aggCoreLinks[i].ch->GetDelay(m_aggCoreLinks[i].devA) + extra15Us);
                affected++;
            }
        }
    }
    else
    {
        throw std::invalid_argument("Unknown scenario name: " + sc);
    }

    m_ecmpEpochs.clear();
    m_ecmpEpochs.emplace_back(0ULL, m_cfg.aspraySeed);
    std::vector<uint64_t> remapTimesUs;
    if (!m_cfg.ecmpRemapSchedule.empty())
    {
        std::stringstream ss(m_cfg.ecmpRemapSchedule);
        std::string tok;
        while (std::getline(ss, tok, ','))
        {
            if (!tok.empty())
            {
                uint64_t tUs = std::stoull(tok);
                if (tUs > 0) remapTimesUs.push_back(tUs);
            }
        }
        std::sort(remapTimesUs.begin(), remapTimesUs.end());
    }
    else if (m_cfg.ecmpRemapUs > 0)
    {
        remapTimesUs.push_back(m_cfg.ecmpRemapUs);
    }

    for (size_t idx = 0; idx < remapTimesUs.size(); ++idx)
    {
        uint64_t tUs = remapTimesUs[idx];
        uint64_t newSeed = m_cfg.aspraySeed;
        if (m_cfg.ecmpRemapPattern == "aba")
        {
            newSeed = (idx % 2 == 0) ? (m_cfg.aspraySeed ^ 0x5A5A5A5A5A5A5A5AULL) : m_cfg.aspraySeed;
        }
        else
        {
            newSeed = m_cfg.aspraySeed ^ (0x5A5A5A5A5A5A5A5AULL * (static_cast<uint64_t>(idx) + 1ULL));
        }
        m_ecmpEpochs.emplace_back(tUs * 1000ULL, newSeed);
        for (auto& sw : m_tors)
        {
            Simulator::Schedule(MicroSeconds(tUs), &MrcSwitch::SetEcmpSeed, sw, newSeed);
        }
        for (auto& sw : m_aggs)
        {
            Simulator::Schedule(MicroSeconds(tUs), &MrcSwitch::SetEcmpSeed, sw, newSeed);
        }
    }

    std::cout << "ASPRAY_SCENARIO name " << sc
              << " placement " << m_cfg.faultPlacement
              << " blackhole_mode " << m_cfg.blackholeMode
              << " affected " << affected
              << " total " << totalLinks
              << " min_per_sw " << minPerSw
              << " max_per_sw " << maxPerSw
              << " trigger_us " << trigStartUs
              << " end_trigger_us " << trigEndUs << std::endl;
}

void
MrcTopology::ComputeLocalUplinkProps(uint16_t srcHost,
                                     uint16_t dstHost,
                                     std::vector<uint32_t>& uplinkIds,
                                     std::vector<double>& localGbps) const
{
    uplinkIds.resize(m_cfg.paths, 0);
    localGbps.resize(m_cfg.paths, m_cfg.linkGbps);
    uint32_t srcTor = srcHost / m_hostsPerTor;
    uint32_t dstTor = dstHost / m_hostsPerTor;
    if (srcTor == dstTor) return;

    uint32_t numPaths = 1;
    if (m_cfg.tiers == 2)
    {
        numPaths = m_numAggs;
    }
    else
    {
        uint32_t srcPod = srcTor / m_torsPerPod;
        uint32_t dstPod = dstTor / m_torsPerPod;
        numPaths = (srcPod == dstPod) ? m_aggsPerPod : (m_aggsPerPod * m_aggsPerPod);
    }

    for (uint32_t ev = 0; ev < m_cfg.paths; ++ev)
    {
        uint32_t pIdx = MrcSwitch::ComputeEcmpPathIndex(m_cfg.aspraySeed, srcHost, dstHost,
                                                        static_cast<uint16_t>(ev), numPaths);
        uint32_t torUp = 0;
        if (m_cfg.tiers == 2)
        {
            torUp = pIdx % m_numAggs;
        }
        else if ((srcTor / m_torsPerPod) == (dstTor / m_torsPerPod))
        {
            torUp = pIdx % m_aggsPerPod;
        }
        else
        {
            torUp = (pIdx / m_aggsPerPod) % m_aggsPerPod;
        }
        uplinkIds[ev] = torUp;
        // ONLY reads local source-ToR egress port speed (never downstream Agg-Core or DstToR!)
        localGbps[ev] = m_tors[srcTor]->GetUpPort(torUp)->GetGbps();
    }
}

void
MrcTopology::ComputeLapsBaseDelays(uint16_t srcHost,
                                   uint16_t dstHost,
                                   std::vector<double>& baseValUs,
                                   double& probeSerialCompUs) const
{
    baseValUs.assign(m_cfg.paths, 0.0);
    probeSerialCompUs = 0.0;
    uint32_t srcTor = srcHost / m_hostsPerTor;
    uint32_t dstTor = dstHost / m_hostsPerTor;

    auto hopPropUs = [](Ptr<MrcNetDevice> dev) -> double {
        Ptr<MrcChannel> ch = DynamicCast<MrcChannel>(dev->GetChannel());
        return ch ? (ch->GetDelay(dev).GetSeconds() * 1e6) : 1.0;
    };

    const uint32_t hdrBytes = MrcHeader{}.GetSerializedSize();
    const double dataSerialUs =
        static_cast<double>(m_cfg.mtu + hdrBytes) * 8.0 / (m_cfg.linkGbps * 1e3);
    const double probeSerialUs = static_cast<double>(hdrBytes) * 8.0 / (m_cfg.linkGbps * 1e3);

    Ptr<MrcNetDevice> hostTxDev = m_hosts[srcHost]->GetNic();
    Ptr<MrcNetDevice> dstDownDev = m_tors[dstTor]->GetDownPort(dstHost % m_hostsPerTor);
    double edgePropUs = hopPropUs(hostTxDev) + hopPropUs(dstDownDev);

    uint32_t numHops = 2;
    uint32_t numPaths = 1;
    if (srcTor != dstTor)
    {
        if (m_cfg.tiers == 2)
        {
            numHops = 4;
            numPaths = m_numAggs;
        }
        else if ((srcTor / m_torsPerPod) == (dstTor / m_torsPerPod))
        {
            numHops = 4;
            numPaths = m_aggsPerPod;
        }
        else
        {
            numHops = 6;
            numPaths = m_aggsPerPod * m_aggsPerPod;
        }
    }
    uint32_t numSwitches = numHops - 1;
    probeSerialCompUs = static_cast<double>(numHops) * std::max(0.0, dataSerialUs - probeSerialUs);
    double fixedMarginUs = 5.0 * static_cast<double>(numSwitches) * dataSerialUs;

    for (uint32_t ev = 0; ev < m_cfg.paths; ++ev)
    {
        double propUs = edgePropUs;
        if (srcTor != dstTor)
        {
            uint32_t pIdx = MrcSwitch::ComputeEcmpPathIndex(m_cfg.aspraySeed, srcHost, dstHost,
                                                            static_cast<uint16_t>(ev), numPaths);
            if (m_cfg.tiers == 2)
            {
                uint32_t torUp = pIdx % m_numAggs;
                propUs += hopPropUs(m_tors[srcTor]->GetUpPort(torUp));
                propUs += hopPropUs(m_aggs[torUp]->GetDownPort(dstTor));
            }
            else if ((srcTor / m_torsPerPod) == (dstTor / m_torsPerPod))
            {
                uint32_t srcPod = srcTor / m_torsPerPod;
                uint32_t torUp = pIdx % m_aggsPerPod;
                uint32_t aggIdx = srcPod * m_aggsPerPod + torUp;
                propUs += hopPropUs(m_tors[srcTor]->GetUpPort(torUp));
                propUs += hopPropUs(m_aggs[aggIdx]->GetDownPort(dstTor % m_torsPerPod));
            }
            else
            {
                uint32_t srcPod = srcTor / m_torsPerPod;
                uint32_t dstPod = dstTor / m_torsPerPod;
                uint32_t torUp = (pIdx / m_aggsPerPod) % m_aggsPerPod;
                uint32_t aggUp = pIdx % m_aggsPerPod;
                uint32_t srcAgg = srcPod * m_aggsPerPod + torUp;
                uint32_t coreIdx = torUp + m_aggsPerPod * aggUp;
                uint32_t dstAgg = dstPod * m_aggsPerPod + torUp;
                propUs += hopPropUs(m_tors[srcTor]->GetUpPort(torUp));
                propUs += hopPropUs(m_aggs[srcAgg]->GetUpPort(aggUp));
                propUs += hopPropUs(m_cores[coreIdx]->GetDownPort(dstPod));
                propUs += hopPropUs(m_aggs[dstAgg]->GetDownPort(dstTor % m_torsPerPod));
            }
        }
        // Faithful LAPS (IEEE ToN June 2026 Sec. III-F p.5989):
        // baseVal = uncongested one-way data transmission delay + 5 packets per switch along the path.
        baseValUs[ev] = propUs + static_cast<double>(numHops) * dataSerialUs + fixedMarginUs;
    }
}

Ptr<MrcSender>
MrcTopology::CreateFlowPair(const FlowSpec& f, bool startOnDemand)
{
    bool pullEnabled = (m_ccMode == CcMode::FIXED);
    Ptr<MrcReceiver> rx = CreateObject<MrcReceiver>();
    rx->Configure(f.flowId,
                  f.src,
                  f.dst,
                  m_cfg.mtu,
                  m_cfg.oooBufCap,
                  m_cfg.oooSilentDrop,
                  pullEnabled,
                  m_hosts[f.dst]->GetNic(),
                  m_hosts[f.dst]->GetPullPacer());
    rx->ConfigureSackAndReverseDelay(m_cfg.sackEveryK, m_cfg.sackDelayUs, m_cfg.revAckDelayUs, m_cfg.revAckDelayStartUs);
    m_hosts[f.dst]->RegisterReceiver(f.flowId, rx);
    m_receivers.push_back(rx);

    MrcSender::Config scfg;
    scfg.flowId = f.flowId;
    scfg.srcHost = f.src;
    scfg.dstHost = f.dst;
    scfg.flowSizeBytes = f.sizeBytes;
    scfg.startTime = NanoSeconds(static_cast<uint64_t>(std::round(f.startUs * 1000.0)));
    scfg.startOnDemand = startOnDemand;
    scfg.mss = m_cfg.mtu;
    scfg.numPaths = m_cfg.paths;
    scfg.cwndPkts = m_cfg.cwndPkts;
    scfg.ccInitCwndPkts = m_cfg.ccInitCwndPkts;
    scfg.ccMaxCwndPkts = m_cfg.ccMaxCwndPkts;
    scfg.bdpBytes = m_effBdpBytes;
    scfg.oooBufCap = m_cfg.oooBufCap;
    scfg.mprEnabled = m_cfg.mprEnabled;
    scfg.mprPkts = (m_cfg.mprPkts > 0) ? m_cfg.mprPkts : m_cfg.oooBufCap;
    scfg.minRtoUs = m_cfg.minRtoUs;
    scfg.rtoBackoffCapUs = m_cfg.rtoBackoffCapUs;
    scfg.nicLinkGbps = m_cfg.linkGbps;
    scfg.ccMode = m_ccMode;
    scfg.policy = m_policy;
    scfg.prbParams = m_cfg.prbParams;
    scfg.onlineCacheMode = ParseOnlineCacheMode(m_cfg.onlineCacheMode);
    scfg.hostCache = m_hosts[f.src]->GetOnlineCache();
    scfg.seed = m_cfg.aspraySeed;
    scfg.coldAckReq = m_cfg.coldAckReq;

    std::vector<uint32_t> uplinkIds;
    std::vector<double> localGbps;
    if (!MrcLbSelector::IsOnlineBindingPolicy(m_policy) && !MrcLbSelector::IsSwitchSidePolicy(m_policy) &&
        m_policy != LbPolicy::PRB_EV_ONLY)
    {
        ComputeLocalUplinkProps(f.src, f.dst, uplinkIds, localGbps);
    }
    if (m_policy == LbPolicy::LAPS_JOINT)
    {
        ComputeLapsBaseDelays(f.src, f.dst, scfg.lapsBaseValUs, scfg.lapsProbeSerialCompUs);
    }

    Ptr<MrcSender> tx = CreateObject<MrcSender>();
    tx->Configure(scfg, m_hosts[f.src]->GetNic(), uplinkIds, localGbps);
    if (m_ecmpEpochs.size() > 1 && MrcLbSelector::IsOnlineBindingPolicy(m_policy))
    {
        uint32_t srcTor = f.src / m_hostsPerTor;
        Ptr<MrcSwitch> srcSw = m_tors[srcTor];
        uint16_t sHost = f.src;
        uint16_t dHost = f.dst;
        tx->SetGroundTruthPortQuery([srcSw, sHost, dHost](uint16_t ev) -> int32_t {
            return srcSw->QuerySrcUplinkPort(sHost, dHost, ev);
        });
    }
    m_hosts[f.src]->RegisterSender(f.flowId, tx);
    m_senders.push_back(tx);
    return tx;
}

void
MrcTopology::InstallFlows(const std::vector<FlowSpec>& flows)
{
    m_barrierMode = false;
    for (const auto& f : flows)
    {
        CreateFlowPair(f, false);
    }
}

void
MrcTopology::InstallBarrierAiCollectives()
{
    // True event-driven synchronous-barrier AI collective workload (W4b):
    // Partitions the cluster into cross-ToR collective groups of size G (default G=16 -> 8 groups on 128 hosts).
    // Executes 4 strictly barrier-synchronized collective phases (ZERO fixed-clock overlap!):
    //   Phase 1: Full G x (G-1) All-to-All (MoE Dispatch)        - 8 independent groups x 240 flows x 128 KB
    //   Phase 2: Full 2*(G-1)=30-step Ring AllReduce (RS + AG)   - 8 independent groups, EACH advancing its own
    //            30 sequential ring micro-barriers (16 flows/step) WITHOUT waiting on other groups!
    //   Phase 3: Full G x (G-1) All-to-All (MoE Combine)         - 8 independent groups x 240 flows x 128 KB
    //   Phase 4: Full 2*(G-1)=30-step Ring AllReduce (Grad Sync) - 8 independent groups x 30 per-group micro-barriers
    // Between phases 1->2->3->4, a global phase barrier waits until all 8 groups complete the current phase.
    // Every flowId completion callback is explicitly verified against m_flowBarrierOwner[flowId].
    uint32_t G = m_cfg.collectiveGroupSize;
    if (G < 2 || (m_cfg.nodes % G) != 0)
    {
        throw std::invalid_argument("collectiveGroupSize must divide nodes evenly and be >= 2");
    }
    uint32_t numGroups = m_cfg.nodes / G;
    m_barrierMode = true;
    m_barrierPhases.clear();
    m_flowBarrierOwner.clear();
    m_curBarrierPhase = 0;

    std::mt19937_64 rng(m_cfg.seed * 131ULL + 7ULL);

    // Build cross-ToR strided groups (each member of a group sits on a distinct ToR when G <= numTors)
    auto buildGroups = [&]() {
        std::vector<std::vector<uint16_t>> groups(numGroups);
        for (uint32_t g = 0; g < numGroups; ++g)
        {
            groups[g].reserve(G);
            for (uint32_t p = 0; p < G; ++p)
            {
                uint16_t hostId = static_cast<uint16_t>(g + numGroups * p);
                groups[g].push_back(hostId);
            }
            std::shuffle(groups[g].begin(), groups[g].end(), rng);
        }
        return groups;
    };

    uint32_t nextFid = 1;
    uint32_t ringSteps = 2u * (G - 1u);

    for (uint32_t phaseIdx = 0; phaseIdx < 4; ++phaseIdx)
    {
        uint32_t phaseId = phaseIdx + 1;
        bool isAllToAll = (phaseIdx % 2 == 0);
        auto groups = buildGroups();

        BarrierPhaseState ps;
        ps.phaseId = phaseId;
        ps.kind = isAllToAll ? "alltoall" : "ring_allreduce";
        ps.stepsPerGroup = isAllToAll ? 1u : ringSteps;
        ps.totalFlows = 0;
        ps.remainingGroups = numGroups;
        ps.startUs = -1.0;
        ps.endUs = 0.0;
        ps.groups.resize(numGroups);

        for (uint32_t g = 0; g < numGroups; ++g)
        {
            BarrierGroupState& gs = ps.groups[g];
            gs.groupId = g;
            gs.curStep = 0;
            gs.completedSteps = 0;
            gs.startUs = -1.0;
            gs.endUs = 0.0;
            gs.done = false;

            if (isAllToAll)
            {
                BarrierStep step;
                for (uint32_t i = 0; i < G; ++i)
                {
                    for (uint32_t j = 0; j < G; ++j)
                    {
                        if (i == j) continue;
                        FlowSpec f;
                        f.src = groups[g][i];
                        f.dst = groups[g][j];
                        f.flowId = nextFid++;
                        f.startUs = 0.0;
                        f.sizeBytes = m_cfg.collectiveA2aBytes;
                        Ptr<MrcSender> tx = CreateFlowPair(f, true);
                        tx->SetFlowDoneCallback(MakeCallback(&MrcTopology::OnBarrierFlowDone, this));
                        step.senders.push_back(tx);
                        step.activeFlowIds.insert(f.flowId);
                        m_flowBarrierOwner[f.flowId] = FlowBarrierOwner{phaseIdx, g, 0u};
                    }
                }
                ps.totalFlows += static_cast<uint32_t>(step.senders.size());
                gs.steps.push_back(std::move(step));
            }
            else
            {
                // Independent per-group 2*(G-1) sequential Reduce-Scatter + All-Gather ring steps
                gs.steps.reserve(ringSteps);
                for (uint32_t s = 0; s < ringSteps; ++s)
                {
                    BarrierStep step;
                    for (uint32_t i = 0; i < G; ++i)
                    {
                        FlowSpec f;
                        f.src = groups[g][i];
                        f.dst = groups[g][(i + 1) % G];
                        f.flowId = nextFid++;
                        f.startUs = 0.0;
                        f.sizeBytes = m_cfg.collectiveRingChunkBytes;
                        Ptr<MrcSender> tx = CreateFlowPair(f, true);
                        tx->SetFlowDoneCallback(MakeCallback(&MrcTopology::OnBarrierFlowDone, this));
                        step.senders.push_back(tx);
                        step.activeFlowIds.insert(f.flowId);
                        m_flowBarrierOwner[f.flowId] = FlowBarrierOwner{phaseIdx, g, s};
                    }
                    ps.totalFlows += static_cast<uint32_t>(step.senders.size());
                    gs.steps.push_back(std::move(step));
                }
            }
        }
        m_barrierPhases.push_back(std::move(ps));
    }

    if (!m_barrierPhases.empty())
    {
        Simulator::Schedule(Seconds(0), &MrcTopology::LaunchBarrierPhase, this, 0u);
    }
}

void
MrcTopology::LaunchBarrierPhase(uint32_t phaseIdx)
{
    if (phaseIdx >= m_barrierPhases.size()) return;
    m_curBarrierPhase = phaseIdx;
    BarrierPhaseState& ps = m_barrierPhases[phaseIdx];
    double nowUs = static_cast<double>(Simulator::Now().GetNanoSeconds()) * 1e-3;
    ps.startUs = nowUs;

    for (uint32_t g = 0; g < ps.groups.size(); ++g)
    {
        LaunchGroupStep(phaseIdx, g, 0u);
    }
}

void
MrcTopology::LaunchGroupStep(uint32_t phaseIdx, uint32_t groupIdx, uint32_t stepIdx)
{
    if (phaseIdx >= m_barrierPhases.size()) return;
    BarrierPhaseState& ps = m_barrierPhases[phaseIdx];
    if (groupIdx >= ps.groups.size()) return;
    BarrierGroupState& gs = ps.groups[groupIdx];
    if (stepIdx >= gs.steps.size()) return;

    gs.curStep = stepIdx;
    BarrierStep& step = gs.steps[stepIdx];
    double nowUs = static_cast<double>(Simulator::Now().GetNanoSeconds()) * 1e-3;
    step.startUs = nowUs;
    if (gs.startUs < 0.0)
    {
        gs.startUs = nowUs;
    }

    for (auto& tx : step.senders)
    {
        tx->TriggerStart();
    }
}

void
MrcTopology::OnBarrierFlowDone(uint32_t flowId, double endUs)
{
    if (!m_barrierMode)
    {
        throw std::logic_error("OnBarrierFlowDone invoked outside barrier mode");
    }
    auto it = m_flowBarrierOwner.find(flowId);
    if (it == m_flowBarrierOwner.end())
    {
        throw std::logic_error("OnBarrierFlowDone received unknown flowId=" + std::to_string(flowId));
    }
    const FlowBarrierOwner owner = it->second;
    if (owner.phaseIdx != m_curBarrierPhase || owner.phaseIdx >= m_barrierPhases.size())
    {
        throw std::logic_error("OnBarrierFlowDone phase mismatch for flowId=" + std::to_string(flowId));
    }
    BarrierPhaseState& ps = m_barrierPhases[owner.phaseIdx];
    BarrierGroupState& gs = ps.groups.at(owner.groupIdx);
    if (gs.done || owner.stepIdx != gs.curStep)
    {
        throw std::logic_error("OnBarrierFlowDone step mismatch for flowId=" + std::to_string(flowId));
    }
    BarrierStep& step = gs.steps.at(owner.stepIdx);
    if (step.activeFlowIds.erase(flowId) != 1)
    {
        throw std::logic_error("Duplicate OnBarrierFlowDone callback for flowId=" + std::to_string(flowId));
    }

    if (step.activeFlowIds.empty())
    {
        step.endUs = endUs;
        gs.completedSteps++;
        gs.endUs = endUs;
        if (gs.curStep + 1 < gs.steps.size())
        {
            // Advance ONLY this group immediately to its next Ring micro-step (no cross-group blocking!)
            Simulator::ScheduleNow(&MrcTopology::LaunchGroupStep,
                                   this,
                                   owner.phaseIdx,
                                   owner.groupIdx,
                                   gs.curStep + 1);
        }
        else
        {
            gs.done = true;
            if (ps.remainingGroups > 0) ps.remainingGroups--;
            if (endUs > ps.endUs) ps.endUs = endUs;
            if (ps.remainingGroups == 0)
            {
                uint32_t nextPhase = owner.phaseIdx + 1;
                if (nextPhase < m_barrierPhases.size())
                {
                    Simulator::ScheduleNow(&MrcTopology::LaunchBarrierPhase, this, nextPhase);
                }
            }
        }
    }
}

void
MrcTopology::PrintResults() const
{
    uint64_t totEcn = 0, totTrim = 0, totDrop = 0, totBh = 0, totBhData = 0, totBhCtrl = 0;
    for (const auto& p : m_allSwitchPorts)
    {
        totEcn += p->GetNumEcnMarked();
        totTrim += p->GetNumTrimmed();
        totDrop += p->GetNumDropped();
        totBh += p->GetNumBlackholeDrops();
        totBhData += p->GetNumBlackholeDataDrops();
        totBhCtrl += p->GetNumBlackholeCtrlDrops();
    }
    uint64_t cwReroutes = 0, cwFlushes = 0, cwTimeouts = 0, flSwitches = 0;
    for (const auto& t : m_tors)
    {
        cwReroutes += t->GetConweaveReroutes();
        cwFlushes += t->GetConweaveVoqFlushes();
        cwTimeouts += t->GetConweaveVoqTimeouts();
        flSwitches += t->GetFlowletSwitches();
    }

    std::cout << std::fixed << std::setprecision(3);
    for (size_t i = 0; i < m_senders.size(); ++i)
    {
        FlowResult r = m_senders[i]->GetResult();
        if (!r.completed) continue;
        Ptr<MrcReceiver> rx = m_receivers[i];
        uint64_t delivBytes = rx->GetUniqueDeliveredBytes();
        uint64_t delivErr = (delivBytes > r.flowBytes) ? (delivBytes - r.flowBytes) : (r.flowBytes - delivBytes);

        std::cout << "ASPRAY_FLOW_END src " << r.srcHost
                  << " dst " << r.dstHost
                  << " flow_id " << r.flowId
                  << " time_us " << r.endUs
                  << " cwnd " << r.finalCwndBytes
                  << " flight_size " << r.flightEndBytes
                  << " new_packets " << r.newPackets
                  << " rtx_packets " << r.rtxPackets
                  << " data_acks " << r.dataAcks
                  << " data_nacks " << r.dataNacks
                  << " highest_sent " << r.highestSent
                  << " pull_window 0"
                  << " max_ooo " << rx->GetMaxOooPkts()
                  << " ooo_buf_drops " << rx->GetOooBufDrops()
                  << " ooo_over_64 " << rx->GetOooOver64()
                  << " ooo_over_128 " << rx->GetOooOver128()
                  << " ooo_over_256 " << rx->GetOooOver256()
                  << " mpr_stalls " << r.mprStallEvents
                  << " mpr_blocked " << r.mprStallBlocked
                  << " mpr_stall_us " << r.mprStallUs
                  << " start_us " << r.startUs
                  << " flow_bytes " << r.flowBytes
                  << " dup_acks " << r.dupAcks
                  << " dup_nacks " << r.dupNacks
                  << " dup_data " << rx->GetDupDataPkts()
                  << " delivered_bytes " << delivBytes
                  << " delivery_error_bytes " << delivErr << "\n";

        std::cout << "ASPRAY_ALIAS_END src " << r.srcHost
                  << " dst " << r.dstHost
                  << " mode " << m_cfg.policyName
                  << " fail_open " << r.failOpen
                  << " inflight_end " << r.inflightEnd
                  << " seq_map_end " << r.seqMapEnd
                  << " conservation_error_bytes " << r.conservationErrorBytes
                  << " r_floor_us " << r.baseRttUs
                  << " first_slow_detect_us " << r.firstSlowDetectUs << "\n";
    }

    if (m_barrierMode)
    {
        double totalCct = 0.0;
        uint32_t donePhases = 0;
        for (const auto& ps : m_barrierPhases)
        {
            uint32_t doneGroups = 0;
            uint32_t minStepsDone = UINT32_MAX;
            double minGrpCct = 1e18, sumGrpCct = 0.0;
            for (const auto& gs : ps.groups)
            {
                minStepsDone = std::min(minStepsDone, gs.completedSteps);
                if (gs.done && gs.startUs >= 0.0)
                {
                    doneGroups++;
                    double gCct = std::max(0.0, gs.endUs - gs.startUs);
                    minGrpCct = std::min(minGrpCct, gCct);
                    sumGrpCct += gCct;
                }
            }
            if (minStepsDone == UINT32_MAX) minStepsDone = 0;
            bool complete = (ps.remainingGroups == 0 && doneGroups == ps.groups.size() && ps.startUs >= 0.0);
            double cct = complete ? std::max(0.0, ps.endUs - ps.startUs) : -1.0;
            double meanGrpCct = (doneGroups > 0) ? (sumGrpCct / static_cast<double>(doneGroups)) : -1.0;
            if (minGrpCct >= 1e17) minGrpCct = -1.0;
            if (complete)
            {
                totalCct += cct;
                donePhases++;
            }
            std::cout << "NS3_BARRIER_PHASE phase " << ps.phaseId
                      << " kind " << ps.kind
                      << " completed_steps " << minStepsDone
                      << " total_steps " << ps.stepsPerGroup
                      << " done_groups " << doneGroups
                      << " total_groups " << ps.groups.size()
                      << " flows " << ps.totalFlows
                      << " start_us " << ps.startUs
                      << " end_us " << ps.endUs
                      << " cct_us " << cct
                      << " min_group_cct_us " << minGrpCct
                      << " mean_group_cct_us " << meanGrpCct << "\n";

            if (ps.kind == "ring_allreduce" && ps.stepsPerGroup > 0 && !ps.groups.empty())
            {
                std::cout << "NS3_BARRIER_RING_STEPS phase " << ps.phaseId << " steps " << ps.stepsPerGroup
                          << " max_us ";
                for (uint32_t s = 0; s < ps.stepsPerGroup; ++s)
                {
                    double smax = 0.0;
                    for (const auto& gs : ps.groups)
                    {
                        if (s < gs.steps.size() && gs.steps[s].endUs >= gs.steps[s].startUs)
                        {
                            smax = std::max(smax, gs.steps[s].endUs - gs.steps[s].startUs);
                        }
                    }
                    if (s > 0) std::cout << ",";
                    std::cout << smax;
                }
                std::cout << " mean_us ";
                for (uint32_t s = 0; s < ps.stepsPerGroup; ++s)
                {
                    double ssum = 0.0;
                    uint32_t scnt = 0;
                    for (const auto& gs : ps.groups)
                    {
                        if (s < gs.steps.size() && gs.steps[s].endUs >= gs.steps[s].startUs)
                        {
                            ssum += (gs.steps[s].endUs - gs.steps[s].startUs);
                            scnt++;
                        }
                    }
                    if (s > 0) std::cout << ",";
                    std::cout << (scnt > 0 ? (ssum / static_cast<double>(scnt)) : 0.0);
                }
                std::cout << "\n";
            }
        }
        std::cout << "NS3_BARRIER_SUMMARY total_cct_us " << totalCct
                  << " phases_completed " << donePhases
                  << " expected_phases " << m_barrierPhases.size()
                  << " total_flows " << m_senders.size() << "\n";
    }

    // Source-ToR uplink utilization & queue occupancy diagnostics (slow vs fast ports)
    // Plus aggregated selector per-packet state-access cost telemetry
    double minStart = 1e18, maxEnd = 0.0;
    SelectorAccessStats aggCost;
    for (const auto& s : m_senders)
    {
        FlowResult fr = s->GetResult();
        aggCost.sendCalls += fr.accessStats.sendCalls;
        aggCost.sendSeqRingReads += fr.accessStats.sendSeqRingReads;
        aggCost.sendUplinkReads += fr.accessStats.sendUplinkReads;
        aggCost.sendEvReads += fr.accessStats.sendEvReads;
        aggCost.sendMaxTotalReads = std::max(aggCost.sendMaxTotalReads, fr.accessStats.sendMaxTotalReads);
        aggCost.sendLazyRetries += fr.accessStats.sendLazyRetries;
        aggCost.ackCalls += fr.accessStats.ackCalls;
        aggCost.ackUplinkReads += fr.accessStats.ackUplinkReads;
        aggCost.ackEvReads += fr.accessStats.ackEvReads;
        aggCost.bindRolloverSteps += fr.accessStats.bindRolloverSteps;
        if (!fr.completed) continue;
        minStart = std::min(minStart, fr.startUs);
        maxEnd = std::max(maxEnd, fr.endUs);
    }
    double sendDen = aggCost.sendCalls > 0 ? static_cast<double>(aggCost.sendCalls) : 1.0;
    double ackDen = aggCost.ackCalls > 0 ? static_cast<double>(aggCost.ackCalls) : 1.0;
    std::cout << "NS3_SELECTOR_COST mode " << FastPathModeName(m_cfg.prbParams.fastPathMode)
              << " send_calls " << aggCost.sendCalls
              << " send_seq_reads_avg " << (static_cast<double>(aggCost.sendSeqRingReads) / sendDen)
              << " send_up_reads_avg " << (static_cast<double>(aggCost.sendUplinkReads) / sendDen)
              << " send_ev_reads_avg " << (static_cast<double>(aggCost.sendEvReads) / sendDen)
              << " send_total_reads_avg "
              << (static_cast<double>(aggCost.sendSeqRingReads + aggCost.sendUplinkReads + aggCost.sendEvReads) /
                  sendDen)
              << " send_max_reads " << aggCost.sendMaxTotalReads
              << " send_lazy_retries " << aggCost.sendLazyRetries
              << " ack_calls " << aggCost.ackCalls
              << " ack_up_reads_avg " << (static_cast<double>(aggCost.ackUplinkReads) / ackDen)
              << " ack_ev_reads_avg " << (static_cast<double>(aggCost.ackEvReads) / ackDen)
              << " bind_rollover_steps " << aggCost.bindRolloverSteps << "\n";
    double spanUs = (maxEnd > minStart) ? (maxEnd - minStart) : 0.0;
    auto histPct = [](const std::vector<uint64_t>& h, double frac) -> double {
        uint64_t tot = 0;
        for (uint64_t c : h) tot += c;
        if (tot == 0) return 0.0;
        uint64_t target = static_cast<uint64_t>(std::ceil(static_cast<double>(tot) * frac));
        uint64_t cum = 0;
        for (size_t b = 0; b < h.size(); ++b)
        {
            cum += h[b];
            if (cum >= target) return static_cast<double>(b);
        }
        return static_cast<double>(h.size() - 1);
    };
    uint32_t slowN = 0, fastN = 0;
    uint64_t slowTx = 0, fastTx = 0;
    double slowCapBytes = 0.0, fastCapBytes = 0.0;
    uint64_t slowQcnt = 0, fastQcnt = 0;
    double slowQsum = 0.0, fastQsum = 0.0;
    std::vector<uint64_t> slowHist(257, 0), fastHist(257, 0);
    for (const auto& lp : m_torAggLinks)
    {
        Ptr<MrcNetDevice> dev = lp.devA;
        if (!dev) continue;
        double gbps = dev->GetGbps();
        bool isSlow = (gbps < 0.99 * m_cfg.linkGbps);
        const auto& h = dev->GetQueueHistPkts();
        if (isSlow)
        {
            slowN++;
            slowTx += dev->GetTxDataBytes();
            slowCapBytes += (spanUs * gbps * 125.0);
            slowQcnt += dev->GetQueueSampleCount();
            slowQsum += dev->GetQueueSampleSumPkts();
            for (size_t b = 0; b < h.size() && b < slowHist.size(); ++b) slowHist[b] += h[b];
        }
        else
        {
            fastN++;
            fastTx += dev->GetTxDataBytes();
            fastCapBytes += (spanUs * gbps * 125.0);
            fastQcnt += dev->GetQueueSampleCount();
            fastQsum += dev->GetQueueSampleSumPkts();
            for (size_t b = 0; b < h.size() && b < fastHist.size(); ++b) fastHist[b] += h[b];
        }
    }
    double slowUtil = (slowCapBytes > 0.0) ? (100.0 * static_cast<double>(slowTx) / slowCapBytes) : 0.0;
    double fastUtil = (fastCapBytes > 0.0) ? (100.0 * static_cast<double>(fastTx) / fastCapBytes) : 0.0;
    double slowQmean = (slowQcnt > 0) ? (slowQsum / static_cast<double>(slowQcnt)) : 0.0;
    double fastQmean = (fastQcnt > 0) ? (fastQsum / static_cast<double>(fastQcnt)) : 0.0;
    std::cout << "NS3_PORT_STATS slow_ports " << slowN
              << " slow_tx_bytes " << slowTx
              << " slow_util_pct " << slowUtil
              << " slow_q_mean " << slowQmean
              << " slow_q_p50 " << histPct(slowHist, 0.50)
              << " slow_q_p99 " << histPct(slowHist, 0.99)
              << " fast_ports " << fastN
              << " fast_tx_bytes " << fastTx
              << " fast_util_pct " << fastUtil
              << " fast_q_mean " << fastQmean
              << " fast_q_p50 " << histPct(fastHist, 0.50)
              << " fast_q_p99 " << histPct(fastHist, 0.99) << "\n";

    std::cout << "NS3_FABRIC_STATS ecn_marked " << totEcn
              << " trimmed " << totTrim
              << " queue_drops " << totDrop
              << " blackhole_drops " << totBh
              << " bh_data_drops " << totBhData
              << " bh_ctrl_drops " << totBhCtrl
              << " cw_reroutes " << cwReroutes
              << " cw_voq_flushes " << cwFlushes
              << " cw_voq_timeouts " << cwTimeouts
              << " flowlet_switches " << flSwitches << "\n";

    // PRB-Tag online binding / dynamic ECMP rebind + ground-truth false-pause & missed-outage diagnostics
    uint64_t totRebinds = 0, totRebindMig = 0, totPortMismatch = 0, unboundFlows = 0;
    uint64_t totBoundSent = 0, totGtSendMis = 0, totGtAckMis = 0, totGtRollbacks = 0, totOooRollbacks = 0;
    uint64_t totUnconvEvEpochs = 0;
    std::vector<double> convDelaysUs;
    std::vector<double> allBoundVals;
    uint64_t falseHealthyFlows = 0, falseHealthyEvents = 0;
    double falseHealthyUsTot = 0.0, falseHealthyPctSum = 0.0;
    double postRecHoldoverUsTot = 0.0;
    uint64_t fhRtoPortPauses = 0, fhRtoEvOnlyMisses = 0, fhRtoEvOnlyStaleAck = 0;
    std::vector<double> fhDetectDelays;
    uint64_t completedFlows = 0;

    for (const auto& s : m_senders)
    {
        FlowResult fr = s->GetResult();
        if (!fr.completed) continue;
        completedFlows++;
        totRebinds += fr.diagStats.rebindEvents;
        totRebindMig += fr.diagStats.rebindMigratedPkts;
        totPortMismatch += fr.diagStats.portMismatchAcks;
        totBoundSent += fr.diagStats.boundPktsSent;
        totGtSendMis += fr.diagStats.gtSendMisattrPkts;
        totGtAckMis += fr.diagStats.gtAckMisattrPkts;
        totGtRollbacks += fr.diagStats.gtStaleRollbacks;
        totOooRollbacks += fr.diagStats.oooStaleRollbacks;
        if (fr.diagStats.unboundRemaining > 0) unboundFlows++;
        if (fr.diagStats.allBoundUs >= 0.0) allBoundVals.push_back(fr.diagStats.allBoundUs);

        // Ground-truth per-epoch ECMP remap convergence audit against source ToR's actual egress port
        if (m_ecmpEpochs.size() > 1 && !fr.diagStats.bindHistory.empty())
        {
            uint32_t sTor = fr.srcHost / m_hostsPerTor;
            uint32_t dTor = fr.dstHost / m_hostsPerTor;
            if (sTor != dTor)
            {
                Ptr<MrcSwitch> srcSw = m_tors[sTor];
                uint64_t fStartNs = static_cast<uint64_t>(std::llround(fr.startUs * 1000.0));
                uint64_t fEndNs = static_cast<uint64_t>(std::llround(fr.endUs * 1000.0));
                std::vector<std::vector<std::pair<uint64_t, uint32_t>>> evHist(m_cfg.paths);
                for (const auto& rec : fr.diagStats.bindHistory)
                {
                    uint16_t ev = std::get<1>(rec);
                    if (ev < m_cfg.paths)
                    {
                        evHist[ev].emplace_back(std::get<0>(rec), std::get<2>(rec));
                    }
                }
                for (size_t ek = 1; ek < m_ecmpEpochs.size(); ++ek)
                {
                    uint64_t epStartNs = m_ecmpEpochs[ek].first;
                    uint64_t epEndNs =
                        (ek + 1 < m_ecmpEpochs.size()) ? std::min(m_ecmpEpochs[ek + 1].first, fEndNs) : fEndNs;
                    if (fStartNs >= epStartNs || fEndNs <= epStartNs || epEndNs <= epStartNs) continue;
                    for (uint16_t ev = 0; ev < m_cfg.paths; ++ev)
                    {
                        int32_t prevP = srcSw->QuerySrcUplinkPortWithSeed(m_ecmpEpochs[ek - 1].second, fr.srcHost, fr.dstHost, ev);
                        int32_t curP = srcSw->QuerySrcUplinkPortWithSeed(m_ecmpEpochs[ek].second, fr.srcHost, fr.dstHost, ev);
                        if (prevP < 0 || curP < 0 || prevP == curP) continue;
                        int32_t curState = -1;
                        uint64_t settledNs = 0;
                        bool settled = false;
                        for (const auto& evRec : evHist[ev])
                        {
                            if (evRec.first < epStartNs)
                            {
                                curState = static_cast<int32_t>(evRec.second);
                            }
                            else if (evRec.first < epEndNs)
                            {
                                curState = static_cast<int32_t>(evRec.second);
                                if (curState == curP)
                                {
                                    settledNs = evRec.first;
                                    settled = true;
                                }
                                else
                                {
                                    settled = false;
                                }
                            }
                        }
                        if (curState < 0) continue; // EV never bound before/during this epoch
                        if (curState == curP && settled && settledNs >= epStartNs)
                        {
                            convDelaysUs.push_back(static_cast<double>(settledNs - epStartNs) * 1e-3);
                        }
                        else if (curState != curP)
                        {
                            totUnconvEvEpochs++;
                        }
                    }
                }
            }
        }

        uint32_t srcTor = fr.srcHost / m_hostsPerTor;
        uint32_t dstTor = fr.dstHost / m_hostsPerTor;
        bool crossPod3Tier = (m_cfg.tiers == 3 && (srcTor / m_torsPerPod) != (dstTor / m_torsPerPod));
        double flowDurUs = std::max(0.1, fr.endUs - fr.startUs);
        double flowFalseHealthyUs = 0.0;
        for (const auto& pi : fr.diagStats.portPauses)
        {
            uint64_t durNs = (pi.endNs > pi.startNs) ? (pi.endNs - pi.startNs) : 0ULL;
            if (durNs == 0) continue;
            // In 3-tier Fat-Tree dyn_blackhole (bidirectional ToR-Agg links), plane pi.portId is
            // 100% blackholed for (src, dst) if EITHER (srcTor, pi.portId) OR (dstTor, pi.portId) is down!
            auto dit = m_downSrcPorts.find({srcTor, pi.portId});
            if (dit == m_downSrcPorts.end() && crossPod3Tier)
            {
                dit = m_downSrcPorts.find({dstTor, pi.portId});
            }
            if (dit == m_downSrcPorts.end())
            {
                // Plane pi.portId NEVER failed at either srcTor or dstTor -> 100% false healthy-port pause!
                flowFalseHealthyUs += static_cast<double>(durNs) * 1e-3;
                falseHealthyEvents++;
            }
            else
            {
                // Port genuinely failed in [dStart, dEnd]: separate pre-fault false pause vs post-recovery holdover
                uint64_t dStart = dit->second.first;
                uint64_t dEnd = dit->second.second;
                if (pi.startNs < dStart)
                {
                    uint64_t preNs = std::min(pi.endNs, dStart) - pi.startNs;
                    flowFalseHealthyUs += static_cast<double>(preNs) * 1e-3;
                    falseHealthyEvents++;
                }
                if (pi.endNs > dEnd)
                {
                    uint64_t postNs = pi.endNs - std::max(pi.startNs, dEnd);
                    postRecHoldoverUsTot += static_cast<double>(postNs) * 1e-3;
                }
            }
        }
        if (flowFalseHealthyUs > 0.0)
        {
            falseHealthyFlows++;
            falseHealthyUsTot += flowFalseHealthyUs;
            falseHealthyPctSum += 100.0 * flowFalseHealthyUs / flowDurUs;
        }

        double bestDetectUs = -1.0;
        for (const auto& rd : fr.diagStats.rtoDecisions)
        {
            auto dit = m_downSrcPorts.find({srcTor, rd.portId});
            if (dit == m_downSrcPorts.end()) continue;
            uint64_t dStart = dit->second.first;
            uint64_t dEnd = dit->second.second;
            // Only evaluate first-hop outage detection while the physical port is ACTUALLY DOWN at rtoNs!
            if (rd.rtoNs < dStart || rd.rtoNs >= dEnd) continue;
            if (rd.pausedPort)
            {
                fhRtoPortPauses++;
                double dUs = static_cast<double>(rd.rtoNs - dStart) * 1e-3;
                if (bestDetectUs < 0.0 || dUs < bestDetectUs) bestDetectUs = dUs;
            }
            else
            {
                fhRtoEvOnlyMisses++;
                if (rd.siblingAlive) fhRtoEvOnlyStaleAck++;
            }
        }
        if (bestDetectUs >= 0.0) fhDetectDelays.push_back(bestDetectUs);
    }

    auto vecMean = [](const std::vector<double>& v) -> double {
        if (v.empty()) return -1.0;
        double s = 0.0;
        for (double x : v) s += x;
        return s / static_cast<double>(v.size());
    };
    auto vecPct = [](std::vector<double> v, double p) -> double {
        if (v.empty()) return -1.0;
        std::sort(v.begin(), v.end());
        size_t idx = static_cast<size_t>(std::floor(p * static_cast<double>(v.size() - 1)));
        return v[std::min(idx, v.size() - 1)];
    };
    double cDen = completedFlows > 0 ? static_cast<double>(completedFlows) : 1.0;
    uint64_t totSameTsSameEv = 0;
    uint64_t totSameTsPortConf = 0;
    for (const auto& s : m_senders)
    {
        FlowResult fr = s->GetResult();
        totSameTsSameEv += fr.diagStats.sameTsSameEvSends;
        totSameTsPortConf += fr.diagStats.sameTsPortConflicts;
    }
    std::cout << "NS3_PRB_DIAG rebind_events " << totRebinds
              << " rebind_migrated_pkts " << totRebindMig
              << " port_mismatch_acks " << totPortMismatch
              << " all_bound_mean_us " << vecMean(allBoundVals)
              << " all_bound_p99_us " << vecPct(allBoundVals, 0.99)
              << " unbound_flows " << unboundFlows
              << " same_ts_same_ev_sends " << totSameTsSameEv
              << " same_ts_port_conflicts " << totSameTsPortConf << "\n";
    double gtSendPct = (totBoundSent > 0) ? (100.0 * static_cast<double>(totGtSendMis) / static_cast<double>(totBoundSent)) : 0.0;
    double gtAckPct = (totBoundSent > 0) ? (100.0 * static_cast<double>(totGtAckMis) / static_cast<double>(totBoundSent)) : 0.0;
    std::cout << "NS3_ECMP_GT_DIAG bound_pkts " << totBoundSent
              << " gt_send_misattr " << totGtSendMis
              << " gt_send_misattr_pct " << gtSendPct
              << " gt_ack_misattr " << totGtAckMis
              << " gt_ack_misattr_pct " << gtAckPct
              << " gt_stale_rollbacks " << totGtRollbacks
              << " ooo_rollbacks " << totOooRollbacks
              << " conv_samples " << convDelaysUs.size()
              << " conv_mean_us " << vecMean(convDelaysUs)
              << " conv_p95_us " << vecPct(convDelaysUs, 0.95)
              << " unconverged " << totUnconvEvEpochs << "\n";
    std::cout << "NS3_FAULT_DIAG false_healthy_flows " << falseHealthyFlows
              << " false_healthy_events " << falseHealthyEvents
              << " false_healthy_us_per_flow " << (falseHealthyUsTot / cDen)
              << " false_healthy_pct_mean " << (falseHealthyPctSum / cDen)
              << " post_rec_holdover_us_per_flow " << (postRecHoldoverUsTot / cDen)
              << " firsthop_detect_flows " << fhDetectDelays.size()
              << " firsthop_detect_mean_us " << vecMean(fhDetectDelays)
              << " firsthop_detect_p90_us " << vecPct(fhDetectDelays, 0.90)
              << " firsthop_rto_port_pauses " << fhRtoPortPauses
              << " firsthop_rto_ev_only_misses " << fhRtoEvOnlyMisses
              << " firsthop_rto_ev_only_stale_ack " << fhRtoEvOnlyStaleAck << "\n";

    uint64_t totProbePkts = 0;
    uint64_t totProbeBytes = 0;
    uint64_t totProbeAcks = 0;
    uint64_t totProbeWinStarts = 0;
    uint64_t totProbeWinStops = 0;
    uint64_t totDataBytes = 0;
    uint64_t totSwProbeDrops = 0;
    for (const auto& s : m_senders)
    {
        FlowResult fr = s->GetResult();
        totProbePkts += fr.rondoProbePkts;
        totProbeBytes += fr.rondoProbeBytes;
        totProbeAcks += fr.rondoProbeAcks;
        totProbeWinStarts += fr.rondoProbeWinStarts;
        totProbeWinStops += fr.rondoProbeWinStops;
        totDataBytes += fr.flowBytes;
    }
    for (const auto& swDev : m_allSwitchPorts)
    {
        if (swDev) totSwProbeDrops += swDev->GetNumProbeDrops();
    }
    double probePct = (totDataBytes > 0) ? (100.0 * static_cast<double>(totProbeBytes) / static_cast<double>(totDataBytes)) : 0.0;
    std::cout << "NS3_RONDO_PROBE mode " << m_cfg.rondoProbeMode
              << " probe_pkts " << totProbePkts
              << " probe_bytes " << totProbeBytes
              << " probe_mb " << (static_cast<double>(totProbeBytes) / 1e6)
              << " probe_pct_of_data " << probePct
              << " switch_probe_drops " << totSwProbeDrops
              << " probe_acks " << totProbeAcks
              << " probe_win_starts " << totProbeWinStarts
              << " probe_win_stops " << totProbeWinStops << "\n";

    // Ground-truth EV-to-uplink reachability & per-port EV count distribution across inter-ToR flows
    uint32_t mUplinks = (m_cfg.tiers == 2) ? m_numAggs : m_aggsPerPod;
    uint64_t interTorFlows = 0;
    uint64_t fullReachFlows = 0;
    double sumReachUplinks = 0.0;
    uint32_t minEvPerPort = UINT32_MAX;
    uint32_t maxEvPerPort = 0;
    double sumEvCnt = 0.0;
    double sumEvCntSq = 0.0;
    uint64_t portSamples = 0;
    for (const auto& s : m_senders)
    {
        FlowResult fr = s->GetResult();
        uint32_t sTor = fr.srcHost / m_hostsPerTor;
        uint32_t dTor = fr.dstHost / m_hostsPerTor;
        if (sTor == dTor || sTor >= m_tors.size()) continue;
        interTorFlows++;
        std::vector<uint32_t> cnt(mUplinks, 0);
        for (uint16_t ev = 0; ev < m_cfg.paths; ++ev)
        {
            int32_t p = m_tors[sTor]->QuerySrcUplinkPort(fr.srcHost, fr.dstHost, ev);
            if (p >= 0 && static_cast<uint32_t>(p) < mUplinks) cnt[p]++;
        }
        uint32_t reach = 0;
        for (uint32_t c : cnt)
        {
            if (c > 0) reach++;
            minEvPerPort = std::min(minEvPerPort, c);
            maxEvPerPort = std::max(maxEvPerPort, c);
            sumEvCnt += static_cast<double>(c);
            sumEvCntSq += static_cast<double>(c) * static_cast<double>(c);
            portSamples++;
        }
        sumReachUplinks += static_cast<double>(reach);
        if (reach == mUplinks) fullReachFlows++;
    }
    double meanReach = (interTorFlows > 0) ? (sumReachUplinks / static_cast<double>(interTorFlows)) : 0.0;
    double fullReachPct = (interTorFlows > 0) ? (100.0 * static_cast<double>(fullReachFlows) / static_cast<double>(interTorFlows)) : 0.0;
    double meanEvPerPort = (portSamples > 0) ? (sumEvCnt / static_cast<double>(portSamples)) : 0.0;
    double varEv = (portSamples > 0) ? std::max(0.0, (sumEvCntSq / static_cast<double>(portSamples)) - meanEvPerPort * meanEvPerPort) : 0.0;
    std::cout << "NS3_EV_DIST inter_tor_flows " << interTorFlows
              << " m_uplinks " << mUplinks
              << " n_evs " << m_cfg.paths
              << " mean_reachable_uplinks " << meanReach
              << " full_reach_pct " << fullReachPct
              << " ev_per_port_min " << (portSamples > 0 ? minEvPerPort : 0u)
              << " ev_per_port_mean " << meanEvPerPort
              << " ev_per_port_max " << maxEvPerPort
              << " ev_per_port_std " << std::sqrt(varEv) << std::endl;
}

std::vector<FlowSpec>
MrcTopology::LoadTrafficMatrix(const std::string& path, uint32_t expectedNodes)
{
    std::ifstream in(path);
    if (!in.is_open())
    {
        throw std::runtime_error("Cannot open traffic matrix: " + path);
    }
    std::vector<FlowSpec> flows;
    std::string line;
    while (std::getline(in, line))
    {
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("Nodes", 0) == 0 || line.rfind("Connections", 0) == 0) continue;
        // Format: "src->dst id <cid> start <start_ps> size <bytes>"
        auto arrow = line.find("->");
        if (arrow == std::string::npos) continue;
        FlowSpec f;
        f.src = static_cast<uint16_t>(std::stoul(line.substr(0, arrow)));
        std::istringstream iss(line.substr(arrow + 2));
        uint32_t dstVal = 0;
        iss >> dstVal;
        f.dst = static_cast<uint16_t>(dstVal);
        std::string tok;
        while (iss >> tok)
        {
            if (tok == "id")
            {
                iss >> f.flowId;
            }
            else if (tok == "start")
            {
                uint64_t startPs = 0;
                iss >> startPs;
                f.startUs = static_cast<double>(startPs) * 1e-6;
            }
            else if (tok == "size")
            {
                iss >> f.sizeBytes;
            }
        }
        if (f.src < expectedNodes && f.dst < expectedNodes && f.sizeBytes > 0)
        {
            flows.push_back(f);
        }
    }
    return flows;
}

} // namespace ns3
