/*
 * manet-routing.cc
 *
 * simulação de manet no ns-3 pra comparar aodv, olsr e dsdv.
 * trabalho final de redes móveis, engenharia de software, ifg inhumas, 2026/2.
 *
 * é um programa só pros três protocolos. tudo que muda entre uma execução e outra
 * entra pela linha de comando, então não precisa mexer no código nem recompilar.
 *
 * etapas (na mesma ordem dos slides da matéria):
 *   1. parâmetros               5. pilha ip e roteamento
 *   2. nós                      6. tráfego udp
 *   3. mobilidade               7. flowmonitor
 *   4. wi-fi ad hoc             8. roda e gera o csv
 *
 * exemplo:
 *   ./ns3 run "scratch/manet-routing --protocol=AODV --speed=10 --run=3 --simTime=120"
 */

#include "ns3/aodv-module.h"
#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/dsdv-module.h"
#include "ns3/flow-monitor-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/olsr-module.h"
#include "ns3/wifi-module.h"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <vector>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("ManetRouting");

namespace
{

// porta do primeiro fluxo. o fluxo i usa 9000 + i, assim dá pra saber quem é quem no flowmonitor.
const uint16_t DATA_PORT_BASE = 9000;

// quantos pacotes a aplicação gerou em cada fluxo (contado na origem).
std::vector<uint64_t> g_appTxPackets;

/**
 * chamada toda vez que o udpclient gera um pacote, até quando não tem rota.
 * esse número é o denominador do pdr.
 */
void
AppTxTrace(uint32_t flowIndex, Ptr<const Packet> /* packet */)
{
    g_appTxPackets[flowIndex]++;
}

// mensagens de controle do roteamento enviadas por todos os nós.
uint64_t g_ctrlTxPackets = 0;
uint64_t g_ctrlTxBytes = 0;

/**
 * chamada pra todo pacote ip que sai de um nó. se for udp na porta do protocolo,
 * conta como controle. o flowmonitor não serve aqui porque ignora broadcast.
 */
void
Ipv4TxTrace(uint16_t controlPort,
            Ptr<const Packet> packet,
            Ptr<Ipv4> /* ipv4 */,
            uint32_t /* interface */)
{
    Ptr<Packet> copy = packet->Copy();
    Ipv4Header ip;
    copy->RemoveHeader(ip);
    if (ip.GetProtocol() != UdpL4Protocol::PROT_NUMBER)
    {
        return;
    }
    UdpHeader udp;
    copy->PeekHeader(udp);
    if (udp.GetDestinationPort() == controlPort)
    {
        g_ctrlTxPackets++;
        g_ctrlTxBytes += packet->GetSize(); // já conta os cabeçalhos ip e udp
    }
}

/** grava a posição de todos os nós e se reagenda. só serve pra conferir a mobilidade. */
void
LogPositions(Ptr<OutputStreamWrapper> stream, NodeContainer nodes, Time interval)
{
    std::ostream* os = stream->GetStream();
    for (uint32_t i = 0; i < nodes.GetN(); ++i)
    {
        Vector p = nodes.Get(i)->GetObject<MobilityModel>()->GetPosition();
        *os << std::fixed << std::setprecision(3) << Simulator::Now().GetSeconds() << "," << i
            << "," << p.x << "," << p.y << "\n";
    }
    Simulator::Schedule(interval, &LogPositions, stream, nodes, interval);
}

/** a "ficha" de cada fluxo, com tudo que a gente soma no final. */
struct FlowResult
{
    uint32_t srcNode{0};
    uint32_t dstNode{0};
    uint16_t dstPort{0};
    uint64_t appTxPackets{0}; // gerados pela aplicação
    uint64_t ipTxPackets{0};  // os que o flowmonitor viu sair na camada ip
    uint64_t rxPackets{0};
    uint64_t rxBytes{0};
    uint64_t timesForwarded{0};
    double delaySumS{0.0};
    double jitterSumS{0.0};
    double timeFirstTxS{std::numeric_limits<double>::quiet_NaN()};
    double timeLastRxS{std::numeric_limits<double>::quiet_NaN()};
    std::map<uint64_t, uint64_t> delayBins; // histograma do atraso: faixa -> pacotes
};

// tamanho de cada faixa do histograma de atraso: 0,1 ms.
const double DELAY_BIN_WIDTH = 0.0001;

/**
 * pega o percentil q (0,5 = mediana, 0,95 = p95) do histograma, em ms.
 * vai somando as faixas até passar de q do total. se tiver vazio, devolve nan.
 */
double
DelayPercentileMs(const std::map<uint64_t, uint64_t>& bins, double q)
{
    uint64_t total = 0;
    for (const auto& [bin, count] : bins)
    {
        total += count;
    }
    if (total == 0)
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const double target = q * total;
    uint64_t acc = 0;
    for (const auto& [bin, count] : bins)
    {
        acc += count;
        if (acc >= target)
        {
            return 1e3 * (bin + 0.5) * DELAY_BIN_WIDTH;
        }
    }
    return 1e3 * (bins.rbegin()->first + 0.5) * DELAY_BIN_WIDTH;
}

} // namespace

