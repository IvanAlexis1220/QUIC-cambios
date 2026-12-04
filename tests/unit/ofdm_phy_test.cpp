// PHY OFDM en lazo cerrado: OfdmTx -> canal software -> OfdmRx.
// El canal aplica ganancia, AWGN, CFO, ruido antes/entre tramas y entrega
// las muestras en bloques de tamaño aleatorio (como llegan de la bladeRF).
// SNR = potencia media de la trama / potencia del ruido en toda la banda Fs.
#include <gtest/gtest.h>
#include <liquid/liquid.h>

#include <cmath>
#include <complex>
#include <cstdio>
#include <random>
#include <vector>

#include "rf/bench_frames.h"
#include "rf/ofdm_phy.h"

namespace {

using cf = std::complex<float>;
constexpr double kFs = 2e6;

struct Channel {
    double snr_db = 30.0;
    double cfo_hz = 0.0;
    float gain = 0.5f;
    unsigned seed = 1;
};

class AirSim {
public:
    explicit AirSim(const Channel& c) : ch_(c), rng_(c.seed) {}

    // Añade una trama (con ruido delante) al "aire".
    void add_frame(const std::vector<cf>& burst, size_t frame_len) {
        double p = 0.0;
        for (size_t i = 0; i < frame_len; ++i) p += std::norm(burst[i]);
        p = p / static_cast<double>(frame_len) * ch_.gain * ch_.gain;
        sigma_ = static_cast<float>(std::sqrt(p / std::pow(10.0, ch_.snr_db / 10.0) / 2.0));
        add_noise(500 + rng_() % 3000);
        for (const cf& s : burst) push(s * ch_.gain);
    }
    void add_noise(size_t n) { for (size_t i = 0; i < n; ++i) push(cf(0, 0)); }

    // Entrega todo en bloques aleatorios.
    void deliver(rf::OfdmRx& rx) {
        size_t pos = 0;
        while (pos < air_.size()) {
            const size_t n = std::min<size_t>(1 + rng_() % 5000, air_.size() - pos);
            rx.execute(air_.data() + pos, static_cast<unsigned>(n));
            pos += n;
        }
        air_.clear();
    }

private:
    void push(cf s) {
        const float ph = static_cast<float>(phase_);
        phase_ += 2.0 * M_PI * ch_.cfo_hz / kFs;
        if (phase_ > M_PI) phase_ -= 2.0 * M_PI;
        air_.push_back(s * cf(std::cos(ph), std::sin(ph)) +
                       cf(sigma_ * nd_(rng_), sigma_ * nd_(rng_)));
    }
    Channel ch_;
    std::mt19937 rng_;
    std::normal_distribution<float> nd_{0.0f, 1.0f};
    float sigma_ = 1e-3f;
    double phase_ = 0.0;
    std::vector<cf> air_;
};

struct Result {
    unsigned ok = 0, corrupt = 0;
    double mean_cfo_hz = 0.0;
};

// Envía `count` tramas de banco de `size` B por el canal; cuenta las recibidas intactas.
Result run_link(size_t size, unsigned count, const Channel& ch, const std::string& fec = "h128",
                unsigned rx_node = 2, unsigned tx_node = 1) {
    rf::PhyParams tp; tp.node_id = tx_node; tp.fec = fec;
    rf::PhyParams rp; rp.node_id = rx_node; rp.fec = fec;
    rf::OfdmTx tx(tp);
    Result r;
    double cfo_sum = 0.0;
    unsigned cfo_n = 0;
    uint32_t expected_seq = 0;
    rf::OfdmRx rx(rp, [&](const uint8_t* p, unsigned len, const rf::FrameQuality& q) {
        uint32_t seq = 0, total = 0;
        if (rf::check_bench_payload(p, len, seq, total) && seq == expected_seq && total == count &&
            len == size) {
            ++r.ok;
        } else {
            ++r.corrupt;
        }
        cfo_sum += q.cfo_rad * kFs / (2.0 * M_PI);
        ++cfo_n;
    });
    const unsigned frame_len = rf::frame_samples(tp, size) - 256;  // sin la cola de ceros (aprox.)
    AirSim air(ch);
    std::vector<uint8_t> payload;
    std::vector<cf> burst;
    for (uint32_t seq = 0; seq < count; ++seq) {
        payload.resize(size);
        rf::fill_bench_payload(payload, seq, count);
        tx.build_burst_cf(payload.data(), payload.size(), burst);
        air.add_frame(burst, std::min<size_t>(frame_len, burst.size()));
        expected_seq = seq;
        air.add_noise(2000);
        air.deliver(rx);   // por trama: así expected_seq corresponde
    }
    r.mean_cfo_hz = cfo_n ? cfo_sum / cfo_n : 0.0;
    return r;
}

}  // namespace

// Tamaños críticos: ping chico, mediano, Initial de QUIC (1280 B IP) y el MTU completo.
class PhyLoopback : public ::testing::TestWithParam<size_t> {};

TEST_P(PhyLoopback, CleanChannelDeliversEveryFrame) {
    Channel ch; ch.snr_db = 30; ch.cfo_hz = 0;
    const Result r = run_link(GetParam(), 20, ch);
    EXPECT_EQ(r.ok, 20u);
    EXPECT_EQ(r.corrupt, 0u);
}

