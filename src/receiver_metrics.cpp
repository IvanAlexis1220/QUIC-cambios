#include "receiver_metrics.h"
#include "nalu_parser.h"
#include <iostream>

RecieverMetrics::RecieverMetrics()
    : start_time_(std::chrono::steady_clock::now()),
      current_seq_(0),
      packets_recieved_(0),
      payload_bytes_(0),
      wire_bytes_(0),
      payload_bitrate_(0),
      wire_bitrate_(0),
      total_nalus_(0),
      nalu_rebuilded_(0),
      nalu_incompletes_(0),
      temp_nalu_count_(0),
      temp_nalu_actual_id_(0),
      temp_total_nalu_count_(0),
      packets_duplicated_(0),
      packets_out_of_order_(0) {
    packets_by_priority_[Priority::CRITICAL] = 0;
    packets_by_priority_[Priority::HIGH] = 0;
    packets_by_priority_[Priority::NORMAL] = 0;
    packets_by_priority_[Priority::LOW] = 0;

    packets_by_naly_type_[7] = 0;
    packets_by_naly_type_[8] = 0;
    packets_by_naly_type_[5] = 0;
    packets_by_naly_type_[1] = 0;
    packets_by_naly_type_[6] = 0;
}

void RecieverMetrics::record(const VideoHeader& packet, size_t size_header_recieved, size_t size_video_recieved) {
    payload_bytes_ += packet.payload_size;
    wire_bytes_ += (size_header_recieved + size_video_recieved);
    packets_recieved_ += 1;

    if (packet.fragment_count > 1) { // Está fragmentada
        bool same_id = (temp_nalu_actual_id_ == packet.nalu_id);

        if (same_id) {
            temp_nalu_count_ += 1;
        } else {
            // Antes total_nalus_ se incrementaba con CADA fragmento: el total
            // de NALUs salía inflado ~N veces para IDRs de N fragmentos.
            total_nalus_ += 1;
            calculate_differences(); // Métricas de la NALU anterior
            temp_nalu_actual_id_ = packet.nalu_id;
            temp_total_nalu_count_ = packet.fragment_count;
            temp_nalu_count_ = 1;
        }
    } else {
        total_nalus_ += 1; // NALU de un solo fragmento
    }

    // Paquetes fuera de orden
    if (packet.packet_sequence >= current_seq_) {
        current_seq_ = packet.packet_sequence;
    } else {
        packets_out_of_order_ += 1;
    }

    // Duplicados (uso del tamaño del set)
    size_t before = unique_packets_recieved_.size();
    unique_packets_recieved_.insert(packet.packet_sequence);
    size_t after = unique_packets_recieved_.size();
    if (after == before) {
        packets_duplicated_ += 1;
    }

    auto it_priority = packets_by_priority_.find(packet.priority);
    if (it_priority != packets_by_priority_.end()) {
        it_priority->second += 1;
    }

    auto it_type = packets_by_naly_type_.find(packet.nal_type);
    if (it_type != packets_by_naly_type_.end()) {
        it_type->second += 1;
    }

    double elapsed_seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start_time_
    ).count();

    if (elapsed_seconds > 0) {
        payload_bitrate_ = payload_bytes_ * 8.0 / elapsed_seconds;
        wire_bitrate_ = wire_bytes_ * 8.0 / elapsed_seconds;
    }
}

void RecieverMetrics::calculate_differences() {
    if (temp_total_nalu_count_ != 0) {
        // Con duplicados temp_nalu_count_ puede superar al total: evitar underflow.
        uint64_t difference = (temp_total_nalu_count_ > temp_nalu_count_)
                                  ? temp_total_nalu_count_ - temp_nalu_count_ : 0;
        if (difference == 0) {
            nalu_rebuilded_ += 1;
        } else {
            nalu_incompletes_ += difference;
        }
    }
}

void RecieverMetrics::summary() const {
    std::cout << "Métricas del receptor de información" << std::endl;
    std::cout << "Última secuencia: " << current_seq_ << std::endl;
    std::cout << "Total de paquetes recibidos: " << packets_recieved_ << std::endl;
    std::cout << "Tamaño del payload en bytes recibidos: " << payload_bytes_ << std::endl;
    std::cout << "Tamaño real del paquete recibido: " << wire_bytes_ << std::endl;
    std::cout << "Bitrate del payload: " << payload_bitrate_ << std::endl;
    std::cout << "Bitrate del tam real: " << wire_bitrate_ << std::endl;
    std::cout << "Total de nalus obtenidas: " << total_nalus_ << std::endl;
    std::cout << "Total de nalus reconstruidas: " << nalu_rebuilded_ << std::endl;
    std::cout << "Total de nalus incompletas: " << nalu_incompletes_ << std::endl;
    std::cout << "Total de paquetes duplicados: " << packets_duplicated_ << std::endl;
    std::cout << "Total de paquetes únicos: " << unique_packets_recieved_.size() << std::endl;
    std::cout << "Total de paquetes fuera de orden: " << packets_out_of_order_ << std::endl;

    std::cout << "Paquetes por prioridad: ";
    for (const auto& [priority, count] : packets_by_priority_) {
        std::cout << static_cast<int>(priority) << "=" << count << " ";
    }
    std::cout << std::endl;

    std::cout << "Paquetes por tipo: ";
    for (const auto& [type, count] : packets_by_naly_type_) {
        std::cout << nalu_type_name(type) << "=" << count << " ";
    }
    std::cout << std::endl;
}
