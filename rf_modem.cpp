// rf_modem.cpp
// ============================================================================
// Módem de radio punto a punto: TUN <-> OFDM (liquid-dsp) <-> bladeRF.
// ============================================================================
// Expone una interfaz de red virtual (tun, ej. "rf0"). Todo paquete IP que el
// kernel mande por ella se empaqueta como trama OFDM (ofdmflexframegen) y se
// transmite por la bladeRF. Del otro lado, otra bladeRF con este mismo
// programa demodula (ofdmflexframesync) y entrega el paquete a su tun.
//
// CAMBIOS RESPECTO A LA VERSIÓN ANTERIOR
//   1. FDD: frecuencias de TX y RX SEPARADAS (--txfreq / --rxfreq). La bladeRF
//      tiene LO de TX y de RX independientes, así que un nodo puede transmitir
//      en f1 y recibir en f2 a la vez. Antes ambos nodos usaban la misma
//      frecuencia sin control de acceso: los ACKs de QUIC chocaban con los
//      datos. Si se usa la MISMA frecuencia (half-duplex) se activa un modo de
//      mejor esfuerzo: se silencia el RX mientras se transmite (evita
//      decodificar la propia señal y reinyectarla al TUN) y se escucha el
//      canal antes de transmitir (carrier sense + backoff aleatorio).
//   2. El procesamiento DSP (ofdmflexframesync) ya no corre en el mismo hilo
//      que lee la bladeRF: un hilo de DSP consume una cola acotada. Antes, si
//      el DSP tardaba, bladerf_sync_rx se atrasaba y se perdían muestras
//      (overruns). Ahora hay contadores de overruns y de bloques descartados.
//   3. MTU por defecto 1400: los datagramas QUIC de 1200 B + QUIC/UDP/IP
//      (~1260-1270 B) no caben en un TUN de 1200.
//   4. --device para elegir bladeRF por identificador/serial (necesario cuando
//      haya más de una por nodo, una por path multipath).
//
// LIMITACIÓN DE HARDWARE (bladeRF 2.0 micro / AD9361):
// TX1/TX2 comparten un LO y RX1/RX2 comparten otro. Cada instancia maneja UN
// canal a UNA pareja (txfreq, rxfreq). Un segundo enlace (rf1) a otra
// frecuencia = otra bladeRF y otra instancia de rf_modem con --device, --tun y
// --cidr propios.
//
// COMPATIBILIDAD:
// Antes de compilar conviene revisar:
//   grep -n "bladerf_sync_config\|bladerf_set_gain_mode\|bladerf_set_gain\b" /usr/include/libbladeRF.h
//   grep -n "ofdmflexframegen_write\|ofdmflexframegenprops_s" /usr/include/liquid/liquid.h
// ============================================================================

#include <libbladeRF.h>
#include <liquid/liquid.h>

#include <atomic>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <chrono>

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

// Máximo atómico (para registrar picos de nivel entre hilos).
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
    std::string tun_name = "rf0";
    std::string tun_cidr;              // ej. "10.10.1.1/30"
    std::string device;                // identificador libbladeRF ("" = primer dispositivo)
    int bladerf_channel = 0;           // 0 -> TX1/RX1, 1 -> TX2/RX2

    double freq_hz = 915000000.0;      // atajo: fija TX y RX a la vez (half-duplex)
    double tx_freq_hz = -1.0;          // <0 => usa freq_hz
    bool split_freq_flag_used = false;  // se pasó --txfreq/--rxfreq
    double rx_freq_hz = -1.0;          // <0 => usa freq_hz

    double sample_rate_hz = 2000000.0;
    // Ancho ocupado por OFDM M=64 con la asignación por defecto de liquid:
    // ~52 portadoras activas de 64 => ~1.6 MHz a 2 Msps. Con 1.5 MHz de filtro
    // analógico las portadoras de los bordes (y sus pilotos) salían atenuadas.
    double bandwidth_hz = 2000000.0;
    // A 5 m la pérdida en espacio libre es ~46 dB (915 MHz). Conviene POCA
    // ganancia de TX y ganancia de RX ALTA: el AD9361 tiene mejor figura de
    // ruido con ganancia alta, y bajar la TX reduce además la fuga del TX
    // propio hacia el RX propio en FDD. Estimación: TX 25 dB -> ~-45 dBm,
    // RX ~-87 dBm a 5 m, ~-32 dBFS RMS con RX 50 dB (16 dB de margen a
    // saturación). Punto de partida; calibrar con RX rms / pico / EVM que
    // imprime el programa cada 5 s (objetivo: pico < 0.5, EVM < -15 dB).
    double tx_gain_db = 25.0;
    double rx_gain_db = 50.0;

    // Debe coincidir con quic_config::RF_TUN_MTU (>= ~1270 para datagramas QUIC de 1200 B).
    unsigned int mtu = 1400;

    // Escala digital antes de convertir a SC16Q11. La salida OFDM de
    // liquid-dsp tiene RMS complejo ~1.0 y PAPR de ~10-12 dB. Con 0.25 el
    // RMS por componente es ~0.18 y los picos de 4 sigma (~0.71) no recortan;
    // con 0.3 ya aparecían recortes esporádicos (EVM peor y espurias).
    double tx_scale = 0.25;

    // Solo half-duplex (misma frecuencia TX/RX): umbral de carrier sense
    // (RMS de la señal normalizada, 0..1). Hay que calibrarlo con tu ruido de
    // fondo y tu ganancia de RX.
    double cs_threshold = 0.05;
    // Half-duplex (misma frecuencia en TX y RX) solo si se pide explícitamente:
    // antes era el modo por DEFECTO (bastaba con olvidar --txfreq/--rxfreq) y
    // los ACKs de QUIC colisionaban con el video.
    bool allow_half_duplex = false;

    // Identificador de este nodo dentro del enlace (va en la cabecera de la
    // trama OFDM). Sirve para descartar tramas PROPIAS (eco en half-duplex o
    // acoplamiento) y tramas de otro enlace. 0 = último octeto de --cidr.
    unsigned int node_id = 0;

    // Esquema del payload. El receptor lo detecta solo (va en la cabecera de
    // liquid), así que los dos nodos NO tienen que coincidir.
    std::string mod_name = "qpsk";
    std::string fec_name = "h128";   // Hamming(12,8), r=2/3

    unsigned int ofdm_M = 64;
    unsigned int ofdm_cp_len = 16;
    unsigned int ofdm_taper_len = 4;
};

