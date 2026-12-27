// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Pure (socket-free) tests for the tunnel's media-thread gates.
//
// punch_service_should_run (UdptunTransport): the substantive keepalive /
// egress self-heal it enables live inside service() (which needs a socket),
// but the GATE that decides whether the media thread runs the service at all
// is a pure predicate -- pinned here so a future edit can't silently drop the
// DIRECT-SHARED arm and re-strand a no-STUN tunnel (its NAT pinhole would
// close when idle).
//
// should_emit_silence (EntityUdptunBridge facade): the silence source must
// stay OFF until the ingest is armed AND configured, and must mirror the
// keepalive's streaming predicate so real audio always wins.

#include "statusbar/avb_entity/avb_entity_udptun_bridge.hpp"

#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_ingest.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/test/test.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <optional>
#include <vector>

using namespace statusbar;
using avb_entity::EntityUdptunBridge;
using avb_entity::UdptunTransport;

TEST(udptun_bridge, punch_service_gate_covers_direct_shared)
{
    // STUN worker path: punch_run drives it.
    EXPECT_TRUE(UdptunTransport::punch_service_should_run(/*punch_run=*/true, /*direct_shared_mode=*/false));
    // DIRECT-SHARED path: no worker (punch_run stays false) but the service must
    // still run for the NAT keepalive + egress anchor-reset self-heal. This is the
    // regression -- the old gate was punch_run only, so this returned "don't run".
    EXPECT_TRUE(UdptunTransport::punch_service_should_run(/*punch_run=*/false, /*direct_shared_mode=*/true));
    // Both flags set.
    EXPECT_TRUE(UdptunTransport::punch_service_should_run(/*punch_run=*/true, /*direct_shared_mode=*/true));
    // Neither: an entity with no tunnel socket -- nothing to service.
    EXPECT_FALSE(UdptunTransport::punch_service_should_run(/*punch_run=*/false, /*direct_shared_mode=*/false));
}

