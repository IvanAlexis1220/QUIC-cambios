#include "rf/radio_backend.h"

#include <libbladeRF.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace rf {

namespace {

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void check_status(int status, const char* what) {
    if (status != 0) {
        throw std::runtime_error(std::string(what) + " falló: " + bladerf_strerror(status));
    }
}

// Parámetros del stream síncrono de libbladeRF.
// TX: buffers PEQUEÑOS. Cada ráfaga (BURST_END) se rellena con ceros hasta
// completar el buffer en curso; con 2048 un ACK ocupa >= 1 ms de aire.
constexpr unsigned int kTxNumBuffers   = 32;
constexpr unsigned int kTxBufferSize   = 2048;   // múltiplo de 1024
constexpr unsigned int kTxNumTransfers = 16;     // < kTxNumBuffers
// RX: buffers grandes (menos interrupciones USB).
constexpr unsigned int kRxNumBuffers   = 16;
constexpr unsigned int kRxBufferSize   = 8192;
constexpr unsigned int kRxNumTransfers = 8;
constexpr unsigned int kStreamTimeoutMs = 3500;
// Muestras útiles por mensaje META de 1024 (cabecera de 16 B = 4 muestras x 2).
constexpr uint64_t kMetaSamplesPerMsg = 1016;

// Protocolo del canal simulado: cada ráfaga se trocea en datagramas.
struct SimChunkHeader {
    uint32_t magic;      // 'SIMB'
    uint32_t burst_id;
    uint32_t offset;     // en muestras
    uint32_t total;      // muestras de la ráfaga completa
};
constexpr uint32_t kSimMagic = 0x53494D42u;
constexpr unsigned int kSimChunkSamples = 8192;

sockaddr_un make_addr(const std::string& path) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof(a.sun_path)) {
        throw std::runtime_error("ruta de socket Unix demasiado larga: " + path);
    }
    std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
    return a;
}

} // namespace

