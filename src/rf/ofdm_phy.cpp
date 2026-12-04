#include "rf/ofdm_phy.h"

#include <liquid/liquid.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace rf {

namespace {

inline void atomic_max(std::atomic<uint32_t>& a, uint32_t v) {
    uint32_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v)) {}
}

ofdmflexframegenprops_s make_props(const PhyParams& p) {
    ofdmflexframegenprops_s props;
    ofdmflexframegenprops_init_default(&props);
    props.check      = LIQUID_CRC_32;
    props.fec0       = LIQUID_FEC_NONE;
    props.fec1       = liquid_getopt_str2fec(p.fec.c_str());
    props.mod_scheme = liquid_getopt_str2mod(p.mod.c_str());
    return props;
}

int liquid_callback(unsigned char* header, int header_valid,
                    unsigned char* payload, unsigned int payload_len,
                    int payload_valid, framesyncstats_s stats, void* userdata) {
    auto* rx = static_cast<OfdmRx*>(userdata);
    rx->on_frame(header, header_valid, payload, payload_len, payload_valid,
                 stats.evm, stats.rssi, stats.cfo);
    return 0;
}

// Cola de ceros tras la trama: deja bajar el DAC antes del BURST_END.
constexpr size_t kTailZeros = 256;
constexpr size_t kBurstAlign = 1024;

} // namespace

std::string validate_params(const PhyParams& p) {
    const fec_scheme fs = liquid_getopt_str2fec(p.fec.c_str());
    if (fs == LIQUID_FEC_UNKNOWN) {
        return "FEC desconocido: " + p.fec;
    }
    // Los códigos convolucionales y Reed-Solomon necesitan libfec; si liquid se
    // compiló sin ella, fec_create() devuelve NULL y ofdmflexframegen se cae
    // (segfault en fec_destroy). Mejor rechazarlo aquí con un mensaje claro.
    if (fs != LIQUID_FEC_NONE) {
        fec probe = fec_create(fs, nullptr);
        if (probe == nullptr) {
            return "FEC " + p.fec + " no disponible (liquid-dsp compilado sin libfec); "
                   "usa un código de bloque: h128, h84, g2412, secded7264...";
        }
        fec_destroy(probe);
    }
    if (liquid_getopt_str2mod(p.mod.c_str()) == LIQUID_MODEM_UNKNOWN) {
        return "modulación desconocida: " + p.mod;
    }
    if (p.tx_scale <= 0.0f || p.tx_scale > 1.0f) {
        return "tx_scale debe estar en (0, 1]";
    }
    return "";
}

// ---------------------------------------------------------------------------
// OfdmTx
// ---------------------------------------------------------------------------
OfdmTx::OfdmTx(const PhyParams& p)
    : symbol_len_(p.M + p.cp_len), tx_scale_(p.tx_scale),
      header_{kHdrMagic0, kHdrMagic1, kHdrMagic2, kHdrVersion,
              static_cast<unsigned char>(p.node_id & 0xFFu), 0, 0, 0},
      sym_(p.M + p.cp_len) {
    const std::string err = validate_params(p);
    if (!err.empty()) throw std::invalid_argument(err);
    ofdmflexframegenprops_s props = make_props(p);
    fg_ = ofdmflexframegen_create(p.M, p.cp_len, p.taper_len, nullptr, &props);
    if (fg_ == nullptr) throw std::runtime_error("ofdmflexframegen_create falló");
    ofdmflexframegen_set_header_len(static_cast<ofdmflexframegen>(fg_), kHdrLen);
}

OfdmTx::~OfdmTx() {
    if (fg_ != nullptr) ofdmflexframegen_destroy(static_cast<ofdmflexframegen>(fg_));
}

void OfdmTx::build_burst_cf(const uint8_t* payload, size_t len,
                            std::vector<std::complex<float>>& out) {
    auto fg = static_cast<ofdmflexframegen>(fg_);
    out.clear();
    ofdmflexframegen_assemble(fg, header_, payload, static_cast<unsigned int>(len));
    int complete = 0;
    while (!complete) {
        complete = ofdmflexframegen_write(fg, reinterpret_cast<liquid_float_complex*>(sym_.data()),
                                          symbol_len_);
        for (const auto& s : sym_) out.push_back(s * tx_scale_);
    }
    size_t n = out.size() + kTailZeros;
    n += (kBurstAlign - (n % kBurstAlign)) % kBurstAlign;
    out.resize(n, std::complex<float>(0.0f, 0.0f));
}

