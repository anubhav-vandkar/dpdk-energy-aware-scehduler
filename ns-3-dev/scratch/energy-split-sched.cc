#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/flow-monitor-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/nr-module.h"
#include "ns3/point-to-point-helper.h"
#include "ns3/nr-channel-helper.h"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <string>
#include <vector>
#include <sys/stat.h>

using namespace ns3;
NS_LOG_COMPONENT_DEFINE("EnergySplitSched");

// Split mode
enum SplitMode { OPTION8, OPTION72, DYNAMIC };

static std::string splitName(SplitMode s)
{
    if (s == OPTION8)  return "Option8";
    if (s == OPTION72) return "Option72";
    return "Dynamic";
}

// Energy mode
struct EnergyModel
{
    double P_idle_W      = 4.2;
    double k_slope_W     = 23.8;
    double eta_PA        = 0.35;
    double tx_power_dbm  = 40.0;
    double total_rbs     = 52.0;
    double P_RF_per_rb   = 0.08;
    double cooling_coeff = 0.15;
    double P_fh_opt8     = 10.0;
    double P_fh_opt72    = 2.0;
    double util_high     = 0.70;
    double util_low      = 0.40;

    void loadJson(const std::string& path) {
        std::ifstream f(path);
        if (!f.is_open()) {
            std::cout << "[energy] " << path
                      << " not found — using defaults\n";
            return;
        }
        std::string line;
        auto extract = [&](const std::string& key, double& val) {
            auto pos = line.find("\"" + key + "\"");
            if (pos != std::string::npos) {
                auto c = line.find(":", pos);
                if (c != std::string::npos)
                    try { val = std::stod(line.substr(c + 1)); }
                    catch (...) {}
            }
        };
        while (std::getline(f, line)) {
            extract("P_idle_W",          P_idle_W);
            extract("k_slope_W",         k_slope_W);
            extract("P_fronthaul_opt8",  P_fh_opt8);
            extract("P_fronthaul_opt72", P_fh_opt72);
        }
        std::cout << "[energy] Loaded from " << path << "\n";
        std::cout << "[energy] P_BB(u) = " << P_idle_W
                  << " + " << k_slope_W << " * u\n";
    }

    double txPowerW() const {
        return std::pow(10.0, (tx_power_dbm - 30.0) / 10.0);
    }
    double P_PA(int rbs) const {
        return (txPowerW() / eta_PA) * (rbs / total_rbs);
    }
    double P_BB(double u) const {
        return P_idle_W + k_slope_W * std::min(u, 1.0);
    }
    double P_RF(int rbs) const {
        return rbs * P_RF_per_rb;
    }
    double totalPower(int rbs, double u, SplitMode split) const {
        double fh  = (split == OPTION72) ? P_fh_opt72 : P_fh_opt8;
        double raw = P_PA(rbs) + P_BB(u) + P_RF(rbs) + fh;
        return raw * (1.0 + cooling_coeff);
    }
};

//Jain fairness index
static double jain(const std::vector<double>& x)
{
    double sx = 0, sx2 = 0;
    for (double v : x) { sx += v; sx2 += v * v; }
    return (sx2 < 1e-12) ? 0.0 : (sx * sx) / (x.size() * sx2);
}

//Results
class ResultsWriter
{
public:
    ResultsWriter(const std::string& sched, SplitMode split)
        : m_sched(sched), m_split(splitName(split))
    {
        mkdir("results",     0755);
        mkdir("results/ns3", 0755);
        std::string fn = "results/ns3/split_" + m_split
                       + "_sched_" + sched + ".csv";
        m_f.open(fn);
        m_f << "scheduler,split,ue_id,throughput_mbps,delay_ms,"
            << "loss_rate,energy_J,bits_per_joule\n";
    }
    void writeUe(uint32_t id, double tput, double delay,
                 double loss, double energy) {
        double bpj = (energy > 0) ? (tput * 1e6) / energy : 0.0;
        m_f << m_sched << "," << m_split << "," << id << ","
            << std::fixed << std::setprecision(4)
            << tput << "," << delay << "," << loss << ","
            << energy << "," << bpj << "\n";
    }
    void writeSummary(double tput, double delay, double energy,
                      double fairness, double dur, uint32_t switches) {
        std::ofstream s("results/ns3/summary.csv", std::ios::app);
        if (s.tellp() == 0)
            s << "scheduler,split,total_tput_mbps,avg_delay_ms,"
              << "total_energy_J,energy_eff_bpj,jain_fairness,"
              << "sim_duration_s,split_switches\n";
        double ee = (energy > 0) ? (tput * 1e6 * dur) / energy : 0.0;
        s << m_sched << "," << m_split << ","
          << std::fixed << std::setprecision(4)
          << tput << "," << delay << "," << energy << ","
          << ee << "," << fairness << "," << dur << ","
          << switches << "\n";
    }
    ~ResultsWriter() { m_f.close(); }
private:
    std::string   m_sched, m_split;
    std::ofstream m_f;
};


