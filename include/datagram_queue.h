#pragma once
// Cola de salida del emisor QUIC: 4 niveles de prioridad (CRITICAL..LOW),
// backpressure por NALU completa y caducidad por edad. No es thread-safe:
// QuicMultipathTransport la protege con send_mutex_.

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <vector>

#include "nalu_parser.h"          // ByteBuffer
#include "priority_classifier.h"  // Priority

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

// 0 = CRITICAL, 1 = HIGH, 2 = NORMAL, 3 = LOW
size_t priority_level(Priority p);
const char* priority_level_name(size_t level);

struct DatagramPriorityQueues {
    std::array<std::deque<QueuedDatagram>, 4> q; // 0=CRITICAL .. 3=LOW

    bool empty() const;
    size_t total_size() const;
    void push(QueuedDatagram&& d);

    // Nivel del que saldrá el siguiente datagrama (-1 si no hay nada).
    // CRITICAL siempre primero; el resto en orden de captura (nalu_id) salvo
    // que quic_config::STRICT_PRIORITY_DEQUEUE pida prioridad estricta.
    int next_level() const;
    QueuedDatagram* peek_next();
    void pop_next();

    // Quita TODOS los fragmentos encolados de una NALU en un nivel.
    size_t purge_nalu(size_t level, uint32_t nalu_id);

    // Víctima para backpressure: cabeza del nivel no vacío de MENOR
    // prioridad. false si la cola está vacía.
    bool pick_victim(size_t& level, uint32_t& nalu_id) const;

    // Quita NALUs NORMAL/LOW que superaron su edad máxima
    // (quic_config::MAX_AGE_NORMAL_MS / MAX_AGE_LOW_MS).
    void collect_expired(std::chrono::steady_clock::time_point now,
                         std::vector<DropRecord>& out);
};
