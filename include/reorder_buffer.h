#pragma once
#include <cstdint>
#include <map>
#include <chrono>
#include <vector>
#include "nalu_parser.h" // ByteBuffer

// ============================================================================
// NaluReorderBuffer
// ============================================================================
// Jitter buffer con ventana de tiempo para entregar las NALUs en el orden de
// CAPTURA (nalu_id ascendente), aunque lleguen completas fuera de orden por
// venir de paths con latencias distintas (o por la cola de salida del emisor).
//
// Reglas:
//   - Si la NALU esperada ya está lista, se entrega YA.
//   - Si falta pero hay NALUs posteriores completas, se espera `window_ms`.
//   - Pasada la ventana, el hueco se salta... SALVO que esa NALU esté EN
//     VUELO (le llegó algún fragmento hace menos de `inflight_grace_ms`): una
//     IDR grande puede tardar cientos de ms en llegar por un enlace RF lento y
//     saltarla a los 60 ms la perdería aunque venga bien. Esa espera tiene un
//     tope absoluto de `max_hold_ms`.
//   - Resincronización: si llega un nalu_id MUCHO menor que el esperado
//     (reinicio del emisor), se reinicia el buffer en vez de descartar todo
//     el video nuevo como "tardío".
//   - Arranque: el primer nalu_id visto fija el punto de partida (el receptor
//     puede arrancar con el emisor ya corriendo). Mientras no se haya entregado
//     nada, un id algo menor puede bajar ese punto (reordenamiento al inicio).
//
// No es thread-safe: un solo hilo llama push()/pop_ready()/note_fragment().

class NaluReorderBuffer {
public:
    explicit NaluReorderBuffer(uint32_t window_ms = 60,
                               uint32_t inflight_grace_ms = 120,
                               uint32_t max_hold_ms = 500)
        : window_ms_(window_ms),
          inflight_grace_ms_(inflight_grace_ms),
          max_hold_ms_(max_hold_ms) {}

    // Llamar con CADA fragmento recibido (incluso de NALUs aún incompletas).
    void note_fragment(uint32_t nalu_id);

    // La NALU se abandonó (p. ej. TTL de fragmentos pendientes): deja de contar como "en vuelo".
    void forget(uint32_t nalu_id);

    // NALU completa reensamblada. Devuelve true si provocó una resincronización
    // (el emisor se reinició): el llamador debería limpiar reensamblados viejos.
    bool push(uint32_t nalu_id, ByteBuffer data);

    // Llamar periódicamente (cada vuelta del loop, haya datagrama o no).
    void pop_ready(std::vector<ByteBuffer>& out);

    // Vacía todo sin respetar la ventana. Solo al cerrar la transmisión.
    void flush_all(std::vector<ByteBuffer>& out);

    uint64_t skipped_count() const { return skipped_count_; }
    uint64_t late_discarded_count() const { return late_discarded_count_; }
    uint64_t resync_count() const { return resync_count_; }
    size_t pending_count() const { return buffer_.size(); }

private:
    using Clock = std::chrono::steady_clock;

    struct Entry {
        ByteBuffer data;
        Clock::time_point arrival_time;
    };

    // Un id más de `kResyncGap` por debajo del esperado no puede ser un retraso
    // legítimo (ventana de decenas de ms ~ unas pocas NALUs): es un reinicio.
    static constexpr uint32_t kResyncGap = 64;

    bool hole_has_recent_activity(uint32_t head_id, Clock::time_point now) const;

    uint32_t window_ms_;
    uint32_t inflight_grace_ms_;
    uint32_t max_hold_ms_;

    bool started_ = false;
    bool delivered_any_ = false;
    uint32_t expected_next_id_ = 0;

    bool hole_active_ = false;
    Clock::time_point hole_since_{};

    uint64_t skipped_count_ = 0;
    uint64_t late_discarded_count_ = 0;
    uint64_t resync_count_ = 0;

    std::map<uint32_t, Entry> buffer_;                // ordenado por nalu_id
    std::map<uint32_t, Clock::time_point> activity_;  // último fragmento visto por NALU incompleta
};
