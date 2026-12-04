#include "packet_scheduler.h"

void PacketScheduler::enqueue(const std::vector<NALUPacket>& packets) {
    if (packets.empty()) {
        return;
    }

    Priority priority = packets[0].priority;

    switch (priority) {
        case Priority::CRITICAL:
            criticalQueue_.push_back(packets);
            break;
        case Priority::HIGH:
            highQueue_.push_back(packets);
            break;
        case Priority::NORMAL:
            normalQueue_.push_back(packets);
            break;
        case Priority::LOW:
            lowQueue_.push_back(packets);
            break;
        default:
            normalQueue_.push_back(packets);
            break;
    }
}

std::optional<std::vector<NALUPacket>> PacketScheduler::dequeue() {
    if (!criticalQueue_.empty()) {
        auto front = std::move(criticalQueue_.front());
        criticalQueue_.pop_front();
        return front;
    }
    if (!highQueue_.empty()) {
        auto front = std::move(highQueue_.front());
        highQueue_.pop_front();
        return front;
    }
    if (!normalQueue_.empty()) {
        auto front = std::move(normalQueue_.front());
        normalQueue_.pop_front();
        return front;
    }
    if (!lowQueue_.empty()) {
        auto front = std::move(lowQueue_.front());
        lowQueue_.pop_front();
        return front;
    }
    return std::nullopt;
}

bool PacketScheduler::has_packets() const {
    return !criticalQueue_.empty() ||
           !highQueue_.empty() ||
           !normalQueue_.empty() ||
           !lowQueue_.empty();
}
