// iq_tool: utilidades offline para depurar el PHY con archivos SC16Q11
// (I,Q int16 intercalados, el formato "bin" de bladeRF-cli).
//
//   iq_tool gen <salida.bin> [--size 200] [--count 100] [--gap 20000] [--node 1] [--txscale 0.25]
//       Genera tramas de banco (como rf_modem --bench) separadas por --gap muestras de
//       ceros. Se puede transmitir con bladeRF-cli (tx config file=... format=bin).
//   iq_tool decode <captura.bin> [--node 99] [--skip N]
//       Demodula una captura con el mismo OfdmRx que rf_modem e imprime FER/EVM/CFO.



#include "rf/bench_frames.h"
#include "rf/ofdm_phy.h"

#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::vector<int16_t> read_sc16(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("no se pudo abrir " + path);
    f.seekg(0, std::ios::end);
    const size_t bytes = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<int16_t> v(bytes / 2);
    f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(v.size() * 2));
    return v;
}

std::string opt(int argc, char** argv, const char* name, const std::string& def) {
    for (int i = 0; i + 1 < argc; ++i) if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}

int gen(int argc, char** argv) {
    const std::string out = argv[2];
    const unsigned size = std::stoul(opt(argc, argv, "--size", "200"));
    const unsigned count = std::stoul(opt(argc, argv, "--count", "100"));
    const unsigned gap = std::stoul(opt(argc, argv, "--gap", "20000"));
    rf::PhyParams p;
    p.node_id = std::stoul(opt(argc, argv, "--node", "1"));
    p.tx_scale = std::stof(opt(argc, argv, "--txscale", "0.25"));
    rf::OfdmTx tx(p);
    std::vector<uint8_t> pl(size);
    std::vector<int16_t> burst, all;
    for (unsigned s = 0; s < count; ++s) {
        rf::fill_bench_payload(pl, s, count);
        tx.build_burst_sc16(pl.data(), pl.size(), burst);
        all.insert(all.end(), burst.begin(), burst.end());
        all.insert(all.end(), 2 * gap, 0);
    }
    std::ofstream f(out, std::ios::binary);
    f.write(reinterpret_cast<const char*>(all.data()), static_cast<std::streamsize>(all.size() * 2));
    std::cout << count << " tramas de " << size << " B -> " << out << " (" << all.size() / 2
              << " muestras)" << std::endl;
    return 0;
}

int decode(int argc, char** argv) {
    auto iq = read_sc16(argv[2]);
    const size_t skip = std::stoul(opt(argc, argv, "--skip", "0"));
    rf::PhyParams p;
    p.node_id = std::stoul(opt(argc, argv, "--node", "99"));
    unsigned ok = 0, bench_ok = 0;
    rf::OfdmRx rx(p, [&](const uint8_t* d, unsigned len, const rf::FrameQuality&) {
        ++ok;
        uint32_t seq, tot;
        if (rf::check_bench_payload(d, len, seq, tot)) ++bench_ok;
    });
    const size_t n = iq.size() / 2;
    for (size_t off = skip; off < n; off += 4096) {
        rx.execute_sc16(iq.data() + 2 * off, static_cast<unsigned>(std::min<size_t>(4096, n - off)));
    }
    auto& c = rx.counters;
    const double nq = static_cast<double>(c.quality_count.load());
    std::printf("tramas ok=%u (banco íntegras=%u) | CRC payload mal=%lu | cabecera mal=%lu | "
                "EVM medio=%.2f dB | CFO medio=%.1f Hz (a 2 Msps)\n",
                ok, bench_ok, (unsigned long)c.payload_crc_bad.load(), (unsigned long)c.header_bad.load(),
                nq ? c.evm_sum_mdb.load() / 1000.0 / nq : 0.0,
                nq ? c.cfo_sum_urad.load() / 1e6 / nq * 2e6 / (2 * M_PI) : 0.0);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc >= 3 && std::strcmp(argv[1], "gen") == 0) return gen(argc, argv);
        if (argc >= 3 && std::strcmp(argv[1], "decode") == 0) return decode(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
    std::cerr << "uso: iq_tool gen <out.bin> [--size N --count K --gap G --node id --txscale x]\n"
                 "     iq_tool decode <in.bin> [--node id --skip N]\n";
    return 1;
}
