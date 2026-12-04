// receiver_nalu_quic.cpp
// Igual que receiver_nalu.cpp, pero recibiendo datagramas QUIC (vía
// QuicMultipathServer). El formato del datagrama (VideoHeader 24 bytes +
// payload) es idéntico al de udp_transport.cpp.
//
// Entre la reconstrucción de fragmentos y ffplay hay un NaluReorderBuffer que
// corrige el desorden ENTRE NALUs (multipath o cola de salida del emisor).
//
// Correcciones respecto a la versión anterior:
//   - Reensamblados incompletos con TTL (antes se acumulaban para siempre).
//   - El reorder buffer sabe qué NALUs están "en vuelo" y no las salta a los
//     60 ms si todavía están llegando (IDR grandes por enlace RF lento).
//   - Si el emisor se reinicia, el buffer se resincroniza.
//   - La escritura a ffplay va en un hilo propio con cola acotada: si ffplay
//     se atrasa ya no se frena la recepción QUIC. SIGPIPE ignorado (cerrar la
//     ventana de ffplay ya no mata el receptor).
//   - El timeout de inactividad solo corre DESPUÉS del primer datagrama (el
//     handshake sobre RF puede tardar más de 5 s en arrancar).
//   - Ctrl+C imprime el resumen y cierra limpio.

#include <iostream>
#include <fstream>
#include <map>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <string>
#include <csignal>
#include <cerrno>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>

#include "config.h"
#include "quic_config.h"
#include "video_header.h"
#include "receiver_metrics.h"
#include "nalu_parser.h"
#include "quic_multipath_receiver.h"
#include "reorder_buffer.h"

namespace {

using Clock = std::chrono::steady_clock;

volatile sig_atomic_t g_stop = 0;
void handle_sigint(int) { g_stop = 1; }

struct PendingNalu {
    uint16_t fragment_count = 0;
    std::map<uint16_t, ByteBuffer> fragments;
    Clock::time_point last_update = Clock::now();
};

// Devuelve la NALU reconstruida si se completó, o un buffer vacío si sigue incompleta.
ByteBuffer extract_nalu_from_incoming_byte(const VideoHeader& header_recieved,
                                            std::map<uint32_t, PendingNalu>& pending_nalus,
                                            const ByteBuffer& incoming_video) {
    uint32_t nalu_id = header_recieved.nalu_id;
    uint16_t nalu_index = header_recieved.fragment_index;
    uint16_t nalu_fragment_count = header_recieved.fragment_count;

    if (nalu_fragment_count == 0) return {};
    if (!(nalu_index < nalu_fragment_count)) return {};
    if (header_recieved.payload_size != incoming_video.size()) return {};

    auto& entry = pending_nalus[nalu_id];
    if (entry.fragment_count == 0) {
        entry.fragment_count = nalu_fragment_count;
    } else if (entry.fragment_count != nalu_fragment_count) {
        return {}; // inconsistente con los fragmentos previos de este id
    }
    entry.fragments[nalu_index] = incoming_video;
    entry.last_update = Clock::now();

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

// Abandona NALUs incompletas sin fragmentos nuevos desde hace `ttl_ms`.
uint64_t purge_stale_pending(std::map<uint32_t, PendingNalu>& pending_nalus,
                              NaluReorderBuffer& reorder_buffer,
                              Clock::time_point now, int64_t ttl_ms) {
    uint64_t abandoned = 0;
    for (auto it = pending_nalus.begin(); it != pending_nalus.end();) {
        auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.last_update).count();
        if (age > ttl_ms) {
            reorder_buffer.forget(it->first);
            it = pending_nalus.erase(it);
            ++abandoned;
        } else {
            ++it;
        }
    }
    return abandoned;
}

// Tras una resincronización: los reensamblados de la sesión anterior tienen ids
// muy por encima de los nuevos; se descartan para que no contaminen.
void purge_pending_far_above(std::map<uint32_t, PendingNalu>& pending_nalus,
                              NaluReorderBuffer& reorder_buffer,
                              uint32_t new_id, uint32_t span) {
    for (auto it = pending_nalus.begin(); it != pending_nalus.end();) {
        if (it->first > new_id + span) {
            reorder_buffer.forget(it->first);
            it = pending_nalus.erase(it);
        } else {
            ++it;
        }
    }
}

// ---------------------------------------------------------------------------
// Escritor hacia ffplay en hilo propio, con cola acotada.
// Si la cola se llena se descartan NALUs de tipo 1 (P) o 6 (SEI), nunca
// SPS/PPS/IDR.
// ---------------------------------------------------------------------------
class FfplayWriter {
public:
    FfplayWriter(int fd, size_t max_queue) : fd_(fd), max_queue_(max_queue) {
        if (fd_ >= 0) thread_ = std::thread(&FfplayWriter::run, this);
    }
    ~FfplayWriter() { stop(); }

