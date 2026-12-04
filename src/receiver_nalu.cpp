// Traducción de reciever_nalu.py
// Punto de entrada del receptor: escucha por UDP, reconstruye NALUs
// fragmentadas y las envía a ffplay para reproducir el video.

#include <iostream>
#include <fstream>
#include <map>
#include <vector>
#include <cstring>
#include <csignal>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <sys/time.h>

#include "config.h"
#include "video_header.h"
#include "receiver_metrics.h"
#include "nalu_parser.h"

namespace {

struct PendingNalu {
    uint16_t fragment_count = 0;
    std::map<uint16_t, ByteBuffer> fragments;
};

// Devuelve la NALU reconstruida si se completó, o un buffer vacío si sigue incompleta.
ByteBuffer extract_nalu_from_incoming_byte(const VideoHeader& header_recieved,
                                            std::map<uint32_t, PendingNalu>& pending_nalus,
                                            const ByteBuffer& incoming_video) {
    uint32_t nalu_id = header_recieved.nalu_id;
    uint16_t nalu_index = header_recieved.fragment_index;
    uint16_t nalu_fragment_count = header_recieved.fragment_count;

    // Verificaciones de seguridad
    if (nalu_fragment_count == 0) {
        return {};
    }
    if (!(nalu_index < nalu_fragment_count)) {
        return {};
    }
    if (header_recieved.payload_size != incoming_video.size()) {
        return {};
    }

    auto& entry = pending_nalus[nalu_id];
    if (entry.fragment_count == 0) {
        entry.fragment_count = nalu_fragment_count;
    }
    entry.fragments[nalu_index] = incoming_video;

    if (entry.fragments.size() == entry.fragment_count) {
        ByteBuffer final_nalu;
        for (uint16_t i = 0; i < entry.fragment_count; ++i) {
            const auto& frag = entry.fragments.at(i);
            final_nalu.insert(final_nalu.end(), frag.begin(), frag.end());
        }
        pending_nalus.erase(nalu_id);
        return final_nalu;
    }
    return {};
}

pid_t launch_ffplay(int& stdin_write_fd) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        throw std::runtime_error("No se pudo crear el pipe para ffplay");
    }

    pid_t pid = fork();
    if (pid < 0) {
        throw std::runtime_error("No se pudo hacer fork para lanzar ffplay");
    }

    if (pid == 0) {
        // ==== Proceso hijo ====
        dup2(pipefd[0], STDIN_FILENO);
        ::close(pipefd[0]);
        ::close(pipefd[1]);

        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }

        execlp("ffplay", "ffplay",
               "-fflags", "nobuffer",
               "-flags", "low_delay",
               "-framedrop",
               "-f", "h264",
               "-",
               (char*)nullptr);

        _exit(127);
    }

    // ==== Proceso padre ====
    ::close(pipefd[0]);
    stdin_write_fd = pipefd[1];
    return pid;
}

} // namespace

int main() {
    int client_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (client_socket < 0) {
        std::cerr << "No se pudo crear el socket" << std::endl;
        return 1;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config::SERVER_PORT);
    inet_pton(AF_INET, config::SERVER_IP, &addr.sin_addr);

    if (bind(client_socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "No se pudo hacer bind" << std::endl;
        ::close(client_socket);
        return 1;
    }

    timeval tv{};
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(client_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int ffplay_stdin_fd = -1;
    pid_t ffplay_pid = -1;
    try {
        ffplay_pid = launch_ffplay(ffplay_stdin_fd);
    } catch (const std::exception& e) {
        std::cerr << "Error lanzando ffplay: " << e.what() << std::endl;
        ::close(client_socket);
        return 1;
    }

    std::cout << "Escuchando " << config::SERVER_IP << ": " << config::SERVER_PORT << std::endl;

    std::vector<ByteBuffer> video;
    std::map<uint32_t, PendingNalu> pending_nalus;
    bool end = false;

    RecieverMetrics reciever_metrics;
    ByteBuffer recv_buf(config::UDP_SAFE_PAYLOAD);

    while (true) {
        ssize_t n = recvfrom(client_socket, recv_buf.data(), recv_buf.size(), 0, nullptr, nullptr);

        if (n < 0) {
            std::cout << "Tiempo de espera agotado" << std::endl;
            end = true;
        }

        if (!end && n >= 0) {
            if (static_cast<size_t>(n) < VIDEO_HEADER_SIZE) {
                continue; // Paquete demasiado pequeño para tener header válido
            }

            VideoHeader header_recieved = VideoHeader::from_bytes(recv_buf.data(), static_cast<size_t>(n));
            ByteBuffer incoming_video(recv_buf.begin() + VIDEO_HEADER_SIZE, recv_buf.begin() + n);

            reciever_metrics.record(header_recieved, VIDEO_HEADER_SIZE, incoming_video.size());

            if (config::DEBUG) {
                std::cout << "seq=" << header_recieved.packet_sequence << std::endl;
            }

            ByteBuffer final_nalu = extract_nalu_from_incoming_byte(header_recieved, pending_nalus, incoming_video);

            if (!final_nalu.empty()) {
                video.push_back(final_nalu);
                if (ffplay_stdin_fd >= 0) {
                    static const uint8_t start_code[4] = {0, 0, 0, 1};
                    ssize_t w1 = write(ffplay_stdin_fd, start_code, sizeof(start_code));
                    ssize_t w2 = write(ffplay_stdin_fd, final_nalu.data(), final_nalu.size());
                    (void)w1; (void)w2;
                }
            }
        }

        if (end) {
            std::cout << "Último paquete alcanzado, fin" << std::endl;
            reciever_metrics.summary();

            if (ffplay_stdin_fd >= 0) {
                ::close(ffplay_stdin_fd);
            }
            if (ffplay_pid > 0) {
                kill(ffplay_pid, SIGTERM);
                int status;
                waitpid(ffplay_pid, &status, 0);
            }

            // Dejado solo para debuggear (equivalente a 'reconstructed2')
            std::ofstream outfile("reconstructed2", std::ios::binary);
            static const uint8_t start_code[4] = {0, 0, 0, 1};
            for (const auto& v : video) {
                outfile.write(reinterpret_cast<const char*>(start_code), sizeof(start_code));
                outfile.write(reinterpret_cast<const char*>(v.data()), static_cast<std::streamsize>(v.size()));
            }
            outfile.close();
            break;
        }
    }

    ::close(client_socket);
    return 0;
}