TEST_P(PhyLoopback, SurvivesCfoAndRandomBlocks) {
    Channel ch; ch.snr_db = 25; ch.cfo_hz = 3000; ch.gain = 0.1f; ch.seed = 7;
    const Result r = run_link(GetParam(), 20, ch);
    EXPECT_GE(r.ok, 19u);
    EXPECT_EQ(r.corrupt, 0u);
    // El CFO que reporta el RX (en Hz, tras convertir rad/muestra) ~ el aplicado.
    EXPECT_NEAR(r.mean_cfo_hz, 3000.0, 300.0);
}

INSTANTIATE_TEST_SUITE_P(Sizes, PhyLoopback, ::testing::Values(60, 600, 1280, 1372));

TEST(PhyParams, UnavailableFecIsRejectedNotCrashing) {
    rf::PhyParams p;
    p.fec = "no-existe";
    EXPECT_FALSE(rf::validate_params(p).empty());
    p.fec = "h128";
    EXPECT_TRUE(rf::validate_params(p).empty());
    p.fec = "v27";   // sin libfec: error claro; con libfec: válido. Nunca segfault.
    const std::string err = rf::validate_params(p);
    if (!err.empty()) {
        EXPECT_THROW(rf::OfdmTx tx(p), std::invalid_argument);
    }
}

TEST(PhyFilter, OwnFramesAreDropped) {
    rf::PhyParams p; p.node_id = 1;
    rf::OfdmTx tx(p);
    int delivered = 0;
    rf::OfdmRx rx(p, [&](const uint8_t*, unsigned, const rf::FrameQuality&) { ++delivered; });
    std::vector<uint8_t> payload(200, 0x5A);
    std::vector<cf> burst;
    AirSim air(Channel{});
    for (int i = 0; i < 5; ++i) {
        tx.build_burst_cf(payload.data(), payload.size(), burst);
        air.add_frame(burst, burst.size() - 512);
    }
    air.add_noise(2000);
    air.deliver(rx);
    EXPECT_EQ(delivered, 0);
    EXPECT_EQ(rx.counters.self_frames.load(), 5u);
}

TEST(PhyFilter, ForeignHeaderIsRejected) {
    // Otro sistema con el mismo PHY pero otra cabecera (p. ej. otro equipo en la banda).
    ofdmflexframegenprops_s props;
    ofdmflexframegenprops_init_default(&props);
    props.check = LIQUID_CRC_32;
    props.fec0 = LIQUID_FEC_NONE;
    props.fec1 = LIQUID_FEC_HAMMING128;
    props.mod_scheme = LIQUID_MODEM_QPSK;
    ofdmflexframegen fg = ofdmflexframegen_create(64, 16, 4, nullptr, &props);
    ofdmflexframegen_set_header_len(fg, rf::kHdrLen);
    unsigned char header[rf::kHdrLen] = {'X', 'Y', 'Z', 1, 9, 0, 0, 0};
    std::vector<unsigned char> payload(100, 0x33);
    ofdmflexframegen_assemble(fg, header, payload.data(), payload.size());
    std::vector<cf> burst, sym(80);
    int done = 0;
    while (!done) {
        done = ofdmflexframegen_write(fg, reinterpret_cast<liquid_float_complex*>(sym.data()), 80);
        for (auto s : sym) burst.push_back(s * 0.25f);
    }
    ofdmflexframegen_destroy(fg);

    rf::PhyParams p; p.node_id = 2;
    int delivered = 0;
    rf::OfdmRx rx(p, [&](const uint8_t*, unsigned, const rf::FrameQuality&) { ++delivered; });
    AirSim air(Channel{});
    air.add_frame(burst, burst.size());
    air.add_noise(2000);
    air.deliver(rx);
    EXPECT_EQ(delivered, 0);
    EXPECT_EQ(rx.counters.header_bad.load(), 1u);
}

// No es una aserción fina: imprime la curva FER vs SNR (ver con ctest -V -L phy)
// y verifica solo el punto de operación que usamos en el aire.
TEST(PhyFerTable, FerVsSnr) {
    const std::vector<size_t> sizes = {84, 600, 1280};
    // h128 = Hamming(12,8) r=2/3 (el actual); g2412 = Golay r=1/2; secded7264 r=8/9.
    const std::vector<std::string> fecs = {"h128", "g2412", "secded7264"};
    const std::vector<double> snrs = {6, 8, 10, 12, 15, 20};
    const unsigned n = 40;
    std::printf("\nFER (%%) con %u tramas por punto; SNR sobre toda la banda Fs, CFO 1 kHz\n", n);
    std::printf("%-11s %6s |", "FEC", "bytes");
    for (double s : snrs) std::printf(" %5.0fdB", s);
    std::printf("\n");
    double fer_op = 1.0;
    for (const auto& fec : fecs) {
        for (size_t sz : sizes) {
            std::printf("%-11s %6zu |", fec.c_str(), sz);
            for (double s : snrs) {
                Channel ch; ch.snr_db = s; ch.cfo_hz = 1000; ch.seed = 11;
                const Result r = run_link(sz, n, ch, fec);
                const double fer = 1.0 - static_cast<double>(r.ok) / n;
                std::printf(" %6.1f", 100.0 * fer);
                if (fec == "h128" && sz == 1280 && s == 20) fer_op = fer;
            }
            std::printf("\n");
        }
    }
    EXPECT_LE(fer_op, 0.05) << "1280 B con h128 a 20 dB debería pasar casi siempre";
}
