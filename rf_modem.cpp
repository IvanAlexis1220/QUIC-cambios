// rf_modem.cpp
// ============================================================================
// Módem de radio punto a punto: TUN <-> OFDM (liquid-dsp) <-> radio.
// ============================================================================
// Expone una interfaz de red virtual (tun, ej. "rf0"). Todo paquete IP que el
// kernel mande por ella se empaqueta como trama OFDM y se transmite por la
// radio. Del otro lado, otra instancia de este programa demodula la trama y
// entrega el paquete a su tun.
//
// Backends de radio (--backend):
//   bladerf  la bladeRF real (por defecto).
//   sim      canal simulado por un socket Unix (AWGN/CFO/pérdidas), con el
//            mismo DSP: prueba el módem completo sin hardware.
//   null     "módem nulo": paquetes IP crudos por un socket Unix, sin DSP.
//            Aísla TUN/rutas/QUIC del PHY.
//
// Modo --bench: no abre TUN. Envía --bench-count tramas numeradas de
// --bench-size bytes y cuenta las que recibe del otro nodo (FER, EVM, CFO).
// Es la prueba de calibración del enlace RF antes de meter IP/QUIC encima.
//
// FDD: frecuencias de TX y RX separadas (--txfreq / --rxfreq). Half-duplex
// (misma frecuencia) solo con --half-duplex: se silencia el RX mientras se
// transmite y se escucha el canal antes de transmitir.
//
// LIMITACIÓN DE HARDWARE (bladeRF 2.0 micro / AD9361): TX1/TX2 comparten LO y
// RX1/RX2 comparten otro; se usa solo el canal 0 (TX1/RX1).
// ============================================================================

#include "rf/bench_frames.h"
#include "rf/ofdm_phy.h"
#include "rf/radio_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <linux/if.h>
#include <linux/if_tun.h>

namespace {

std::atomic<bool> g_stop{false};
void handle_sigint(int) { g_stop.store(true); }

inline void atomic_max(std::atomic<uint32_t>& a, uint32_t v) {
    uint32_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v)) {}
}

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ----------------------------------------------------------------------
// Configuración de línea de comandos
// ----------------------------------------------------------------------
struct RfModemConfig {
    std::string backend = "bladerf";   // bladerf | sim | null
    std::string tun_name = "rf0";
    std::string tun_cidr;              // ej. "10.10.1.1/30"
    std::string device;                // identificador libbladeRF ("" = primer dispositivo)
    std::string tx_mode = "timed";     // timed | now (ver radio_backend.h)

    double freq_hz = 915000000.0;      // atajo: fija TX y RX a la vez (half-duplex)
    double tx_freq_hz = -1.0;          // <0 => usa freq_hz
    double rx_freq_hz = -1.0;          // <0 => usa freq_hz

    double sample_rate_hz = 2000000.0;
    // OFDM M=64: ~52 portadoras activas => ~1.6 MHz ocupados a 2 Msps.
    double bandwidth_hz = 2000000.0;
    // Poca ganancia de TX y ganancia de RX alta (mejor figura de ruido del
    // AD9361). Calibrar con --bench (objetivo: pico RX < 0.5, EVM < -15 dB).
    double tx_gain_db = 25.0;
    double rx_gain_db = 30.0;   // con 50 el piso de ruido ya estaba en -17 dBFS

    // Debe coincidir con quic_config::RF_TUN_MTU (>= ~1270 para datagramas QUIC de 1200 B).
    unsigned int mtu = 1400;

    // Solo half-duplex: umbral de carrier sense (RMS normalizado, 0..1).
    double cs_threshold = 0.05;
    bool allow_half_duplex = false;

    rf::PhyParams phy;   // mod, fec, tx_scale, node_id

    // Canal simulado / módem nulo
    std::string link_rx;     // socket Unix propio
    std::string link_tx;     // socket Unix del otro nodo
    double sim_snr_db = 30.0;
    double sim_cfo_hz = 0.0;
    double sim_drop = 0.0;

    // Banco de pruebas de tramas
    bool bench = false;
    unsigned int bench_size = 1280;
    unsigned int bench_count = 200;
    unsigned int bench_interval_ms = 20;

    double duration_s = 0.0;       // 0 = hasta Ctrl+C
    unsigned int stats_interval_s = 5;
};