// Cabecera de usuario de 8 bytes de ofdmflexframe (protegida por CRC32 + Golay
// dentro de liquid): [0..2] = 'R','F','M'  [3] = versión  [4] = node_id
// [5..7] = reservado.
constexpr unsigned char kHdrMagic0 = 'R';
constexpr unsigned char kHdrMagic1 = 'F';
constexpr unsigned char kHdrMagic2 = 'M';
constexpr unsigned char kHdrVersion = 1;

// Parámetros del stream síncrono de libbladeRF.
// TX: buffers PEQUEÑOS. Cada ráfaga (BURST_END) se rellena con ceros hasta
// completar el buffer en curso; con 8192 muestras un paquete chico (ACK QUIC)
// ocupaba >= 4.1 ms de aire a 2 Msps. Con 2048 ocupa >= 1 ms.
constexpr unsigned int kTxNumBuffers   = 32;
constexpr unsigned int kTxBufferSize   = 2048;   // múltiplo de 1024
constexpr unsigned int kTxNumTransfers = 16;     // < kTxNumBuffers
// RX: buffers grandes (menos interrupciones USB; importante en WSL2/usbipd).
constexpr unsigned int kRxNumBuffers   = 16;
constexpr unsigned int kRxBufferSize   = 8192;
constexpr unsigned int kRxNumTransfers = 8;
constexpr unsigned int kStreamTimeoutMs = 3500;

bool parse_args(int argc, char** argv, RfModemConfig& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error(std::string("Falta valor para ") + flag);
            }
            return argv[++i];
        };
        if (a == "--tun") cfg.tun_name = next("--tun");
        else if (a == "--cidr") cfg.tun_cidr = next("--cidr");
        else if (a == "--device") cfg.device = next("--device");
        else if (a == "--channel") cfg.bladerf_channel = std::stoi(next("--channel"));
        else if (a == "--freq") cfg.freq_hz = std::stod(next("--freq"));
        else if (a == "--txfreq") { cfg.tx_freq_hz = std::stod(next("--txfreq")); cfg.split_freq_flag_used = true; }
        else if (a == "--rxfreq") { cfg.rx_freq_hz = std::stod(next("--rxfreq")); cfg.split_freq_flag_used = true; }
        else if (a == "--samplerate") cfg.sample_rate_hz = std::stod(next("--samplerate"));
        else if (a == "--bandwidth") cfg.bandwidth_hz = std::stod(next("--bandwidth"));
        else if (a == "--txgain") cfg.tx_gain_db = std::stod(next("--txgain"));
        else if (a == "--rxgain") cfg.rx_gain_db = std::stod(next("--rxgain"));
        else if (a == "--mtu") cfg.mtu = static_cast<unsigned int>(std::stoi(next("--mtu")));
        else if (a == "--txscale") cfg.tx_scale = std::stod(next("--txscale"));
        else if (a == "--cs-threshold") cfg.cs_threshold = std::stod(next("--cs-threshold"));
        else if (a == "--half-duplex") cfg.allow_half_duplex = true;
        else if (a == "--node-id") cfg.node_id = static_cast<unsigned int>(std::stoi(next("--node-id")));
        else if (a == "--mod") cfg.mod_name = next("--mod");
        else if (a == "--fec") cfg.fec_name = next("--fec");
        else if (a == "-h" || a == "--help") return false;
        else {
            std::cerr << "Argumento desconocido: " << a << std::endl;
            return false;
        }
    }
    if (cfg.tun_cidr.empty()) {
        std::cerr << "Falta --cidr (ej. --cidr 10.10.1.1/30)" << std::endl;
        return false;
    }
    if (cfg.tx_freq_hz < 0) cfg.tx_freq_hz = cfg.freq_hz;
    if (cfg.rx_freq_hz < 0) cfg.rx_freq_hz = cfg.freq_hz;

    // Con el layout BLADERF_RX_X1/TX_X1 libbladeRF SIEMPRE hace streaming del
    // canal 0. Con --channel 1 se configuraban frecuencia/ganancia en TX2/RX2
    // pero las muestras salían/entraban por TX1/RX1 (sin ganancia ni LO
    // correctos): enlace muerto sin ningún error visible.
    if (cfg.bladerf_channel != 0) {
        std::cerr << "--channel " << cfg.bladerf_channel << " no está soportado: el stream "
                  << "BLADERF_*_X1 solo usa el canal 0 (TX1/RX1). Conecta las antenas a "
                  << "TX1/RX1." << std::endl;
        return false;
    }
    if (cfg.tx_scale <= 0.0 || cfg.tx_scale > 1.0) {
        std::cerr << "--txscale debe estar en (0, 1]" << std::endl;
        return false;
    }
    if (cfg.mtu < 576 || cfg.mtu > 4000) {
        std::cerr << "--mtu fuera de rango (576..4000)" << std::endl;
        return false;
    }
    if (cfg.node_id == 0) {
        // Último octeto de la IP de --cidr.
        const std::string ip = cfg.tun_cidr.substr(0, cfg.tun_cidr.find('/'));
        const size_t dot = ip.rfind('.');
        if (dot != std::string::npos) {
            cfg.node_id = static_cast<unsigned int>(std::stoul(ip.substr(dot + 1))) & 0xFFu;
        }
    }
    cfg.node_id &= 0xFFu;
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
              << "  --tun <nombre>       nombre de la interfaz tun (default rf0)\n"
              << "  --cidr <ip/prefijo>  IP local de este extremo del enlace (obligatorio)\n"
              << "  --device <id>        identificador libbladeRF, ej. \"*:serial=ABCD\" (default: la primera)\n"
              << "  --channel <0|1>      canal físico: 0=TX1/RX1, 1=TX2/RX2 (default 0)\n"
              << "  --txfreq <Hz>        frecuencia de TRANSMISIÓN\n"
              << "  --rxfreq <Hz>        frecuencia de RECEPCIÓN\n"
              << "  --freq <Hz>          atajo: misma frecuencia TX y RX (requiere --half-duplex)\n"
              << "  --half-duplex        permite TX y RX en la misma frecuencia (mejor esfuerzo)\n"
              << "  --samplerate <Hz>    tasa de muestreo (default 2e6)\n"
              << "  --bandwidth <Hz>     ancho de banda analógico (default 2e6)\n"
              << "  --txgain <dB>        ganancia TX (default 25)\n"
              << "  --rxgain <dB>        ganancia RX (default 50)\n"
              << "  --mtu <bytes>        MTU del tun (default 1400; mínimo ~1270 para QUIC)\n"
              << "  --txscale <0-1>      escala digital de la señal TX (default 0.25)\n"
              << "  --mod <esquema>      modulación del payload: qpsk, qam16, ... (default qpsk)\n"
              << "  --fec <esquema>      FEC del payload: h128, secded7264, none, ... (default h128)\n"
              << "  --node-id <0-255>    id de nodo en la cabecera (default: último octeto de --cidr)\n"
              << "  --cs-threshold <x>   umbral de carrier sense en half-duplex (default 0.05)\n"
              << "\nRecomendado: FDD (una frecuencia por sentido, >= 10 MHz de separación). Path primario:\n"
              << "  Nodo A (emisor):   sudo " << prog << " --tun rf0 --cidr 10.10.1.1/30 --txfreq 910e6 --rxfreq 920e6\n"
              << "  Nodo B (receptor): sudo " << prog << " --tun rf0 --cidr 10.10.1.2/30 --txfreq 920e6 --rxfreq 910e6\n"
              << "Half-duplex (misma frecuencia, mejor esfuerzo):\n"
              << "  sudo " << prog << " --tun rf0 --cidr 10.10.1.1/30 --freq 915e6 --half-duplex\n";
}

