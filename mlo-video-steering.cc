/*
 * MLO Video Steering — Phases 1–6 (revised)
 *
 * Topology
 * --------
 *  1 AP-MLD   : dual-link (link 0 = 5 GHz 80 MHz, link 1 = 6 GHz 80 MHz)
 *  4 MLD STAs : 802.11be, both links active
 *  nLegacy    : 802.11ax STAs on 5 GHz only  (interference generators)
 *  1 Legacy AP: 802.11ax, 5 GHz only         (serves legacy STAs)
 *
 * Traffic
 * -------
 *  Downlink video: AP-MLD -> each MLD STA via UdpTraceClient (4K video trace)
 *    - ToS = 0xB8 -> DSCP EF -> WMM AC_VI (TID 5)
 *    - Streams staggered by 750 ms so I-frame bursts from different STAs
 *      do not coincide and overflow the shared MAC queue simultaneously.
 *  Interference: legacy AP -> each legacy STA via UdpClient (saturating CBR)
 *    - 1400-byte packets every 100 us (~112 Mbit/s per STA, 5 GHz only)
 *
 * Workflows
 * ---------
 *  --workflow=A  Default (no TTLM). Standard ns-3 MLO scheduler; AC_VI
 *                frames contend freely on both links via EDCA.
 *
 *  --workflow=B  TTLM Mode 2 static pinning (spec-compliant baseline).
 *                TIDs 4-7 (AC_VI + AC_VO) -> link 1 (6 GHz, legacy-free).
 *                TIDs 0-3 (AC_BE + AC_BK) -> link 0 (5 GHz).
 *                Applied once at association; never changes.
 *
 *  --workflow=C  HOL-delay-triggered dynamic TTLM (novel contribution).
 *                Every 20 ms the AP peeks at the AC_VI MAC queue head-of-line
 *                packet and computes its waiting time (HOL delay).
 *                  HOL > tau (10 ms)  => pin TIDs 4-7 to 6 GHz (same as B)
 *                  HOL < tau/2 (5 ms) => revert to dual-link (same as A)
 *                Hysteresis prevents rapid flapping at the boundary.
 *                HOL delay is a direct measure of queuing harm; it rises only
 *                when the AP cannot obtain TXOPs fast enough for video, unlike
 *                PHY occupancy which includes the AP's own successful TX time.
 *
 * Key parameters
 * --------------
 *  --queueSize   AC_VI MAC queue depth per AP (default 1000 packets).
 *                Set explicitly so it is a documented, reproducible parameter.
 *
 * Run:
 *  ./ns3 run "scratch/mlo-video-steering --nLegacy=6 --simTime=30"
 *  ./ns3 run "scratch/mlo-video-steering --nLegacy=6 --simTime=30 --workflow=B"
 *  ./ns3 run "scratch/mlo-video-steering --nLegacy=6 --simTime=30 --workflow=C"
 */

#include "ns3/ap-wifi-mac.h"
#include "ns3/boolean.h"
#include "ns3/command-line.h"
#include "ns3/config.h"
#include "ns3/eht-configuration.h"
#include "ns3/flow-monitor-helper.h"
#include "ns3/internet-stack-helper.h"
#include "ns3/ipv4-address-helper.h"
#include "ns3/ipv4-flow-classifier.h"
#include "ns3/log.h"
#include "ns3/mobility-helper.h"
#include "ns3/multi-model-spectrum-channel.h"
#include "ns3/neighbor-cache-helper.h"
#include "ns3/on-off-helper.h"
#include "ns3/packet-sink-helper.h"
#include "ns3/packet-sink.h"
#include "ns3/queue-size.h"
#include "ns3/rng-seed-manager.h"
#include "ns3/spectrum-wifi-helper.h"
#include "ns3/ssid.h"
#include "ns3/string.h"
#include "ns3/udp-client-server-helper.h"
#include "ns3/udp-server.h"
#include "ns3/uinteger.h"
#include "ns3/wifi-mac-queue.h"
#include "ns3/wifi-mpdu.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-static-setup-helper.h"
#include "ns3/wifi-utils.h"

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("MloVideoSteering");

