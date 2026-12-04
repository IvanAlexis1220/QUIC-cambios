#pragma once
#include "transport.h"
#include "video_header.h"
#include "priority_classifier.h"
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <set>
#include <array>
#include <vector>
#include <chrono>
#include <cstdint>
#include <netinet/in.h>
#include <sys/socket.h>

extern "C" {
#include <picoquic.h>
}

// ============================================================================
// QuicMultipathTransport
// ============================================================================
// Estado actual: un solo enlace RF (una bladeRF por nodo). El multipath está
// DESACTIVADO por defecto (quic_config::ENABLE_MULTIPATH = false) pero toda la
// lógica está lista: al activarlo y tener un segundo enlace, el cambio de path
// es manual con set_active_path() (teclas 1/2/3) y luego puede ser automático.
//
// DISEÑO DE LA COLA DE SALIDA
//   * UNA sola cola con 4 niveles (CRITICAL/HIGH/NORMAL/LOW). Antes había una
//     por path, pero picoquic no dice a qué path va el datagrama que pide en
//     prepare_datagram, así que esa separación no tenía efecto real. El path
//     lo decide picoquic con el estado available/backup + mark_datagram_ready.
//   * Orden de salida: CRITICAL primero; el resto en orden de captura (ver
//     quic_config::STRICT_PRIORITY_DEQUEUE).
//   * Backpressure y caducidad actúan sobre NALUs COMPLETAS: un fragmento
//     suelto de una NALU a la que le faltan otros es inútil en el receptor.
//
// HILOS
//   quic_mutex_ protege TODA llamada a picoquic (hilo de red, send_packet,
//   set_active_path, close). send_mutex_ protege solo la cola. Orden de
//   bloqueo permitido: quic_mutex_ -> send_mutex_ (el callback de picoquic
//   corre con quic_mutex_ tomado). Nunca al revés.

class QuicMultipathTransport : public Transport {
public:
    struct PathEndpoint {
        std::string local_ip;     // IP de la interfaz local, ej. "10.10.1.1"
        std::string device_name;  // ej. "rf0" / "rf1" (TUN del módem SDR)
        uint16_t local_port = 0;  // 0 = que el kernel asigne el puerto
    };

    enum class ActivePath { PRIMARY, SECONDARY, BOTH };

    QuicMultipathTransport(const std::string& server_ip,
                            uint16_t server_port,
                            const PathEndpoint& primary_path,
                            const PathEndpoint& secondary_path);
    ~QuicMultipathTransport() override;

    // --- Interfaz Transport ---
    // Devuelve el tamaño de aplicación enviado (header+payload), o -1 si el
    // paquete se descartó (conexión cerrada, demasiado grande, NALU descartada
    // por congestión).
    int send_packet(const NALUPacket& packet) override;
    void close() override;

    void send_single_header(const VideoHeader& header);

    // --- Control de path (manual hoy, automático mañana) ---
    // Si el multipath no está habilitado, SECONDARY/BOTH se ignoran con aviso.
    void set_active_path(ActivePath which);
    ActivePath active_path() const { return active_path_.load(); }
    bool multipath_enabled() const { return secondary_enabled_; }

    bool wait_ready(int timeout_ms);
    bool is_ready() const { return is_ready_.load(); }
    bool connection_alive() const { return cnx_alive_.load(); }
    bool secondary_path_confirmed() const { return secondary_path_id_.load() != UINT64_MAX; }

    // --- Diagnóstico de la cola ---
    uint64_t dropped_nalus(Priority p) const;
    uint64_t dropped_low_count() const { return dropped_nalus(Priority::LOW); }
    uint64_t dropped_normal_count() const { return dropped_nalus(Priority::NORMAL); }
    uint64_t dropped_high_count() const { return dropped_nalus(Priority::HIGH); }
    uint64_t dropped_critical_count() const { return dropped_nalus(Priority::CRITICAL); }
    uint64_t dropped_packets_total() const { return dropped_packets_total_.load(); }
    void print_queue_stats() const;

private:
    struct QueuedDatagram {
        ByteBuffer data;
        uint32_t nalu_id = 0;
        Priority priority = Priority::NORMAL;
        std::chrono::steady_clock::time_point enqueued;
    };

    struct DropRecord {
        size_t level;
        uint32_t nalu_id;
        size_t packets;
    };