    void push(const ByteBuffer& nalu) {
        if (fd_ < 0 || nalu.empty()) return;

        Item item;
        static const uint8_t start_code[4] = {0, 0, 0, 1};
        item.data.reserve(sizeof(start_code) + nalu.size());
        item.data.insert(item.data.end(), start_code, start_code + sizeof(start_code));
        item.data.insert(item.data.end(), nalu.begin(), nalu.end());
        item.droppable = is_droppable(nalu);

        {
            std::lock_guard<std::mutex> lock(m_);
            if (dead_) return; // ffplay ya cerró su stdin
            if (queue_.size() >= max_queue_) {
                bool freed = false;
                for (auto it = queue_.begin(); it != queue_.end(); ++it) {
                    if (it->droppable) {
                        queue_.erase(it);
                        ++dropped_;
                        freed = true;
                        break;
                    }
                }
                if (!freed && item.droppable) {
                    ++dropped_;
                    return;
                }
            }
            queue_.push_back(std::move(item));
        }
        cv_.notify_one();
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lock(m_);
            if (stopped_) return;
            stopped_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

    uint64_t dropped() const { return dropped_.load(); }

private:
    struct Item {
        ByteBuffer data;
        bool droppable = false;
    };

    static bool is_droppable(const ByteBuffer& nalu) {
        int t = nalu_type(nalu);
        return t == 1 || t == 6;
    }

    void run() {
        for (;;) {
            Item item;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return stopped_ || !queue_.empty(); });
                if (stopped_) return;
                item = std::move(queue_.front());
                queue_.pop_front();
            }
            if (!write_all(item.data)) {
                // ffplay cerró su stdin: se descarta todo lo demás.
                std::lock_guard<std::mutex> lock(m_);
                queue_.clear();
                dead_ = true;
            }
            if (dead_) {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [this] { return stopped_; });
                return;
            }
        }
    }

    bool write_all(const ByteBuffer& buf) {
        size_t off = 0;
        while (off < buf.size()) {
            ssize_t w = ::write(fd_, buf.data() + off, buf.size() - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false; // EPIPE u otro error
            }
            off += static_cast<size_t>(w);
        }
        return true;
    }

    int fd_;
    size_t max_queue_;
    std::thread thread_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    bool stopped_ = false;
    bool dead_ = false;
    std::atomic<uint64_t> dropped_{0};
};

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

    ::close(pipefd[0]);
    stdin_write_fd = pipefd[1];
    return pid;
}

} // namespace

