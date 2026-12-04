#include <gtest/gtest.h>
#include <random>
#include "nalu_parser.h"

namespace {
// Flujo Annex-B: SPS, PPS, IDR, P con códigos de inicio de 4 y 3 bytes.
ByteBuffer sample_stream() {
    return {0, 0, 0, 1, 0x67, 0xAA, 0xBB,
            0, 0, 1, 0x68, 0xCC,
            0, 0, 0, 1, 0x65, 0x11, 0x22, 0x33, 0x44,
            0, 0, 1, 0x41, 0x55, 0x66};
}
}

TEST(NaluParser, ExtractsAllNalus) {
    auto n = extract_nalus(sample_stream());
    ASSERT_EQ(n.size(), 4u);
    EXPECT_EQ(n[0], (ByteBuffer{0x67, 0xAA, 0xBB}));
    EXPECT_EQ(n[1], (ByteBuffer{0x68, 0xCC}));
    EXPECT_EQ(n[2], (ByteBuffer{0x65, 0x11, 0x22, 0x33, 0x44}));
    EXPECT_EQ(n[3], (ByteBuffer{0x41, 0x55, 0x66}));
    EXPECT_EQ(nalu_type(n[0]), 7);
    EXPECT_EQ(nalu_type(n[1]), 8);
    EXPECT_EQ(nalu_type(n[2]), 5);
    EXPECT_EQ(nalu_type(n[3]), 1);
}

TEST(NaluParser, NoStartCodeNoNalus) {
    EXPECT_TRUE(extract_nalus(ByteBuffer{1, 2, 3, 4, 5}).empty());
    EXPECT_TRUE(extract_nalus(ByteBuffer{}).empty());
}

// extract_nalus_chunk entrega solo NALUs cerradas (seguidas de otro código de
// inicio) y dice cuántos bytes del final hay que conservar.
TEST(NaluParser, ChunkKeepsLastNaluPending) {
    const ByteBuffer s = sample_stream();
    auto [nalus, remain] = extract_nalus_chunk(s);
    ASSERT_EQ(nalus.size(), 3u);
    EXPECT_EQ(remain, 3u + 3u);   // "00 00 01" + 0x41 0x55 0x66
}

// Propiedad: trocear el flujo en pedazos arbitrarios (como llegan de ffmpeg)
// y reensamblar con la misma lógica que FfmpegVideoSource da las mismas NALUs.
TEST(NaluParser, StreamingMatchesWholeBuffer) {
    std::mt19937 rng(42);
    ByteBuffer stream;
    for (int k = 0; k < 200; ++k) {
        const bool four = rng() % 2;
        if (four) stream.push_back(0);
        stream.insert(stream.end(), {0, 0, 1});
        const size_t len = 1 + rng() % 300;
        stream.push_back(static_cast<uint8_t>(0x41 + (k % 3)));
        for (size_t i = 1; i < len; ++i) {
            uint8_t b = static_cast<uint8_t>(rng());
            // Emulación de prevención: el payload real nunca contiene 00 00 0x.
            if (b < 4) b = 0x80;
            stream.push_back(b);
        }
    }
    const auto expected = extract_nalus(stream);

    for (int trial = 0; trial < 20; ++trial) {
        ByteBuffer buf;
        std::vector<ByteBuffer> got;
        size_t pos = 0;
        while (pos < stream.size()) {
            const size_t n = std::min<size_t>(1 + rng() % 700, stream.size() - pos);
            buf.insert(buf.end(), stream.begin() + pos, stream.begin() + pos + n);
            pos += n;
            auto [nalus, remain] = extract_nalus_chunk(buf);
            for (auto& x : nalus) got.push_back(std::move(x));
            remain = std::min(remain, buf.size());
            buf = ByteBuffer(buf.end() - static_cast<long>(remain), buf.end());
        }
        for (auto& x : extract_nalus(buf)) got.push_back(std::move(x));   // fin de flujo
        ASSERT_EQ(got.size(), expected.size()) << "trial " << trial;
        EXPECT_EQ(got, expected) << "trial " << trial;
    }
}