// ----------------------------------------------------------------------
// TUN
// ----------------------------------------------------------------------
int open_tun(const std::string& name) {
    int fd = open("/dev/net/tun", O_RDWR);
    if (fd < 0) {
        throw std::runtime_error(
            "No se pudo abrir /dev/net/tun (¿corres como root o con "
            "CAP_NET_ADMIN? prueba: sudo setcap cap_net_admin+ep ./rf_modem)");
    }

    ifreq ifr{};
    ifr.ifr_flags = IFF_TUN | IFF_NO_PI;
    std::strncpy(ifr.ifr_name, name.c_str(), IFNAMSIZ - 1);

    if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
        ::close(fd);
        throw std::runtime_error("ioctl(TUNSETIFF) falló para la interfaz " + name);
    }
    return fd;
}

void run_ip_command(const std::vector<std::string>& args) {
    pid_t pid = fork();
    if (pid < 0) {
        throw std::runtime_error("fork() falló al querer correr `ip`");
    }
    if (pid == 0) {
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>("ip"));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp("ip", argv.data());
        _exit(127);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        std::cerr << "[rf_modem] Aviso: `ip` devolvió código "
                  << WEXITSTATUS(status) << " para el comando anterior." << std::endl;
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
    // txqueuelen por defecto de un TUN = 500 paquetes. A ~7 ms de aire por
    // paquete son >3 s de cola: latencia enorme y QUIC mide RTTs absurdos.
    // Con 16 paquetes (~120 ms) la congestión se ve como pérdida, que es lo
    // que el control de congestión de QUIC necesita.
    run_ip_command({"link", "set", "dev", name, "txqueuelen", "16"});
    run_ip_command({"link", "set", "dev", name, "multicast", "off"});
    run_ip_command({"link", "set", "dev", name, "up"});
}

// ----------------------------------------------------------------------
// bladeRF
// ----------------------------------------------------------------------
struct BladerfHandle {
    bladerf* dev = nullptr;
    bladerf_channel tx_ch{};
    bladerf_channel rx_ch{};

    BladerfHandle() = default;
    BladerfHandle(const BladerfHandle&) = delete;
    BladerfHandle& operator=(const BladerfHandle&) = delete;

    BladerfHandle(BladerfHandle&& other) noexcept
        : dev(other.dev), tx_ch(other.tx_ch), rx_ch(other.rx_ch) {
        other.dev = nullptr;
    }

    BladerfHandle& operator=(BladerfHandle&& other) noexcept {
        if (this != &other) {
            if (dev != nullptr) {
                bladerf_enable_module(dev, tx_ch, false);
                bladerf_enable_module(dev, rx_ch, false);
                bladerf_close(dev);
            }
            dev = other.dev;
            tx_ch = other.tx_ch;
            rx_ch = other.rx_ch;
            other.dev = nullptr;
        }
        return *this;
    }

    ~BladerfHandle() {
        if (dev != nullptr) {
            bladerf_enable_module(dev, tx_ch, false);
            bladerf_enable_module(dev, rx_ch, false);
            bladerf_close(dev);
        }
    }
};

