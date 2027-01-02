// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Pure (socket-free) tests for the CRF timestamp math extracted from
// TalkerStreams::transmit_crf. The regression under test (entity#4): CRF
// timestamps must track the LIVE media-clock position, not the media-clock
// anchor, so a stream whose gate opens seconds after start still conveys
// gPTP-now. transmit_crf() itself early-returns without a socket, but the
// timestamp math is now a pure function driven by a software MediaClockGenerator.

#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"

#include "statusbar/avtp/avtp_aaf.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_am824.hpp"
#include "statusbar/avtp/avtp_crf.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/net/net_test_port.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace statusbar;
using statusbar::avb_entity::crf_aligned_base;
using statusbar::avb_entity::crf_sample_stride;
using statusbar::avb_entity::crf_schedule;
using statusbar::avb_entity::crf_start_base;
using statusbar::avb_entity::fill_crf_timestamps;

namespace {

// Milan-style CRF: 48 kHz base, 96 kHz audio -> each declared event spans 2
// audio samples; interval 96 -> stride 192 samples.
constexpr uint16_t kInterval = 96;
constexpr uint32_t kCrfBase = 48'000;
constexpr uint32_t kAudioRate = 96'000;  // 96 kHz audio

// Advance a fresh media clock by `ticks` packets of `nominal` samples at r=1.0
// and return the resulting live first_index. Anchors on the first advance.
auto advance_media_clock(ptpclient::MediaClockGenerator& mc, uint64_t t0_ns, uint32_t nominal, int ticks) -> uint64_t
{
    uint64_t const tick_ns = (static_cast<uint64_t>(nominal) * 1'000'000'000ULL) / kAudioRate;
    uint64_t first_index = 0;
    for (int k = 0; k < ticks; ++k) {
        auto const emit = mc.advance(t0_ns + (static_cast<uint64_t>(k) * tick_ns), 1.0, nominal);
        first_index = emit.first_index;
    }
    return first_index;
}

}  // namespace

TEST(crf_math, sample_stride)
{
    EXPECT_EQ(crf_sample_stride(kInterval, kCrfBase, kAudioRate), 192U);  // 96 * 96000 / 48000
    EXPECT_EQ(crf_sample_stride(1, 96'000, kAudioRate), 1U);
    EXPECT_EQ(crf_sample_stride(96, 0, kAudioRate), 0U);              // degenerate: base 0 -> 0, no div-by-zero
    EXPECT_EQ(crf_sample_stride(kInterval, kCrfBase, 48'000U), 96U);  // 48 kHz audio: 96 * 48000 / 48000
}

TEST(crf_math, aligned_base_floors_to_stride)
{
    EXPECT_EQ(crf_aligned_base(1000, 192), 960U);  // floor(1000/192)*192 = 5*192
    EXPECT_EQ(crf_aligned_base(960, 192), 960U);   // already aligned
    EXPECT_EQ(crf_aligned_base(1234, 0), 1234U);   // stride 0 -> passthrough
    // Successive PDUs advance first_index by a whole multiple of stride, so the
    // aligned base advances by exactly that multiple (contiguous, no gap).
    EXPECT_EQ(crf_aligned_base(960 + 192, 192) - crf_aligned_base(960, 192), 192U);
}

TEST(crf_math, fill_matches_media_clock_timestamps)
{
    ptpclient::MediaClockGenerator mc{};
    uint64_t const base = advance_media_clock(mc, /*t0_ns=*/1'000'000'000ULL, /*nominal=*/12, /*ticks=*/100);
    uint32_t const stride = crf_sample_stride(kInterval, kCrfBase, kAudioRate);
    uint64_t const aligned = crf_aligned_base(base, stride);

    constexpr uint16_t n_ts = 6;
    std::array<uint64_t, n_ts> timestamps{};
    fill_crf_timestamps(mc, aligned, stride, timestamps);

    for (uint16_t i = 0; i < n_ts; ++i) {
        // Each timestamp is exactly the media clock's presentation time for that
        // sample index -- evenly spaced by `stride` samples.
        EXPECT_EQ(timestamps[i], mc.timestamp_for(aligned + (static_cast<uint64_t>(i) * stride)));
    }
}

TEST(crf_math, a_shift_moves_every_timestamp_of_the_pdu_by_as_much)
{
    ptpclient::MediaClockGenerator mc{};
    uint64_t const base = advance_media_clock(mc, /*t0_ns=*/1'000'000'000ULL, /*nominal=*/12, /*ticks=*/100);
    uint32_t const stride = crf_sample_stride(kInterval, kCrfBase, kAudioRate);
    constexpr uint16_t n_ts = 3;
    std::array<uint64_t, n_ts> later{};
    std::array<uint64_t, n_ts> earlier{};
    fill_crf_timestamps(mc, base, stride, 250'000, later);
    fill_crf_timestamps(mc, base, stride, -1'000'000, earlier);
    for (uint16_t i = 0; i < n_ts; ++i) {
        uint64_t const own = mc.timestamp_for(base + (static_cast<uint64_t>(i) * stride));
        EXPECT_EQ(later[i], own + 250'000U);
        EXPECT_EQ(earlier[i], own - 1'000'000U);
    }
}

// SET_MAX_TRANSIT_TIME of one stream output: the media clock carries one offset, the stream its difference.
TEST(talker_presentation, a_stream_given_a_shift_presents_that_much_later_and_the_others_as_before)
{
    ptpclient::MediaClockGenerator mc{};
    uint64_t const index = advance_media_clock(mc, /*t0_ns=*/1'000'000'000ULL, /*nominal=*/12, /*ticks=*/10);
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    avb_entity::TalkerStreamSlot three{};
    three.spec.index = 3;
    avb_entity::TalkerStreamSlot four{};
    four.spec.index = 4;
    EXPECT_EQ(talker.presentation_shift(3), 0);
    EXPECT_TRUE(talker.presentation_for(three, index) == talker.presentation_for(index));

    talker.set_presentation_shift(3, -500'000);
    EXPECT_EQ(talker.presentation_shift(3), -500'000);
    EXPECT_TRUE(talker.presentation_for(three, index) == (talker.presentation_for(index) - realtime::Nanoseconds{500'000}));
    EXPECT_TRUE(talker.presentation_for(four, index) == talker.presentation_for(index));

    // No such stream: nothing kept.
    talker.set_presentation_shift(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS), 7);
    EXPECT_EQ(talker.presentation_shift(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS)), 0);
}

// A shift and an offset are durations, taken and given back as such, and the bare forms read the same
// values. A stream on an interface with an offset carries both.
TEST(talker_presentation, a_shift_and_an_offset_are_taken_and_given_as_durations)
{
    using realtime::Nanoseconds;
    ptpclient::MediaClockGenerator mc{};
    uint64_t const index = advance_media_clock(mc, /*t0_ns=*/1'000'000'000ULL, /*nominal=*/12, /*ticks=*/10);
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    avb_entity::TalkerStreamSlot three{};
    three.spec.index = 3;
    EXPECT_TRUE(talker.stream_shift(3) == Nanoseconds{0});
    EXPECT_TRUE(talker.interface_offset(0) == Nanoseconds{0});

    EXPECT_TRUE(talker.set_presentation_shift(3, Nanoseconds{-500'000}).has_value());
    EXPECT_TRUE(talker.set_interface_time_offset(0, Nanoseconds{7'000}).has_value());
    EXPECT_TRUE(talker.stream_shift(3) == Nanoseconds{-500'000});
    EXPECT_TRUE(talker.interface_offset(0) == Nanoseconds{7'000});
    EXPECT_EQ(talker.presentation_shift(3), -500'000);
    EXPECT_EQ(talker.interface_time_offset(0), 7'000);
    EXPECT_TRUE(talker.stream_shift(4) == Nanoseconds{0});
    EXPECT_TRUE(talker.presentation_for(three, index) == (talker.presentation_for(index) - Nanoseconds{493'000}));

    // What the bare forms are given reads back as a duration.
    talker.set_presentation_shift(3, 250);
    talker.set_interface_time_offset(0, -90);
    EXPECT_TRUE(talker.stream_shift(3) == Nanoseconds{250});
    EXPECT_TRUE(talker.interface_offset(0) == Nanoseconds{-90});
}

// The sum made for each AVTPDU is not checked, so what could overflow it is refused when it is set: a
// shift or an offset past its limit, either way. The limit itself is taken. A refused one changes
// nothing, in the bare form too, and neither does one for an index past the last.
TEST(talker_presentation, a_shift_or_an_offset_past_its_limit_is_refused_and_changes_nothing)
{
    using realtime::Nanoseconds;
    ptpclient::MediaClockGenerator mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    for (int64_t const sign : {int64_t{1}, int64_t{-1}}) {
        Nanoseconds const most_shift = avb_entity::MAX_PRESENTATION_SHIFT * sign;
        Nanoseconds const most_offset = avb_entity::MAX_INTERFACE_TIME_OFFSET * sign;
        EXPECT_TRUE(talker.set_presentation_shift(3, most_shift).has_value());
        EXPECT_TRUE(talker.set_interface_time_offset(0, most_offset).has_value());
        auto const shift = talker.set_presentation_shift(3, most_shift + Nanoseconds{sign});
        auto const offset = talker.set_interface_time_offset(0, most_offset + Nanoseconds{sign});
        EXPECT_TRUE((!shift.has_value()) && (shift.error() == std::errc::result_out_of_range));
        EXPECT_TRUE((!offset.has_value()) && (offset.error() == std::errc::result_out_of_range));
        talker.set_presentation_shift(3, (most_shift + Nanoseconds{sign}).count());
        talker.set_interface_time_offset(0, (most_offset + Nanoseconds{sign}).count());
        EXPECT_TRUE(talker.stream_shift(3) == most_shift);
        EXPECT_TRUE(talker.interface_offset(0) == most_offset);
    }
    talker.set_interface_time_offset(0, std::numeric_limits<int64_t>::min());
    EXPECT_TRUE(talker.interface_offset(0) == -avb_entity::MAX_INTERFACE_TIME_OFFSET);

    auto const no_stream = talker.set_presentation_shift(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS), Nanoseconds{7});
    auto const no_interface = talker.set_interface_time_offset(nanoavb::MAX_AVB_INTERFACES, Nanoseconds{7});
    EXPECT_TRUE((!no_stream.has_value()) && (no_stream.error() == std::errc::invalid_argument));
    EXPECT_TRUE((!no_interface.has_value()) && (no_interface.error() == std::errc::invalid_argument));
    EXPECT_TRUE(talker.stream_shift(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS)) == Nanoseconds{0});
    EXPECT_TRUE(talker.interface_offset(nanoavb::MAX_AVB_INTERFACES) == Nanoseconds{0});

    // The latest stream time moved by the most of both is the last time there is.
    auto const last = avb_entity::MAX_STREAM_TIME + avb_entity::MAX_INTERFACE_TIME_OFFSET + avb_entity::MAX_PRESENTATION_SHIFT;
    EXPECT_EQ(last.count(), std::numeric_limits<int64_t>::max());
}

// The regression itself: after the clock has been running ~1 s, a CRF PDU based
// on the LIVE position carries a timestamp ~1 s ahead of one based on the anchor
// (index 0). Before the fix, transmit_crf always used an anchor-relative counter
// starting at 0, so a gate that opened late emitted permanently-stale timestamps.
TEST(crf_math, live_base_tracks_now_not_anchor)
{
    ptpclient::MediaClockGenerator mc{};
    // 8000 ticks * 12 samples / 96 kHz = 1.0 s of media time elapsed.
    uint64_t const base = advance_media_clock(mc, /*t0_ns=*/1'000'000'000ULL, /*nominal=*/12, /*ticks=*/8000);
    uint32_t const stride = crf_sample_stride(kInterval, kCrfBase, kAudioRate);

    uint64_t const ts_live = mc.timestamp_for(crf_aligned_base(base, stride));
    uint64_t const ts_anchor = mc.timestamp_for(0);  // the old, stale behavior

    EXPECT_TRUE(ts_live > ts_anchor);
    uint64_t const delta = ts_live - ts_anchor;
    // ~1 s elapsed; allow a few ms of slack for pacing quantization.
    EXPECT_TRUE(delta > 995'000'000ULL);
    EXPECT_TRUE(delta < 1'005'000'000ULL);
}

// --- CRF PDUs are owed by sample index, not by wake count ----------------------

// A Milan-style CRF at 44.1 kHz: base 44100, interval 96, one timestamp per
// PDU, so a PDU every 96 media-clock samples = 459.375 PDU/s. The media clock
// is paced at 8000 wakes/s and hands out 5 or 6 samples a wake (44100/8000 =
// 5.5125 on average); the old rule, one PDU every floor(96/5) = 19 wakes, gave
// 421 PDU/s. Counting samples gives the exact rate whatever the wake carries.
TEST(crf_schedule, pdus_are_spaced_by_samples_whatever_the_wake_carries)
{
    constexpr uint32_t stride = 96;  // crf_sample_stride(96, 44100, 44100)
    constexpr uint64_t span = 96;    // one timestamp per PDU
    std::optional<uint64_t> due{};
    std::optional<uint64_t> last_sent{};
    uint64_t live = 0;
    int sent = 0;
    for (uint64_t k = 0; k < 80'000; ++k) {  // 10 s of wakes
        auto const samples = static_cast<uint32_t>((((k + 1) * 44'100ULL) / 8000ULL) - ((k * 44'100ULL) / 8000ULL));
        auto const plan = crf_schedule(due, live, samples, stride, span);
        due = plan.due;
        if (plan.send) {
            if (last_sent) {
                EXPECT_EQ(*plan.send - *last_sent, span);  // contiguous, never a gap or a repeat
            }
            last_sent = plan.send;
            ++sent;
        }
        live += samples;
    }
    EXPECT_EQ(live, 441'000ULL);
    EXPECT_EQ(sent, 4594);  // the PDUs at 0, 96, ..., 440928: 441000 / 96 = 4593.75, so 4594
}

TEST(crf_schedule, a_schedule_starts_at_the_first_stride_boundary_at_or_after_the_live_position)
{
    EXPECT_EQ(crf_start_base(1000, 192), 1152U);  // 960 is 40 samples gone
    EXPECT_EQ(crf_start_base(960, 192), 960U);    // on the boundary: now
    EXPECT_EQ(crf_start_base(961, 192), 1152U);
    EXPECT_EQ(crf_start_base(1151, 192), 1152U);
    EXPECT_EQ(crf_start_base(0, 96), 0U);
    EXPECT_EQ(crf_start_base(1234, 0), 1234U);  // stride 0 -> passthrough
}

// Nothing scheduled starts at the first stride boundary at or after the live
// position: the boundary before it was owed up to a span ago, and a PDU sent
// for it now would reach a listener past its timestamp. A wake that does not
// reach the owed index sends nothing and keeps it, the wake that covers it
// sends it, and a media clock that stepped by more than a span in either
// direction starts again in the same way.
TEST(crf_schedule, a_closed_gate_or_a_clock_step_restarts_at_the_next_owed_index)
{
    auto const first = crf_schedule(std::nullopt, 1000, 6, 96, 96);  // 960 is 40 samples gone
    EXPECT_FALSE(first.send.has_value());
    EXPECT_EQ(*first.due, 1056U);

    auto const waiting = crf_schedule(first.due, 1006, 6, 96, 96);  // covers 1006..1011: not yet
    EXPECT_FALSE(waiting.send.has_value());
    EXPECT_EQ(*waiting.due, 1056U);

    auto const hit = crf_schedule(waiting.due, 1051, 6, 96, 96);  // covers 1051..1056
    EXPECT_EQ(*hit.send, 1056U);
    EXPECT_EQ(*hit.due, 1152U);

    auto const forward = crf_schedule(hit.due, 50'000, 6, 96, 96);  // the clock stepped ahead
    EXPECT_FALSE(forward.send.has_value());
    EXPECT_EQ(*forward.due, 50'016U);

    auto const back = crf_schedule(hit.due, 100, 6, 96, 96);  // and back
    EXPECT_FALSE(back.send.has_value());
    EXPECT_EQ(*back.due, 192U);

    auto const on_it = crf_schedule(std::nullopt, 960, 6, 96, 96);  // opened on a boundary: owed now
    EXPECT_EQ(*on_it.send, 960U);
    EXPECT_EQ(*on_it.due, 1056U);

    auto const inside = crf_schedule(std::nullopt, 955, 6, 96, 96);  // covers 955..960
    EXPECT_EQ(*inside.send, 960U);

    auto const degenerate = crf_schedule(std::nullopt, 1000, 6, 0, 0);  // stride 0: never owed
    EXPECT_FALSE(degenerate.send.has_value());
}

// Whatever the position the gate opens at, every PDU, the first one too, is
// sent by the wake that covers its index, and the first is sent within a
// span of the opening. Milan's format under 96 kHz audio: a PDU every 192
// samples, a wake of 12.
TEST(crf_schedule, the_first_pdu_after_the_gate_opens_is_sent_by_the_wake_that_covers_it)
{
    constexpr uint32_t stride = 192;
    constexpr uint64_t span = 192;
    constexpr uint32_t samples = 12;
    for (uint64_t opened = 9600; opened < (9600 + (2 * span)); ++opened) {
        std::optional<uint64_t> due{};
        std::optional<uint64_t> first{};
        int sent = 0;
        for (uint64_t live = opened; live < (opened + (4 * span)); live += samples) {
            auto const plan = crf_schedule(due, live, samples, stride, span);
            due = plan.due;
            if (plan.send) {
                EXPECT_TRUE((*plan.send >= live) && (*plan.send < (live + samples)));
                first = first ? first : plan.send;
                ++sent;
            }
        }
        EXPECT_TRUE(first.has_value() && (*first >= opened) && (*first < (opened + span)));
        EXPECT_EQ(sent, 4);
    }
}

// --- An AAF slot is blocked by its format, not by the media clock rate --------

TEST(talker_streams, an_aaf_slot_carries_its_format_s_frames_per_pdu)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    statusbar::avb_entity::TalkerStreams talker{
        statusbar::avb_entity::TalkerStreamsConfig{.sample_rate = 44'100}, mc, gptp_now, std::pmr::get_default_resource()};
    auto open = [&talker](uint16_t index, uint64_t word) -> uint16_t {
        statusbar::avb_entity::StreamSpec spec{};
        spec.index = index;
        spec.format_word = word;
        spec.format = statusbar::avb_entity::decode_stream_format(word);
        EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
        return talker.slot_for(index)->aaf_samples;
    };
    EXPECT_EQ(open(0, 0x0204022002000000ULL), 6U);   // 44.1k, unspecified: Table 18, not 44100/8000 = 5
    EXPECT_EQ(open(1, 0x0204022002006000ULL), 6U);   // 44.1k, 6 named
    EXPECT_EQ(open(2, 0x0205022002005000ULL), 5U);   // 48k, 5 named: the word wins
    EXPECT_EQ(open(3, 0x020702200200C000ULL), 12U);  // 96k: unchanged
}

// --- A talker that is told each wake's gPTP time -----------------------------

TEST(talker_streams, a_talker_is_made_with_no_count_of_the_wake_and_told_it)
{
    ptpclient::MediaClockGenerator const mc{};
    statusbar::avb_entity::TalkerStreams talker{
        statusbar::avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, std::pmr::get_default_resource()};
    EXPECT_FALSE(talker.last_gptp_wake().has_value());
    talker.tell_gptp_wake(statusbar::avb_entity::MediaGptpClock::from_ns(40'000'125'000));
    EXPECT_TRUE(talker.last_gptp_wake() == statusbar::avb_entity::MediaGptpClock::from_ns(40'000'125'000));
    statusbar::avb_entity::StreamSpec spec{};
    spec.format_word = 0x0205022002006000ULL;
    spec.format = statusbar::avb_entity::decode_stream_format(spec.format_word);
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    EXPECT_TRUE(talker.slot_for(0) != nullptr);
}

// --- The TX kick hand-off, with no port behind it -----------------------------

TEST(talker_streams, external_kick_needs_a_port)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    statusbar::avb_entity::TalkerStreams talker{
        statusbar::avb_entity::TalkerStreamsConfig{.sample_rate = 96000}, mc, gptp_now, std::pmr::get_default_resource()};
    // No open_tx: nothing to kick, so the request is refused and the state
    // stays "the tick kicks" -- which is a no-op too, with no port.
    EXPECT_FALSE(talker.set_external_kick(true));
    EXPECT_FALSE(talker.external_kick());
    EXPECT_TRUE(talker.set_external_kick(false));
    EXPECT_TRUE(talker.flush_tx().has_value());  // no port: nothing happens, nothing crashes
    EXPECT_TRUE(talker.kick_tx().has_value());
}

TEST(talker_streams, close_tx_lets_a_restart_open_the_streams_afresh)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    statusbar::avb_entity::TalkerStreams talker{
        statusbar::avb_entity::TalkerStreamsConfig{.sample_rate = 96000}, mc, gptp_now, std::pmr::get_default_resource()};
    statusbar::avb_entity::StreamSpec spec{};
    spec.index = 3;
    spec.format_word = 0x020702200200C000ULL;  // AAF 96k int32 8ch
    spec.format = statusbar::avb_entity::decode_stream_format(spec.format_word);

    // A run: one slot, stopped by a controller.
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    talker.set_stream_stopped(3, true);
    EXPECT_TRUE(talker.stream_stopped(3));

    // Its end, then the next run opening the same stream: still one slot,
    // and the stream streams again - a restart is a first start.
    talker.close_tx();
    EXPECT_EQ(talker.slot_for(3), nullptr);
    EXPECT_FALSE(talker.stream_stopped(3));
    EXPECT_FALSE(talker.external_kick());
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    EXPECT_NE(talker.slot_for(3), nullptr);
    EXPECT_EQ(talker.slot_of(statusbar::avb_entity::StreamKind::aaf), talker.slot_for(3));
}

// --- One stream port per AVB interface (Milan v1.3 8.3.4) -------------------

TEST(talker_streams, each_interface_has_its_port_and_a_flush_reaches_every_one)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    statusbar::avb_entity::TalkerStreams talker{
        statusbar::avb_entity::TalkerStreamsConfig{.sample_rate = 96000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port0;
    StreamPort port1;
    StreamPort closed;
    EXPECT_TRUE(port0.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(
        port1.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 2}, .interface_index = 2}).has_value());
    EXPECT_FALSE(talker.open_tx_on(0, port1).has_value());  // interface 0's is open_tx()'s
    EXPECT_FALSE(talker.open_tx_on(2, port1).has_value());  // past the last
    EXPECT_FALSE(talker.open_tx_on(1, closed).has_value());

    // Interface 0's port did not open: the stream on interface 1 still goes out of its own.
    EXPECT_FALSE(talker.open_tx(closed).has_value());
    EXPECT_TRUE(talker.open_tx_on(1, port1).has_value());
    statusbar::avb_entity::StreamSpec spec{};
    spec.index = 3;
    spec.format_word = 0x020702200200C000ULL;  // AAF 96k int32 8ch
    spec.format = statusbar::avb_entity::decode_stream_format(spec.format_word);
    spec.avb_interface_index = 1;
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    auto* const slot = talker.slot_for(3);
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    std::vector<float> const audio(size_t{slot->aaf_samples} * spec.format.channels);
    talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio);
    auto const plain = port1.test_port()->pop_tx();
    EXPECT_TRUE(plain.has_value());

    // Interface 1's gPTP time 7 us ahead of interface 0's: the stream on it carries that (Milan v1.3 8.3.4).
    talker.set_interface_time_offset(1, 7'000);
    EXPECT_EQ(talker.interface_time_offset(0), 0);  // interface 0's gPTP time is the media clock's until told otherwise
    talker.set_interface_time_offset(nanoavb::MAX_AVB_INTERFACES, 5'000);  // no such interface: nothing
    talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio);
    auto const moved = port1.test_port()->pop_tx();
    EXPECT_TRUE(moved.has_value());
    if (plain.has_value() && moved.has_value()) {
        constexpr size_t TAGGED_HEADER_LENGTH = 18;
        auto const ts = [](auto const& frame) {
            auto const pdu = statusbar::avtp::aaf_parse_header(
                std::span<uint8_t const>{frame.data(), frame.size()}.subspan(TAGGED_HEADER_LENGTH));
            return pdu.has_value() ? pdu->get_avtp_timestamp() : 0U;
        };
        EXPECT_EQ(ts(moved->frame) - ts(plain->frame), 7'000U);
    }
    talker.set_interface_time_offset(1, 0);

    // An owner whose media clock keeps a timeline of its own tells interface 0's offset from it too: a
    // stream on interface 0 then carries it, and the stream on interface 1 does not.
    statusbar::avb_entity::StreamSpec primary = spec;
    primary.index = 2;
    primary.avb_interface_index = 0;
    EXPECT_TRUE(talker.open_stream(primary, {}, {}).has_value());
    auto const* const primary_slot = talker.slot_for(2);
    EXPECT_TRUE(primary_slot != nullptr);
    if (primary_slot != nullptr) {
        auto const primary_before = talker.presentation_for(*primary_slot, 0);
        auto const secondary_before = talker.presentation_for(*slot, 0);
        talker.set_interface_time_offset(0, 5'000);
        EXPECT_EQ(talker.interface_time_offset(0), 5'000);
        EXPECT_TRUE((talker.presentation_for(*primary_slot, 0) - primary_before) == statusbar::realtime::Nanoseconds{5'000});
        EXPECT_TRUE(talker.presentation_for(*slot, 0) == secondary_before);
        talker.set_interface_time_offset(0, 0);
    }

    // Interface 1's network has its own Domain (Milan v1.3 8.3.5): its frames carry its VLAN tag, interface 0's
    // none of it.
    talker.set_vlan_on(1, 0x0AB, 4);
    talker.set_vlan_on(nanoavb::MAX_AVB_INTERFACES, 0x0CD, 6);  // no such interface: nothing
    EXPECT_EQ(talker.vlan_id(0), uint16_t{0});                  // the configured one, still
    talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio);
    auto const tagged = port1.test_port()->pop_tx();
    EXPECT_TRUE(tagged.has_value() && (tagged->frame.size() > 15));
    if (tagged.has_value() && (tagged->frame.size() > 15)) {
        EXPECT_EQ(tagged->frame[14], uint8_t{0x80});  // PCP 4, VID 0x0AB
        EXPECT_EQ(tagged->frame[15], uint8_t{0xAB});
    }

    // A CRF stream on interface 1: its events carry the offset too.
    statusbar::avb_entity::StreamSpec crf{};
    crf.index = 4;
    crf.format_word = 0x041060010000BB80ULL;  // CRF 48k
    crf.format = statusbar::avb_entity::decode_stream_format(crf.format_word);
    crf.avb_interface_index = 1;
    EXPECT_TRUE(talker.open_stream(crf, {}, {}).has_value());
    auto const* const crf_slot = talker.slot_for(4);
    EXPECT_TRUE(crf_slot != nullptr);
    EXPECT_EQ(talker.interface_time_offset(1), int64_t{0});

    // Both bound: a flush ends the cycle of both ports and a kick flushes both.
    EXPECT_TRUE(talker.open_tx(port0).has_value());
    auto const flushes = [&] { return std::pair{port0.test_port()->tx_flushes(), port1.test_port()->tx_flushes()}; };
    auto const before = flushes();
    (void)talker.flush_tx();
    EXPECT_TRUE((flushes() == std::pair{before.first + 1, before.second + 1}));
    EXPECT_EQ(port1.test_port()->cycles_ended(), port0.test_port()->cycles_ended());
    (void)talker.kick_tx();
    EXPECT_TRUE((flushes() == std::pair{before.first + 2, before.second + 2}));

    // close_tx() forgets the ports: a flush or a kick after it reaches neither.
    talker.close_tx();
    (void)talker.flush_tx();
    (void)talker.kick_tx();
    EXPECT_TRUE((flushes() == std::pair{before.first + 2, before.second + 2}));
}

// --- What a stream output sent: Milan v1.3 Table 5.4, IEEE 1722.1-2021 Table 7-158 ---

TEST(talker_tx_counters, what_is_sent_counts_avtpdus_tu_and_mr_toggles)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    avb_entity::TalkerStreamSlot slot{};
    slot.spec.index = 3;
    talker.count_sent(slot, /*tu=*/false, /*mr=*/false);
    talker.count_sent(slot, /*tu=*/true, /*mr=*/false);
    talker.count_sent(slot, /*tu=*/true, /*mr=*/true);  // mr toggled
    talker.count_sent(slot, /*tu=*/true, /*mr=*/true);
    auto const* const c = talker.tx_counters(3);
    EXPECT_TRUE(c != nullptr);
    EXPECT_EQ(c->pdus.load(), 4U);
    EXPECT_EQ(c->tu_pdus.load(), 3U);
    EXPECT_EQ(c->mr_toggles.load(), 1U);
    EXPECT_EQ(slot.tx_packets, 4U);
    EXPECT_EQ(talker.tx_counters(4)->pdus.load(), 0U);  // each stream its own
    EXPECT_TRUE(talker.tx_counters(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS)) == nullptr);

    // A stream opened again after close_tx(): its first mr is compared with nothing.
    talker.close_tx();
    talker.count_sent(slot, /*tu=*/false, /*mr=*/false);
    EXPECT_EQ(c->mr_toggles.load(), 1U);
    EXPECT_EQ(c->pdus.load(), 5U);
}

// Milan v1.3 5.3.7.7: "either STREAM_START=STREAM_STOP+1 ... or STREAM_START=STREAM_STOP".
TEST(talker_tx_counters, a_stream_starts_when_its_gate_opens_and_stops_when_it_closes)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    avb_entity::TalkerStreamSlot slot{};
    slot.spec.index = 2;
    auto const& changes = talker.tx_counters(2)->streaming_changes;
    auto tick = [&](bool const gate_open) { talker.transmit_if_due(slot, {}, gate_open, 0, {}); };
    auto starts_stops = [&] {
        return std::array{avb_entity::stream_starts(changes.load()), avb_entity::stream_stops(changes.load())};
    };

    tick(false);
    EXPECT_EQ(starts_stops(), (std::array{0U, 0U}));
    tick(true);
    tick(true);  // streaming on: one start
    EXPECT_EQ(starts_stops(), (std::array{1U, 0U}));
    tick(false);
    EXPECT_EQ(starts_stops(), (std::array{1U, 1U}));
    tick(true);
    talker.set_stream_stopped(2, true);  // STOP_STREAMING is a closed gate
    tick(true);
    EXPECT_EQ(starts_stops(), (std::array{2U, 2U}));
    talker.set_stream_stopped(2, false);
    tick(true);
    EXPECT_EQ(starts_stops(), (std::array{3U, 2U}));
    // The streams end with the run: a streaming one counts its stop.
    talker.close_tx();
    EXPECT_EQ(starts_stops(), (std::array{3U, 3U}));
}

// --- AVTP mr: IEEE 1722-2016 Clauses 4.4.4.3 and 10.4.3 ---

namespace {

/// An AAF STREAM_OUTPUT @p index opened on @p talker, with no port behind it.
auto open_aaf_output(avb_entity::TalkerStreams& talker, uint16_t const index) -> avb_entity::TalkerStreamSlot&
{
    avb_entity::StreamSpec spec{};
    spec.index = index;
    spec.format_word = 0x0205022002006000ULL;  // AAF 48k int32 8ch, 6 frames
    spec.format = avb_entity::decode_stream_format(spec.format_word);
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    return *talker.slot_for(index);
}

/// The mr of @p count AVTPDUs of @p slot, each stored and counted as transmit_* does.
auto send_mr(avb_entity::TalkerStreams& talker, avb_entity::TalkerStreamSlot& slot, int const count) -> std::vector<bool>
{
    std::vector<bool> sent;
    for (int i = 0; i < count; ++i) {
        sent.push_back(talker.next_mr(slot));
        talker.count_sent(slot, false, sent.back());
    }
    return sent;
}

}  // namespace

TEST(talker_mr, a_restart_toggles_mr_on_the_next_avtpdu_and_holds_it_for_eight)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_TRUE(send_mr(talker, slot, 2) == std::vector<bool>(2, false));

    // A second restart inside the hold toggles mr back on the first AVTPDU after it, not sooner.
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(send_mr(talker, slot, 1) == std::vector<bool>{true});
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(send_mr(talker, slot, 7) == std::vector<bool>(7, true));
    EXPECT_TRUE(send_mr(talker, slot, 9) == std::vector<bool>(9, false));

    // Restarts asked before the AVTPDU that carries them toggle mr once.
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(send_mr(talker, slot, 10) == std::vector<bool>(10, true));
    EXPECT_EQ(talker.tx_counters(3)->mr_toggles.load(), 3U);  // MEDIA_RESET
}

TEST(talker_mr, a_stream_not_open_refuses_a_restart_and_a_reopened_one_starts_clear)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    EXPECT_FALSE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_FALSE(talker.toggle_media_clock_restart(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS)).has_value());

    // A restart asked of a run that ended before its AVTPDU went is not the next run's.
    (void)open_aaf_output(talker, 3);
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    talker.close_tx();
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_TRUE(send_mr(talker, slot, 3) == std::vector<bool>(3, false));
    EXPECT_EQ(talker.tx_counters(3)->mr_toggles.load(), 0U);
}

// A data plane that re-steps a media clock on its own thread asks for the restart there, while the
// reactor may be asking too: every request is counted, none is lost to another thread's, and mr
// toggles once for all that came before the AVTPDU that carries it.
TEST(talker_mr, restarts_asked_from_several_threads_at_once_are_all_counted)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_EQ(talker.media_clock_restart_requests(3), 0U);
    EXPECT_TRUE(send_mr(talker, slot, 2) == std::vector<bool>(2, false));  // the stream runs: a toggle shows

    constexpr uint32_t THREADS = 4;
    constexpr uint32_t EACH = 50'000;
    std::atomic<uint32_t> refused{0};
    std::vector<std::thread> askers{};
    for (uint32_t t = 0; t < THREADS; ++t) {
        askers.emplace_back([&talker, &refused] {
            for (uint32_t i = 0; i < EACH; ++i) {
                refused.fetch_add(talker.toggle_media_clock_restart(3).has_value() ? 0U : 1U);
            }
        });
    }
    for (auto& asker : askers) {
        asker.join();
    }
    EXPECT_EQ(refused.load(), 0U);
    EXPECT_EQ(talker.media_clock_restart_requests(3), THREADS * EACH);
    EXPECT_EQ(talker.media_clock_restart_requests(2), 0U);  // another stream's count is its own
    EXPECT_EQ(talker.media_clock_restart_requests(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS)), 0U);
    EXPECT_TRUE(send_mr(talker, slot, 3) == std::vector<bool>(3, true));
    EXPECT_EQ(talker.tx_counters(3)->mr_toggles.load(), 1U);
}

// What says a stream is open is set when it is opened and cleared when the talker is closed, so a
// thread that asks after the close is refused without looking at the slots.
TEST(talker_mr, a_restart_is_taken_from_the_open_to_the_close_of_a_stream_and_refused_outside)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    EXPECT_FALSE(talker.toggle_media_clock_restart(3).has_value());
    (void)open_aaf_output(talker, 3);
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_FALSE(talker.toggle_media_clock_restart(2).has_value());  // not the stream that is open
    talker.close_tx();
    EXPECT_FALSE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_EQ(talker.media_clock_restart_requests(3), 1U);  // the refused ones were not counted
}

TEST(talker_mr, a_media_clock_re_anchored_on_a_stepped_gptp_timeline_toggles_mr)
{
    // The timestamps jump with the gPTP time the media clock re-anchors on: a restart of it.
    ptpclient::MediaClockGenerator mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    (void)mc.advance(1'000'000'000, 1.0, 6);
    auto& slot = open_aaf_output(talker, 2);
    EXPECT_TRUE(send_mr(talker, slot, 2) == std::vector<bool>(2, false));
    (void)mc.advance(1'000'125'000, 1.0, 6);  // on time: no step
    EXPECT_TRUE(send_mr(talker, slot, 2) == std::vector<bool>(2, false));

    (void)mc.advance(9'000'000'000, 1.0, 6);  // gPTP stepped seconds ahead
    EXPECT_EQ(mc.step_count(), 1U);
    EXPECT_TRUE(send_mr(talker, slot, 8) == std::vector<bool>(8, true));
    (void)mc.advance(1'000'000'000, 1.0, 6);  // and back, the hold over: the next AVTPDU
    EXPECT_TRUE(send_mr(talker, slot, 1) == std::vector<bool>{false});
    EXPECT_EQ(talker.tx_counters(2)->mr_toggles.load(), 2U);
}

// A CRF stream format names up to 255 timestamps per AVTPDU; the talker's frame holds
// MAX_CRF_TIMESTAMPS_PER_PDU. A format that asks for more is refused when the stream is opened,
// since its AVTPDU would be sent from beyond the frame.
TEST(talker_streams, a_crf_stream_with_more_timestamps_than_the_frame_holds_is_refused)
{
    constexpr uint64_t CRF_48K_NO_COUNT = 0x041060010000BB80ULL & ~(0xFFULL << 32);
    auto const open_with = [](uint64_t const timestamps) {
        ptpclient::MediaClockGenerator const mc{};
        std::atomic<int64_t> const gptp_now{0};
        avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
        avb_entity::StreamSpec spec{};
        spec.index = 2;
        spec.format_word = CRF_48K_NO_COUNT | (timestamps << 32);
        spec.format = avb_entity::decode_stream_format(spec.format_word);
        EXPECT_TRUE(spec.format.kind == avb_entity::StreamKind::crf);
        EXPECT_EQ(uint64_t{spec.format.crf_timestamps_per_pdu}, timestamps);
        return talker.open_stream(spec, {}, {}).has_value();
    };
    constexpr uint64_t most = avb_entity::TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU;
    EXPECT_TRUE(open_with(1));
    EXPECT_TRUE(open_with(most));
    EXPECT_FALSE(open_with(most + 1));
    EXPECT_FALSE(open_with(255));
    EXPECT_FALSE(open_with(0));
}

// --- AVTP tu: IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2 and Annex B.1.1 ---

TEST(talker_tu, set_for_a_quarter_second_after_a_grandmaster_change_and_while_none_is_in_force)
{
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::nanoseconds;
    using std::chrono::seconds;
    constexpr nanoseconds WINDOW{avb_entity::TalkerStreams::TU_AFTER_GM_CHANGE_NS};
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    EXPECT_FALSE(talker.timestamp_uncertain(Raw{seconds{1}}));  // nothing told: certain

    talker.notify_grandmaster_changed(Raw{seconds{10}});
    EXPECT_TRUE(talker.timestamp_uncertain(Raw{seconds{10}}));
    EXPECT_TRUE(talker.timestamp_uncertain(Raw{seconds{10}} + WINDOW - nanoseconds{1}));
    EXPECT_FALSE(talker.timestamp_uncertain(Raw{seconds{10}} + WINDOW));

    talker.notify_grandmaster_lost();
    EXPECT_TRUE(talker.timestamp_uncertain(Raw{seconds{100}}));  // until one is in force, however long
    talker.notify_grandmaster_changed(Raw{seconds{200}});
    EXPECT_TRUE(talker.timestamp_uncertain(Raw{seconds{200}} + nanoseconds{1}));
    EXPECT_FALSE(talker.timestamp_uncertain(Raw{seconds{200}} + WINDOW));
}

// A grandmaster that comes into force so late that its window would end past the last instant there is:
// the window ends there, and tu is set until then.
TEST(talker_tu, a_window_that_would_end_past_the_last_instant_ends_there)
{
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::nanoseconds;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    Raw const late = Raw::max() - nanoseconds{1'000};
    talker.notify_grandmaster_changed(late);
    EXPECT_TRUE(talker.timestamp_uncertain(late));
    EXPECT_TRUE(talker.timestamp_uncertain(Raw::max() - nanoseconds{1}));
}

// The calls that take nanoseconds are as they were: the same window, on whatever clock the caller
// times tu on, with 0 for an instant never told.
TEST(talker_tu, the_calls_that_take_nanoseconds_time_the_same_window)
{
    constexpr int64_t SECOND_NS = 1'000'000'000;
    constexpr int64_t WINDOW_NS = avb_entity::TalkerStreams::TU_AFTER_GM_CHANGE_NS;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    EXPECT_FALSE(talker.timestamp_uncertain(0));  // nothing told: certain

    talker.notify_grandmaster_changed(10 * SECOND_NS);
    EXPECT_TRUE(talker.timestamp_uncertain(10 * SECOND_NS));
    EXPECT_TRUE(talker.timestamp_uncertain((10 * SECOND_NS) + WINDOW_NS - 1));
    EXPECT_FALSE(talker.timestamp_uncertain((10 * SECOND_NS) + WINDOW_NS));
    EXPECT_TRUE(talker.timestamp_uncertain(avb_entity::TalkerStreams::RawTimePoint{std::chrono::seconds{10}}));  // one state
    EXPECT_FALSE(talker.timestamp_uncertain(0));  // an instant never told is in no window

    talker.notify_grandmaster_lost();
    EXPECT_TRUE(talker.timestamp_uncertain(100 * SECOND_NS));
    EXPECT_TRUE(talker.timestamp_uncertain(0));
    talker.notify_grandmaster_changed(int64_t{0});  // stamped by a caller told no time: no window
    EXPECT_FALSE(talker.timestamp_uncertain(int64_t{1}));
}

// The talker reads no clock: the AVTPDUs of a media wake take their tu at the instant the wake was
// told, and an instant never told is in no window.
TEST(talker_tu, an_avtpdu_takes_its_tu_at_the_wake_the_talker_was_told)
{
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::nanoseconds;
    using std::chrono::seconds;
    constexpr nanoseconds WINDOW{avb_entity::TalkerStreams::TU_AFTER_GM_CHANGE_NS};
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    EXPECT_FALSE(talker.wake_timestamp_uncertain());  // told nothing at all

    talker.notify_grandmaster_changed(Raw{seconds{50}});
    EXPECT_FALSE(talker.wake_timestamp_uncertain());  // a window, and no wake told: not in it
    talker.tell_wake_time(Raw{seconds{50}} + nanoseconds{125'000});
    EXPECT_TRUE(talker.wake_timestamp_uncertain());
    talker.tell_wake_time(Raw{seconds{50}} + WINDOW);
    EXPECT_FALSE(talker.wake_timestamp_uncertain());

    talker.notify_grandmaster_lost();
    EXPECT_TRUE(talker.wake_timestamp_uncertain());  // no grandmaster: tu whatever the wake
    talker.tell_wake_time(Raw{});
    EXPECT_TRUE(talker.wake_timestamp_uncertain());

    // A grandmaster change stamped by a reactor that was told no time opens no window.
    talker.notify_grandmaster_changed(Raw{});
    talker.tell_wake_time(Raw{nanoseconds{1}});
    EXPECT_FALSE(talker.wake_timestamp_uncertain());
}

// Milan v1.3 8.3.4: each AVB interface is its own gPTP end station. An interface that follows no
// grandmaster marks its own streams and no other's, the media clock's interface included: its clock
// runs on, and the timestamps made from it for the other interface are as good as they were.
TEST(talker_tu, an_interface_that_follows_no_grandmaster_marks_its_own_streams_alone)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::seconds;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};

    talker.notify_grandmaster_lost(avb_entity::TalkerStreams::MEDIA_CLOCK_INTERFACE);
    EXPECT_TRUE(talker.timestamp_uncertain(0, Raw{seconds{100}}));
    EXPECT_FALSE(talker.timestamp_uncertain(1, Raw{seconds{100}}));
    EXPECT_FALSE(talker.timestamp_uncertain(1, int64_t{0}));

    talker.notify_grandmaster_lost(1);
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{100}}));

    talker.notify_grandmaster_changed(1, Raw{});  // interface 1 follows one again, told no time: no window
    EXPECT_FALSE(talker.timestamp_uncertain(1, Raw{seconds{100}}));
    EXPECT_TRUE(talker.timestamp_uncertain(0, Raw{seconds{100}}));  // interface 0 still follows none
}

// A grandmaster that comes into force on an interface opens the window on that interface's streams.
// On the media clock's interface the time every timestamp is made from is about to move, so the
// window opens on every interface, and one that follows no grandmaster still follows none.
TEST(talker_tu, a_grandmaster_on_the_media_clocks_interface_opens_the_window_on_every_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::nanoseconds;
    using std::chrono::seconds;
    constexpr nanoseconds WINDOW{avb_entity::TalkerStreams::TU_AFTER_GM_CHANGE_NS};
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};

    talker.notify_grandmaster_changed(1, Raw{seconds{10}});  // interface 1's own: its streams alone
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{10}}));
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{10}} + WINDOW - nanoseconds{1}));
    EXPECT_FALSE(talker.timestamp_uncertain(1, Raw{seconds{10}} + WINDOW));
    EXPECT_FALSE(talker.timestamp_uncertain(0, Raw{seconds{10}}));

    talker.notify_grandmaster_changed(0, Raw{seconds{20}});  // the media clock's: every interface
    for (uint16_t const i : {uint16_t{0}, uint16_t{1}}) {
        EXPECT_TRUE(talker.timestamp_uncertain(i, Raw{seconds{20}}));
        EXPECT_TRUE(talker.timestamp_uncertain(i, Raw{seconds{20}} + WINDOW - nanoseconds{1}));
        EXPECT_FALSE(talker.timestamp_uncertain(i, Raw{seconds{20}} + WINDOW));
    }

    talker.notify_grandmaster_lost(1);
    talker.notify_grandmaster_changed(0, Raw{seconds{30}});
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{30}} + WINDOW));  // it follows none, window or no window
    EXPECT_FALSE(talker.timestamp_uncertain(0, Raw{seconds{30}} + WINDOW));

    // A window interface 1 has is not cut short by a change on interface 0 that was told no time.
    talker.notify_grandmaster_changed(1, Raw{seconds{40}});
    talker.notify_grandmaster_changed(0, Raw{});
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{40}} + nanoseconds{1}));
    EXPECT_FALSE(talker.timestamp_uncertain(0, Raw{seconds{40}} + nanoseconds{1}));
}

// The calls that name no interface tell every interface, as an owner on one network always did.
TEST(talker_tu, the_calls_that_name_no_interface_tell_every_interface)
{
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::seconds;
    constexpr std::chrono::nanoseconds WINDOW{avb_entity::TalkerStreams::TU_AFTER_GM_CHANGE_NS};
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    auto const all = [&talker](Raw const at) {
        size_t uncertain = 0;
        for (size_t i = 0; i < nanoavb::MAX_AVB_INTERFACES; ++i) {
            uncertain += talker.timestamp_uncertain(static_cast<uint16_t>(i), at) ? 1U : 0U;
        }
        return uncertain;
    };

    talker.notify_grandmaster_lost();
    EXPECT_EQ(all(Raw{seconds{5}}), nanoavb::MAX_AVB_INTERFACES);
    talker.notify_grandmaster_changed(Raw{seconds{10}});
    EXPECT_EQ(all(Raw{seconds{10}}), nanoavb::MAX_AVB_INTERFACES);
    EXPECT_EQ(all(Raw{seconds{10}} + WINDOW), size_t{0});

    // An interface the build has no room for: told nothing, and certain.
    auto const past = static_cast<uint16_t>(nanoavb::MAX_AVB_INTERFACES);
    talker.notify_grandmaster_lost(past);
    talker.notify_grandmaster_changed(past, Raw{seconds{20}});
    EXPECT_FALSE(talker.timestamp_uncertain(past, Raw{seconds{20}}));
    EXPECT_EQ(all(Raw{seconds{20}}), size_t{0});
}

// The AVTPDUs of a stream carry the tu of the AVB interface the stream is on.
TEST(talker_tu, an_avtpdu_carries_the_tu_of_its_streams_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port0;
    StreamPort port1;
    EXPECT_TRUE(port0.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(
        port1.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 2}, .interface_index = 2}).has_value());
    EXPECT_TRUE(talker.open_tx(port0).has_value());
    EXPECT_TRUE(talker.open_tx_on(1, port1).has_value());
    avb_entity::StreamSpec on_0{};
    on_0.index = 2;
    on_0.format_word = 0x020702200200C000ULL;  // AAF 96k int32 8ch
    on_0.format = avb_entity::decode_stream_format(on_0.format_word);
    avb_entity::StreamSpec on_1 = on_0;
    on_1.index = 3;
    on_1.avb_interface_index = 1;
    EXPECT_TRUE(talker.open_stream(on_0, {}, {}).has_value());
    EXPECT_TRUE(talker.open_stream(on_1, {}, {}).has_value());
    auto* const slot_0 = talker.slot_for(2);
    auto* const slot_1 = talker.slot_for(3);
    EXPECT_TRUE((slot_0 != nullptr) && (slot_1 != nullptr));
    if ((slot_0 == nullptr) || (slot_1 == nullptr)) {
        return;
    }
    std::vector<float> const audio(size_t{slot_0->aaf_samples} * on_0.format.channels);
    // The tu of the next AVTPDU of the stream in @p slot, as it leaves @p port.
    auto const tu_sent = [&talker, &audio](avb_entity::TalkerStreamSlot& slot, StreamPort& port) -> std::optional<bool> {
        constexpr size_t TAGGED_HEADER_LENGTH = 18;
        talker.transmit_aaf(slot, talker.presentation_for(slot, 0), slot.aaf_samples, audio);
        auto const sent = port.test_port()->pop_tx();
        if (!sent.has_value()) {
            return std::nullopt;
        }
        auto const pdu = statusbar::avtp::aaf_parse_header(
            std::span<uint8_t const>{sent->frame.data(), sent->frame.size()}.subspan(TAGGED_HEADER_LENGTH));
        return pdu.has_value() ? std::optional{pdu->tu()} : std::nullopt;
    };
    EXPECT_TRUE(tu_sent(*slot_0, port0) == std::optional{false});
    EXPECT_TRUE(tu_sent(*slot_1, port1) == std::optional{false});

    talker.notify_grandmaster_lost(0);  // interface 0's network fails
    EXPECT_TRUE(tu_sent(*slot_0, port0) == std::optional{true});
    EXPECT_TRUE(tu_sent(*slot_1, port1) == std::optional{false});

    talker.notify_grandmaster_changed(0, avb_entity::TalkerStreams::RawTimePoint{});
    talker.notify_grandmaster_lost(1);  // and now interface 1's
    EXPECT_TRUE(tu_sent(*slot_0, port0) == std::optional{false});
    EXPECT_TRUE(tu_sent(*slot_1, port1) == std::optional{true});

    // The same of a CRF stream on interface 1, and of the header a data plane beside the port is given.
    avb_entity::StreamSpec crf{};
    crf.index = 4;
    crf.format_word = 0x041060010000BB80ULL;  // CRF 48k
    crf.format = avb_entity::decode_stream_format(crf.format_word);
    crf.avb_interface_index = 1;
    EXPECT_TRUE(talker.open_stream(crf, {}, {}).has_value());
    auto* const crf_slot = talker.slot_for(4);
    EXPECT_TRUE(crf_slot != nullptr);
    if (crf_slot == nullptr) {
        return;
    }
    // The tu of the next CRF AVTPDU of @p slot, as it leaves port1.
    auto const crf_tu_sent = [&talker, &port1](avb_entity::TalkerStreamSlot& slot) -> std::optional<bool> {
        constexpr size_t TAGGED_HEADER_LENGTH = 18;
        std::vector<uint64_t> const timestamps(slot.crf->timestamps_per_packet, uint64_t{1'000'000});
        (void)talker.transmit_crf_raw(slot, timestamps);
        auto const sent = port1.test_port()->pop_tx();
        if (!sent.has_value()) {
            return std::nullopt;
        }
        auto const pdu = statusbar::avtp::crf_parse_header(
            std::span<uint8_t const>{sent->frame.data(), sent->frame.size()}.subspan(TAGGED_HEADER_LENGTH));
        return pdu.has_value() ? std::optional{pdu->tu()} : std::nullopt;
    };
    EXPECT_TRUE(crf_tu_sent(*crf_slot) == std::optional{true});
    EXPECT_TRUE(talker.offload_header_for(*slot_1, false).tu);
    EXPECT_FALSE(talker.offload_header_for(*slot_0, false).tu);
    talker.notify_grandmaster_changed(1, avb_entity::TalkerStreams::RawTimePoint{});
    talker.notify_grandmaster_lost(0);
    EXPECT_TRUE(crf_tu_sent(*crf_slot) == std::optional{false});
    EXPECT_FALSE(talker.offload_header_for(*slot_1, false).tu);
    EXPECT_TRUE(talker.offload_header_for(*slot_0, false).tu);
}

TEST(talker_tx_counters, signal_presence_is_unreported_until_set_and_kept_to_sixty_channels)
{
    // Milan v1.3 Section 5.3.7.7.1: channels 0-59 in two counters; nothing until the entity reports.
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, nullptr};
    EXPECT_FALSE(talker.signal_presence(3).has_value());
    EXPECT_TRUE(talker.set_signal_presence(3, 0).has_value());
    EXPECT_EQ(talker.signal_presence(3), std::optional<uint64_t>{0});  // reported: no signal
    EXPECT_TRUE(talker.set_signal_presence(3, ~uint64_t{0}).has_value());
    EXPECT_EQ(talker.signal_presence(3), std::optional<uint64_t>{(uint64_t{1} << 60U) - 1U});
    EXPECT_FALSE(talker.signal_presence(4).has_value());  // each stream its own
    auto const past = static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS);
    EXPECT_FALSE(talker.set_signal_presence(past, 1).has_value());
    EXPECT_FALSE(talker.signal_presence(past).has_value());
}

// --- A talker stream sent beside the stream port ---

namespace {

using Sent = avb_entity::TalkerStreams::OffloadSent;

/// STREAM_START and STREAM_STOP of STREAM_OUTPUT @p index.
auto starts_stops_for(avb_entity::TalkerStreams const& talker, uint16_t const index) -> std::array<uint32_t, 2>
{
    uint32_t const changes = talker.tx_counters(index)->streaming_changes.load();
    return {avb_entity::stream_starts(changes), avb_entity::stream_stops(changes)};
}

}  // namespace

TEST(talker_offload, the_data_plane_starts_at_the_kit_s_sequence_with_a_pending_restart_applied)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_TRUE(send_mr(talker, slot, 2) == std::vector<bool>(2, false));
    EXPECT_TRUE(slot.aaf.has_value());
    slot.aaf->sequence_num = 42;  // where the kit's own path left it

    auto header = talker.offload_header(slot);
    EXPECT_EQ(header.sequence_num, uint8_t{42});
    EXPECT_FALSE(header.mr);
    EXPECT_FALSE(header.tu);
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    header = talker.offload_header(slot);
    EXPECT_TRUE(header.mr);  // toggled as for the kit's next AVTPDU, and held
    EXPECT_EQ(slot.mr_hold, avb_entity::TalkerStreams::MR_HOLD_PDUS);
    EXPECT_TRUE(talker.offload_header(slot).mr);
    EXPECT_EQ(talker.tx_counters(3)->pdus.load(), 2U);  // a header sends nothing
}

TEST(talker_offload, what_it_sent_counts_as_the_kit_s_own_and_the_kit_goes_on_from_its_sequence)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_TRUE(slot.aaf.has_value() && slot.reframer.has_value());
    auto& aaf = *slot.aaf;
    auto& reframer = *slot.reframer;
    std::array<float, 6 * 8> const audio{};  // 6 frames of the format's 8 channels
    reframer.push(audio, 6, 0);              // a block the kit's own path held

    auto const header = talker.notify_offload_sent(slot, true, Sent{.pdus = 10, .tu_pdus = 3, .next_sequence = 10});
    EXPECT_EQ(header.sequence_num, uint8_t{10});
    auto const* const c = talker.tx_counters(3);
    EXPECT_EQ(c->pdus.load(), 10U);
    EXPECT_EQ(c->tu_pdus.load(), 3U);
    EXPECT_EQ(slot.tx_packets, 10U);
    EXPECT_EQ(slot.aaf->sequence_num, uint8_t{10});          // the kit's own path goes on from it
    EXPECT_EQ(slot.reframer->buffered_frames(), size_t{0});  // and starts clean

    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 2, .tu_pdus = 5, .next_sequence = 12});
    EXPECT_EQ(c->tu_pdus.load(), 5U);  // at most the AVTPDUs sent
    (void)talker.notify_offload_sent(slot, true, Sent{});
    EXPECT_EQ(aaf.sequence_num, uint8_t{12});  // nothing sent: nothing moves
    EXPECT_EQ(c->pdus.load(), 12U);
    EXPECT_EQ(c->mr_toggles.load(), 0U);
}

// AVTPDUs the data plane numbered but did not send move the sequence on, as a lost AVTPDU's would, and count nowhere
TEST(talker_offload, dropped_avtpdus_move_the_sequence_and_count_nowhere)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_TRUE(slot.aaf.has_value());
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 4, .next_sequence = 4});
    auto const header = talker.notify_offload_sent(slot, true, Sent{.next_sequence = 7, .dropped = 3});
    EXPECT_EQ(header.sequence_num, uint8_t{7});
    EXPECT_EQ(slot.aaf->sequence_num, uint8_t{7});  // the kit's own path goes on past them
    auto const* const c = talker.tx_counters(3);
    EXPECT_EQ(c->pdus.load(), 4U);
    EXPECT_EQ(slot.tx_packets, 4U);
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 1, .next_sequence = 10, .dropped = 2});
    EXPECT_EQ(slot.aaf->sequence_num, uint8_t{10});
    EXPECT_EQ(c->pdus.load(), 5U);
}

TEST(talker_offload, the_stream_starts_and_stops_as_its_gate_and_stop_streaming_have_it)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 2);
    (void)talker.notify_offload_sent(slot, false, {});
    EXPECT_TRUE((starts_stops_for(talker, 2) == std::array{0U, 0U}));
    (void)talker.notify_offload_sent(slot, true, {});
    EXPECT_TRUE((starts_stops_for(talker, 2) == std::array{1U, 0U}));
    talker.set_stream_stopped(2, true);
    (void)talker.notify_offload_sent(slot, true, {});
    EXPECT_TRUE((starts_stops_for(talker, 2) == std::array{1U, 1U}));
    talker.set_stream_stopped(2, false);
    (void)talker.notify_offload_sent(slot, true, {});
    (void)talker.notify_offload_sent(slot, false, {});
    EXPECT_TRUE((starts_stops_for(talker, 2) == std::array{2U, 2U}));
}

// IEEE 1722-2016 Clause 4.4.4.3: a toggle holds for MR_HOLD_PDUS AVTPDUs sent; a restart within the hold
// toggles mr at the first header after it, and MEDIA_RESET counts each toggle the AVTPDUs carry.
TEST(talker_offload, the_mr_hold_runs_down_by_the_avtpdus_reported)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 4, .next_sequence = 4});
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(talker.offload_header(slot).mr);
    EXPECT_TRUE(talker.notify_offload_sent(slot, true, Sent{.pdus = 5, .next_sequence = 9}).mr);
    EXPECT_EQ(slot.mr_hold, uint8_t{3});
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(talker.notify_offload_sent(slot, true, Sent{.pdus = 2, .next_sequence = 11}).mr);   // still held
    EXPECT_FALSE(talker.notify_offload_sent(slot, true, Sent{.pdus = 1, .next_sequence = 12}).mr);  // the hold is over
    EXPECT_EQ(talker.tx_counters(3)->mr_toggles.load(), 1U);
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 1, .next_sequence = 13});
    EXPECT_EQ(talker.tx_counters(3)->mr_toggles.load(), 2U);
}

