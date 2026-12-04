#include <gtest/gtest.h>
#include <thread>
#include "reorder_buffer.h"

using namespace std::chrono_literals;

namespace {
ByteBuffer tag(uint8_t v) { return ByteBuffer{v}; }
std::vector<uint8_t> drain(NaluReorderBuffer& rb) {
    std::vector<ByteBuffer> out;
    rb.pop_ready(out);
    std::vector<uint8_t> ids;
    for (auto& b : out) ids.push_back(b.at(0));
    return ids;
}
}

TEST(ReorderBuffer, InOrderDeliveredImmediately) {
    NaluReorderBuffer rb(20, 200, 300);
    rb.push(1, tag(1));
    rb.push(2, tag(2));
    EXPECT_EQ(drain(rb), (std::vector<uint8_t>{1, 2}));
    EXPECT_EQ(rb.pending_count(), 0u);
}

TEST(ReorderBuffer, OutOfOrderIsReordered) {
    NaluReorderBuffer rb(20, 200, 300);
    rb.push(1, tag(1));
    EXPECT_EQ(drain(rb), (std::vector<uint8_t>{1}));
    rb.push(3, tag(3));
    EXPECT_TRUE(drain(rb).empty());          // espera al 2
    rb.push(2, tag(2));
    EXPECT_EQ(drain(rb), (std::vector<uint8_t>{2, 3}));
    EXPECT_EQ(rb.skipped_count(), 0u);
}

TEST(ReorderBuffer, HoleSkippedAfterWindow) {
    NaluReorderBuffer rb(20, 200, 300);
    rb.push(1, tag(1));
    drain(rb);
    rb.push(3, tag(3));
    EXPECT_TRUE(drain(rb).empty());
    std::this_thread::sleep_for(40ms);
    EXPECT_EQ(drain(rb), (std::vector<uint8_t>{3}));
    EXPECT_EQ(rb.skipped_count(), 1u);
}

// Si llegan fragmentos de la NALU que falta, se espera más allá de la ventana
// (hasta max_hold) en vez de saltarla.
TEST(ReorderBuffer, InFlightNaluExtendsWait) {
    NaluReorderBuffer rb(20, 200, 300);
    rb.push(1, tag(1));
    drain(rb);
    rb.push(3, tag(3));
    rb.note_fragment(2);
    std::this_thread::sleep_for(50ms);
    EXPECT_TRUE(drain(rb).empty()) << "debió esperar a la NALU 2 en vuelo";
    std::this_thread::sleep_for(300ms);
    EXPECT_EQ(drain(rb), (std::vector<uint8_t>{3}));
    EXPECT_EQ(rb.skipped_count(), 1u);
}

TEST(ReorderBuffer, LateNaluDiscarded) {
    NaluReorderBuffer rb(20, 200, 300);
    rb.push(5, tag(5));
    drain(rb);
    EXPECT_FALSE(rb.push(3, tag(3)));
    EXPECT_EQ(rb.late_discarded_count(), 1u);
    EXPECT_TRUE(drain(rb).empty());
}

// Un salto hacia atrás grande (emisor reiniciado) resincroniza en vez de
// descartar todo para siempre.
TEST(ReorderBuffer, ResyncOnLargeBackwardJump) {
    NaluReorderBuffer rb(20, 200, 300);
    rb.push(1000, tag(1));
    drain(rb);
    EXPECT_TRUE(rb.push(10, tag(10)));
    EXPECT_EQ(rb.resync_count(), 1u);
    EXPECT_EQ(drain(rb), (std::vector<uint8_t>{10}));
}

TEST(ReorderBuffer, FlushDeliversEverything) {
    NaluReorderBuffer rb(1000, 1000, 1000);
    rb.push(1, tag(1));
    drain(rb);
    rb.push(4, tag(4));
    rb.push(3, tag(3));
    std::vector<ByteBuffer> out;
    rb.flush_all(out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].at(0), 3);
    EXPECT_EQ(out[1].at(0), 4);
}