int
main(int argc, char* argv[])
{
    // ------------------------------------------------------------------
    // 1. parâmetros
    // ------------------------------------------------------------------
    std::string protocol = "AODV"; // aodv, olsr ou dsdv
    double speed = 10.0;           // m/s, velocidade fixa dos nós
    uint32_t run = 1;              // número da repetição
    uint32_t seed = 12345;         // seed fixa
    double simTime = 120.0;        // s
    uint32_t nNodes = 20;
    uint32_t nFlows = 4;
    double areaSide = 500.0;  // m, área de 500 x 500
    double pause = 0.0;       // s, pausa do random waypoint
    uint32_t pktSize = 1024;  // bytes por pacote
    double packetRate = 20.0; // pacotes por segundo em cada fluxo
    double txPower = 4.0;     // dbm, dá uns 197 m de alcance
    double appStart = 20.0;   // s, antes disso é só aquecimento
    double appStop = -1.0;    // s, negativo vira simTime - 10
    double arpDeadTimeout = 1.0; // s, o padrão do ns-3 é 100
    double lineSpacing = 0.0; // m, se for > 0 liga o modo de teste com nós parados em linha
    std::string csvFile;      // csv de saída, uma linha por fluxo
    std::string mobilityTraceFile;
    std::string flowmonXmlFile;
    bool quiet = false;

    // cada addvalue vira uma opção --nome=valor na linha de comando.
    CommandLine cmd(__FILE__);
    cmd.AddValue("protocol", "Protocolo de roteamento: AODV, OLSR ou DSDV", protocol);
    cmd.AddValue("speed", "Velocidade dos nos (m/s)", speed);
    cmd.AddValue("run", "Numero da repeticao (RngRun)", run);
    cmd.AddValue("seed", "Seed mestre do gerador pseudoaleatorio", seed);
    cmd.AddValue("simTime", "Tempo de simulacao (s)", simTime);
    cmd.AddValue("nodes", "Quantidade de nos", nNodes);
    cmd.AddValue("flows", "Fluxos UDP simultaneos", nFlows);
    cmd.AddValue("area", "Lado da area quadrada (m)", areaSide);
    cmd.AddValue("pause", "Tempo de pausa do Random Waypoint (s)", pause);
    cmd.AddValue("pktSize", "Carga UDP por pacote (bytes)", pktSize);
    cmd.AddValue("packetRate", "Pacotes por segundo em cada fluxo", packetRate);
    cmd.AddValue("txPower", "Potencia de transmissao (dBm)", txPower);
    cmd.AddValue("appStart", "Inicio do trafego (s)", appStart);
    cmd.AddValue("appStop", "Fim do trafego (s); negativo usa simTime - 10", appStop);
    cmd.AddValue("arpDeadTimeout",
                 "Tempo em que o ARP ignora um vizinho apos falhar a resolucao (s)",
                 arpDeadTimeout);
    cmd.AddValue("lineSpacing",
                 "Validacao: se > 0, nos parados em linha com este espacamento (m)",
                 lineSpacing);
    cmd.AddValue("csv", "Arquivo CSV de saida (uma linha por fluxo)", csvFile);
    cmd.AddValue("mobilityTrace", "Arquivo CSV com a posicao dos nos a cada 1 s", mobilityTraceFile);
    cmd.AddValue("flowmonXml", "Arquivo XML bruto do FlowMonitor", flowmonXmlFile);
    cmd.AddValue("quiet", "Nao imprime o resumo no terminal", quiet);
    cmd.Parse(argc, argv);

    if (appStop < 0.0)
    {
        appStop = simTime - 10.0;
    }
    const bool lineMode = lineSpacing > 0.0;

    // se algum parâmetro não fizer sentido, para tudo com uma mensagem de erro.
    NS_ABORT_MSG_IF(protocol != "AODV" && protocol != "OLSR" && protocol != "DSDV",
                    "Protocolo invalido: " << protocol << " (use AODV, OLSR ou DSDV)");
    NS_ABORT_MSG_IF(nNodes < 2, "Sao necessarios pelo menos 2 nos");
    NS_ABORT_MSG_IF(nFlows < 1, "E necessario pelo menos 1 fluxo");
    NS_ABORT_MSG_IF(!lineMode && 2 * nFlows > nNodes,
                    "Cada fluxo usa origem e destino exclusivos: flows deve ser <= nodes/2");
    NS_ABORT_MSG_IF(appStop <= appStart || appStop > simTime,
                    "Janela de trafego invalida: use appStart < appStop <= simTime");
    NS_ABORT_MSG_IF(speed <= 0.0 && !lineMode, "A velocidade deve ser positiva");
    NS_ABORT_MSG_IF(pktSize < 12, "pktSize minimo e 12 bytes (cabecalho do UdpClient)");

    // tempo útil de tráfego (90 s), igual pra todo mundo.
    const double trafficDuration = appStop - appStart;
    const Time packetInterval = Seconds(1.0 / packetRate);

    // no padrão, o arp bloqueia por 100 s um vizinho que não respondeu e joga fora
    // tudo que vai pra ele. com nó andando isso vira um buraco negro, então a gente usa 1 s.
    Config::SetDefault("ns3::ArpCache::DeadTimeout", TimeValue(Seconds(arpDeadTimeout)));

    // seed fixa e run mudando: cada repetição é diferente, mas dá pra reproduzir igualzinho.
    RngSeedManager::SetSeed(seed);
    RngSeedManager::SetRun(run);

    // ------------------------------------------------------------------
    // 2. nós
    // ------------------------------------------------------------------
    NodeContainer nodes;
    nodes.Create(nNodes);

    // ------------------------------------------------------------------
    // 3. mobilidade
    // ------------------------------------------------------------------
    // a gente fixa os sorteios da mobilidade com assignstreams. assim, no mesmo run,
    // aodv, olsr e dsdv veem exatamente o mesmo movimento, e a comparação fica justa.
    MobilityHelper mobility;
    int64_t stream = 0;

    if (lineMode)
    {
        // modo de teste: nós parados em linha.
        Ptr<ListPositionAllocator> line = CreateObject<ListPositionAllocator>();
        for (uint32_t i = 0; i < nNodes; ++i)
        {
            line->Add(Vector(i * lineSpacing, 0.0, 0.0));
        }
        mobility.SetPositionAllocator(line);
        mobility.SetMobilityModel("ns3::ConstantPositionMobilityModel");
        mobility.Install(nodes);
    }
    else
    {
        // sorteia x e y entre 0 e 500 m.
        std::ostringstream coord;
        coord << "ns3::UniformRandomVariable[Min=0.0|Max=" << areaSide << "]";
        ObjectFactory pos;
        pos.SetTypeId("ns3::RandomRectanglePositionAllocator");
        pos.Set("X", StringValue(coord.str()));
        pos.Set("Y", StringValue(coord.str()));
        Ptr<PositionAllocator> positionAlloc = pos.Create()->GetObject<PositionAllocator>();
        stream += positionAlloc->AssignStreams(stream);

        // velocidade e pausa fixas, sem sorteio.
        std::ostringstream speedVar;
        speedVar << "ns3::ConstantRandomVariable[Constant=" << speed << "]";
        std::ostringstream pauseVar;
        pauseVar << "ns3::ConstantRandomVariable[Constant=" << pause << "]";

        // random waypoint: sorteia um ponto, anda até lá, pausa e repete.
        mobility.SetPositionAllocator(positionAlloc);
        mobility.SetMobilityModel("ns3::RandomWaypointMobilityModel",
                                  "Speed",
                                  StringValue(speedVar.str()),
                                  "Pause",
                                  StringValue(pauseVar.str()),
                                  "PositionAllocator",
                                  PointerValue(positionAlloc));
        mobility.Install(nodes);
        stream += mobility.AssignStreams(nodes, stream);
    }

    // ------------------------------------------------------------------
    // 4. wi-fi 802.11b em modo ad hoc
    // ------------------------------------------------------------------
    // tudo a 11 mbps, inclusive o broadcast. assim o controle alcança o mesmo que os dados.
    const std::string phyMode = "DsssRate11Mbps";
    Config::SetDefault("ns3::WifiRemoteStationManager::NonUnicastMode", StringValue(phyMode));

    WifiHelper wifi;
    wifi.SetStandard(WIFI_STANDARD_80211b);
    wifi.SetRemoteStationManager("ns3::ConstantRateWifiManager",
                                 "DataMode",
                                 StringValue(phyMode),
                                 "ControlMode",
                                 StringValue(phyMode));

    // canal com propagação de espaço livre (friis) em 2,412 ghz.
    YansWifiChannelHelper channel;
    channel.SetPropagationDelay("ns3::ConstantSpeedPropagationDelayModel");
    channel.AddPropagationLoss("ns3::FriisPropagationLossModel", "Frequency", DoubleValue(2.412e9));

    YansWifiPhyHelper phy;
    phy.SetChannel(channel.Create());
    phy.Set("TxPowerStart", DoubleValue(txPower));
    phy.Set("TxPowerEnd", DoubleValue(txPower));

    // ad hoc: sem access point, cada nó fala direto com o vizinho.
    WifiMacHelper mac;
    mac.SetType("ns3::AdhocWifiMac");
    NetDeviceContainer devices = wifi.Install(phy, mac, nodes);

    // ------------------------------------------------------------------
    // 5. pilha ip e protocolo de roteamento
    // ------------------------------------------------------------------
    // instala o protocolo escolhido, com a configuração padrão do ns-3.
    InternetStackHelper internet;
    uint16_t controlPort = 0; // porta das mensagens de controle de cada protocolo
    if (protocol == "AODV")
    {
        AodvHelper aodv;
        internet.SetRoutingHelper(aodv);
        controlPort = 654;
    }
    else if (protocol == "OLSR")
    {
        OlsrHelper olsr;
        internet.SetRoutingHelper(olsr);
        controlPort = 698;
    }
    else // dsdv
    {
        DsdvHelper dsdv;
        internet.SetRoutingHelper(dsdv);
        controlPort = 269;
    }
    internet.Install(nodes);

    // endereços de 10.1.1.1 até 10.1.1.20.
    Ipv4AddressHelper address;
    address.SetBase("10.1.1.0", "255.255.255.0");
    Ipv4InterfaceContainer interfaces = address.Assign(devices);

    // liga o contador de controle em todos os nós.
    Config::ConnectWithoutContext("/NodeList/*/$ns3::Ipv4L3Protocol/Tx",
                                  MakeBoundCallback(&Ipv4TxTrace, controlPort));

    // guarda o nome do protocolo que foi instalado de verdade, pra ir no csv.
    const std::string routingTypeId =
        nodes.Get(0)->GetObject<Ipv4>()->GetRoutingProtocol()->GetInstanceTypeId().GetName();

    // ------------------------------------------------------------------
    // 6. tráfego udp
    // ------------------------------------------------------------------
    // fluxo i: nó i pro nó n - 1 - i (0->19, 1->18, 2->17, 3->16).
    // no modo de teste, todos vão de uma ponta à outra da linha.
    std::vector<FlowResult> results(nFlows);
    g_appTxPackets.assign(nFlows, 0);

    // cada fluxo começa com um atraso sorteado de 0 a 1 s, pra não mandarem todos juntos.
    // o sorteio também é fixo, então é igual nos três protocolos.
    Ptr<UniformRandomVariable> startOffset = CreateObject<UniformRandomVariable>();
    startOffset->SetStream(stream++);

    for (uint32_t i = 0; i < nFlows; ++i)
    {
        const uint32_t src = lineMode ? 0 : i;
        const uint32_t dst = lineMode ? nNodes - 1 : nNodes - 1 - i;
        const uint16_t port = DATA_PORT_BASE + i;
        results[i].srcNode = src;
        results[i].dstNode = dst;
        results[i].dstPort = port;

        const Time offset = Seconds(startOffset->GetValue(0.0, 1.0));

        // servidor no destino, recebendo do começo ao fim.
        UdpServerHelper server(port);
        ApplicationContainer serverApp = server.Install(nodes.Get(dst));
        serverApp.Start(Seconds(0.0));
        serverApp.Stop(Seconds(simTime));

        // cliente na origem: 1024 bytes a cada 0,05 s, sem limite de pacotes.
        UdpClientHelper client(interfaces.GetAddress(dst), port);
        client.SetAttribute("MaxPackets", UintegerValue(0)); // 0 = sem limite
        client.SetAttribute("Interval", TimeValue(packetInterval));
        client.SetAttribute("PacketSize", UintegerValue(pktSize));
        ApplicationContainer clientApp = client.Install(nodes.Get(src));
        clientApp.Start(Seconds(appStart) + offset);
        clientApp.Stop(Seconds(appStop) + offset);
        clientApp.Get(0)->TraceConnectWithoutContext("Tx", MakeBoundCallback(&AppTxTrace, i));
    }

    // ------------------------------------------------------------------
    // 7. flowmonitor
    // ------------------------------------------------------------------
    // o flowmonitor acompanha cada fluxo: enviados, recebidos, atraso e jitter.
    FlowMonitorHelper flowmonHelper;
    // histograma do atraso com faixas de 0,1 ms, pra tirar mediana e p95.
    flowmonHelper.SetMonitorAttribute("DelayBinWidth", DoubleValue(DELAY_BIN_WIDTH));
    Ptr<FlowMonitor> monitor = flowmonHelper.InstallAll();

    // log das posições, só se pedir.
    if (!mobilityTraceFile.empty())
    {
        AsciiTraceHelper ascii;
        Ptr<OutputStreamWrapper> mobStream = ascii.CreateFileStream(mobilityTraceFile);
        *mobStream->GetStream() << "timeS,node,x,y\n";
        Simulator::Schedule(Seconds(0.0), &LogPositions, mobStream, nodes, Seconds(1.0));
    }

    // ------------------------------------------------------------------
    // 8. roda e coleta
    // ------------------------------------------------------------------
    // aqui a simulação acontece de fato.
    Simulator::Stop(Seconds(simTime));
    Simulator::Run();

    monitor->CheckForLostPackets();
    Ptr<Ipv4FlowClassifier> classifier =
        DynamicCast<Ipv4FlowClassifier>(flowmonHelper.GetClassifier());

    for (const auto& [flowId, st] : monitor->GetFlowStats())
    {
        const Ipv4FlowClassifier::FiveTuple t = classifier->FindFlow(flowId);
        // só interessam os fluxos de dados. o resto (tipo o rrep do aodv) a gente pula.
        if (t.protocol != UdpL4Protocol::PROT_NUMBER)
        {
            continue;
        }
        if (t.destinationPort < DATA_PORT_BASE || t.destinationPort >= DATA_PORT_BASE + nFlows)
        {
            continue;
        }
        // pela porta a gente sabe qual é o fluxo, e soma tudo na ficha dele.
        FlowResult& r = results[t.destinationPort - DATA_PORT_BASE];
        r.ipTxPackets += st.txPackets;
        r.rxPackets += st.rxPackets;
        r.rxBytes += st.rxBytes;
        r.timesForwarded += st.timesForwarded;
        r.delaySumS += st.delaySum.GetSeconds();
        r.jitterSumS += st.jitterSum.GetSeconds();
        for (uint32_t b = 0; b < st.delayHistogram.GetNBins(); ++b)
        {
            const uint32_t count = st.delayHistogram.GetBinCount(b);
            if (count > 0)
            {
                r.delayBins[b] += count;
            }
        }
        if (st.txPackets > 0)
        {
            r.timeFirstTxS = st.timeFirstTxPacket.GetSeconds();
        }
        if (st.rxPackets > 0)
        {
            r.timeLastRxS = st.timeLastRxPacket.GetSeconds();
        }
    }

    if (!flowmonXmlFile.empty())
    {
        monitor->SerializeToXmlFile(flowmonXmlFile, false, false);
    }

    // as fórmulas de cada fluxo:
    //   vazão  = bytes recebidos * 8 / 90 s (os bytes já incluem os 28 de cabeçalho ip e udp).
    //   pdr    = recebidos / gerados pela aplicação * 100. o denominador vem da aplicação
    //            porque o olsr descarta na origem quando não tem rota, e o flowmonitor nem vê.
    //   atraso = soma dos atrasos / recebidos.
    //   jitter = soma das variações / (recebidos - 1).
    const double nan = std::numeric_limits<double>::quiet_NaN();
    std::ostringstream rows;
    rows << std::fixed << std::setprecision(6);

    uint64_t totalAppTx = 0;
    uint64_t totalRx = 0;
    uint64_t totalRxBytes = 0;
    double totalDelay = 0.0;
    double totalJitter = 0.0;
    uint64_t totalJitterSamples = 0;

    // junta o histograma de todos os fluxos pra ter a mediana e o p95 da rede toda.
    std::map<uint64_t, uint64_t> runBins;
    for (const auto& r : results)
    {
        for (const auto& [bin, count] : r.delayBins)
        {
            runBins[bin] += count;
        }
    }
    const double runP50 = DelayPercentileMs(runBins, 0.50);
    const double runP95 = DelayPercentileMs(runBins, 0.95);

    if (!quiet)
    {
        std::cout << "protocolo=" << protocol << " (" << routingTypeId << ") velocidade=" << speed
                  << " m/s nos=" << nNodes << " fluxos=" << nFlows << " seed=" << seed
                  << " run=" << run << "\n";
    }

    // calcula as métricas de cada fluxo e monta a linha do csv.
    for (uint32_t i = 0; i < nFlows; ++i)
    {
        FlowResult& r = results[i];
        r.appTxPackets = g_appTxPackets[i];

        const uint64_t lost = r.appTxPackets - r.rxPackets;
        const double throughputMbps = r.rxBytes * 8.0 / trafficDuration / 1e6;
        const double pdrPct = r.appTxPackets > 0 ? 100.0 * r.rxPackets / r.appTxPackets : nan;
        const double delayMs = r.rxPackets > 0 ? 1e3 * r.delaySumS / r.rxPackets : nan;
        const double jitterMs = r.rxPackets > 1 ? 1e3 * r.jitterSumS / (r.rxPackets - 1) : nan;
        // saltos: no aodv e no dsdv fica um pouco inflado (ver limitações no readme).
        const double avgHops =
            r.rxPackets > 0 ? 1.0 + static_cast<double>(r.timesForwarded) / r.rxPackets : nan;
        const double delayP50Ms = DelayPercentileMs(r.delayBins, 0.50);
        const double delayP95Ms = DelayPercentileMs(r.delayBins, 0.95);

        totalAppTx += r.appTxPackets;
        totalRx += r.rxPackets;
        totalRxBytes += r.rxBytes;
        totalDelay += r.delaySumS;
        totalJitter += r.jitterSumS;
        totalJitterSamples += r.rxPackets > 1 ? r.rxPackets - 1 : 0;

        rows << protocol << "," << speed << "," << nNodes << "," << nFlows << "," << areaSide << ","
             << pause << "," << pktSize << "," << packetRate << "," << txPower << ","
             << arpDeadTimeout << "," << simTime
             << "," << appStart << "," << appStop << "," << seed << "," << run << "," << (i + 1)
             << "," << r.srcNode << "," << r.dstNode << "," << r.dstPort << "," << r.appTxPackets
             << "," << r.ipTxPackets << "," << r.rxPackets << "," << lost << "," << r.rxBytes << ","
             << throughputMbps << "," << pdrPct << "," << delayMs << "," << jitterMs << ","
             << r.timesForwarded << "," << avgHops << "," << r.timeFirstTxS << "," << r.timeLastRxS
             << "," << g_ctrlTxPackets << "," << g_ctrlTxBytes << "," << delayP50Ms << "," << delayP95Ms
             << "," << runP50 << "," << runP95 << "," << routingTypeId << "\n";

        if (!quiet)
        {
            std::cout << "  fluxo " << (i + 1) << " (no " << r.srcNode << " -> no " << r.dstNode
                      << "): gerados=" << r.appTxPackets << " recebidos=" << r.rxPackets
                      << " perdidos=" << lost << std::fixed << std::setprecision(2)
                      << " PDR=" << pdrPct << "% vazao=" << std::setprecision(4) << throughputMbps
                      << " Mbps atraso=" << std::setprecision(2) << delayMs
                      << " ms jitter=" << jitterMs << " ms saltos~" << avgHops << "\n";
        }
    }

    // grava o csv: cabeçalho e uma linha por fluxo.
    if (!csvFile.empty())
    {
        std::ofstream out(csvFile);
        NS_ABORT_MSG_IF(!out.is_open(), "Nao foi possivel abrir " << csvFile);
        out << "protocol,speed,nodes,flows,areaSide,pause,pktSize,packetRate,txPowerDbm,"
               "arpDeadTimeout,simTime,"
               "appStart,appStop,seed,run,flowId,srcNode,dstNode,dstPort,appTxPackets,ipTxPackets,"
               "rxPackets,lostPackets,rxBytes,throughputMbps,pdrPct,delayMs,jitterMs,"
               "timesForwarded,avgHops,timeFirstTxS,timeLastRxS,runCtrlTxPackets,runCtrlTxBytes,"
               "delayP50Ms,delayP95Ms,runDelayP50Ms,runDelayP95Ms,routingTypeId\n";
        out << rows.str();
    }

    // resumo da rede toda no terminal.
    if (!quiet)
    {
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "  REDE: gerados=" << totalAppTx << " recebidos=" << totalRx
                  << " PDR=" << (totalAppTx > 0 ? 100.0 * totalRx / totalAppTx : nan)
                  << "% vazao=" << std::setprecision(4)
                  << totalRxBytes * 8.0 / trafficDuration / 1e6 << " Mbps atraso="
                  << std::setprecision(2) << (totalRx > 0 ? 1e3 * totalDelay / totalRx : nan)
                  << " ms jitter="
                  << (totalJitterSamples > 0 ? 1e3 * totalJitter / totalJitterSamples : nan)
                  << " ms (mediana " << runP50 << " ms, p95 " << runP95
                  << " ms) controle=" << g_ctrlTxPackets << " pacotes (" << g_ctrlTxBytes << " bytes)\n";
    }

    Simulator::Destroy();
    return 0;
}
