/*
 * mlo-tcp-reorder.cc
 *
 * Research question
 * -----------------
 * Does packet reordering across IEEE 802.11be multi-link paths explain the TCP
 * throughput gap observed in real-world MLO deployments, and can per-flow link
 * assignment eliminate it without abandoning the dual-link architecture?
 *
 * Configurations
 * --------------
 *   ax-5G       802.11ax, 5 GHz only, 80 MHz     — legacy baseline
 *   be-6G       802.11be, 6 GHz only, 80 MHz     — Wi-Fi 7 single-band ceiling
 *   MLO-default 802.11be, 5 GHz + 6 GHz, default ns-3 multi-link scheduler
 *   MLO-perflow 802.11be, 5 GHz + 6 GHz, per-STA TTLM pinning (reordering fix)
 *
 * Traffic
 * -------
 *   Primary   : 4 TCP BulkSend flows, AP -> each MLD STA (downlink)
 *   Background: nLegacy 802.11ax STAs on 5 GHz saturating their own AP
 *               (creates asymmetric congestion on the 5 GHz link)
 *
 * Outputs (per run, controlled by --prefix)
 * ------------------------------------------
 *   {prefix}_flowmon.xml          FlowMonitor XML
 *   {prefix}_flow{N}_cwnd.csv     cwnd (bytes) sampled on every change, flow N
 *   {prefix}_flow{N}_ssthresh.csv ssthresh sampled on every change, flow N
 *   stdout summary                aggregate throughput + cwnd-halving count
 *
 * MLO-perflow pinning rule
 * ------------------------
 *   STA 0, 1 -> TIDs 0-7 map to link 1 (6 GHz only)
 *   STA 2, 3 -> TIDs 0-7 map to link 0 (5 GHz only)
 * Each flow stays on exactly one link -> no cross-link reordering is possible.
 *
 * Run examples
 * ------------
 *   ./ns3 run "scratch/mlo-tcp-reorder --config=MLO-default --nLegacy=6 --seed=1"
 *   ./ns3 run "scratch/mlo-tcp-reorder --config=MLO-perflow --nLegacy=6 --seed=1"
 *   ./ns3 run "scratch/mlo-tcp-reorder --config=ax-5G --nLegacy=0"
 *   ./ns3 run "scratch/mlo-tcp-reorder --config=be-6G --nLegacy=10"
 */

#include "ns3/applications-module.h"
#include "ns3/boolean.h"
#include "ns3/bulk-send-helper.h"
#include "ns3/command-line.h"
#include "ns3/config.h"
#include "ns3/double.h"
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
#include "ns3/tcp-linux-reno.h"
#include "ns3/tcp-socket-base.h"
#include "ns3/udp-client-server-helper.h"
#include "ns3/uinteger.h"
#include "ns3/wifi-net-device.h"
#include "ns3/wifi-static-setup-helper.h"
#include "ns3/wifi-utils.h"
#include "ns3/ap-wifi-mac.h"

#include <array>
#include <fstream>
#include <map>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("MloTcpReorder");

// ── SteeringApWifiMac (same as mlo-video-steering.cc) ────────────────────────

/**
 * Thin ApWifiMac subclass that exposes a public SetTidLinkMapping() method for
 * runtime per-STA TTLM updates needed by the MLO-perflow configuration.
 */
class SteeringApWifiMac : public ApWifiMac
{
  public:
    /**
     * @return the TypeId of this class.
     */
    static TypeId
    GetTypeId()
    {
        static TypeId tid = TypeId("ns3::SteeringApWifiMac")
                                .SetParent<ApWifiMac>()
                                .SetGroupName("Wifi")
                                .AddConstructor<SteeringApWifiMac>();
        return tid;
    }

    /**
     * Update the downlink TID-to-link mapping for one associated MLD STA and
     * immediately enforce it in the queue scheduler.
     *
     * @param staMldAddr MLD MAC address of the target STA
     * @param dir        must be WifiDirection::DOWNLINK
     * @param mapping    new TID -> {linkId,...} assignment
     */
    void
    SetTidLinkMapping(const Mac48Address& staMldAddr,
                      WifiDirection dir,
                      const WifiTidLinkMapping& mapping)
    {
        UpdateTidToLinkMapping(staMldAddr, dir, mapping);
        ApplyTidLinkMapping(staMldAddr, dir);
    }
};

NS_OBJECT_ENSURE_REGISTERED(SteeringApWifiMac);

// ── Per-flow TCP trace state ──────────────────────────────────────────────────

namespace
{
/** Output streams for cwnd CSV files, keyed by flow index. */
std::map<uint32_t, std::ofstream> g_cwndFiles;

/** Output streams for ssthresh CSV files, keyed by flow index. */
std::map<uint32_t, std::ofstream> g_ssthreshFiles;

/** Number of cwnd halvings detected per flow (proxy for reordering events). */
std::map<uint32_t, uint32_t> g_halvings;

/** Previous cwnd value per flow, used to detect halvings. */
std::map<uint32_t, uint32_t> g_prevCwnd;

/** Output streams for per-flow RTT CSV files. */
std::map<uint32_t, std::ofstream> g_rttFiles;

/** Output streams for per-flow reordering depth CSV files (receiver side). */
std::map<uint32_t, std::ofstream> g_reorderFiles;

/** Next expected TCP receive sequence number per flow (receiver side). */
std::map<uint32_t, uint32_t> g_nextExpSeq;

/** Maximum out-of-order gap observed per flow, in bytes. */
std::map<uint32_t, uint32_t> g_maxReorderDepth;

/** Cumulative PHY-layer bytes transmitted per link (0 = 5 GHz, 1 = 6 GHz). */
std::array<uint64_t, 2> g_linkTxBytes{};

/** Per-link throughput CSV file. */
std::ofstream g_linkTputFile;
} // namespace