// With last_mr, a toggle is counted, and its hold run down, only by the AVTPDUs the wire shows carrying it.
TEST(talker_offload, with_last_mr_a_toggle_counts_once_the_wire_carries_it)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 4, .next_sequence = 4, .last_mr = false});
    EXPECT_TRUE(talker.toggle_media_clock_restart(3).has_value());
    EXPECT_TRUE(talker.offload_header(slot).mr);
    auto const* const c = talker.tx_counters(3);

    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 4, .next_sequence = 8, .last_mr = false});
    EXPECT_EQ(c->mr_toggles.load(), 0U);  // latched before the new mr
    EXPECT_EQ(slot.mr_hold, avb_entity::TalkerStreams::MR_HOLD_PDUS);
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 4, .next_sequence = 12, .last_mr = true});
    EXPECT_EQ(c->mr_toggles.load(), 1U);
    EXPECT_EQ(slot.mr_hold, uint8_t{7});  // the last of the four carried it
    (void)talker.notify_offload_sent(slot, true, Sent{.pdus = 7, .next_sequence = 19, .last_mr = true});
    EXPECT_EQ(slot.mr_hold, uint8_t{0});
    EXPECT_EQ(c->mr_toggles.load(), 1U);
}

// IEEE 1722-2016 Clause 4.4.4.3: restarts owed while nothing is sent toggle mr once, at the first AVTPDU
// after; reports on closed ticks run no hold down and arm none, so no second toggle follows.
TEST(talker_offload, restarts_owed_while_the_gate_is_closed_toggle_mr_once_when_it_opens)
{
    ptpclient::MediaClockGenerator mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    (void)mc.advance(1'000'000'000, 1.0, 6);
    auto& slot = open_aaf_output(talker, 3);
    EXPECT_FALSE(talker.notify_offload_sent(slot, true, {}).mr);
    EXPECT_FALSE(talker.notify_offload_sent(slot, true, Sent{.pdus = 2, .next_sequence = 2}).mr);

    (void)mc.advance(9'000'000'000, 1.0, 6);  // gPTP stepped: a re-anchor, on one closed tick
    EXPECT_FALSE(talker.notify_offload_sent(slot, false, {}).mr);
    (void)mc.advance(1'000'000'000, 1.0, 6);  // and another, on the next
    EXPECT_FALSE(talker.notify_offload_sent(slot, false, {}).mr);
    EXPECT_EQ(slot.mr_hold, uint8_t{0});
    EXPECT_EQ(mc.step_count(), 2U);

    EXPECT_TRUE(talker.notify_offload_sent(slot, true, {}).mr);  // the gate opens: one toggle
    for (uint8_t seq = 2; seq < 26; seq += 8) {
        EXPECT_TRUE(talker.notify_offload_sent(slot, true, Sent{.pdus = 8, .next_sequence = static_cast<uint8_t>(seq + 8)}).mr);
    }
    EXPECT_EQ(talker.tx_counters(3)->mr_toggles.load(), 1U);  // MEDIA_RESET
}

// Milan v1.3 Section 4.3.5.2 and Annex B.1.1: the header carries tu as the kit's own AVTPDUs would.
TEST(talker_offload, the_header_carries_tu_while_the_kit_s_avtpdus_would)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    auto& slot = open_aaf_output(talker, 3);
    using Raw = avb_entity::TalkerStreams::RawTimePoint;
    using std::chrono::nanoseconds;
    using std::chrono::seconds;
    constexpr nanoseconds WINDOW{avb_entity::TalkerStreams::TU_AFTER_GM_CHANGE_NS};
    talker.tell_wake_time(Raw{seconds{300}});
    EXPECT_FALSE(talker.offload_header(slot).tu);  // before the first grandmaster notice
    talker.notify_grandmaster_lost();
    EXPECT_TRUE(talker.offload_header(slot).tu);

    talker.notify_grandmaster_changed(Raw{seconds{301}});  // the reactor cycle's instant
    talker.tell_wake_time(Raw{seconds{301}} + WINDOW - nanoseconds{1});
    EXPECT_TRUE(talker.offload_header(slot).tu);  // a wake within the window after the change
    talker.tell_wake_time(Raw{seconds{301}} + WINDOW);
    EXPECT_FALSE(talker.notify_offload_sent(slot, true, Sent{.pdus = 1, .next_sequence = 1}).tu);  // one from its end
    talker.tell_wake_time(Raw{});
    EXPECT_FALSE(talker.offload_header(slot).tu);  // a wake never told is in no window
}

// --- Stream frame templates: IEEE 1722-2016 Clauses 4.4.3, 7.2 and 10.4 ---

namespace {

/// A small deterministic generator, so a failing case can be found again.
struct Lcg
{
    uint64_t state{0x2545F4914F6CDD1DULL};
    auto next(uint32_t const bound) -> uint32_t
    {
        state = (state * 6364136223846793005ULL) + 1442695040888963407ULL;
        return static_cast<uint32_t>((state >> 33U) % bound);
    }
};

auto eui48_for(Lcg& rng) -> ieee::Eui48
{
    ieee::Eui48 mac{};
    for (auto& octet : mac.value) {
        octet = static_cast<uint8_t>(rng.next(256));
    }
    return mac;
}

/// Where a frame goes and how it is tagged.
struct Addressing
{
    ieee::Eui48 dest{};
    ieee::Eui48 src{};
    uint16_t vid{2};
    uint8_t pcp{3};

    [[nodiscard]] auto header() const -> ieee::EthernetFrame { return avb_entity::stream_frame_header(dest, src, vid, pcp); }
};

auto addressing_for(Lcg& rng) -> Addressing
{
    return {
        .dest = eui48_for(rng),
        .src = eui48_for(rng),
        .vid = static_cast<uint16_t>(1 + rng.next(4094)),
        .pcp = static_cast<uint8_t>(rng.next(8))};
}

/// The frame headers transmit_aaf() sends: aaf_stream_serialize()'s header behind build_stream_frame().
auto aaf_frame_headers(
    avtp::AafStreamOutputContext ctx,
    uint16_t const frames,
    uint32_t const timestamp,
    bool const mr,
    bool const tu,
    Addressing const& eth) -> std::vector<uint8_t>
{
    std::vector<uint8_t> payload(static_cast<size_t>(frames) * ctx.channel_count * avtp::aaf_bytes_per_sample(ctx.format));
    avtp::AafPdu pdu{};
    auto const silence = [](uint8_t, std::span<float> dest) { std::ranges::fill(dest, 0.0F); };
    EXPECT_EQ(avtp::aaf_stream_serialize(ctx, pdu, payload, frames, uint64_t{timestamp}, silence), payload.size());
    pdu.set_tu(tu);
    pdu.set_mr(mr);
    std::array<uint8_t, avtp::AafPdu::HEADER_LENGTH> header{};
    span_store(std::span<uint8_t>{header}, pdu);
    std::vector<uint8_t> frame(64);
    auto const length = avb_entity::build_stream_frame(frame, eth.dest, eth.src, eth.vid, eth.pcp, header);
    frame.resize(length);
    return frame;
}

/// The frame headers transmit_crf() sends for @p ctx's next AVTPDU.
auto crf_frame_headers(avtp::CrfStreamOutputContext const& ctx, bool const mr, bool const tu, Addressing const& eth)
    -> std::vector<uint8_t>
{
    avtp::CrfPdu pdu{};
    pdu.init_audio_sample(ctx.stream_id, ctx.base_frequency, ctx.pull, ctx.timestamp_interval, ctx.timestamps_per_packet);
    pdu.set_sequence_num(ctx.sequence_num);
    pdu.set_tu(tu);
    pdu.set_mr(mr);
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH> header{};
    span_store(std::span<uint8_t>{header}, pdu);
    std::vector<uint8_t> frame(64);
    auto const length = avb_entity::build_stream_frame(frame, eth.dest, eth.src, eth.vid, eth.pcp, header);
    frame.resize(length);
    return frame;
}

/// @p tmpl written for one frame, as many octets as its header.
auto written_for(
    avb_entity::StreamFrameTemplate const& tmpl, uint8_t const sequence, uint32_t const timestamp, bool const mr, bool const tu)
    -> std::vector<uint8_t>
{
    std::vector<uint8_t> out(tmpl.length);
    EXPECT_TRUE(tmpl.write(sequence, timestamp, mr, tu, out));
    return out;
}

constexpr std::array<avtp::AafFormat, 4> AAF_FORMATS{
    avtp::AafFormat::float_32bit, avtp::AafFormat::int_32bit, avtp::AafFormat::int_24bit, avtp::AafFormat::int_16bit};
constexpr std::array<avtp::AafSampleRate, 3> AAF_RATES{
    avtp::AafSampleRate::rate_44_1_khz, avtp::AafSampleRate::rate_48_khz, avtp::AafSampleRate::rate_96_khz};

}  // namespace

TEST(stream_frame_template, the_aaf_template_s_fields_sit_where_ieee_1722_puts_them)
{
    avtp::AafStreamOutputContext const ctx{tsn::StreamId{}, avtp::AafFormat::int_32bit, avtp::AafSampleRate::rate_48_khz, 8, 32, 0};
    auto const tmpl = avb_entity::aaf_frame_template(ctx, 6, avb_entity::stream_frame_header({}, {}, 2, 3));
    EXPECT_TRUE(tmpl.has_value());
    EXPECT_EQ(tmpl->length, size_t{42});
    EXPECT_EQ(tmpl->mr_offset, size_t{19});  // octet 1 of the AVTPDU, behind 18 octets of tagged header
    EXPECT_EQ(tmpl->sequence_offset, size_t{20});
    EXPECT_EQ(tmpl->tu_offset, size_t{21});
    EXPECT_EQ(tmpl->timestamp_offset, size_t{30});
    EXPECT_EQ(tmpl->bytes[18], uint8_t{0x02});  // subtype AAF
    EXPECT_EQ(tmpl->bytes[19], uint8_t{0x81});  // sv, tv; mr clear
    EXPECT_EQ(tmpl->bytes[21], uint8_t{0x00});  // tu clear
    EXPECT_EQ(tmpl->bytes[38], uint8_t{0x00});  // stream_data_length 6 x 8 x 4 = 192
    EXPECT_EQ(tmpl->bytes[39], uint8_t{0xC0});
}

TEST(stream_frame_template, the_crf_template_s_fields_sit_where_ieee_1722_puts_them)
{
    avtp::CrfStreamOutputContext const ctx{
        tsn::StreamId{}, avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, 96, 1};
    auto const tmpl = avb_entity::crf_frame_template(ctx, avb_entity::stream_frame_header({}, {}, 2, 3));
    EXPECT_TRUE(tmpl.has_value());
    EXPECT_EQ(tmpl->length, size_t{38});
    EXPECT_EQ(tmpl->mr_offset, size_t{19});  // mr and tu share octet 1 (Clause 10.4)
    EXPECT_EQ(tmpl->tu_offset, size_t{19});
    EXPECT_EQ(tmpl->sequence_offset, size_t{20});
    EXPECT_EQ(tmpl->timestamp_offset, size_t{0});  // its timestamps are its payload
    EXPECT_EQ(tmpl->bytes[18], uint8_t{0x04});     // subtype CRF
}

TEST(stream_frame_template, written_an_aaf_template_is_the_header_the_talker_sends)
{
    Lcg rng{};
    for (int i = 0; i < 2000; ++i) {
        auto const format = AAF_FORMATS[rng.next(AAF_FORMATS.size())];
        auto const channels = static_cast<uint16_t>(1 + rng.next(8));
        auto const frames = static_cast<uint16_t>(1 + rng.next(12));
        tsn::StreamId const stream_id{eui48_for(rng), static_cast<uint16_t>(rng.next(0x1'0000))};
        avtp::AafStreamOutputContext ctx{stream_id, format, AAF_RATES[rng.next(AAF_RATES.size())], channels, 32, 0};
        ctx.sequence_num = static_cast<uint8_t>(rng.next(256));
        auto const eth = addressing_for(rng);
        uint32_t const timestamp = rng.next(0xFFFF'FFFFU);
        bool const mr = rng.next(2) != 0;
        bool const tu = rng.next(2) != 0;

        auto const tmpl = avb_entity::aaf_frame_template(ctx, frames, eth.header());
        EXPECT_TRUE(tmpl.has_value());
        EXPECT_TRUE(
            written_for(*tmpl, ctx.sequence_num, timestamp, mr, tu) == aaf_frame_headers(ctx, frames, timestamp, mr, tu, eth));
    }
}

TEST(stream_frame_template, written_a_crf_template_is_the_header_the_talker_sends)
{
    Lcg rng{};
    for (int i = 0; i < 500; ++i) {
        tsn::StreamId const stream_id{eui48_for(rng), static_cast<uint16_t>(rng.next(0x1'0000))};
        avtp::CrfStreamOutputContext ctx{
            stream_id,
            avtp::CrfType::audio_sample,
            rng.next(2) != 0 ? 48'000U : 96'000U,
            avtp::CrfPull::multiply_1_0,
            static_cast<uint16_t>(1 + rng.next(192)),
            static_cast<uint16_t>(1 + rng.next(avb_entity::TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU))};
        ctx.sequence_num = static_cast<uint8_t>(rng.next(256));
        auto const eth = addressing_for(rng);
        bool const mr = rng.next(2) != 0;
        bool const tu = rng.next(2) != 0;

        auto const tmpl = avb_entity::crf_frame_template(ctx, eth.header());
        EXPECT_TRUE(tmpl.has_value());
        EXPECT_TRUE(written_for(*tmpl, ctx.sequence_num, 0, mr, tu) == crf_frame_headers(ctx, mr, tu, eth));
    }
}

TEST(stream_frame_template, a_frame_the_talker_would_not_send_has_no_template)
{
    auto const eth = avb_entity::stream_frame_header({}, {}, 2, 3);
    avtp::AafStreamOutputContext const aaf{tsn::StreamId{}, avtp::AafFormat::int_32bit, avtp::AafSampleRate::rate_48_khz, 8, 32, 0};
    EXPECT_FALSE(avb_entity::aaf_frame_template(aaf, 0, eth).has_value());   // no frames
    EXPECT_TRUE(avb_entity::aaf_frame_template(aaf, 46, eth).has_value());   // 24 + 1472 octets: an Ethernet payload
    EXPECT_FALSE(avb_entity::aaf_frame_template(aaf, 47, eth).has_value());  // 24 + 1504: past one
    avtp::AafStreamOutputContext const unlaid{
        tsn::StreamId{}, avtp::AafFormat::user_specified, avtp::AafSampleRate::rate_48_khz, 8, 32, 0};
    EXPECT_FALSE(avb_entity::aaf_frame_template(unlaid, 6, eth).has_value());  // no byte layout

    auto crf_template_for = [&](uint16_t const timestamps) {
        avtp::CrfStreamOutputContext const crf{
            tsn::StreamId{}, avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, 96, timestamps};
        return avb_entity::crf_frame_template(crf, eth).has_value();
    };
    EXPECT_FALSE(crf_template_for(0));
    EXPECT_TRUE(crf_template_for(avb_entity::TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU));
    EXPECT_FALSE(crf_template_for(avb_entity::TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU + 1));
}

TEST(stream_frame_template, write_leaves_a_buffer_too_short_for_the_headers_alone)
{
    avtp::CrfStreamOutputContext const ctx{
        tsn::StreamId{}, avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, 96, 1};
    auto const tmpl = avb_entity::crf_frame_template(ctx, avb_entity::stream_frame_header({}, {}, 2, 3));
    EXPECT_TRUE(tmpl.has_value());
    std::vector<uint8_t> out(tmpl->length - 1, 0xEE);
    EXPECT_FALSE(tmpl->write(7, 0, true, true, out));
    EXPECT_TRUE(std::ranges::all_of(out, [](uint8_t const b) { return b == 0xEE; }));
}

TEST(stream_frame_template, a_talker_stream_s_template_follows_its_destination_and_the_vlan_in_force)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        mc,
        gptp_now,
        std::pmr::get_default_resource()};
    ieee::Eui48 const dest{0x91, 0xE0, 0xF0, 0x00, 0x0E, 0x80};
    ieee::Eui48 const src{0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    auto open = [&talker, &dest](uint16_t const index, uint64_t const word) {
        avb_entity::StreamSpec spec{};
        spec.index = index;
        spec.format_word = word;
        spec.format = avb_entity::decode_stream_format(word);
        EXPECT_TRUE(talker.open_stream(spec, {}, dest).has_value());
    };
    open(0, 0x0205022002006000ULL);  // AAF 48k int32 8ch, 6 frames
    open(1, 0x041060010000BB80ULL);  // CRF 48k
    open(2, 0x00A0020840000800ULL);  // AM824: no template

    talker.set_vlan(0x123, 5);
    Addressing const tagged{.dest = dest, .src = src, .vid = 0x123, .pcp = 5};
    auto const aaf = talker.frame_template(0, src);
    EXPECT_TRUE(aaf.has_value());
    auto const& aaf_slot = *talker.slot_for(0);
    EXPECT_TRUE(aaf_slot.aaf.has_value());
    EXPECT_TRUE(
        written_for(*aaf, 0, 0, false, false) == aaf_frame_headers(*aaf_slot.aaf, aaf_slot.aaf_samples, 0, false, false, tagged));
    EXPECT_EQ(aaf->bytes[14], uint8_t{0xA1});  // PCP 5, VID 0x123
    EXPECT_EQ(aaf->bytes[15], uint8_t{0x23});

    auto const crf = talker.frame_template(1, src);
    EXPECT_TRUE(crf.has_value());
    auto const& crf_ctx = talker.slot_for(1)->crf;
    EXPECT_TRUE(crf_ctx.has_value());
    EXPECT_TRUE(written_for(*crf, 0, 0, false, false) == crf_frame_headers(*crf_ctx, false, false, tagged));
    EXPECT_FALSE(talker.frame_template(2, src).has_value());
    EXPECT_FALSE(talker.frame_template(3, src).has_value());  // no stream there
}

TEST(stream_frame_template, each_change_of_a_stream_s_frames_is_told_and_nothing_else)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        mc,
        gptp_now,
        std::pmr::get_default_resource()};
    std::vector<uint16_t> told;
    talker.set_on_frames_changed([&told](uint16_t const index) { told.push_back(index); });
    (void)open_aaf_output(talker, 0);
    (void)open_aaf_output(talker, 4);
    EXPECT_TRUE(told.empty());  // not at open

    talker.set_vlan(2, 3);
    EXPECT_TRUE(told.empty());  // the VLAN in force again
    talker.set_vlan(0x123, 3);
    EXPECT_TRUE((told == std::vector<uint16_t>{0, 4}));
    talker.set_vlan(0x123, 5);  // the priority alone
    EXPECT_TRUE((told == std::vector<uint16_t>{0, 4, 0, 4}));

    told.clear();
    ieee::Eui48 const block{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
    talker.set_destination(4, block);
    EXPECT_TRUE(told == std::vector<uint16_t>{4});
    auto const tmpl = talker.frame_template(4, {});
    EXPECT_TRUE(tmpl.has_value());
    EXPECT_TRUE(std::ranges::equal(tmpl->header().first(6), block.value));
    talker.set_destination(4, block);  // no move
    talker.set_destination(9, block);  // no such stream
    EXPECT_EQ(told.size(), size_t{1});

    // A stream on interface 1 has its interface's tag: a move of it tells that stream alone, and interface 0's
    // move does not tell it.
    told.clear();
    avb_entity::StreamSpec on_1{};
    on_1.index = 5;
    on_1.format_word = 0x0205022002006000ULL;
    on_1.format = avb_entity::decode_stream_format(on_1.format_word);
    on_1.avb_interface_index = 1;
    EXPECT_TRUE(talker.open_stream(on_1, {}, {}).has_value());
    talker.set_vlan_on(1, 0x0AB, 4);
    EXPECT_TRUE(told == std::vector<uint16_t>{5});
    auto const tmpl_1 = talker.frame_template(5, {});
    EXPECT_TRUE(tmpl_1.has_value() && (tmpl_1->bytes[14] == 0x80) && (tmpl_1->bytes[15] == 0xAB));
    talker.set_vlan(0x124, 5);
    EXPECT_TRUE((told == std::vector<uint16_t>{5, 0, 4}));

    talker.set_on_frames_changed({});
    talker.set_vlan(7, 3);
    EXPECT_EQ(told.size(), size_t{3});  // no hook: nothing more told
}

namespace {

/// AAF output @p index (48 kHz, 8 channels) on AVB interface @p avb_interface.
auto open_aaf_on(avb_entity::TalkerStreams& talker, uint16_t const index, uint16_t const avb_interface)
    -> avb_entity::TalkerStreamSlot*
{
    avb_entity::StreamSpec spec{};
    spec.index = index;
    spec.format_word = 0x0205022002006000ULL;
    spec.format = avb_entity::decode_stream_format(spec.format_word);
    spec.avb_interface_index = avb_interface;
    EXPECT_TRUE(talker.open_stream(spec, {}, {}).has_value());
    return talker.slot_for(index);
}

}  // namespace

// Milan v1.3 4.3.4, IEEE 802.1Q 34.6.1: the SR class is shaped. The frames of one wake on one AVB interface are
// spread evenly across the window: a slot per AVTPDU its streams owe in it, and one spare at the end; a frame
// past the last slot leaves at that slot. Each interface counts its own, and a new wake starts again.
TEST(talker_streams, the_frames_of_a_wake_are_spread_across_it_per_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::nanoseconds;
    using RawTimePoint = avb_entity::TalkerStreams::RawTimePoint;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    (void)open_aaf_on(talker, 0, 0);
    (void)open_aaf_on(talker, 1, 0);
    (void)open_aaf_on(talker, 2, 1);
    EXPECT_FALSE(talker.tx_spreading());
    talker.set_tx_spreading(-5);  // no window: nothing to spread across
    EXPECT_FALSE(talker.tx_spreading());
    // The window as a duration: none or less is no spreading, and one past the longest is the longest.
    using Talker = avb_entity::TalkerStreams;
    static_assert(Talker::CLASS_A_INTERVAL.count() == Talker::CLASS_A_INTERVAL_NS);
    static_assert(Talker::TU_AFTER_GM_CHANGE.count() == Talker::TU_AFTER_GM_CHANGE_NS);
    talker.set_tx_spreading(realtime::Nanoseconds{-5});
    EXPECT_FALSE(talker.tx_spreading());
    EXPECT_TRUE(talker.tx_spreading_window() == realtime::Nanoseconds{0});
    talker.set_tx_spreading(Talker::CLASS_A_INTERVAL * 2);
    EXPECT_TRUE(talker.tx_spreading());
    EXPECT_TRUE(talker.tx_spreading_window() == realtime::Nanoseconds{250'000});
    talker.set_tx_spreading(Talker::MAX_TX_SPREADING + realtime::Nanoseconds{1});
    EXPECT_TRUE(talker.tx_spreading_window() == Talker::MAX_TX_SPREADING);
    talker.set_tx_spreading(std::numeric_limits<int64_t>::max());
    EXPECT_TRUE(talker.tx_spreading_window() == Talker::MAX_TX_SPREADING);
    talker.set_tx_spreading(realtime::Nanoseconds{0});
    EXPECT_FALSE(talker.tx_spreading());
    talker.set_tx_spreading(125'000);
    EXPECT_TRUE(talker.tx_spreading());
    EXPECT_TRUE(talker.tx_spreading_window() == Talker::CLASS_A_INTERVAL);

    RawTimePoint const wake{std::chrono::seconds{5}};
    talker.tell_wake_time(wake);
    EXPECT_TRUE(talker.next_departure(0) == wake);  // three slots on interface 0: two streams and a spare
    EXPECT_TRUE(talker.next_departure(1) == wake);  // two on interface 1
    EXPECT_TRUE(talker.next_departure(0) == (wake + nanoseconds{41'666}));
    EXPECT_TRUE(talker.next_departure(1) == (wake + nanoseconds{62'500}));
    EXPECT_TRUE(talker.next_departure(0) == (wake + nanoseconds{83'333}));  // the spare
    EXPECT_TRUE(talker.next_departure(0) == (wake + nanoseconds{83'333}));  // past the last slot: at it

    RawTimePoint const next{wake + nanoseconds{125'000}};
    talker.tell_wake_time(next);
    EXPECT_TRUE(talker.next_departure(0) == next);

    // Two packets a wake: twice the window, as many AVTPDUs per stream, the slots as wide.
    talker.set_tx_spreading(250'000);
    talker.tell_wake_time(wake);
    EXPECT_TRUE(talker.next_departure(1) == wake);
    EXPECT_TRUE(talker.next_departure(1) == (wake + nanoseconds{83'333}));  // 250 us over two AVTPDUs and a spare
}

// Ticks made one after the other to catch up: their departures are past, so none is held and their
// frames leave in the order they were made, more of them than the hold takes. A frame that a tick
// before the stall left in the hold goes first.
TEST(talker_streams, the_frames_of_ticks_that_catch_up_leave_in_order)
{
    using std::chrono::microseconds;
    using RawTimePoint = avb_entity::TalkerStreams::RawTimePoint;
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf_on(talker, 0, 0);
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    std::vector<uint8_t> sequence;
    auto const collect = [&port, &sequence] {
        while (auto const tx = port.test_port()->pop_tx()) {
            sequence.push_back(tx->frame.data()[20]);  // the AVTPDU's sequence_num
        }
        return sequence.size();
    };
    std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
    RawTimePoint const start{std::chrono::seconds{7}};
    auto const tick = [&](uint32_t const k, microseconds const lateness) {
        talker.tell_tick_lateness(lateness);
        talker.tell_wake_time(start + microseconds{125 * k});
        auto const samples = uint32_t{slot->aaf_samples};
        talker.transmit_if_due(*slot, {.samples = samples, .first_index = uint64_t{samples} * k}, true, samples, audio);
    };
    talker.set_tx_spreading(125'000);
    tick(0, microseconds{124});  // late, and yet a departure may be ahead: held
    EXPECT_EQ(collect(), size_t{0});
    tick(1, microseconds{4'000});  // one waits before it: that one goes, then this
    EXPECT_EQ(collect(), size_t{2});
    for (uint32_t k = 2; k < 42; ++k) {
        tick(k, microseconds{125});
    }
    EXPECT_EQ(collect(), size_t{42});  // at once, with no kick
    tick(42, microseconds{1});         // caught up: held again
    EXPECT_EQ(collect(), size_t{42});
    (void)talker.kick_tx();  // what it sent is counted below
    EXPECT_EQ(collect(), size_t{43});
    for (size_t k = 0; k < sequence.size(); ++k) {
        EXPECT_EQ(size_t{sequence.at(k)}, k);
    }
    EXPECT_EQ(talker.held_overflows(), uint64_t{0});
}

// The kicking thread stands still for longer than the hold covers, and the media ticks are on time:
// frames whose departure has passed are sent by the media thread, before any later one.
TEST(talker_streams, a_kicker_that_stands_still_puts_no_frame_before_another)
{
    using std::chrono::microseconds;
    using RawTimePoint = avb_entity::TalkerStreams::RawTimePoint;
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf_on(talker, 0, 0);
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    std::vector<uint8_t> sequence;
    auto const collect = [&port, &sequence] {
        while (auto const tx = port.test_port()->pop_tx()) {
            sequence.push_back(tx->frame.data()[20]);  // the AVTPDU's sequence_num
        }
        return sequence.size();
    };
    std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
    RawTimePoint const start{std::chrono::seconds{7}};
    auto const tick = [&](uint32_t const k, microseconds const lateness) {
        talker.tell_tick_lateness(lateness);
        talker.tell_wake_time(start + microseconds{125 * k});
        auto const samples = uint32_t{slot->aaf_samples};
        talker.transmit_if_due(*slot, {.samples = samples, .first_index = uint64_t{samples} * k}, true, samples, audio);
    };
    talker.set_tx_spreading(125'000);
    for (uint32_t k = 0; k < 40; ++k) {
        tick(k, microseconds{1});
    }
    EXPECT_TRUE(collect() >= size_t{24});
    (void)talker.kick_tx();  // what it sent is counted below
    EXPECT_EQ(collect(), size_t{40});
    for (size_t k = 0; k < sequence.size(); ++k) {
        EXPECT_EQ(size_t{sequence.at(k)}, k);
    }
    EXPECT_EQ(talker.held_overflows(), uint64_t{0});
}

// A spread frame is held until a kick at or after its departure sends it, never before. A late kick finds
// more than one due and sends them back to back to catch up. Unspread, frames go at once.
TEST(talker_streams, a_spread_frame_is_held_until_a_kick_at_its_departure)
{
    using std::chrono::nanoseconds;
    using RawTimePoint = avb_entity::TalkerStreams::RawTimePoint;
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const first = open_aaf_on(talker, 0, 0);
    auto* const second = open_aaf_on(talker, 1, 0);
    EXPECT_TRUE((first != nullptr) && (second != nullptr));
    if ((first == nullptr) || (second == nullptr)) {
        return;
    }
    auto const sent = [&port] {
        size_t n = 0;
        while (port.test_port()->pop_tx().has_value()) {
            ++n;
        }
        return n;
    };
    std::vector<float> const audio(size_t{first->aaf_samples} * 8U);
    auto const send_both = [&talker, first, second, &audio] {
        talker.transmit_aaf(*first, talker.presentation_for(*first, 0), first->aaf_samples, audio);
        talker.transmit_aaf(*second, talker.presentation_for(*second, 0), second->aaf_samples, audio);
    };

    talker.set_tx_spreading(125'000);
    RawTimePoint const wake{std::chrono::seconds{7}};
    talker.tell_wake_time(wake);
    send_both();
    EXPECT_EQ(sent(), size_t{0});  // held
    (void)talker.kick_tx(wake - nanoseconds{1});
    EXPECT_EQ(sent(), size_t{0});  // before the first departure: nothing
    (void)talker.kick_tx(wake);
    EXPECT_EQ(sent(), size_t{1});
    (void)talker.kick_tx(wake + nanoseconds{41'665});
    EXPECT_EQ(sent(), size_t{0});
    (void)talker.kick_tx(wake + nanoseconds{41'666});
    EXPECT_EQ(sent(), size_t{1});

    RawTimePoint const late{wake + nanoseconds{125'000}};
    talker.tell_wake_time(late);
    send_both();
    (void)talker.kick_tx(late + nanoseconds{200'000});  // a late kick: both due, sent together
    EXPECT_EQ(sent(), size_t{2});
    EXPECT_EQ(talker.held_overflows(), uint64_t{0});

    // A kicker that is not told the time sends everything held, whatever its departure: nothing waits on it.
    RawTimePoint const later{wake + nanoseconds{250'000}};
    talker.tell_wake_time(later);
    send_both();
    (void)talker.kick_tx();
    EXPECT_EQ(sent(), size_t{2});

    talker.set_tx_spreading(0);
    send_both();
    EXPECT_EQ(sent(), size_t{2});  // at once, back to back
}

// A hold with no room left sends the frame at once rather than lose it, and counts it.
TEST(talker_streams, a_full_hold_sends_at_once_and_counts_it)
{
    using RawTimePoint = avb_entity::TalkerStreams::RawTimePoint;
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf_on(talker, 0, 0);
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    talker.set_tx_spreading(125'000);
    talker.tell_wake_time(RawTimePoint{std::chrono::seconds{9}});
    std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
    for (int k = 0; k < 20; ++k) {  // more than the hold takes, with no kick
        talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio);
    }
    size_t at_once = 0;
    while (port.test_port()->pop_tx().has_value()) {
        ++at_once;
    }
    EXPECT_TRUE(talker.held_overflows() > 0);
    EXPECT_EQ(at_once, size_t{talker.held_overflows()});
}

// The raw-bytes render seam (a host's copy-only path): the payload is
// exactly what the render wrote, the header carries the presentation time and
// dimensions, and a refused render sends nothing and consumes no sequence number.
TEST(raw_aaf, render_fills_the_payload_and_the_header_carries_the_pts)
{
    avtp::AafStreamOutputContext ctx{
        avtp::StreamId{}, avtp::AafFormat::int_24bit, avtp::AafSampleRate::rate_48_khz, 8, 24, /*pres_offset=*/0};
    std::array<uint8_t, 512> frame{};
    uint64_t seen_index = 0;
    uint64_t seen_pts = 0;
    uint32_t seen_frames = 0;
    avb_entity::StreamRawRenderFn const render =
        [&](std::span<uint8_t> payload, uint32_t frames, uint64_t first_index, uint64_t pts_ns) {
            for (size_t i = 0; i < payload.size(); ++i) {
                payload[i] = static_cast<uint8_t>(i);
            }
            seen_index = first_index;
            seen_pts = pts_ns;
            seen_frames = frames;
            return true;
        };

    uint64_t const pts = 0x0000'0012'3456'789AULL;
    size_t const len = avb_entity::serialize_aaf_raw(ctx, frame, 6, 4800, pts, render);
    EXPECT_EQ(len, avtp::AafPdu::HEADER_LENGTH + (6U * 8U * 3U));
    EXPECT_EQ(seen_index, uint64_t{4800});
    EXPECT_EQ(seen_pts, pts);
    EXPECT_EQ(seen_frames, uint32_t{6});

    auto const pdu = avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len});
    EXPECT_TRUE(pdu.has_value());
    EXPECT_EQ(pdu->get_avtp_timestamp(), static_cast<uint32_t>(pts));
    EXPECT_TRUE(pdu->tv());
    EXPECT_EQ(pdu->sample_count(), uint16_t{6});
    EXPECT_EQ(pdu->get_sequence_num(), uint8_t{0});
    auto const payload = avtp::aaf_get_audio_payload(std::span<uint8_t const>{frame.data(), len});
    EXPECT_EQ(payload.size(), size_t{144});
    for (size_t i = 0; i < payload.size(); ++i) {
        EXPECT_EQ(payload[i], static_cast<uint8_t>(i));
    }
    EXPECT_EQ(ctx.sequence_num, uint8_t{1});

    // a refused packet: nothing built, the sequence number kept
    avb_entity::StreamRawRenderFn const refuse = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return false; };
    EXPECT_EQ(avb_entity::serialize_aaf_raw(ctx, frame, 6, 4806, pts + 125'000, refuse), size_t{0});
    EXPECT_EQ(ctx.sequence_num, uint8_t{1});
    // a frame buffer too small for the payload
    EXPECT_EQ(avb_entity::serialize_aaf_raw(ctx, std::span<uint8_t>{frame}.first(64), 6, 4806, pts, render), size_t{0});
    EXPECT_EQ(ctx.sequence_num, uint8_t{1});
}

// The raw path's pts is the wire presentation time: a context presentation
// offset is not added on top (the caller has applied its own).
TEST(raw_aaf, pts_is_the_wire_timestamp_whatever_the_context_offset)
{
    avtp::AafStreamOutputContext ctx{
        avtp::StreamId{}, avtp::AafFormat::int_16bit, avtp::AafSampleRate::rate_48_khz, 2, 16, /*pres_offset=*/2'000'000};
    std::array<uint8_t, 128> frame{};
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    uint64_t const pts = 0x0000'0001'0000'1000ULL;
    size_t const len = avb_entity::serialize_aaf_raw(ctx, frame, 6, 0, pts, render);
    EXPECT_NE(len, size_t{0});
    auto const pdu = avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len});
    EXPECT_TRUE(pdu.has_value());
    EXPECT_EQ(pdu->get_avtp_timestamp(), static_cast<uint32_t>(pts));
}

// The raw CRF serializer: the header carries the context's CRF parameters and sequence, the 64-bit
// timestamps land verbatim, and a wrong count is refused without touching the context.
TEST(raw_crf, serialize_writes_the_header_and_the_timestamps_verbatim)
{
    avtp::CrfStreamOutputContext ctx{avtp::StreamId{}, avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, 96, 2};
    ctx.sequence_num = 254;
    std::array<uint64_t, 2> const ts{0x0123'4567'89AB'CDEFULL, 0x0123'4567'89AC'0000ULL};
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH + (2 * avtp::CrfPdu::TIMESTAMP_SIZE)> frame{};

    size_t const len = avb_entity::serialize_crf_raw(ctx, frame, ts);
    EXPECT_EQ(len, frame.size());
    auto const pdu = avtp::crf_parse_header(frame);
    EXPECT_TRUE(pdu.has_value());
    EXPECT_EQ(pdu->base_frequency(), uint32_t{48'000});
    EXPECT_EQ(pdu->pull(), uint8_t{0});
    EXPECT_EQ(pdu->timestamp_interval(), uint16_t{96});
    EXPECT_EQ(pdu->timestamp_count(), uint16_t{2});
    EXPECT_EQ(pdu->get_sequence_num(), uint8_t{254});
    auto const data = avtp::crf_get_timestamp_data(frame);
    EXPECT_EQ(avtp::crf_get_timestamp(data, 0).value_or(0), ts[0]);
    EXPECT_EQ(avtp::crf_get_timestamp(data, 1).value_or(0), ts[1]);
    EXPECT_EQ(ctx.sequence_num, uint8_t{255});
    EXPECT_EQ(ctx.packets_sent, uint32_t{1});
    EXPECT_EQ(ctx.total_timestamps_sent, uint64_t{2});

    // The sequence number wraps.
    EXPECT_EQ(avb_entity::serialize_crf_raw(ctx, frame, ts), frame.size());
    EXPECT_EQ(avtp::crf_parse_header(frame)->get_sequence_num(), uint8_t{255});
    EXPECT_EQ(ctx.sequence_num, uint8_t{0});

    // Refused: not the declared count, or a frame too small. The context stays.
    std::array<uint64_t, 1> const one{1};
    EXPECT_EQ(avb_entity::serialize_crf_raw(ctx, frame, one), size_t{0});
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH> small{};
    EXPECT_EQ(avb_entity::serialize_crf_raw(ctx, small, ts), size_t{0});
    EXPECT_EQ(ctx.sequence_num, uint8_t{0});
    EXPECT_EQ(ctx.packets_sent, uint32_t{2});
}

// open_stream caps the timestamps a CRF PDU may declare; with no TX socket
// transmit_crf_raw sends nothing and leaves the stream's state as it was,
// although the timestamps themselves would serialize.
TEST(raw_crf, transmit_without_a_socket_sends_nothing)
{
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3}, media_clock, last_gptp_ns, nullptr};
    avb_entity::StreamSpec too_many{};
    too_many.index = 2;
    too_many.format_word = 0x041060FF0000BB80ULL;  // 255 timestamps a PDU
    too_many.format = avb_entity::decode_stream_format(too_many.format_word);
    EXPECT_EQ(too_many.format.crf_timestamps_per_pdu, uint8_t{255});
    EXPECT_FALSE(talker.open_stream(too_many, tsn::StreamId{}, ieee::Eui48{}).has_value());

    avb_entity::StreamSpec crf{};
    crf.index = 1;
    crf.format_word = 0x041060010000BB80ULL;
    crf.format = avb_entity::decode_stream_format(crf.format_word);
    EXPECT_TRUE(talker.open_stream(crf, tsn::StreamId{}, ieee::Eui48{}).has_value());
    auto* slot = talker.slot_for(1);
    EXPECT_TRUE(slot != nullptr && slot->crf.has_value());
    std::array<uint64_t, 1> const one{1'000'000};
    // What the slot's context would serialize, on a copy:
    auto copy = *slot->crf;
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE> frame{};
    EXPECT_EQ(avb_entity::serialize_crf_raw(copy, frame, one), frame.size());
    // ...but with no socket nothing is sent and nothing advances.
    EXPECT_FALSE(talker.transmit_crf_raw(*slot, one));
    EXPECT_EQ(slot->crf->sequence_num, uint8_t{0});
    EXPECT_EQ(slot->crf->packets_sent, uint32_t{0});
    EXPECT_EQ(slot->tx_packets, uint64_t{0});
    avb_entity::TalkerStreamSlot not_crf{};
    EXPECT_FALSE(talker.transmit_crf_raw(not_crf, one));
}

// Milan v1.2 Section 4.3.5.2 / AVTP 4.4.4.7: the raw serializers carry the tu
// bit they are given (TalkerStreams passes timestamp_uncertain()).
TEST(raw_tu, aaf_and_crf_carry_the_timestamp_uncertain_bit)
{
    avtp::AafStreamOutputContext aaf{
        avtp::StreamId{}, avtp::AafFormat::int_32bit, avtp::AafSampleRate::rate_48_khz, 2, 32, /*pres_offset=*/0};
    std::array<uint8_t, 128> frame{};
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    size_t len = avb_entity::serialize_aaf_raw(aaf, frame, 6, 0, 1'000, render);
    EXPECT_FALSE(avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len})->tu());
    len = avb_entity::serialize_aaf_raw(aaf, frame, 6, 6, 126'000, render, /*timestamp_uncertain=*/true);
    EXPECT_TRUE(avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len})->tu());

    avtp::CrfStreamOutputContext crf{avtp::StreamId{}, avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, 96, 1};
    std::array<uint64_t, 1> const ts{0x0123'4567'89AB'CDEFULL};
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE> crf_frame{};
    EXPECT_EQ(avb_entity::serialize_crf_raw(crf, crf_frame, ts), crf_frame.size());
    EXPECT_FALSE(avtp::crf_parse_header(crf_frame)->tu());
    EXPECT_EQ(avb_entity::serialize_crf_raw(crf, crf_frame, ts, /*timestamp_uncertain=*/true), crf_frame.size());
    EXPECT_TRUE(avtp::crf_parse_header(crf_frame)->tu());
}

// IEEE 1722-2016 Clause 4.4.4.3: the raw AAF serializer carries the mr bit it is given, beside tu.
TEST(raw_mr, an_aaf_frame_carries_the_media_clock_restart_bit)
{
    avtp::AafStreamOutputContext aaf{
        avtp::StreamId{}, avtp::AafFormat::int_32bit, avtp::AafSampleRate::rate_48_khz, 2, 32, /*pres_offset=*/0};
    std::array<uint8_t, 128> frame{};
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    size_t len = avb_entity::serialize_aaf_raw(aaf, frame, 6, 0, 1'000, render);
    EXPECT_FALSE(avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len})->mr());
    len = avb_entity::serialize_aaf_raw(aaf, frame, 6, 6, 126'000, render, false, /*media_clock_restart=*/true);
    auto const pdu = avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len});
    EXPECT_TRUE(pdu.has_value() && pdu->mr() && !pdu->tu());
}

// The grandmaster in force on AVB interface 0 is this entity's own clock: its time base does not step, so tu on that
// interface's streams is clear at once, a running window or a loss cut short; another interface's loss stays.
TEST(talker_tu, clear_while_this_entity_is_the_grandmaster)
{
    ptpclient::MediaClockGenerator media_clock{};
    std::atomic<int64_t> last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3}, media_clock, last_gptp_ns, nullptr};
    constexpr int64_t t0 = 5'000'000'000;
    talker.notify_grandmaster_changed(t0);
    talker.notify_own_grandmaster(0);
    EXPECT_FALSE(talker.timestamp_uncertain(t0 + 1));
    talker.notify_grandmaster_lost();
    talker.notify_own_grandmaster(0);
    EXPECT_FALSE(talker.timestamp_uncertain(t0 + 2));
    EXPECT_TRUE(talker.timestamp_uncertain(uint16_t{1}, t0 + 2));
    talker.notify_grandmaster_changed(t0 + 3);
    talker.notify_grandmaster_lost();
    talker.notify_own_grandmaster(0);
    EXPECT_FALSE(talker.timestamp_uncertain(t0 + 4));
}

//
// Shared fixtures for the raw transmit paths
//

namespace {

ieee::Eui48 const kPortMac{0x00, 0x1B, 0x21, 0x0A, 0x0B, 0x0C};
ieee::Eui48 const kDest{0x91, 0xE0, 0xF0, 0x00, 0xFE, 0x01};
tsn::StreamId const kStreamId{ieee::Eui48{0x00, 0x1B, 0x21, 0x0A, 0x0B, 0x0C}, 7};

/// The frame RawnetContext::send_vlan puts on the wire for @p payload: dest,
/// source, TPID 0x8100, TCI pcp<<13 | vid, ethertype 0x22F0, payload.
auto vlan_frame(std::span<uint8_t const> const payload, uint16_t const vid, uint8_t const pcp) -> std::vector<uint8_t>
{
    std::vector<uint8_t> frame{kDest.value.begin(), kDest.value.end()};
    frame.insert(frame.end(), kPortMac.value.begin(), kPortMac.value.end());
    auto const tci = static_cast<uint16_t>((pcp << 13U) | vid);
    for (uint8_t const b :
         {uint8_t{0x81}, uint8_t{0x00}, static_cast<uint8_t>(tci >> 8U), static_cast<uint8_t>(tci), uint8_t{0x22}, uint8_t{0xF0}}) {
        frame.push_back(b);
    }
    frame.insert(frame.end(), payload.begin(), payload.end());
    return frame;
}

auto spec_of(uint16_t const index, uint64_t const format_word) -> avb_entity::StreamSpec
{
    avb_entity::StreamSpec spec{};
    spec.index = index;
    spec.format_word = format_word;
    spec.format = avb_entity::decode_stream_format(format_word);
    return spec;
}

auto same_bytes(std::span<uint8_t const> const a, std::span<uint8_t const> const b) -> bool
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

}  // namespace

//
// Raw AM824 (IEC 61883-6, IEEE 1722-2016 Clause 5)
//

namespace {

/// A render writing MBLA quadlets 0x40 | (index of the quadlet in the stream) for each block and channel.
auto am824_render(uint8_t const channels) -> avb_entity::StreamRawRenderFn
{
    return [channels](std::span<uint8_t> payload, uint32_t frames, uint64_t first_index, uint64_t) {
        for (uint32_t f = 0; f < frames; ++f) {
            for (uint8_t ch = 0; ch < channels; ++ch) {
                size_t const at = ((size_t{f} * channels) + ch) * 4U;
                uint32_t const sample = static_cast<uint32_t>(((first_index + f) * channels) + ch) & 0x00FF'FFFFU;
                payload[at] = avtp::AM824_LABEL_MBLA;
                payload[at + 1] = static_cast<uint8_t>(sample >> 16U);
                payload[at + 2] = static_cast<uint8_t>(sample >> 8U);
                payload[at + 3] = static_cast<uint8_t>(sample);
            }
        }
        return true;
    };
}

struct Am824Cadence
{
    avtp::Am824SampleRate rate;
    uint16_t frames;
};
constexpr std::array<Am824Cadence, 3> kAm824Cadences{
    Am824Cadence{avtp::Am824SampleRate::rate_48_khz, 6},
    Am824Cadence{avtp::Am824SampleRate::rate_96_khz, 12},
    Am824Cadence{avtp::Am824SampleRate::rate_192_khz, 24}};

}  // namespace

// One class A packet at 48, 96 and 192 kHz: 6, 12 and 24 blocks of DBS quadlets, the payload as
// rendered, the FDF the stream's rate, and the DBC the low byte of the first sample index.
TEST(raw_am824, one_packet_per_cadence_at_each_rate)
{
    for (auto const& c : kAm824Cadences) {
        for (uint8_t const channels : {uint8_t{1}, uint8_t{2}, uint8_t{8}}) {
            avtp::Am824StreamOutputContext ctx{kStreamId, c.rate, channels, /*pres_offset=*/0};
            std::array<uint8_t, 1500> frame{};
            uint64_t const first = 1'000'003;
            size_t const len =
                avb_entity::serialize_am824_raw(ctx, frame, c.frames, first, 5'000'000'000ULL, am824_render(channels));
            size_t const payload_len = size_t{c.frames} * channels * 4U;
            EXPECT_EQ(len, avtp::Am824Pdu::HEADER_LENGTH + payload_len);
            auto const pdu = avtp::am824_parse_header(std::span<uint8_t const>{frame.data(), len});
            EXPECT_TRUE(pdu.has_value());
            if (!pdu) {
                continue;
            }
            EXPECT_TRUE(pdu->stream_id() == kStreamId);
            EXPECT_EQ(pdu->channel_count(), channels);
            EXPECT_EQ(pdu->sample_count(), static_cast<uint8_t>(c.frames));
            EXPECT_TRUE(pdu->sample_rate() == c.rate);
            EXPECT_EQ(pdu->cip_header.format_dependent_field(), static_cast<uint8_t>(c.rate));
            EXPECT_EQ(pdu->data_block_count(), static_cast<uint8_t>(first & 0xFFU));
            EXPECT_EQ(pdu->stream_data_length(), static_cast<uint16_t>(avtp::Cip61883Header::LENGTH + payload_len));
            std::vector<uint8_t> expected(payload_len);
            EXPECT_TRUE(am824_render(channels)(expected, c.frames, first, 0));
            EXPECT_TRUE(same_bytes(std::span<uint8_t const>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH, payload_len), expected));
            EXPECT_EQ(ctx.sequence_num, uint8_t{1});
        }
    }
}

// Packet after packet the DBC advances by the block count (mod 256) and the sequence by one, from any
// starting index: the DBC is the sample index, so a restart lands on the same count.
TEST(raw_am824, dbc_is_continuous_across_packets)
{
    for (auto const& c : kAm824Cadences) {
        avtp::Am824StreamOutputContext ctx{kStreamId, c.rate, 2, 0};
        std::array<uint8_t, 512> frame{};
        uint64_t const first = 777;
        uint8_t previous = 0;
        for (uint64_t k = 0; k < 64; ++k) {
            uint64_t const index = first + (k * c.frames);
            EXPECT_NE(
                avb_entity::serialize_am824_raw(ctx, frame, c.frames, index, 1'000'000'000ULL + (k * 125'000), am824_render(2)),
                size_t{0});
            auto const pdu = avtp::am824_parse_header(frame);
            EXPECT_TRUE(pdu.has_value());
            EXPECT_EQ(pdu->data_block_count(), static_cast<uint8_t>(index & 0xFFU));
            EXPECT_EQ(pdu->sequence_num(), static_cast<uint8_t>(k));
            if (k > 0) {
                EXPECT_EQ(pdu->data_block_count(), static_cast<uint8_t>(previous + c.frames));
            }
            previous = pdu->data_block_count();
        }
    }
}

// tv and the AVTP timestamp mark the block whose DBC is a multiple of SYT_INTERVAL (8, 16, 32): 3 packets
// in 4 at each class A cadence; the timestamp is that block's time (the context's integer sample period on
// from pts). The SYT is FFFF in every AVTPDU (IEEE 1722-2025 Clause 5.4.4.4).
TEST(raw_am824, the_timestamp_marks_the_syt_interval_block_three_packets_in_four)
{
    for (auto const& c : kAm824Cadences) {
        uint32_t const rate_hz = avtp::am824_sample_rate_hz(c.rate);
        uint64_t const interval = avtp::am824_syt_interval(c.rate);
        avtp::Am824StreamOutputContext ctx{kStreamId, c.rate, 2, /*pres_offset=*/3'000'000};
        std::array<uint8_t, 512> frame{};
        int timed = 0;
        for (uint64_t k = 0; k < 16; ++k) {
            uint64_t const index = 480'000 + (k * c.frames);
            uint64_t const pts = 10'000'000'000ULL + ((index - 480'000) * 1'000'000'000ULL / rate_hz);
            EXPECT_NE(avb_entity::serialize_am824_raw(ctx, frame, c.frames, index, pts, am824_render(2)), size_t{0});
            auto const pdu = avtp::am824_parse_header(frame);
            EXPECT_TRUE(pdu.has_value());
            uint64_t const block = (interval - (index % interval)) % interval;
            bool const expect_tv = block < c.frames;
            EXPECT_EQ(pdu->tv(), expect_tv);
            EXPECT_EQ(pdu->tv(), (k % 4) != 3);
            EXPECT_EQ(pdu->syt_timestamp(), avtp::CIP_SYT_AVTP_TALKER);
            if (expect_tv) {
                ++timed;
                uint64_t const ts = pts + (block * ctx.config.sample_period_ns);
                EXPECT_EQ(pdu->avtp_timestamp(), static_cast<uint32_t>(ts));
                EXPECT_EQ(static_cast<uint8_t>(pdu->data_block_count() + block) % interval, uint64_t{0});
            } else {
                EXPECT_EQ(pdu->avtp_timestamp(), uint32_t{0});
            }
        }
        EXPECT_EQ(timed, 12);
        EXPECT_EQ(ctx.timestamp_inserts, uint32_t{12});
    }
    // At 48 kHz from index 0 the timestamps fall on blocks 0, 2 and 4 of the first three packets.
    avtp::Am824StreamOutputContext ctx{kStreamId, avtp::Am824SampleRate::rate_48_khz, 2, 0};
    std::array<uint8_t, 512> frame{};
    std::array<uint32_t, 3> const offsets{0, 2 * 20'833, 4 * 20'833};
    for (uint64_t k = 0; k < 3; ++k) {
        uint64_t const pts = 2'000'000'000ULL + (k * 125'000);
        EXPECT_NE(avb_entity::serialize_am824_raw(ctx, frame, 6, k * 6, pts, am824_render(2)), size_t{0});
        EXPECT_EQ(avtp::am824_parse_header(frame)->avtp_timestamp(), static_cast<uint32_t>(pts + offsets[k]));
    }
}

// A refused render, a short frame or more than 32 blocks builds nothing and keeps the sequence; tu is
// carried as given.
TEST(raw_am824, refusals_keep_the_context_and_tu_is_carried)
{
    avtp::Am824StreamOutputContext ctx{kStreamId, avtp::Am824SampleRate::rate_48_khz, 8, 0};
    std::array<uint8_t, 1500> frame{};
    avb_entity::StreamRawRenderFn const refuse = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return false; };
    EXPECT_EQ(avb_entity::serialize_am824_raw(ctx, frame, 6, 0, 1'000, refuse), size_t{0});
    EXPECT_EQ(avb_entity::serialize_am824_raw(ctx, std::span<uint8_t>{frame}.first(64), 6, 0, 1'000, am824_render(8)), size_t{0});
    EXPECT_EQ(avb_entity::serialize_am824_raw(ctx, frame, 33, 0, 1'000, am824_render(8)), size_t{0});
    EXPECT_EQ(avb_entity::serialize_am824_raw(ctx, frame, 0, 0, 1'000, am824_render(8)), size_t{0});
    EXPECT_EQ(ctx.sequence_num, uint8_t{0});
    EXPECT_EQ(ctx.packets_sent, uint32_t{0});
    EXPECT_NE(avb_entity::serialize_am824_raw(ctx, frame, 6, 0, 1'000, am824_render(8), /*timestamp_uncertain=*/true), size_t{0});
    EXPECT_TRUE(avtp::am824_parse_header(frame)->stream_header.tu());
    EXPECT_NE(avb_entity::serialize_am824_raw(ctx, frame, 6, 6, 126'000, am824_render(8)), size_t{0});
    EXPECT_FALSE(avtp::am824_parse_header(frame)->stream_header.tu());
}

//
// The whole transmit path over a StreamPort on an in-process test port
//

namespace {

/// The 802.1Q-tagged Ethernet header build_stream_frame writes ahead of the AVTPDU.
constexpr size_t VLAN_HEADER_LENGTH = 18;

/// @p port opened on an in-process test port (frames timed when @p launch_time), and that port.
auto open_test_port(avb_entity::StreamPort& port, bool const launch_time = false) -> net::TestPortContext&
{
    EXPECT_TRUE(port.open_test({.hardware_address = kPortMac}, launch_time).has_value());
    return *port.test_port();
}

}  // namespace

// An AAF frame committed on the port is byte-for-byte the frame the AF_PACKET
// path sends: the tagged header with the talker's VID and PCP in front of the
// AVTPDU serialize_aaf_raw builds; a VID change retags the next frame.
TEST(talker_port, aaf_frame_is_the_tagged_frame_send_vlan_builds)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    auto const spec = spec_of(0, 0x020702200200C000ULL);  // AAF 96 kHz INT_32 8 ch
    EXPECT_TRUE(talker.open_stream(spec, kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* slot = talker.slot_for(0);
    EXPECT_TRUE(slot != nullptr && slot->aaf.has_value());

    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t> payload, uint32_t, uint64_t first_index, uint64_t) {
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>(first_index + i);
        }
        return true;
    };
    auto twin = *slot->aaf;
    uint64_t const pts = 0x0000'0002'0000'1000ULL;
    EXPECT_TRUE(talker.transmit_aaf_raw(*slot, 1200, pts, 12, render));
    std::array<uint8_t, 512> expected{};
    size_t const len = avb_entity::serialize_aaf_raw(twin, expected, 12, 1200, pts, render);
    EXPECT_EQ(len, avtp::AafPdu::HEADER_LENGTH + (12U * 8U * 4U));
    auto const first = wire.pop_tx();
    EXPECT_TRUE(first.has_value());
    EXPECT_TRUE(same_bytes(first->frame, vlan_frame(std::span{expected}.first(len), 2, 3)));

    talker.set_vlan(0x123, 3);
    EXPECT_TRUE(talker.transmit_aaf_raw(*slot, 1212, pts + 125'000, 12, render));
    size_t const len2 = avb_entity::serialize_aaf_raw(twin, expected, 12, 1212, pts + 125'000, render);
    auto const second = wire.pop_tx();
    EXPECT_TRUE(second.has_value());
    EXPECT_TRUE(same_bytes(second->frame, vlan_frame(std::span{expected}.first(len2), 0x123, 3)));
    EXPECT_EQ(slot->tx_packets, uint64_t{2});
}

namespace {

/// The AVTPDU's mr bit and sequence_num of a frame the talker committed (tagged: the AVTPDU at octet 18).
auto numbering_in_frame(std::span<uint8_t const> const frame) -> std::pair<bool, uint8_t>
{
    constexpr size_t AVTPDU = 18;
    EXPECT_TRUE(frame.size() > AVTPDU + 2);
    return frame.size() > AVTPDU + 2 ? std::pair{(frame[AVTPDU + 1] & 0x08U) != 0, frame[AVTPDU + 2]}
                                     : std::pair{false, uint8_t{0}};
}

}  // namespace

// A redundant pair: once numbered alike, each AVTPDU of one leg carries the sequence_num and mr of the other's, through
// a restart asked of both and the hold after it; a slot named twice is refused.
TEST(talker_port, a_stream_numbered_as_another_sends_its_sequence_and_mr_alike)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    auto first_spec = spec_of(0, 0x020702200200C000ULL);
    auto second_spec = spec_of(1, 0x020702200200C000ULL);
    first_spec.redundant_peer = 1;
    second_spec.redundant_peer = 0;
    EXPECT_TRUE(talker.open_stream(first_spec, kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_stream(second_spec, tsn::StreamId{kPortMac, 8}, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const first = talker.slot_for(0);
    auto* const second = talker.slot_for(1);
    if (first == nullptr || second == nullptr) {
        EXPECT_TRUE(false);
        return;
    }
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
    for (uint64_t k = 0; k < 3; ++k) {  // the first goes ahead: mr toggled, sequence_num 3 on
        EXPECT_TRUE(talker.transmit_aaf_raw(*first, k * 12, k * 125'000, 12, render));
    }
    while (wire.pop_tx()) {
    }
    EXPECT_TRUE(talker.copy_numbering(*first, *second));
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
    bool toggled = false;
    for (uint64_t k = 3; k < 3 + avb_entity::TalkerStreams::MR_HOLD_PDUS; ++k) {
        EXPECT_TRUE(talker.transmit_aaf_raw(*first, k * 12, k * 125'000, 12, render));
        EXPECT_TRUE(talker.transmit_aaf_raw(*second, k * 12, k * 125'000, 12, render));
        auto const a = wire.pop_tx();
        auto const b = wire.pop_tx();
        EXPECT_TRUE(a && b && numbering_in_frame(a->frame) == numbering_in_frame(b->frame));
        toggled = toggled || (a && !numbering_in_frame(a->frame).first);
    }
    EXPECT_TRUE(toggled);  // the restart asked of both toggled both at one AVTPDU, after the hold
    EXPECT_FALSE(talker.copy_numbering(*first, *first));
}

namespace {

constexpr uint64_t AM824_8CH_48K = 0x00A0020840000800ULL;
constexpr uint64_t AAF_INT32_8CH_96K = 0x020702200200C000ULL;
constexpr uint64_t CRF_48K = 0x041060010000BB80ULL;

/// Two talker streams on one test port, as `formats` gives them, a redundant pair unless not `pair`.
struct TwoStreams
{
    explicit TwoStreams(std::pair<uint64_t, uint64_t> const formats, bool const pair = true)
        : wire{open_test_port(port)}
    {
        auto first_spec = spec_of(0, formats.first);
        auto second_spec = spec_of(1, formats.second);
        if (pair) {
            first_spec.redundant_peer = 1;
            second_spec.redundant_peer = 0;
        }
        EXPECT_TRUE(talker.open_stream(first_spec, kStreamId, kDest).has_value());
        EXPECT_TRUE(talker.open_stream(second_spec, tsn::StreamId{kPortMac, 8}, kDest).has_value());
        EXPECT_TRUE(talker.open_tx(port).has_value());
    }

    /// Both slots, or nothing when either did not open.
    [[nodiscard]] auto slots() -> std::optional<std::pair<avb_entity::TalkerStreamSlot*, avb_entity::TalkerStreamSlot*>>
    {
        auto* const first = talker.slot_for(0);
        auto* const second = talker.slot_for(1);
        EXPECT_TRUE(first != nullptr && second != nullptr);
        return first != nullptr && second != nullptr ? std::optional{std::pair{first, second}} : std::nullopt;
    }
    /// The AVTPDU of the next frame the port committed, empty for none.
    auto next_pdu() -> std::vector<uint8_t>
    {
        auto const frame = wire.pop_tx();
        EXPECT_TRUE(frame && frame->frame.size() > VLAN_HEADER_LENGTH + 4);
        return frame ? std::vector<uint8_t>(frame->frame.begin() + VLAN_HEADER_LENGTH, frame->frame.end()) : std::vector<uint8_t>{};
    }
    void drop_sent()
    {
        while (wire.pop_tx()) {
        }
    }

    avb_entity::StreamPort port;
    net::TestPortContext& wire;
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
};

/// An AVTPDU's sequence_num (octet 2) and, for an AM824 one, its CIP DBC (IEC 61883-1: octet 3 of the CIP header).
auto sequence_in_pdu(std::span<uint8_t const> const pdu) -> uint8_t
{
    return pdu.size() > 2 ? pdu[2] : uint8_t{0};
}
auto dbc_in_pdu(std::span<uint8_t const> const pdu) -> uint8_t
{
    constexpr size_t DBC = avtp::AvtpStreamHeader::LENGTH + 3;
    return pdu.size() > DBC ? pdu[DBC] : uint8_t{0};
}

}  // namespace

// AM824 streams sent as copies: once numbered alike, the copy's next AVTPDU carries the sequence_num and the DBC the
// other's does (IEC 61883-6: the DBC counts data blocks sent).
TEST(talker_port, an_am824_stream_numbered_as_another_carries_its_dbc)
{
    TwoStreams two{{AM824_8CH_48K, AM824_8CH_48K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [first, second] = *slots;
    std::array<float, 6 * 8> const silence{};
    for (int k = 0; k < 5; ++k) {
        two.talker.transmit_am824(*first, realtime::GptpClock0::from_ns(k * 125'000LL), 6, silence);
    }
    two.drop_sent();
    EXPECT_TRUE(two.talker.copy_numbering(*first, *second));
    two.talker.transmit_am824(*first, realtime::GptpClock0::from_ns(625'000), 6, silence);
    two.talker.transmit_am824(*second, realtime::GptpClock0::from_ns(625'000), 6, silence);
    auto const a = two.next_pdu();
    auto const b = two.next_pdu();
    EXPECT_EQ(sequence_in_pdu(a), uint8_t{5});
    EXPECT_EQ(sequence_in_pdu(b), sequence_in_pdu(a));
    EXPECT_EQ(dbc_in_pdu(a), uint8_t{30});  // five AVTPDUs of six blocks
    EXPECT_EQ(dbc_in_pdu(b), dbc_in_pdu(a));
}

// CRF streams sent as copies: once numbered alike, the copy's next AVTPDU carries the other's sequence_num.
TEST(talker_port, a_crf_stream_numbered_as_another_carries_its_sequence)
{
    TwoStreams two{{CRF_48K, CRF_48K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [first, second] = *slots;
    std::array<uint64_t, 1> const timestamp{1'000'000};
    for (int k = 0; k < 4; ++k) {
        EXPECT_TRUE(two.talker.transmit_crf_raw(*first, timestamp));
    }
    two.drop_sent();
    EXPECT_TRUE(two.talker.copy_numbering(*first, *second));
    EXPECT_TRUE(two.talker.transmit_crf_raw(*first, timestamp));
    EXPECT_TRUE(two.talker.transmit_crf_raw(*second, timestamp));
    auto const a = two.next_pdu();
    EXPECT_EQ(sequence_in_pdu(a), uint8_t{4});
    EXPECT_EQ(sequence_in_pdu(two.next_pdu()), sequence_in_pdu(a));
}

// Streams of two kinds (a re-shape between AAF and AM824 half done): the copy still carries the sequence_num, and the
// AAF stream's sample count becomes the AM824 stream's DBC, as a re-shape carries them over.
TEST(talker_port, a_stream_of_another_kind_numbered_as_another_carries_its_sequence_and_count)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AM824_8CH_48K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [first, second] = *slots;
    std::array<float, 12 * 8> const aaf_silence{};
    for (int k = 0; k < 3; ++k) {
        two.talker.transmit_aaf(*first, realtime::GptpClock0::from_ns(k * 125'000LL), 12, aaf_silence);
    }
    two.drop_sent();
    EXPECT_EQ(first->aaf->running_sample_count, uint32_t{36});
    EXPECT_TRUE(two.talker.copy_numbering(*first, *second));
    std::array<float, 6 * 8> const silence{};
    two.talker.transmit_am824(*second, realtime::GptpClock0::from_ns(375'000), 6, silence);
    auto const b = two.next_pdu();
    EXPECT_EQ(sequence_in_pdu(b), uint8_t{3});
    EXPECT_EQ(dbc_in_pdu(b), uint8_t{36});
}

// A restart asked between the primary's AVTPDU and the secondary's, once both were numbered alike: neither toggles mr
// at that AVTPDU, both toggle at the next, so the secondary is never an AVTPDU ahead (Milan v1.3 Annex D).
TEST(talker_port, a_restart_asked_between_the_legs_sends_toggles_both_at_the_next_pdu)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AAF_INT32_8CH_96K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [first, second] = *slots;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    std::vector<std::pair<bool, bool>> mr;
    for (uint64_t k = 0; k < 4; ++k) {
        EXPECT_TRUE(two.talker.copy_numbering(*first, *second));
        EXPECT_TRUE(two.talker.transmit_aaf_raw(*first, k * 12, k * 125'000, 12, render));
        if (k == 1) {
            EXPECT_TRUE(two.talker.toggle_media_clock_restart(0).has_value());
        }
        EXPECT_TRUE(two.talker.transmit_aaf_raw(*second, k * 12, k * 125'000, 12, render));
        auto const a = two.next_pdu();
        auto const b = two.next_pdu();
        mr.emplace_back((a[1] & 0x08U) != 0, (b[1] & 0x08U) != 0);
    }
    EXPECT_TRUE(mr == (std::vector<std::pair<bool, bool>>{{false, false}, {false, false}, {true, true}, {true, true}}));
}

// Streams that are not each other's redundant peers count their restarts apart: one is never numbered as the other.
TEST(talker_port, streams_that_are_not_a_pair_are_not_numbered_alike)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AAF_INT32_8CH_96K}, false};
    auto const slots = two.slots();
    EXPECT_TRUE(slots && !two.talker.copy_numbering(*slots->first, *slots->second));
}

// A redundant pair's legs count their restarts on one counter: a restart asked of the secondary is the primary's too.
TEST(talker_port, a_pair_counts_its_restarts_once)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AAF_INT32_8CH_96K}};
    EXPECT_TRUE(two.talker.toggle_media_clock_restart(1).has_value());
    EXPECT_EQ(two.talker.media_clock_restart_requests(0), uint32_t{1});
    EXPECT_EQ(two.talker.media_clock_restart_requests(1), uint32_t{1});
    TwoStreams apart{{AAF_INT32_8CH_96K, AAF_INT32_8CH_96K}, false};
    EXPECT_TRUE(apart.talker.toggle_media_clock_restart(1).has_value());
    EXPECT_EQ(apart.talker.media_clock_restart_requests(0), uint32_t{0});
}

// A raw audio AVTPDU goes out as the stream's format is: AAF on an AAF stream, AM824 (IEC 61883) on an AM824 one; a
// CRF stream sends none.
TEST(talker_port, a_raw_audio_pdu_is_sent_as_the_stream_s_kind)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AM824_8CH_48K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [aaf, am824] = *slots;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = 0, .pts_ns = 125'000, .frames = 12}, render));
    EXPECT_TRUE(two.talker.transmit_audio_raw(*am824, {.first_index = 0, .pts_ns = 125'000, .frames = 6}, render));
    EXPECT_EQ(two.next_pdu().front(), avtp::AvtpSubtype::aaf);
    EXPECT_EQ(two.next_pdu().front(), avtp::AvtpSubtype::iec_61883_iidc);

    TwoStreams crf{{CRF_48K, CRF_48K}};
    auto const crf_slots = crf.slots();
    EXPECT_TRUE(crf_slots && !crf.talker.transmit_audio_raw(*crf_slots->first, {.first_index = 0, .frames = 6}, render));
    EXPECT_FALSE(crf.wire.pop_tx().has_value());
}

// A withheld raw AVTPDU is numbered but never sent: the next one sent carries the sequence_num and DBC after it, the
// stream's count of AVTPDUs sent ignores it, and a restart owed toggles mr at the next one sent. A stopped stream
// and a CRF stream withhold nothing.
TEST(talker_port, a_withheld_raw_pdu_spends_its_numbering_and_sends_nothing)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AM824_8CH_48K}, false};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [aaf, am824] = *slots;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = 0, .pts_ns = 125'000, .frames = 12}, render));
    two.drop_sent();
    EXPECT_TRUE(two.talker.toggle_media_clock_restart(0).has_value());
    EXPECT_TRUE(
        two.talker.withhold_audio_raw(*aaf, {.first_index = 12, .pts_ns = 250'000, .frames = 12}) ==
        avb_entity::WithholdOutcome::withheld);
    EXPECT_FALSE(two.wire.pop_tx().has_value());
    EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = 24, .pts_ns = 375'000, .frames = 12}, render));
    auto const after = two.next_pdu();
    EXPECT_EQ(sequence_in_pdu(after), uint8_t{2});
    EXPECT_TRUE(after.size() > 1 && (after[1] & 0x08U) != 0);  // the restart, at the first AVTPDU sent after it
    EXPECT_EQ(aaf->aaf->running_sample_count, uint32_t{36});
    EXPECT_EQ(aaf->tx_packets, uint64_t{2});

    EXPECT_TRUE(two.talker.transmit_audio_raw(*am824, {.first_index = 0, .pts_ns = 125'000, .frames = 6}, render));
    EXPECT_TRUE(
        two.talker.withhold_audio_raw(*am824, {.first_index = 6, .pts_ns = 250'000, .frames = 6}) ==
        avb_entity::WithholdOutcome::withheld);
    EXPECT_EQ(am824->am824->running_dbc, uint32_t{12});
    two.drop_sent();
    EXPECT_TRUE(two.talker.transmit_audio_raw(*am824, {.first_index = 12, .pts_ns = 375'000, .frames = 6}, render));
    auto const am824_after = two.next_pdu();
    EXPECT_EQ(sequence_in_pdu(am824_after), uint8_t{2});
    EXPECT_EQ(dbc_in_pdu(am824_after), uint8_t{12});

    two.talker.set_stream_stopped(0, true);
    EXPECT_TRUE(
        two.talker.withhold_audio_raw(*aaf, {.first_index = 36, .pts_ns = 500'000, .frames = 12}) ==
        avb_entity::WithholdOutcome::refused);
    EXPECT_TRUE(
        two.talker.withhold_audio_raw(*am824, {.first_index = 18, .pts_ns = 500'000, .frames = 0}) ==
        avb_entity::WithholdOutcome::refused);
    constexpr uint16_t AM824_TOO_MANY = avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET + 1;
    EXPECT_TRUE(
        two.talker.withhold_audio_raw(*am824, {.first_index = 18, .pts_ns = 500'000, .frames = AM824_TOO_MANY}) ==
        avb_entity::WithholdOutcome::refused);
    two.talker.set_stream_stopped(0, false);
    EXPECT_TRUE(
        two.talker.withhold_audio_raw(*aaf, {.first_index = 36, .pts_ns = 500'000, .frames = 1'000}) ==
        avb_entity::WithholdOutcome::refused);  // oversize
    EXPECT_EQ(aaf->aaf->sequence_num, uint8_t{3});
    EXPECT_EQ(am824->am824->sequence_num, uint8_t{3});
    TwoStreams crf{{CRF_48K, CRF_48K}};
    auto const crf_slots = crf.slots();
    EXPECT_TRUE(crf_slots.has_value());
    if (crf_slots) {
        auto const crf_outcome = crf.talker.withhold_audio_raw(*crf_slots->first, {.first_index = 0, .frames = 6});
        EXPECT_TRUE(crf_outcome == avb_entity::WithholdOutcome::refused);
    }
    EXPECT_TRUE(crf_slots && crf_slots->first->crf->sequence_num == 0);
}

// A withhold met while the stream's guard is held (a reshape under way, here a render of the stream itself, which holds
// it) is owed, not dropped: the stream's next numbered AVTPDU spends every one owed first, so the next AVTPDU sent
// carries the sequence_num and sample count as if each had been withheld in its place, whatever its size. A stopped
// stream owes nothing, guard or not.
TEST(talker_port, a_withhold_the_guard_refuses_is_owed_and_spent_first)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AM824_8CH_48K}, false};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto* const aaf = slots->first;
    if (!aaf->aaf) {
        EXPECT_TRUE(false);
        return;
    }
    auto const& context = *aaf->aaf;
    using avb_entity::WithholdOutcome;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    auto owed = WithholdOutcome::refused;
    avb_entity::StreamRawRenderFn const guarded = [&two, aaf, &owed](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) {
        owed = two.talker.withhold_audio_raw(*aaf, {.first_index = 12, .pts_ns = 250'000, .frames = 12});
        return false;  // nothing sent while the guard is held
    };
    auto stopped = WithholdOutcome::withheld;
    avb_entity::StreamRawRenderFn const guarded_short =
        [&two, aaf, &owed, &stopped](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) {
            owed = two.talker.withhold_audio_raw(*aaf, {.first_index = 24, .pts_ns = 375'000, .frames = 7});
            two.talker.set_stream_stopped(0, true);
            stopped = two.talker.withhold_audio_raw(*aaf, {.first_index = 31, .pts_ns = 400'000, .frames = 12});
            two.talker.set_stream_stopped(0, false);
            return false;
        };
    EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = 0, .pts_ns = 125'000, .frames = 12}, render));
    two.drop_sent();
    EXPECT_FALSE(two.talker.transmit_audio_raw(*aaf, {.first_index = 12, .pts_ns = 250'000, .frames = 12}, guarded));
    EXPECT_TRUE(owed == WithholdOutcome::owed);
    EXPECT_EQ(context.sequence_num, uint8_t{1});  // owed, not yet numbered
    // The next transmit spends the first before its render, which owes a shorter one; stopped, it owes nothing.
    EXPECT_FALSE(two.talker.transmit_audio_raw(*aaf, {.first_index = 24, .pts_ns = 375'000, .frames = 7}, guarded_short));
    EXPECT_TRUE(owed == WithholdOutcome::owed);
    EXPECT_TRUE(stopped == WithholdOutcome::refused);
    EXPECT_EQ(aaf->withholds_owed, uint32_t{1});
    EXPECT_EQ(context.running_sample_count, uint32_t{24});
    EXPECT_FALSE(two.wire.pop_tx().has_value());
    EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = 31, .pts_ns = 500'000, .frames = 12}, render));
    auto const after = two.next_pdu();
    EXPECT_EQ(sequence_in_pdu(after), uint8_t{3});
    EXPECT_EQ(context.running_sample_count, uint32_t{43});  // 12 sent, 12 and 7 owed, 12 sent
    EXPECT_EQ(aaf->tx_packets, uint64_t{2});
}

// A copy of another stream's numbering leaves nothing owed from before it: a withhold owed after it counts its own
// frames alone, so the two legs of a pair keep one sample count.
TEST(talker_port, a_stream_numbered_as_another_forgets_the_frames_it_owed)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AAF_INT32_8CH_96K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [first, second] = *slots;
    if (!second->aaf) {
        EXPECT_TRUE(false);
        return;
    }
    using avb_entity::WithholdOutcome;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    auto owed = WithholdOutcome::refused;
    avb_entity::StreamRawRenderFn const guarded = [&two, second, &owed](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) {
        owed = two.talker.withhold_audio_raw(*second, {.first_index = 12, .pts_ns = 250'000, .frames = 12});
        return false;  // nothing sent while the guard is held
    };
    EXPECT_TRUE(two.talker.transmit_audio_raw(*first, {.first_index = 0, .pts_ns = 125'000, .frames = 12}, render));
    two.drop_sent();
    EXPECT_FALSE(two.talker.transmit_audio_raw(*second, {.first_index = 0, .pts_ns = 125'000, .frames = 12}, guarded));
    EXPECT_TRUE(owed == WithholdOutcome::owed);
    EXPECT_TRUE(two.talker.copy_numbering(*first, *second));
    ++second->withholds_owed;  // as a withhold does that meets another reshape, with no AVTPDU sent between
    second->owed_frames += 12;
    EXPECT_TRUE(two.talker.transmit_audio_raw(*second, {.first_index = 24, .pts_ns = 375'000, .frames = 12}, render));
    EXPECT_EQ(sequence_in_pdu(two.next_pdu()), uint8_t{2});
    EXPECT_EQ(second->aaf->running_sample_count, uint32_t{36});  // the first's 12, 12 withheld since, 12 sent
}

// An AVTPDU whose render refuses (a sender withholding it) moves neither its numbering nor mr: a restart owed toggles mr
// once, at the next AVTPDU sent, and the AVTPDUs after it keep the new state.
TEST(talker_port, a_refused_render_leaves_a_restart_owed_to_the_next_pdu_sent)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AM824_8CH_48K}, false};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto* const aaf = slots->first;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    avb_entity::StreamRawRenderFn const lacking = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return false; };
    EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = 0, .pts_ns = 125'000, .frames = 12}, render));
    two.drop_sent();
    EXPECT_TRUE(two.talker.toggle_media_clock_restart(0).has_value());
    for (uint64_t k = 1; k < 4; ++k) {
        EXPECT_FALSE(two.talker.transmit_audio_raw(*aaf, {.first_index = k * 12, .pts_ns = k * 125'000, .frames = 12}, lacking));
    }
    EXPECT_FALSE(two.wire.pop_tx().has_value());
    EXPECT_TRUE(aaf->aaf->sequence_num == 1 && !aaf->mr && aaf->mr_hold == 0);
    std::vector<bool> mr;
    for (uint64_t k = 4; k < 7; ++k) {
        EXPECT_TRUE(two.talker.transmit_audio_raw(*aaf, {.first_index = k * 12, .pts_ns = k * 125'000, .frames = 12}, render));
        auto const pdu = two.next_pdu();
        mr.push_back(pdu.size() > 1 && (pdu[1] & 0x08U) != 0);
    }
    EXPECT_TRUE(mr == (std::vector<bool>{true, true, true}));
}

// Milan v1.3 Annex D: a redundant pair is one stream sent twice. A restart asked of one stream alone is owed by both,
// so a copy of the other's numbering does not erase it: both toggle mr at one AVTPDU, once.
TEST(talker_port, a_restart_asked_of_either_of_a_pair_toggles_both_once)
{
    TwoStreams two{{AAF_INT32_8CH_96K, AAF_INT32_8CH_96K}};
    auto const slots = two.slots();
    if (!slots) {
        return;
    }
    auto const [first, second] = *slots;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    auto const mr_changes = [&](uint16_t const asked) {
        EXPECT_TRUE(two.talker.toggle_media_clock_restart(asked).has_value());
        size_t changes = 0;
        bool last = first->mr;
        for (uint64_t k = 0; k < 2 * avb_entity::TalkerStreams::MR_HOLD_PDUS; ++k) {
            EXPECT_TRUE(two.talker.copy_numbering(*first, *second));
            EXPECT_TRUE(two.talker.transmit_aaf_raw(*first, k * 12, k * 125'000, 12, render));
            EXPECT_TRUE(two.talker.transmit_aaf_raw(*second, k * 12, k * 125'000, 12, render));
            auto const a = two.next_pdu();
            auto const b = two.next_pdu();
            EXPECT_TRUE(
                a.size() > 1 && b.size() > 1 && sequence_in_pdu(a) == sequence_in_pdu(b) && (a[1] & 0x08U) == (b[1] & 0x08U));
            changes += ((a[1] & 0x08U) != 0) != last ? 1U : 0U;
            last = (a[1] & 0x08U) != 0;
        }
        return changes;
    };
    EXPECT_EQ(mr_changes(1), size_t{1});  // asked of the destination alone
    EXPECT_EQ(mr_changes(0), size_t{1});  // asked of the source alone
}

namespace {

/// One raw AAF frame sent on @p port (opened single threaded or not): its payload's size, and
/// whether it was rendered in the port's frame, both read while the talker lives.
auto rendered_in_port(avb_entity::StreamPort& port, bool const single_threaded) -> std::pair<size_t, bool>
{
    EXPECT_TRUE(port.set_single_threaded(single_threaded).has_value());
    open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    std::span<uint8_t const> rendered;
    avb_entity::StreamRawRenderFn const render = [&rendered](std::span<uint8_t> payload, uint32_t, uint64_t, uint64_t) {
        rendered = payload;
        return true;
    };
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 1200, 0x2'0000'1000ULL, 12, render));
    EXPECT_EQ(talker.slot_for(0)->tx_packets, uint64_t{1});
    auto const sent = port.test_port()->pop_tx();
    EXPECT_TRUE(sent.has_value() && sent->frame.size() == VLAN_HEADER_LENGTH + avtp::AafPdu::HEADER_LENGTH + rendered.size());
    return {rendered.size(), port.test_port()->holds(rendered)};
}

}  // namespace

// On a port one thread drives, a raw AAF frame is rendered straight into the port's slot behind
// the header; on a serialized one it is rendered outside the guard, then copied into the slot.
TEST(talker_port, a_single_threaded_port_renders_in_the_slot)
{
    avb_entity::StreamPort single;
    auto const [in_place, held] = rendered_in_port(single, true);
    EXPECT_EQ(in_place, size_t{12 * 8 * 4});
    EXPECT_TRUE(held);
    avb_entity::StreamPort shared;
    auto const [staged, staged_held] = rendered_in_port(shared, false);
    EXPECT_EQ(staged, size_t{12 * 8 * 4});
    EXPECT_FALSE(staged_held);
}

// A frame rendered in the port's slot is tagged as a staged one is: with the VID and the priority in force, which a
// Domain adopted from the wire moves (set_vlan), not the configured priority.
TEST(talker_port, a_frame_rendered_in_the_slot_carries_the_priority_in_force)
{
    for (bool const single_threaded : {true, false}) {
        avb_entity::StreamPort port;
        EXPECT_TRUE(port.set_single_threaded(single_threaded).has_value());
        auto& wire = open_test_port(port);
        ptpclient::MediaClockGenerator const media_clock{};
        std::atomic<int64_t> const last_gptp_ns{0};
        avb_entity::TalkerStreams talker{
            avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
            media_clock,
            last_gptp_ns,
            std::pmr::get_default_resource()};
        EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
        EXPECT_TRUE(talker.open_tx(port).has_value());
        talker.set_vlan(0x123, 5);
        avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
        EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 0x2'0000'1000ULL, 12, render));
        auto const sent = wire.pop_tx();
        EXPECT_TRUE(sent.has_value() && sent->frame.size() > VLAN_HEADER_LENGTH);
        // TCI after the TPID: PCP 5, VID 0x123.
        EXPECT_TRUE(sent.has_value() && same_bytes(std::span{sent->frame}.subspan(14, 2), std::array<uint8_t, 2>{0xA1, 0x23}));
    }
}

// On a timed port one thread drives, a raw frame is still rendered in the slot, and receives its launch
// time after the render: the time the port records is the frame's, in commit order.
TEST(talker_port, a_timed_single_threaded_port_renders_in_the_slot_and_times_it_after)
{
    avb_entity::StreamPort port;
    EXPECT_TRUE(port.set_single_threaded(true).has_value());
    auto& wire = open_test_port(port, /*launch_time=*/true);
    port.set_phc_clock([] { return int64_t{4'999'000'000}; });
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    std::span<uint8_t const> rendered;
    avb_entity::StreamRawRenderFn const render = [&rendered](std::span<uint8_t> payload, uint32_t, uint64_t, uint64_t) {
        rendered = payload;
        return true;
    };
    avb_entity::StreamRawRenderFn const refuse = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return false; };
    EXPECT_FALSE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 5'002'000'000, 12, refuse, 5'000'500'000));
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 5'002'000'000, 12, render, 5'000'000'000));
    EXPECT_TRUE(wire.holds(rendered));
    auto const sent = wire.pop_tx();
    EXPECT_TRUE(sent.has_value() && sent->launch_time_ns == 5'000'000'000);  // the refused frame held no place
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
}

// A frame sent by destination alone is the tagged frame around the payload, untimed and
// counted on no slot.
TEST(talker_port, a_frame_by_destination_is_the_tagged_frame_untimed)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3}, media_clock, last_gptp_ns, nullptr};
    talker.send_stream_frame(kDest, std::array<uint8_t, 4>{0x02, 0x00, 0x00, 0x00});  // no port yet: nothing
    EXPECT_TRUE(talker.open_tx(port).has_value());
    std::array<uint8_t, 4> const payload{0x02, 0x81, 0x00, 0x07};
    talker.send_stream_frame(kDest, payload);
    auto const sent = wire.pop_tx();
    EXPECT_TRUE(sent.has_value() && same_bytes(sent->frame, vlan_frame(payload, 2, 3)) && sent->launch_time_ns == 0);
    EXPECT_EQ(wire.tx_pending(), size_t{0});
}

// A CRF PDU committed on the port is likewise the tagged frame around what
// serialize_crf_raw builds.
TEST(talker_port, crf_frame_is_the_tagged_frame_send_vlan_builds)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3}, media_clock, last_gptp_ns, nullptr};
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x041060010000BB80ULL), kStreamId, kDest).has_value());  // Milan CRF
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* slot = talker.slot_for(1);
    EXPECT_TRUE(slot != nullptr && slot->crf.has_value());

    auto twin = *slot->crf;
    std::array<uint64_t, 1> const ts{0x0123'4567'89AB'CDEFULL};
    EXPECT_TRUE(talker.transmit_crf_raw(*slot, ts));
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE> expected{};
    EXPECT_EQ(avb_entity::serialize_crf_raw(twin, expected, ts), expected.size());
    auto const sent = wire.pop_tx();
    EXPECT_TRUE(sent.has_value());
    EXPECT_TRUE(same_bytes(sent->frame, vlan_frame(expected, 2, 3)));
    EXPECT_EQ(sent->frame.size(), VLAN_HEADER_LENGTH + expected.size());
}

// The float AM824 and AAF paths serialize into the port's window too: the
// frame carries the tagged header and their AVTPDU.
TEST(talker_port, float_paths_serialize_into_the_port_window)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    std::vector<float> const src(12U * 8U, 0.5F);

    talker.transmit_aaf(*talker.slot_for(0), realtime::GptpClock0::from_ns(1'000'000), 12, src);
    auto const aaf = wire.pop_tx();
    EXPECT_TRUE(aaf.has_value());
    EXPECT_EQ(aaf->frame.size(), VLAN_HEADER_LENGTH + avtp::AafPdu::HEADER_LENGTH + (12U * 8U * 4U));
    std::span<uint8_t const> const frame = aaf->frame;
    auto const header = vlan_frame({}, 2, 3);
    EXPECT_TRUE(same_bytes(frame.first(18), header));
    EXPECT_EQ(frame[18], avtp::AvtpSubtype::aaf);
}

// A transmit that sends nothing leaves no frame on the port, and flush()
// reaches the port once a call.
TEST(talker_port, a_refused_render_commits_nothing_and_flush_reaches_the_port)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.flush_tx().has_value());  // no port yet: nothing to flush
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* slot = talker.slot_for(0);
    avb_entity::StreamRawRenderFn const refuse = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return false; };
    EXPECT_FALSE(talker.transmit_aaf_raw(*slot, 0, 1'000'000, 12, refuse));
    EXPECT_EQ(wire.tx_pending(), size_t{0});
    EXPECT_EQ(slot->aaf->sequence_num, uint8_t{0});
    EXPECT_TRUE(talker.flush_tx().has_value());
    EXPECT_TRUE(talker.flush_tx().has_value());
    EXPECT_EQ(wire.tx_flushes(), size_t{2});
}

// Each raw transmit hands a timed port the launch time it was given (when the frame is due on the
// wire), in commit order; an untimed frame goes at the PHC's now, after the last. A port without
// launch time, or without a PHC, is told 0 and sends at once.
TEST(talker_port, each_frame_carries_its_launch_time_to_the_port)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port, /*launch_time=*/true);
    port.set_phc_clock([] { return int64_t{4'999'000'000}; });  // 1 ms before the first is due
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x041060010000BB80ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t> payload, uint32_t, uint64_t, uint64_t) {
        std::ranges::fill(payload, uint8_t{0x5A});
        return true;
    };
    uint64_t const pts = 5'002'000'000;  // presented 2 ms after it is due
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, pts, 12, render, pts - 2'000'000));
    std::array<uint64_t, 1> const ts{pts + 125'000};
    EXPECT_TRUE(talker.transmit_crf_raw(*talker.slot_for(1), ts, 5'000'125'000));
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 12, pts + 125'000, 12, render));
    auto const first = wire.pop_tx();
    auto const second = wire.pop_tx();
    auto const third = wire.pop_tx();
    EXPECT_TRUE(first && second && third);
    EXPECT_EQ(first->launch_time_ns, int64_t{5'000'000'000});
    EXPECT_EQ(second->launch_time_ns, int64_t{5'000'125'000});
    EXPECT_EQ(third->launch_time_ns, second->launch_time_ns);  // now is earlier: held at the last
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});

    avb_entity::StreamPort untimed;
    auto& untimed_wire = open_test_port(untimed);
    EXPECT_TRUE(talker.open_tx(untimed).has_value());
    EXPECT_TRUE(talker.transmit_crf_raw(*talker.slot_for(1), ts, 5'000'250'000));
    auto const sent = untimed_wire.pop_tx();
    EXPECT_TRUE(sent.has_value() && sent->launch_time_ns == 0);
}

// A frame the port refuses (a full ring) consumes no sequence number and is
// not counted; the next accepted frame carries the number it would have.
TEST(talker_port, a_refused_commit_consumes_no_sequence_number)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x041060010000BB80ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* aaf = talker.slot_for(0);
    auto* crf = talker.slot_for(1);
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t> payload, uint32_t, uint64_t, uint64_t) {
        std::ranges::fill(payload, uint8_t{0x5A});
        return true;
    };
    std::array<uint64_t, 1> const ts{1'000'000};

    wire.refuse_commits(true);
    EXPECT_FALSE(talker.transmit_aaf_raw(*aaf, 0, 1'000'000, 12, render));
    EXPECT_FALSE(talker.transmit_crf_raw(*crf, ts));
    EXPECT_EQ(aaf->aaf->sequence_num, uint8_t{0});
    EXPECT_EQ(crf->crf->sequence_num, uint8_t{0});
    EXPECT_EQ(aaf->tx_packets, uint64_t{0});
    EXPECT_EQ(talker.tx_counters(0)->pdus.load(), 0U);
    EXPECT_EQ(wire.tx_pending(), size_t{0});

    wire.refuse_commits(false);
    EXPECT_TRUE(talker.transmit_aaf_raw(*aaf, 0, 1'000'000, 12, render));
    EXPECT_TRUE(talker.transmit_crf_raw(*crf, ts));
    auto const sent_aaf = wire.pop_tx();
    auto const sent_crf = wire.pop_tx();
    EXPECT_TRUE(sent_aaf.has_value() && sent_crf.has_value());
    if (sent_aaf && sent_crf) {
        EXPECT_EQ(sent_aaf->frame[18 + 2], uint8_t{0});  // AAF sequence_num
        EXPECT_EQ(sent_crf->frame[18 + 2], uint8_t{0});  // CRF sequence_num
    }
    EXPECT_EQ(aaf->aaf->sequence_num, uint8_t{1});
    EXPECT_EQ(aaf->tx_packets, uint64_t{1});
}

// On a port checked at the kick (StreamPortConfig::late_at_kick), a frame the ring refuses is withdrawn by the talker:
// the next frame is not held at its time and is the only one flush_tx() counts late; with the kick another thread's,
// flush_tx() checks nothing.
TEST(talker_port, at_the_kick_a_refused_commit_holds_no_place_and_flush_counts_the_rest)
{
    avb_entity::StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = kPortMac}, true, /*late_at_kick=*/true).has_value());
    auto& wire = *port.test_port();
    int64_t phc = 5'000'000'000;
    port.set_phc_clock([&phc] { return phc; });
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x041060010000BB80ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    std::array<uint64_t, 1> const ts{5'001'000'000};
    wire.refuse_commits(true);
    EXPECT_FALSE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 5'002'000'000, 12, render, 5'000'500'000));
    EXPECT_FALSE(talker.transmit_crf_raw(*talker.slot_for(1), ts, 5'000'400'000));
    wire.refuse_commits(false);
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 5'002'000'000, 12, render, 5'000'100'000));
    auto const sent = wire.pop_tx();
    EXPECT_TRUE(sent.has_value() && sent->launch_time_ns == 5'000'100'000);  // not held at a refused frame's time
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
    phc = 5'000'150'000;
    EXPECT_TRUE(talker.flush_tx().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});
    phc = 5'000'200'000;
    EXPECT_TRUE(talker.transmit_crf_raw(*talker.slot_for(1), ts, 5'000'250'000));
    EXPECT_TRUE(talker.set_external_kick(true));
    phc = 5'000'300'000;
    EXPECT_TRUE(talker.flush_tx().has_value());
    EXPECT_TRUE(talker.kick_tx().has_value());
    EXPECT_TRUE(talker.set_external_kick(false));
    EXPECT_TRUE(talker.flush_tx().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});  // the externally kicked frame is not counted
}

// On a port whose launch window has a horizon and no send_untimed, a frame due past the horizon is dropped by the
// talker, staged or rendered in place: nothing reaches the wire, it is counted, and the next frame keeps its own time.
TEST(talker_port, a_frame_past_the_window_s_horizon_is_dropped)
{
    for (bool const single : {false, true}) {
        avb_entity::StreamPort port;
        EXPECT_TRUE(port.set_single_threaded(single).has_value());
        EXPECT_TRUE(port.open_test({.hardware_address = kPortMac}, true).has_value());
        EXPECT_EQ(port.writes_in_place(), single);
        auto& wire = *port.test_port();
        port.set_phc_clock([] { return int64_t{5'000'000'000}; });
        EXPECT_TRUE(port.set_launch_window({.horizon = realtime::Nanoseconds{1'000'000}}));
        ptpclient::MediaClockGenerator const media_clock{};
        std::atomic<int64_t> const last_gptp_ns{0};
        avb_entity::TalkerStreams talker{
            avb_entity::TalkerStreamsConfig{.sample_rate = 96'000, .vlan_id = 2, .stream_pcp = 3},
            media_clock,
            last_gptp_ns,
            std::pmr::get_default_resource()};
        EXPECT_TRUE(talker.open_stream(spec_of(0, 0x020702200200C000ULL), kStreamId, kDest).has_value());
        EXPECT_TRUE(talker.open_tx(port).has_value());
        avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
        EXPECT_FALSE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 5'009'000'000, 12, render, 5'005'000'000));
        EXPECT_FALSE(wire.pop_tx().has_value());
        EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 5'002'000'000, 12, render, 5'000'100'000));
        auto const sent = wire.pop_tx();
        EXPECT_EQ(sent ? sent->launch_time_ns : int64_t{-1}, int64_t{5'000'100'000});
        EXPECT_EQ(port.out_of_window(), uint64_t{1});
        EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
    }
}

// A 96 kHz AM824 stream under a 48 kHz media clock (reformatted from 48 kHz) is labelled 96 kHz on
// the wire by both the raw and the float paths; the raw frame is the tagged frame around what
// serialize_am824_raw builds, and a refused commit consumes no sequence number.
TEST(talker_port, am824_frames_carry_the_streams_own_rate)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x00a0020240000200ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.reformat_stream(spec_of(0, 0x00a0040240000200ULL)).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* slot = talker.slot_for(0);
    EXPECT_TRUE(slot != nullptr && slot->am824.has_value());

    auto twin = *slot->am824;
    uint64_t const pts = 0x0000'0002'0000'1000ULL;
    EXPECT_TRUE(talker.transmit_am824_raw(*slot, 9600, pts, 12, am824_render(2)));
    std::array<uint8_t, 512> expected{};
    size_t const len = avb_entity::serialize_am824_raw(twin, expected, 12, 9600, pts, am824_render(2));
    EXPECT_EQ(len, avtp::Am824Pdu::HEADER_LENGTH + (12U * 2U * 4U));
    auto const raw = wire.pop_tx();
    EXPECT_TRUE(raw.has_value());
    EXPECT_TRUE(same_bytes(raw->frame, vlan_frame(std::span{expected}.first(len), 2, 3)));
    auto const raw_pdu = avtp::am824_parse_header(std::span<uint8_t const>{raw->frame}.subspan(18));
    EXPECT_TRUE(raw_pdu.has_value() && raw_pdu->sample_rate() == avtp::Am824SampleRate::rate_96_khz);

    std::vector<float> const src(12U * 2U, 0.25F);
    talker.transmit_am824(*slot, realtime::GptpClock0::from_ns(1'000'000), 12, src);
    auto const decoded = wire.pop_tx();
    EXPECT_TRUE(decoded.has_value());
    auto const float_pdu = avtp::am824_parse_header(std::span<uint8_t const>{decoded->frame}.subspan(18));
    EXPECT_TRUE(float_pdu.has_value() && float_pdu->sample_rate() == avtp::Am824SampleRate::rate_96_khz);

    wire.refuse_commits(true);
    uint8_t const seq = slot->am824->sequence_num;
    EXPECT_FALSE(talker.transmit_am824_raw(*slot, 9612, pts + 125'000, 12, am824_render(2)));
    EXPECT_EQ(slot->am824->sequence_num, seq);
    wire.refuse_commits(false);

    // not an AM824 slot: nothing sent
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x020702200200C000ULL), kStreamId, kDest).has_value());
    EXPECT_FALSE(talker.transmit_am824_raw(*talker.slot_for(1), 0, pts, 12, am824_render(2)));
    EXPECT_EQ(wire.tx_pending(), size_t{0});
}

// A stream re-shaped from AAF to AM824 and back (reformat_stream) sends the new kind's PDUs, its
// sequence numbers going on across each change; the AAF reframer goes and comes with the kind.
TEST(talker_port, a_kind_change_sends_the_new_kind_with_continuing_sequence_numbers)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    constexpr uint64_t AAF_48K_INT32_2CH = 0x0205022000806000ULL;
    EXPECT_TRUE(talker.open_stream(spec_of(0, AAF_48K_INT32_2CH), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = talker.slot_for(0);
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    std::vector<std::pair<uint8_t, uint8_t>> sent;  // (subtype, sequence_num)
    auto const pop = [&wire, &sent] {
        while (auto const frame = wire.pop_tx()) {
            sent.emplace_back(frame->frame[18], frame->frame[18 + 2]);
        }
    };
    uint64_t index = 0;
    for (int i = 0; i < 3; ++i, index += 6) {
        EXPECT_TRUE(talker.transmit_aaf_raw(*slot, index, 1'000'000 + index, 6, render));
    }
    EXPECT_TRUE(talker.reformat_stream(spec_of(0, 0x00a0020240000200ULL)).has_value());
    EXPECT_TRUE(slot->am824.has_value() && !slot->aaf.has_value() && !slot->reframer.has_value());
    EXPECT_FALSE(talker.transmit_aaf_raw(*slot, index, 1'000'000 + index, 6, render));
    for (int i = 0; i < 2; ++i, index += 6) {
        EXPECT_TRUE(talker.transmit_am824_raw(*slot, index, 1'000'000 + index, 6, am824_render(2)));
    }
    EXPECT_TRUE(talker.reformat_stream(spec_of(0, AAF_48K_INT32_2CH)).has_value());
    EXPECT_TRUE(slot->aaf.has_value() && !slot->am824.has_value() && slot->reframer.has_value());
    EXPECT_FALSE(talker.transmit_am824_raw(*slot, index, 1'000'000 + index, 6, am824_render(2)));
    EXPECT_TRUE(talker.transmit_aaf_raw(*slot, index, 1'000'000 + index, 6, render));
    pop();
    EXPECT_EQ(sent.size(), size_t{6});
    for (size_t i = 0; i < sent.size(); ++i) {
        bool const am824 = i == 3 || i == 4;
        EXPECT_EQ(sent[i].first, am824 ? avtp::AvtpSubtype::iec_61883_iidc : avtp::AvtpSubtype::aaf);
        EXPECT_EQ(sent[i].second, static_cast<uint8_t>(i));
    }
    auto const crf = spec_of(0, 0x041060010000BB80ULL);
    EXPECT_FALSE(talker.reformat_stream(crf).has_value());  // never to CRF
    EXPECT_TRUE(slot->aaf.has_value());
}

//
// Stream frame templates
//

namespace {

/// An AAF format word (IEEE 1722-2016 Clause 7.3.4): nsr, sample format, bit depth, channels, samples per frame.
constexpr auto aaf_word(
    uint8_t const nsr, avtp::AafFormat const format, uint8_t const depth, uint16_t const channels, uint16_t const samples)
    -> uint64_t
{
    return (uint64_t{avtp::AvtpSubtype::aaf} << 56U) | (uint64_t{nsr} << 48U) | (uint64_t{static_cast<uint8_t>(format)} << 40U) |
        (uint64_t{depth} << 32U) | (uint64_t{channels} << 22U) | (uint64_t{samples} << 12U);
}

constexpr std::array<uint64_t, 4> kTemplateFormats{
    aaf_word(0x07, avtp::AafFormat::int_32bit, 32, 8, 12),
    aaf_word(0x05, avtp::AafFormat::int_24bit, 24, 2, 6),
    aaf_word(0x05, avtp::AafFormat::int_16bit, 16, 1, 6),
    aaf_word(0x09, avtp::AafFormat::float_32bit, 32, 4, 24)};

/// A render writing each payload byte from the packet's first index.
avb_entity::StreamRawRenderFn const kPatternRender = [](std::span<uint8_t> payload, uint32_t, uint64_t first_index, uint64_t) {
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>(first_index + (i * 7U));
    }
    return true;
};

/// Whether @p frame is @p tmpl written with @p sequence, @p timestamp, @p mr and @p tu, then @p payload_length octets.
auto is_template_frame(
    avb_entity::StreamFrameTemplate const& tmpl,
    std::span<uint8_t const> const frame,
    size_t const payload_length,
    uint8_t const sequence,
    uint32_t const timestamp,
    bool const mr,
    bool const tu) -> bool
{
    std::array<uint8_t, avb_entity::StreamFrameTemplate::CAPACITY> expected{};
    return tmpl.write(sequence, timestamp, mr, tu, expected) && frame.size() == tmpl.length + payload_length &&
        same_bytes(frame.first(tmpl.length), std::span{expected}.first(tmpl.length));
}

}  // namespace

// A template patched with random fields equals serialize_aaf_raw() behind build_stream_frame() byte for byte, over
// random streams, formats, channel counts, frames, destinations, VIDs and PCPs.
TEST(talker_template, a_patched_template_equals_the_serialized_frame)
{
    std::mt19937 rng{0x1722};
    constexpr std::array<avtp::AafFormat, 4> formats{
        avtp::AafFormat::float_32bit, avtp::AafFormat::int_32bit, avtp::AafFormat::int_24bit, avtp::AafFormat::int_16bit};
    std::array<uint8_t, net::MAX_ETHERNET_PAYLOAD + 32> serialized{};
    std::array<uint8_t, net::MAX_ETHERNET_PAYLOAD + 32> frame{};
    for (int k = 0; k < 2000; ++k) {
        auto const format = formats[rng() % formats.size()];
        auto const channels = static_cast<uint16_t>(1 + (rng() % 64));
        auto const frames = static_cast<uint16_t>(1 + (rng() % 24));
        ieee::Eui48 dest{};
        for (auto& b : dest.value) {
            b = static_cast<uint8_t>(rng());
        }
        tsn::StreamId const id{dest, static_cast<uint16_t>(rng())};
        avtp::AafStreamOutputContext ctx{id, format, avtp::AafSampleRate::rate_48_khz, channels, 24, /*pres_offset=*/0};
        ctx.sequence_num = static_cast<uint8_t>(rng());
        auto const vid = static_cast<uint16_t>(rng() & 0x0FFFU);
        auto const pcp = static_cast<uint8_t>(rng() & 0x07U);
        uint64_t const pts = (uint64_t{rng()} << 32U) | rng();
        bool const tu = (rng() & 1U) != 0;
        bool const mr = (rng() & 1U) != 0;
        auto const tmpl = avb_entity::aaf_frame_template(ctx, frames, avb_entity::stream_frame_header(dest, kPortMac, vid, pcp));
        uint8_t const sequence = ctx.sequence_num;
        size_t const pdu = avb_entity::serialize_aaf_raw(
            ctx, std::span{serialized}.first(net::MAX_ETHERNET_PAYLOAD), frames, 0, pts, kPatternRender, tu, mr);
        EXPECT_EQ(tmpl.has_value(), pdu != 0);
        if (!tmpl || pdu == 0) {
            continue;
        }
        size_t const length = avb_entity::build_stream_frame(frame, dest, kPortMac, vid, pcp, std::span{serialized}.first(pdu));
        EXPECT_TRUE(is_template_frame(
            *tmpl,
            std::span{frame}.first(length),
            pdu - avtp::AafPdu::HEADER_LENGTH,
            sequence,
            static_cast<uint32_t>(pts),
            mr,
            tu));
    }
}

//
// A talker stream offloaded from the kit
//

// Each change of an open stream's frames is told, its template then the new one: a new VID or PCP for every open
// stream, a new destination for its stream; a set_vlan() or set_destination() that changes nothing tells nothing,
// and neither does reformat_stream(), whose change the kit tells once the entity accepted it.
TEST(talker_offload, a_new_vid_pcp_or_format_is_told_as_a_change_of_the_frames)
{
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, aaf_word(0x05, avtp::AafFormat::int_32bit, 32, 8, 6)), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x041060010000BB80ULL), kStreamId, kDest).has_value());  // Milan CRF
    std::vector<uint16_t> told;
    talker.set_on_frames_changed([&told](uint16_t const idx) { told.push_back(idx); });
    talker.set_vlan(2, 3);
    EXPECT_TRUE(told.empty());
    talker.set_vlan(5, 3);
    EXPECT_TRUE(told == (std::vector<uint16_t>{0, 1}));
    talker.set_vlan(5, 6);
    EXPECT_TRUE(told == (std::vector<uint16_t>{0, 1, 0, 1}));
    auto const tagged = talker.frame_template(0, kPortMac);
    EXPECT_TRUE(tagged && same_bytes(std::span{tagged->bytes}.subspan(14, 2), std::array<uint8_t, 2>{0xC0, 0x05}));

    ieee::Eui48 const moved{0x91, 0xE0, 0xF0, 0x00, 0xFE, 0x42};
    talker.set_destination(1, kDest);
    talker.set_destination(1, moved);
    talker.set_destination(7, moved);  // no such stream
    EXPECT_TRUE(told == (std::vector<uint16_t>{0, 1, 0, 1, 1}));
    auto const crf = talker.frame_template(1, kPortMac);
    EXPECT_TRUE(crf && same_bytes(std::span{crf->bytes}.first(6), moved.value));

    EXPECT_TRUE(talker.reformat_stream(spec_of(0, aaf_word(0x05, avtp::AafFormat::int_32bit, 32, 2, 6))).has_value());
    auto const narrowed = talker.frame_template(0, kPortMac);
    EXPECT_TRUE(narrowed && same_bytes(std::span{narrowed->bytes}.subspan(38, 2), std::array<uint8_t, 2>{0x00, 48}));  // 6 x 2 x 4
    EXPECT_EQ(told.size(), size_t{5});
}

// IEEE 1722-2016 Clause 10.4: a media clock restart toggles mr on the next CRF PDU and the bit
// stays toggled; two requests before a PDU toggle it once; an index with no stream has none to toggle.
TEST(talker_crf, a_toggled_restart_sets_mr_on_the_next_pdu)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x0205022000806000ULL), kStreamId, kDest).has_value());  // AAF
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x041060010000BB80ULL), kStreamId, kDest).has_value());  // Milan CRF
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* slot = talker.slot_for(1);
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());  // the AAF stream's: not the CRF's
    EXPECT_FALSE(talker.toggle_media_clock_restart(5).has_value());
    EXPECT_FALSE(talker.toggle_media_clock_restart(static_cast<uint16_t>(avb_entity::MAX_ENTITY_STREAMS)).has_value());

    std::array<uint64_t, 1> const ts{1'000'000};
    std::vector<bool> mr;
    auto const send = [&] {
        EXPECT_TRUE(talker.transmit_crf_raw(*slot, ts));
        auto const sent = wire.pop_tx();
        EXPECT_TRUE(sent.has_value());
        auto const pdu = avtp::crf_parse_header(std::span<uint8_t const>{sent->frame}.subspan(VLAN_HEADER_LENGTH));
        mr.push_back(pdu.has_value() && pdu->mr());
    };
    send();
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
    for (int i = 0; i < avb_entity::TalkerStreams::MR_HOLD_PDUS; ++i) {
        send();
    }
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
    send();
    send();
    std::vector<bool> expected{false};
    expected.insert(expected.end(), avb_entity::TalkerStreams::MR_HOLD_PDUS, true);
    expected.insert(expected.end(), 2, false);
    EXPECT_TRUE(mr == expected);
    EXPECT_EQ(talker.tx_counters(1)->mr_toggles.load(), uint32_t{2});

    // From another thread (a host's media tick), the request reaches the first PDU its hold allows all the same.
    for (int i = 2; i < avb_entity::TalkerStreams::MR_HOLD_PDUS; ++i) {
        send();
    }
    std::thread tick{[&talker] { EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value()); }};
    tick.join();
    send();
    EXPECT_TRUE(mr.back());
    EXPECT_EQ(talker.tx_counters(1)->mr_toggles.load(), uint32_t{3});
}

// A stop forgets each stream: a toggle is refused until a stream opens at the index again, and one
// pending at the stop fires on nothing that reopens there.
TEST(talker_crf, close_tx_forgets_the_open_streams)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    constexpr uint64_t AAF = 0x0205022000806000ULL;
    constexpr uint64_t CRF = 0x041060010000BB80ULL;
    EXPECT_TRUE(talker.open_stream(spec_of(1, CRF), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());  // pending at the stop
    talker.close_tx();
    EXPECT_FALSE(talker.toggle_media_clock_restart(1).has_value());

    // The index reopens as AAF: its stream toggles like any other.
    EXPECT_TRUE(talker.open_stream(spec_of(1, AAF), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
    talker.close_tx();

    // Reopened as CRF: the toggle pending at the stop is gone, so the first PDU carries mr clear.
    EXPECT_TRUE(talker.open_stream(spec_of(1, CRF), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    std::array<uint64_t, 1> const ts{1'000'000};
    EXPECT_TRUE(talker.transmit_crf_raw(*talker.slot_for(1), ts));
    auto const sent = wire.pop_tx();
    EXPECT_TRUE(sent.has_value());
    auto const pdu = avtp::crf_parse_header(std::span<uint8_t const>{sent->frame}.subspan(VLAN_HEADER_LENGTH));
    EXPECT_TRUE(pdu.has_value() && !pdu->mr());
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
}

// The hold counts PDUs sent: a render refused within it neither sends nor shortens it, so the toggled state still
// reaches eight PDUs on the wire before the next request toggles it back.
TEST(talker_mr, a_refused_render_does_not_shorten_the_hold)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x0205022000806000ULL), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    avb_entity::StreamRawRenderFn const refuse = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return false; };
    auto* const slot = talker.slot_for(0);
    std::vector<bool> mr;
    for (uint64_t index = 0; index < 10 * 6; index += 6) {
        EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
        EXPECT_FALSE(talker.transmit_aaf_raw(*slot, index, 1'000'000, 6, refuse));
        EXPECT_FALSE(talker.transmit_aaf_raw(*slot, index, 1'000'000, 6, refuse));
        EXPECT_TRUE(talker.transmit_aaf_raw(*slot, index, 1'000'000 + (index * 20'833), 6, render));
        auto const sent = wire.pop_tx();
        auto const pdu =
            sent ? avtp::aaf_parse_header(std::span<uint8_t const>{sent->frame}.subspan(VLAN_HEADER_LENGTH)) : std::nullopt;
        mr.push_back(pdu.has_value() && pdu->mr());
    }
    std::vector<bool> expected(8, true);
    expected.insert(expected.end(), 2, false);
    EXPECT_TRUE(mr == expected);
}

// The float paths (an entity that renders its own samples) carry a requested restart as the raw ones do.
TEST(talker_mr, the_float_paths_carry_a_toggle)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x0205022000806000ULL), kStreamId, kDest).has_value());  // AAF
    EXPECT_TRUE(talker.open_stream(spec_of(1, 0x00a0020240000200ULL), kStreamId, kDest).has_value());  // AM824
    EXPECT_TRUE(talker.open_tx(port).has_value());
    std::vector<float> const src(size_t{6} * 2, 0.25F);
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
    EXPECT_TRUE(talker.toggle_media_clock_restart(1).has_value());
    talker.transmit_aaf(*talker.slot_for(0), realtime::GptpClock0::from_ns(1'000'000), 6, src);
    auto const aaf = wire.pop_tx();
    auto const aaf_pdu =
        aaf ? avtp::aaf_parse_header(std::span<uint8_t const>{aaf->frame}.subspan(VLAN_HEADER_LENGTH)) : std::nullopt;
    EXPECT_TRUE(aaf_pdu.has_value() && aaf_pdu->mr());
    talker.transmit_am824(*talker.slot_for(1), realtime::GptpClock0::from_ns(1'000'000), 6, src);
    auto const am824 = wire.pop_tx();
    auto const am824_pdu =
        am824 ? avtp::am824_parse_header(std::span<uint8_t const>{am824->frame}.subspan(VLAN_HEADER_LENGTH)) : std::nullopt;
    EXPECT_TRUE(am824_pdu.has_value() && am824_pdu->stream_header.mr());
}

// An AM824 stream toggles on request as AAF does; a restart pending across a change of the stream's kind reaches the
// new kind's first PDU, and the bit stays as it was across the change.
TEST(talker_mr, an_am824_stream_toggles_mr_across_a_kind_change)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    constexpr uint64_t AAF_48K_INT32_2CH = 0x0205022000806000ULL;
    EXPECT_TRUE(talker.open_stream(spec_of(0, 0x00a0020240000200ULL), kStreamId, kDest).has_value());  // AM824
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = talker.slot_for(0);
    auto const am824_mr = [&wire] {
        auto const sent = wire.pop_tx();
        auto const pdu =
            sent ? avtp::am824_parse_header(std::span<uint8_t const>{sent->frame}.subspan(VLAN_HEADER_LENGTH)) : std::nullopt;
        return pdu.has_value() && pdu->stream_header.mr();
    };
    EXPECT_TRUE(talker.transmit_am824_raw(*slot, 0, 1'000'000, 6, am824_render(2)));
    EXPECT_FALSE(am824_mr());
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
    EXPECT_TRUE(talker.transmit_am824_raw(*slot, 6, 1'125'000, 6, am824_render(2)));
    EXPECT_TRUE(am824_mr());
    for (uint64_t k = 2; k < 1 + avb_entity::TalkerStreams::MR_HOLD_PDUS; ++k) {  // the toggle's hold
        EXPECT_TRUE(talker.transmit_am824_raw(*slot, 6 * k, 1'000'000 + (125'000 * k), 6, am824_render(2)));
        EXPECT_TRUE(am824_mr());
    }
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
    EXPECT_TRUE(talker.reformat_stream(spec_of(0, AAF_48K_INT32_2CH)).has_value());
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    EXPECT_TRUE(talker.transmit_aaf_raw(*slot, 54, 2'125'000, 6, render));
    auto const sent = wire.pop_tx();
    auto const pdu =
        sent ? avtp::aaf_parse_header(std::span<uint8_t const>{sent->frame}.subspan(VLAN_HEADER_LENGTH)) : std::nullopt;
    EXPECT_TRUE(pdu.has_value() && !pdu->mr());
    EXPECT_EQ(talker.tx_counters(0)->mr_toggles.load(), uint32_t{2});
}

// A stream reopened after a stop starts with mr clear, and that first PDU counts no MEDIA_RESET however the
// stream left it (Milan v1.3 Table 5.4: a toggle the talker made, not a reopened slot).
TEST(talker_mr, a_reopened_stream_counts_no_media_reset)
{
    avb_entity::StreamPort port;
    auto& wire = open_test_port(port);
    ptpclient::MediaClockGenerator const media_clock{};
    std::atomic<int64_t> const last_gptp_ns{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000, .vlan_id = 2, .stream_pcp = 3},
        media_clock,
        last_gptp_ns,
        std::pmr::get_default_resource()};
    constexpr uint64_t AAF = 0x0205022000806000ULL;
    avb_entity::StreamRawRenderFn const render = [](std::span<uint8_t>, uint32_t, uint64_t, uint64_t) { return true; };
    EXPECT_TRUE(talker.open_stream(spec_of(0, AAF), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 1'000'000, 6, render));
    EXPECT_TRUE(talker.toggle_media_clock_restart(0).has_value());
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 6, 1'125'000, 6, render));
    EXPECT_EQ(talker.tx_counters(0)->mr_toggles.load(), uint32_t{1});
    talker.close_tx();
    EXPECT_TRUE(talker.open_stream(spec_of(0, AAF), kStreamId, kDest).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    EXPECT_TRUE(talker.transmit_aaf_raw(*talker.slot_for(0), 0, 2'000'000, 6, render));
    EXPECT_EQ(talker.tx_counters(0)->mr_toggles.load(), uint32_t{1});
    EXPECT_EQ(wire.tx_pending(), size_t{3});
}

namespace {

/// The AVTPDUs @p port's test port was given to send, each without its Ethernet header and VLAN tag.
auto sent_avtpdus(statusbar::avb_entity::StreamPort& port) -> std::vector<std::vector<uint8_t>>
{
    constexpr size_t AVTPDU_AT = 18;  // after the addresses, the VLAN tag and the ethertype
    std::vector<std::vector<uint8_t>> avtpdus;
    while (auto const tx = port.test_port()->pop_tx()) {
        avtpdus.emplace_back(tx->frame.data() + AVTPDU_AT, tx->frame.data() + tx->frame.size());
    }
    return avtpdus;
}

}  // namespace

// A frame made while the talker drops late frames (a device that reached the packet's due time too
// late) is made in full and not sent: not on the port, not counted as sent, counted as dropped late, and
// its sequence number is spent, so the frame after it shows the listener the gap. Synthetic time: the
// frames are made at a presentation time the test names, no clock is read.
TEST(talker_streams, a_frame_dropped_late_is_made_but_neither_sent_nor_counted_as_sent)
{
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    statusbar::avb_entity::StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf_on(talker, 0, 0);
    std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
    auto const send = [&](bool const late) {
        talker.drop_late(late);
        talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio);
        talker.drop_late(false);
        return sent_avtpdus(port);
    };
    auto const first = send(false);
    auto const dropped = send(true);
    auto const after = send(false);
    EXPECT_EQ(first.size(), size_t{1});
    EXPECT_TRUE(dropped.empty());
    EXPECT_EQ(after.size(), size_t{1});
    EXPECT_EQ(talker.late_drops(), uint64_t{1});
    auto const* const counts = talker.tx_counters(0);
    EXPECT_EQ(counts != nullptr ? counts->pdus.load() : 0U, 2U);
    bool const both = (!first.empty()) && (!after.empty());
    EXPECT_EQ(both ? static_cast<uint8_t>(after.front()[2] - first.front()[2]) : uint8_t{0}, uint8_t{2});  // sequence_num
}

// The held slots take what the configuration says a held AVTPDU of each interface needs (the model's,
// from the kit): in turn, more times over than there are slots, each frame leaves whole and in its order.
// A frame longer than the room is not held: it goes at once and is counted.
TEST(talker_streams, held_frames_take_slots_of_the_room_the_configuration_gives)
{
    using RawTimePoint = avb_entity::TalkerStreams::RawTimePoint;
    using statusbar::avb_entity::StreamPort;
    constexpr size_t AVTPDU_AT = 18;  // after the addresses, the VLAN tag and the ethertype
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    auto const sent = [](StreamPort& port) {
        std::vector<std::vector<uint8_t>> avtpdus;
        while (auto const tx = port.test_port()->pop_tx()) {
            avtpdus.emplace_back(tx->frame.data() + AVTPDU_AT, tx->frame.data() + tx->frame.size());
        }
        return avtpdus;
    };
    // The AVTPDU this stream makes, sent unspread, is the room the configuration gives.
    size_t length = 0;
    {
        avb_entity::TalkerStreams probe{
            avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
        StreamPort port;
        EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
        EXPECT_TRUE(probe.open_tx(port).has_value());
        auto* const slot = open_aaf_on(probe, 0, 0);
        std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
        probe.transmit_aaf(*slot, probe.presentation_for(*slot, 0), slot->aaf_samples, audio);
        length = sent(port).front().size();
    }
    for (size_t const room : {length, length - 1}) {
        avb_entity::TalkerStreams talker{
            avb_entity::TalkerStreamsConfig{
                .sample_rate = 48'000,
                .held_frame_octets = std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES>{static_cast<uint16_t>(room)}},
            mc,
            gptp_now,
            std::pmr::get_default_resource()};
        StreamPort port;
        EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
        EXPECT_TRUE(talker.open_tx(port).has_value());
        auto* const slot = open_aaf_on(talker, 0, 0);
        std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
        talker.set_tx_spreading(125'000);
        std::vector<std::vector<uint8_t>> avtpdus;
        for (int wake = 0; wake < 3; ++wake) {  // 48 frames through 17 slots
            talker.tell_wake_time(RawTimePoint{std::chrono::seconds{9 + wake}});
            for (int k = 0; k < 16; ++k) {
                talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio);
            }
            (void)talker.kick_tx();
            std::ranges::move(sent(port), std::back_inserter(avtpdus));
        }
        EXPECT_EQ(avtpdus.size(), size_t{48});
        EXPECT_EQ(talker.held_overflows(), room < length ? uint64_t{48} : uint64_t{0});
        for (size_t k = 0; k < avtpdus.size(); ++k) {
            EXPECT_EQ(avtpdus[k].size(), length);
            EXPECT_EQ(avtpdus[k][2], static_cast<uint8_t>(avtpdus[0][2] + k));  // sequence_num, each in its turn
        }
    }
}

// The real-time path counts what its port refuses, by the call refused, and does nothing else about
// it: a frame the port will not take, then a frame, a flush and the end of a cycle on a port closed
// under the talker. A port that takes everything counts nothing.
TEST(talker_streams, what_the_port_refuses_is_counted_by_the_call_refused)
{
    using statusbar::avb_entity::PortRefusals;
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf_on(talker, 0, 0);
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
    auto const send = [&] { talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio); };

    send();
    EXPECT_TRUE(talker.flush_tx().has_value());
    EXPECT_TRUE(talker.kick_tx().has_value());
    EXPECT_EQ(port.test_port()->tx_pending(), size_t{1});
    EXPECT_TRUE(talker.port_refusals() == PortRefusals{});

    port.test_port()->refuse_commits(true);
    send();
    send();
    EXPECT_EQ(port.test_port()->tx_pending(), size_t{1});  // neither left
    EXPECT_TRUE(talker.port_refusals() == PortRefusals{.tx_commit = 2});

    port.close();  // the port taken away under the talker: every call on it is refused from here
    send();
    EXPECT_TRUE(talker.port_refusals() == (PortRefusals{.tx_start = 1, .tx_commit = 2}));
    EXPECT_FALSE(talker.flush_tx().has_value());
    EXPECT_TRUE(talker.port_refusals() == (PortRefusals{.tx_start = 1, .tx_commit = 2, .tx_flush = 1, .tx_end_cycle = 1}));
    EXPECT_FALSE(talker.kick_tx().has_value());
    EXPECT_TRUE(talker.port_refusals() == (PortRefusals{.tx_start = 1, .tx_commit = 2, .tx_flush = 2, .tx_end_cycle = 1}));
}

// A frame the port would not take is counted by its cause as well where the port names one: a send
// that would block (a raw socket's send buffer full), or no buffer space below it. Any other
// refusal is in the count of all of them alone.
TEST(talker_streams, a_refused_commit_is_counted_by_its_cause_where_the_port_names_one)
{
    using statusbar::avb_entity::PortRefusals;
    using statusbar::avb_entity::StreamPort;
    using statusbar::net::NetError;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    auto* const slot = open_aaf_on(talker, 0, 0);
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    std::vector<float> const audio(size_t{slot->aaf_samples} * 8U);
    auto const send = [&] { talker.transmit_aaf(*slot, talker.presentation_for(*slot, 0), slot->aaf_samples, audio); };

    port.test_port()->refuse_commits_with(NetError::would_block);
    send();
    send();
    EXPECT_TRUE(talker.port_refusals() == (PortRefusals{.tx_commit = 2, .tx_commit_would_block = 2}));

    port.test_port()->refuse_commits_with(NetError::no_buffer_space);
    send();
    EXPECT_TRUE(
        talker.port_refusals() == (PortRefusals{.tx_commit = 3, .tx_commit_would_block = 2, .tx_commit_no_buffer_space = 1}));

    port.test_port()->refuse_commits(true);  // send_failed: no cause named
    send();
    EXPECT_TRUE(
        talker.port_refusals() == (PortRefusals{.tx_commit = 4, .tx_commit_would_block = 2, .tx_commit_no_buffer_space = 1}));

    port.test_port()->refuse_commits(false);
    send();
    EXPECT_EQ(port.test_port()->tx_pending(), size_t{1});
    EXPECT_TRUE(
        talker.port_refusals() == (PortRefusals{.tx_commit = 4, .tx_commit_would_block = 2, .tx_commit_no_buffer_space = 1}));
}

// The status line of the refusals keeps the counts it always had in their order and ends with the
// causes of the refused commits.
TEST(talker_streams, the_refusals_line_ends_with_the_causes_of_the_refused_commits)
{
    using statusbar::avb_entity::PortRefusals;
    statusbar::logging::LogChannel<4> channel{statusbar::logging::lit("test")};
    avb_entity::log_port_refusals(
        channel.logger(),
        avb_entity::PORT_REFUSALS_IN_TELEMETRY,
        PortRefusals{
            .tx_start = 1,
            .tx_commit = 9,
            .tx_flush = 3,
            .tx_end_cycle = 4,
            .rx_end_cycle = 5,
            .tx_commit_would_block = 6,
            .tx_commit_no_buffer_space = 2});
    auto const entry = channel.drain_one();
    EXPECT_TRUE(entry.has_value());
    if (statusbar::logging::compiled_in && entry.has_value()) {
        EXPECT_EQ(
            entry->message(),
            std::string{"[stream-port] refused: tx_start=1 tx_commit=9 tx_flush=3 tx_end_cycle=4 rx_end_cycle=5 "
                        "tx_commit_would_block=6 tx_commit_no_buffer_space=2"});
    }
}

// A talker whose transmit is kicked by another thread leaves the flush to that thread: its own
// flush_tx() ends the cycle and flushes nothing, so only the end of the cycle can be refused there.
TEST(talker_streams, a_kicked_talkers_own_flush_counts_the_end_of_the_cycle_alone)
{
    using statusbar::avb_entity::PortRefusals;
    using statusbar::avb_entity::StreamPort;
    ptpclient::MediaClockGenerator const mc{};
    std::atomic<int64_t> const gptp_now{0};
    avb_entity::TalkerStreams talker{
        avb_entity::TalkerStreamsConfig{.sample_rate = 48'000}, mc, gptp_now, std::pmr::get_default_resource()};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = statusbar::ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(talker.open_tx(port).has_value());
    EXPECT_TRUE(talker.set_external_kick(true));
    port.close();
    EXPECT_FALSE(talker.flush_tx().has_value());
    EXPECT_TRUE(talker.port_refusals() == PortRefusals{.tx_end_cycle = 1});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_talker_streams_test)