bool parse_args(int argc, char** argv, RfModemConfig& cfg) {
    bool freq_given = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error(std::string("Falta valor para ") + flag);
            }
            return argv[++i];
        };
        if (a == "--backend") cfg.backend = next("--backend");
        else if (a == "--tun") cfg.tun_name = next("--tun");
        else if (a == "--cidr") cfg.tun_cidr = next("--cidr");
        else if (a == "--device") cfg.device = next("--device");
        else if (a == "--tx-mode") cfg.tx_mode = next("--tx-mode");
        else if (a == "--channel") {
            if (std::stoi(next("--channel")) != 0) {
                std::cerr << "--channel distinto de 0 no está soportado: el stream BLADERF_*_X1 "
                          << "solo usa TX1/RX1." << std::endl;
                return false;
            }
        }
        else if (a == "--freq") { cfg.freq_hz = std::stod(next("--freq")); freq_given = true; }
        else if (a == "--txfreq") cfg.tx_freq_hz = std::stod(next("--txfreq"));
        else if (a == "--rxfreq") cfg.rx_freq_hz = std::stod(next("--rxfreq"));
        else if (a == "--samplerate") cfg.sample_rate_hz = std::stod(next("--samplerate"));
        else if (a == "--bandwidth") cfg.bandwidth_hz = std::stod(next("--bandwidth"));
        else if (a == "--txgain") cfg.tx_gain_db = std::stod(next("--txgain"));
        else if (a == "--rxgain") cfg.rx_gain_db = std::stod(next("--rxgain"));
        else if (a == "--mtu") cfg.mtu = static_cast<unsigned int>(std::stoi(next("--mtu")));
        else if (a == "--txscale") cfg.phy.tx_scale = std::stof(next("--txscale"));
        else if (a == "--cs-threshold") cfg.cs_threshold = std::stod(next("--cs-threshold"));
        else if (a == "--half-duplex") cfg.allow_half_duplex = true;
        else if (a == "--node-id") cfg.phy.node_id = static_cast<unsigned int>(std::stoi(next("--node-id")));
        else if (a == "--mod") cfg.phy.mod = next("--mod");
        else if (a == "--fec") cfg.phy.fec = next("--fec");
        else if (a == "--link-rx") cfg.link_rx = next("--link-rx");
        else if (a == "--link-tx") cfg.link_tx = next("--link-tx");
        else if (a == "--sim-snr") cfg.sim_snr_db = std::stod(next("--sim-snr"));
        else if (a == "--sim-cfo") cfg.sim_cfo_hz = std::stod(next("--sim-cfo"));
        else if (a == "--sim-drop") cfg.sim_drop = std::stod(next("--sim-drop"));
        else if (a == "--bench") cfg.bench = true;
        else if (a == "--bench-size") cfg.bench_size = static_cast<unsigned int>(std::stoi(next("--bench-size")));
        else if (a == "--bench-count") cfg.bench_count = static_cast<unsigned int>(std::stoi(next("--bench-count")));
        else if (a == "--bench-interval-ms") cfg.bench_interval_ms = static_cast<unsigned int>(std::stoi(next("--bench-interval-ms")));
        else if (a == "--duration") cfg.duration_s = std::stod(next("--duration"));
        else if (a == "--stats-interval") cfg.stats_interval_s = static_cast<unsigned int>(std::stoi(next("--stats-interval")));
        else if (a == "-h" || a == "--help") return false;
        else {
            std::cerr << "Argumento desconocido: " << a << std::endl;
            return false;
        }
    }
    (void)freq_given;
    if (cfg.backend != "bladerf" && cfg.backend != "sim" && cfg.backend != "null") {
        std::cerr << "--backend debe ser bladerf, sim o null" << std::endl;
        return false;
    }
    if (cfg.backend != "bladerf" && (cfg.link_rx.empty() || cfg.link_tx.empty())) {
        std::cerr << "--backend " << cfg.backend << " requiere --link-rx y --link-tx" << std::endl;
        return false;
    }
    if (cfg.backend == "null" && cfg.bench) {
        std::cerr << "--bench necesita el PHY: usa --backend bladerf o sim" << std::endl;
        return false;
    }
    if (!cfg.bench && cfg.tun_cidr.empty()) {
        std::cerr << "Falta --cidr (ej. --cidr 10.10.1.1/30)" << std::endl;
        return false;
    }
    if (cfg.tx_freq_hz < 0) cfg.tx_freq_hz = cfg.freq_hz;
    if (cfg.rx_freq_hz < 0) cfg.rx_freq_hz = cfg.freq_hz;
    if (cfg.mtu < 576 || cfg.mtu > 4000) {
        std::cerr << "--mtu fuera de rango (576..4000)" << std::endl;
        return false;
    }
    if (cfg.bench && (cfg.bench_size < 16 || cfg.bench_size > 4000)) {
        std::cerr << "--bench-size fuera de rango (16..4000)" << std::endl;
        return false;
    }
    if (cfg.phy.node_id == 0 && !cfg.tun_cidr.empty()) {
        // Último octeto de la IP de --cidr.
        const std::string ip = cfg.tun_cidr.substr(0, cfg.tun_cidr.find('/'));
        const size_t dot = ip.rfind('.');
        if (dot != std::string::npos) {
            cfg.phy.node_id = static_cast<unsigned int>(std::stoul(ip.substr(dot + 1))) & 0xFFu;
        }
    }
    if (cfg.phy.node_id == 0) {
        std::cerr << "Falta --node-id (en --bench sin --cidr es obligatorio; usa 1 y 2)" << std::endl;
        return false;
    }
    cfg.phy.node_id &= 0xFFu;
    const std::string err = rf::validate_params(cfg.phy);
    if (!err.empty()) {
        std::cerr << err << std::endl;
        return false;
    }
    return true;
}

bool in_ism_band(double f_lo, double f_hi) {
    // Bandas ISM sin licencia en México/EE.UU. (IFT / FCC 15.247).
    return (f_lo >= 902.0e6 && f_hi <= 928.0e6) ||
           (f_lo >= 2400.0e6 && f_hi <= 2483.5e6) ||
           (f_lo >= 5725.0e6 && f_hi <= 5850.0e6);
}

