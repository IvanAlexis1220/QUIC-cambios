// Traducción de test_scheduler.py
// Pequeño test manual del PacketScheduler + UdpTransport (sin ffmpeg de por medio).

#include <chrono>
#include <iostream>
#include "packetizer.h"
#include "udp_transport.h"
#include "packet_scheduler.h"
#include "priority_classifier.h"

int main() {
    UdpTransport transport;
    PacketScheduler schedule;

    ByteBuffer nalu_vacia;

    uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
        ).count()
    );

    NALUPacket nalu_packet_high_1{1, 1, 1, 1, 5, Priority::HIGH, now, nalu_vacia};
    NALUPacket nalu_packet_high_2{2, 2, 1, 1, 5, Priority::HIGH, now, nalu_vacia};
    NALUPacket nalu_packet_critical_1{3, 3, 1, 1, 7, Priority::CRITICAL, now, nalu_vacia};

    std::cout << "Enqueue..." << std::endl;
    schedule.enqueue({nalu_packet_high_1});
    schedule.enqueue({nalu_packet_high_2});
    schedule.enqueue({nalu_packet_critical_1});

    while (schedule.has_packets()) {
        std::cout << "Hay paquetes" << std::endl;
        auto packets = schedule.dequeue();
        if (!packets.has_value()) {
            break;
        }
        for (const auto& packet : *packets) {
            std::cout << "Transportando..." << std::endl;
            transport.send_packet(packet);
        }
    }

    transport.close();
    return 0;
}