// ---------------------------------------------------------------------------
// BladeRfBackend
// ---------------------------------------------------------------------------
BladeRfBackend::BladeRfBackend(const BladeRfConfig& cfg) {
    const bladerf_channel tx_ch = BLADERF_CHANNEL_TX(0);
    const bladerf_channel rx_ch = BLADERF_CHANNEL_RX(0);

    check_status(bladerf_open(&dev_, cfg.device.empty() ? nullptr : cfg.device.c_str()),
                 "bladerf_open");
    try {
        // LO de TX y de RX independientes => frecuencias distintas (FDD).
        check_status(bladerf_set_frequency(dev_, tx_ch, static_cast<bladerf_frequency>(cfg.tx_freq_hz)),
                     "bladerf_set_frequency (TX)");
        check_status(bladerf_set_frequency(dev_, rx_ch, static_cast<bladerf_frequency>(cfg.rx_freq_hz)),
                     "bladerf_set_frequency (RX)");

        bladerf_sample_rate actual_sr = 0;
        check_status(bladerf_set_sample_rate(dev_, tx_ch, static_cast<bladerf_sample_rate>(cfg.sample_rate_hz), &actual_sr),
                     "bladerf_set_sample_rate (TX)");
        check_status(bladerf_set_sample_rate(dev_, rx_ch, static_cast<bladerf_sample_rate>(cfg.sample_rate_hz), &actual_sr),
                     "bladerf_set_sample_rate (RX)");

        bladerf_bandwidth actual_bw = 0;
        check_status(bladerf_set_bandwidth(dev_, tx_ch, static_cast<bladerf_bandwidth>(cfg.bandwidth_hz), &actual_bw),
                     "bladerf_set_bandwidth (TX)");
        check_status(bladerf_set_bandwidth(dev_, rx_ch, static_cast<bladerf_bandwidth>(cfg.bandwidth_hz), &actual_bw),
                     "bladerf_set_bandwidth (RX)");

        // Ganancia manual: sin AGC moviendo la escala mientras el demodulador está sincronizado.
        check_status(bladerf_set_gain_mode(dev_, rx_ch, BLADERF_GAIN_MGC), "bladerf_set_gain_mode (RX manual)");
        check_status(bladerf_set_gain(dev_, tx_ch, static_cast<int>(cfg.tx_gain_db)), "bladerf_set_gain (TX)");
        check_status(bladerf_set_gain(dev_, rx_ch, static_cast<int>(cfg.rx_gain_db)), "bladerf_set_gain (RX)");

        // Formato con metadatos (_META) para marcar cada trama como ráfaga;
        // libbladeRF exige el mismo formato en RX y TX.
        check_status(bladerf_sync_config(dev_, BLADERF_TX_X1, BLADERF_FORMAT_SC16_Q11_META,
                                         kTxNumBuffers, kTxBufferSize, kTxNumTransfers, kStreamTimeoutMs),
                     "bladerf_sync_config (TX)");
        check_status(bladerf_sync_config(dev_, BLADERF_RX_X1, BLADERF_FORMAT_SC16_Q11_META,
                                         kRxNumBuffers, kRxBufferSize, kRxNumTransfers, kStreamTimeoutMs),
                     "bladerf_sync_config (RX)");

        check_status(bladerf_enable_module(dev_, tx_ch, true), "bladerf_enable_module (TX)");
        check_status(bladerf_enable_module(dev_, rx_ch, true), "bladerf_enable_module (RX)");

        bladerf_gain g_tx = 0, g_rx = 0;
        bladerf_get_gain(dev_, tx_ch, &g_tx);
        bladerf_get_gain(dev_, rx_ch, &g_rx);
        char serial[BLADERF_SERIAL_LENGTH] = {0};
        bladerf_get_serial(dev_, serial);

        std::ostringstream os;
        os << "bladeRF " << std::string(serial).substr(0, 8) << " tx=" << cfg.tx_freq_hz / 1e6
           << " MHz rx=" << cfg.rx_freq_hz / 1e6 << " MHz fs=" << actual_sr
           << " bw=" << actual_bw << " gain TX=" << g_tx << " RX=" << g_rx << " dB";
        pipeline_ns_ = static_cast<int64_t>(1e9 * static_cast<double>(kTxNumBuffers) * kTxBufferSize /
                                            cfg.sample_rate_hz);
        if (cfg.tx_mode != "timed" && cfg.tx_mode != "now") {
            throw std::runtime_error("tx_mode debe ser timed o now");
        }
        timed_ = (cfg.tx_mode == "timed");
        if (timed_) {
            // Cebado del stream TX: libbladeRF lo arranca en el PRIMER
            // bladerf_sync_tx(). Las primeras ráfagas reales llegaban al FPGA
            // después de su timestamp y se descartaban en silencio (pérdida
            // ~30 % en los primeros segundos). Una ráfaga de ceros lo arranca.
            std::vector<int16_t> zeros(2 * 4096, 0);
            bladerf_timestamp now = 0;
            if (bladerf_get_timestamp(dev_, BLADERF_TX, &now) == 0) {
                bladerf_metadata meta{};
                meta.timestamp = now + static_cast<uint64_t>(0.05 * cfg.sample_rate_hz);
                meta.flags = BLADERF_META_FLAG_TX_BURST_START | BLADERF_META_FLAG_TX_BURST_END;
                bladerf_sync_tx(dev_, zeros.data(), 4096, &meta, kStreamTimeoutMs);
                next_free_ts_ = meta.timestamp + 4096 + kMetaSamplesPerMsg;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        lead_samples_ = static_cast<uint64_t>(cfg.tx_lead_s * cfg.sample_rate_hz);
        max_lead_samples_ = static_cast<uint64_t>(0.020 * cfg.sample_rate_hz);   // tope 20 ms
        if (timed_) pipeline_ns_ += static_cast<int64_t>(cfg.tx_lead_s * 1e9);
        os << " txmode=" << cfg.tx_mode;
        desc_ = os.str();
    } catch (...) {
        bladerf_close(dev_);
        dev_ = nullptr;
        throw;
    }
}

BladeRfBackend::~BladeRfBackend() {
    if (dev_ != nullptr) {
        bladerf_enable_module(dev_, BLADERF_CHANNEL_TX(0), false);
        bladerf_enable_module(dev_, BLADERF_CHANNEL_RX(0), false);
        bladerf_close(dev_);
    }
}

bool BladeRfBackend::tx_burst(const int16_t* iq, unsigned int n_samples) {
    if (!timed_) {
        // START + NOW + END (solo diagnóstico; ver BladeRfConfig::tx_mode).
        bladerf_metadata meta{};
        meta.flags = BLADERF_META_FLAG_TX_BURST_START | BLADERF_META_FLAG_TX_NOW |
                     BLADERF_META_FLAG_TX_BURST_END;
        int status = bladerf_sync_tx(dev_, iq, n_samples, &meta, kStreamTimeoutMs);
        if (status != 0) {
            std::cerr << "[rf] bladerf_sync_tx error: " << bladerf_strerror(status) << std::endl;
            return false;
        }
        return true;
    }

    // Ráfaga programada en un timestamp explícito: ahora + margen, sin
    // solaparse con la anterior. Con TX_NOW el FPGA 0.15.3 / FW 2.4.0
    // desordena los mensajes de continuación de la ráfaga (verificado con
    // bladeRF-cli: formato plano OK, META+TX_NOW EVM ~ -6 dB).
    // Si el margen no alcanza (latencia USB, sobre todo al arrancar) libbladeRF
    // responde BLADERF_ERR_TIME_PAST: se duplica el margen y se reintenta.
    for (int attempt = 0; attempt < 3; ++attempt) {
        bladerf_timestamp now = 0;
        int st = bladerf_get_timestamp(dev_, BLADERF_TX, &now);
        if (st != 0) {
            std::cerr << "[rf] bladerf_get_timestamp: " << bladerf_strerror(st) << std::endl;
            return false;
        }
        bladerf_metadata meta{};
        meta.timestamp = std::max<uint64_t>(now + lead_samples_, next_free_ts_);
        meta.flags = BLADERF_META_FLAG_TX_BURST_START | BLADERF_META_FLAG_TX_BURST_END;
        int status = bladerf_sync_tx(dev_, iq, n_samples, &meta, kStreamTimeoutMs);
        if (status == 0) {
            // libbladeRF rellena la ráfaga hasta completar mensajes META (1016
            // muestras útiles cada uno en el formato "legacy", 2 por buffer de
            // 2048): su reloj interno termina DESPUÉS de ts + n. Si la siguiente
            // ráfaga se pide en ts + n exacto, la rechaza con TIME_PAST.
            const uint64_t per_buf = 2 * kMetaSamplesPerMsg;
            const uint64_t padded = (n_samples + per_buf - 1) / per_buf * per_buf;
            next_free_ts_ = meta.timestamp + padded + kMetaSamplesPerMsg;
            return true;
        }
        if (status != BLADERF_ERR_TIME_PAST) {
            std::cerr << "[rf] bladerf_sync_tx error: " << bladerf_strerror(status) << std::endl;
            return false;
        }
        // Margen insuficiente (latencia USB) o choque con la ráfaga anterior.
        lead_samples_ = std::min<uint64_t>(lead_samples_ * 2, max_lead_samples_);
        next_free_ts_ += kTxBufferSize;
        ++late_bursts_;
    }
    std::cerr << "[rf] bladerf_sync_tx: timestamp en el pasado tras 3 intentos (margen "
              << lead_samples_ << " muestras)" << std::endl;
    return false;
}

int BladeRfBackend::rx_block(int16_t* iq, unsigned int max_samples, bool& overrun) {
    bladerf_metadata meta{};
    meta.flags = BLADERF_META_FLAG_RX_NOW;
    int status = bladerf_sync_rx(dev_, iq, max_samples, &meta, kStreamTimeoutMs);
    if (status != 0) {
        std::cerr << "[rf] bladerf_sync_rx error: " << bladerf_strerror(status) << std::endl;
        return -1;
    }
    overrun = (meta.status & BLADERF_META_STATUS_OVERRUN) != 0;
    return static_cast<int>(std::min(meta.actual_count, max_samples));
}

// ---------------------------------------------------------------------------
// UnixDgramLink
// ---------------------------------------------------------------------------
UnixDgramLink::UnixDgramLink(const std::string& rx_path, const std::string& tx_path)
    : rx_path_(rx_path), tx_path_(tx_path) {
    fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) throw std::runtime_error("socket(AF_UNIX) falló");
    ::unlink(rx_path_.c_str());
    sockaddr_un a = make_addr(rx_path_);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
        ::close(fd_);
        throw std::runtime_error("bind(" + rx_path_ + ") falló: " + std::strerror(errno));
    }
}