/**
 * Called every time the TCP sender's congestion window changes.
 * Records the new value to CSV and counts drops > 40% as reordering events.
 *
 * @param flowId index of the TCP flow (0..nFlows-1)
 * @param oldVal previous cwnd in bytes
 * @param newVal new cwnd in bytes
 */
static void
CwndTracer(uint32_t flowId, uint32_t oldVal, uint32_t newVal)
{
    g_cwndFiles[flowId] << Simulator::Now().GetSeconds() << "," << newVal << "\n";

    // Detect cwnd halvings: a drop of > 40% indicates fast retransmit or timeout.
    // In a no-random-loss simulation, these are primarily caused by reordering.
    if (oldVal > 0 && newVal < oldVal * 60 / 100)
    {
        g_halvings[flowId]++;
    }
    g_prevCwnd[flowId] = newVal;
}

/**
 * Called every time the slow-start threshold changes.
 *
 * @param flowId index of the TCP flow
 * @param oldVal previous ssthresh in bytes
 * @param newVal new ssthresh in bytes
 */
static void
SsthreshTracer(uint32_t flowId, uint32_t oldVal, uint32_t newVal)
{
    g_ssthreshFiles[flowId] << Simulator::Now().GetSeconds() << "," << newVal << "\n";
}

/**
 * Called on every RTT estimate update at the TCP sender.
 *
 * @param flowId flow index
 * @param oldRtt previous RTT estimate
 * @param newRtt new RTT estimate
 */
static void
RttTracer(uint32_t flowId, Time /*oldRtt*/, Time newRtt)
{
    g_rttFiles[flowId] << Simulator::Now().GetSeconds()
                       << "," << newRtt.GetMilliSeconds() << "\n";
}

/**
 * Called when the AP PHY finishes transmitting a packet (any frame type).
 * Used to accumulate per-link byte counts for utilisation measurement.
 *
 * @param linkId 0 = 5 GHz link, 1 = 6 GHz link
 * @param pkt    the transmitted packet (PPDU payload)
 */
static void
LinkPhyTxEndTracer(uint32_t linkId, Ptr<const Packet> pkt)
{
    g_linkTxBytes[linkId] += pkt->GetSize();
}

/**
 * Periodically writes cumulative per-link byte counts to CSV (every 1 s).
 * Reschedules itself until the simulation ends.
 */
static void
LogLinkThroughput()
{
    g_linkTputFile << Simulator::Now().GetSeconds()
                   << "," << g_linkTxBytes[0]
                   << "," << g_linkTxBytes[1] << "\n";
    Simulator::Schedule(Seconds(1.0), &LogLinkThroughput);
}

/**
 * Receiver-side trace: fires for every TCP segment delivered to the
 * PacketSink socket.  Detects out-of-order arrivals by comparing the
 * segment's sequence number against the next expected sequence.
 *
 * @param flowId  flow index
 * @param pkt     segment payload (header already stripped)
 * @param hdr     TCP header of the arriving segment
 */
static void
RxSeqTracer(uint32_t flowId,
            Ptr<const Packet> pkt,
            const TcpHeader& hdr,
            Ptr<const TcpSocketBase> /*sock*/)
{
    uint32_t seq  = hdr.GetSequenceNumber().GetValue();
    uint32_t& exp = g_nextExpSeq[flowId];

    // Zero-size segments (pure ACKs, FINs) carry no data sequence; skip them.
    if (pkt->GetSize() == 0)
    {
        return;
    }

    if (exp == 0)
    {
        // First DATA segment — initialise expected next sequence.
        exp = seq + static_cast<uint32_t>(pkt->GetSize());
        return;
    }

    if (seq > exp)
    {
        uint32_t gap = seq - exp;
        // Gaps larger than ~100 segments indicate a tracker desync (e.g., the
        // trace was connected mid-flow and the first seen packet was a stale
        // retransmission with a low seq number).  Re-initialise rather than
        // logging a bogus OOO event.
        static constexpr uint32_t MAX_PLAUSIBLE_GAP = 100 * 1448; // ~100 segments
        if (gap <= MAX_PLAUSIBLE_GAP)
        {
            g_maxReorderDepth[flowId] = std::max(g_maxReorderDepth[flowId], gap);
            g_reorderFiles[flowId] << Simulator::Now().GetSeconds()
                                   << "," << gap << "\n";
        }
        else
        {
            // Tracker out of sync — re-anchor to this segment.
            exp = seq + static_cast<uint32_t>(pkt->GetSize());
        }
    }
    else if (seq + static_cast<uint32_t>(pkt->GetSize()) > exp)
    {
        // In-order or gap-filling segment: advance expected pointer.
        exp = seq + static_cast<uint32_t>(pkt->GetSize());
    }
}

/**
 * Connect CongestionWindow and SlowStartThreshold trace sources on the TCP
 * socket owned by a BulkSendApplication.  Called via Simulator::Schedule a
 * short time after app start so the socket and connection are fully established.
 *
 * @param app    the BulkSendApplication whose socket will be traced
 * @param flowId the flow index used as the CSV file key
 */