void print_usage(const char* prog) {
    std::cerr << "Uso: " << prog << " --cidr <ip/prefijo> [opciones]\n"
              << "  --backend <b>        bladerf (default), sim (canal simulado), null (sin DSP)\n"
              << "  --tun <nombre>       nombre de la interfaz tun (default rf0)\n"
              << "  --cidr <ip/prefijo>  IP local de este extremo del enlace\n"
              << "  --device <id>        bladeRF, ej. \"*:serial=dd8211fa\" (default: la primera)\n"
              << "  --tx-mode <m>        ráfagas TX: timed (timestamp, default) o now (TX_NOW; solo diagnóstico)\n"
              << "  --txfreq <Hz>        frecuencia de TRANSMISIÓN\n"
              << "  --rxfreq <Hz>        frecuencia de RECEPCIÓN\n"
              << "  --freq <Hz>          atajo: misma frecuencia TX y RX (requiere --half-duplex)\n"
              << "  --half-duplex        permite TX y RX en la misma frecuencia (mejor esfuerzo)\n"
              << "  --samplerate <Hz>    tasa de muestreo (default 2e6)\n"
              << "  --bandwidth <Hz>     ancho de banda analógico (default 2e6)\n"
              << "  --txgain <dB>        ganancia TX (default 25)\n"
              << "  --rxgain <dB>        ganancia RX (default 30)\n"
              << "  --mtu <bytes>        MTU del tun (default 1400; mínimo ~1270 para QUIC)\n"
              << "  --txscale <0-1>      escala digital de la señal TX (default 0.25)\n"
              << "  --mod <esquema>      modulación del payload: qpsk, qam16, ... (default qpsk)\n"
              << "  --fec <esquema>      FEC del payload: h128, secded7264, g2412, none, ... (default h128)\n"
              << "  --node-id <1-255>    id de nodo en la cabecera (default: último octeto de --cidr)\n"
              << "  --cs-threshold <x>   umbral de carrier sense en half-duplex (default 0.05)\n"
              << "  --link-rx/--link-tx <ruta>  sockets Unix del canal (backends sim y null)\n"
              << "  --sim-snr <dB>       SNR del canal simulado (default 30)\n"
              << "  --sim-cfo <Hz>       CFO del canal simulado (default 0)\n"
              << "  --sim-drop <p>       prob. de perder un bloque RX en el canal simulado (default 0)\n"
              << "  --bench              sin TUN: envía tramas numeradas y mide FER del otro nodo\n"
              << "  --bench-size <B>     tamaño de trama en --bench (default 1280)\n"
              << "  --bench-count <n>    tramas a enviar en --bench (default 200; 0 = solo recibir)\n"
              << "  --bench-interval-ms <ms>  pausa entre tramas en --bench (default 20)\n"
              << "  --duration <s>       termina solo tras s segundos (default: hasta Ctrl+C)\n"
              << "  --stats-interval <s> periodo de las estadísticas (default 5)\n"
              << "\nFDD recomendado (>= 10 MHz de separación). Path primario:\n"
              << "  Nodo A: " << prog << " --cidr 10.10.1.1/30 --txfreq 910e6 --rxfreq 920e6 --device '*:serial=...'\n"
              << "  Nodo B: " << prog << " --cidr 10.10.1.2/30 --txfreq 920e6 --rxfreq 910e6 --device '*:serial=...'\n"
              << "Banco de pruebas RF (sin IP):\n"
              << "  Nodo A: " << prog << " --bench --node-id 1 --txfreq 910e6 --rxfreq 920e6 ...\n"
              << "  Nodo B: " << prog << " --bench --node-id 2 --txfreq 920e6 --rxfreq 910e6 --bench-count 0 ...\n";
}

// ----------------------------------------------------------------------
// TUN
// ----------------------------------------------------------------------
int open_tun(const std::string& name) {
    int fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error(
            "No se pudo abrir /dev/net/tun (¿corres como root, con CAP_NET_ADMIN o "
            "dentro de un namespace de red propio? ver scripts/node.sh)");
    }
    ifreq ifr{};
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    std::strncpy(ifr.ifr_name, name.c_str(), IFNAMSIZ - 1);
    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        ::close(fd);
        throw std::runtime_error("ioctl(TUNSETIFF) falló para la interfaz " + name +
                                 " (¿ya hay otro rf_modem usándola en este namespace?)");
    }
    return fd;
}

void run_ip_command(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>("ip"));
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    pid_t pid = fork();
    if (pid < 0) {
        throw std::runtime_error("fork() falló al querer correr `ip`");
    }
    if (pid == 0) {
        execvp("ip", argv.data());
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        std::cerr << "[rf_modem] Aviso: `ip";
        for (const auto& a : args) std::cerr << ' ' << a;
        std::cerr << "` devolvió código " << WEXITSTATUS(status) << std::endl;
    }
}