// ── Workflow C: AP-MAC subclass ───────────────────────────────────────────────

/**
 * Thin subclass of ApWifiMac that exposes one additional public method,
 * SetTidLinkMapping(), wrapping the two protected WifiMac methods that
 * together enforce a runtime TID-to-link mapping change:
 *
 *   UpdateTidToLinkMapping() -- stores the new mapping in m_dlTidLinkMappings
 *   ApplyTidLinkMapping()    -- propagates the change to the queue scheduler
 *                              (BlockQueues/UnblockQueues per TID per link)
 *
 * Both calls are required.  UpdateTidToLinkMapping alone writes the data
 * structure but does NOT move packets; the scheduler only enforces the new
 * mapping after ApplyTidLinkMapping fires its block/unblock calls.
 */
class SteeringApWifiMac : public ApWifiMac
{
  public:
    /**
     * @return the TypeId of this class.
     */
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::SteeringApWifiMac")
                                .SetParent<ApWifiMac>()
                                .SetGroupName("Wifi")
                                .AddConstructor<SteeringApWifiMac>();
        return tid;
    }

    /**
     * Update the downlink TID-to-link mapping for one associated MLD STA
     * and immediately enforce it in the queue scheduler.
     *
     * @param staMldAddr  MLD MAC address of the target STA
     * @param dir         WifiDirection::DOWNLINK
     * @param mapping     new TID -> {linkId, ...} assignment
     */
    void SetTidLinkMapping(const Mac48Address& staMldAddr,
                           WifiDirection dir,
                           const WifiTidLinkMapping& mapping)
    {
        UpdateTidToLinkMapping(staMldAddr, dir, mapping);
        ApplyTidLinkMapping(staMldAddr, dir);
    }
};

NS_OBJECT_ENSURE_REGISTERED(SteeringApWifiMac);

// ── Workflow C: HOL-delay steering state ──────────────────────────────────────

namespace
{
/**
 * True when Workflow C has currently pinned AC_VI/AC_VO to 6 GHz.
 * Reset to false at the start of each simulation (before Schedule fires).
 */
bool s_pinned5G{false};
} // namespace

/**
 * Workflow C decision loop — runs every @p window milliseconds.
 *
 * Peeks at the head-of-line MPDU in the AP's shared AC_VI MAC queue and
 * measures how long it has been waiting (HOL delay).  Uses a two-threshold
 * hysteresis:
 *
 *   HOL > tau      => pin TIDs 4-7 to link 1 (6 GHz) — contention is harming video
 *   HOL < tau/2    => revert to dual-link            — queue is draining well
 *   tau/2 <= HOL <= tau => hold current state        — avoid flapping
 *
 * HOL delay is the right signal here because:
 *  - It rises only when the AP cannot get TXOPs, i.e., when EDCA contention
 *    directly harms in-flight video frames.
 *  - It is unaffected by the AP's own successful transmissions (which inflate
 *    PHY-occupancy-based signals).
 *  - It responds to contention on whichever link is actually used, not a
 *    fixed link assumed to be congested.
 *
 * @param apMac    the SteeringApWifiMac of the AP-MLD
 * @param staDevs  all MLD STA WifiNetDevices
 * @param tau      HOL threshold to trigger 6 GHz pin (10 ms recommended)
 * @param tauHyst  HOL threshold to revert to dual-link (tau/2 recommended)
 * @param window   measurement and decision interval (20 ms recommended)
 * @param simEnd   stop rescheduling at this simulation time
 */