static void
ConnectTcpTraces(Ptr<Application> app, uint32_t flowId)
{
    auto bulk = DynamicCast<BulkSendApplication>(app);
    NS_ABORT_MSG_IF(!bulk, "ConnectTcpTraces: app is not a BulkSendApplication");

    auto socket = DynamicCast<TcpSocketBase>(bulk->GetSocket());
    if (!socket)
    {
        NS_LOG_WARN("ConnectTcpTraces: flow " << flowId << " socket not ready; skipping");
        return;
    }

    socket->TraceConnectWithoutContext("CongestionWindow",
                                      MakeBoundCallback(&CwndTracer, flowId));
    socket->TraceConnectWithoutContext("SlowStartThreshold",
                                      MakeBoundCallback(&SsthreshTracer, flowId));
    socket->TraceConnectWithoutContext("RTT",
                                      MakeBoundCallback(&RttTracer, flowId));
}

/**
 * Connect the receiver-side Rx trace on sockets accepted by a PacketSink.
 * Scheduled at t=2 s so all TCP handshakes are complete.
 *
 * @param sinkApp the PacketSink application
 * @param flowId  flow index
 */
static void
ConnectRxTraces(Ptr<Application> sinkApp, uint32_t flowId)
{
    auto sink = DynamicCast<PacketSink>(sinkApp);
    NS_ABORT_MSG_IF(!sink, "ConnectRxTraces: app is not a PacketSink");

    for (auto& sock : sink->GetAcceptedSockets())
    {
        auto tcpSock = DynamicCast<TcpSocketBase>(sock);
        if (tcpSock)
        {
            tcpSock->TraceConnectWithoutContext(
                "Rx", MakeBoundCallback(&RxSeqTracer, flowId));
        }
    }
}

// ── FlowMonitor summary printer ───────────────────────────────────────────────

/**
 * Print a FlowMonitor summary, returning the aggregate downlink TCP throughput.
 *
 * Only TCP flows (proto=6) whose destination port is in [tcpBasePort,
 * tcpBasePort+nFlows) are counted in the aggregate.  This isolates the
 * downlink BulkSend flows from TCP ACKs and background UDP legacy flows.
 *
 * @param monitor      the FlowMonitor instance
 * @param classifier   the Ipv4FlowClassifier
 * @param warmup       exclude traffic before this time from throughput calc
 * @param tcpBasePort  base destination port of the TCP flows (default 9)
 * @param nFlows       number of TCP downlink flows to count
 * @return aggregate downlink TCP throughput (Mbit/s)
 */
static double
PrintFlowStats(Ptr<FlowMonitor> monitor,
               Ptr<Ipv4FlowClassifier> classifier,
               Time warmup,
               uint16_t tcpBasePort = 9,
               uint32_t nFlows = 4)
{
    monitor->CheckForLostPackets();
    auto   stats     = monitor->GetFlowStats();
    double tcpTput   = 0.0; // downlink TCP only
    double totalAll  = 0.0; // all flows (for reference)

    std::cout << "\n=== FlowMonitor Summary ===\n";
    for (auto& [id, fs] : stats)
    {
        if (fs.rxPackets == 0)
        {
            continue;
        }
        auto t = classifier->FindFlow(id);

        // Exclude warmup period from throughput calculation.
        double startSec = std::max(fs.timeFirstTxPacket.GetSeconds(), warmup.GetSeconds());
        double dur      = fs.timeLastRxPacket.GetSeconds() - startSec;
        double tput     = (dur > 0) ? fs.rxBytes * 8.0 / dur / 1e6 : 0.0;
        double delay    = fs.delaySum.GetMilliSeconds() / (double)fs.rxPackets;
        double pdr      = 100.0 * fs.rxPackets / std::max(fs.txPackets, (uint32_t)1);

        // Determine if this is a downlink TCP flow we should count.
        bool isTcpDownlink = (t.protocol == 6) &&
                             (t.destinationPort >= tcpBasePort) &&
                             (t.destinationPort < (uint16_t)(tcpBasePort + nFlows));

        totalAll += tput;
        if (isTcpDownlink)
        {
            tcpTput += tput;
        }

        // Label type for readability.
        std::string label = isTcpDownlink     ? "[TCP-DL]"
                           : (t.protocol == 6) ? "[TCP-ACK]"
                                               : "[UDP-BG]";

        std::cout << "  " << label << " Flow " << id
                  << "  " << t.sourceAddress << " -> " << t.destinationAddress
                  << "  port " << t.destinationPort << "\n"
                  << "    Tx=" << fs.txPackets << "  Rx=" << fs.rxPackets
                  << "  Lost=" << fs.lostPackets << "  PDR=" << pdr << "%\n"
                  << "    Tput=" << tput << " Mbit/s  MeanDelay=" << delay << " ms\n";
    }
    std::cout << "  --- Downlink TCP aggregate: " << tcpTput << " Mbit/s"
              << "  (all flows: " << totalAll << " Mbit/s)\n";
    return tcpTput;
}

// ── Main ─────────────────────────────────────────────────────────────────────