int main() {
    std::signal(SIGINT, handle_sigint);
    std::signal(SIGTERM, handle_sigint);
    std::signal(SIGPIPE, SIG_IGN); // ffplay cerrado no debe matar el receptor

    std::unique_ptr<QuicMultipathServer> server;
    try {
        server = std::make_unique<QuicMultipathServer>(
            "0.0.0.0", quic_config::QUIC_SERVER_PORT,
            quic_config::SERVER_CERT_FILE, quic_config::SERVER_KEY_FILE);
    } catch (const std::exception& e) {
        std::cerr << "Error inicializando servidor QUIC: " << e.what() << std::endl;
        return 1;
    }

    // RECEIVER_NO_PLAY=1: sin ffplay (pruebas sin pantalla); solo se escribe a disco.
    const char* no_play_env = std::getenv("RECEIVER_NO_PLAY");
    const bool no_play = no_play_env && *no_play_env && std::string(no_play_env) != "0";
    // RECEIVER_OUTPUT: archivo H.264 de salida (default reconstructed2_quic).
    const char* out_env = std::getenv("RECEIVER_OUTPUT");
    const std::string out_path = (out_env && *out_env) ? out_env : "reconstructed2_quic";

    int ffplay_stdin_fd = -1;
    pid_t ffplay_pid = -1;
    if (!no_play) {
        try {
            ffplay_pid = launch_ffplay(ffplay_stdin_fd);
        } catch (const std::exception& e) {
            std::cerr << "Error lanzando ffplay: " << e.what() << std::endl;
            return 1;
        }
    }
    // El escritor es dueño del fd a partir de aquí (lo cierra en stop()).
    FfplayWriter ffplay_writer(ffplay_stdin_fd, quic_config::FFPLAY_QUEUE_MAX_NALUS);

    std::cout << "Escuchando QUIC en 0.0.0.0:" << quic_config::QUIC_SERVER_PORT << std::endl;

    // El video se escribe a disco a medida que llega. Antes se acumulaba TODO
    // en un std::vector en RAM y se escribía al final: memoria creciente sin
    // límite y archivo perdido si el proceso moría por una señal no capturada.
    std::ofstream outfile(out_path, std::ios::binary | std::ios::trunc);
    if (!outfile) {
        std::cerr << "Aviso: no se pudo crear " << out_path << "; solo se reproducirá." << std::endl;
    }
    auto save_nalu = [&outfile](const ByteBuffer& nalu) {
        static const uint8_t start_code[4] = {0, 0, 0, 1};
        if (!outfile) return;
        outfile.write(reinterpret_cast<const char*>(start_code), sizeof(start_code));
        outfile.write(reinterpret_cast<const char*>(nalu.data()), static_cast<std::streamsize>(nalu.size()));
    };
    std::map<uint32_t, PendingNalu> pending_nalus;
    RecieverMetrics reciever_metrics;

    NaluReorderBuffer reorder_buffer(quic_config::REORDER_WINDOW_MS,
                                     quic_config::REORDER_INFLIGHT_GRACE_MS,
                                     quic_config::REORDER_MAX_HOLD_MS);

    // Poll corto para drenar el reorder buffer con precisión de tiempo; el
    // timeout de inactividad es aparte y solo corre tras el primer datagrama.
    constexpr int POLL_TIMEOUT_MS = 20;
    constexpr int PURGE_PERIOD_MS = 100;

    auto last_activity = Clock::now();
    auto last_purge = Clock::now();
    bool received_any = false;
    bool idle_timeout = false;
    uint64_t pending_abandoned = 0;

    while (true) {
        ByteBuffer datagram;
        bool got = server->wait_for_datagram(datagram, POLL_TIMEOUT_MS);

        if (got) {
            received_any = true;
            last_activity = Clock::now();

            if (datagram.size() >= VIDEO_HEADER_SIZE) {
                VideoHeader header_recieved = VideoHeader::from_bytes(datagram.data(), datagram.size());
                ByteBuffer incoming_video(datagram.begin() + VIDEO_HEADER_SIZE, datagram.end());

                reciever_metrics.record(header_recieved, VIDEO_HEADER_SIZE, incoming_video.size());

                // Marca la NALU como "en vuelo" para que el reorder buffer no la salte.
                reorder_buffer.note_fragment(header_recieved.nalu_id);

                ByteBuffer final_nalu = extract_nalu_from_incoming_byte(header_recieved, pending_nalus, incoming_video);
                if (!final_nalu.empty()) {
                    bool resynced = reorder_buffer.push(header_recieved.nalu_id, std::move(final_nalu));
                    if (resynced) {
                        std::cout << "[receiver] Reinicio del emisor detectado (nalu_id=" << header_recieved.nalu_id
                                  << "): se resincroniza el reordenamiento." << std::endl;
                        purge_pending_far_above(pending_nalus, reorder_buffer, header_recieved.nalu_id, 32);
                    }
                }
            }
        }

        const auto now = Clock::now();

        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_purge).count() >= PURGE_PERIOD_MS) {
            pending_abandoned += purge_stale_pending(pending_nalus, reorder_buffer, now,
                                                      quic_config::PENDING_NALU_TTL_MS);
            last_purge = now;
        }

        // Se drena en CADA vuelta, haya llegado datagrama o no: así un hueco
        // se puede saltar por vencimiento aunque no lleguen más paquetes.
        std::vector<ByteBuffer> ready;
        reorder_buffer.pop_ready(ready);
        for (auto& nalu : ready) {
            ffplay_writer.push(nalu);
            save_nalu(nalu);
        }

        if (received_any) {
            auto since_last_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_activity).count();
            if (since_last_ms >= quic_config::RX_IDLE_TIMEOUT_MS) {
                idle_timeout = true;
            }
        }

        if (idle_timeout || g_stop) {
            if (idle_timeout) {
                std::cout << "Tiempo de espera agotado" << std::endl;
            } else {
                std::cout << "Interrumpido por el usuario" << std::endl;
            }

            // Ya no va a llegar nada más: se vacía el reorder buffer sin ventana.
            std::vector<ByteBuffer> remaining;
            reorder_buffer.flush_all(remaining);
            for (auto& nalu : remaining) {
                ffplay_writer.push(nalu);
                save_nalu(nalu);
            }

            std::cout << "Último paquete alcanzado, fin" << std::endl;
            reciever_metrics.summary();
            std::cout << "NALUs saltadas por timeout de reordenamiento: "
                      << reorder_buffer.skipped_count() << std::endl;
            std::cout << "NALUs descartadas por llegar tarde: "
                      << reorder_buffer.late_discarded_count() << std::endl;
            std::cout << "Resincronizaciones (reinicio del emisor): "
                      << reorder_buffer.resync_count() << std::endl;
            std::cout << "NALUs incompletas abandonadas (TTL): "
                      << pending_abandoned + pending_nalus.size() << std::endl;
            std::cout << "NALUs descartadas por ffplay atrasado: "
                      << ffplay_writer.dropped() << std::endl;
            std::cout << "Datagramas descartados en la cola de recepción: "
                      << server->dropped_datagrams() << std::endl;

            // Primero se termina ffplay (así un write bloqueado recibe EPIPE) y luego el escritor.
            if (ffplay_pid > 0) {
                kill(ffplay_pid, SIGTERM);
                int status;
                waitpid(ffplay_pid, &status, 0);
            }
            ffplay_writer.stop();

            outfile.close();
            break;
        }
    }

    server->close();
    return 0;
}