static void
WorkflowCCheck(Ptr<SteeringApWifiMac> apMac,
               NetDeviceContainer staDevs,
               Time tau,
               Time tauHyst,
               Time window,
               Time simEnd)
{
    // ── Measure HOL delay on the shared AC_VI queue ────────────────────────
    Time holDelay{0};
    Ptr<const WifiMpdu> front = apMac->GetTxopQueue(AC_VI)->Peek();
    if (front)
    {
        holDelay = Simulator::Now() - front->GetTimestamp();
    }

    // ── Hysteresis state machine ───────────────────────────────────────────
    bool stateChanged = false;
    WifiTidLinkMapping mapping;

    if (!s_pinned5G && holDelay > tau)
    {
        // Queue front has been waiting too long — steer video to 6 GHz only.
        s_pinned5G   = true;
        stateChanged = true;
        for (uint8_t tid : {4, 5, 6, 7})
        {
            mapping[tid] = {1}; // link 1 = 6 GHz
        }
    }
    else if (s_pinned5G && holDelay < tauHyst)
    {
        // Queue draining fine — revert to dual-link to reclaim 5 GHz capacity.
        s_pinned5G   = false;
        stateChanged = true;
        for (uint8_t tid : {4, 5, 6, 7})
        {
            mapping[tid] = {0, 1}; // both links
        }
    }
    // If neither threshold crossed: hold current state (no mapping change).

    if (stateChanged)
    {
        for (uint32_t i = 0; i < staDevs.GetN(); ++i)
        {
            Mac48Address addr =
                DynamicCast<WifiNetDevice>(staDevs.Get(i))->GetMac()->GetAddress();
            apMac->SetTidLinkMapping(addr, WifiDirection::DOWNLINK, mapping);
        }
    }

    // ── Reschedule ────────────────────────────────────────────────────────
    if (Simulator::Now() + window < simEnd)
    {
        Simulator::Schedule(window,
                            &WorkflowCCheck,
                            apMac,
                            staDevs,
                            tau,
                            tauHyst,
                            window,
                            simEnd);
    }
}

// ── Helpers ───────────────────────────────────────────────────────────────────

/**
 * Print a one-line FlowMonitor summary per active flow.
 *
 * @param monitor     the FlowMonitor instance
 * @param classifier  the Ipv4FlowClassifier associated with the monitor
 * @param simTime     simulation duration (used for context only)
 */
static void
PrintFlowStats(Ptr<FlowMonitor> monitor, Ptr<Ipv4FlowClassifier> classifier, Time simTime)
{
    monitor->CheckForLostPackets();
    auto stats = monitor->GetFlowStats();

    std::cout << "\n=== FlowMonitor Summary ===\n";
    double totalTput = 0;
    for (auto& [id, fs] : stats)
    {
        if (fs.rxPackets == 0)
        {
            continue;
        }
        auto   t     = classifier->FindFlow(id);
        double dur   = fs.timeLastRxPacket.GetSeconds() - fs.timeFirstTxPacket.GetSeconds();
        double tput  = (dur > 0) ? fs.rxBytes * 8.0 / dur / 1e6 : 0;
        double delay = fs.delaySum.GetMilliSeconds() / fs.rxPackets;
        double jitter =
            (fs.rxPackets > 1) ? fs.jitterSum.GetMilliSeconds() / (fs.rxPackets - 1) : 0;
        double pdr = 100.0 * fs.rxPackets / std::max(fs.txPackets, (uint32_t)1);
        totalTput += tput;
        std::cout << "Flow " << id << "  " << t.sourceAddress << " -> "
                  << t.destinationAddress << "\n"
                  << "  Tx=" << fs.txPackets << "  Rx=" << fs.rxPackets
                  << "  Lost=" << fs.lostPackets << "  PDR=" << pdr << " %\n"
                  << "  Tput=" << tput << " Mbit/s"
                  << "  MeanDelay=" << delay << " ms"
                  << "  Jitter=" << jitter << " ms\n";
    }
    std::cout << "Total video throughput: " << totalTput << " Mbit/s\n";
}

// ── Main ─────────────────────────────────────────────────────────────────────