namespace {

/// An instant for a gate that is asked before anything was told: which one does not matter.
constexpr auto ANY_INSTANT = realtime::MonotonicRawClock::from_ns(1'000'000'000);

/// Owns the references the bridge binds, so a bridge can be built in a test.
struct BridgeFixture
{
    avb_entity::AvbEntityAudioIOConfig config{};
    std::pmr::vector<float> audio_buffer{};
    size_t channels{8};
    std::atomic<int64_t> last_gptp_ns{0};

    auto make() -> EntityUdptunBridge { return EntityUdptunBridge{config, audio_buffer, channels, last_gptp_ns}; }
    /// One that is told each wake's gPTP time and given no count of it.
    auto make_told() -> EntityUdptunBridge { return EntityUdptunBridge{config, audio_buffer, channels}; }
};

}  // namespace

TEST(udptun_bridge, silence_gate_requires_armed_and_configured_ingest)
{
    BridgeFixture fx{};
    fx.config.udptun_silence_source = true;
    auto bridge = fx.make();

    // Ingest not armed (no build_state): never emit silence, configured or not.
    EXPECT_FALSE(bridge.should_emit_silence(ANY_INSTANT));

    bridge.ingest().build_state();
    // Armed + configured + no real audio ever ingested -> the filler runs.
    EXPECT_TRUE(bridge.should_emit_silence(ANY_INSTANT));
}

// 129 frames of 8 channels of int32 is 4128 octets, more than the ingest's 4096: no ingest is built.
TEST(udptun_bridge, an_ingest_whose_packet_does_not_fit_is_not_built)
{
    BridgeFixture fx{};
    fx.config.udptun_silence_source = true;
    fx.config.udptun_frames_per_packet = 129;
    auto bridge = fx.make();
    bridge.ingest().build_state();
    EXPECT_FALSE(bridge.ingest().enabled());
    EXPECT_FALSE(bridge.should_emit_silence(ANY_INSTANT));

    BridgeFixture most{};
    most.config.udptun_frames_per_packet = 128;
    auto fits = most.make();
    fits.ingest().build_state();
    EXPECT_TRUE(fits.ingest().enabled());
}

// A redundant copy held back by a time below zero: no ring is sized and no ingest is built.
TEST(udptun_bridge, an_ingest_whose_redundant_shift_is_out_of_range_is_not_built)
{
    for (int64_t const shift_ms : {int64_t{-5}, int64_t{-1}, avb_entity::UDPTUN_MAX_TEMPORAL_SHIFT_MS + 1}) {
        BridgeFixture fx{};
        fx.config.udptun_redundant = true;
        fx.config.udptun_temporal_shift_ms = shift_ms;
        auto bridge = fx.make();
        bridge.ingest().build_state();
        EXPECT_FALSE(bridge.ingest().enabled());
    }
    BridgeFixture fx{};
    fx.config.udptun_redundant = true;
    auto bridge = fx.make();
    bridge.ingest().build_state();
    EXPECT_TRUE(bridge.ingest().enabled());
}

TEST(udptun_bridge, silence_gate_off_when_not_configured)
{
    BridgeFixture fx{};
    fx.config.udptun_silence_source = false;  // listener-sourced node: keepalive covers idle
    auto bridge = fx.make();
    bridge.ingest().build_state();
    EXPECT_FALSE(bridge.should_emit_silence(ANY_INSTANT));
}

TEST(udptun_bridge, a_bridge_is_made_with_no_count_of_the_wake_and_told_it)
{
    BridgeFixture fx{};
    fx.config.udptun_silence_source = true;
    auto bridge = fx.make_told();
    EXPECT_FALSE(bridge.last_gptp_wake().has_value());
    bridge.tell_gptp_wake(avb_entity::MediaGptpClock::from_ns(40'000'125'000));
    EXPECT_TRUE(bridge.last_gptp_wake() == avb_entity::MediaGptpClock::from_ns(40'000'125'000));
    EXPECT_FALSE(bridge.should_emit_silence(ANY_INSTANT));
    bridge.ingest().build_state();
    EXPECT_TRUE(bridge.should_emit_silence(ANY_INSTANT));
}

//
// The tunnel is told the time: tell_tunnel_time() in each wake is the only clock
// the audio taken in between wakes and the silence gate know. It tells two: the
// wake's instant, which elapsed time is measured from, and the system clock on the
// TAI timeline, which anchors audio.
//

namespace {

using Tai = realtime::TaiClock;
using Raw = realtime::MonotonicRawClock;
using realtime::Nanoseconds;

constexpr Tai::time_point SESSION = Tai::from_ns(1'780'000'000'000'000'000LL);
/// The instant of the wake at SESSION: the machine has been up for a day.
constexpr Raw::time_point UP = Raw::from_ns(86'400'000'000'000LL);
constexpr Nanoseconds MS{1'000'000};
/// Twelve frames at 96 kHz, less than one tunnel packet, so nothing is sent.
constexpr size_t FRAMES = 12;
constexpr Nanoseconds FRAMES_LAST{125'000};

/// A tunnel source node that has its state built and no socket.
struct SourceNode
{
    BridgeFixture fx{};
    EntityUdptunBridge bridge;

    SourceNode()
        : bridge{configured(fx).make_told()}
    {
        bridge.ingest().build_state();
    }
    static auto configured(BridgeFixture& fx) -> BridgeFixture&
    {
        fx.config.udptun_silence_source = true;
        fx.config.udptun_source_stream = 1;
        return fx;
    }
    /// The reactor offers one packet of the source stream.
    void hear_audio()
    {
        std::vector<uint8_t> const payload(FRAMES * fx.channels * 4, 0x11);
        bridge.on_listener_audio(1, avb_entity::StreamAudioFormat::aaf_int32, payload);
    }
    /// The instant of the wake that a steady system clock would read @p steady at.
    [[nodiscard]] static auto instant(Tai::time_point const steady) -> Raw::time_point { return UP + (steady - SESSION); }
    /// Tell the wake that a steady system clock would read @p steady at. The system clock the
    /// tunnel is told has been stepped by system_step.
    void tell(Tai::time_point const steady)
    {
        bridge.tell_tunnel_time(instant(steady), avb_entity::TunnelTai::vouched(steady + system_step));
    }
    /// Tell the same wake with a time the reference does not vouch for.
    void tell_doubted(Tai::time_point const steady)
    {
        bridge.tell_tunnel_time(instant(steady), avb_entity::TunnelTai::doubted(steady + system_step));
    }
    /// Tell the same wake with the time the tunnel holds.
    void tell_held(Tai::time_point const steady)
    {
        bridge.tell_tunnel_time(instant(steady), avb_entity::TunnelTai::held_at(steady + system_step));
    }
    /// One sweep slot at @p slot. Its wake tells the time the stamps have reached, so the steering
    /// finds nothing to do and the stamps show the sweep's count of frames alone.
    void sweep_at(Tai::time_point const slot)
    {
        if (auto const reached = bridge.ingest().running()) {
            bridge.tell_tunnel_time(instant(slot), avb_entity::TunnelTai::vouched(*reached));
        }
        bridge.source_tick(slot, FRAMES, /*emit_silence=*/false);
    }
    /// Tell the same wake with no time.
    void tell_no_time(Tai::time_point const steady) { bridge.tell_tunnel_time(instant(steady), avb_entity::TunnelTai{}); }
    /// One wake: tell the time, ask the gate.
    auto wake(Tai::time_point const steady) -> bool
    {
        tell(steady);
        return bridge.should_emit_silence(instant(steady));
    }

    /// How far the system clock has been stepped from steady time.
    Nanoseconds system_step{0};
};

}  // namespace

// Audio is stamped as seen, and anchored, at the time the last wake told.
TEST(udptun_told_time, audio_is_stamped_and_anchored_at_the_wake_last_told)
{
    SourceNode node{};
    node.tell(SESSION);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.last_tunnel_time() == SESSION);
    EXPECT_TRUE(node.bridge.last_tunnel_instant() == UP);
    EXPECT_TRUE(node.bridge.telemetry().last_real_ingest() == SESSION);
    EXPECT_TRUE(node.bridge.telemetry().last_real_ingest_instant() == UP);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + FRAMES_LAST));
}

// Before the first wake there is no time: audio is not stamped and not anchored.
TEST(udptun_told_time, audio_before_the_first_wake_is_neither_stamped_nor_anchored)
{
    SourceNode node{};
    node.hear_audio();
    EXPECT_FALSE(node.bridge.last_tunnel_time().has_value());
    EXPECT_FALSE(node.bridge.last_tunnel_instant().has_value());
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest().has_value());
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest_instant().has_value());
    EXPECT_FALSE(node.bridge.ingest().running().has_value());
    // The first packet after a wake is.
    node.tell(SESSION);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + FRAMES_LAST));
}

