#pragma once
#include <cstdint>
#include <map>
#include <unordered_set>
#include <chrono>
#include "priority_classifier.h"
#include "video_header.h"

// Traducción de reciever_metrics.py

class RecieverMetrics {
public:
    RecieverMetrics();

    void record(const VideoHeader& packet, size_t size_header_recieved, size_t size_video_recieved);
    void summary() const;

private:
    void calculate_differences();

    std::chrono::steady_clock::time_point start_time_;
    uint32_t current_seq_;
    uint64_t packets_recieved_;
    uint64_t payload_bytes_;
    uint64_t wire_bytes_;
    double payload_bitrate_;
    double wire_bitrate_;
    uint64_t total_nalus_;
    uint64_t nalu_rebuilded_;
    uint64_t nalu_incompletes_;

    uint64_t temp_nalu_count_;
    uint32_t temp_nalu_actual_id_;
    uint64_t temp_total_nalu_count_;

    uint64_t packets_duplicated_;
    std::unordered_set<uint32_t> unique_packets_recieved_;
    uint64_t packets_out_of_order_;

    std::map<Priority, uint64_t> packets_by_priority_;
    std::map<int, uint64_t> packets_by_naly_type_;
};