UnixDgramLink::~UnixDgramLink() {
    if (fd_ >= 0) ::close(fd_);
    ::unlink(rx_path_.c_str());
}

bool UnixDgramLink::send(const void* data, size_t len) {
    sockaddr_un a = make_addr(tx_path_);
    for (;;) {
        ssize_t r = sendto(fd_, data, len, 0, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        if (r >= 0) return true;
        if (errno == EINTR) continue;
        return false;   // ENOENT/ECONNREFUSED: el otro nodo no está escuchando
    }
}

ssize_t UnixDgramLink::recv(void* buf, size_t cap, int timeout_ms) {
    pollfd p{fd_, POLLIN, 0};
    int pr = poll(&p, 1, timeout_ms);
    if (pr <= 0) return pr < 0 && errno != EINTR ? -1 : 0;
    ssize_t n = ::recv(fd_, buf, cap, 0);
    if (n < 0) return (errno == EINTR || errno == EAGAIN) ? 0 : -1;
    return n;
}

// ---------------------------------------------------------------------------
// SimBackend
// ---------------------------------------------------------------------------
SimBackend::SimBackend(const SimConfig& cfg)
    : cfg_(cfg), link_(cfg.rx_path, cfg.tx_path), rng_(cfg.seed) {
    // Potencia de referencia: señal OFDM de liquid (RMS complejo ~1) escalada por 0.25.
    const double p_ref = 0.25 * 0.25;
    noise_sigma_ = static_cast<float>(std::sqrt(p_ref / std::pow(10.0, cfg.snr_db / 10.0) / 2.0));
}

std::string SimBackend::describe() const {
    std::ostringstream os;
    os << "canal simulado " << cfg_.rx_path << " <- / -> " << cfg_.tx_path
       << " SNR=" << cfg_.snr_db << " dB CFO=" << cfg_.cfo_hz << " Hz drop=" << cfg_.block_drop_prob;
    return os.str();
}

bool SimBackend::tx_burst(const int16_t* iq, unsigned int n_samples) {
    std::vector<uint8_t> dgram;
    const uint32_t id = ++tx_burst_id_;
    for (unsigned int off = 0; off < n_samples; off += kSimChunkSamples) {
        const unsigned int cnt = std::min(kSimChunkSamples, n_samples - off);
        SimChunkHeader h{kSimMagic, id, off, n_samples};
        dgram.resize(sizeof(h) + cnt * 4);
        std::memcpy(dgram.data(), &h, sizeof(h));
        std::memcpy(dgram.data() + sizeof(h), iq + 2 * off, cnt * 4);
        if (!link_.send(dgram.data(), dgram.size())) break;   // nadie escucha: se pierde en el "aire"
    }
    // El aire tarda lo que dura la ráfaga: así el caudal es el de la radio real.
    std::this_thread::sleep_for(std::chrono::nanoseconds(
        static_cast<int64_t>(1e9 * n_samples / cfg_.sample_rate_hz)));
    return true;
}

void SimBackend::pump_socket() {
    std::vector<uint8_t> buf(sizeof(SimChunkHeader) + kSimChunkSamples * 4);
    for (;;) {
        ssize_t n = link_.recv(buf.data(), buf.size(), 0);
        if (n <= 0) return;
        if (static_cast<size_t>(n) < sizeof(SimChunkHeader)) continue;
        SimChunkHeader h;
        std::memcpy(&h, buf.data(), sizeof(h));
        if (h.magic != kSimMagic) continue;
        const unsigned int cnt = static_cast<unsigned int>((n - sizeof(h)) / 4);
        if (h.offset == 0) {
            rx_burst_id_ = h.burst_id;
            rx_buf_.clear();
        } else if (h.burst_id != rx_burst_id_ || h.offset * 2 != rx_buf_.size()) {
            rx_buf_.clear();   // trozo fuera de orden: se descarta la ráfaga
            continue;
        }
        const int16_t* s = reinterpret_cast<const int16_t*>(buf.data() + sizeof(h));
        rx_buf_.insert(rx_buf_.end(), s, s + 2 * cnt);
        if (rx_buf_.size() == static_cast<size_t>(h.total) * 2) {
            // Ráfaga completa: llega al "aire" con un hueco aleatorio si el canal estaba libre.
            if (air_.empty()) {
                const unsigned gap = rng_() % 512;
                air_.insert(air_.end(), gap, std::complex<float>(0.0f, 0.0f));
            }
            const double dphi = 2.0 * M_PI * cfg_.cfo_hz / cfg_.sample_rate_hz;
            for (size_t i = 0; i < h.total; ++i) {
                std::complex<float> x(rx_buf_[2 * i] / 2048.0f, rx_buf_[2 * i + 1] / 2048.0f);
                air_.push_back(x * std::polar(1.0f, static_cast<float>(phase_)));
                phase_ = std::fmod(phase_ + dphi, 2.0 * M_PI);
            }
            rx_buf_.clear();
        }
    }
}

int SimBackend::rx_block(int16_t* iq, unsigned int max_samples, bool& overrun) {
    overrun = false;
    const int64_t now = now_ns();
    if (t0_ns_ < 0) t0_ns_ = now;
    // Ritmo de tiempo real: este bloque "termina" en t0 + muestras/fs.
    const int64_t due = t0_ns_ + static_cast<int64_t>(
        1e9 * static_cast<double>(rx_samples_total_ + max_samples) / cfg_.sample_rate_hz);
    while (now_ns() < due) {
        pump_socket();
        const int64_t left_ms = (due - now_ns()) / 1000000;
        if (left_ms <= 0) break;
        pollfd p{link_.fd(), POLLIN, 0};
        poll(&p, 1, static_cast<int>(std::min<int64_t>(left_ms, 5)));
    }
    pump_socket();
    rx_samples_total_ += max_samples;

    if (cfg_.block_drop_prob > 0.0 &&
        std::uniform_real_distribution<double>(0.0, 1.0)(rng_) < cfg_.block_drop_prob) {
        const size_t lost = std::min<size_t>(air_.size(), max_samples);
        air_.erase(air_.begin(), air_.begin() + static_cast<long>(lost));
        overrun = true;
        return 0;
    }

    for (unsigned int i = 0; i < max_samples; ++i) {
        std::complex<float> s(nd_(rng_) * noise_sigma_, nd_(rng_) * noise_sigma_);
        if (!air_.empty()) {
            s += air_.front();
            air_.pop_front();
        }
        iq[2 * i]     = static_cast<int16_t>(std::clamp(s.real(), -1.0f, 1.0f) * 2047.0f);
        iq[2 * i + 1] = static_cast<int16_t>(std::clamp(s.imag(), -1.0f, 1.0f) * 2047.0f);
    }
    return static_cast<int>(max_samples);
}

} // namespace rf