// A time the reference vouches for steers the stamps: a 64th of how far it is ahead of them
// with each batch of audio, and how far is published.
TEST(udptun_told_time, a_vouched_time_steers_the_stamps_toward_it)
{
    SourceNode node{};
    node.tell(SESSION);
    node.hear_audio();
    EXPECT_FALSE(node.bridge.ingest().stamps_uncertain());
    node.tell(SESSION + FRAMES_LAST + Nanoseconds{64'000});
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (2 * FRAMES_LAST) + Nanoseconds{1'000}));
    EXPECT_EQ(node.bridge.telemetry().ingest_away_ns().load(), int64_t{64'000});
    EXPECT_EQ(node.bridge.telemetry().ingest_far_steers().load(), uint64_t{0});
}

// A time that moved by more than a source's drift explains is steered toward at the most the
// ingest allows, 50 us a batch, and counted. One millisecond is not yet far, and more is.
TEST(udptun_told_time, a_time_that_moved_far_is_steered_toward_at_the_clamp_and_counted)
{
    SourceNode node{};
    node.tell(SESSION);
    node.hear_audio();
    node.tell(SESSION + FRAMES_LAST + (1 * MS));
    node.hear_audio();
    EXPECT_EQ(node.bridge.telemetry().ingest_far_steers().load(), uint64_t{0});
    auto const before = *node.bridge.ingest().running();
    node.tell(before + (5 * MS));
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (before + Nanoseconds{50'000} + FRAMES_LAST));
    EXPECT_EQ(node.bridge.telemetry().ingest_far_steers().load(), uint64_t{1});
    // Behind is far as well as ahead.
    node.tell(before - (5 * MS));
    node.hear_audio();
    EXPECT_EQ(node.bridge.telemetry().ingest_far_steers().load(), uint64_t{2});
}

// A time that is not vouched for, the held one or the reference's own, anchors and steers as a
// vouched one does: the stamps keep to the clock the tunnel has. What differs is that the packets
// say uncertain.
TEST(udptun_told_time, a_time_that_is_not_vouched_for_anchors_and_steers_and_says_uncertain)
{
    SourceNode node{};
    node.tell_doubted(SESSION);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + FRAMES_LAST));
    EXPECT_TRUE(node.bridge.ingest().stamps_uncertain());
    node.tell_held(SESSION + FRAMES_LAST + Nanoseconds{64'000});
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (2 * FRAMES_LAST) + Nanoseconds{1'000}));
    EXPECT_TRUE(node.bridge.ingest().stamps_uncertain());
    EXPECT_EQ(node.bridge.telemetry().ingest_away_ns().load(), int64_t{64'000});
    node.tell_doubted(SESSION + (2 * FRAMES_LAST) + Nanoseconds{1'000} + Nanoseconds{6'400});
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (3 * FRAMES_LAST) + Nanoseconds{1'100}));
    // Vouched for again, the packets no longer say uncertain.
    node.tell(SESSION + (3 * FRAMES_LAST) + Nanoseconds{1'100});
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (4 * FRAMES_LAST) + Nanoseconds{1'100}));
    EXPECT_FALSE(node.bridge.ingest().stamps_uncertain());
}

// A wake with no time stops nothing that is running: audio that has a timeline is taken in and
// stamped by the count of frames, unsteered, and its packets say uncertain.
TEST(udptun_told_time, a_wake_with_no_time_leaves_running_audio_to_its_count)
{
    SourceNode node{};
    node.tell(SESSION);
    node.hear_audio();
    node.tell_no_time(SESSION + (7 * MS));
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (2 * FRAMES_LAST)));
    EXPECT_TRUE(node.bridge.ingest().stamps_uncertain());
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (3 * FRAMES_LAST)));
}

// Audio that goes on through wakes with no time is still the source streaming: it is noted at
// each such wake's instant, so the silence filler stays stood down and adds no frames to it.
// The TAI of the last audio that had one stays as it was.
TEST(udptun_told_time, audio_through_wakes_with_no_time_keeps_the_silence_filler_stood_down)
{
    SourceNode node{};
    node.tell(SESSION);
    node.hear_audio();
    for (int64_t wake = 1; wake <= 300; ++wake) {
        auto const at = SESSION + (wake * MS);
        node.tell_no_time(at);
        node.hear_audio();
        EXPECT_FALSE(node.bridge.should_emit_silence(SourceNode::instant(at)));
    }
    EXPECT_TRUE(node.bridge.telemetry().last_real_ingest_instant() == SourceNode::instant(SESSION + (300 * MS)));
    EXPECT_TRUE(node.bridge.telemetry().last_real_ingest() == SESSION);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (301 * FRAMES_LAST)));
}

// Audio that has no timeline yet, in wakes with no time, is not sent and is not noted as the
// source streaming: the silence gate and the keepalive go on as with no source.
TEST(udptun_told_time, audio_that_waits_for_a_time_is_not_noted_as_streaming)
{
    SourceNode node{};
    node.tell_no_time(SESSION);
    node.hear_audio();
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest_instant().has_value());
    EXPECT_TRUE(node.bridge.should_emit_silence(SourceNode::instant(SESSION)));
}

// The gate is shut while audio comes, and opens one window after the last of it.
TEST(udptun_told_time, the_silence_gate_opens_a_window_after_the_last_audio)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));  // nothing heard yet
    node.hear_audio();
    for (int64_t ms = 1; ms < 100; ++ms) {
        EXPECT_FALSE(node.wake(SESSION + (ms * MS)));
    }
    EXPECT_TRUE(node.wake(SESSION + (100 * MS)));
}

// The media thread is held up for half a second while the source streams on. What
// the reactor took in carries the time from before. No wake after it may add
// silence to that audio, however close together the wakes come.
TEST(udptun_told_time, a_hold_up_does_not_open_the_gate_on_a_streaming_source)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));
    node.hear_audio();
    auto const after = SESSION + (500 * MS);
    EXPECT_FALSE(node.wake(after));
    EXPECT_FALSE(node.wake(after + Nanoseconds{10'000}));  // the timer catches up, nothing heard between
    EXPECT_FALSE(node.wake(after + Nanoseconds{20'000}));
    node.hear_audio();
    EXPECT_FALSE(node.wake(after + (100 * MS)));  // shut on the new stamp now
}

// If the source stopped during the hold-up, the gate opens a window after it.
TEST(udptun_told_time, a_source_that_stopped_in_a_hold_up_is_filled_a_window_later)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));
    node.hear_audio();
    auto const after = SESSION + (500 * MS);
    EXPECT_FALSE(node.wake(after));
    EXPECT_FALSE(node.wake(after + (99 * MS)));
    EXPECT_TRUE(node.wake(after + (100 * MS)));
}

// A source that was idle before the hold-up is filled at once after it.
TEST(udptun_told_time, an_idle_source_is_filled_at_once_after_a_hold_up)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));
    EXPECT_TRUE(node.wake(SESSION + (500 * MS)));
}

// An instant from before the hold-up's end does not keep the gate shut.
TEST(udptun_told_time, an_instant_before_a_hold_ups_end_does_not_hold_the_gate)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));
    node.hear_audio();
    EXPECT_FALSE(node.wake(SESSION + (500 * MS)));
    EXPECT_TRUE(node.wake(SESSION + (300 * MS)));
}

