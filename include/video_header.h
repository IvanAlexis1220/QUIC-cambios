#pragma once
#include <cstdint>
#include "priority_classifier.h"
#include "nalu_parser.h" // ByteBuffer

// Traducción de video_header.py
// Formato equivalente a struct.pack('!IIHHBBQH', ...) -> big-endian (network byte order)
//   packet_sequence   : 4 bytes (uint32)
//   nalu_id           : 4 bytes (uint32)
//   fragment_index    : 2 bytes (uint16)
//   fragment_count    : 2 bytes (uint16)
//   nal_type          : 1 byte  (uint8)
//   priority          : 1 byte  (uint8)
//   timestamp_ns      : 8 bytes (uint64)
//   payload_size      : 2 bytes (uint16)
// Total: 24 bytes

constexpr size_t VIDEO_HEADER_SIZE = 24;

struct VideoHeader {
    uint32_t packet_sequence = 0;
    uint32_t nalu_id = 0;
    uint16_t fragment_index = 0;
    uint16_t fragment_count = 0;
    uint8_t  nal_type = 0;
    Priority priority = Priority::NORMAL;
    uint64_t timestamp_ns = 0;
    uint16_t payload_size = 0;

    ByteBuffer to_bytes() const;

    static VideoHeader from_bytes(const ByteBuffer& data);
    static VideoHeader from_bytes(const uint8_t* data, size_t len);
};
