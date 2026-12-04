#include "packetizer.h"
#include "config.h"
#include <algorithm>
#include <chrono>

Paketizer::Paketizer() : packet_sequence_(0), nalu_id_(0) {}

std::vector<NALUPacket> Paketizer::packetize(const ByteBuffer& nalu, int nal_type, Priority priority) {
    std::vector<NALUPacket> nalu_list;

    // Romper en una lista de fragmentos de la NALU
    std::vector<ByteBuffer> fragments;
    const size_t n = nalu.size();
    for (size_t offset = 0; offset < n; offset += config::SIZE_MAX_PACKET) {
        size_t end = std::min(offset + config::SIZE_MAX_PACKET, n);
        fragments.emplace_back(nalu.begin() + offset, nalu.begin() + end);
    }

    const uint16_t fragment_count = static_cast<uint16_t>(fragments.size());

    // Asignar id único y tiempo a la NALU
    nalu_id_ += 1;
    const uint64_t nalu_time = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count()
    );

    for (uint16_t fragment_index = 0; fragment_index < fragment_count; ++fragment_index) {
        packet_sequence_ += 1;

        NALUPacket packet;
        packet.packet_sequence = packet_sequence_;
        packet.nalu_id = nalu_id_;
        packet.fragment_index = fragment_index;
        packet.fragment_count = fragment_count;
        packet.nal_type = static_cast<uint8_t>(nal_type);
        packet.priority = priority;
        packet.timestamp_ns = nalu_time;
        packet.payload = fragments[fragment_index];

        nalu_list.push_back(std::move(packet));
    }

    return nalu_list;
}

int update_flag(int flag) {
    if (flag == 0) return 1;
    if (flag == 1) return 2;
    return flag;
}