int main(int argc, char* argv[])
{
    std::string schedulerType = "EnergyAware";
    std::string splitArg      = "Dynamic";
    uint32_t    numUes        = 6;
    double      simDuration   = 10.0;
    std::string trafficLoad   = "medium";
    std::string modelJson     = "results/bbdev/energy_model.json";

    CommandLine cmd;
    cmd.AddValue("scheduler",   "OfdmaRR|ProportionalFair|MaxThroughput|EnergyAware",
                 schedulerType);
    cmd.AddValue("split",       "Option8|Option72|Dynamic",  splitArg);
    cmd.AddValue("numUes",      "Number of UEs",             numUes);
    cmd.AddValue("simDuration", "Simulation duration (s)",   simDuration);
    cmd.AddValue("trafficLoad", "light|medium|heavy",        trafficLoad);
    cmd.AddValue("modelJson",   "Path to energy_model.json", modelJson);
    cmd.Parse(argc, argv);

    SplitMode splitMode = OPTION8;
    if (splitArg == "Option72") splitMode = OPTION72;
    if (splitArg == "Dynamic")  splitMode = DYNAMIC;

    std::cout << "\n=== Energy Split Scheduler | 5G-LENA v4.1.1 ===\n"
              << "Scheduler : " << schedulerType << "\n"
              << "Split     : " << splitArg      << "\n"
              << "UEs       : " << numUes         << "\n"
              << "Duration  : " << simDuration    << " s\n\n";

    EnergyModel em;
    em.loadJson(modelJson);

    std::map<std::string, std::string> loadMap = {
        {"light","2Mbps"}, {"medium","8Mbps"}, {"heavy","20Mbps"}
    };
    std::string dataRate = loadMap.count(trafficLoad)
                           ? loadMap[trafficLoad] : "8Mbps";

    RngSeedManager::SetSeed(42);
    RngSeedManager::SetRun(1);

    /* ── Nodes ── */
    NodeContainer gnbNodes, ueNodes, remoteHost;
    gnbNodes.Create(1);
    ueNodes.Create(numUes);
    remoteHost.Create(1);

    InternetStackHelper internet;
    internet.Install(remoteHost);

    /* ── Backhaul ── */
    PointToPointHelper p2p;
    p2p.SetDeviceAttribute("DataRate", DataRateValue(DataRate("10Gb/s")));
    p2p.SetChannelAttribute("Delay",   TimeValue(MilliSeconds(1)));

    Ptr<NrHelper>               nrHelper  = CreateObject<NrHelper>();
    Ptr<NrPointToPointEpcHelper> epcHelper =
        CreateObject<NrPointToPointEpcHelper>();
    nrHelper->SetEpcHelper(epcHelper);

    Ptr<Node> pgw = epcHelper->GetPgwNode();
    NetDeviceContainer backhaul = p2p.Install(pgw, remoteHost.Get(0));
    Ipv4AddressHelper ip4;
    ip4.SetBase("1.0.0.0", "255.0.0.0");
    Ipv4InterfaceContainer bhIfaces = ip4.Assign(backhaul);
    Ipv4Address remoteHostAddr = bhIfaces.GetAddress(1);

    Ipv4StaticRoutingHelper routeHelper;
    routeHelper.GetStaticRouting(remoteHost.Get(0)->GetObject<Ipv4>())
        ->AddNetworkRouteTo(Ipv4Address("7.0.0.0"),
                            Ipv4Mask("255.0.0.0"), 1);

    /* ── Mobility ── */
    MobilityHelper gnbMob;
    gnbMob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
    Ptr<ListPositionAllocator> gnbPos =
        CreateObject<ListPositionAllocator>();
    gnbPos->Add(Vector(0.0, 0.0, 25.0));
    gnbMob.SetPositionAllocator(gnbPos);
    gnbMob.Install(gnbNodes);

    MobilityHelper ueMob;
    ueMob.SetMobilityModel(
        "ns3::RandomWalk2dMobilityModel",
        "Bounds", RectangleValue(Rectangle(-200, 200, -200, 200)),
        "Speed",
        StringValue("ns3::UniformRandomVariable[Min=0.5|Max=2.0]"));
    Ptr<ListPositionAllocator> uePos =
        CreateObject<ListPositionAllocator>();
    Ptr<UniformRandomVariable> rng = CreateObject<UniformRandomVariable>();
    for (uint32_t i = 0; i < numUes; i++) {
        double a = rng->GetValue(0, 2 * M_PI);
        double r = rng->GetValue(20, 200);
        uePos->Add(Vector(r * std::cos(a), r * std::sin(a), 1.5));
    }
    ueMob.SetPositionAllocator(uePos);
    ueMob.Install(ueNodes);

    CcBwpCreator ccBwp;
    CcBwpCreator::SimpleOperationBandConf bandConf(
        3.5e9,  /* 3.5 GHz — FR1 mid-band, 5G NR n78 */
        20e6,   /* 20 MHz bandwidth                    */
        1);     /* 1 component carrier                 */
    /* NrChannelHelper below configures UMa channel model explicitly */

    OperationBandInfo band =
        ccBwp.CreateOperationBandContiguousCc(bandConf);

    /* NrChannelHelper: configures propagation loss + channel model */
    Ptr<NrChannelHelper> chHelper = CreateObject<NrChannelHelper>();
    /* ConfigureFactories(scenario, condition="LOS"):
     * "UMa" = Urban Macro (3GPP TR 38.901)
     * condition defaults to LOS — omit to use default         */
    chHelper->ConfigureFactories("UMa");
    chHelper->AssignChannelsToBands({band});

    BandwidthPartInfoPtrVector allBwps =
        CcBwpCreator::GetAllBwps({band});

    /* ── Schedulers available in v4.1.1 ──
     *  OfdmaRR  → NrMacSchedulerOfdmaRR  (replaces TdmaRR)
     *  PF       → NrMacSchedulerTdmaPF
     *  MaxTput  → NrMacSchedulerTdmaPF with FairnessIndex=0.01
     *  EnergyAware → NrMacSchedulerOfdmaPF with FairnessIndex=0.5
     */
    if (schedulerType == "OfdmaRR") {
        /* OfdmaRR */
        nrHelper->SetSchedulerTypeId(NrMacSchedulerOfdmaRR::GetTypeId());
    } else if (schedulerType == "ProportionalFair") {
        /* Proportional Fair */
        nrHelper->SetSchedulerTypeId(NrMacSchedulerTdmaPF::GetTypeId());
    } else if (schedulerType == "MaxThroughput") {
        /* Max trhoughput */
        nrHelper->SetSchedulerTypeId(NrMacSchedulerTdmaPF::GetTypeId());
        nrHelper->SetSchedulerAttribute("FairnessIndex",DoubleValue(0.01));
    } else {
        /* EnergyAware */
        nrHelper->SetSchedulerTypeId(NrMacSchedulerOfdmaPF::GetTypeId());
        nrHelper->SetSchedulerAttribute("FairnessIndex",DoubleValue(0.5));
    }

    nrHelper->SetGnbAntennaAttribute("NumRows",    UintegerValue(2));
    nrHelper->SetGnbAntennaAttribute("NumColumns", UintegerValue(2));
    nrHelper->SetUeAntennaAttribute("NumRows",     UintegerValue(1));
    nrHelper->SetUeAntennaAttribute("NumColumns",  UintegerValue(1));
    nrHelper->SetGnbPhyAttribute("TxPower", DoubleValue(40.0));
    nrHelper->SetUePhyAttribute("TxPower",  DoubleValue(23.0));

    NetDeviceContainer gnbDevs =
        nrHelper->InstallGnbDevice(gnbNodes, allBwps);
    NetDeviceContainer ueDevs  =
        nrHelper->InstallUeDevice(ueNodes, allBwps);

    internet.Install(ueNodes);
    Ipv4InterfaceContainer ueIfaces =
        epcHelper->AssignUeIpv4Address(ueDevs);
    for (uint32_t i = 0; i < ueNodes.GetN(); i++) {
        routeHelper.GetStaticRouting(
            ueNodes.Get(i)->GetObject<Ipv4>())
            ->SetDefaultRoute(
                epcHelper->GetUeDefaultGatewayAddress(), 1);
    }

    for (uint32_t i = 0; i < ueDevs.GetN(); i++)
        nrHelper->AttachToGnb(ueDevs.Get(i), gnbDevs.Get(0));

    /* ── Applications: downlink UDP remoteHost -> each UE ── */
    uint16_t dlPort = 1234;
    ApplicationContainer serverApps, clientApps;
    for (uint32_t i = 0; i < numUes; i++) {
        PacketSinkHelper sink(
            "ns3::UdpSocketFactory",
            InetSocketAddress(Ipv4Address::GetAny(), dlPort + i));
        serverApps.Add(sink.Install(ueNodes.Get(i)));

        UdpClientHelper client(ueIfaces.GetAddress(i), dlPort + i);
        client.SetAttribute("Interval",
                            TimeValue(MicroSeconds(200)));
        client.SetAttribute("MaxPackets",
                            UintegerValue(0xFFFFFFFF));
        client.SetAttribute("PacketSize", UintegerValue(1400));
        clientApps.Add(client.Install(remoteHost.Get(0)));
    }
    serverApps.Start(Seconds(0.5));
    serverApps.Stop(Seconds(simDuration));
    clientApps.Start(Seconds(0.5));
    clientApps.Stop(Seconds(simDuration - 0.2));

    /* ── Energy + split tracking (100 ms tick) ──
     * Simulates a Near-RT RIC xApp observing CPU utilisation and
     * switching the functional split when load crosses thresholds.
     */
    struct SimState {
        SplitMode mode     = OPTION8;
        double    energyJ  = 0.0;
        double    util     = 0.0;
        uint32_t  switches = 0;
    } state;
    if (splitMode != DYNAMIC) state.mode = splitMode;

    const double kTick = 0.1;
    std::function<void()> tick;
    tick = [&]() {
        if (Simulator::Now().GetSeconds() >= simDuration) return;
        double t    = Simulator::Now().GetSeconds();
        /* utilisation ramps from 0.2 to 0.8 over simDuration —
         * models a busy-hour traffic ramp                        */
        double util = 0.2 + 0.6 * (t / simDuration);
        state.util  = util;

        if (splitMode == DYNAMIC) {
            SplitMode prev = state.mode;
            if (state.mode == OPTION8 && util > em.util_high)
                state.mode = OPTION72;
            else if (state.mode == OPTION72 && util < em.util_low)
                state.mode = OPTION8;
            if (state.mode != prev) state.switches++;
        }

        int    rbs   = (int)(em.total_rbs * 0.75);
        double power = em.totalPower(rbs, util, state.mode);
        state.energyJ += power * kTick;

        Simulator::Schedule(Seconds(kTick), tick);
    };
    Simulator::Schedule(Seconds(0.5), tick);

    /* ── Flow monitor ── */
    FlowMonitorHelper fmHelper;
    Ptr<FlowMonitor>  monitor = fmHelper.InstallAll();

    Simulator::Stop(Seconds(simDuration));
    Simulator::Run();

    /* ── Collect results ── */
    monitor->CheckForLostPackets();
    auto classifier = DynamicCast<Ipv4FlowClassifier>(
        fmHelper.GetClassifier());
    auto stats = monitor->GetFlowStats();

    ResultsWriter writer(schedulerType, splitMode);
    std::vector<double> tputs;
    double totalTput = 0, totalDelay = 0, totalEnergy = 0;
    uint32_t nFlows  = 0;
    double   dur     = simDuration - 0.5;

    for (auto& [fid, fs] : stats) {
        auto t = classifier->FindFlow(fid);
        if (t.destinationPort < dlPort ||
            t.destinationPort >= dlPort + numUes) continue;

        uint32_t uid   = t.destinationPort - dlPort;
        double tput    = fs.rxBytes * 8.0 / (dur * 1e6);
        double delay   = fs.rxPackets > 0
                         ? fs.delaySum.GetSeconds() * 1e3
                           / fs.rxPackets : 0.0;
        double loss    = fs.txPackets > 0
                         ? 1.0 - (double)fs.rxPackets
                           / fs.txPackets : 0.0;
        double energy  = state.energyJ / numUes;

        writer.writeUe(uid, tput, delay, loss, energy);
        tputs.push_back(tput);
        totalTput   += tput;
        totalDelay  += delay;
        totalEnergy += energy;
        nFlows++;

        std::cout << "UE " << uid
                  << "  tput="   << std::fixed << std::setprecision(2)
                  << tput   << " Mbps"
                  << "  delay="  << delay   << " ms"
                  << "  energy=" << energy  << " J"
                  << "  split="  << splitName(state.mode) << "\n";
    }

    double avgDelay = nFlows > 0 ? totalDelay / nFlows : 0.0;
    double jainIdx  = jain(tputs);

    std::cout << "\n--- Summary ---\n"
              << "Total tput    : " << totalTput   << " Mbps\n"
              << "Avg delay     : " << avgDelay    << " ms\n"
              << "Jain fairness : " << jainIdx     << "\n"
              << "Total energy  : " << totalEnergy << " J\n"
              << "Split switches: " << state.switches << "\n\n";

    writer.writeSummary(totalTput, avgDelay, totalEnergy,
                        jainIdx, simDuration, state.switches);

    monitor->SerializeToXmlFile(
        "results/ns3/flowmon_" + splitArg + "_"
        + schedulerType + ".xml", true, true);

    Simulator::Destroy();
    return 0;
}