int
main(int argc, char* argv[])
{
    // ── Parameters ────────────────────────────────────────────────────────
    std::string config{"MLO-default"}; // ax-5G | be-6G | MLO-default | MLO-perflow
    uint32_t    nLegacy{6};            // legacy 802.11ax interference nodes on 5 GHz
    uint32_t    seed{1};               // RNG seed
    double      simTimeSec{30.0};      // simulation duration in seconds
    std::string prefix{"results/tcp"}; // output file prefix
    bool        pcap{false};           // enable PCAP on AP

    CommandLine cmd(__FILE__);
    cmd.AddValue("config",   "ax-5G | be-6G | MLO-default | MLO-perflow", config);
    cmd.AddValue("nLegacy",  "Legacy 802.11ax interference STAs on 5 GHz",  nLegacy);
    cmd.AddValue("seed",     "RNG seed",                                    seed);
    cmd.AddValue("simTime",  "Simulation duration (seconds)",               simTimeSec);
    cmd.AddValue("prefix",   "Output file path prefix",                     prefix);
    cmd.AddValue("pcap",     "Enable PCAP on AP",                          pcap);
    cmd.Parse(argc, argv);

    // Validate config string.
    const bool isAx5G      = (config == "ax-5G");
    const bool isBe6G      = (config == "be-6G");
    const bool isMloDefault = (config == "MLO-default");
    const bool isMloPerflow = (config == "MLO-perflow");
    NS_ABORT_MSG_IF(!isAx5G && !isBe6G && !isMloDefault && !isMloPerflow,
                    "Unknown config '" << config
                    << "'. Use ax-5G | be-6G | MLO-default | MLO-perflow");

    RngSeedManager::SetSeed(seed);
    Time simTime = Seconds(simTimeSec);
    Time warmup  = Seconds(1.5); // exclude first 1.5 s from throughput calculation
    const uint32_t nFlows = 4;   // number of TCP flows (= number of MLD STAs)

    std::cout << "=== MLO TCP Reorder Study ===\n"
              << "  config=" << config << "  nLegacy=" << nLegacy
              << "  seed=" << seed << "  simTime=" << simTimeSec << "s\n"
              << "  prefix=" << prefix << "\n\n";

    // ── Force TcpLinuxReno globally ───────────────────────────────────────
    // TcpLinuxReno's clean sawtooth cwnd pattern makes each reordering-induced
    // halving clearly visible.  CUBIC's multiplicative decrease would obscure
    // individual events.
    Config::SetDefault("ns3::TcpL4Protocol::SocketType",
                       TypeIdValue(TcpLinuxReno::GetTypeId()));
    // TCP buffer sizing rationale:
    //   In ns-3, the congestion window (cwnd) grows independently of the
    //   socket buffers.  The EFFECTIVE transmission window =
    //     min(cwnd, advertised_rwnd)
    //   where rwnd is controlled by RcvBufSize.
    //
    //   To make cwnd halvings (from reordering) actually affect throughput,
    //   cwnd must be the bottleneck, i.e., cwnd < rwnd at steady state.
    //   Expected per-flow BDP ≈ 125 Mbps × 20 ms / 8 = 312 KB.
    //   Setting RcvBufSize = 4 MB >> 312 KB ensures rwnd never limits
    //   throughput; cwnd (around 312 KB) is the actual bottleneck.
    //   A fast-retransmit cwnd halving then cuts effective throughput in half.
    //
    //   SndBufSize = 4 MB ensures the application can always enqueue data
    //   without blocking, even if cwnd is temporarily reduced.
    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(4 * 1024 * 1024));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(4 * 1024 * 1024));

    // ── Open trace CSV files ──────────────────────────────────────────────
    for (uint32_t i = 0; i < nFlows; ++i)
    {
        std::string cwndPath     = prefix + "_flow" + std::to_string(i) + "_cwnd.csv";
        std::string ssthreshPath = prefix + "_flow" + std::to_string(i) + "_ssthresh.csv";

        g_cwndFiles[i].open(cwndPath);
        NS_ABORT_MSG_IF(!g_cwndFiles[i].is_open(), "Cannot open " << cwndPath);
        g_cwndFiles[i] << "time_s,cwnd_bytes\n";

        g_ssthreshFiles[i].open(ssthreshPath);
        NS_ABORT_MSG_IF(!g_ssthreshFiles[i].is_open(), "Cannot open " << ssthreshPath);
        g_ssthreshFiles[i] << "time_s,ssthresh_bytes\n";

        g_halvings[i]       = 0;
        g_prevCwnd[i]       = 0;
        g_nextExpSeq[i]     = 0;
        g_maxReorderDepth[i] = 0;

        std::string rttPath     = prefix + "_flow" + std::to_string(i) + "_rtt.csv";
        std::string reorderPath = prefix + "_flow" + std::to_string(i) + "_reorder.csv";

        g_rttFiles[i].open(rttPath);
        NS_ABORT_MSG_IF(!g_rttFiles[i].is_open(), "Cannot open " << rttPath);
        g_rttFiles[i] << "time_s,rtt_ms\n";

        g_reorderFiles[i].open(reorderPath);
        NS_ABORT_MSG_IF(!g_reorderFiles[i].is_open(), "Cannot open " << reorderPath);
        g_reorderFiles[i] << "time_s,ooo_bytes\n";
    }

    // Per-link throughput file (cumulative bytes at 1-second intervals).
    std::string linkTputPath = prefix + "_link_tput.csv";
    g_linkTputFile.open(linkTputPath);
    NS_ABORT_MSG_IF(!g_linkTputFile.is_open(), "Cannot open " << linkTputPath);
    g_linkTputFile << "time_s,link0_5ghz_bytes,link1_6ghz_bytes\n";

    // ── Spectrum channels ──────────────────────────────────────────────────
    // ch5 is shared by the MLD AP (link 0) and the legacy AP.
    // ch6 is exclusive to MLD devices (legacy nodes never attach here).
    Ptr<MultiModelSpectrumChannel> ch5 = CreateObject<MultiModelSpectrumChannel>();
    ch5->AddPropagationLossModel(CreateObject<LogDistancePropagationLossModel>());

    Ptr<MultiModelSpectrumChannel> ch6 = CreateObject<MultiModelSpectrumChannel>();
    {
        auto loss = CreateObject<LogDistancePropagationLossModel>();
        loss->SetAttribute("ReferenceLoss", DoubleValue(48)); // 6 GHz attenuates faster
        ch6->AddPropagationLossModel(loss);
    }

    // ── Nodes ─────────────────────────────────────────────────────────────
    NodeContainer apNode;
    apNode.Create(1);
    NodeContainer staNodes;
    staNodes.Create(nFlows);  // 4 MLD STAs (or 802.11ax STAs for ax-5G)

    NodeContainer legacyApNode;
    NodeContainer legacyStaNodes;
    if (nLegacy > 0)
    {
        legacyApNode.Create(1);
        legacyStaNodes.Create(nLegacy);
    }

    // ── WiFi: primary AP + STAs ───────────────────────────────────────────
    NetDeviceContainer apDev;
    NetDeviceContainer staDevs;
    Ssid ssid("ns3-mlo-tcp");

    if (isAx5G)
    {
        // 802.11ax, 5 GHz only, single link.
        SpectrumWifiPhyHelper phy(1);
        phy.SetPcapDataLinkType(WifiPhyHelper::DLT_IEEE802_11_RADIO);
        phy.Set(0, "ChannelSettings", StringValue("{0, 80, BAND_5GHZ, 0}"));
        phy.AddChannel(ch5, WIFI_SPECTRUM_5_GHZ);

        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211ax);
        wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager",
                                     "DataMode",    StringValue("HeMcs9"),
                                     "ControlMode", StringValue("OfdmRate54Mbps"));
        Config::Set(
            "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/HeConfiguration/GuardInterval",
            TimeValue(NanoSeconds(800)));

        WifiMacHelper mac;
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid));
        staDevs = wifi.Install(phy, mac, staNodes);

        mac.SetType("ns3::ApWifiMac",
                    "EnableBeaconJitter", BooleanValue(false),
                    "Ssid",              SsidValue(ssid));
        apDev = wifi.Install(phy, mac, apNode);

        if (pcap)
        {
            phy.EnablePcap(prefix + "-ap", apDev.Get(0), false, true);
        }
    }
    else if (isBe6G)
    {
        // 802.11be, 6 GHz only, single link.  No legacy interference on this band.
        SpectrumWifiPhyHelper phy(1);
        phy.SetPcapDataLinkType(WifiPhyHelper::DLT_IEEE802_11_RADIO);
        phy.Set(0, "ChannelSettings", StringValue("{0, 80, BAND_6GHZ, 0}"));
        phy.AddChannel(ch6, WIFI_SPECTRUM_6_GHZ);

        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211be);
        wifi.SetRemoteStationManager((uint8_t)0,
                                     "ns3::ConstantRateWifiManager",
                                     "DataMode",    StringValue("EhtMcs9"),
                                     "ControlMode", StringValue("EhtMcs9"));
        Config::Set(
            "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/HeConfiguration/GuardInterval",
            TimeValue(NanoSeconds(800)));

        WifiMacHelper mac;
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid));
        staDevs = wifi.Install(phy, mac, staNodes);

        mac.SetType("ns3::ApWifiMac",
                    "EnableBeaconJitter", BooleanValue(false),
                    "Ssid",              SsidValue(ssid));
        apDev = wifi.Install(phy, mac, apNode);

        if (pcap)
        {
            phy.EnablePcap(prefix + "-ap", apDev.Get(0), false, true);
        }
    }
    else // MLO-default or MLO-perflow: 802.11be dual-link
    {
        SpectrumWifiPhyHelper phy(2);
        phy.SetPcapDataLinkType(WifiPhyHelper::DLT_IEEE802_11_RADIO);
        phy.Set(0, "ChannelSettings", StringValue("{0, 80, BAND_5GHZ, 0}"));
        phy.AddChannel(ch5, WIFI_SPECTRUM_5_GHZ);
        phy.Set(1, "ChannelSettings", StringValue("{0, 80, BAND_6GHZ, 0}"));
        phy.AddChannel(ch6, WIFI_SPECTRUM_6_GHZ);

        WifiHelper wifi;
        wifi.SetStandard(WIFI_STANDARD_80211be);
        wifi.SetRemoteStationManager((uint8_t)0,
                                     "ns3::ConstantRateWifiManager",
                                     "DataMode",    StringValue("EhtMcs9"),
                                     "ControlMode", StringValue("OfdmRate54Mbps"));
        wifi.SetRemoteStationManager((uint8_t)1,
                                     "ns3::ConstantRateWifiManager",
                                     "DataMode",    StringValue("EhtMcs9"),
                                     "ControlMode", StringValue("EhtMcs9"));
        Config::Set(
            "/NodeList/*/DeviceList/*/$ns3::WifiNetDevice/HeConfiguration/GuardInterval",
            TimeValue(NanoSeconds(800)));

        WifiMacHelper mac;
        mac.SetType("ns3::StaWifiMac", "Ssid", SsidValue(ssid));
        staDevs = wifi.Install(phy, mac, staNodes);

        // MLO-perflow needs SteeringApWifiMac for runtime TTLM updates.
        if (isMloPerflow)
        {
            mac.SetType("ns3::SteeringApWifiMac",
                        "EnableBeaconJitter", BooleanValue(false),
                        "Ssid",              SsidValue(ssid));
        }
        else
        {
            mac.SetType("ns3::ApWifiMac",
                        "EnableBeaconJitter", BooleanValue(false),
                        "Ssid",              SsidValue(ssid));
        }
        apDev = wifi.Install(phy, mac, apNode);

        // Static association + Block-ACK on both links.
        {
            auto apWifiDev = DynamicCast<WifiNetDevice>(apDev.Get(0));
            WifiStaticSetupHelper::SetStaticAssociation(apWifiDev, staDevs);
            WifiStaticSetupHelper::SetStaticBlockAck(apWifiDev, staDevs, {0, 1});
        }

        if (pcap)
        {
            phy.EnablePcap(prefix + "-ap-5g", apDev.Get(0), false, true);
        }
    }

    // ── Enlarge AC_BE MAC queue on the AP for ALL configs ────────────────────
    // With 4 TCP flows and 4 MB socket buffers, each flow's cwnd can grow to
    // O(100s of KB) during slow-start, placing O(1000) segments in-flight.
    // The default 500-packet EDCA queue drops retransmit segments when the
    // queue is full, triggering cascading RTO backoff that is NOT the
    // reordering mechanism we want to study.  We set 5000 packets for ALL
    // configs so that any cwnd halving we observe is caused by:
    //   - For MLO-default: 3-dup-ACK fast retransmit from cross-link reordering
    //   - For ax-5G/be-6G: genuine network congestion / interference
    //   - For MLO-perflow: neither (per-link pinning prevents reordering)
    // This gives a fair, apples-to-apples comparison across configurations.
    Config::Set(
        "/NodeList/0/DeviceList/*/$ns3::WifiNetDevice/Mac/$ns3::WifiMac/BE_Txop/Queue/MaxSize",
        QueueSizeValue(QueueSize("5000p")));

    // ── Per-link PHY Tx counters ──────────────────────────────────────────
    // Attach LinkPhyTxEndTracer to each PHY on the AP.  For single-link
    // configs GetNPhys() == 1 (only link 0 is populated); for dual-link
    // configs GetNPhys() == 2 (link 0 = 5 GHz, link 1 = 6 GHz).
    {
        auto apWifiDev = DynamicCast<WifiNetDevice>(apDev.Get(0));
        for (uint8_t link = 0; link < apWifiDev->GetNPhys(); ++link)
        {
            apWifiDev->GetPhy(link)->TraceConnectWithoutContext(
                "PhyTxEnd", MakeBoundCallback(&LinkPhyTxEndTracer, (uint32_t)link));
        }
    }
    Simulator::Schedule(Seconds(1.0), &LogLinkThroughput);

    // ── WiFi: legacy AP + STAs (802.11ax, 5 GHz, interference only) ──────
    NetDeviceContainer legacyApDev;
    NetDeviceContainer legacyStaDevs;

    if (nLegacy > 0)
    {
        SpectrumWifiPhyHelper phyLeg(1);
        phyLeg.Set(0, "ChannelSettings", StringValue("{0, 80, BAND_5GHZ, 0}"));
        phyLeg.AddChannel(ch5, WIFI_SPECTRUM_5_GHZ);

        WifiHelper wifiLeg;
        wifiLeg.SetStandard(WIFI_STANDARD_80211ax);
        wifiLeg.SetRemoteStationManager("ns3::ConstantRateWifiManager",
                                        "DataMode",    StringValue("HeMcs7"),
                                        "ControlMode", StringValue("OfdmRate54Mbps"));
        Ssid legSsid("ns3-legacy");
        WifiMacHelper macLeg;
        macLeg.SetType("ns3::StaWifiMac", "Ssid", SsidValue(legSsid));
        legacyStaDevs = wifiLeg.Install(phyLeg, macLeg, legacyStaNodes);

        macLeg.SetType("ns3::ApWifiMac",
                       "EnableBeaconJitter", BooleanValue(false),
                       "Ssid",              SsidValue(legSsid));
        legacyApDev = wifiLeg.Install(phyLeg, macLeg, legacyApNode);
    }

    // ── Mobility ──────────────────────────────────────────────────────────
    // MLD AP at origin; STAs at 5-18 m in a line (different distances ->
    // different per-link SNR and thus different EDCA timing, which is what
    // creates the asymmetry that produces reordering).
    {
        MobilityHelper mob;
        Ptr<ListPositionAllocator> pos = CreateObject<ListPositionAllocator>();
        pos->Add(Vector(0.0, 0.0, 0.0)); // AP
        pos->Add(Vector(5.0,  0.0, 0.0)); // STA 0
        pos->Add(Vector(7.0,  3.0, 0.0)); // STA 1
        pos->Add(Vector(4.0,  8.0, 0.0)); // STA 2
        pos->Add(Vector(9.0,  6.0, 0.0)); // STA 3
        mob.SetPositionAllocator(pos);
        mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mob.Install(apNode);
        mob.Install(staNodes);
    }
    if (nLegacy > 0)
    {
        // Place the legacy BSS on the opposite side of the MLD BSS.
        // Legacy AP at (-20, 0, 0); legacy STAs in a ring at 5 m radius.
        // Distance from legacy AP to the nearest MLD STA (5,0,0) is 25 m,
        // giving >80 dB path loss at 5 GHz.  The legacy AP's signal at MLD
        // STA locations is well below the noise floor (-100+ dBm) so there
        // is NO physical-layer collision between the two BSSes.
        // The interference effect is therefore purely MAC-layer: both BSSes
        // compete for 5 GHz air-time via EDCA (802.11 CSMA/CA), which is the
        // realistic scenario we want to model.
        MobilityHelper mob;
        Ptr<ListPositionAllocator> pos = CreateObject<ListPositionAllocator>();
        pos->Add(Vector(-20.0, 0.0, 0.0)); // legacy AP
        double step = 2 * M_PI / nLegacy;
        for (uint32_t i = 0; i < nLegacy; ++i)
        {
            double a = i * step;
            pos->Add(Vector(-20.0 + 5.0 * std::cos(a), 5.0 * std::sin(a), 0.0));
        }
        mob.SetPositionAllocator(pos);
        mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mob.Install(legacyApNode);
        mob.Install(legacyStaNodes);
    }

    // ── Internet stack + IP addresses ─────────────────────────────────────
    InternetStackHelper stack;
    stack.Install(apNode);
    stack.Install(staNodes);

    Ipv4AddressHelper addr;
    addr.SetBase("10.1.1.0", "255.255.255.0");
    Ipv4InterfaceContainer staIfaces = addr.Assign(staDevs);
    addr.Assign(apDev);

    if (nLegacy > 0)
    {
        stack.Install(legacyApNode);
        stack.Install(legacyStaNodes);
        addr.SetBase("10.1.2.0", "255.255.255.0");
        addr.Assign(legacyApDev);
        Ipv4InterfaceContainer legacyStaIfaces = addr.Assign(legacyStaDevs);

        // Saturating UDP: legacy AP -> each legacy STA.  Starts at t=1.5 s
        // after TCP flows begin.  Creates sustained 5 GHz channel pressure.
        uint16_t bgPort = 8000;
        for (uint32_t i = 0; i < nLegacy; ++i)
        {
            UdpServerHelper srv(bgPort + i);
            srv.Install(legacyStaNodes.Get(i)).Start(Seconds(0));

            UdpClientHelper cli(legacyStaIfaces.GetAddress(i), bgPort + i);
            cli.SetAttribute("MaxPackets", UintegerValue(0xFFFFFFFF));
            // 1400 bytes every 1 ms = ~11.2 Mbps per legacy STA.
            // With 6 STAs = ~67 Mbps total legacy load on 5 GHz.
            // Enough to create measurable interference and MAC contention without
            // completely starving the TCP flows (which need SYN/ACK exchanges).
            cli.SetAttribute("Interval",   TimeValue(MilliSeconds(1)));
            cli.SetAttribute("PacketSize", UintegerValue(1400));
            auto app = cli.Install(legacyApNode);
            app.Start(warmup);  // start with TCP to stress the link from the beginning
            app.Stop(simTime + MilliSeconds(1));
        }
    }

    NeighborCacheHelper nbCache;
    nbCache.PopulateNeighborCache();

    // ── TCP BulkSend: AP -> each STA (downlink) ───────────────────────────
    // The AP sends unlimited data to each STA using TCP.  BulkSend maximises
    // throughput, making cwnd halvings from reordering clearly visible.
    uint16_t tcpPort = 9;
    ApplicationContainer sinkApps;
    ApplicationContainer bulkApps;

    for (uint32_t i = 0; i < nFlows; ++i)
    {
        // Receiver (PacketSink) on each STA.
        PacketSinkHelper sinkHelper("ns3::TcpSocketFactory",
                                    InetSocketAddress(Ipv4Address::GetAny(), tcpPort + i));
        auto sinks = sinkHelper.Install(staNodes.Get(i));
        sinks.Start(Seconds(0.5));
        sinks.Stop(simTime + MilliSeconds(500));
        sinkApps.Add(sinks);

        // Sender (BulkSend) on the AP.
        BulkSendHelper bulkHelper("ns3::TcpSocketFactory",
                                   InetSocketAddress(staIfaces.GetAddress(i), tcpPort + i));
        bulkHelper.SetAttribute("MaxBytes",  UintegerValue(0));       // infinite
        bulkHelper.SetAttribute("SendSize",  UintegerValue(1448));    // near-MTU segments
        auto bulk = bulkHelper.Install(apNode);
        bulk.Start(Seconds(1.0));
        bulk.Stop(simTime);
        bulkApps.Add(bulk);

        // Schedule sender-side trace connection 0.5 s after app start.
        Simulator::Schedule(Seconds(1.5), &ConnectTcpTraces, bulk.Get(0), i);

        // Schedule receiver-side trace connection at t=2 s (after handshake).
        Simulator::Schedule(Seconds(2.0), &ConnectRxTraces, sinks.Get(0), i);
    }

    // ── MLO-perflow: schedule per-STA TTLM pinning after sim starts ──────
    // The TTLM mapping must be applied AFTER Simulator::Run() so that the
    // station manager's link-peer relationship tables are fully populated
    // from the static association.  Scheduling at t=1 ms is safe because
    // TCP apps start at t=1 s and Block-ACK setup happens at t=0.
    if (isMloPerflow)
    {
        auto apWifiDev   = DynamicCast<WifiNetDevice>(apDev.Get(0));
        auto steeringMac = DynamicCast<SteeringApWifiMac>(apWifiDev->GetMac());
        NS_ABORT_MSG_IF(!steeringMac, "MLO-perflow requires SteeringApWifiMac");

        // Capture the mapping in a lambda and schedule at t=1 ms.
        Simulator::Schedule(
            MilliSeconds(1),
            [steeringMac, &staDevs]()
            {
                WifiTidLinkMapping map6G, map5G;
                for (uint8_t tid = 0; tid <= 7; ++tid)
                {
                    map6G[tid] = {1}; // link 1 = 6 GHz
                    map5G[tid] = {0}; // link 0 = 5 GHz
                }

                for (uint32_t i = 0; i < nFlows; ++i)
                {
                    auto staDev = DynamicCast<WifiNetDevice>(staDevs.Get(i));
                    Mac48Address addr = staDev->GetMac()->GetAddress();
                    const WifiTidLinkMapping& m = (i < 2) ? map6G : map5G;
                    std::string linkName = (i < 2) ? "6 GHz (link 1)" : "5 GHz (link 0)";
                    std::cout << "  t=1ms: MLO-perflow STA " << i << " (" << addr
                              << ") pinned to " << linkName << "\n";
                    steeringMac->SetTidLinkMapping(addr, WifiDirection::DOWNLINK, m);
                }
            });
    }

    // ── PCAP (optional, for single-link configs) ──────────────────────────
    // Note: for dual-link configs pcap was already enabled above if requested.

    // ── FlowMonitor ───────────────────────────────────────────────────────
    FlowMonitorHelper fmHelper;
    Ptr<FlowMonitor> monitor = fmHelper.InstallAll();
    auto classifier = DynamicCast<Ipv4FlowClassifier>(fmHelper.GetClassifier());

    // ── Run ───────────────────────────────────────────────────────────────
    Simulator::Stop(simTime + MilliSeconds(500));
    Simulator::Run();

    // ── Print summary ─────────────────────────────────────────────────────
    double totalTput = PrintFlowStats(monitor, classifier, warmup, tcpPort, nFlows);

    std::cout << "\n=== TCP Reorder Summary ===\n";
    uint32_t totalHalvings = 0;
    for (uint32_t i = 0; i < nFlows; ++i)
    {
        std::cout << "  Flow " << i << ": cwnd halvings = " << g_halvings[i] << "\n";
        totalHalvings += g_halvings[i];
    }
    std::cout << "  Total cwnd halvings: " << totalHalvings << "\n";
    std::cout << "  Aggregate TCP throughput: " << totalTput << " Mbit/s\n";

    std::cout << "\n=== Per-Link Throughput ===\n";
    double linkDur = (simTime - warmup).GetSeconds();
    double tput5   = (linkDur > 0) ? g_linkTxBytes[0] * 8.0 / linkDur / 1e6 : 0.0;
    double tput6   = (linkDur > 0) ? g_linkTxBytes[1] * 8.0 / linkDur / 1e6 : 0.0;
    std::cout << "  Link 0 (5 GHz): " << g_linkTxBytes[0] << " bytes  ≈ " << tput5 << " Mbit/s\n";
    std::cout << "  Link 1 (6 GHz): " << g_linkTxBytes[1] << " bytes  ≈ " << tput6 << " Mbit/s\n";
    std::cout << "  Link balance: "
              << (g_linkTxBytes[0] + g_linkTxBytes[1] > 0
                      ? 100.0 * g_linkTxBytes[0] / (g_linkTxBytes[0] + g_linkTxBytes[1])
                      : 0.0)
              << "% / "
              << (g_linkTxBytes[0] + g_linkTxBytes[1] > 0
                      ? 100.0 * g_linkTxBytes[1] / (g_linkTxBytes[0] + g_linkTxBytes[1])
                      : 0.0)
              << "%\n";

    std::cout << "\n=== Reordering Depth Summary ===\n";
    for (uint32_t i = 0; i < nFlows; ++i)
    {
        uint32_t maxGap = g_maxReorderDepth[i];
        std::cout << "  Flow " << i << ": max OOO gap = " << maxGap
                  << " bytes (~" << maxGap / 1448 << " segments)\n";
    }

    // ── Serialize FlowMonitor XML ─────────────────────────────────────────
    std::string xmlFile = prefix + "_flowmon.xml";
    monitor->SerializeToXmlFile(xmlFile, true, true);
    std::cout << "\nFlowMonitor XML written to: " << xmlFile << "\n";

    // ── Close trace files ─────────────────────────────────────────────────
    for (uint32_t i = 0; i < nFlows; ++i)
    {
        g_cwndFiles[i].close();
        g_ssthreshFiles[i].close();
        g_rttFiles[i].close();
        g_reorderFiles[i].close();
    }
    g_linkTputFile.close();

    Simulator::Destroy();
    return 0;
}