int
main(int argc, char* argv[])
{
    // ── Parameters ────────────────────────────────────────────────────────
    bool        pcap{false};
    uint32_t    nMldSta{4};
    uint32_t    nLegacy{6};
    double      apStaDist{5.0};
    double      legacyDist{8.0};
    Time        simTime{"30s"};
    std::string traceFile{"video_4k.ns3trace"};
    uint32_t    seed{1};
    std::string workflow{"A"};    // "A", "B", or "C"
    uint32_t    queueSize{1000};  // AC_VI queue depth in packets
    std::string outputXml{""};    // override output XML path ("" = auto)

    CommandLine cmd(__FILE__);
    cmd.AddValue("pcap",      "Enable PCAP on AP link 0",               pcap);
    cmd.AddValue("nMldSta",   "Number of MLD video STAs",               nMldSta);
    cmd.AddValue("nLegacy",   "Number of legacy 5 GHz interference STAs", nLegacy);
    cmd.AddValue("simTime",   "Simulation duration",                    simTime);
    cmd.AddValue("traceFile", "Path to ns-3 video trace file",          traceFile);
    cmd.AddValue("seed",      "RNG seed",                               seed);
    cmd.AddValue("workflow",  "Steering workflow: A, B, or C",          workflow);
    cmd.AddValue("queueSize", "AC_VI MAC queue depth (packets)",        queueSize);
    cmd.AddValue("outputXml", "Override output XML filename",           outputXml);
    cmd.Parse(argc, argv);

    RngSeedManager::SetSeed(seed);

    std::cout << "=== MLO Video Steering | Workflow " << workflow
              << " | nLegacy=" << nLegacy
              << " | seed=" << seed
              << " | queueSize=" << queueSize << " ===\n";

    // ── Shared spectrum channels ──────────────────────────────────────────
    // ch5 is shared by both the MLD AP (link 0) and the legacy AP.
    // ch6 is exclusive to MLD devices — no legacy node is attached here.
    auto ch5 = CreateObject<MultiModelSpectrumChannel>();
    ch5->AddPropagationLossModel(CreateObject<LogDistancePropagationLossModel>());

    auto ch6 = CreateObject<MultiModelSpectrumChannel>();
    {
        auto loss = CreateObject<LogDistancePropagationLossModel>();
        // 6 GHz attenuates faster than 5 GHz; 48 dB reference loss at 1 m.
        loss->SetAttribute("ReferenceLoss", DoubleValue(48));
        ch6->AddPropagationLossModel(loss);
    }

    // ── MLD AP + MLD STAs (802.11be, dual-link) ───────────────────────────
    NodeContainer apNode;
    apNode.Create(1);
    NodeContainer mldStaNodes;
    mldStaNodes.Create(nMldSta);

    WifiHelper wifiMld;
    wifiMld.SetStandard(WIFI_STANDARD_80211be);
    // Link 0 (5 GHz): EHT MCS9, control frames at 54 Mbps OFDM
    wifiMld.SetRemoteStationManager((uint8_t)0,
                                    "ns3::ConstantRateWifiManager",
                                    "DataMode",
                                    StringValue("EhtMcs9"),
                                    "ControlMode",
                                    StringValue("OfdmRate54Mbps"));
    // Link 1 (6 GHz): EHT MCS9 for both data and control
    wifiMld.SetRemoteStationManager((uint8_t)1,
                                    "ns3::ConstantRateWifiManager",
                                    "DataMode",
                                    StringValue("EhtMcs9"),
                                    "ControlMode",
                                    StringValue("EhtMcs9"));

    // Workflow B: TTLM Mode 2 — pin AC_VI+AC_VO (TIDs 4-7) to 6 GHz,
    // AC_BE+AC_BK (TIDs 0-3) to 5 GHz.  Applied at association time via
    // WifiStaticSetupHelper; never changes during the simulation.
    if (workflow == "B")
    {
        wifiMld.ConfigEhtOptions("TidToLinkMappingDl",
                                  StringValue("4,5,6,7 1; 0,1,2,3 0"));
        std::cout << "Workflow B: TIDs 4-7 (AC_VI+AC_VO) -> link 1 (6 GHz),"
                     " TIDs 0-3 (AC_BE+AC_BK) -> link 0 (5 GHz)\n";
    }

    Config::Set("/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/HeConfiguration/GuardInterval",
                TimeValue(NanoSeconds(800)));

    SpectrumWifiPhyHelper phyMld(2);
    phyMld.SetPcapDataLinkType(WifiPhyHelper::DLT_IEEE802_11_RADIO);
    phyMld.Set(0, "ChannelSettings", StringValue("{0, 80, BAND_5GHZ, 0}"));
    phyMld.AddChannel(ch5, WIFI_SPECTRUM_5_GHZ);
    phyMld.Set(1, "ChannelSettings", StringValue("{0, 80, BAND_6GHZ, 0}"));
    phyMld.AddChannel(ch6, WIFI_SPECTRUM_6_GHZ);

    Ssid mldSsid("ns3-mlo-video");
    WifiMacHelper macMld;

    macMld.SetType("ns3::StaWifiMac", "Ssid", SsidValue(mldSsid));
    NetDeviceContainer mldStaDevs = wifiMld.Install(phyMld, macMld, mldStaNodes);

    // Workflow C requires SteeringApWifiMac so the decision loop can call
    // SetTidLinkMapping() at runtime.  Workflows A and B use standard ApWifiMac.
    if (workflow == "C")
    {
        macMld.SetType("ns3::SteeringApWifiMac",
                       "EnableBeaconJitter",
                       BooleanValue(false),
                       "BeaconGeneration",
                       BooleanValue(false),
                       "Ssid",
                       SsidValue(mldSsid));
    }
    else
    {
        macMld.SetType("ns3::ApWifiMac",
                       "EnableBeaconJitter",
                       BooleanValue(false),
                       "BeaconGeneration",
                       BooleanValue(false),
                       "Ssid",
                       SsidValue(mldSsid));
    }
    NetDeviceContainer apDev = wifiMld.Install(phyMld, macMld, apNode);

    // ── Set AC_VI queue depth on the AP explicitly ────────────────────────
    // Default is 500 packets (ns-3 built-in).  We use 1000 to match a
    // realistic high-end AP buffer and document it as a sweep parameter.
    // Applied after device installation so the queue object exists.
    Config::Set(
        "/NodeList/0/DeviceList/*/$ns3::WifiNetDevice/Mac/$ns3::WifiMac/VI_Txop/Queue/MaxSize",
        QueueSizeValue(QueueSize(std::to_string(queueSize) + "p")));

    // ── Static association + Block-ACK setup ─────────────────────────────
    {
        auto apWifiDev = DynamicCast<WifiNetDevice>(apDev.Get(0));
        WifiStaticSetupHelper::SetStaticAssociation(apWifiDev, mldStaDevs);
        WifiStaticSetupHelper::SetStaticBlockAck(apWifiDev, mldStaDevs, {0, 1});
    }

    // ── Workflow C: arm the HOL-delay decision loop ───────────────────────
    if (workflow == "C")
    {
        auto apWifiDev  = DynamicCast<WifiNetDevice>(apDev.Get(0));
        auto steeringMac = DynamicCast<SteeringApWifiMac>(apWifiDev->GetMac());
        NS_ABORT_MSG_IF(!steeringMac, "Workflow C requires SteeringApWifiMac");

        // HOL thresholds and decision window
        Time tau     = MilliSeconds(10); // pin when HOL exceeds half a frame period
        Time tauHyst = MilliSeconds(5);  // unpin when HOL drops below tau/2
        Time window  = MilliSeconds(20); // one video frame at 50 fps

        std::cout << "Workflow C: HOL tau=" << tau.GetMilliSeconds() << " ms"
                  << "  hyst=" << tauHyst.GetMilliSeconds() << " ms"
                  << "  window=" << window.GetMilliSeconds() << " ms\n";

        // Reset hysteresis state for this simulation run
        s_pinned5G = false;

        // First decision fires after one full window so the queue has had
        // time to receive at least one video stream's initial packets.
        Simulator::Schedule(window,
                            &WorkflowCCheck,
                            steeringMac,
                            mldStaDevs,
                            tau,
                            tauHyst,
                            window,
                            simTime + MilliSeconds(2));
    }

    // ── Legacy AP + Legacy STAs (802.11ax, 5 GHz only) ───────────────────
    NodeContainer legacyApNode;
    NodeContainer legacyStaNodes;
    NetDeviceContainer legacyApDev;
    NetDeviceContainer legacyStaDevs;

    if (nLegacy > 0)
    {
        legacyApNode.Create(1);
        legacyStaNodes.Create(nLegacy);

        SpectrumWifiPhyHelper phyLegacy(1);
        phyLegacy.Set(0, "ChannelSettings", StringValue("{0, 80, BAND_5GHZ, 0}"));
        phyLegacy.AddChannel(ch5, WIFI_SPECTRUM_5_GHZ);

        WifiHelper wifiLegacy;
        wifiLegacy.SetStandard(WIFI_STANDARD_80211ax);
        wifiLegacy.SetRemoteStationManager("ns3::ConstantRateWifiManager",
                                           "DataMode",
                                           StringValue("HeMcs7"),
                                           "ControlMode",
                                           StringValue("OfdmRate54Mbps"));

        Ssid legacySsid("ns3-legacy");
        WifiMacHelper macLegacy;

        macLegacy.SetType("ns3::StaWifiMac", "Ssid", SsidValue(legacySsid));
        legacyStaDevs = wifiLegacy.Install(phyLegacy, macLegacy, legacyStaNodes);

        macLegacy.SetType("ns3::ApWifiMac",
                          "EnableBeaconJitter",
                          BooleanValue(false),
                          "Ssid",
                          SsidValue(legacySsid));
        legacyApDev = wifiLegacy.Install(phyLegacy, macLegacy, legacyApNode);
    }

    // ── Mobility ──────────────────────────────────────────────────────────
    // MLD AP at origin; MLD STAs in an arc at apStaDist metres.
    {
        MobilityHelper mob;
        Ptr<ListPositionAllocator> pos = CreateObject<ListPositionAllocator>();
        pos->Add(Vector(0.0, 0.0, 0.0)); // AP

        double angleStep = 2 * M_PI / nMldSta;
        for (uint32_t i = 0; i < nMldSta; ++i)
        {
            double angle = i * angleStep;
            pos->Add(Vector(apStaDist * std::cos(angle), apStaDist * std::sin(angle), 0));
        }
        mob.SetPositionAllocator(pos);
        mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mob.Install(apNode);
        mob.Install(mldStaNodes);
    }
    // Legacy AP at (3,3,0); legacy STAs in a ring at legacyDist metres.
    if (nLegacy > 0)
    {
        MobilityHelper mob;
        Ptr<ListPositionAllocator> pos = CreateObject<ListPositionAllocator>();
        pos->Add(Vector(3.0, 3.0, 0.0)); // legacy AP

        double angleStep = 2 * M_PI / nLegacy;
        for (uint32_t i = 0; i < nLegacy; ++i)
        {
            double angle = i * angleStep;
            pos->Add(
                Vector(3.0 + legacyDist * std::cos(angle), 3.0 + legacyDist * std::sin(angle), 0));
        }
        mob.SetPositionAllocator(pos);
        mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mob.Install(legacyApNode);
        mob.Install(legacyStaNodes);
    }

    // ── Internet stack ────────────────────────────────────────────────────
    InternetStackHelper stack;
    stack.Install(apNode);
    stack.Install(mldStaNodes);

    Ipv4AddressHelper addr;
    addr.SetBase("10.1.1.0", "255.255.255.0");
    Ipv4InterfaceContainer mldStaIfaces = addr.Assign(mldStaDevs);
    addr.Assign(apDev);

    if (nLegacy > 0)
    {
        stack.Install(legacyApNode);
        stack.Install(legacyStaNodes);
        addr.SetBase("10.1.2.0", "255.255.255.0");
        addr.Assign(legacyApDev);
        Ipv4InterfaceContainer legacyStaIfaces = addr.Assign(legacyStaDevs);

        // Saturating CBR from legacy AP to each legacy STA (5 GHz only).
        // Starts at t=1 s to let the MLD association complete first.
        uint16_t bgPort = 8000;
        for (uint32_t i = 0; i < nLegacy; ++i)
        {
            UdpServerHelper bgServer(bgPort + i);
            bgServer.Install(legacyStaNodes.Get(i)).Start(Seconds(0));

            UdpClientHelper bgClient(legacyStaIfaces.GetAddress(i), bgPort + i);
            bgClient.SetAttribute("MaxPackets", UintegerValue(0xFFFFFFFF));
            bgClient.SetAttribute("Interval", TimeValue(MicroSeconds(100)));
            bgClient.SetAttribute("PacketSize", UintegerValue(1400));
            auto clientApp = bgClient.Install(legacyApNode);
            clientApp.Start(Seconds(1));
            clientApp.Stop(simTime + MilliSeconds(1));
        }
    }

    NeighborCacheHelper nbCache;
    nbCache.PopulateNeighborCache();

    // ── Video application: AP -> each MLD STA (downlink, AC_VI) ───────────
    // Streams are staggered by 750 ms (one GoP interval at 24 fps with GoP=18)
    // so that I-frame bursts from the four streams do not arrive at the AP's
    // AC_VI queue simultaneously.  Simultaneous I-frame bursts from all four
    // streams would overflow the 1000-packet queue (each I-frame ~256-438
    // packets) and produce artificially high packet loss unrelated to channel
    // conditions.  With the stagger, the worst-case burst is one stream's
    // I-frame (~438 packets) not four (up to ~1752 packets).
    uint16_t videoPort = 9;
    UdpServerHelper videoServer(videoPort);
    ApplicationContainer serverApps = videoServer.Install(mldStaNodes);
    serverApps.Start(Seconds(0));
    serverApps.Stop(simTime + MilliSeconds(1));

    for (uint32_t i = 0; i < nMldSta; ++i)
    {
        UdpTraceClientHelper traceClient(mldStaIfaces.GetAddress(i), videoPort, traceFile);
        traceClient.SetAttribute("MaxPacketSize", UintegerValue(1400));
        traceClient.SetAttribute("Tos", UintegerValue(0xB8));
        auto app = traceClient.Install(apNode);
        // Stagger start: stream i begins at 10 + i*750 ms
        app.Start(MilliSeconds(10) + i * MilliSeconds(750));
        app.Stop(simTime + MilliSeconds(1));
    }

    // ── PCAP ──────────────────────────────────────────────────────────────
    if (pcap)
    {
        phyMld.EnablePcap("mlo-ap-5g", apDev.Get(0), false, true);
    }

    // ── FlowMonitor ───────────────────────────────────────────────────────
    FlowMonitorHelper fmHelper;
    Ptr<FlowMonitor> monitor = fmHelper.InstallAll();
    auto classifier = DynamicCast<Ipv4FlowClassifier>(fmHelper.GetClassifier());

    Simulator::Stop(simTime + MilliSeconds(2));
    Simulator::Run();

    PrintFlowStats(monitor, classifier, simTime);

    std::string xmlFile = outputXml.empty()
                              ? "mlo-steering-wf" + workflow + "-results.xml"
                              : outputXml;
    monitor->SerializeToXmlFile(xmlFile, true, true);
    std::cout << "\nResults written to " << xmlFile << "\n";

    Simulator::Destroy();
    return 0;
}
