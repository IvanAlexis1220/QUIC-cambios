#include <gtest/gtest.h>
#include "config.h"
#include "packetizer.h"
#include "video_header.h"

namespace {
ByteBuffer make_nalu(size_t n) {
    ByteBuffer b(n);
    for (size_t i = 0; i < n; ++i) b[i] = static_cast<uint8_t>(i * 31 + 7);
    return b;
}
}

TEST(Paketizer, SmallNaluIsOneFragment) {
    Paketizer p;
    auto pk = p.packetize(make_nalu(100), 7, Priority::CRITICAL);
    ASSERT_EQ(pk.size(), 1u);
    EXPECT_EQ(pk[0].fragment_index, 0);
    EXPECT_EQ(pk[0].fragment_count, 1);
    EXPECT_EQ(pk[0].nal_type, 7);
    EXPECT_EQ(pk[0].priority, Priority::CRITICAL);
    EXPECT_EQ(pk[0].payload.size(), 100u);
}

TEST(Paketizer, ExactMultipleAndRemainder) {
    const size_t S = config::SIZE_MAX_PACKET;
    Paketizer p;
    EXPECT_EQ(p.packetize(make_nalu(S), 1, Priority::NORMAL).size(), 1u);
    EXPECT_EQ(p.packetize(make_nalu(S + 1), 1, Priority::NORMAL).size(), 2u);

    const ByteBuffer nalu = make_nalu(2 * S + S / 2);
    auto pk = p.packetize(nalu, 5, Priority::HIGH);
    ASSERT_EQ(pk.size(), 3u);
    ByteBuffer joined;
    for (uint16_t i = 0; i < pk.size(); ++i) {
        EXPECT_EQ(pk[i].fragment_index, i);
        EXPECT_EQ(pk[i].fragment_count, 3);
        EXPECT_LE(pk[i].payload.size(), S);
        EXPECT_EQ(pk[i].nalu_id, pk[0].nalu_id);
        EXPECT_EQ(pk[i].timestamp_ns, pk[0].timestamp_ns);
        joined.insert(joined.end(), pk[i].payload.begin(), pk[i].payload.end());
    }
    EXPECT_EQ(joined, nalu);
}

TEST(Paketizer, SequenceAndIdsAreMonotonic) {
    Paketizer p;
    uint32_t last_seq = 0, last_id = 0;
    for (size_t n : {10u, 3000u, 1u, 5000u}) {
        auto pk = p.packetize(make_nalu(n), 1, Priority::NORMAL);
        ASSERT_FALSE(pk.empty());
        EXPECT_EQ(pk[0].nalu_id, last_id + 1);
        last_id = pk[0].nalu_id;
        for (const auto& f : pk) {
            EXPECT_EQ(f.packet_sequence, last_seq + 1);
            last_seq = f.packet_sequence;
        }
    }
}

// Cada fragmento + cabecera de video debe caber en un datagrama QUIC; si no,
// picoquic lo rechaza (o el enlace RF lo fragmenta).
TEST(Paketizer, FragmentFitsDatagramBudget) {
    EXPECT_LE(config::SIZE_MAX_PACKET + VIDEO_HEADER_SIZE, 1200u);
}