namespace {

/// What the gate said at each millisecond of one run: a source streams for 300 ms from SESSION
/// and then stops, and the run goes on to 600 ms. The system clock is stepped by @p step
/// 150 ms into the run, while the source streams, and stepped back by as much at 350 ms,
/// inside the window after the source's last audio.
auto gate_over_a_run(Nanoseconds const step) -> std::vector<bool>
{
    SourceNode node{};
    std::vector<bool> said{};
    for (int64_t ms = 0; ms < 600; ++ms) {
        node.system_step = ((ms >= 150) && (ms < 350)) ? step : Nanoseconds{0};
        said.push_back(node.wake(SESSION + (ms * MS)));
        if (ms < 300) {
            node.hear_audio();
        }
    }
    return said;
}

}  // namespace

// The gate measures from the wakes' instants: a system clock stepped ten seconds either
// way, and back, changes nothing it says.
TEST(udptun_told_time, the_gate_does_not_follow_a_step_of_the_system_clock)
{
    auto const steady = gate_over_a_run(Nanoseconds{0});
    // Open before any audio, shut while it streams and for one window after, then open.
    EXPECT_TRUE(steady.at(0));
    for (size_t ms = 1; ms < 399; ++ms) {
        EXPECT_FALSE(steady.at(ms));
    }
    for (size_t ms = 399; ms < 600; ++ms) {
        EXPECT_TRUE(steady.at(ms));
    }
    EXPECT_TRUE(gate_over_a_run(Nanoseconds{-10'000'000'000}) == steady);
    EXPECT_TRUE(gate_over_a_run(Nanoseconds{10'000'000'000}) == steady);
}

// A step of the system clock between two wakes is not a hold-up of the media thread.
TEST(udptun_told_time, a_step_of_the_system_clock_is_not_a_hold_up)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));  // idle: the gate is open
    node.system_step = Nanoseconds{10'000'000'000};
    EXPECT_TRUE(node.wake(SESSION + MS));  // and stays open: no hold-up shut it
    node.hear_audio();
    node.system_step = Nanoseconds{-10'000'000'000};
    EXPECT_FALSE(node.wake(SESSION + (2 * MS)));
    // The audio was stamped at the wake 1 ms in: the gate opens one window after that.
    EXPECT_FALSE(node.wake(SESSION + (100 * MS)));
    EXPECT_TRUE(node.wake(SESSION + (101 * MS)));
}

// The silence the tunnel makes for itself is not audio from the source: it leaves no stamp,
// so the gate stays open.
TEST(udptun_told_time, the_silence_filler_does_not_shut_the_gate)
{
    SourceNode node{};
    EXPECT_TRUE(node.wake(SESSION));
    node.bridge.source_tick(std::nullopt, FRAMES, /*emit_silence=*/true);
    EXPECT_TRUE(node.bridge.ingest().running().has_value());  // the silence was taken in
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest().has_value());
    EXPECT_TRUE(node.wake(SESSION + MS));
}

// A wake needs the time only when the tunnel has something to do.
TEST(udptun_told_time, a_tunnel_that_is_off_wants_no_time)
{
    BridgeFixture fx{};
    auto bridge = fx.make_told();
    EXPECT_FALSE(bridge.wants_tunnel_time());
    bridge.ingest().build_state();
    EXPECT_TRUE(bridge.wants_tunnel_time());
}

// The sweep paces by the slots' times: the first anchors it, and each after it brings
// the frames elapsed since. One out of reach brings none. Each slot's wake tells the time
// the stamps have reached, here and in the sweep tests after this one, so the stamps show
// the count of frames alone, with no steering on top.
TEST(udptun_told_time, the_sweep_is_paced_by_the_slots_times)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell(SESSION);
    node.sweep_at(SESSION);
    EXPECT_FALSE(node.bridge.ingest().running().has_value());  // no time has passed at the anchor
    node.sweep_at(SESSION + FRAMES_LAST);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + FRAMES_LAST));
    node.bridge.source_tick(Tai::from_ns(std::numeric_limits<int64_t>::min()), FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + FRAMES_LAST));
    // Nor did that slot count frames as sent: the next one brings its own.
    node.sweep_at(SESSION + (2 * FRAMES_LAST));
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (2 * FRAMES_LAST)));
}

