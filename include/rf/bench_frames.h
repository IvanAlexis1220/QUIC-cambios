#pragma once
// Tramas numeradas del banco de pruebas RF (rf_modem --bench, iq_tool).
// Payload: 'B','N','C','H' | seq (u32) | total (u32) | relleno pseudoaleatorio(seq)
#include <cstdint>
#include <cstring>
#include <vector>

namespace rf {

constexpr uint8_t kBenchMagic[4] = {'B', 'N', 'C', 'H'};

inline void fill_bench_payload(std::vector<uint8_t>& p, uint32_t seq, uint32_t total) {
    std::memcpy(p.data(), kBenchMagic, 4);
    std::memcpy(p.data() + 4, &seq, 4);
    std::memcpy(p.data() + 8, &total, 4);
    uint32_t x = seq * 2654435761u + 1u;
    for (size_t i = 12; i < p.size(); ++i) {
        x = x * 1664525u + 1013904223u;
        p[i] = static_cast<uint8_t>(x >> 24);
    }
}

// true si p es una trama de banco íntegra; devuelve seq/total.
inline bool check_bench_payload(const uint8_t* p, unsigned int len, uint32_t& seq, uint32_t& total) {
    if (len < 12 || std::memcmp(p, kBenchMagic, 4) != 0) return false;
    std::memcpy(&seq, p + 4, 4);
    std::memcpy(&total, p + 8, 4);
    if (total == 0 || seq >= total) return false;
    std::vector<uint8_t> expect(len);
    fill_bench_payload(expect, seq, total);
    return std::memcmp(expect.data(), p, len) == 0;
}

} // namespace rf
