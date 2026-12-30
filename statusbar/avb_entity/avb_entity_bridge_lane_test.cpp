// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// BridgeLane tests: packets handed in one channel at a time, released at their presentation
// time, handed out a tick at a time, with the slips of an input on another clock counted.
// Pure: no sockets, no threads, no clock but the times the tests give.

#include "statusbar/avb_entity/avb_entity_bridge_lane.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

constexpr size_t CH = BridgeLane::CHANNELS;
constexpr int64_t PACKET_NS = 125'000;  // 12 frames at 96 kHz
constexpr size_t FRAMES = 12;

/// The sample of channel @p ch, frame @p frame of packet @p packet: distinct for each.
auto sample(int64_t const packet, size_t const frame, size_t const ch) -> float
{
    return static_cast<float>((packet * 1000) + static_cast<int64_t>(frame * 10) + static_cast<int64_t>(ch));
}

/// How a test hands the lane its times: as the presentation time and the time point they are, or
/// as the counts of nanoseconds a caller may hold instead.
enum class Hand : uint8_t
{
    typed,
    counts
};

/// Packet @p packet of @p channels channels, presented at @p pts_ns, as the listener hands it.
void send_packet(
    BridgeLane& lane,
    int64_t const packet,
    size_t const channels,
    int64_t const pts_ns,
    size_t const frames = FRAMES,
    Hand const hand = Hand::typed)
{
    for (size_t ch = 0; ch < channels; ++ch) {
        std::vector<float> s(frames);
        for (size_t i = 0; i < frames; ++i) {
            s[i] = sample(packet, i, ch);
        }
        if (hand == Hand::typed) {
            lane.on_channel(static_cast<uint8_t>(ch), s, avtp::Nanoseconds{pts_ns});
        } else {
            lane.on_channel(static_cast<uint8_t>(ch), s, pts_ns);
        }
    }
}

/// A tick of @p frames at @p now_ns.
auto pull(BridgeLane& lane, size_t const frames, int64_t const now_ns, Hand const hand = Hand::typed) -> std::vector<float>
{
    std::vector<float> out(frames * CH, -1.0F);
    if (hand == Hand::typed) {
        lane.pull(out, frames, MediaGptpClock::from_ns(now_ns));
    } else {
        lane.pull(out, frames, static_cast<uint64_t>(now_ns));
    }
    return out;
}

constexpr int64_t T0 = 1'000'000'000;

}  // namespace

// A packet is queued when the next one begins, released when its presentation time comes, and
// handed out interleaved, channel by channel, in order.
TEST(bridge_lane, a_packet_comes_out_at_its_presentation_time_interleaved)
{
    BridgeLane lane{};
    send_packet(lane, 0, CH, T0);
    send_packet(lane, 1, CH, T0 + PACKET_NS);  // begins packet 1, queues packet 0
    auto early = pull(lane, FRAMES, T0 - 1);
    EXPECT_TRUE((early[0] == 0.0F) && (early[(FRAMES * CH) - 1] == 0.0F));  // not due: silence
    EXPECT_EQ(lane.underruns(), 0U);                                        // and not a slip: nothing was due
    auto due = pull(lane, FRAMES, T0);
    for (size_t i = 0; i < FRAMES; ++i) {
        for (size_t ch = 0; ch < CH; ++ch) {
            EXPECT_TRUE(due[(i * CH) + ch] == sample(0, i, ch));
        }
    }
}

// An input of fewer channels fills the first lanes; the others are silent.
TEST(bridge_lane, an_input_of_two_channels_fills_two_lanes_and_leaves_six_silent)
{
    BridgeLane lane{};
    send_packet(lane, 0, 2, T0);
    send_packet(lane, 1, 2, T0 + PACKET_NS);
    auto out = pull(lane, FRAMES, T0);
    for (size_t i = 0; i < FRAMES; ++i) {
        EXPECT_TRUE(out[(i * CH) + 0] == sample(0, i, 0));
        EXPECT_TRUE(out[(i * CH) + 1] == sample(0, i, 1));
        for (size_t ch = 2; ch < CH; ++ch) {
            EXPECT_TRUE(out[(i * CH) + ch] == 0.0F);
        }
    }
}

// Ticks that do not fall on packet boundaries still hand out every frame once, in order.
TEST(bridge_lane, ticks_of_other_sizes_hand_out_every_frame_once_in_order)
{
    BridgeLane lane{};
    for (int64_t p = 0; p < 9; ++p) {
        send_packet(lane, p, CH, T0 + (p * PACKET_NS));
    }
    std::vector<float> channel0;
    int64_t now = T0;
    for (size_t const frames : {11U, 13U, 12U, 11U, 13U, 12U, 11U, 13U}) {
        auto out = pull(lane, frames, now);
        for (size_t i = 0; i < frames; ++i) {
            channel0.push_back(out[i * CH]);
        }
        now += PACKET_NS;
    }
    EXPECT_EQ(channel0.size(), 96U);
    for (size_t k = 0; k < channel0.size(); ++k) {
        EXPECT_TRUE(channel0[k] == sample(static_cast<int64_t>(k / FRAMES), k % FRAMES, 0));
    }
    EXPECT_EQ(lane.underruns(), 0U);
    EXPECT_EQ(lane.overruns(), 0U);
}