// A slot with no time brings no sweep: there is nothing to pace by. The slot goes to the silence
// filler when its gate is open, and the next slot with a time brings the sweep's frames for all
// the time since, so the sweep's count keeps to the clock.
TEST(udptun_told_time, a_slot_with_no_time_brings_no_sweep_and_the_next_with_one_makes_it_up)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell(SESSION);
    node.sweep_at(SESSION);
    node.sweep_at(SESSION + FRAMES_LAST);
    node.bridge.source_tick(std::nullopt, FRAMES, /*emit_silence=*/false);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + FRAMES_LAST));
    node.sweep_at(SESSION + (3 * FRAMES_LAST));
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (3 * FRAMES_LAST)));
    // A slot of the sweep's is the sweep's alone, also with the gate open.
    node.bridge.tell_tunnel_time(
        SourceNode::instant(SESSION + (3 * FRAMES_LAST)), avb_entity::TunnelTai::vouched(SESSION + (3 * FRAMES_LAST)));
    node.bridge.source_tick(SESSION + (3 * FRAMES_LAST), FRAMES, /*emit_silence=*/true);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (3 * FRAMES_LAST)));
    // With the gate open a slot with no time is the silence filler's.
    node.bridge.tell_tunnel_time(
        SourceNode::instant(SESSION + (4 * FRAMES_LAST)), avb_entity::TunnelTai::vouched(SESSION + (3 * FRAMES_LAST)));
    node.bridge.source_tick(std::nullopt, FRAMES, /*emit_silence=*/true);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (4 * FRAMES_LAST)));
}