    // Cola de salida con 4 niveles. No es thread-safe: se protege con
    // send_mutex_ desde afuera.
    struct PriorityQueues {
        std::array<std::deque<QueuedDatagram>, 4> q; // 0=CRITICAL .. 3=LOW

        bool empty() const;
        size_t total_size() const;
        void push(QueuedDatagram&& d);

        // Nivel del que saldrá el siguiente datagrama (-1 si no hay nada).
        int next_level() const;
        QueuedDatagram* peek_next();
        void pop_next();

        // Quita TODOS los fragmentos encolados de una NALU en un nivel.
        size_t purge_nalu(size_t level, uint32_t nalu_id);

        // Víctima para backpressure: cabeza del nivel no vacío de MENOR
        // prioridad. false si la cola está vacía.
        bool pick_victim(size_t& level, uint32_t& nalu_id) const;

        // Quita NALUs NORMAL/LOW que superaron su edad máxima.
        void collect_expired(std::chrono::steady_clock::time_point now,
                             std::vector<DropRecord>& out);
    };

    // --- Hilo de red ---
    void network_thread_main();
    void service_socket(int fd, const PathEndpoint& ep, uint16_t port, int if_index); // requiere quic_mutex_
    void drain_outgoing();                                                           // requiere quic_mutex_
    void try_resolve_secondary_path_id();                                            // requiere quic_mutex_
    void apply_path_status_nolock();                                                 // requiere quic_mutex_
    int select_send_fd(int if_index, const sockaddr_storage& addr_from) const;
    void set_ready();
    void wake_net_thread();

    // Marca datagramas listos en los paths que correspondan y despierta al hilo de red.
    void kick_sender();
    void mark_datagram_ready();

    // Requieren send_mutex_
    void record_drop_locked(size_t level, uint32_t nalu_id, size_t packets);
    void expire_locked(std::chrono::steady_clock::time_point now);

    bool open_bound_socket(const PathEndpoint& ep, int& out_fd, uint16_t& actual_port);
    void warn_if_mtu_too_small(const PathEndpoint& ep) const;

    static void picoquic_datagram_wire(const NALUPacket& packet, ByteBuffer& out);

    static int picoquic_callback_trampoline(picoquic_cnx_t* cnx,
                                             uint64_t stream_id,
                                             uint8_t* bytes,
                                             size_t length,
                                             picoquic_call_back_event_t event,
                                             void* callback_ctx,
                                             void* v_stream_ctx);
    int on_picoquic_event(picoquic_cnx_t* cnx,
                           uint64_t stream_id,
                           uint8_t* bytes,
                           size_t length,
                           picoquic_call_back_event_t event,
                           void* v_stream_ctx);

    picoquic_quic_t* quic_ = nullptr;
    picoquic_cnx_t* cnx_ = nullptr;
    sockaddr_storage server_addr_{};

    PathEndpoint primary_ep_;
    PathEndpoint secondary_ep_;
    int primary_fd_ = -1;
    int secondary_fd_ = -1;
    int wake_fd_ = -1; // eventfd para despertar el select del hilo de red
    int primary_if_index_ = 0;
    int secondary_if_index_ = 0;
    uint16_t primary_port_ = 0;
    uint16_t secondary_port_ = 0;

    bool secondary_enabled_ = false; // ENABLE_MULTIPATH && hay endpoint secundario
    bool probe_started_ = false;     // solo el hilo de red (bajo quic_mutex_)
    std::chrono::steady_clock::time_point last_resolve_attempt_{};

    static constexpr uint64_t kPrimaryPathId = 0;
    std::atomic<uint64_t> secondary_path_id_{UINT64_MAX};

    std::atomic<bool> stop_{false};
    std::atomic<bool> closed_{false};
    std::atomic<bool> is_ready_{false};
    std::atomic<bool> cnx_alive_{false};
    std::thread net_thread_;
    std::mutex ready_mutex_;
    std::condition_variable ready_cv_;

    std::mutex quic_mutex_;  // toda llamada a picoquic
    std::mutex send_mutex_;  // cola de salida y set de NALUs descartadas
    PriorityQueues pending_;
    std::set<uint32_t> dropped_nalu_ids_; // para rechazar fragmentos tardíos de NALUs ya descartadas

    std::array<std::atomic<uint64_t>, 4> dropped_nalus_by_level_;
    std::atomic<uint64_t> dropped_packets_total_{0};

    std::atomic<ActivePath> active_path_{ActivePath::PRIMARY};
};
