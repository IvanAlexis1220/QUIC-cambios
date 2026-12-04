#include "reorder_buffer.h"

namespace {
    using Clock = std::chrono::steady_clock;
    int64_t ms_between(Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
    }
}

void NaluReorderBuffer::note_fragment(uint32_t nalu_id) {
    if (started_ && nalu_id < expected_next_id_) {
        return; // fragmento de una NALU que ya se entregó o se dio por perdida
    }
    activity_[nalu_id] = Clock::now();
}

void NaluReorderBuffer::forget(uint32_t nalu_id) {
    activity_.erase(nalu_id);
}

bool NaluReorderBuffer::push(uint32_t nalu_id, ByteBuffer data) {
    bool resynced = false;
    activity_.erase(nalu_id); // ya está completa

    if (!started_) {
        started_ = true;
        expected_next_id_ = nalu_id;
    } else if (nalu_id < expected_next_id_) {
        const uint32_t gap = expected_next_id_ - nalu_id;
        if (!delivered_any_ && gap <= kResyncGap) {
            // Arranque: aún no se entregó nada, se puede retroceder el punto de partida.
            expected_next_id_ = nalu_id;
        } else if (gap > kResyncGap) {
            // Reinicio del emisor: los ids vuelven a empezar.
            buffer_.clear();
            activity_.clear();
            expected_next_id_ = nalu_id;
            delivered_any_ = false;
            hole_active_ = false;
            ++resync_count_;
            resynced = true;
        } else {
            // Llegó tan tarde que ese hueco ya se dio por perdido; insertarla
            // ahora desordenaría lo que ya se entregó.
            ++late_discarded_count_;
            return false;
        }
    }

    buffer_[nalu_id] = Entry{std::move(data), Clock::now()};
    return resynced;
}

bool NaluReorderBuffer::hole_has_recent_activity(uint32_t head_id, Clock::time_point now) const {
    for (auto it = activity_.lower_bound(expected_next_id_);
         it != activity_.end() && it->first < head_id; ++it) {
        if (ms_between(it->second, now) < static_cast<int64_t>(inflight_grace_ms_)) {
            return true;
        }
    }
    return false;
}

void NaluReorderBuffer::pop_ready(std::vector<ByteBuffer>& out) {
    const auto now = Clock::now();

    while (!buffer_.empty()) {
        auto it = buffer_.begin(); // el nalu_id más pequeño disponible

        if (it->first < expected_next_id_) { // defensivo
            buffer_.erase(it);
            continue;
        }

        if (it->first == expected_next_id_) {
            out.push_back(std::move(it->second.data));
            buffer_.erase(it);
            ++expected_next_id_;
            delivered_any_ = true;
            hole_active_ = false;
            continue; // puede que la siguiente también esté lista
        }

        // it->first > expected_next_id_: hay al menos un hueco.
        if (!hole_active_) {
            hole_active_ = true;
            hole_since_ = it->second.arrival_time;
        }
        const int64_t waited = ms_between(hole_since_, now);

        if (waited < static_cast<int64_t>(window_ms_)) {
            break; // aún dentro de la ventana normal
        }
        if (waited < static_cast<int64_t>(max_hold_ms_) && hole_has_recent_activity(it->first, now)) {
            break; // la NALU faltante está llegando (en vuelo): se espera
        }

        // Se da el hueco por perdido y se avanza hasta la NALU disponible.
        skipped_count_ += (it->first - expected_next_id_);
        expected_next_id_ = it->first;
        hole_active_ = false;
    }

    // Limpieza de actividad obsoleta (ids ya superados o sin novedades hace rato).
    for (auto it = activity_.begin(); it != activity_.end();) {
        if (it->first < expected_next_id_ ||
            ms_between(it->second, now) > static_cast<int64_t>(2 * max_hold_ms_ + 1000)) {
            it = activity_.erase(it);
        } else {
            ++it;
        }
    }
}

void NaluReorderBuffer::flush_all(std::vector<ByteBuffer>& out) {
    for (auto& [id, entry] : buffer_) {
        if (id > expected_next_id_) {
            skipped_count_ += (id - expected_next_id_);
        }
        out.push_back(std::move(entry.data));
        expected_next_id_ = id + 1;
    }
    buffer_.clear();
    activity_.clear();
    hole_active_ = false;
}
