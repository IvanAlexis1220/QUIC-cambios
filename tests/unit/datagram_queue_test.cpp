#include <gtest/gtest.h>
#include "datagram_queue.h"

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {
QueuedDatagram dg(uint32_t id, Priority p, Clock::time_point t = Clock::now()) {
    QueuedDatagram d;
    d.data = ByteBuffer{static_cast<uint8_t>(id)};
    d.nalu_id = id;
    d.priority = p;
    d.enqueued = t;
    return d;
}
}

TEST(DatagramQueue, PriorityLevels) {
    EXPECT_EQ(priority_level(Priority::CRITICAL), 0u);
    EXPECT_EQ(priority_level(Priority::LOW), 3u);
}

TEST(DatagramQueue, CriticalFirstThenCaptureOrder) {
    DatagramPriorityQueues q;
    q.push(dg(5, Priority::LOW));
    q.push(dg(3, Priority::NORMAL));
    q.push(dg(4, Priority::HIGH));
    q.push(dg(9, Priority::CRITICAL));
    EXPECT_EQ(q.total_size(), 4u);

    std::vector<uint32_t> order;
    while (!q.empty()) {
        order.push_back(q.peek_next()->nalu_id);
        q.pop_next();
    }
    // CRITICAL siempre primero; el resto por orden de captura (nalu_id).
    EXPECT_EQ(order, (std::vector<uint32_t>{9, 3, 4, 5}));
    EXPECT_EQ(q.peek_next(), nullptr);
}

TEST(DatagramQueue, FragmentsOfOneNaluStayContiguous) {
    DatagramPriorityQueues q;
    for (int i = 0; i < 3; ++i) q.push(dg(10, Priority::NORMAL));
    q.push(dg(11, Priority::HIGH));
    std::vector<uint32_t> order;
    while (!q.empty()) { order.push_back(q.peek_next()->nalu_id); q.pop_next(); }
    EXPECT_EQ(order, (std::vector<uint32_t>{10, 10, 10, 11}));
}

TEST(DatagramQueue, VictimIsLowestPriorityHeadAndPurgeRemovesWholeNalu) {
    DatagramPriorityQueues q;
    q.push(dg(1, Priority::CRITICAL));
    q.push(dg(2, Priority::NORMAL));
    q.push(dg(2, Priority::NORMAL));
    q.push(dg(3, Priority::NORMAL));
    size_t level = 99; uint32_t id = 0;
    ASSERT_TRUE(q.pick_victim(level, id));
    EXPECT_EQ(level, 2u);
    EXPECT_EQ(id, 2u);
    EXPECT_EQ(q.purge_nalu(level, id), 2u);
    EXPECT_EQ(q.total_size(), 2u);

    DatagramPriorityQueues empty;
    EXPECT_FALSE(empty.pick_victim(level, id));
}

TEST(DatagramQueue, ExpiredNormalAndLowDroppedButNotCritical) {
    DatagramPriorityQueues q;
    const auto now = Clock::now();
    q.push(dg(1, Priority::CRITICAL, now - 5s));
    q.push(dg(2, Priority::HIGH, now - 5s));
    q.push(dg(3, Priority::NORMAL, now - 5s));
    q.push(dg(3, Priority::NORMAL, now - 5s));
    q.push(dg(4, Priority::NORMAL, now));
    q.push(dg(5, Priority::LOW, now - 5s));
    std::vector<DropRecord> drops;
    q.collect_expired(now, drops);
    ASSERT_EQ(drops.size(), 2u);
    size_t dropped = 0;
    for (const auto& d : drops) dropped += d.packets;
    EXPECT_EQ(dropped, 3u);
    EXPECT_EQ(q.total_size(), 3u);   // CRITICAL, HIGH y la NORMAL reciente
}