unsigned int OfdmTx::build_burst_sc16(const uint8_t* payload, size_t len,
                                      std::vector<int16_t>& iq) {
    std::vector<std::complex<float>> cf;
    build_burst_cf(payload, len, cf);
    iq.resize(cf.size() * 2);
    float peak = 0.0f;
    uint64_t clipped = 0;
    for (size_t i = 0; i < cf.size(); ++i) {
        const float re_raw = cf[i].real();
        const float im_raw = cf[i].imag();
        const float pk = std::max(std::fabs(re_raw), std::fabs(im_raw));
        peak = std::max(peak, pk);
        if (pk > 1.0f) ++clipped;
        // SC16Q11: enteros con signo escalados a 2048; margen (2047).
        iq[2 * i]     = static_cast<int16_t>(std::clamp(re_raw, -1.0f, 1.0f) * 2047.0f);
        iq[2 * i + 1] = static_cast<int16_t>(std::clamp(im_raw, -1.0f, 1.0f) * 2047.0f);
    }
    atomic_max(peak_q, static_cast<uint32_t>(std::min(peak, 4.0f) * 10000.0f));
    if (clipped) clipped_samples.fetch_add(clipped);
    return static_cast<unsigned int>(cf.size());
}

// ---------------------------------------------------------------------------
// OfdmRx
// ---------------------------------------------------------------------------
OfdmRx::OfdmRx(const PhyParams& p, Handler on_frame)
    : own_node_(p.node_id & 0xFFu), handler_(std::move(on_frame)) {
    fs_ = ofdmflexframesync_create(p.M, p.cp_len, p.taper_len, nullptr,
                                   liquid_callback, this);
    if (fs_ == nullptr) throw std::runtime_error("ofdmflexframesync_create falló");
    ofdmflexframesync_set_header_len(static_cast<ofdmflexframesync>(fs_), kHdrLen);
}

OfdmRx::~OfdmRx() {
    if (fs_ != nullptr) ofdmflexframesync_destroy(static_cast<ofdmflexframesync>(fs_));
}

void OfdmRx::execute(std::complex<float>* samples, unsigned int n) {
    ofdmflexframesync_execute(static_cast<ofdmflexframesync>(fs_),
                              reinterpret_cast<liquid_float_complex*>(samples), n);
}

void OfdmRx::execute_sc16(const int16_t* iq, unsigned int n) {
    conv_.resize(n);
    for (unsigned int i = 0; i < n; ++i) {
        conv_[i] = std::complex<float>(iq[2 * i] / 2048.0f, iq[2 * i + 1] / 2048.0f);
    }
    execute(conv_.data(), n);
}

void OfdmRx::on_frame(const unsigned char* header, int header_valid,
                      const unsigned char* payload, unsigned int payload_len,
                      int payload_valid, float evm, float rssi, float cfo) {
    if (!header_valid || header == nullptr ||
        header[0] != kHdrMagic0 || header[1] != kHdrMagic1 ||
        header[2] != kHdrMagic2 || header[3] != kHdrVersion) {
        counters.header_bad.fetch_add(1);
        return;
    }
    if (header[4] == static_cast<unsigned char>(own_node_)) {
        // Trama propia (eco en half-duplex o fuga TX->RX): se descarta.
        counters.self_frames.fetch_add(1);
        return;
    }

    counters.evm_sum_mdb.fetch_add(static_cast<int64_t>(evm * 1000.0f));
    counters.rssi_sum_mdb.fetch_add(static_cast<int64_t>(rssi * 1000.0f));
    // OJO: ofdmflexframesync da el CFO en rad/muestra, no en f/Fs.
    counters.cfo_sum_urad.fetch_add(static_cast<int64_t>(cfo * 1e6f));
    counters.quality_count.fetch_add(1);

    if (!payload_valid || payload == nullptr || payload_len == 0) {
        counters.payload_crc_bad.fetch_add(1);
        return;
    }
    counters.frames_ok.fetch_add(1);
    if (handler_) {
        FrameQuality q;
        q.evm_db = evm;
        q.rssi_db = rssi;
        q.cfo_rad = cfo;
        q.src_node = header[4];
        handler_(payload, payload_len, q);
    }
}

unsigned int frame_samples(const PhyParams& p, size_t payload_len) {
    PhyParams q = p;
    OfdmTx tx(q);
    std::vector<uint8_t> dummy(payload_len, 0);
    std::vector<std::complex<float>> out;
    tx.build_burst_cf(dummy.data(), dummy.size(), out);
    return static_cast<unsigned int>(out.size());
}

} // namespace rf