// A fresh tunnel socket starts the sweep over: its next slot anchors it and brings no frames,
// as a first slot does.
TEST(udptun_told_time, a_fresh_socket_starts_the_sweep_over)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell(SESSION);
    node.sweep_at(SESSION);
    node.sweep_at(SESSION + FRAMES_LAST);
    node.bridge.ingest().reanchor();
    auto const fresh = SESSION + (40 * MS);
    node.tell(fresh);
    node.sweep_at(fresh);
    EXPECT_FALSE(node.bridge.ingest().running().has_value());
    node.sweep_at(fresh + FRAMES_LAST);
    EXPECT_TRUE(node.bridge.ingest().running() == (fresh + FRAMES_LAST));
}

// A sweep that never had a time cannot start: the slot falls to the silence filler, which has
// nothing to anchor to either.
TEST(udptun_told_time, a_sweep_that_never_had_a_time_does_not_start)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell_no_time(SESSION);
    node.bridge.source_tick(std::nullopt, FRAMES, /*emit_silence=*/true);
    EXPECT_FALSE(node.bridge.ingest().running().has_value());
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest_instant().has_value());
}

// A slot that finds the sweep behind, as after wakes the media thread missed, sends up to four
// packets' worth, and the next ones the rest: every frame counted as sent is sent. It is the same
// whether the slots' times are the reference's or the held one.
TEST(udptun_told_time, a_sweep_that_fell_behind_catches_up_with_every_frame)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell(SESSION);
    node.sweep_at(SESSION);
    auto const behind = SESSION + (10 * FRAMES_LAST);
    node.sweep_at(behind);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (4 * FRAMES_LAST)));
    node.sweep_at(behind);
    EXPECT_TRUE(node.bridge.ingest().running() == (SESSION + (8 * FRAMES_LAST)));
    node.sweep_at(behind);
    EXPECT_TRUE(node.bridge.ingest().running() == behind);
    node.sweep_at(behind);
    EXPECT_TRUE(node.bridge.ingest().running() == behind);  // caught up: nothing is due
}

