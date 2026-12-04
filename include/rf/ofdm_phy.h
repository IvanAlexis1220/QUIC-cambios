#pragma once
// Capa física OFDM (liquid-dsp ofdmflexframe), separada de rf_modem.cpp para
// poder probarla sin hardware: OfdmTx convierte un paquete en una ráfaga de
// muestras SC16Q11 y OfdmRx hace lo inverso a partir de un flujo de muestras.

#include <atomic>
#include <complex>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rf {

// Cabecera de usuario de 8 bytes de ofdmflexframe (protegida por CRC + Golay
// dentro de liquid): [0..2] = 'R','F','M'  [3] = versión  [4] = node_id
// [5..7] = reservado.
constexpr unsigned char kHdrMagic0 = 'R';
constexpr unsigned char kHdrMagic1 = 'F';
constexpr unsigned char kHdrMagic2 = 'M';
constexpr unsigned char kHdrVersion = 1;
constexpr unsigned int kHdrLen = 8;

struct PhyParams {
    unsigned int M = 64;          // subportadoras
    unsigned int cp_len = 16;     // prefijo cíclico
    unsigned int taper_len = 4;
    std::string mod = "qpsk";     // modulación del payload
    std::string fec = "h128";     // FEC externo del payload (fec1)
    float tx_scale = 0.25f;       // escala digital antes de SC16Q11
    unsigned int node_id = 0;     // id propio (cabecera); 0..255
};

// Valida mod/fec; devuelve "" si son válidos o el mensaje de error.
std::string validate_params(const PhyParams& p);

// Calidad de una trama recibida.
struct FrameQuality {
    float evm_db = 0.0f;
    float rssi_db = 0.0f;
    float cfo_rad = 0.0f;       // rad/muestra (ofdmflexframesync); Hz = cfo_rad*Fs/(2*pi)
    unsigned int src_node = 0;
};

// ---------------------------------------------------------------------------
// Transmisor
// ---------------------------------------------------------------------------
class OfdmTx {
public:
    explicit OfdmTx(const PhyParams& p);
    ~OfdmTx();
    OfdmTx(const OfdmTx&) = delete;
    OfdmTx& operator=(const OfdmTx&) = delete;

    // Genera la trama completa (preámbulo + cabecera + payload), escalada por
    // tx_scale, más una cola de ceros, y la rellena a múltiplo de 1024
    // muestras. Salida: muestras complejas (sin recortar).
    void build_burst_cf(const uint8_t* payload, size_t len,
                        std::vector<std::complex<float>>& out);

    // Igual, pero convertida a SC16Q11 intercalado (I,Q,I,Q...) con recorte a
    // +-1. Devuelve el número de muestras (iq.size()/2).
    unsigned int build_burst_sc16(const uint8_t* payload, size_t len,
                                  std::vector<int16_t>& iq);

    // Diagnóstico acumulado (lo lee el hilo de estadísticas).
    std::atomic<uint32_t> peak_q{0};          // pico por componente x10000 (se resetea con exchange)
    std::atomic<uint64_t> clipped_samples{0};

private:
    void* fg_ = nullptr;   // ofdmflexframegen (opaco para no exponer liquid.h)
    unsigned int symbol_len_;
    float tx_scale_;
    unsigned char header_[kHdrLen];
    std::vector<std::complex<float>> sym_;
};

// ---------------------------------------------------------------------------
// Receptor
// ---------------------------------------------------------------------------
struct RxCounters {
    std::atomic<uint64_t> frames_ok{0};          // payload válido de otro nodo
    std::atomic<uint64_t> payload_crc_bad{0};    // cabecera bien, payload con CRC mal
    std::atomic<uint64_t> header_bad{0};         // cabecera inválida o de otro sistema
    std::atomic<uint64_t> self_frames{0};        // tramas propias (eco)
    // Calidad acumulada desde el último reporte (x1000).
    std::atomic<int64_t> evm_sum_mdb{0};
    std::atomic<int64_t> rssi_sum_mdb{0};
    std::atomic<int64_t> cfo_sum_urad{0};       // cfo en rad/muestra x 1e6
    std::atomic<uint64_t> quality_count{0};
};

class OfdmRx {
public:
    // Se llama por cada trama de OTRO nodo con payload válido (CRC ok).
    using Handler = std::function<void(const uint8_t* payload, unsigned int len,
                                       const FrameQuality& q)>;

    OfdmRx(const PhyParams& p, Handler on_frame);
    ~OfdmRx();
    OfdmRx(const OfdmRx&) = delete;
    OfdmRx& operator=(const OfdmRx&) = delete;

    void execute(std::complex<float>* samples, unsigned int n);
    // Convierte SC16Q11 intercalado a complejo y ejecuta.
    void execute_sc16(const int16_t* iq, unsigned int n);

    RxCounters counters;

    // Uso interno: lo invoca el callback de liquid (ofdm_phy.cpp).
    void on_frame(const unsigned char* header, int header_valid,
                  const unsigned char* payload, unsigned int payload_len,
                  int payload_valid, float evm, float rssi, float cfo);

private:
    void* fs_ = nullptr;   // ofdmflexframesync
    unsigned int own_node_;
    Handler handler_;
    std::vector<std::complex<float>> conv_;
};

// Bits de datos útiles por símbolo OFDM y duración de una trama, para
// documentación/estimaciones (no se usa en el camino de datos).
unsigned int frame_samples(const PhyParams& p, size_t payload_len);

} // namespace rf