// An input on a slower clock leaves a tick short now and then: the rest is silence and a slip is
// counted. With no stream arriving the output is silence and nothing is counted.
TEST(bridge_lane, a_tick_left_short_while_a_stream_arrives_is_an_underrun_and_none_while_idle)
{
    BridgeLane idle{};
    auto silent = pull(idle, FRAMES, T0);
    EXPECT_TRUE((silent[0] == 0.0F) && (silent[(FRAMES * CH) - 1] == 0.0F));
    EXPECT_EQ(idle.underruns(), 0U);

    BridgeLane lane{};
    send_packet(lane, 0, CH, T0, 10);  // ten frames where the tick takes twelve
    send_packet(lane, 1, CH, T0 + PACKET_NS);
    auto out = pull(lane, FRAMES, T0);
    EXPECT_TRUE(out[9 * CH] == sample(0, 9, 0));
    EXPECT_TRUE((out[10 * CH] == 0.0F) && (out[(FRAMES * CH) - 1] == 0.0F));
    EXPECT_EQ(lane.underruns(), 1U);
    EXPECT_EQ(lane.underrun_frames(), 2U);
}

// An input on a faster clock leaves more and more waiting: past max_fill_frames the oldest are
// dropped down to it, and each such tick is counted.
TEST(bridge_lane, frames_piling_up_past_the_fill_limit_are_an_overrun)
{
    BridgeLane lane{BridgeLane::Config{.max_fill_frames = 24}};
    for (int64_t p = 0; p < 6; ++p) {
        send_packet(lane, p, CH, T0 + (p * PACKET_NS), 14);  // fourteen frames a packet, twelve a tick
    }
    int64_t now = T0;
    for (int i = 0; i < 4; ++i, now += PACKET_NS) {
        (void)pull(lane, FRAMES, now);
    }
    EXPECT_EQ(lane.overruns(), 0U);  // eight frames waiting, under the limit
    EXPECT_TRUE(lane.fill_frames() == 8U);
    (void)pull(lane, 2, now);  // a short tick: 8 + 14 - 2 = 20, still under
    EXPECT_EQ(lane.overruns(), 0U);
    BridgeLane tight{BridgeLane::Config{.max_fill_frames = 4}};
    for (int64_t p = 0; p < 3; ++p) {
        send_packet(tight, p, CH, T0 + (p * PACKET_NS), 14);
    }
    (void)pull(tight, FRAMES, T0);              // 14 in, 12 out, 2 waiting
    (void)pull(tight, FRAMES, T0 + PACKET_NS);  // 2 + 14 - 12 = 4 waiting: at the limit
    EXPECT_EQ(tight.overruns(), 0U);
    (void)pull(tight, 6, T0 + (2 * PACKET_NS));  // nothing more due: 4 - 4 = 0
    EXPECT_EQ(tight.overruns(), 0U);
    BridgeLane piled{BridgeLane::Config{.max_fill_frames = 4}};
    for (int64_t p = 0; p < 4; ++p) {
        send_packet(piled, p, CH, T0, 14);  // three packets all due at once
    }
    (void)pull(piled, FRAMES, T0);  // 42 in, 12 out, 30 waiting: 26 dropped
    EXPECT_EQ(piled.overruns(), 1U);
    EXPECT_EQ(piled.overrun_frames(), 26U);
    EXPECT_TRUE(piled.fill_frames() == 4U);
}

// A pipe with no room drops the block and counts it; once drained it takes blocks again.
TEST(bridge_lane, a_block_with_no_room_in_the_pipe_is_dropped_and_counted)
{
    BridgeLane lane{};
    int64_t p = 0;
    for (; p < (static_cast<int64_t>(BridgeLane::PIPE_CAPACITY) + 6); ++p) {
        send_packet(lane, p, CH, T0 + (p * PACKET_NS));
    }
    uint64_t const dropped = lane.blocks_dropped();
    EXPECT_TRUE(dropped >= 5U);
    (void)pull(lane, BridgeLane::FIFO_FRAMES, T0 + (p * PACKET_NS));  // everything due taken in
    for (int64_t const end = p + 8; p < end; ++p) {
        send_packet(lane, p, CH, T0 + (p * PACKET_NS));
    }
    EXPECT_EQ(lane.blocks_dropped(), dropped);
}

