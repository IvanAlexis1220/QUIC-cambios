#pragma once
#include "nalu_parser.h" // ByteBuffer
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <netinet/in.h>

extern "C" {
#include <picoquic.h>
}

// ============================================================================
// QuicMultipathServer (Fase 2, lado receptor)
// ============================================================================
// A diferencia del cliente (QuicMultipathTransport), el lado servidor NO
// necesita dos sockets físicos: aunque el emisor use dos interfaces (WiFi y
// USB-C tethering), ambos paths le llegan al MISMO socket UDP del servidor
// (mismo IP:puerto público). picoquic distingue los paths por la tupla
// (IP:puerto origen) + connection ID, no por interfaz local del servidor.
//
// Esta clase envuelve un picoquic_quic_t en modo servidor y expone una cola
// thread-safe de datagramas recibidos (header VideoHeader + payload, mismo
// formato que udp_transport.cpp), para que receiver_nalu_quic.cpp pueda
// hacer básicamente el mismo bucle que receiver_nalu.cpp pero sacando los
// datos de aquí en vez de recvfrom() directo.

class QuicMultipathServer {
public:
    QuicMultipathServer(const std::string& listen_ip,
                         uint16_t listen_port,
                         const std::string& cert_file,
                         const std::string& key_file);
    ~QuicMultipathServer();

    // Devuelve true y llena `out` si había un datagrama disponible.
    // Bloquea hasta `timeout_ms` si la cola está vacía (para poder
    // replicar el `SO_RCVTIMEO` de 5s que usaba receiver_nalu.cpp).
    bool wait_for_datagram(ByteBuffer& out, int timeout_ms);

    void close();
    bool has_client() const { return has_active_cnx_.load(); }
    uint64_t dropped_datagrams() const { return dropped_datagrams_.load(); }

private:
    void network_thread_main();
    void drain_outgoing();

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
    int socket_fd_ = -1;

    std::atomic<bool> stop_{false};
    std::atomic<bool> has_active_cnx_{false};
    std::atomic<uint64_t> dropped_datagrams_{0};
    std::thread net_thread_;

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<ByteBuffer> received_datagrams_;
};
