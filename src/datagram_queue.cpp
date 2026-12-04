#include "datagram_queue.h"
#include "quic_config.h"
#include <algorithm>

using Clock = std::chrono::steady_clock;

namespace {
    int64_t age_ms(Clock::time_point since, Clock::time_point now) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - since).count();
    }
    size_t level_of(Priority p) { return priority_level(p); }
}

size_t priority_level(Priority p) {
    switch (p) {
        case Priority::CRITICAL: return 0;
        case Priority::HIGH:     return 1;
        case Priority::NORMAL:   return 2;
        case Priority::LOW:      return 3;
    }
    return 2;
}

const char* priority_level_name(size_t level) {
    static const char* names[4] = {"CRITICAL", "HIGH", "NORMAL", "LOW"};
    return level < 4 ? names[level] : "?";
}

// ---------------------------------------------------------------------------
// DatagramPriorityQueues
// ---------------------------------------------------------------------------

bool DatagramPriorityQueues::empty() const {
    for (const auto& d : q) if (!d.empty()) return false;
    return true;
}

size_t DatagramPriorityQueues::total_size() const {
    size_t n = 0;
    for (const auto& d : q) n += d.size();
    return n;
}

void DatagramPriorityQueues::push(QueuedDatagram&& d) {
    q[level_of(d.priority)].push_back(std::move(d));
}

int DatagramPriorityQueues::next_level() const {
    // SPS/PPS (CRITICAL) siempre primero: son diminutos y sin ellos nada decodifica.
    if (!q[0].empty()) return 0;

    if (quic_config::STRICT_PRIORITY_DEQUEUE) {
        for (int i = 1; i < 4; ++i) if (!q[i].empty()) return i;
        return -1;
    }

    // Orden de captura: la cabeza con menor nalu_id entre HIGH/NORMAL/LOW.
    // Los fragmentos de una NALU están contiguos en su nivel, así que una NALU
    // en curso se termina antes de pasar a la siguiente.
    int best = -1;
    uint32_t best_id = 0;
    for (int i = 1; i < 4; ++i) {
        if (q[i].empty()) continue;
        uint32_t id = q[i].front().nalu_id;
        if (best < 0 || id < best_id) {
            best = i;
            best_id = id;
        }
    }
    return best;
}

QueuedDatagram* DatagramPriorityQueues::peek_next() {
    int l = next_level();
    return (l < 0) ? nullptr : &q[static_cast<size_t>(l)].front();
}

void DatagramPriorityQueues::pop_next() {
    int l = next_level();
    if (l >= 0) q[static_cast<size_t>(l)].pop_front();
}

size_t DatagramPriorityQueues::purge_nalu(size_t level, uint32_t nalu_id) {
    auto& dq = q[level];
    const size_t before = dq.size();
    dq.erase(std::remove_if(dq.begin(), dq.end(),
                            [nalu_id](const QueuedDatagram& d) { return d.nalu_id == nalu_id; }),
             dq.end());
    return before - dq.size();
}

bool DatagramPriorityQueues::pick_victim(size_t& level, uint32_t& nalu_id) const {
    for (int i = 3; i >= 0; --i) {
        if (!q[static_cast<size_t>(i)].empty()) {
            level = static_cast<size_t>(i);
            nalu_id = q[static_cast<size_t>(i)].front().nalu_id;
            return true;
        }
    }
    return false;
}

void DatagramPriorityQueues::collect_expired(Clock::time_point now,
                                                              std::vector<DropRecord>& out) {
    struct Limit { size_t level; uint32_t ms; };
    const Limit limits[2] = {
        {2, quic_config::MAX_AGE_NORMAL_MS},
        {3, quic_config::MAX_AGE_LOW_MS},
    };
    for (const auto& lim : limits) {
        if (lim.ms == 0) continue;
        auto& dq = q[lim.level];
        while (!dq.empty() && age_ms(dq.front().enqueued, now) > static_cast<int64_t>(lim.ms)) {
            uint32_t id = dq.front().nalu_id;
            size_t removed = purge_nalu(lim.level, id);
            out.push_back({lim.level, id, removed});
        }
    }
}

