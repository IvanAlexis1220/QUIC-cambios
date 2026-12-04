#pragma once
#include <cstdint>
#include <map>
#include <chrono>
#include "priority_classifier.h"
#include "packetizer.h"

// Traducción de sender_metrics.py

class SenderMetrics {
public:
    SenderMetrics();

    void record(const NALUPacket& packet, int sent_data_size);
    void summary() const;

private:
    std::chrono::steady_clock::time_point start_time_;
    double payload_bitrate_;
    double wire_bitrate_;
    uint64_t payload_bytes_;
    uint64_t wire_bytes_sent_;
    uint64_t packets_sent_;
    uint64_t nalus_sent_;
    uint64_t fragmented_packets_sent_;

    std::map<Priority, uint64_t> packets_by_priority_;
    std::map<int, uint64_t> packets_by_nal_type_;
};