// IPv6 en el TUN genera Router Solicitation / MLD / mDNS: tráfico inútil que
// gasta aire en un enlace de ~1.3 Mbps.
void disable_ipv6_on(const std::string& name) {
    const std::string path = "/proc/sys/net/ipv6/conf/" + name + "/disable_ipv6";
    int fd = open(path.c_str(), O_WRONLY);
    if (fd >= 0) {
        ssize_t r = write(fd, "1", 1);
        (void)r;
        ::close(fd);
    }
}

void configure_tun(const std::string& name, const std::string& cidr, unsigned int mtu) {
    run_ip_command({"addr", "add", cidr, "dev", name});
    disable_ipv6_on(name);
    run_ip_command({"link", "set", "dev", name, "mtu", std::to_string(mtu)});
    // txqueuelen por defecto = 500 paquetes: >3 s de cola a ~7 ms por paquete.
    // Con 16 (~120 ms) la congestión se ve como pérdida, que es lo que el
    // control de congestión de QUIC necesita.
    run_ip_command({"link", "set", "dev", name, "txqueuelen", "16"});
    run_ip_command({"link", "set", "dev", name, "multicast", "off"});
    run_ip_command({"link", "set", "dev", name, "up"});
}

bool looks_like_ip(const uint8_t* p, unsigned int len, unsigned int mtu) {
    if (len == 0 || len > mtu) return false;
    const unsigned int v = p[0] >> 4;
    return v == 4 || v == 6;
}

// ----------------------------------------------------------------------
// Estado compartido del enlace (solo relevante en half-duplex)
// ----------------------------------------------------------------------
struct LinkState {
    bool half_duplex = false;
    double cs_threshold = 0.05;
    std::atomic<bool> tx_active{false};
    std::atomic<int64_t> last_busy_ns{0};   // última vez que se vio energía ajena
    std::atomic<uint32_t> rx_peak_q{0};     // x10000
    std::atomic<uint32_t> rx_rms_q{0};
    std::atomic<int64_t> mute_until_ns{0};  // RX silenciado hasta este instante
    int64_t tx_pipeline_ns = 0;
    double sample_rate_hz = 2.0e6;
};

struct Counters {
    std::atomic<uint64_t> tx_frames{0};
    std::atomic<uint64_t> tx_bytes{0};
    std::atomic<uint64_t> tx_errors{0};
    std::atomic<uint64_t> rx_overruns{0};
    std::atomic<uint64_t> rx_delivered{0};      // paquetes entregados al TUN
    std::atomic<uint64_t> rx_bytes{0};
    std::atomic<uint64_t> rx_not_ip{0};
    std::atomic<uint64_t> tun_write_errors{0};
};

// Cola acotada de bloques de muestras entre el hilo de lectura y el de DSP.
struct SampleBlockQueue {
    using Block = std::vector<int16_t>;   // SC16Q11 intercalado
    explicit SampleBlockQueue(size_t max_blocks) : max_blocks_(max_blocks) {}

    void push(Block&& b) {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (q_.size() >= max_blocks_) {
                q_.pop_front();            // se descarta lo MÁS VIEJO
                overflow_blocks.fetch_add(1);
            }
            q_.push_back(std::move(b));
        }
        cv_.notify_one();
    }
    bool pop(Block& out, int timeout_ms) {
        std::unique_lock<std::mutex> lock(m_);
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                     [this] { return !q_.empty() || g_stop.load(); });
        if (q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        return true;
    }
    void wake_all() { cv_.notify_all(); }
    std::atomic<uint64_t> overflow_blocks{0};

private:
    size_t max_blocks_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Block> q_;
};

// ----------------------------------------------------------------------
// Banco de pruebas: tramas numeradas
// ----------------------------------------------------------------------
struct BenchRx {
    std::mutex m;
    std::vector<bool> seen;
    uint32_t total = 0;
    uint64_t unique = 0;
    uint64_t dup = 0;
    uint64_t corrupt = 0;     // CRC ok pero contenido distinto (no debería pasar)
    uint64_t other = 0;       // tramas que no son del banco
    int64_t first_ns = 0, last_ns = 0;

    void on_payload(const uint8_t* p, unsigned int len) {
        std::lock_guard<std::mutex> lock(m);
        if (len < 12 || std::memcmp(p, rf::kBenchMagic, 4) != 0) { ++other; return; }
        uint32_t seq, tot;
        if (!rf::check_bench_payload(p, len, seq, tot)) { ++corrupt; return; }
        if (total != tot) { total = tot; seen.assign(tot, false); unique = 0; dup = 0; }
        if (seen[seq]) { ++dup; return; }
        seen[seq] = true;
        ++unique;
        last_ns = now_ns();
        if (first_ns == 0) first_ns = last_ns;
    }

    void report(const char* tag) {
        std::lock_guard<std::mutex> lock(m);
        if (total == 0) {
            std::cout << "[bench] " << tag << ": ninguna trama de banco recibida (otras=" << other << ")" << std::endl;
            return;
        }
        // Las que todavía no deberían haber llegado no cuentan: hasta la mayor recibida.
        uint32_t hi = 0;
        for (uint32_t i = 0; i < total; ++i) if (seen[i]) hi = i;
        const double fer_sofar = 100.0 * (1.0 - static_cast<double>(unique) / (hi + 1));
        const double fer_total = 100.0 * (1.0 - static_cast<double>(unique) / total);
        std::cout << std::fixed << std::setprecision(1)
                  << "[bench] " << tag << ": recibidas " << unique << "/" << total
                  << " (FER hasta seq " << hi << ": " << fer_sofar << " %, FER total: " << fer_total
                  << " %), duplicadas=" << dup << ", corruptas=" << corrupt << std::endl;
        std::cout.unsetf(std::ios::fixed);
    }
};