// A stream whose first frames are not due yet is starting, not slipping; one that stops arriving
// and comes back starts again.
// Another grandmaster takes over whose time is far behind: the packets queued before that are not
// waited for, and the stream plays on in the new time.
TEST(bridge_lane, a_step_back_of_gptp_time_does_not_silence_the_lane)
{
    constexpr int64_t LEAD_NS = 2'000'000;
    constexpr int64_t BEFORE = 1'000 * T0;
    BridgeLane lane;
    for (int64_t k = 0; k < 100; ++k) {
        send_packet(lane, k, CH, BEFORE + (k * PACKET_NS) + LEAD_NS);
        (void)pull(lane, FRAMES, BEFORE + (k * PACKET_NS));
    }
    EXPECT_EQ(lane.blocks_out_of_time(), uint64_t{0});
    for (int64_t k = 0; k < 100; ++k) {
        send_packet(lane, k, CH, T0 + (k * PACKET_NS) + LEAD_NS);
        auto const out = pull(lane, FRAMES, T0 + (k * PACKET_NS));
        if (k >= 32) {
            EXPECT_TRUE(out.at(0) != 0.0F);
        }
    }
    EXPECT_TRUE(lane.blocks_out_of_time() >= uint64_t{15});
    EXPECT_EQ(lane.blocks_dropped(), uint64_t{0});
}

TEST(bridge_lane, ticks_before_a_streams_first_frames_are_due_are_no_underrun)
{
    BridgeLane lane{};
    send_packet(lane, 0, CH, T0);
    send_packet(lane, 1, CH, T0 + PACKET_NS);
    (void)pull(lane, FRAMES, T0 - (2 * PACKET_NS));
    (void)pull(lane, FRAMES, T0 - PACKET_NS);
    EXPECT_EQ(lane.underruns(), 0U);
    (void)pull(lane, FRAMES, T0);              // packet 0 plays
    (void)pull(lane, FRAMES, T0 + PACKET_NS);  // packet 1 is still gathering, so not queued: a slip
    EXPECT_EQ(lane.underruns(), 1U);
    int64_t const later = T0 + (2 * BridgeLane::RECEIVING_NS);  // the stream stopped long ago
    (void)pull(lane, FRAMES, later);
    send_packet(lane, 100, CH, later + PACKET_NS);
    send_packet(lane, 101, CH, later + (2 * PACKET_NS));
    (void)pull(lane, FRAMES, later + (PACKET_NS / 2));  // back, its first frames not due yet
    EXPECT_EQ(lane.underruns(), 1U);
}

//
// The forms that take counts of nanoseconds
//

namespace {

/// Everything a lane hands out and counts over one run.
struct Played
{
    std::vector<float> frames;
    std::vector<uint64_t> counts;
    auto operator==(Played const&) const -> bool = default;
};

void note(Played& played, BridgeLane const& lane, std::vector<float> const& out)
{
    played.frames.insert(played.frames.end(), out.begin(), out.end());
    for (uint64_t const c :
         {lane.underruns(),
          lane.underrun_frames(),
          lane.overruns(),
          lane.overrun_frames(),
          lane.blocks_dropped(),
          uint64_t{lane.fill_frames()}}) {
        played.counts.push_back(c);
    }
}

/// One run with every kind of slip in it: ticks before the first frames are due, a talker on a
/// slower clock (short packets), one on a faster clock (long packets, past the fill limit), a
/// burst the pipe has no room for, and a stream that stops and comes back.
auto run_of_slips(Hand const hand) -> Played
{
    BridgeLane lane{BridgeLane::Config{.max_fill_frames = 16}};
    Played played;
    int64_t p = 0;
    int64_t now = T0 - (2 * PACKET_NS);
    auto const ticks = [&](int const count, size_t const packet_frames, int const packets_a_tick) {
        for (int i = 0; i < count; ++i, now += PACKET_NS) {
            for (int k = 0; k < packets_a_tick; ++k, ++p) {
                send_packet(lane, p, CH, T0 + (p * PACKET_NS), packet_frames, hand);
            }
            note(played, lane, pull(lane, FRAMES, now, hand));
        }
    };
    ticks(8, FRAMES, 1);
    ticks(12, 10, 1);
    ticks(12, 15, 1);
    ticks(2, FRAMES, static_cast<int>(BridgeLane::PIPE_CAPACITY) + 4);
    ticks(6, FRAMES, 0);
    now += 3 * BridgeLane::RECEIVING_NS;
    p = (now - T0) / PACKET_NS;
    ticks(8, FRAMES, 1);
    return played;
}

}  // namespace

// Tick for tick, a lane handed counts hands out the frames and counts the slips that one handed
// the presentation times and time points does.
TEST(bridge_lane_counts, a_lane_handed_counts_plays_what_one_handed_typed_times_plays)
{
    auto const typed = run_of_slips(Hand::typed);
    auto const counts = run_of_slips(Hand::counts);
    EXPECT_TRUE(typed == counts);
    // The run is one that slips every way: the last counts are not all zero.
    size_t const last = typed.counts.size() - 6;
    EXPECT_TRUE(typed.counts[last] > 0);      // underruns
    EXPECT_TRUE(typed.counts[last + 2] > 0);  // overruns
    EXPECT_TRUE(typed.counts[last + 4] > 0);  // blocks dropped
}

TEST_MAIN(statusbar_avb_entity, avb_entity_bridge_lane_test)
