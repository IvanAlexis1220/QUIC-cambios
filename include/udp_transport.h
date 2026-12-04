#pragma once
#include "transport.h"
#include "video_header.h"
#include <netinet/in.h>

// Traducción de udp_transport.py

class UdpTransport : public Transport {
public:
    UdpTransport();
    ~UdpTransport() override;

    int send_packet(const NALUPacket& packet) override;

    // Utilidad equivalente a send_single_header en Python
    void send_single_header(const VideoHeader& header);

    void close() override;

private:
    int sender_socket_;
    sockaddr_in server_addr_;
};