// ----------------------------------------------------------------------
// Hilos
// ----------------------------------------------------------------------
// Half-duplex: espera canal libre (sin energía ajena en 2 ms), tope 100 ms,
// más un backoff aleatorio de 0-4 ms.
void wait_for_clear_channel(LinkState& link) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    const int64_t deadline = now_ns() + 100'000'000LL;
    while (!g_stop.load() && now_ns() < deadline) {
        if (now_ns() - link.last_busy_ns.load() >= 2'000'000LL) break;
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    std::this_thread::sleep_for(std::chrono::microseconds(rng() % 4000));
}

void transmit_packet(rf::RadioBackend& radio, rf::OfdmTx& tx, LinkState& link, Counters& c,
                     const uint8_t* pkt, size_t n, std::vector<int16_t>& iq) {
    const unsigned int burst_samples = tx.build_burst_sc16(pkt, n, iq);
    if (link.half_duplex) {
        wait_for_clear_channel(link);
        link.tx_active.store(true);
    }
    const bool ok = radio.tx_burst(iq.data(), burst_samples);
    if (link.half_duplex) {
        // tx_burst() vuelve cuando las muestras se COPIARON a un buffer, no
        // cuando salieron al aire: silencio = ráfaga + pipeline + 2 ms.
        const int64_t burst_ns = static_cast<int64_t>(1e9 * burst_samples / link.sample_rate_hz);
        link.mute_until_ns.store(now_ns() + burst_ns + link.tx_pipeline_ns + 2'000'000LL);
        link.tx_active.store(false);
    }
    if (ok) {
        c.tx_frames.fetch_add(1);
        c.tx_bytes.fetch_add(n);
    } else {
        c.tx_errors.fetch_add(1);
    }
}

// tun -> OFDM -> radio
void tx_thread_main(rf::RadioBackend& radio, rf::OfdmTx& tx, int tun_fd, LinkState& link, Counters& c) {
    std::vector<uint8_t> pkt(4096);
    std::vector<int16_t> iq;
    while (!g_stop.load()) {
        pollfd pfd{tun_fd, POLLIN, 0};
        if (poll(&pfd, 1, 50) <= 0) continue;
        ssize_t n = read(tun_fd, pkt.data(), pkt.size());
        if (n <= 0) continue;
        transmit_packet(radio, tx, link, c, pkt.data(), static_cast<size_t>(n), iq);
    }
}