// The sweep needs the slots' times on a node that only sends. A node with no sweep and
// no egress has no use for them.
TEST(udptun_told_time, a_sweep_wants_slot_times_with_no_egress)
{
    SourceNode node{};
    EXPECT_FALSE(node.bridge.egress_active());
    EXPECT_FALSE(node.bridge.wants_slot_times());
    node.fx.config.sweep_enable = true;
    EXPECT_TRUE(node.bridge.wants_slot_times());

    BridgeFixture off{};
    off.config.sweep_enable = true;  // a sweep and no tunnel to send it into
    EXPECT_FALSE(off.make_told().wants_slot_times());
}

// The punch worker gets each wake's time, vouched for or not, and carries it forward: a rendezvous
// window is 15 s long, so a time a few milliseconds out still names the right one. A wake with no
// time leaves the worker the last pair told.
TEST(udptun_told_time, the_punch_worker_goes_by_the_last_time_told_vouched_for_or_not)
{
    SourceNode node{};
    EXPECT_FALSE(node.bridge.punch_worker_time_at(UP).has_value());
    node.tell(SESSION);
    EXPECT_TRUE(node.bridge.punch_worker_time_at(UP + (2 * MS)) == (SESSION + (2 * MS)));
    node.tell_doubted(SESSION + (5 * MS));
    EXPECT_TRUE(node.bridge.punch_worker_time_at(UP + (5 * MS)) == (SESSION + (5 * MS)));
    node.system_step = 3 * MS;
    node.tell_doubted(SESSION + (6 * MS));
    EXPECT_TRUE(node.bridge.punch_worker_time_at(UP + (6 * MS)) == (SESSION + (9 * MS)));
    node.tell_no_time(SESSION + (7 * MS));
    EXPECT_TRUE(node.bridge.punch_worker_time_at(UP + (8 * MS)) == (SESSION + (11 * MS)));
}

// A wake whose time reference has no time to give tells its instant and no TAI. The TAI told
// before is forgotten: audio is then neither stamped nor anchored by it, and the wake's
// instant still counts.
TEST(udptun_told_time, a_wake_with_no_time_forgets_the_time_told_before)
{
    SourceNode node{};
    node.tell(SESSION);
    auto const later = SESSION + Nanoseconds{1'000'000};
    node.tell_no_time(later);
    EXPECT_FALSE(node.bridge.last_tunnel_time().has_value());
    EXPECT_TRUE(node.bridge.last_tunnel_instant() == SourceNode::instant(later));
    node.hear_audio();
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest().has_value());
    EXPECT_FALSE(node.bridge.ingest().running().has_value());
    // The next wake with a time anchors the next packet.
    node.tell(later);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == (later + FRAMES_LAST));
}

