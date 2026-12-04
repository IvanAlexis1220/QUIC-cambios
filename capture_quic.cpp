// capture_quic.cpp
// Igual que capture.cpp, pero usando QuicMultipathTransport en vez de
// UdpTransport. La lógica de packetización/scheduling NO cambia: es
// exactamente la ventaja de tener Transport como interfaz abstracta.
//
// Añade además el control manual de path (teclas 1/2/3), heredado del plan
// original de la Fase 1, ahora pilotando paths QUIC reales.

#include <iostream>
#include <memory>
#include <csignal>
#include "config.h"
#include "quic_config.h"
#include "nalu_parser.h"
#include "packetizer.h"
#include "ffmpeg_video_source.h"
#include "quic_multipath_transport.h"
#include "priority_classifier.h"
#include "packet_scheduler.h"
#include "sender_metrics.h"
#include "path_switch_input.h"

namespace {
    volatile sig_atomic_t g_stop = 0;
    void handle_sigint(int) {
        g_stop = 1;
    }
}

int main() {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    QuicMultipathTransport::PathEndpoint primary;
    primary.local_ip = quic_config::PRIMARY_LOCAL_IP;
    primary.device_name = quic_config::PRIMARY_DEVICE;
    primary.local_port = quic_config::PRIMARY_LOCAL_PORT;

    QuicMultipathTransport::PathEndpoint secondary;
    secondary.local_ip = quic_config::SECONDARY_LOCAL_IP;
    secondary.device_name = quic_config::SECONDARY_DEVICE;
    secondary.local_port = quic_config::SECONDARY_LOCAL_PORT;

    std::unique_ptr<QuicMultipathTransport> transport;
    Paketizer logicPacket;
    PacketScheduler schedule;

    std::unique_ptr<FfmpegVideoSource> source;
    std::unique_ptr<SenderMetrics> sender;

    try {
        transport = std::make_unique<QuicMultipathTransport>(
            quic_config::QUIC_SERVER_IP, quic_config::QUIC_SERVER_PORT,
            primary, secondary);

        std::cout << "Esperando handshake QUIC..." << std::endl;
        if (!transport->wait_ready(5000)) {
            std::cerr << "Aviso: el handshake QUIC no terminó en 5s. "
                      << "¿Está corriendo receiver_nalu_quic? Se continúa igual, "
                      << "picoquic seguirá reintentando en segundo plano." << std::endl;
        } else {
            std::cout << "Conexión QUIC lista." << std::endl;
        }
    } catch (const std::exception& e) {
        std::cerr << "Error inicializando transporte QUIC: " << e.what() << std::endl;
        return 1;
    }

    // Switch manual de path (1 = WiFi, 2 = USB-C, 3 = multipath real ambos).
    PathSwitchInput path_input([&](char key) {
        using ActivePath = QuicMultipathTransport::ActivePath;
        if (key == '1') {
            transport->set_active_path(ActivePath::PRIMARY);
        } else if (key == '2') {
            transport->set_active_path(ActivePath::SECONDARY);
        } else if (key == '3') {
            transport->set_active_path(ActivePath::BOTH);
        } else if (key == 'q') {
            g_stop = 1;
        }
    });

    std::cout << "Listening to /dev/video0... Parsing incoming NAL Units:\n" << std::endl;

    try {
        source = std::make_unique<FfmpegVideoSource>();
        sender = std::make_unique<SenderMetrics>();

        while (!g_stop) {
            ByteBuffer chunk = source->read_chunk();
            if (source->eof()) {
                std::cerr << "ffmpeg terminó (¿cámara inaccesible?). Fin de la captura." << std::endl;
                break;
            }
            if (!transport->connection_alive()) {
                // picoquic cerró la conexión (idle timeout, error del peer): todo
                // send_packet() devolvería -1 para siempre.
                std::cerr << "La conexión QUIC se cerró. Fin de la captura." << std::endl;
                break;
            }
            std::vector<ByteBuffer> nalus = source->obtain_nalus_from_chunk(chunk);

            for (size_t idx = 0; idx < nalus.size(); ++idx) {
                const ByteBuffer& nalu = nalus[idx];
                int numeric_type_nalu = nalu_type(nalu);
                Priority priority = obtain_classification_nalu(numeric_type_nalu);

                std::vector<NALUPacket> nalus_segmented =
                    logicPacket.packetize(nalu, numeric_type_nalu, priority);

                schedule.enqueue(nalus_segmented);

                if (schedule.has_packets()) {
                    auto packets = schedule.dequeue();
                    if (!packets.has_value()) {
                        break;
                    }
                    for (const auto& packet : *packets) {
                        int bytes_send_size = transport->send_packet(packet);
                        if (bytes_send_size > 0) {
                            sender->record(packet, bytes_send_size);
                        }
                    }
                }
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
    }

    std::cout << "Acabando el proceso..." << std::endl;
    if (sender) {
        sender->summary();
    }
    if (source) {
        source->close();
    }
    if (transport) {
        transport->close();
    }

    return 0;
}