void check_status(int status, const char* what) {
    if (status != 0) {
        throw std::runtime_error(std::string(what) + " falló: " + bladerf_strerror(status));
    }
}

BladerfHandle open_bladerf(const RfModemConfig& cfg) {
    BladerfHandle h;
    h.tx_ch = BLADERF_CHANNEL_TX(cfg.bladerf_channel);
    h.rx_ch = BLADERF_CHANNEL_RX(cfg.bladerf_channel);

    int status = bladerf_open(&h.dev, cfg.device.empty() ? nullptr : cfg.device.c_str());
    check_status(status, "bladerf_open");

    // LO de TX y de RX independientes => frecuencias distintas (FDD).
    check_status(bladerf_set_frequency(h.dev, h.tx_ch,
                     static_cast<bladerf_frequency>(cfg.tx_freq_hz)), "bladerf_set_frequency (TX)");
    check_status(bladerf_set_frequency(h.dev, h.rx_ch,
                     static_cast<bladerf_frequency>(cfg.rx_freq_hz)), "bladerf_set_frequency (RX)");

    bladerf_sample_rate actual_sr = 0;
    check_status(bladerf_set_sample_rate(h.dev, h.tx_ch,
                     static_cast<bladerf_sample_rate>(cfg.sample_rate_hz), &actual_sr),
                 "bladerf_set_sample_rate (TX)");
    check_status(bladerf_set_sample_rate(h.dev, h.rx_ch,
                     static_cast<bladerf_sample_rate>(cfg.sample_rate_hz), &actual_sr),
                 "bladerf_set_sample_rate (RX)");

    bladerf_bandwidth actual_bw = 0;
    check_status(bladerf_set_bandwidth(h.dev, h.tx_ch,
                     static_cast<bladerf_bandwidth>(cfg.bandwidth_hz), &actual_bw),
                 "bladerf_set_bandwidth (TX)");
    check_status(bladerf_set_bandwidth(h.dev, h.rx_ch,
                     static_cast<bladerf_bandwidth>(cfg.bandwidth_hz), &actual_bw),
                 "bladerf_set_bandwidth (RX)");

    // Ganancia manual: sin AGC moviendo la escala mientras el demodulador OFDM está sincronizado.
    check_status(bladerf_set_gain_mode(h.dev, h.rx_ch, BLADERF_GAIN_MGC),
                 "bladerf_set_gain_mode (RX manual)");
    check_status(bladerf_set_gain(h.dev, h.tx_ch, static_cast<int>(cfg.tx_gain_db)),
                 "bladerf_set_gain (TX)");
    check_status(bladerf_set_gain(h.dev, h.rx_ch, static_cast<int>(cfg.rx_gain_db)),
                 "bladerf_set_gain (RX)");

    // Formato con metadatos (_META) para marcar cada trama como ráfaga; libbladeRF
    // exige el mismo formato en RX y TX.
    check_status(bladerf_sync_config(h.dev, BLADERF_TX_X1, BLADERF_FORMAT_SC16_Q11_META,
                     kTxNumBuffers, kTxBufferSize, kTxNumTransfers, kStreamTimeoutMs),
                 "bladerf_sync_config (TX)");
    check_status(bladerf_sync_config(h.dev, BLADERF_RX_X1, BLADERF_FORMAT_SC16_Q11_META,
                     kRxNumBuffers, kRxBufferSize, kRxNumTransfers, kStreamTimeoutMs),
                 "bladerf_sync_config (RX)");

    // Lo que de verdad aplicó la placa (redondeos de ganancia por tabla del AD9361).
    bladerf_gain g_tx = 0, g_rx = 0;
    if (bladerf_get_gain(h.dev, h.tx_ch, &g_tx) == 0 && bladerf_get_gain(h.dev, h.rx_ch, &g_rx) == 0) {
        std::cout << "[rf_modem] Ganancia aplicada: TX=" << g_tx << " dB, RX=" << g_rx << " dB" << std::endl;
    }

    check_status(bladerf_enable_module(h.dev, h.tx_ch, true), "bladerf_enable_module (TX)");
    check_status(bladerf_enable_module(h.dev, h.rx_ch, true), "bladerf_enable_module (RX)");

    std::cout << "[rf_modem] bladeRF lista: tx_freq=" << cfg.tx_freq_hz
              << " Hz, rx_freq=" << cfg.rx_freq_hz
              << " Hz, sample_rate=" << actual_sr
              << " Hz, bandwidth=" << actual_bw
              << " Hz, canal=" << cfg.bladerf_channel << std::endl;

    return h;
}

// ----------------------------------------------------------------------
// Estado compartido del enlace (solo relevante en half-duplex)
// ----------------------------------------------------------------------
struct LinkState {
    bool half_duplex = false;
    double cs_threshold = 0.05;
    std::atomic<bool> tx_active{false};
    std::atomic<int64_t> last_busy_ns{0};   // última vez que se vio energía ajena
    // Diagnóstico de niveles (valor x10000 guardado como entero)
    std::atomic<uint32_t> rx_peak_q{0};
    std::atomic<uint32_t> rx_rms_q{0};
    std::atomic<uint32_t> tx_peak_q{0};
    std::atomic<uint64_t> tx_clipped_samples{0};
    std::atomic<int64_t> mute_until_ns{0};  // RX silenciado hasta este instante (cola de nuestra TX)
    // Latencia máxima entre que bladerf_sync_tx() devuelve y la última muestra
    // sale por la antena: lo que puede quedar en buffers en vuelo.
    int64_t tx_pipeline_ns = 0;
    double sample_rate_hz = 2.0e6;
};

