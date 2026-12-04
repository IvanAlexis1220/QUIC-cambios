#include <gtest/gtest.h>
#include "video_header.h"

TEST(VideoHeader, RoundTrip) {
    VideoHeader h;
    h.packet_sequence = 0xA1B2C3D4u;
    h.nalu_id = 0x01020304u;
    h.fragment_index = 7;
    h.fragment_count = 22;
    h.nal_type = 5;
    h.priority = Priority::HIGH;
    h.timestamp_ns = 0x1122334455667788ull;
    h.payload_size = 1176;

    const ByteBuffer b = h.to_bytes();
    ASSERT_EQ(b.size(), VIDEO_HEADER_SIZE);
    const VideoHeader r = VideoHeader::from_bytes(b);
    EXPECT_EQ(r.packet_sequence, h.packet_sequence);
    EXPECT_EQ(r.nalu_id, h.nalu_id);
    EXPECT_EQ(r.fragment_index, h.fragment_index);
    EXPECT_EQ(r.fragment_count, h.fragment_count);
    EXPECT_EQ(r.nal_type, h.nal_type);
    EXPECT_EQ(r.priority, h.priority);
    EXPECT_EQ(r.timestamp_ns, h.timestamp_ns);
    EXPECT_EQ(r.payload_size, h.payload_size);
}

// Formato en el cable: big-endian, 24 B, campos en este orden. Si alguien
// cambia el layout, emisor y receptor de versiones distintas dejan de hablarse.
TEST(VideoHeader, WireLayoutIsBigEndian) {
    VideoHeader h;
    h.packet_sequence = 0x01020304u;
    h.nalu_id = 0x05060708u;
    h.fragment_index = 0x090A;
    h.fragment_count = 0x0B0C;
    h.nal_type = 0x0D;
    h.priority = Priority::LOW;
    h.timestamp_ns = 0x1112131415161718ull;
    h.payload_size = 0x191A;
    const ByteBuffer expected = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x03,
                                 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
                                 0x19, 0x1A};
    EXPECT_EQ(h.to_bytes(), expected);
}

TEST(VideoHeader, ShortBufferGivesDefaults) {
    const ByteBuffer shortbuf(VIDEO_HEADER_SIZE - 1, 0xFF);
    const VideoHeader r = VideoHeader::from_bytes(shortbuf);
    EXPECT_EQ(r.packet_sequence, 0u);
    EXPECT_EQ(r.fragment_count, 0u);
}
