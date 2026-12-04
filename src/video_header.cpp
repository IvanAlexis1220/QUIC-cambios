#include "video_header.h"
#include <arpa/inet.h>
#include <cstring>

namespace {
    // No existe htonll estándar en Linux sin cabeceras extra: se implementa manual.
    uint64_t hton64(uint64_t value) {
        uint32_t high = htonl(static_cast<uint32_t>(value >> 32));
        uint32_t low  = htonl(static_cast<uint32_t>(value & 0xFFFFFFFFULL));
        return (static_cast<uint64_t>(low) << 32) | high;
    }
    uint64_t ntoh64(uint64_t value) {
        // La operación es simétrica
        return hton64(value);
    }
}

ByteBuffer VideoHeader::to_bytes() const {
    ByteBuffer buf(VIDEO_HEADER_SIZE);
    uint8_t* p = buf.data();

    uint32_t seq_n = htonl(packet_sequence);
    std::memcpy(p, &seq_n, 4); p += 4;

    uint32_t nalu_id_n = htonl(nalu_id);
    std::memcpy(p, &nalu_id_n, 4); p += 4;

    uint16_t frag_idx_n = htons(fragment_index);
    std::memcpy(p, &frag_idx_n, 2); p += 2;

    uint16_t frag_cnt_n = htons(fragment_count);
    std::memcpy(p, &frag_cnt_n, 2); p += 2;

    *p = nal_type; p += 1;
    *p = static_cast<uint8_t>(priority); p += 1;

    uint64_t ts_n = hton64(timestamp_ns);
    std::memcpy(p, &ts_n, 8); p += 8;

    uint16_t size_n = htons(payload_size);
    std::memcpy(p, &size_n, 2); p += 2;

    return buf;
}

VideoHeader VideoHeader::from_bytes(const uint8_t* data, size_t len) {
    VideoHeader h{};
    if (data == nullptr || len < VIDEO_HEADER_SIZE) {
        return h;
    }
    const uint8_t* p = data;

    uint32_t seq_n; std::memcpy(&seq_n, p, 4); p += 4;
    h.packet_sequence = ntohl(seq_n);

    uint32_t nalu_id_n; std::memcpy(&nalu_id_n, p, 4); p += 4;
    h.nalu_id = ntohl(nalu_id_n);

    uint16_t frag_idx_n; std::memcpy(&frag_idx_n, p, 2); p += 2;
    h.fragment_index = ntohs(frag_idx_n);

    uint16_t frag_cnt_n; std::memcpy(&frag_cnt_n, p, 2); p += 2;
    h.fragment_count = ntohs(frag_cnt_n);

    h.nal_type = *p; p += 1;
    h.priority = static_cast<Priority>(*p); p += 1;

    uint64_t ts_n; std::memcpy(&ts_n, p, 8); p += 8;
    h.timestamp_ns = ntoh64(ts_n);

    uint16_t size_n; std::memcpy(&size_n, p, 2); p += 2;
    h.payload_size = ntohs(size_n);

    return h;
}

VideoHeader VideoHeader::from_bytes(const ByteBuffer& data) {
    return from_bytes(data.data(), data.size());
}