// Cola acotada de bloques de muestras entre el hilo de lectura y el de DSP.
struct SampleBlockQueue {
    using Block = std::vector<std::complex<float>>;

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
// Contexto del callback de ofdmflexframesync
// ----------------------------------------------------------------------
struct RxCallbackContext {
    int tun_fd = -1;
    unsigned int own_node_id = 0;
    unsigned int mtu = 1400;
    double sample_rate_hz = 2.0e6;
    std::atomic<uint64_t> frames_valid{0};
    std::atomic<uint64_t> frames_invalid{0};       // CRC de payload falló
    std::atomic<uint64_t> frames_header_bad{0};    // cabecera inválida (CRC) o de otro sistema
    std::atomic<uint64_t> frames_self{0};          // tramas propias (eco), descartadas
    std::atomic<uint64_t> frames_not_ip{0};        // payload que no es IPv4/IPv6 o mayor que la MTU
    std::atomic<uint64_t> tun_write_errors{0};
    std::atomic<uint64_t> bytes_delivered{0};
    // Calidad de señal acumulada (x1000) desde el último reporte.
    std::atomic<int64_t> evm_sum_mdb{0};
    std::atomic<int64_t> rssi_sum_mdb{0};
    std::atomic<int64_t> cfo_sum_hz{0};
    std::atomic<uint64_t> quality_count{0};
};

int on_frame_received(unsigned char* header,
                       int header_valid,
                       unsigned char* payload,
                       unsigned int payload_len,
                       int payload_valid,
                       framesyncstats_s stats,
                       void* userdata) {
    auto* ctx = static_cast<RxCallbackContext*>(userdata);

    if (!header_valid || header == nullptr ||
        header[0] != kHdrMagic0 || header[1] != kHdrMagic1 ||
        header[2] != kHdrMagic2 || header[3] != kHdrVersion) {
        ctx->frames_header_bad.fetch_add(1);
        return 0;
    }
    if (header[4] == static_cast<unsigned char>(ctx->own_node_id)) {
        // Nuestra propia trama (half-duplex: la cola de la ráfaga sigue en el
        // aire cuando se des-silencia el RX). Reinyectarla al TUN propio solo
        // genera paquetes "martian" y engaña al carrier sense.
        ctx->frames_self.fetch_add(1);
        return 0;
    }

    // Calidad de la señal de tramas ajenas con cabecera válida.
    ctx->evm_sum_mdb.fetch_add(static_cast<int64_t>(stats.evm * 1000.0f));
    ctx->rssi_sum_mdb.fetch_add(static_cast<int64_t>(stats.rssi * 1000.0f));
    ctx->cfo_sum_hz.fetch_add(static_cast<int64_t>(stats.cfo * ctx->sample_rate_hz));
    ctx->quality_count.fetch_add(1);

    if (!payload_valid || payload == nullptr || payload_len == 0) {
        ctx->frames_invalid.fetch_add(1);
        return 0;
    }
    const unsigned int ip_version = payload[0] >> 4;
    if (payload_len > ctx->mtu || (ip_version != 4 && ip_version != 6)) {
        ctx->frames_not_ip.fetch_add(1);
        return 0;
    }
    ssize_t w = write(ctx->tun_fd, payload, payload_len);
    if (w > 0) {
        ctx->frames_valid.fetch_add(1);
        ctx->bytes_delivered.fetch_add(static_cast<uint64_t>(w));
    } else {
        ctx->tun_write_errors.fetch_add(1);
    }
    return 0;
}

// Half-duplex: espera a que el canal esté libre (sin energía ajena en los
// últimos 2 ms), con tope de 100 ms, y añade un backoff aleatorio de 0-4 ms.
void wait_for_clear_channel(LinkState& link) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    const int64_t deadline = now_ns() + 100'000'000LL;
    while (!g_stop.load() && now_ns() < deadline) {
        if (now_ns() - link.last_busy_ns.load() >= 2'000'000LL) break;
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    std::this_thread::sleep_for(std::chrono::microseconds(rng() % 4000));
}

// ----------------------------------------------------------------------
// Hilo de transmisión: tun -> ofdmflexframegen -> bladerf_sync_tx
// ----------------------------------------------------------------------
void tx_thread_main(bladerf* dev, int tun_fd,
                     ofdmflexframegen fg, unsigned int symbol_len, float tx_scale,
                     unsigned int node_id,
                     LinkState& link,
                     std::atomic<uint64_t>& frames_sent,
                     std::atomic<uint64_t>& bytes_sent,
                     std::atomic<uint64_t>& tx_errors) {
    std::vector<std::complex<float>> symbol_buf(symbol_len);
    std::vector<int16_t> iq_buf; // trama completa, intercalada I/Q
    std::vector<uint8_t> pkt_buf(4096);
    // ofdmflexframegen ya añade CRC32 y longitud; la cabecera de usuario lleva
    // la firma del sistema y el id de nodo (ver kHdrMagic*).
    unsigned char header[8] = {kHdrMagic0, kHdrMagic1, kHdrMagic2, kHdrVersion,
                               static_cast<unsigned char>(node_id), 0, 0, 0};

    while (!g_stop.load()) {
        pollfd pfd{};
        pfd.fd = tun_fd;
        pfd.events = POLLIN;
        int pret = poll(&pfd, 1, 50);
        if (pret <= 0) continue;

        ssize_t n = read(tun_fd, pkt_buf.data(), pkt_buf.size());
        if (n <= 0) continue;

        ofdmflexframegen_assemble(fg, header, pkt_buf.data(), static_cast<unsigned int>(n));

        iq_buf.clear();
        int frame_complete = 0;
        while (!frame_complete && !g_stop.load()) {
            frame_complete = ofdmflexframegen_write(fg, reinterpret_cast<liquid_float_complex*>(symbol_buf.data()), symbol_len);

            for (unsigned int i = 0; i < symbol_len; ++i) {
                const float re_raw = symbol_buf[i].real() * tx_scale;
                const float im_raw = symbol_buf[i].imag() * tx_scale;
                const float pk = std::max(std::fabs(re_raw), std::fabs(im_raw));
                atomic_max(link.tx_peak_q, static_cast<uint32_t>(std::min(pk, 4.0f) * 10000.0f));
                if (pk > 1.0f) link.tx_clipped_samples.fetch_add(1);
                float re = std::clamp(re_raw, -1.0f, 1.0f);
                float im = std::clamp(im_raw, -1.0f, 1.0f);
                // SC16Q11: enteros con signo escalados a 2048; margen (2047).
                iq_buf.push_back(static_cast<int16_t>(re * 2047.0f));
                iq_buf.push_back(static_cast<int16_t>(im * 2047.0f));
            }
        }
        if (g_stop.load()) break;

        {   // Cola de ceros: deja bajar el DAC y deja la ráfaga en múltiplo de 1024 muestras.
            size_t n_samples = iq_buf.size() / 2 + 256;
            n_samples += (1024 - (n_samples % 1024)) % 1024;
            iq_buf.resize(n_samples * 2, 0);
        }

        if (link.half_duplex) {
            wait_for_clear_channel(link);
            link.tx_active.store(true);
        }

        // START + NOW + END: ráfaga completa, sale ya sin esperar a llenar un buffer.
        bladerf_metadata meta{};
        meta.flags = BLADERF_META_FLAG_TX_BURST_START |
                     BLADERF_META_FLAG_TX_NOW |
                     BLADERF_META_FLAG_TX_BURST_END;
        const unsigned int burst_samples = static_cast<unsigned int>(iq_buf.size() / 2);
        int status = bladerf_sync_tx(dev, iq_buf.data(), burst_samples, &meta, kStreamTimeoutMs);
        if (status != 0) {
            tx_errors.fetch_add(1);
            std::cerr << "[rf_modem] bladerf_sync_tx error: "
                      << bladerf_strerror(status) << std::endl;
        }

        if (link.half_duplex) {
            // bladerf_sync_tx() devuelve cuando las muestras se COPIARON a un
            // buffer, no cuando salieron al aire. Antes se silenciaba el RX solo
            // 5 ms, pero en vuelo podían quedar hasta 16x8192 muestras (65 ms
            // a 2 Msps) y el nodo decodificaba su propia trama. Ahora: duración
            // de la ráfaga + todo lo que puede estar en buffers + 2 ms de margen.
            const int64_t burst_ns = static_cast<int64_t>(1e9 * burst_samples / link.sample_rate_hz);
            link.mute_until_ns.store(now_ns() + burst_ns + link.tx_pipeline_ns + 2'000'000LL);
            link.tx_active.store(false);
        }

        if (status == 0) {
            frames_sent.fetch_add(1);
            bytes_sent.fetch_add(static_cast<uint64_t>(n));
        }
    }
}

// ----------------------------------------------------------------------
// Hilo de lectura RX: bladerf_sync_rx -> cola (NO hace DSP, para no atrasar la lectura)
// ----------------------------------------------------------------------
void rx_thread_main(bladerf* dev, SampleBlockQueue& queue, LinkState& link,
                     std::atomic<uint64_t>& overruns) {
    const unsigned int block_len = 4096;
    std::vector<int16_t> iq_buf(static_cast<size_t>(block_len) * 2);

    while (!g_stop.load()) {
        bladerf_metadata meta{};
        meta.flags = BLADERF_META_FLAG_RX_NOW;
        int status = bladerf_sync_rx(dev, iq_buf.data(), block_len, &meta, 3500);
        if (status != 0) {
            if (!g_stop.load()) {
                std::cerr << "[rf_modem] Fallo crítico de RX. La placa se desconectó (¿falta de energía?): "
                          << bladerf_strerror(status) << std::endl;
                g_stop.store(true);
            }
            break;
        }

        if (meta.status & BLADERF_META_STATUS_OVERRUN) {
            overruns.fetch_add(1);
        }

        // Ante un overrun la biblioteca puede devolver menos muestras.
        const unsigned int n = std::min(meta.actual_count, block_len);
        if (n == 0) continue;

        if (link.half_duplex) {
            const int64_t t = now_ns();
            if (link.tx_active.load() || t < link.mute_until_ns.load()) {
                continue; // transmitiendo (o recién terminado): se ignora el RX
            }
        }

        SampleBlockQueue::Block block(n);
        double acc = 0.0;
        float peak = 0.0f;
        for (unsigned int i = 0; i < n; ++i) {
            float re = iq_buf[2 * i]     / 2048.0f;
            float im = iq_buf[2 * i + 1] / 2048.0f;
            block[i] = std::complex<float>(re, im);
            acc += static_cast<double>(re) * re + static_cast<double>(im) * im;
            peak = std::max(peak, std::max(std::fabs(re), std::fabs(im)));
        }
        atomic_max(link.rx_peak_q, static_cast<uint32_t>(std::min(peak, 4.0f) * 10000.0f));
        atomic_max(link.rx_rms_q, static_cast<uint32_t>(std::min(std::sqrt(acc / n), 4.0) * 10000.0));

        if (link.half_duplex) {
            const double rms = std::sqrt(acc / n);
            if (rms > link.cs_threshold) {
                link.last_busy_ns.store(now_ns());
            }
        }

        queue.push(std::move(block));
    }
    queue.wake_all();
}

// ----------------------------------------------------------------------
// Hilo de DSP: cola -> ofdmflexframesync -> callback -> tun
// ----------------------------------------------------------------------
void dsp_thread_main(ofdmflexframesync fs, SampleBlockQueue& queue) {
    SampleBlockQueue::Block block;
    while (!g_stop.load()) {
        if (!queue.pop(block, 20)) continue;
        ofdmflexframesync_execute(fs, reinterpret_cast<liquid_float_complex*>(block.data()),
                                  static_cast<unsigned int>(block.size()));
    }
}

// ----------------------------------------------------------------------
// Estadísticas
// ----------------------------------------------------------------------
void stats_thread_main(RxCallbackContext& rx_ctx,
                        const std::atomic<uint64_t>& tx_frames,
                        const std::atomic<uint64_t>& tx_bytes,
                        const std::atomic<uint64_t>& tx_errors,
                        const SampleBlockQueue& queue,
                        const std::atomic<uint64_t>& overruns,
                        LinkState& link) {
    while (!g_stop.load()) {
        for (int i = 0; i < 50 && !g_stop.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (g_stop.load()) break;
        std::cout << "[rf_modem] TX: " << tx_frames.load() << " tramas, "
                  << tx_bytes.load() << " bytes, " << tx_errors.load() << " errores | RX: "
                  << rx_ctx.frames_valid.load() << " válidas, "
                  << rx_ctx.frames_invalid.load() << " CRC payload mal, "
                  << rx_ctx.frames_header_bad.load() << " cabecera mal/ajena, "
                  << rx_ctx.frames_self.load() << " propias, "
                  << rx_ctx.frames_not_ip.load() << " no-IP, "
                  << rx_ctx.bytes_delivered.load() << " bytes entregados | "
                  << "overruns bladeRF: " << overruns.load()
                  << ", bloques DSP descartados: " << queue.overflow_blocks.load()
                  << std::endl;

        const uint64_t nq = rx_ctx.quality_count.exchange(0);
        const double evm  = rx_ctx.evm_sum_mdb.exchange(0) / 1000.0;
        const double rssi = rx_ctx.rssi_sum_mdb.exchange(0) / 1000.0;
        const double cfo  = static_cast<double>(rx_ctx.cfo_sum_hz.exchange(0));
        if (nq > 0) {
            std::cout << "[rf_modem] Calidad (media de " << nq << " tramas): EVM="
                      << evm / nq << " dB, RSSI(rel. liquid)=" << rssi / nq
                      << " dB, CFO=" << cfo / nq << " Hz" << std::endl;
            if (evm / nq > -12.0) {
                std::cerr << "[rf_modem] AVISO: EVM > -12 dB: SNR insuficiente para QPSK+Hamming "
                          << "con margen. Sube --rxgain (si el pico RX < 0.5) o --txgain del otro nodo."
                          << std::endl;
            }
        }

        const double rx_pk = link.rx_peak_q.exchange(0) / 10000.0;
        const double rx_rms = link.rx_rms_q.exchange(0) / 10000.0;
        const double tx_pk = link.tx_peak_q.exchange(0) / 10000.0;
        std::cout << "[rf_modem] Niveles (ult. 5 s, escala 0..1): RX pico=" << rx_pk
                  << " RX rms(max bloque)=" << rx_rms
                  << " | TX pico tras escala=" << tx_pk
                  << ", muestras TX recortadas (acum.)=" << link.tx_clipped_samples.load()
                  << std::endl;
        if (rx_pk > 0.7) {
            // Con PAPR OFDM de ~10 dB, un pico > 0.7 deja el RMS a menos de
            // ~10 dB del fondo de escala: el ADC/LNA ya recorta picos.
            std::cerr << "[rf_modem] AVISO: RX cerca de saturación (pico>0.7). Baja --rxgain "
                      << "o la --txgain del otro nodo." << std::endl;
        }
        if (tx_pk > 1.0) {
            std::cerr << "[rf_modem] AVISO: la señal TX se recorta. Baja --txscale." << std::endl;
        }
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


    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);
    std::signal(SIGPIPE, SIG_IGN);

    LinkState link;
    link.half_duplex = (std::fabs(cfg.tx_freq_hz - cfg.rx_freq_hz) < 1.0);
    link.cs_threshold = cfg.cs_threshold;
    link.sample_rate_hz = cfg.sample_rate_hz;
    link.tx_pipeline_ns = static_cast<int64_t>(
        1e9 * static_cast<double>(kTxNumBuffers) * kTxBufferSize / cfg.sample_rate_hz);

    if (link.half_duplex && !cfg.allow_half_duplex) {
        std::cerr << "[rf_modem] ERROR: TX y RX en la MISMA frecuencia (" << cfg.tx_freq_hz
                  << " Hz). Si los dos nodos usan la misma --freq, los ACKs de QUIC (B->A) "
                  << "colisionan con el video (A->B) y el RX decodifica la propia señal.\n"
                  << "  Usa FDD:  --txfreq 910e6 --rxfreq 920e6 (nodo A) / "
                  << "--txfreq 920e6 --rxfreq 910e6 (nodo B)\n"
                  << "  o fuerza half-duplex de mejor esfuerzo con --half-duplex." << std::endl;
        return 1;
    }
    if (!link.half_duplex && std::fabs(cfg.tx_freq_hz - cfg.rx_freq_hz) < 5.0e6) {
        std::cerr << "[rf_modem] AVISO: TX y RX separadas menos de 5 MHz: la fuga del TX propio "
                  << "(antenas a pocos cm en la misma placa) llega 20-30 dB por encima de la señal "
                  << "del otro nodo y puede desensibilizar el RX. Usa >= 10 MHz." << std::endl;
    }
    if (link.half_duplex) {
        std::cout << "[rf_modem] AVISO: half-duplex en " << cfg.tx_freq_hz << " Hz. Carrier sense + "
                  << "backoff; habrá colisiones si ambos nodos transmiten a la vez. RX silenciado "
                  << (link.tx_pipeline_ns / 1000000) << " ms + duración de ráfaga tras cada TX."
                  << std::endl;
    }
    {
        const double half_bw = cfg.bandwidth_hz / 2.0;
        if (!in_ism_band(cfg.tx_freq_hz - half_bw, cfg.tx_freq_hz + half_bw) ||
            !in_ism_band(cfg.rx_freq_hz - half_bw, cfg.rx_freq_hz + half_bw)) {
            std::cerr << "[rf_modem] AVISO: TX o RX (+/- " << half_bw / 1e6 << " MHz) queda fuera "
                      << "de las bandas ISM 902-928 MHz / 2400-2483.5 MHz." << std::endl;
        }
    }
    if (cfg.mtu < 1300) {
        std::cout << "[rf_modem] AVISO: --mtu " << cfg.mtu << " es menor que lo que necesitan "
                  << "los datagramas QUIC de 1200 B (~1260 B con cabeceras)." << std::endl;
    }

    // --- liquid-dsp: framer (TX) y sincronizador (RX) ---
    // Se validan ANTES de tocar el TUN y la bladeRF para fallar rápido.
    ofdmflexframegenprops_s fgprops;
    ofdmflexframegenprops_init_default(&fgprops);
    fgprops.check      = LIQUID_CRC_32;
    fgprops.fec0       = LIQUID_FEC_NONE;
    fgprops.fec1       = liquid_getopt_str2fec(cfg.fec_name.c_str());
    fgprops.mod_scheme = liquid_getopt_str2mod(cfg.mod_name.c_str());
    if (fgprops.fec1 == LIQUID_FEC_UNKNOWN || fgprops.mod_scheme == LIQUID_MODEM_UNKNOWN) {
        std::cerr << "--mod/--fec desconocido (" << cfg.mod_name << " / " << cfg.fec_name << ")" << std::endl;
        return 1;
    }

    ofdmflexframegen fg = ofdmflexframegen_create(
        cfg.ofdm_M, cfg.ofdm_cp_len, cfg.ofdm_taper_len, nullptr, &fgprops);
    if (fg == nullptr) {
        std::cerr << "ofdmflexframegen_create falló" << std::endl;
        return 1;
    }
    const unsigned int symbol_len = cfg.ofdm_M + cfg.ofdm_cp_len;

    int tun_fd = -1;
    try {
        tun_fd = open_tun(cfg.tun_name);
        configure_tun(cfg.tun_name, cfg.tun_cidr, cfg.mtu);
        std::cout << "[rf_modem] Interfaz " << cfg.tun_name
                  << " lista con " << cfg.tun_cidr << " (mtu " << cfg.mtu
                  << ", node_id " << cfg.node_id << ")" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "Error configurando TUN: " << e.what() << std::endl;
        if (tun_fd >= 0) ::close(tun_fd);
        ofdmflexframegen_destroy(fg);
        return 1;
    }

    RxCallbackContext rx_ctx;
    rx_ctx.tun_fd = tun_fd;
    rx_ctx.own_node_id = cfg.node_id;
    rx_ctx.mtu = cfg.mtu;
    rx_ctx.sample_rate_hz = cfg.sample_rate_hz;
    ofdmflexframesync fs = ofdmflexframesync_create(
        cfg.ofdm_M, cfg.ofdm_cp_len, cfg.ofdm_taper_len, nullptr,
        on_frame_received, &rx_ctx);
    if (fs == nullptr) {
        std::cerr << "ofdmflexframesync_create falló" << std::endl;
        ofdmflexframegen_destroy(fg);
        ::close(tun_fd);
        return 1;
    }

    // La bladeRF se abre al final: su destructor (bladerf_close) corre antes
    // que la destrucción de los objetos liquid y el cierre del TUN.
    BladerfHandle bf;
    try {
        bf = open_bladerf(cfg);
    } catch (const std::exception& e) {
        std::cerr << "Error configurando bladeRF: " << e.what() << std::endl;
        ofdmflexframegen_destroy(fg);
        ofdmflexframesync_destroy(fs);
        ::close(tun_fd);
        return 1;
    }

    std::atomic<uint64_t> tx_frames{0};
    std::atomic<uint64_t> tx_bytes{0};
    std::atomic<uint64_t> tx_errors{0};
    std::atomic<uint64_t> rx_overruns{0};

    // 64 bloques de 4096 muestras ~ 0.13 s de margen a 2 Msps antes de descartar.
    SampleBlockQueue sample_queue(64);

    std::thread tx_thread(tx_thread_main, bf.dev, tun_fd, fg,
                           symbol_len, static_cast<float>(cfg.tx_scale), cfg.node_id,
                           std::ref(link), std::ref(tx_frames), std::ref(tx_bytes),
                           std::ref(tx_errors));
    std::thread rx_thread(rx_thread_main, bf.dev, std::ref(sample_queue),
                           std::ref(link), std::ref(rx_overruns));
    std::thread dsp_thread(dsp_thread_main, fs, std::ref(sample_queue));
    std::thread stats_thread(stats_thread_main, std::ref(rx_ctx),
                              std::cref(tx_frames), std::cref(tx_bytes), std::cref(tx_errors),
                              std::cref(sample_queue), std::cref(rx_overruns),
                              std::ref(link));

    std::cout << "[rf_modem] Corriendo (mod=" << cfg.mod_name << ", fec=" << cfg.fec_name
              << "). Ctrl+C para detener." << std::endl;

    tx_thread.join();
    rx_thread.join();
    sample_queue.wake_all();
    dsp_thread.join();
    stats_thread.join();

    // Orden: primero se apaga la radio (ya no hay hilos que la usen), luego DSP y TUN.
    bf = BladerfHandle();
    ofdmflexframegen_destroy(fg);
    ofdmflexframesync_destroy(fs);
    ::close(tun_fd);

    std::cout << "[rf_modem] Detenido limpiamente." << std::endl;
    return 0;
}