// tramas de banco -> OFDM -> radio
void bench_tx_thread_main(rf::RadioBackend& radio, rf::OfdmTx& tx, const RfModemConfig& cfg,
                          LinkState& link, Counters& c) {
    std::vector<uint8_t> pkt(cfg.bench_size);
    std::vector<int16_t> iq;
    // Pausa inicial: que el otro nodo tenga tiempo de arrancar.
    for (int i = 0; i < 20 && !g_stop.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (uint32_t seq = 0; seq < cfg.bench_count && !g_stop.load(); ++seq) {
        rf::fill_bench_payload(pkt, seq, cfg.bench_count);
        transmit_packet(radio, tx, link, c, pkt.data(), pkt.size(), iq);
        std::this_thread::sleep_for(std::chrono::milliseconds(cfg.bench_interval_ms));
    }
    if (cfg.bench_count > 0) {
        std::cout << "[bench] TX: " << c.tx_frames.load() << " tramas de " << cfg.bench_size
                  << " B enviadas." << std::endl;
    }
}

// radio -> cola (NO hace DSP, para no atrasar la lectura)
void rx_thread_main(rf::RadioBackend& radio, SampleBlockQueue& queue, LinkState& link, Counters& c) {
    const unsigned int block_len = 4096;
    std::vector<int16_t> iq(static_cast<size_t>(block_len) * 2);
    while (!g_stop.load()) {
        bool overrun = false;
        int n = radio.rx_block(iq.data(), block_len, overrun);
        if (n < 0) {
            if (!g_stop.load()) {
                std::cerr << "[rf_modem] Fallo crítico de RX (¿se desconectó la placa?)." << std::endl;
                g_stop.store(true);
            }
            break;
        }
        if (overrun) c.rx_overruns.fetch_add(1);
        if (n == 0) continue;

        if (link.half_duplex) {
            if (link.tx_active.load() || now_ns() < link.mute_until_ns.load()) {
                continue; // transmitiendo (o recién terminado): se ignora el RX
            }
        }

        double acc = 0.0;
        int peak = 0;
        for (int i = 0; i < 2 * n; ++i) {
            const int v = iq[static_cast<size_t>(i)];
            acc += static_cast<double>(v) * v;
            peak = std::max(peak, std::abs(v));
        }
        const double rms = std::sqrt(acc / n) / 2048.0;   // RMS complejo normalizado
        atomic_max(link.rx_peak_q, static_cast<uint32_t>(std::min(peak / 2048.0, 4.0) * 10000.0));
        atomic_max(link.rx_rms_q, static_cast<uint32_t>(std::min(rms, 4.0) * 10000.0));
        if (link.half_duplex && rms > link.cs_threshold) {
            link.last_busy_ns.store(now_ns());
        }
        queue.push(SampleBlockQueue::Block(iq.begin(), iq.begin() + 2 * n));
    }
    queue.wake_all();
}

// cola -> OFDM RX -> callback
void dsp_thread_main(rf::OfdmRx& rx, SampleBlockQueue& queue) {
    SampleBlockQueue::Block block;
    while (!g_stop.load()) {
        if (!queue.pop(block, 20)) continue;
        rx.execute_sc16(block.data(), static_cast<unsigned int>(block.size() / 2));
    }
}

// Módem nulo: TUN <-> socket Unix, paquetes IP crudos.
void null_tx_thread_main(rf::UnixDgramLink& link, int tun_fd, Counters& c) {
    std::vector<uint8_t> pkt(4096);
    while (!g_stop.load()) {
        pollfd pfd{tun_fd, POLLIN, 0};
        if (poll(&pfd, 1, 50) <= 0) continue;
        ssize_t n = read(tun_fd, pkt.data(), pkt.size());
        if (n <= 0) continue;
        if (link.send(pkt.data(), static_cast<size_t>(n))) {
            c.tx_frames.fetch_add(1);
            c.tx_bytes.fetch_add(static_cast<uint64_t>(n));
        } else {
            c.tx_errors.fetch_add(1);
        }
    }
}

void null_rx_thread_main(rf::UnixDgramLink& link, int tun_fd, unsigned int mtu, Counters& c) {
    std::vector<uint8_t> pkt(8192);
    while (!g_stop.load()) {
        ssize_t n = link.recv(pkt.data(), pkt.size(), 50);
        if (n <= 0) continue;
        if (!looks_like_ip(pkt.data(), static_cast<unsigned int>(n), mtu)) {
            c.rx_not_ip.fetch_add(1);
            continue;
        }
        if (write(tun_fd, pkt.data(), static_cast<size_t>(n)) > 0) {
            c.rx_delivered.fetch_add(1);
            c.rx_bytes.fetch_add(static_cast<uint64_t>(n));
        } else {
            c.tun_write_errors.fetch_add(1);
        }
    }
}

void print_stats(const Counters& c, const rf::OfdmRx* rx, const rf::OfdmTx* tx,
                 const SampleBlockQueue* queue, LinkState& link, bool bench) {
    std::cout << "[rf_modem] TX: " << c.tx_frames.load() << " tramas, " << c.tx_bytes.load()
              << " B, " << c.tx_errors.load() << " errores | RX: ";
    if (rx != nullptr) {
        std::cout << rx->counters.frames_ok.load() << " ok, "
                  << rx->counters.payload_crc_bad.load() << " CRC payload mal, "
                  << rx->counters.header_bad.load() << " cabecera mal/ajena, "
                  << rx->counters.self_frames.load() << " propias";
    }
    if (!bench) {
        std::cout << " | al TUN: " << c.rx_delivered.load() << " paquetes, " << c.rx_bytes.load()
                  << " B, no-IP " << c.rx_not_ip.load() << ", err " << c.tun_write_errors.load();
    }
    if (queue != nullptr) {
        std::cout << " | overruns: " << c.rx_overruns.load()
                  << ", bloques DSP descartados: " << queue->overflow_blocks.load();
    }
    std::cout << std::endl;

    if (rx == nullptr) return;
    auto& rc = const_cast<rf::RxCounters&>(rx->counters);
    const uint64_t nq = rc.quality_count.exchange(0);
    const double evm  = rc.evm_sum_mdb.exchange(0) / 1000.0;
    const double rssi = rc.rssi_sum_mdb.exchange(0) / 1000.0;
    // rad/muestra -> Hz
    const double cfo  = rc.cfo_sum_urad.exchange(0) / 1e6 * link.sample_rate_hz / (2.0 * M_PI);
    if (nq > 0) {
        std::cout << "[rf_modem] Calidad (media de " << nq << " tramas): EVM=" << evm / nq
                  << " dB, RSSI(rel.)=" << rssi / nq << " dB, CFO=" << cfo / nq << " Hz" << std::endl;
        if (evm / nq > -12.0) {
            std::cerr << "[rf_modem] AVISO: EVM > -12 dB: SNR insuficiente para QPSK con margen. "
                      << "Sube --rxgain (si el pico RX < 0.5) o --txgain del otro nodo." << std::endl;
        }
    }
    const double rx_pk = link.rx_peak_q.exchange(0) / 10000.0;
    const double rx_rms = link.rx_rms_q.exchange(0) / 10000.0;
    const double tx_pk = tx ? const_cast<rf::OfdmTx*>(tx)->peak_q.exchange(0) / 10000.0 : 0.0;
    std::cout << "[rf_modem] Niveles (escala 0..1): RX pico=" << rx_pk
              << " RX rms(max bloque)=" << rx_rms << " | TX pico=" << tx_pk
              << ", muestras TX recortadas (acum.)=" << (tx ? tx->clipped_samples.load() : 0) << std::endl;
    if (rx_pk > 0.7) {
        std::cerr << "[rf_modem] AVISO: RX cerca de saturación (pico>0.7). Baja --rxgain "
                  << "o la --txgain del otro nodo." << std::endl;
    }
    if (tx_pk > 1.0) {
        std::cerr << "[rf_modem] AVISO: la señal TX se recorta. Baja --txscale." << std::endl;
    }
}

} // namespace

