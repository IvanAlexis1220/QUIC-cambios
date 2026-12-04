#include "sender_metrics.h"
#include "nalu_parser.h"
#include <iostream>

SenderMetrics::SenderMetrics()
    : start_time_(std::chrono::steady_clock::now()),
      payload_bitrate_(0),
      wire_bitrate_(0),
      payload_bytes_(0),
      wire_bytes_sent_(0),
      packets_sent_(0),
      nalus_sent_(0),
      fragmented_packets_sent_(0) {
    packets_by_priority_[Priority::CRITICAL] = 0;
    packets_by_priority_[Priority::HIGH] = 0;
    packets_by_priority_[Priority::NORMAL] = 0;
    packets_by_priority_[Priority::LOW] = 0;

    packets_by_nal_type_[7] = 0;
    packets_by_nal_type_[8] = 0;
    packets_by_nal_type_[5] = 0;
    packets_by_nal_type_[1] = 0;
    packets_by_nal_type_[6] = 0;
}

void SenderMetrics::record(const NALUPacket& packet, int sent_data_size) {
    if (sent_data_size < 0) {
        return;
    }

    uint16_t nalu_fragment_index = packet.fragment_index;
    uint16_t nalu_fragment_count = packet.fragment_count;
    int nalu_type = packet.nal_type;
    Priority nalu_priority = packet.priority;
    const ByteBuffer& nalu_payload = packet.payload;

    packets_sent_ += 1;
    payload_bytes_ += nalu_payload.size();
    wire_bytes_sent_ += static_cast<uint64_t>(sent_data_size);

    if (nalu_fragment_index == 0) {
        nalus_sent_ += 1;
    }
    if (nalu_fragment_count > 1) {
        fragmented_packets_sent_ += 1;
    }

    auto it_priority = packets_by_priority_.find(nalu_priority);
    if (it_priority != packets_by_priority_.end()) {
        it_priority->second += 1;
    }

    auto it_type = packets_by_nal_type_.find(nalu_type);
    if (it_type != packets_by_nal_type_.end()) {
        it_type->second += 1;
    }

    double elapsed_seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start_time_
    ).count();

    if (elapsed_seconds > 0) {
        payload_bitrate_ = payload_bytes_ * 8.0 / elapsed_seconds;
        wire_bitrate_ = wire_bytes_sent_ * 8.0 / elapsed_seconds;
    }
}

void SenderMetrics::summary() const {
    std::cout << "==== Resumen de los datos enviados ====" << std::endl;
    std::cout << "payload_bitrate: " << payload_bitrate_ << std::endl;
    std::cout << "wire_bitrate: " << wire_bitrate_ << std::endl;
    std::cout << "payload_bytes: " << payload_bytes_ << std::endl;
    std::cout << "wire_bytes_sent: " << wire_bytes_sent_ << std::endl;
    std::cout << "packets_sent: " << packets_sent_ << std::endl;
    std::cout << "nalus_sent: " << nalus_sent_ << std::endl;
    std::cout << "fragmented_packets_sent: " << fragmented_packets_sent_ << std::endl;

    std::cout << "packets_by_priority: ";
    for (const auto& [priority, count] : packets_by_priority_) {
        std::cout << static_cast<int>(priority) << "=" << count << " ";
    }
    std::cout << std::endl;

    std::cout << "packets_by_nal_type: ";
    for (const auto& [type, count] : packets_by_nal_type_) {
        std::cout << nalu_type_name(type) << "=" << count << " ";
    }
    std::cout << std::endl;
}