//
// The egress self-heal, asked at the wakes' instants: it resets the playout anchor when
// decoded audio arrives and none is played, and gives up after three resets.
//

namespace {

/// An egress with its state built and no socket. Nothing is played: fill() is never called.
struct SilentEgress
{
    SilentEgress()
    {
        config.udptun_egress = true;
        path.build_state();
    }
    /// One more audio datagram was decoded, and the self-heal is asked at @p now.
    auto heal(Raw::time_point const now, bool const allow_escalate) -> bool
    {
        telemetry.rx_packets().add(1);
        return path.self_heal(now, allow_escalate);
    }

    avb_entity::AvbEntityAudioIOConfig config{};
    size_t channels{8};
    std::pmr::vector<float> audio_buffer{};
    avb_entity::UdptunTelemetry telemetry{};
    avb_entity::UdptunTransport transport{config, telemetry};
    avb_entity::UdptunEgressPath path{config, channels, audio_buffer, transport, telemetry};
};

constexpr Nanoseconds HEAL_STEP = avb_entity::UdptunEgressHeal::SILENT_LIMIT + Nanoseconds{1};

}  // namespace

TEST(udptun_egress_self_heal, audio_with_none_played_resets_twice_and_then_asks_for_a_fresh_tunnel)
{
    SilentEgress egress{};
    egress.path.on_fresh_tunnel(UP);
    EXPECT_FALSE(egress.heal(UP + MS, true));
    EXPECT_EQ(egress.telemetry.egress_reset_count().load(), uint64_t{0});
    EXPECT_FALSE(egress.heal(UP + HEAL_STEP, true));
    EXPECT_EQ(egress.telemetry.egress_reset_count().load(), uint64_t{1});
    EXPECT_FALSE(egress.heal(UP + (2 * HEAL_STEP), true));
    EXPECT_EQ(egress.telemetry.egress_reset_count().load(), uint64_t{2});
    EXPECT_TRUE(egress.heal(UP + (3 * HEAL_STEP), true));
    EXPECT_EQ(egress.telemetry.egress_reset_count().load(), uint64_t{2});  // asking is not a reset
}

TEST(udptun_egress_self_heal, a_socket_with_no_worker_resets_and_never_asks)
{
    SilentEgress egress{};
    egress.path.on_fresh_tunnel(UP);
    for (int64_t n = 1; n <= 6; ++n) {
        EXPECT_FALSE(egress.heal(UP + (n * HEAL_STEP), /*allow_escalate=*/false));
    }
    EXPECT_EQ(egress.telemetry.egress_reset_count().load(), uint64_t{6});
}

// An egress that is off heals nothing.
TEST(udptun_egress_self_heal, an_egress_that_is_off_does_nothing)
{
    SilentEgress egress{};
    avb_entity::UdptunEgressPath off{egress.config, egress.channels, egress.audio_buffer, egress.transport, egress.telemetry};
    egress.telemetry.rx_packets().add(1);
    EXPECT_FALSE(off.self_heal(UP + (100 * HEAL_STEP), true));
    EXPECT_EQ(egress.telemetry.egress_reset_count().load(), uint64_t{0});
}

// 49 frames of 8 channels of int32 is 1568 octets, more than an egress slot's 1536: no egress is built.
TEST(udptun_egress_self_heal, an_egress_whose_packet_does_not_fit_is_not_built)
{
    SilentEgress egress{};
    EXPECT_TRUE(egress.path.active());  // the default of 44 frames fits

    egress.config.udptun_frames_per_packet = 49;
    avb_entity::UdptunEgressPath wide{egress.config, egress.channels, egress.audio_buffer, egress.transport, egress.telemetry};
    wide.build_state();
    EXPECT_FALSE(wide.active());

    egress.config.udptun_frames_per_packet = 48;
    avb_entity::UdptunEgressPath most{egress.config, egress.channels, egress.audio_buffer, egress.transport, egress.telemetry};
    most.build_state();
    EXPECT_TRUE(most.active());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_bridge_test)
