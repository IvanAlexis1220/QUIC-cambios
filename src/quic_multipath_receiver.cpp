#include "quic_multipath_receiver.h"
#include "quic_config.h"
#include "quic_logging.h"
#include <arpa/inet.h>
#include <unistd.h>
#include <cstring>
#include <stdexcept>
#include <iostream>

QuicMultipathServer::QuicMultipathServer(const std::string& listen_ip,
                                          uint16_t listen_port,
                                          const std::string& cert_file,
                                          const std::string& key_file) {
    uint64_t current_time = picoquic_current_time();

    quic_ = picoquic_create(
        /* max_nb_connections */ 8,
        cert_file.c_str(),
        key_file.c_str(),
        /* cert_root_file_name */ nullptr,
        quic_config::ALPN,
        &QuicMultipathServer::picoquic_callback_trampoline,
        this,
        /* cnx_id_callback */ nullptr,
        /* cnx_id_callback_data */ nullptr,
        /* reset_seed */ nullptr,
        current_time,
        /* p_simulated_time */ nullptr,
        /* ticket_file_name */ nullptr,
        /* ticket_encryption_key */ nullptr,
        /* ticket_encryption_key_length */ 0);

    if (quic_ == nullptr) {
        throw std::runtime_error(
            "No se pudo crear el contexto picoquic (servidor). "
            "Revisa que cert_file/key_file existan: " + cert_file + " / " + key_file);
    }

    apply_quic_logging(quic_, "QuicMultipathServer");

    if (quic_config::ENABLE_MULTIPATH) {
        picoquic_set_default_multipath_option(quic_, 1);
    }

    // RFC 9221: cada extremo anuncia el tamaño máximo de DATAGRAM que ACEPTA
    // RECIBIR. El cliente lo anuncia; el servidor TAMBIÉN debe hacerlo, si no el
    // emisor no puede enviarle datagramas.
    {
        picoquic_tp_t tp = *picoquic_get_default_tp(quic_);
        tp.max_datagram_frame_size = PICOQUIC_MAX_PACKET_SIZE;
        // Igual que el emisor: nada mayor que la MTU del TUN (ver quic_config.h).
        tp.max_packet_size = quic_config::QUIC_MAX_UDP_PAYLOAD;
        picoquic_set_default_tp(quic_, &tp);
    }
    if (quic_config::QUIC_USE_BBR) {
        // El receptor también envía (ACKs); el CC de cada lado es independiente.
        picoquic_set_default_congestion_algorithm_by_name(quic_, "bbr");
    }

    socket_fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (socket_fd_ < 0) {
        picoquic_free(quic_);
        throw std::runtime_error("No se pudo crear el socket UDP del servidor QUIC");
    }
    {
        // DF: que un paquete mayor que la MTU del TUN falle en vez de fragmentarse en IP.
        int pmtu = IP_PMTUDISC_DO;
        if (setsockopt(socket_fd_, IPPROTO_IP, IP_MTU_DISCOVER, &pmtu, sizeof(pmtu)) < 0) {
            std::cerr << "[QuicMultipathServer] Aviso: no se pudo activar DF." << std::endl;
        }
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(listen_port);
    if (listen_ip.empty() || listen_ip == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (inet_pton(AF_INET, listen_ip.c_str(), &addr.sin_addr) != 1) {
        ::close(socket_fd_);
        picoquic_free(quic_);
        throw std::runtime_error("IP de escucha inválida: " + listen_ip);
    }

    if (bind(socket_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(socket_fd_);
        picoquic_free(quic_);
        throw std::runtime_error("No se pudo hacer bind del socket QUIC en puerto " + std::to_string(listen_port));
    }

    net_thread_ = std::thread(&QuicMultipathServer::network_thread_main, this);
}

QuicMultipathServer::~QuicMultipathServer() {
    close();
}

bool QuicMultipathServer::wait_for_datagram(ByteBuffer& out, int timeout_ms) {
    std::unique_lock<std::mutex> lock(queue_mutex_);
    bool got = queue_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                                   [this] { return !received_datagrams_.empty() || stop_.load(); });
    if (!got || received_datagrams_.empty()) {
        return false;
    }
    out = std::move(received_datagrams_.front());
    received_datagrams_.pop_front();
    return true;
}

void QuicMultipathServer::network_thread_main() {
    uint8_t recv_buf[2048];

    while (!stop_.load()) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(socket_fd_, &read_fds);

        uint64_t current_time = picoquic_current_time();
        int64_t wake_delay = picoquic_get_next_wake_delay(quic_, current_time, 100000);
        if (wake_delay < 1000) wake_delay = 1000;

        timeval tv{};
        tv.tv_sec = wake_delay / 1000000;
        tv.tv_usec = wake_delay % 1000000;

        int ready = select(socket_fd_ + 1, &read_fds, nullptr, nullptr, &tv);

        if (ready > 0 && FD_ISSET(socket_fd_, &read_fds)) {
            sockaddr_storage from{};
            socklen_t from_len = sizeof(from);
            ssize_t n = recvfrom(socket_fd_, recv_buf, sizeof(recv_buf), 0,
                                  reinterpret_cast<sockaddr*>(&from), &from_len);
            if (n > 0) {
                sockaddr_storage local_addr{};
                socklen_t local_len = sizeof(local_addr);
                getsockname(socket_fd_, reinterpret_cast<sockaddr*>(&local_addr), &local_len);

                picoquic_incoming_packet(quic_, recv_buf, static_cast<size_t>(n),
                                          reinterpret_cast<struct sockaddr*>(&from),
                                          reinterpret_cast<struct sockaddr*>(&local_addr),
                                          /* if_index */ 0, /* ecn */ 0,
                                          picoquic_current_time());
            }
        }

        drain_outgoing();
    }

    queue_cv_.notify_all();
}

void QuicMultipathServer::drain_outgoing() {
    uint8_t send_buf[2048];
    for (;;) {
        size_t send_length = 0;
        sockaddr_storage addr_to{};
        sockaddr_storage addr_from{};
        int if_index = 0;
        picoquic_connection_id_t log_cid{};
        picoquic_cnx_t* last_cnx = nullptr;

        // send_msg_size = nullptr: un paquete QUIC por sendto (sin GSO/coalescencia
        // de segmentos), que es lo que se envía después.
        int ret = picoquic_prepare_next_packet_ex(
            quic_, picoquic_current_time(),
            send_buf, sizeof(send_buf), &send_length,
            &addr_to, &addr_from, &if_index,
            &log_cid, &last_cnx, nullptr);

        if (ret != 0 || send_length == 0) {
            break;
        }

        socklen_t addr_len = (addr_to.ss_family == AF_INET) ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
        sendto(socket_fd_, send_buf, send_length, 0,
               reinterpret_cast<sockaddr*>(&addr_to), addr_len);
    }
}

int QuicMultipathServer::picoquic_callback_trampoline(picoquic_cnx_t* cnx,
                                                        uint64_t stream_id,
                                                        uint8_t* bytes,
                                                        size_t length,
                                                        picoquic_call_back_event_t event,
                                                        void* callback_ctx,
                                                        void* v_stream_ctx) {
    auto* self = static_cast<QuicMultipathServer*>(callback_ctx);
    if (self == nullptr) return 0;
    return self->on_picoquic_event(cnx, stream_id, bytes, length, event, v_stream_ctx);
}

int QuicMultipathServer::on_picoquic_event(picoquic_cnx_t* cnx,
                                            uint64_t stream_id,
                                            uint8_t* bytes,
                                            size_t length,
                                            picoquic_call_back_event_t event,
                                            void* v_stream_ctx) {
    (void)stream_id;
    (void)v_stream_ctx;

    switch (event) {
        case picoquic_callback_datagram: {
            // "bytes"/"length" aquí sí son los datos recibidos (no un buffer
            // de escritura como en el caso del emisor): es la recepción real
            // del datagrama QUIC, con el mismo layout que udp_transport.cpp
            // (VideoHeader 24 bytes + payload).
            ByteBuffer datagram(bytes, bytes + length);
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                // Cola acotada: si el hilo principal se atrasa (ffplay, disco)
                // antes crecía sin límite. Se descarta lo más viejo: en video en
                // vivo lo reciente vale más.
                if (received_datagrams_.size() >= quic_config::RX_DATAGRAM_QUEUE_MAX) {
                    received_datagrams_.pop_front();
                    dropped_datagrams_.fetch_add(1);
                }
                received_datagrams_.push_back(std::move(datagram));
            }
            queue_cv_.notify_one();
            break;
        }

        case picoquic_callback_ready:
            has_active_cnx_.store(true);
            std::cout << "[QuicMultipathServer] Cliente conectado (handshake QUIC listo)."
                      << std::endl;
            break;

        case picoquic_callback_close:
        case picoquic_callback_application_close:
        case picoquic_callback_stateless_reset:
            has_active_cnx_.store(false);
            std::cout << "[QuicMultipathServer] Cliente desconectado." << std::endl;
            break;

        case picoquic_callback_path_available:
        case picoquic_callback_path_suspended:
        case picoquic_callback_path_deleted:
        case picoquic_callback_path_quality_changed:
            // Ganchos disponibles si se quiere loguear eventos de path en el
            // receptor (ej. para confirmar en logs cuándo el segundo path
            // del emisor quedó validado).
            break;

        default:
            break;
    }

    (void)cnx;
    return 0;
}

void QuicMultipathServer::close() {
    if (stop_.exchange(true)) {
        return;
    }
    if (net_thread_.joinable()) {
        net_thread_.join();
    }
    if (quic_ != nullptr) {
        picoquic_free(quic_);
        quic_ = nullptr;
    }
    if (socket_fd_ >= 0) {
        ::close(socket_fd_);
        socket_fd_ = -1;
    }
}
