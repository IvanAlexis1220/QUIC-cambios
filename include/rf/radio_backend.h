#pragma once
// Backends de radio para rf_modem. Todos intercambian muestras SC16Q11
// intercaladas (I,Q,I,Q...), igual que libbladeRF:
//   - BladeRfBackend: la bladeRF real (sync API con metadatos/ráfagas).
//   - SimBackend: canal simulado entre dos procesos por un socket Unix
//     (AWGN, CFO, pérdida de bloques). Sirve para probar el módem completo
//     (TUN + DSP + QUIC) sin hardware.
// Además UnixDgramLink sirve como "módem nulo": paquetes IP crudos por un
// socket Unix, sin DSP (aísla TUN/rutas/QUIC del PHY).

#include <atomic>
#include <complex>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

struct bladerf;

namespace rf {

class RadioBackend {
public:
    virtual ~RadioBackend() = default;
    // Transmite una ráfaga completa. Devuelve false si hubo error.
    virtual bool tx_burst(const int16_t* iq, unsigned int n_samples) = 0;
    // Lee hasta max_samples. Devuelve las muestras leídas (>=0) o -1 si el
    // backend falló de forma irrecuperable. overrun=true si se perdieron muestras.
    virtual int rx_block(int16_t* iq, unsigned int max_samples, bool& overrun) = 0;
    // Latencia máxima entre que tx_burst() vuelve y la última muestra sale al aire.
    virtual int64_t tx_pipeline_ns() const = 0;
    virtual std::string describe() const = 0;
};

// ---------------------------------------------------------------------------
struct BladeRfConfig {
    std::string device;          // "" = primera; "*:serial=XXXX"
    double tx_freq_hz = 910e6;
    double rx_freq_hz = 920e6;
    double sample_rate_hz = 2e6;
    double bandwidth_hz = 2e6;
    double tx_gain_db = 25.0;
    double rx_gain_db = 30.0;
    // Cómo se programan las ráfagas TX:
    //   "timed": timestamp explícito (ahora + margen). Por defecto.
    //   "now":   BLADERF_META_FLAG_TX_NOW. Con FW 2.4.0 / FPGA 0.15.3 corrompe la
    //            ráfaga más allá del primer mensaje (EVM ~ -6 dB): solo diagnóstico.
    std::string tx_mode = "timed";
    double tx_lead_s = 0.004;   // margen entre "ahora" y el inicio de la ráfaga
};

class BladeRfBackend : public RadioBackend {
public:
    explicit BladeRfBackend(const BladeRfConfig& cfg);   // lanza std::runtime_error
    ~BladeRfBackend() override;
    bool tx_burst(const int16_t* iq, unsigned int n_samples) override;
    int rx_block(int16_t* iq, unsigned int max_samples, bool& overrun) override;
    int64_t tx_pipeline_ns() const override { return pipeline_ns_; }
    std::string describe() const override { return desc_; }
    uint64_t late_bursts() const { return late_bursts_; }
    double tx_lead_ms(double fs) const { return 1e3 * static_cast<double>(lead_samples_) / fs; }

private:
    ::bladerf* dev_ = nullptr;
    int64_t pipeline_ns_ = 0;
    bool timed_ = true;
    uint64_t lead_samples_ = 8000;
    uint64_t max_lead_samples_ = 40000;
    uint64_t next_free_ts_ = 0;   // primer timestamp libre tras la última ráfaga
    uint64_t late_bursts_ = 0;    // reintentos por BLADERF_ERR_TIME_PAST
    std::string desc_;
};

// ---------------------------------------------------------------------------
// Socket Unix de datagramas: bind a rx_path, envía a tx_path.
class UnixDgramLink {
public:
    UnixDgramLink(const std::string& rx_path, const std::string& tx_path);
    ~UnixDgramLink();
    // Envía un datagrama; false si el otro extremo no existe o hubo error.
    bool send(const void* data, size_t len);
    // Espera hasta timeout_ms; devuelve bytes recibidos, 0 si timeout, -1 error.
    ssize_t recv(void* buf, size_t cap, int timeout_ms);
    int fd() const { return fd_; }

private:
    int fd_ = -1;
    std::string rx_path_, tx_path_;
};

struct SimConfig {
    std::string rx_path;         // socket propio
    std::string tx_path;         // socket del otro nodo
    double sample_rate_hz = 2e6;
    // SNR respecto a la potencia nominal de una señal con tx_scale=0.25.
    double snr_db = 30.0;
    double cfo_hz = 0.0;         // desplazamiento de frecuencia aplicado a lo recibido
    double block_drop_prob = 0.0; // prob. de perder un bloque RX (emula overruns)
    unsigned int seed = 1;
};

class SimBackend : public RadioBackend {
public:
    explicit SimBackend(const SimConfig& cfg);
    bool tx_burst(const int16_t* iq, unsigned int n_samples) override;
    int rx_block(int16_t* iq, unsigned int max_samples, bool& overrun) override;
    int64_t tx_pipeline_ns() const override { return 0; }
    std::string describe() const override;

private:
    void pump_socket();   // mueve las ráfagas recibidas a air_

    SimConfig cfg_;
    UnixDgramLink link_;
    std::deque<std::complex<float>> air_;   // muestras pendientes de "llegar"
    std::vector<int16_t> rx_buf_;           // reensamblado de una ráfaga
    uint32_t rx_burst_id_ = 0;
    uint32_t tx_burst_id_ = 0;
    std::mt19937 rng_;
    std::normal_distribution<float> nd_{0.0f, 1.0f};
    float noise_sigma_;
    double phase_ = 0.0;
    int64_t t0_ns_ = -1;
    uint64_t rx_samples_total_ = 0;
};

} // namespace rf
