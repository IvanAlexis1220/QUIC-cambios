#include "udp_transport.h"
#include "config.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstring>
#include <stdexcept>
#include <iostream>

UdpTransport::UdpTransport() : sender_socket_(-1) {
    sender_socket_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (sender_socket_ < 0) {
        throw std::runtime_error("No se pudo crear el socket UDP");
    }

    std::memset(&server_addr_, 0, sizeof(server_addr_));
    server_addr_.sin_family = AF_INET;
    server_addr_.sin_port = htons(config::SERVER_PORT);
    if (inet_pton(AF_INET, config::SERVER_IP, &server_addr_.sin_addr) <= 0) {
        throw std::runtime_error("Dirección IP inválida en config::SERVER_IP");
    }
}

UdpTransport::~UdpTransport() {
    close();
}

int UdpTransport::send_packet(const NALUPacket& packet) {
    VideoHeader header;
    header.packet_sequence = packet.packet_sequence;
    header.nalu_id = packet.nalu_id;
    header.fragment_index = packet.fragment_index;
    header.fragment_count = packet.fragment_count;
    header.nal_type = packet.nal_type;
    header.priority = packet.priority;
    header.timestamp_ns = packet.timestamp_ns;
    header.payload_size = static_cast<uint16_t>(packet.payload.size());

    if (config::DEBUG) {
        std::cout << "seq=" << header.packet_sequence
                  << " nalu_id=" << header.nalu_id
                  << " frag=" << header.fragment_index << "/" << header.fragment_count
                  << " type=" << static_cast<int>(header.nal_type)
                  << " size=" << header.payload_size << std::endl;
    }

    ByteBuffer header_to_send = header.to_bytes();

    ByteBuffer data_to_send;
    data_to_send.reserve(header_to_send.size() + packet.payload.size());
    data_to_send.insert(data_to_send.end(), header_to_send.begin(), header_to_send.end());
    data_to_send.insert(data_to_send.end(), packet.payload.begin(), packet.payload.end());

    if (data_to_send.size() > config::UDP_SAFE_PAYLOAD) {
        throw std::runtime_error(
            "Datagrama demasiado grande: " + std::to_string(data_to_send.size()) +
            " bytes (header=" + std::to_string(header_to_send.size()) +
            ", payload=" + std::to_string(packet.payload.size()) + ")"
        );
    }

    ssize_t sent = sendto(sender_socket_, data_to_send.data(), data_to_send.size(), 0,
                           reinterpret_cast<sockaddr*>(&server_addr_), sizeof(server_addr_));
    if (sent < 0) {
        return -1;
    }
    return static_cast<int>(sent);
}

void UdpTransport::send_single_header(const VideoHeader& header) {
    std::cout << "seq=" << header.packet_sequence << " nalu_id=" << header.nalu_id << std::endl;
    ByteBuffer header_to_send = header.to_bytes();
    sendto(sender_socket_, header_to_send.data(), header_to_send.size(), 0,
           reinterpret_cast<sockaddr*>(&server_addr_), sizeof(server_addr_));
}

void UdpTransport::close() {
    if (sender_socket_ >= 0) {
        ::close(sender_socket_);
        sender_socket_ = -1;
    }
}