int main(int argc, char** argv) {
    RfModemConfig cfg;
    try {
        if (!parse_args(argc, argv, cfg)) {
            print_usage(argv[0]);
            return 1;
        }
    } catch (const std::exception& e) {
        std::cerr << "Error de argumentos: " << e.what() << std::endl;
        print_usage(argv[0]);
        return 1;
    }
    // Salida sin búfer de bloque: los logs llegan en orden aunque se redirijan a archivo.
    std::cout << std::unitbuf;

    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);
    std::signal(SIGPIPE, SIG_IGN);

    LinkState link;
    link.half_duplex = (cfg.backend == "bladerf") && (std::fabs(cfg.tx_freq_hz - cfg.rx_freq_hz) < 1.0);
    link.cs_threshold = cfg.cs_threshold;
    link.sample_rate_hz = cfg.sample_rate_hz;

    if (cfg.backend == "bladerf") {
        if (link.half_duplex && !cfg.allow_half_duplex) {
            std::cerr << "[rf_modem] ERROR: TX y RX en la MISMA frecuencia (" << cfg.tx_freq_hz
                      << " Hz). Usa FDD: --txfreq 910e6 --rxfreq 920e6 (nodo A) / "
                      << "--txfreq 920e6 --rxfreq 910e6 (nodo B), o fuerza --half-duplex." << std::endl;
            return 1;
        }
        if (!link.half_duplex && std::fabs(cfg.tx_freq_hz - cfg.rx_freq_hz) < 5.0e6) {
            std::cerr << "[rf_modem] AVISO: TX y RX separadas menos de 5 MHz: la fuga del TX propio "
                      << "puede desensibilizar el RX. Usa >= 10 MHz." << std::endl;
        }
        const double half_bw = cfg.bandwidth_hz / 2.0;
        if (!in_ism_band(cfg.tx_freq_hz - half_bw, cfg.tx_freq_hz + half_bw) ||
            !in_ism_band(cfg.rx_freq_hz - half_bw, cfg.rx_freq_hz + half_bw)) {
            std::cerr << "[rf_modem] AVISO: TX o RX (+/- " << half_bw / 1e6 << " MHz) queda fuera "
                      << "de las bandas ISM 902-928 MHz / 2400-2483.5 MHz." << std::endl;
        }
    }
    if (!cfg.bench && cfg.mtu < 1300) {
        std::cout << "[rf_modem] AVISO: --mtu " << cfg.mtu << " es menor que lo que necesitan "
                  << "los datagramas QUIC de 1200 B (~1260 B con cabeceras)." << std::endl;
    }

    int tun_fd = -1;

    Counters counters;
    std::vector<std::thread> threads;

    // --- Módem nulo: sin PHY ---
    std::unique_ptr<rf::UnixDgramLink> null_link;
    // --- PHY + radio ---
    std::unique_ptr<rf::RadioBackend> radio;
    std::unique_ptr<rf::OfdmTx> ofdm_tx;
    std::unique_ptr<rf::OfdmRx> ofdm_rx;
    BenchRx bench_rx;
    SampleBlockQueue sample_queue(64);   // 64 x 4096 muestras ~ 0.13 s a 2 Msps

    try {
        if (cfg.backend == "null") {
            null_link = std::make_unique<rf::UnixDgramLink>(cfg.link_rx, cfg.link_tx);
            std::cout << "[rf_modem] Módem nulo: " << cfg.link_rx << " <- / -> " << cfg.link_tx << std::endl;
        } else {
            ofdm_tx = std::make_unique<rf::OfdmTx>(cfg.phy);
            const unsigned int mtu = cfg.mtu;
            ofdm_rx = std::make_unique<rf::OfdmRx>(cfg.phy,
                [&, mtu](const uint8_t* p, unsigned int len, const rf::FrameQuality&) {
                    if (cfg.bench) {
                        bench_rx.on_payload(p, len);
                        return;
                    }
                    if (!looks_like_ip(p, len, mtu)) {
                        counters.rx_not_ip.fetch_add(1);
                        return;
                    }
                    if (write(tun_fd, p, len) > 0) {
                        counters.rx_delivered.fetch_add(1);
                        counters.rx_bytes.fetch_add(len);
                    } else {
                        counters.tun_write_errors.fetch_add(1);
                    }
                });
            if (cfg.backend == "bladerf") {
                rf::BladeRfConfig bc;
                bc.device = cfg.device;
                bc.tx_mode = cfg.tx_mode;
                bc.tx_freq_hz = cfg.tx_freq_hz;
                bc.rx_freq_hz = cfg.rx_freq_hz;
                bc.sample_rate_hz = cfg.sample_rate_hz;
                bc.bandwidth_hz = cfg.bandwidth_hz;
                bc.tx_gain_db = cfg.tx_gain_db;
                bc.rx_gain_db = cfg.rx_gain_db;
                radio = std::make_unique<rf::BladeRfBackend>(bc);
            } else {
                rf::SimConfig sc;
                sc.rx_path = cfg.link_rx;
                sc.tx_path = cfg.link_tx;
                sc.sample_rate_hz = cfg.sample_rate_hz;
                sc.snr_db = cfg.sim_snr_db;
                sc.cfo_hz = cfg.sim_cfo_hz;
                sc.block_drop_prob = cfg.sim_drop;
                sc.seed = cfg.phy.node_id;
                radio = std::make_unique<rf::SimBackend>(sc);
            }
            link.tx_pipeline_ns = radio->tx_pipeline_ns();
            std::cout << "[rf_modem] Radio: " << radio->describe() << std::endl;
        }
    } catch (const std::exception& e) {
        std::cerr << "Error configurando la radio: " << e.what() << std::endl;
        if (tun_fd >= 0) ::close(tun_fd);
        return 1;
    }

    // --- TUN (no en modo banco) ---
    // Se levanta DESPUÉS de la radio: abrir y sintonizar la bladeRF tarda
    // ~3 s y, con rf0 ya arriba, todo lo enviado en ese intervalo se perdía
    // (QUIC/ping veían la interfaz lista antes que el enlace).
    if (!cfg.bench) {
        try {
            tun_fd = open_tun(cfg.tun_name);
            configure_tun(cfg.tun_name, cfg.tun_cidr, cfg.mtu);
            std::cout << "[rf_modem] Interfaz " << cfg.tun_name << " lista con " << cfg.tun_cidr
                      << " (mtu " << cfg.mtu << ", node_id " << cfg.phy.node_id << ")" << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "Error configurando TUN: " << e.what() << std::endl;
            if (tun_fd >= 0) ::close(tun_fd);
            return 1;
        }
    }

    if (link.half_duplex) {
        std::cout << "[rf_modem] AVISO: half-duplex en " << cfg.tx_freq_hz << " Hz. Carrier sense + "
                  << "backoff; RX silenciado " << (link.tx_pipeline_ns / 1000000)
                  << " ms + duración de ráfaga tras cada TX." << std::endl;
    }

    if (null_link) {
        threads.emplace_back(null_tx_thread_main, std::ref(*null_link), tun_fd, std::ref(counters));
        threads.emplace_back(null_rx_thread_main, std::ref(*null_link), tun_fd, cfg.mtu, std::ref(counters));
    } else {
        if (cfg.bench) {
            threads.emplace_back(bench_tx_thread_main, std::ref(*radio), std::ref(*ofdm_tx),
                                 std::cref(cfg), std::ref(link), std::ref(counters));
        } else {
            threads.emplace_back(tx_thread_main, std::ref(*radio), std::ref(*ofdm_tx), tun_fd,
                                 std::ref(link), std::ref(counters));
        }
        threads.emplace_back(rx_thread_main, std::ref(*radio), std::ref(sample_queue),
                             std::ref(link), std::ref(counters));
        threads.emplace_back(dsp_thread_main, std::ref(*ofdm_rx), std::ref(sample_queue));
    }

    std::cout << "[rf_modem] Corriendo (backend=" << cfg.backend << ", mod=" << cfg.phy.mod
              << ", fec=" << cfg.phy.fec << (cfg.bench ? ", BANCO" : "") << "). Ctrl+C para detener."
              << std::endl;

    // Hilo principal: estadísticas y fin por --duration.
    const int64_t start = now_ns();
    int64_t next_stats = start + static_cast<int64_t>(cfg.stats_interval_s) * 1'000'000'000LL;
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const int64_t t = now_ns();
        if (cfg.duration_s > 0 && t - start >= static_cast<int64_t>(cfg.duration_s * 1e9)) {
            g_stop.store(true);
            break;
        }
        if (cfg.stats_interval_s > 0 && t >= next_stats) {
            next_stats += static_cast<int64_t>(cfg.stats_interval_s) * 1'000'000'000LL;
            print_stats(counters, ofdm_rx.get(), ofdm_tx.get(), null_link ? nullptr : &sample_queue,
                        link, cfg.bench);
            if (cfg.bench) bench_rx.report("parcial");
        }
    }

    sample_queue.wake_all();
    for (auto& t : threads) t.join();

    print_stats(counters, ofdm_rx.get(), ofdm_tx.get(), null_link ? nullptr : &sample_queue, link, cfg.bench);
    if (cfg.bench) bench_rx.report("FINAL");

    // Orden: primero se apaga la radio (ya no hay hilos que la usen), luego DSP y TUN.
    radio.reset();
    ofdm_rx.reset();
    ofdm_tx.reset();
    null_link.reset();
    if (tun_fd >= 0) ::close(tun_fd);
    std::cout << "[rf_modem] Detenido limpiamente." << std::endl;
    return 0;
}
