// quic_probe: prueba mínima de la capa QUIC, sin video.
//
// Usa las MISMAS clases que capture_quic/receiver_nalu_quic
// (QuicMultipathTransport y QuicMultipathServer), así que prueba exactamente
// el camino de datos real: handshake, datagramas RFC 9221, cola de prioridad.
//
//   servidor (nodo B):  quic_probe server [--port 4433] [--cert f] [--key f] [--duration s]
//   cliente  (nodo A):  quic_probe client [--server 10.10.1.2] [--port 4433]
//                                         [--local-ip 10.10.1.1] [--dev rf0]
//                                         [--count 200] [--size 1000] [--interval-ms 20]
//                                         [--handshake-timeout 30]
//
// Cada datagrama lleva un VideoHeader (como el video) y un payload de prueba
// con número de secuencia y marca de tiempo CLOCK_MONOTONIC. En un mismo host
// (nodos en namespaces de red) ese reloj es común, así que la latencia de un
// sentido es real.
//
// Al final imprime una línea "PROBE_RESULT ..." fácil de leer desde scripts.
// Código de salida: 0 = ok, 2 = sin handshake, 3 = entrega < --min-delivery.

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "config.h"
#include "packetizer.h"
#include "quic_config.h"
#include "quic_multipath_receiver.h"
#include "quic_multipath_transport.h"
#include "video_header.h"

namespace {

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

using Clock = std::chrono::steady_clock;

uint64_t mono_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count());
}

constexpr uint8_t kMagic[4] = {'Q', 'P', 'R', 'B'};
constexpr size_t kProbeHdr = 4 + 4 + 4 + 8;   // magic, seq, total, send_ns

struct Args {
    std::string mode;
    std::string server_ip = quic_config::QUIC_SERVER_IP;
    uint16_t port = quic_config::QUIC_SERVER_PORT;
    std::string local_ip = quic_config::PRIMARY_LOCAL_IP;
    std::string dev = quic_config::PRIMARY_DEVICE;
    std::string cert = quic_config::SERVER_CERT_FILE;
    std::string key = quic_config::SERVER_KEY_FILE;
    unsigned count = 200;
    unsigned size = 1000;
    unsigned interval_ms = 20;
    double handshake_timeout_s = 30.0;
    double duration_s = 0.0;
    double idle_exit_s = 5.0;
    double min_delivery = 0.0;
};

void usage() {
    std::cerr << "Uso:\n"
              << "  quic_probe server [--port P] [--cert F] [--key F] [--duration S] [--idle-exit S]\n"
              << "                    [--min-delivery 0..1]\n"
              << "  quic_probe client [--server IP] [--port P] [--local-ip IP] [--dev IFACE|-]\n"
              << "                    [--count N] [--size B] [--interval-ms MS] [--handshake-timeout S]\n"
              << "Registro de picoquic: QUIC_TEXTLOG=archivo, QUIC_QLOG_DIR=directorio\n";
}

