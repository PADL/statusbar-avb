// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Functional test: the talker's held frames with the two threads that use them, the media
// thread holding frames and the kicking thread sending them, at once.

#include "statusbar/avb_entity/avb_entity_stream_port.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <thread>
#include <vector>

using namespace statusbar;

namespace {

constexpr size_t AVTPDU_AT = 18;    // after the addresses, the VLAN tag and the ethertype
constexpr size_t SAMPLES_AT = 24;   // after the AAF header
constexpr uint32_t FRAMES = 4'000;  // many times through the 17 slots
constexpr uint32_t IN_FLIGHT = 16;  // held or being sent: the most the hold takes

/// The first sample of a captured frame's AAF payload, big-endian.
auto first_sample(net::TestPortContext::TxCapture const& tx) -> int32_t
{
    auto const* const at = tx.frame.data() + AVTPDU_AT + SAMPLES_AT;
    return static_cast<int32_t>((uint32_t{at[0]} << 24U) | (uint32_t{at[1]} << 16U) | (uint32_t{at[2]} << 8U) | uint32_t{at[3]});
}

/// What the kicking thread saw of the frames it sent, in the order it sent them.
struct Received
{
    std::vector<uint8_t> sequence_numbers;
    std::vector<int32_t> samples;
    size_t wrong_length{0};
};

/// The kicking thread: send what is held and take each frame off the port, until @p frames came.
void kick_until(
    avb_entity::TalkerStreams& talker,
    avb_entity::StreamPort& port,
    std::atomic<uint32_t>& received,
    Received& seen,
    size_t const length)
{
    while (received.load(std::memory_order_acquire) < FRAMES) {
        (void)talker.kick_tx();
        while (auto const tx = port.test_port()->pop_tx()) {
            seen.sequence_numbers.push_back(tx->frame.data()[AVTPDU_AT + 2]);
            seen.samples.push_back(first_sample(*tx));
            seen.wrong_length += (tx->frame.size() - AVTPDU_AT) == length ? 0U : 1U;
            received.fetch_add(1, std::memory_order_release);
        }
    }
}

/// The media thread: hold frame k with every sample k / 2^20, keeping no more than IN_FLIGHT unsent.
void hold_frames(avb_entity::TalkerStreams& talker, avb_entity::TalkerStreamSlot& slot, std::atomic<uint32_t> const& received)
{
    std::vector<float> audio(size_t{slot.aaf_samples} * 8U);
    for (uint32_t k = 0; k < FRAMES; ++k) {
        while ((k - received.load(std::memory_order_acquire)) >= IN_FLIGHT) {
            std::this_thread::yield();
        }
        std::ranges::fill(audio, static_cast<float>(k) / 1'048'576.0F);
        talker.tell_wake_time(avb_entity::TalkerStreams::RawTimePoint{std::chrono::microseconds{125 * k}});
        talker.transmit_aaf(slot, talker.presentation_for(slot, 0), slot.aaf_samples, audio);
    }
}

/// An 8-channel 48 kHz AAF output, STREAM_OUTPUT @p index on interface 0.
auto open_aaf(avb_entity::TalkerStreams& talker) -> avb_entity::TalkerStreamSlot*
{
    avb_entity::StreamSpec spec{};
    spec.format_word = 0x0205022002006000ULL;
    spec.format = avb_entity::decode_stream_format(spec.format_word);
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    return talker.slot_for(0);
}

}  // namespace

// The media thread holds frame after frame while the kicking thread sends them: every frame leaves
// whole, in its order, with its own samples, though the slots are filled again many times over and
// the media thread fills one while the kicking thread sends another. None is refused by the hold.
TEST(talker_streams_functional, held_frames_leave_whole_while_the_slots_are_filled_again)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    std::optional<size_t> length;
    {
        avb_entity::TalkerStreams probe{
            avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
        avb_entity::StreamPort port;
        EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
        EXPECT_TRUE(probe.open_tx(port).has_value());
        auto* const slot = open_aaf(probe);
        std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
        probe.transmit_aaf(*slot, probe.presentation_for(*slot, 0), slot->aaf_samples, audio);
        auto const tx = port.test_port()->pop_tx();
        length = tx.has_value() ? std::optional<size_t>{tx->frame.size() - AVTPDU_AT} : std::nullopt;
    }
    EXPECT_TRUE(length.has_value());
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{
            .sample_rate = 48'000,
            .held_frame_octets = std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES>{static_cast<uint16_t>(length.value_or(0))}},
        mc,
        gptp_now,
        std::pmr::get_default_resource()};
    avb_entity::StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf(talker);
    talker.set_tx_spreading(125'000);
    std::atomic<uint32_t> received{0};
    Received seen;
    std::thread kicker{[&] { kick_until(talker, port, received, seen, length.value_or(0)); }};
    hold_frames(talker, *slot, received);
    kicker.join();

    EXPECT_EQ(seen.samples.size(), size_t{FRAMES});
    EXPECT_EQ(seen.wrong_length, size_t{0});
    EXPECT_EQ(talker.held_overflows(), uint64_t{0});
    for (size_t k = 1; k < seen.samples.size(); ++k) {
        EXPECT_EQ(seen.sequence_numbers[k], static_cast<uint8_t>(seen.sequence_numbers[k - 1] + 1));
        EXPECT_TRUE(seen.samples[k] > seen.samples[k - 1]);
    }
}

TEST_MAIN(statusbar_avb_entity, avb_entity_talker_streams_functional_test)
