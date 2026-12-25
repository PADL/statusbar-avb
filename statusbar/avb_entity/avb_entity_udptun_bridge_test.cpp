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
    avb_entity::MediaClockRateTracker rate_tracker{};
    itc::AtomicTripleBuffer<ptpclient::GpsTaiSnapshot> tai_snapshot{};
    std::pmr::vector<float> audio_buffer{};
    size_t channels{8};
    std::atomic<int64_t> last_gptp_ns{0};

    auto make() -> EntityUdptunBridge
    {
        return EntityUdptunBridge{config, rate_tracker, tai_snapshot, audio_buffer, channels, last_gptp_ns};
    }
    /// One that is told each wake's gPTP time and given no count of it.
    auto make_told() -> EntityUdptunBridge
    {
        return EntityUdptunBridge{config, rate_tracker, tai_snapshot, audio_buffer, channels};
    }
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
    void tell(Tai::time_point const steady) { bridge.tell_tunnel_time(instant(steady), steady + system_step); }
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
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + FRAMES_LAST);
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
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + FRAMES_LAST);
}

// Once the media thread has published a mapping with a pair, audio is anchored to
// the mapping at the gPTP time of the wake, not to the system clock's time.
TEST(udptun_told_time, a_mapping_with_a_pair_anchors_in_place_of_the_system_clock)
{
    SourceNode node{};
    auto const wake = avb_entity::MediaGptpClock::from_ns(40'000'000'000);
    auto const utc = realtime::UtcClock::from_ns(1'779'999'000'000'000'000LL);
    (void)node.fx.rate_tracker.add_sample(wake, utc);
    node.fx.tai_snapshot.publish(node.fx.rate_tracker.tai_snapshot());
    auto const mapped = node.fx.rate_tracker.tai(wake);
    EXPECT_TRUE(mapped.has_value());

    node.bridge.tell_gptp_wake(wake);
    node.tell(SESSION);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == mapped->time + FRAMES_LAST);
    // The stamp that the gate reads is the wake's instant.
    EXPECT_TRUE(node.bridge.telemetry().last_real_ingest_instant() == UP);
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
// the frames elapsed since. A slot with no time falls to the silence filler, and one
// out of reach brings none.
TEST(udptun_told_time, the_sweep_is_paced_by_the_slots_times)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell(SESSION);
    node.bridge.source_tick(SESSION, FRAMES, /*emit_silence=*/false);
    EXPECT_FALSE(node.bridge.ingest().running().has_value());  // no time has passed at the anchor
    node.bridge.source_tick(SESSION + FRAMES_LAST, FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + FRAMES_LAST);
    node.bridge.source_tick(Tai::from_ns(std::numeric_limits<int64_t>::min()), FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + FRAMES_LAST);
    // Nor did that slot count frames as sent: the next one brings its own.
    node.bridge.source_tick(SESSION + (2 * FRAMES_LAST), FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + (2 * FRAMES_LAST));
    node.bridge.source_tick(std::nullopt, FRAMES, /*emit_silence=*/true);
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + (3 * FRAMES_LAST));
}

// A slot that finds the sweep behind, as after a held-up media thread, sends up to four packets'
// worth, and the next ones the rest: every frame counted as sent is sent.
TEST(udptun_told_time, a_sweep_that_fell_behind_catches_up_with_every_frame)
{
    SourceNode node{};
    node.fx.config.sweep_enable = true;
    node.tell(SESSION);
    node.bridge.source_tick(SESSION, FRAMES, /*emit_silence=*/false);
    auto const behind = SESSION + (10 * FRAMES_LAST);
    node.bridge.source_tick(behind, FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + (4 * FRAMES_LAST));
    node.bridge.source_tick(behind, FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == SESSION + (8 * FRAMES_LAST));
    node.bridge.source_tick(behind, FRAMES, false);
    EXPECT_TRUE(node.bridge.ingest().running() == behind);
    node.bridge.source_tick(behind, FRAMES, false);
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

// A wake whose time reference has no time to give tells its instant and no TAI. The TAI told
// before is forgotten: audio is then neither stamped nor anchored by it, and the wake's
// instant still counts.
TEST(udptun_told_time, a_wake_with_no_time_forgets_the_time_told_before)
{
    SourceNode node{};
    node.tell(SESSION);
    auto const later = SESSION + Nanoseconds{1'000'000};
    node.bridge.tell_tunnel_time(SourceNode::instant(later), std::nullopt);
    EXPECT_FALSE(node.bridge.last_tunnel_time().has_value());
    EXPECT_TRUE(node.bridge.last_tunnel_instant() == SourceNode::instant(later));
    node.hear_audio();
    EXPECT_FALSE(node.bridge.telemetry().last_real_ingest().has_value());
    EXPECT_FALSE(node.bridge.ingest().running().has_value());
    // The next wake with a time anchors the next packet.
    node.tell(later);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == later + FRAMES_LAST);
}

// A mapping with a pair needs no time from the wake: audio is anchored to the mapping.
TEST(udptun_told_time, a_mapping_with_a_pair_anchors_in_a_wake_with_no_time)
{
    SourceNode node{};
    auto const wake = avb_entity::MediaGptpClock::from_ns(40'000'000'000);
    (void)node.fx.rate_tracker.add_sample(wake, realtime::UtcClock::from_ns(1'779'999'000'000'000'000LL));
    node.fx.tai_snapshot.publish(node.fx.rate_tracker.tai_snapshot());
    auto const mapped = node.fx.rate_tracker.tai(wake);
    EXPECT_TRUE(mapped.has_value());

    node.bridge.tell_gptp_wake(wake);
    node.bridge.tell_tunnel_time(UP, std::nullopt);
    node.hear_audio();
    EXPECT_TRUE(node.bridge.ingest().running() == mapped->time + FRAMES_LAST);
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

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_bridge_test)
