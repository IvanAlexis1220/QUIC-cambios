// Traducción de capture.py
// Punto de entrada del emisor: lee video de ffmpeg, lo parte en NALUs,
// las prioriza y las envía por UDP.

#include <iostream>
#include <memory>
#include <csignal>
#include "config.h"
#include "nalu_parser.h"
#include "packetizer.h"
#include "ffmpeg_video_source.h"
#include "udp_transport.h"
#include "priority_classifier.h"
#include "packet_scheduler.h"
#include "sender_metrics.h"

namespace {
    volatile sig_atomic_t g_stop = 0;
    void handle_sigint(int) {
        g_stop = 1;
    }

    void print_nalu(int idx, int type_nalu, const std::string& nalu_name, size_t nalu_size) {
        std::cout << idx << std::endl;
        std::cout << "Tipo de nalu: " << type_nalu << std::endl;
        std::cout << "Nombre de nalu: " << nalu_name << std::endl;
        std::cout << "Tam " << nalu_size << std::endl;
    }
}

int main() {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);

    UdpTransport transport;
    Paketizer logicPacket;
    PacketScheduler schedule;

    std::unique_ptr<FfmpegVideoSource> source;
    std::unique_ptr<SenderMetrics> sender;

    std::cout << "Listening to /dev/video0... Parsing incoming NAL Units:\n" << std::endl;

    try {
        source = std::make_unique<FfmpegVideoSource>();
        sender = std::make_unique<SenderMetrics>();

        while (!g_stop) {
            ByteBuffer chunk = source->read_chunk();
            if (source->eof()) {
                break; // ffmpeg terminó: antes el bucle giraba en vacío al 100 % de CPU
            }
            std::vector<ByteBuffer> nalus = source->obtain_nalus_from_chunk(chunk);

            for (size_t idx = 0; idx < nalus.size(); ++idx) {
                const ByteBuffer& nalu = nalus[idx];
                int numeric_type_nalu = nalu_type(nalu);
                std::string nalu_name = nalu_type_name(numeric_type_nalu);
                Priority priority = obtain_classification_nalu(numeric_type_nalu);
                size_t nalu_size = nalu.size();

                if (config::DEBUG) {
                    print_nalu(static_cast<int>(idx), numeric_type_nalu, nalu_name, nalu_size);
                }

                std::vector<NALUPacket> nalus_segmented =
                    logicPacket.packetize(nalu, numeric_type_nalu, priority);

                schedule.enqueue(nalus_segmented);

                if (schedule.has_packets()) {
                    auto packets = schedule.dequeue();
                    if (!packets.has_value()) {
                        break;
                    }
                    for (const auto& packet : *packets) {
                        int bytes_send_size = transport.send_packet(packet);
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
    transport.close();

    return 0;
}