bool parse(int argc, char** argv, Args& a) {
    if (argc < 2) return false;
    a.mode = argv[1];
    if (a.mode != "server" && a.mode != "client") return false;
    for (int i = 2; i < argc; ++i) {
        std::string f = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw std::runtime_error("falta valor para " + f);
            return argv[++i];
        };
        if (f == "--server") a.server_ip = next();
        else if (f == "--port") a.port = static_cast<uint16_t>(std::stoi(next()));
        else if (f == "--local-ip") a.local_ip = next();
        else if (f == "--dev") { a.dev = next(); if (a.dev == "-") a.dev.clear(); }
        else if (f == "--cert") a.cert = next();
        else if (f == "--key") a.key = next();
        else if (f == "--count") a.count = static_cast<unsigned>(std::stoul(next()));
        else if (f == "--size") a.size = static_cast<unsigned>(std::stoul(next()));
        else if (f == "--interval-ms") a.interval_ms = static_cast<unsigned>(std::stoul(next()));
        else if (f == "--handshake-timeout") a.handshake_timeout_s = std::stod(next());
        else if (f == "--duration") a.duration_s = std::stod(next());
        else if (f == "--idle-exit") a.idle_exit_s = std::stod(next());
        else if (f == "--min-delivery") a.min_delivery = std::stod(next());
        else return false;
    }
    const size_t max_payload = quic_config::QUIC_DATAGRAM_SAFE_PAYLOAD - VIDEO_HEADER_SIZE;
    if (a.size < kProbeHdr || a.size > max_payload) {
        std::cerr << "--size debe estar entre " << kProbeHdr << " y " << max_payload << std::endl;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
int run_client(const Args& a) {
    QuicMultipathTransport::PathEndpoint primary;
    primary.local_ip = a.local_ip;
    primary.device_name = a.dev;
    primary.local_port = 0;
    QuicMultipathTransport::PathEndpoint secondary;   // sin multipath

    const auto t0 = Clock::now();
    std::unique_ptr<QuicMultipathTransport> t;
    try {
        t = std::make_unique<QuicMultipathTransport>(a.server_ip, a.port, primary, secondary);
    } catch (const std::exception& e) {
        std::cerr << "[probe] error creando el cliente: " << e.what() << std::endl;
        std::cout << "PROBE_RESULT role=client handshake=fail reason=init" << std::endl;
        return 2;
    }
    std::cout << "[probe] handshake con " << a.server_ip << ":" << a.port << " desde "
              << a.local_ip << (a.dev.empty() ? "" : " (" + a.dev + ")") << "..." << std::endl;

    bool ready = false;
    const auto deadline = t0 + std::chrono::milliseconds(static_cast<int64_t>(a.handshake_timeout_s * 1000));
    while (!g_stop && Clock::now() < deadline) {
        if (t->wait_ready(100)) { ready = true; break; }
    }
    const double hs_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (!ready) {
        std::cerr << "[probe] el handshake NO terminó en " << a.handshake_timeout_s << " s" << std::endl;
        std::cout << "PROBE_RESULT role=client handshake=fail reason=timeout" << std::endl;
        t->close();
        return 2;
    }
    std::cout << std::fixed << std::setprecision(1)
              << "[probe] handshake OK en " << hs_ms << " ms" << std::endl;

    NALUPacket p{};
    p.fragment_index = 0;
    p.fragment_count = 1;
    p.nal_type = 7;
    p.priority = Priority::CRITICAL;   // la cola nunca la caduca por edad
    p.payload.assign(a.size, 0);
    unsigned sent = 0;
    for (unsigned seq = 0; seq < a.count && !g_stop; ++seq) {
        p.packet_sequence = seq;
        p.nalu_id = seq;
        const uint64_t ns = mono_ns();
        std::memcpy(p.payload.data(), kMagic, 4);
        std::memcpy(p.payload.data() + 4, &seq, 4);
        std::memcpy(p.payload.data() + 8, &a.count, 4);
        std::memcpy(p.payload.data() + 12, &ns, 8);
        p.timestamp_ns = ns;
        if (t->send_packet(p) > 0) ++sent;
        std::this_thread::sleep_for(std::chrono::milliseconds(a.interval_ms));
    }
    // Margen para que salga lo encolado antes de cerrar.
    for (int i = 0; i < 30 && !g_stop && t->connection_alive(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const bool alive = t->connection_alive();
    t->close();
    std::cout << "[probe] enviados " << sent << "/" << a.count << " datagramas de "
              << a.size + VIDEO_HEADER_SIZE << " B (conexión " << (alive ? "viva" : "CERRADA") << ")"
              << std::endl;
    std::cout << "PROBE_RESULT role=client handshake=ok handshake_ms=" << hs_ms
              << " sent=" << sent << " total=" << a.count << std::endl;
    return 0;
}

// ---------------------------------------------------------------------------
int run_server(const Args& a) {
    std::unique_ptr<QuicMultipathServer> s;
    try {
        s = std::make_unique<QuicMultipathServer>("0.0.0.0", a.port, a.cert, a.key);
    } catch (const std::exception& e) {
        std::cerr << "[probe] error creando el servidor: " << e.what() << std::endl;
        return 1;
    }
    std::cout << "[probe] servidor escuchando en 0.0.0.0:" << a.port << std::endl;

    std::vector<bool> seen;
    uint32_t total = 0;
    uint64_t unique = 0, dup = 0, bad = 0;
    std::vector<double> lat_ms;
    const auto t0 = Clock::now();
    auto last = Clock::now();
    bool got_any = false, announced = false;

    while (!g_stop) {
        const auto now = Clock::now();
        if (a.duration_s > 0 && std::chrono::duration<double>(now - t0).count() >= a.duration_s) break;
        if (got_any && std::chrono::duration<double>(now - last).count() >= a.idle_exit_s) break;
        if (got_any && total > 0 && unique == total) break;
        if (!announced && s->has_client()) {
            announced = true;
            std::cout << "[probe] handshake completado con el cliente" << std::endl;
        }

        ByteBuffer d;
        if (!s->wait_for_datagram(d, 100)) continue;
        const uint64_t rx_ns = mono_ns();
        got_any = true;
        last = Clock::now();
        if (d.size() < VIDEO_HEADER_SIZE + kProbeHdr ||
            std::memcmp(d.data() + VIDEO_HEADER_SIZE, kMagic, 4) != 0) {
            ++bad;
            continue;
        }
        const uint8_t* p = d.data() + VIDEO_HEADER_SIZE;
        uint32_t seq, tot;
        uint64_t tx_ns;
        std::memcpy(&seq, p + 4, 4);
        std::memcpy(&tot, p + 8, 4);
        std::memcpy(&tx_ns, p + 12, 8);
        if (tot == 0 || seq >= tot) { ++bad; continue; }
        if (tot != total) { total = tot; seen.assign(tot, false); unique = 0; dup = 0; lat_ms.clear(); }
        if (seen[seq]) { ++dup; continue; }
        seen[seq] = true;
        ++unique;
        lat_ms.push_back(static_cast<double>(rx_ns - tx_ns) / 1e6);
    }

    s->close();
    std::sort(lat_ms.begin(), lat_ms.end());
    auto pct = [&](double q) {
        if (lat_ms.empty()) return 0.0;
        return lat_ms[std::min(lat_ms.size() - 1, static_cast<size_t>(q * (lat_ms.size() - 1) + 0.5))];
    };
    const double delivery = total ? static_cast<double>(unique) / total : 0.0;
    std::cout << std::fixed << std::setprecision(1)
              << "[probe] recibidos " << unique << "/" << total << " (" << 100.0 * delivery
              << " %), duplicados=" << dup << ", inválidos=" << bad
              << " | latencia 1 sentido ms: p50=" << pct(0.5) << " p95=" << pct(0.95)
              << " max=" << pct(1.0) << std::endl;
    std::cout << "PROBE_RESULT role=server handshake=" << (announced || got_any ? "ok" : "none")
              << " received=" << unique << " total=" << total << " delivery=" << std::setprecision(3)
              << delivery << std::setprecision(1) << " lat_p50_ms=" << pct(0.5)
              << " lat_p95_ms=" << pct(0.95) << std::endl;
    if (!got_any) return 2;
    return delivery + 1e-9 >= a.min_delivery ? 0 : 3;
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::cout << std::unitbuf;
    Args a;
    try {
        if (!parse(argc, argv, a)) { usage(); return 1; }
    } catch (const std::exception& e) {
        std::cerr << e.what() << std::endl;
        usage();
        return 1;
    }
    return a.mode == "client" ? run_client(a) : run_server(a);
}
