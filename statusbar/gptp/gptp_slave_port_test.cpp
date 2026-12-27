// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Integration tests for the gPTP slave-role follower.
// Exercises GptpSlavePort with synthetic Sync + FollowUp messages
// injected from a simulated grandmaster.

#include "statusbar/gptp/gptp_slave_port.hpp"

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/gptp/gptp_time_util.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <optional>

using namespace statusbar;
using namespace statusbar::gptp;
using TimePoint = statusbar::sm::TimePoint;

namespace {

/// Deterministic test clock.
struct TestClock
{
    TimePoint now{TimePoint{} + std::chrono::seconds(1)};

    auto advance(std::chrono::nanoseconds d) -> TimePoint
    {
        now += d;
        return now;
    }
};

/// Software-only GptpClockOps: all timestamps derived from the TestClock,
/// frequency adjustments just recorded for assertion.
struct SoftwareOps
{
    int64_t current_time_ns{1'000'000'000LL};
    double last_freq_ppb{0.0};
    int64_t last_phase_jump_ns{0};
    int phase_jump_count{0};
    int freq_adjust_count{0};

    auto make_ops() -> GptpClockOps
    {
        GptpClockOps ops{};
        ops.get_local_time_ns = [this]() -> int64_t { return current_time_ns; };
        ops.send_frame = [](std::span<uint8_t const>) -> TxResult { return TxResult{.ok = true, .tx_timestamp_ns = 0}; };
        ops.adjust_phase_ns = [this](int64_t ns) {
            last_phase_jump_ns = ns;
            ++phase_jump_count;
        };
        ops.adjust_frequency_ppb = [this](double ppb) {
            last_freq_ppb = ppb;
            ++freq_adjust_count;
        };
        ops.get_link_speed = []() { return LinkSpeedMbps::Mbps1000; };
        return ops;
    }
};

/// Serialize a FollowUp with a valid FollowUp Information TLV.
auto make_follow_up_with_tlv(
    uint16_t seq_id,
    Timestamp precise_origin,
    int64_t correction_raw,
    SourcePortIdentity const& source,
    int32_t scaled_rate_offset = 0) -> std::array<uint8_t, FollowUpMessage::LENGTH + FollowUpInformationTLV::LENGTH>
{
    FollowUpMessage fup{};
    fup.init(seq_id);
    fup.precise_origin_timestamp = precise_origin;
    fup.header.set_correction_field(correction_raw);
    fup.header.source_port_identity = source;

    FollowUpInformationTLV tlv{};
    tlv.init();
    tlv.set_cumulative_scaled_rate_offset(scaled_rate_offset);

    std::array<uint8_t, FollowUpMessage::LENGTH + FollowUpInformationTLV::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf).first(FollowUpMessage::LENGTH), fup);
    (void)store_unchecked(std::span<uint8_t>(buf).subspan(FollowUpMessage::LENGTH, FollowUpInformationTLV::LENGTH), tlv);
    return buf;
}

auto make_sync(uint16_t seq_id, SourcePortIdentity const& source, int8_t log_interval = -5)
    -> std::array<uint8_t, SyncMessage::LENGTH>
{
    SyncMessage sync{};
    sync.init(seq_id);
    sync.header.source_port_identity = source;
    sync.header.log_message_interval = static_cast<uint8_t>(log_interval);
    std::array<uint8_t, SyncMessage::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf), sync);
    return buf;
}

auto gm_port_identity() -> SourcePortIdentity
{
    tsn::ClockIdentity const gm{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x01};
    return SourcePortIdentity{gm, 1};
}

}  // namespace

// ===========================================================================
// Construction and startup
// ===========================================================================

TEST(gptp_slave_port, construction_standard_profile)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::standard_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    EXPECT_FALSE(port.is_synchronized());
    EXPECT_EQ(static_cast<int>(port.current_port_state()), static_cast<int>(port_state_sm::Def::State::Start));
}

TEST(gptp_slave_port, construction_automotive_profile)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    EXPECT_FALSE(port.is_synchronized());
}

TEST(gptp_slave_port, start_link_up_standard_goes_to_listening)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::standard_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);
    // Standard profile: LinkUp -> Initializing, then needs AsCapableAcquired
    // to move to Uncalibrated. Without Pdelay success, stays in early state.
    EXPECT_FALSE(port.is_synchronized());
}

TEST(gptp_slave_port, start_link_up_automotive_goes_to_uncalibrated)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);
    // Automotive with as_capable_initial=true: should have jumped past
    // Listening to Uncalibrated (as_capable is pre-granted).
    EXPECT_TRUE(port.as_capable());
    EXPECT_FALSE(port.is_synchronized());
    EXPECT_EQ(static_cast<int>(port.current_port_state()), static_cast<int>(port_state_sm::Def::State::Uncalibrated));
}

// ===========================================================================
// Sync + FollowUp pairing → first servo pass → Slave state
// ===========================================================================

TEST(gptp_slave_port, sync_follow_up_pair_reaches_servo)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    // Disable pdelay — use manual delay so we don't need to drive
    // the 4-timestamp exchange in this test.
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500;

    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);
    EXPECT_TRUE(port.as_capable());

    // Capture observer callbacks.
    bool sync_state_fired = false;
    bool sync_update_fired = false;
    Observer obs{};
    obs.on_sync_state_change = [&](bool synced) { sync_state_fired = synced; };
    obs.on_sync_update = [&](int64_t, double) { sync_update_fired = true; };
    (void)port.subscribe(obs);

    // Inject a Sync + FollowUp from a simulated grandmaster.
    auto const gm = gm_port_identity();
    auto const sync_buf = make_sync(1, gm);
    auto const t1 = clock.advance(std::chrono::milliseconds(125));

    // The Sync arrives with rx hw timestamp = current_time_ns.
    sw.current_time_ns = 2'000'000'000LL;
    port.receive_frame(std::span<uint8_t const>(sync_buf), sw.current_time_ns, t1);

    // Now the FollowUp arrives with precise origin timestamp at 1 second.
    auto const fup_buf = make_follow_up_with_tlv(1, Timestamp{1, 999'999'500}, 0, gm, 0);
    port.receive_frame(std::span<uint8_t const>(fup_buf), 0 /* no HW ts for general msgs */, t1);

    // The servo should have run: on_sync_update fires, and because
    // this is the first sync, PortStateSM transitions Uncalibrated -> Slave.
    EXPECT_TRUE(sync_update_fired);
    EXPECT_TRUE(sync_state_fired);
    EXPECT_TRUE(port.is_synchronized());
    EXPECT_EQ(static_cast<int>(port.current_port_state()), static_cast<int>(port_state_sm::Def::State::Slave));
}

// ===========================================================================
// A frame that arrived with no RX timestamp is a failed read, not a time of 0
// ===========================================================================

// An unstamped Sync never reaches the servo: the pairing it would have started
// does not happen, so its Follow_Up finds nothing to pair with. The count says
// why. The next stamped pair syncs the port as usual.
TEST(gptp_slave_port, unstamped_sync_never_reaches_the_servo)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500;
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    int sync_updates = 0;
    Observer obs{};
    obs.on_sync_update = [&](int64_t, double) { ++sync_updates; };
    (void)port.subscribe(obs);
    auto const gm = gm_port_identity();

    auto const t1 = clock.advance(std::chrono::milliseconds(125));
    sw.current_time_ns = 2'000'000'000LL;
    auto const sync_1 = make_sync(1, gm);
    port.receive_frame(std::span<uint8_t const>(sync_1), /*rx_hw_timestamp_ns=*/0, t1);
    auto const fup_1 = make_follow_up_with_tlv(1, Timestamp{1, 999'999'500}, 0, gm, 0);
    port.receive_frame(std::span<uint8_t const>(fup_1), 0, t1);
    EXPECT_EQ(sync_updates, 0);
    EXPECT_FALSE(port.is_synchronized());
    EXPECT_EQ(port.rx_timestamps_missing(), 1U);

    auto const t2 = clock.advance(std::chrono::milliseconds(125));
    sw.current_time_ns = 2'125'000'000LL;
    auto const sync_2 = make_sync(2, gm);
    port.receive_frame(std::span<uint8_t const>(sync_2), sw.current_time_ns, t2);
    auto const fup_2 = make_follow_up_with_tlv(2, Timestamp{2, 124'999'500}, 0, gm, 0);
    port.receive_frame(std::span<uint8_t const>(fup_2), 0, t2);
    EXPECT_EQ(sync_updates, 1);
    EXPECT_TRUE(port.is_synchronized());
    EXPECT_EQ(port.rx_timestamps_missing(), 1U);
}

// An unstamped Pdelay_Req has no t2 to answer with; answering with 0 would hand
// the peer a link delay of the whole epoch. It is dropped, and the peer sees a
// lost response.
TEST(gptp_slave_port, unstamped_pdelay_req_is_not_answered)
{
    SoftwareOps sw;
    int send_count = 0;
    auto ops = sw.make_ops();
    ops.send_frame = [&send_count](std::span<uint8_t const>) -> TxResult {
        ++send_count;
        return TxResult{.ok = true, .tx_timestamp_ns = 0};
    };
    GptpSlavePort port{GptpConfig::avnu_automotive_slave_defaults(), ops};
    TestClock clock;
    port.start(clock.now, true);
    send_count = 0;

    PdelayReqMessage req{};
    req.init(7);
    req.header.source_port_identity = gm_port_identity();
    std::array<uint8_t, PdelayReqMessage::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf), req);
    port.receive_frame(std::span<uint8_t const>(buf), /*rx_hw_timestamp_ns=*/0, clock.now);
    EXPECT_EQ(send_count, 0);
    EXPECT_EQ(port.rx_timestamps_missing(), 1U);
}

namespace {
/// Answer the port's in-flight Pdelay_Req (its sequence id captured by the test's
/// send_frame) with a Pdelay_Resp stamped @p t4 and its Follow_Up: t2 and t3 are 500
/// ns apart on the peer, so with t1 = 1 s and t4 = t1 + 1000 ns the link delay is
/// 250 ns less the port's PHY compensation.
void answer_pdelay_req(GptpSlavePort& port, uint16_t seq, int64_t t4, TimePoint now)
{
    PdelayRespMessage resp{};
    resp.init(seq);
    resp.header.source_port_identity = gm_port_identity();
    resp.requesting_port_identity = SourcePortIdentity{};
    resp.request_receipt_timestamp = Timestamp{1, 500};
    std::array<uint8_t, PdelayRespMessage::LENGTH> resp_buf{};
    (void)store_unchecked(std::span<uint8_t>(resp_buf), resp);
    port.receive_frame(std::span<uint8_t const>(resp_buf), t4, now);

    PdelayRespFollowUpMessage fup{};
    fup.init(seq);
    fup.header.source_port_identity = gm_port_identity();
    fup.response_origin_timestamp = Timestamp{1, 1000};
    std::array<uint8_t, PdelayRespFollowUpMessage::LENGTH> fup_buf{};
    (void)store_unchecked(std::span<uint8_t>(fup_buf), fup);
    port.receive_frame(std::span<uint8_t const>(fup_buf), 0, now);
}
}  // namespace

// An unstamped Pdelay_Resp carries no t4. It is dropped rather than measured:
// the exchange stays open and runs into the receipt timeout like any lost
// response, which the lost-response allowance absorbs, instead of a link
// delay of the whole epoch dropping asCapable on the spot.
TEST(gptp_slave_port, unstamped_pdelay_resp_is_a_lost_response_not_a_measurement)
{
    SoftwareOps sw;
    std::optional<uint16_t> req_seq{};
    auto ops = sw.make_ops();
    ops.send_frame = [&req_seq](std::span<uint8_t const> frame) -> TxResult {
        MessageHeader hdr;
        span_load(hdr, frame);
        if (hdr.is_pdelay_req()) {
            req_seq = hdr.sequence_id.get();
        }
        return TxResult{.ok = true, .tx_timestamp_ns = 1'000'000'000LL};
    };
    GptpSlavePort port{GptpConfig::standard_defaults(), ops};
    TestClock clock;
    port.start(clock.now, true);

    // A stamped exchange: asCapable, with a measured link delay.
    port.tick(clock.advance(std::chrono::seconds(2)));
    EXPECT_TRUE(req_seq.has_value());
    if (!req_seq.has_value()) {
        return;
    }
    answer_pdelay_req(port, *req_seq, 1'000'001'000LL, clock.now);
    EXPECT_TRUE(port.as_capable());
    int64_t const measured_delay = port.mean_link_delay_ns();
    EXPECT_TRUE(measured_delay != 0);

    // The next response arrives unstamped: dropped, nothing measured, asCapable kept.
    req_seq.reset();
    port.tick(clock.advance(std::chrono::seconds(2)));
    EXPECT_TRUE(req_seq.has_value());
    if (!req_seq.has_value()) {
        return;
    }
    answer_pdelay_req(port, *req_seq, /*t4=*/0, clock.now);
    EXPECT_EQ(port.rx_timestamps_missing(), 1U);
    EXPECT_EQ(port.mean_link_delay_ns(), measured_delay);
    EXPECT_TRUE(port.as_capable());
    // The open exchange is a lost response when its receipt timeout runs out,
    // one of the allowed few, so asCapable still holds.
    port.tick(clock.advance(std::chrono::seconds(2)));
    EXPECT_TRUE(port.as_capable());
}

// ===========================================================================
// Observer unsubscribe
// ===========================================================================

// ===========================================================================
// Nothing is allocated after construction
// ===========================================================================

namespace {

/// A resource that counts what is taken from it, over the new and delete resource.
class Counting final : public std::pmr::memory_resource
{
  public:
    [[nodiscard]] auto taken() const noexcept -> size_t { return taken_; }

  private:
    auto do_allocate(size_t const bytes, size_t const alignment) -> void* override
    {
        ++taken_;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* const p, size_t const bytes, size_t const alignment) override
    {
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }
    [[nodiscard]] auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override
    {
        return this == &other;
    }

    size_t taken_{0};
};

/// Sets the default resource for as long as it lives.
class DefaultResource
{
  public:
    explicit DefaultResource(std::pmr::memory_resource* const r)
        : previous_{std::pmr::set_default_resource(r)}
    {}
    DefaultResource(DefaultResource const&) = delete;
    auto operator=(DefaultResource const&) -> DefaultResource& = delete;
    ~DefaultResource() { (void)std::pmr::set_default_resource(previous_); }  // the one it gives back is ours

  private:
    std::pmr::memory_resource* previous_;
};

}  // namespace

// The port takes its observer slots when it is made, from the resource it is given, and nothing after:
// subscribing, unsubscribing, starting, Sync and Follow_Up, ticks and a link that goes down and up
// take nothing from it nor from the default resource. A device that arms an allocation guard once it
// has made its port relies on this.
TEST(gptp_slave_port, takes_nothing_after_it_is_made)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500;
    Counting given;
    Counting fallback;
    GptpSlavePort port{cfg, sw.make_ops(), &given};
    size_t const at_making = given.taken();
    EXPECT_TRUE(at_making > 0);
    DefaultResource const watch{&fallback};

    TestClock clock;
    int updates = 0;
    Observer obs{};
    obs.on_sync_update = [&](int64_t, double) { ++updates; };
    auto const sub = port.subscribe(obs);
    port.start(clock.now, true);
    auto const gm = gm_port_identity();
    for (uint16_t seq = 1; seq <= 8; ++seq) {
        auto const t = clock.advance(std::chrono::milliseconds(125));
        sw.current_time_ns = 2'000'000'000LL + (static_cast<int64_t>(seq) * 125'000'000LL);
        auto const sync_buf = make_sync(seq, gm);
        port.receive_frame(std::span<uint8_t const>(sync_buf), sw.current_time_ns, t);
        auto const fup_buf = make_follow_up_with_tlv(seq, Timestamp{2, static_cast<uint32_t>(seq) * 125'000'000U}, 0, gm, 0);
        port.receive_frame(std::span<uint8_t const>(fup_buf), 0, t);
        port.tick(t);
    }
    port.on_link_down(clock.now);
    port.on_link_up(clock.advance(std::chrono::milliseconds(100)));
    port.unsubscribe(sub);
    (void)port.subscribe(obs);  // into a slot it already has

    EXPECT_TRUE(updates > 0);
    EXPECT_EQ(given.taken(), at_making);
    EXPECT_EQ(fallback.taken(), size_t{0});
}

TEST(gptp_slave_port, unsubscribe_stops_callbacks)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;

    // Subscribe BEFORE start so the observer sees the as_capable
    // transition fired during start().
    int count = 0;
    Observer obs{};
    obs.on_as_capable_change = [&](bool) { ++count; };
    auto const sub = port.subscribe(obs);
    EXPECT_EQ(count, 0);  // not fired yet

    port.start(clock.now, true);
    EXPECT_EQ(count, 1);  // fired during start() -> as_capable_initial

    port.unsubscribe(sub);
    // Should not fire again.
    port.on_link_down(clock.now);
    port.on_link_up(clock.advance(std::chrono::milliseconds(100)));
    EXPECT_EQ(count, 1);
}

// ===========================================================================
// Sync receipt timeout → sync lost
// ===========================================================================

TEST(gptp_slave_port, sync_receipt_timeout_loses_sync)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500;
    cfg.sync_receipt_timeout_multiplier = 3;  // 3 × 31.25 ms = ~94 ms

    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    // Drive one sync to reach Slave state.
    auto const gm = gm_port_identity();
    auto const sync_buf = make_sync(1, gm);
    auto const t1 = clock.advance(std::chrono::milliseconds(32));
    sw.current_time_ns = 2'000'000'000LL;
    port.receive_frame(std::span<uint8_t const>(sync_buf), sw.current_time_ns, t1);
    auto const fup_buf = make_follow_up_with_tlv(1, Timestamp{1, 999'999'500}, 0, gm, 0);
    port.receive_frame(std::span<uint8_t const>(fup_buf), 0, t1);
    EXPECT_TRUE(port.is_synchronized());

    // Now wait beyond the sync receipt timeout without sending another sync.
    auto const t2 = clock.advance(std::chrono::milliseconds(200));
    port.tick(t2);

    // Sync should have been lost.
    EXPECT_FALSE(port.is_synchronized());
    EXPECT_EQ(static_cast<int>(port.current_port_state()), static_cast<int>(port_state_sm::Def::State::Uncalibrated));
}

// ===========================================================================
// Link delay math smoke test
// ===========================================================================

TEST(gptp_link_delay, known_symmetric_delay)
{
    PdelayExchange ex{};
    ex.t1_req_tx_local_ns = 1'000'000'000LL;
    ex.t2_req_rx_peer_ns = 1'000'000'500LL;
    ex.t3_resp_tx_peer_ns = 1'000'001'000LL;
    ex.t4_resp_rx_local_ns = 1'000'001'500LL;

    // Symmetric link: round_trip = 1500 ns, peer_delta = 500 ns,
    // ratio = 1.0 → link_delay = (1500 - 500) / 2 = 500 ns.
    auto const delay = compute_link_delay_ns(ex, 1.0);
    EXPECT_EQ(delay, 500);
}

TEST(gptp_link_delay, rate_ratio_from_consecutive_exchanges)
{
    PdelayExchange prev{};
    prev.t1_req_tx_local_ns = 1'000'000'000LL;
    prev.t2_req_rx_peer_ns = 1'000'000'000LL;

    PdelayExchange curr{};
    curr.t1_req_tx_local_ns = 2'000'000'000LL;
    curr.t2_req_rx_peer_ns = 2'000'000'000LL;

    // Both clocks tick at the same rate → ratio = 1.0.
    auto const ratio = compute_neighbor_rate_ratio(prev, curr);
    EXPECT_TRUE((ratio > 0.999999) && (ratio < 1.000001));
}

TEST(gptp_link_delay, clamp_rate_ratio)
{
    // 500 ppm offset → clamp to 250 ppm.
    auto const clamped = clamp_rate_ratio_ppm(1.0005, 250.0);
    EXPECT_TRUE(clamped <= (1.00025 + 1e-9));
    EXPECT_TRUE(clamped >= (1.00025 - 1e-9));
}

// ===========================================================================
// Servo smoke test
// ===========================================================================

TEST(gptp_servo, converges_with_zero_offset)
{
    auto cfg = GptpConfig::standard_defaults();
    ServoLoop servo{cfg};

    MDSyncReceiveIndication ind{};
    ind.precise_origin_timestamp = Timestamp{1, 0};
    ind.sync_rx_local_ns = 1'000'000'000LL;  // exactly matches master
    ind.log_message_interval = -3;           // 125 ms
    ind.has_follow_up_tlv = true;
    ind.cumulative_scaled_rate_offset = 0;

    // First sample bootstraps; second produces a rate estimate.
    auto out1 = servo.process(ind, 0, 1.0);
    EXPECT_EQ(out1.master_offset_ns, 0);  // perfect alignment

    // Advance by 125 ms in both clocks.
    ind.precise_origin_timestamp = Timestamp{1, 125'000'000};
    ind.sync_rx_local_ns = 1'125'000'000LL;
    auto out2 = servo.process(ind, 0, 1.0);
    EXPECT_EQ(out2.master_offset_ns, 0);
    // Frequency should remain near zero.
    EXPECT_TRUE(out2.frequency_adjust_ppb.has_value());
    EXPECT_TRUE(std::abs(*out2.frequency_adjust_ppb) < 1.0);
}

TEST(gptp_servo, phase_jump_detected)
{
    auto cfg = GptpConfig::standard_defaults();
    cfg.servo_phase_jump_consecutive_samples = 2;   // jump after 2 samples
    cfg.servo_phase_jump_threshold_ns = 1'000'000;  // 1 ms
    ServoLoop servo{cfg};

    // Feed samples with 10 ms offset (>> 1 ms threshold).
    // With consecutive_samples=2, the jump fires on the SECOND sample
    // (i==1), after the counter reaches 2.
    bool jump_seen = false;
    for (int i = 0; i < 3; ++i) {
        MDSyncReceiveIndication ind{};
        ind.precise_origin_timestamp = Timestamp{1, static_cast<uint32_t>(i * 125'000'000)};
        ind.sync_rx_local_ns = 1'000'000'000LL + (i * 125'000'000LL) + 10'000'000LL;
        ind.log_message_interval = -3;
        ind.has_follow_up_tlv = true;
        ind.cumulative_scaled_rate_offset = 0;

        auto out = servo.process(ind, 0, 1.0);
        if (out.phase_jump_ns.has_value()) {
            jump_seen = true;
        }
    }
    EXPECT_TRUE(jump_seen);
}

// ===========================================================================
// Announce latching
// ===========================================================================

TEST(gptp_slave_port, announce_latches_grandmaster)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    tsn::ClockIdentity gm_seen{};
    Observer obs{};
    obs.on_grandmaster_change = [&](tsn::ClockIdentity const& id) { gm_seen = id; };
    (void)port.subscribe(obs);

    // Inject an Announce.
    AnnounceMessage ann{};
    ann.init(1);
    ann.grandmaster_identity = tsn::ClockIdentity{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    ann.grandmaster_priority1 = 128;
    ann.header.source_port_identity = gm_port_identity();

    std::array<uint8_t, AnnounceMessage::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf), ann);
    port.receive_frame(std::span<uint8_t const>(buf), 0, clock.now);

    EXPECT_EQ(gm_seen, ann.grandmaster_identity);
    EXPECT_EQ(port.grandmaster_identity(), ann.grandmaster_identity);

    // grandmaster_info() query path.
    auto const& info = port.grandmaster_info();
    EXPECT_TRUE(info.has_value());
    EXPECT_EQ(info->identity, ann.grandmaster_identity);
    EXPECT_EQ(info->priority1, 128);
}

// ===========================================================================
// stop() / next_deadline() query paths
// ===========================================================================

TEST(gptp_slave_port, stop_leaves_port_unsynchronized)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);
    port.stop();
    EXPECT_FALSE(port.is_synchronized());
}

TEST(gptp_slave_port, next_deadline_after_start_is_finite)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);
    auto const deadline = port.next_deadline();
    EXPECT_TRUE(deadline != TimePoint::max());
}

// ===========================================================================
// PDelay request / response path
// ===========================================================================

TEST(gptp_slave_port, pdelay_req_triggers_response)
{
    SoftwareOps sw;
    int send_count = 0;
    // Override send_frame to count TX frames.
    auto ops = sw.make_ops();
    ops.send_frame = [&send_count](std::span<uint8_t const>) -> TxResult {
        ++send_count;
        return TxResult{.ok = true, .tx_timestamp_ns = 0};
    };
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, ops};
    TestClock clock;
    port.start(clock.now, true);
    send_count = 0;  // reset after start

    // Build a PdelayReq from the peer.
    PdelayReqMessage req{};
    req.init(7);
    auto const peer = gm_port_identity();
    req.header.source_port_identity = peer;
    std::array<uint8_t, PdelayReqMessage::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf), req);
    port.receive_frame(std::span<uint8_t const>(buf), 1'234'000'000LL, clock.now);

    // The port should emit at least PdelayResp + PdelayRespFollowUp.
    EXPECT_TRUE(send_count >= 2);
}

// ===========================================================================
// Signaling / unhandled message tolerance
// ===========================================================================

TEST(gptp_slave_port, signaling_message_is_handled_without_error)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    SignalingMessage sig{};
    sig.init(0);
    sig.header.source_port_identity = gm_port_identity();
    std::array<uint8_t, SignalingMessage::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf), sig);

    // Injecting a Signaling message should not crash or throw.
    port.receive_frame(std::span<uint8_t const>(buf), 0, clock.now);
    // Port remains operational.
    EXPECT_TRUE(port.as_capable());
}

// ===========================================================================
// Timer expiry paths via tick()
// ===========================================================================

TEST(gptp_slave_port, tick_past_pdelay_interval_drives_pdelay_send)
{
    SoftwareOps sw;
    int send_count = 0;
    auto ops = sw.make_ops();
    ops.send_frame = [&send_count](std::span<uint8_t const>) -> TxResult {
        ++send_count;
        return TxResult{.ok = true, .tx_timestamp_ns = 0};
    };
    auto cfg = GptpConfig::standard_defaults();  // pdelay active by default
    GptpSlavePort port{cfg, ops};
    TestClock clock;
    port.start(clock.now, true);
    int const send_count_after_start = send_count;

    // Advance well past the pdelay interval and tick. on_pdelay_interval_expired
    // should fire and emit at least one PdelayReq.
    auto const later = clock.advance(std::chrono::seconds(10));
    port.tick(later);
    EXPECT_TRUE(send_count > send_count_after_start);
}

// Regression (G1): a lost Pdelay exchange must not permanently halt the
// Pdelay engine. Before the fix, the receipt-timeout path reset both timers
// without re-arming the interval timer, so after the first unanswered
// Pdelay_Req no further requests were ever sent. Here the peer never
// responds; the port must still emit a second Pdelay_Req after the receipt
// timeout and the next interval elapse.
TEST(gptp_slave_port, pdelay_survives_lost_response)
{
    SoftwareOps sw;
    int send_count = 0;
    auto ops = sw.make_ops();
    ops.send_frame = [&send_count](std::span<uint8_t const>) -> TxResult {
        ++send_count;
        return TxResult{.ok = true, .tx_timestamp_ns = 0};
    };
    auto cfg = GptpConfig::standard_defaults();  // pdelay active by default
    GptpSlavePort port{cfg, ops};
    TestClock clock;
    port.start(clock.now, true);
    send_count = 0;  // ignore any startup frames

    // First interval fires -> Pdelay_Req #1 is sent (no response follows).
    port.tick(clock.advance(std::chrono::seconds(60)));
    int const after_first = send_count;
    EXPECT_TRUE(after_first >= 1);

    // Receipt timeout fires (peer silent). The fix re-arms the interval timer.
    port.tick(clock.advance(std::chrono::seconds(60)));

    // Next interval fires -> Pdelay_Req #2. Without the fix the engine is dead
    // and send_count would stay at after_first forever.
    port.tick(clock.advance(std::chrono::seconds(60)));
    EXPECT_TRUE(send_count > after_first);
}

TEST(gptp_slave_port, tick_past_announce_receipt_timeout_clears_grandmaster)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    // Latch a grandmaster via an Announce.
    AnnounceMessage ann{};
    ann.init(1);
    ann.grandmaster_identity = tsn::ClockIdentity{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    ann.header.source_port_identity = gm_port_identity();
    std::array<uint8_t, AnnounceMessage::LENGTH> buf{};
    (void)store_unchecked(std::span<uint8_t>(buf), ann);
    port.receive_frame(std::span<uint8_t const>(buf), 0, clock.now);
    EXPECT_EQ(port.grandmaster_identity(), ann.grandmaster_identity);

    // Record grandmaster_change callbacks — we expect an "all-zero" identity
    // when the announce receipt timeout fires.
    tsn::ClockIdentity last_id{};
    bool fired = false;
    Observer obs{};
    obs.on_grandmaster_change = [&](tsn::ClockIdentity const& id) {
        last_id = id;
        fired = true;
    };
    (void)port.subscribe(obs);

    // Advance past any reasonable announce receipt timeout. Tick repeatedly
    // until next_deadline settles, giving on_announce_receipt_timeout_expired
    // a chance to run.
    auto const t = clock.advance(std::chrono::seconds(30));
    port.tick(t);
    EXPECT_TRUE(fired);
    EXPECT_EQ(last_id, tsn::ClockIdentity{});
}

// ===========================================================================
// Deferred TX timestamp feedback
// ===========================================================================

TEST(gptp_slave_port, report_tx_timestamp_does_not_crash_on_unknown_message)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    // Call report_tx_timestamp with a PDelay_Req that the port doesn't
    // recognize. Should be a silent no-op (unknown seq_id).
    port.report_tx_timestamp(MESSAGE_TYPE_PDELAY_REQ, 0xFFFF, 5'000'000'000LL, clock.now);
    EXPECT_TRUE(port.as_capable());
}

// ===========================================================================
// asCapable acquisition/loss (MDPdelayReq state that the port forwards to the SM)
// ===========================================================================

namespace {
// Drive one full Pdelay exchange through MDPdelayReq with local (t1,t4) and peer (t2,t3) timestamps in
// ns. link_delay = ((t4-t1)-(t3-t2))/2.
auto run_pdelay_exchange(MDPdelayReq& mdp, std::int64_t t1, std::int64_t t2, std::int64_t t3, std::int64_t t4)
    -> std::optional<MDPdelayMeasurement>
{
    auto const seq = mdp.pdelay_interval_timer_expired();
    if (!seq.has_value()) {
        return std::nullopt;
    }
    mdp.on_pdelay_req_tx_timestamp(*seq, t1);
    PdelayRespMessage resp{};
    resp.init(*seq);
    resp.request_receipt_timestamp =
        Timestamp(static_cast<uint64_t>(t2 / 1'000'000'000LL), static_cast<uint32_t>(t2 % 1'000'000'000LL));
    mdp.on_pdelay_resp(resp, t4);
    PdelayRespFollowUpMessage fup{};
    fup.init(*seq);
    fup.response_origin_timestamp =
        Timestamp(static_cast<uint64_t>(t3 / 1'000'000'000LL), static_cast<uint32_t>(t3 % 1'000'000'000LL));
    return mdp.on_pdelay_resp_follow_up(fup);
}

constexpr std::int64_t SECOND = 1'000'000'000;
constexpr std::int64_t TURNAROUND = 10'000'000;  // the longest 802.1AS allows

/// One exchange a second over a link of @p delay_ns, the peer's clock @p peer_offset_ns ahead of ours.
struct PdelayLink
{
    MDPdelayReq mdp{MDPdelayReq::Config{.lost_response_threshold = 3, .neighbor_prop_delay_threshold_ns = 800}};
    std::int64_t at{SECOND};
    std::int64_t peer_offset_ns{0};

    PdelayLink() { mdp.enable(); }

    auto measure(std::int64_t const delay_ns) -> std::optional<MDPdelayMeasurement>
    {
        at += SECOND;
        std::int64_t const t2 = at + 500 + peer_offset_ns;
        return run_pdelay_exchange(mdp, at, t2, t2 + TURNAROUND, at + TURNAROUND + (2 * delay_ns));
    }
};
}  // namespace

// One link delay out of range, over the threshold (802.1AS 11.2.2) or below Milan's -80 ns, is as if the
// exchange had not come: nothing is measured, asCapable stays, and the next one is measured as ever.
TEST(md_pdelay_req, a_stray_link_delay_is_as_if_it_had_not_come)
{
    for (std::int64_t const stray : {std::int64_t{801}, SECOND / 4, std::int64_t{-81}, -SECOND / 4}) {
        PdelayLink link{};
        EXPECT_TRUE(link.measure(500).has_value());
        for (int i = 0; i < 5; ++i) {  // never three in a row
            EXPECT_FALSE(link.measure(stray).has_value());
            EXPECT_FALSE(link.measure(stray).has_value());
            EXPECT_TRUE(link.mdp.is_as_capable());
            auto const good = link.measure(500);
            EXPECT_TRUE(good.has_value() && (good->mean_link_delay_ns == 500) && (good->neighbor_rate_ratio == 1.0));
            EXPECT_EQ(link.mdp.lost_response_count(), 0);
        }
    }
}

TEST(md_pdelay_req, link_delays_out_of_range_in_a_row_drop_as_capable_and_a_good_one_brings_it_back)
{
    for (std::int64_t const bad : {std::int64_t{801}, std::int64_t{-81}}) {
        PdelayLink link{};
        EXPECT_FALSE(link.measure(bad).has_value());
        EXPECT_FALSE(link.mdp.is_as_capable());  // nor does one give it
        EXPECT_TRUE(link.measure(500).has_value());
        (void)link.measure(bad);
        (void)link.mdp.pdelay_interval_timer_expired();  // a lost response counts in the same row
        link.mdp.on_pdelay_resp_receipt_timeout();
        EXPECT_TRUE(link.mdp.is_as_capable());
        (void)link.measure(bad);
        EXPECT_FALSE(link.mdp.is_as_capable());
        EXPECT_TRUE(link.measure(500).has_value());
        EXPECT_TRUE(link.mdp.is_as_capable());
    }
}

// Milan v1.3 4.2.6.2.7: "Negative Pdelay values between -80 ns and 0 ns shall not cause asCapable to be
// set to false."
TEST(md_pdelay_req, a_link_delay_just_below_zero_is_measured_and_keeps_as_capable)
{
    PdelayLink link{};
    for (std::int64_t const delay : {-80, -1, 0, 800, -80, -80, -80, -80}) {
        auto const meas = link.measure(delay);
        EXPECT_TRUE(meas.has_value() && (meas->mean_link_delay_ns == delay));
        EXPECT_TRUE(link.mdp.is_as_capable());
    }
}

// The peer's clock is set between two exchanges, or in the middle of one: the two give a rate no clock
// has. It is not used, so the link delay measured with the 10 ms turnaround stays right.
TEST(md_pdelay_req, a_peer_that_sets_its_clock_keeps_its_link_delay_and_rate)
{
    for (std::int64_t const step : {3600 * SECOND, SECOND / 1000, -SECOND / 1000}) {
        PdelayLink link{};
        link.peer_offset_ns = 7200 * SECOND;
        EXPECT_TRUE(link.measure(500).has_value());
        link.peer_offset_ns += step;
        for (int i = 0; i < 4; ++i) {
            auto const meas = link.measure(500);
            EXPECT_TRUE(meas.has_value() && (meas->mean_link_delay_ns == 500) && (meas->neighbor_rate_ratio == 1.0));
        }
        std::int64_t const at = link.at += SECOND;
        std::int64_t const t2 = at + 500 + link.peer_offset_ns;
        EXPECT_FALSE(run_pdelay_exchange(link.mdp, at, t2, t2 + TURNAROUND + step, at + TURNAROUND + 1000).has_value());
        link.peer_offset_ns += step;
        EXPECT_TRUE(link.measure(500).has_value());
        EXPECT_TRUE(link.mdp.is_as_capable());
    }
}

// A small step looks like a rate, and with a long turnaround that rate makes good link delays look bad.
// The row of them ends: the next is measured from the last of the row.
TEST(md_pdelay_req, a_row_of_strays_does_not_go_on_for_ever)
{
    PdelayLink link{};
    link.mdp = MDPdelayReq{
        MDPdelayReq::Config{.lost_response_threshold = 3, .max_rate_ratio_ppm = 1e9, .neighbor_prop_delay_threshold_ns = 800}};
    link.mdp.enable();
    link.peer_offset_ns = 7200 * SECOND;
    EXPECT_TRUE(link.measure(500).has_value());
    link.peer_offset_ns += 3600 * SECOND;
    for (int i = 0; i < 3; ++i) {
        EXPECT_FALSE(link.measure(500).has_value());
    }
    EXPECT_FALSE(link.mdp.is_as_capable());
    EXPECT_TRUE(link.measure(500).has_value());
    EXPECT_TRUE(link.mdp.is_as_capable());
}

// A timestamp that is no time, in either message or the same one in both, is as if it had not come.
TEST(md_pdelay_req, a_timestamp_that_is_no_time_is_as_if_it_had_not_come)
{
    constexpr std::uint64_t LATEST = (std::uint64_t{1} << 48U) - 1;
    for (Timestamp const& bad : {Timestamp(2, 1'000'000'000U), Timestamp(2, 0xFFFF'FFFFU), Timestamp(LATEST, 0)}) {
        for (int const where : {1, 2, 3}) {  // the response, the follow-up, both
            PdelayLink link{};
            EXPECT_TRUE(link.measure(500).has_value());
            auto const seq = link.mdp.pdelay_interval_timer_expired();
            std::int64_t const at = link.at += SECOND;
            link.mdp.on_pdelay_req_tx_timestamp(*seq, at);
            PdelayRespMessage resp{};
            resp.init(*seq);
            Timestamp const good(static_cast<std::uint64_t>(at / SECOND), 500);
            resp.request_receipt_timestamp = (where != 2) ? bad : good;
            link.mdp.on_pdelay_resp(resp, at + 1000);
            PdelayRespFollowUpMessage fup{};
            fup.init(*seq);
            fup.response_origin_timestamp = (where != 1) ? bad : good;
            EXPECT_FALSE(link.mdp.on_pdelay_resp_follow_up(fup).has_value());
            EXPECT_TRUE(link.mdp.is_as_capable());
            EXPECT_TRUE(link.measure(500).has_value());
        }
    }
}

namespace {
/// A port that measures its link: each exchange() answers the Pdelay_Req the port sends next.
struct MeasuringPort
{
    std::int64_t tx_ns{0};
    std::uint16_t sent{0};
    SoftwareOps sw{};
    TestClock clock{};
    GptpSlavePort port;

    MeasuringPort()
        : port{config(), ops()}
    {
        port.start(clock.now, true);
    }

    static auto config() -> GptpConfig
    {
        auto cfg = GptpConfig::standard_defaults();
        cfg.phy_delay_1g = PhyDelay{};
        return cfg;
    }

    auto ops() -> GptpClockOps
    {
        auto o = sw.make_ops();
        o.send_frame = [this](std::span<uint8_t const>) -> TxResult {
            ++sent;
            return TxResult{.ok = true, .tx_timestamp_ns = tx_ns};
        };
        return o;
    }

    void exchange(std::int64_t const delay_ns)
    {
        tx_ns += SECOND;
        port.tick(clock.advance(std::chrono::seconds(2)));
        auto const peer = Timestamp(static_cast<std::uint64_t>(tx_ns / SECOND), 500);
        PdelayRespMessage resp{};
        resp.init(sent);
        resp.request_receipt_timestamp = peer;
        std::array<uint8_t, PdelayRespMessage::LENGTH> buf{};
        (void)store_unchecked(std::span<uint8_t>(buf), resp);
        port.receive_frame(std::span<uint8_t const>(buf), tx_ns + (2 * delay_ns), clock.now);
        PdelayRespFollowUpMessage fup{};
        fup.init(sent);
        fup.response_origin_timestamp = peer;
        std::array<uint8_t, PdelayRespFollowUpMessage::LENGTH> follow{};
        (void)store_unchecked(std::span<uint8_t>(follow), fup);
        port.receive_frame(std::span<uint8_t const>(follow), 0, clock.now);
    }
};
}  // namespace

// The port's link delay is what its servo corrects each Sync by: a stray one never gets there.
TEST(gptp_slave_port, a_stray_link_delay_does_not_reach_the_ports_link_delay_or_as_capable)
{
    MeasuringPort link{};
    link.exchange(500);
    EXPECT_TRUE(link.port.as_capable());
    EXPECT_EQ(link.port.mean_link_delay_ns(), 500);
    for (std::int64_t const stray : {std::int64_t{50'000}, std::int64_t{-50'000}}) {
        link.exchange(stray);
        EXPECT_TRUE(link.port.as_capable());
        EXPECT_EQ(link.port.mean_link_delay_ns(), 500);
    }
    link.exchange(50'000);
    EXPECT_FALSE(link.port.as_capable());
    link.exchange(400);
    EXPECT_TRUE(link.port.as_capable());
    EXPECT_EQ(link.port.mean_link_delay_ns(), 400);
}

// Consecutive lost responses past the threshold drop asCapable; a later success
// re-acquires it. (Before the G1/G2 fixes this state was frozen and never
// reached the port state machine.)
TEST(md_pdelay_req, lost_responses_drop_then_recover_as_capable)
{
    MDPdelayReq mdp{MDPdelayReq::Config{.lost_response_threshold = 3, .neighbor_prop_delay_threshold_ns = 0}};
    mdp.enable();
    (void)run_pdelay_exchange(mdp, 1'000'000'000, 1'000'000'500, 1'000'001'000, 1'000'001'500);
    EXPECT_TRUE(mdp.is_as_capable());

    for (int i = 0; i < 3; ++i) {
        (void)mdp.pdelay_interval_timer_expired();  // send a Pdelay_Req
        mdp.on_pdelay_resp_receipt_timeout();       // ... no response arrives
    }
    EXPECT_FALSE(mdp.is_as_capable());  // 3 losses >= threshold

    (void)run_pdelay_exchange(mdp, 3'000'000'000, 3'000'000'500, 3'000'001'000, 3'000'001'500);
    EXPECT_TRUE(mdp.is_as_capable());  // recovered
}

// ===========================================================================
// logMessageInterval clamping (G3): a wire value must never reach pow()/int64 raw
// ===========================================================================

TEST(gptp_log_interval, clamp_bounds_out_of_range_values)
{
    // In-range values pass through unchanged.
    EXPECT_EQ(clamp_log_interval(0), 0);
    EXPECT_EQ(clamp_log_interval(-3), -3);
    EXPECT_EQ(clamp_log_interval(7), 7);
    EXPECT_EQ(clamp_log_interval(-7), -7);
    // The dangerous wire values: 0x7F (127) would drive pow(2,127)*1e9 into an
    // int64 cast UB; 0x80 (-128) would arm a 0-ns timeout. Both clamp to the range.
    EXPECT_EQ(clamp_log_interval(static_cast<int8_t>(0x7F)), 7);
    EXPECT_EQ(clamp_log_interval(static_cast<int8_t>(0x80)), -7);
    EXPECT_EQ(clamp_log_interval(100), 7);
    EXPECT_EQ(clamp_log_interval(-100), -7);
}

// End-to-end: a Sync carrying a rogue logMessageInterval (0x7F) must arm a finite,
// bounded sync-receipt timeout rather than an absurd/UB one.
TEST(gptp_slave_port, rogue_sync_interval_arms_bounded_timeout)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);
    auto const t0 = clock.now;

    auto const sync_buf = make_sync(1, gm_port_identity(), static_cast<int8_t>(0x7F));
    port.receive_frame(std::span<uint8_t const>(sync_buf), 1'000'000'000LL, t0);

    auto const nd = port.next_deadline();
    EXPECT_TRUE(nd != TimePoint::max());             // a timer is armed
    EXPECT_TRUE(nd >= t0);                           // not in the past (a 0-ns / negative-clamp bug)
    EXPECT_TRUE((nd - t0) < std::chrono::hours(1));  // bounded (a raw 2^127 s would be astronomically larger)
}

// ===========================================================================
// Ingress validation (G4): reject non-gPTP frames and non-grandmaster sources
// ===========================================================================

// A plain IEEE-1588 frame (majorSdoId 0) or a wrong-domain frame on EtherType
// 0x88F7 must never reach the servo; a valid domain-0 gPTP frame still does.
TEST(gptp_slave_port, non_gptp_frames_do_not_reach_servo)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500;
    cfg.verify_source_port_identity = false;  // isolate the header/domain check
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    bool sync_update_fired = false;
    Observer obs{};
    obs.on_sync_update = [&](int64_t, double) { sync_update_fired = true; };
    (void)port.subscribe(obs);

    auto const gm = gm_port_identity();
    auto const t1 = clock.advance(std::chrono::milliseconds(125));
    sw.current_time_ns = 2'000'000'000LL;

    // Plain IEEE-1588: clear byte-0 upper nibble (majorSdoId -> 0).
    auto sync_1588 = make_sync(1, gm);
    sync_1588[0] = static_cast<uint8_t>(sync_1588[0] & 0x0F);
    port.receive_frame(std::span<uint8_t const>(sync_1588), sw.current_time_ns, t1);
    auto fup_1588 = make_follow_up_with_tlv(1, Timestamp{1, 999'999'500}, 0, gm, 0);
    fup_1588[0] = static_cast<uint8_t>(fup_1588[0] & 0x0F);
    port.receive_frame(std::span<uint8_t const>(fup_1588), 0, t1);
    EXPECT_FALSE(sync_update_fired);
    EXPECT_FALSE(port.is_synchronized());

    // Wrong PTP domain: domain_number (byte 4) != 0.
    auto sync_dom = make_sync(2, gm);
    sync_dom[4] = 5;
    port.receive_frame(std::span<uint8_t const>(sync_dom), sw.current_time_ns, t1);
    auto fup_dom = make_follow_up_with_tlv(2, Timestamp{1, 999'999'500}, 0, gm, 0);
    fup_dom[4] = 5;
    port.receive_frame(std::span<uint8_t const>(fup_dom), 0, t1);
    EXPECT_FALSE(sync_update_fired);
    EXPECT_FALSE(port.is_synchronized());

    // A valid domain-0 gPTP pair IS processed.
    auto const sync_ok = make_sync(3, gm);
    port.receive_frame(std::span<uint8_t const>(sync_ok), sw.current_time_ns, t1);
    auto const fup_ok = make_follow_up_with_tlv(3, Timestamp{1, 999'999'500}, 0, gm, 0);
    port.receive_frame(std::span<uint8_t const>(fup_ok), 0, t1);
    EXPECT_TRUE(sync_update_fired);
    EXPECT_TRUE(port.is_synchronized());
}

// With verify_source_port_identity (default on), Sync/FollowUp from a source other
// than the latched grandmaster are dropped, so a second/rogue master can't thrash
// the servo; the real grandmaster's Sync is still accepted.
TEST(gptp_slave_port, sync_from_non_grandmaster_source_is_dropped)
{
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500;
    cfg.verify_source_port_identity = true;  // automotive defaults this off; opt in for this test
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    bool sync_update_fired = false;
    Observer obs{};
    obs.on_sync_update = [&](int64_t, double) { sync_update_fired = true; };
    (void)port.subscribe(obs);

    // Latch the grandmaster via an Announce from `gm`.
    auto const gm = gm_port_identity();
    AnnounceMessage ann{};
    ann.init(1);
    ann.grandmaster_identity = tsn::ClockIdentity{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    ann.header.source_port_identity = gm;
    std::array<uint8_t, AnnounceMessage::LENGTH> ann_buf{};
    (void)store_unchecked(std::span<uint8_t>(ann_buf), ann);
    port.receive_frame(std::span<uint8_t const>(ann_buf), 0, clock.now);

    auto const t1 = clock.advance(std::chrono::milliseconds(125));
    sw.current_time_ns = 2'000'000'000LL;

    // Sync + FollowUp from a DIFFERENT source -> dropped.
    SourcePortIdentity const rogue{tsn::ClockIdentity{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11}, 1};
    auto const sync_rogue = make_sync(1, rogue);
    port.receive_frame(std::span<uint8_t const>(sync_rogue), sw.current_time_ns, t1);
    auto const fup_rogue = make_follow_up_with_tlv(1, Timestamp{1, 999'999'500}, 0, rogue, 0);
    port.receive_frame(std::span<uint8_t const>(fup_rogue), 0, t1);
    EXPECT_FALSE(sync_update_fired);
    EXPECT_FALSE(port.is_synchronized());

    // Sync + FollowUp from the latched grandmaster -> accepted.
    auto const sync_gm = make_sync(2, gm);
    port.receive_frame(std::span<uint8_t const>(sync_gm), sw.current_time_ns, t1);
    auto const fup_gm = make_follow_up_with_tlv(2, Timestamp{1, 999'999'500}, 0, gm, 0);
    port.receive_frame(std::span<uint8_t const>(fup_gm), 0, t1);
    EXPECT_TRUE(sync_update_fired);
    EXPECT_TRUE(port.is_synchronized());
}

// ===========================================================================
// A Sync and Follow_Up whose times cannot be formed are as if they had not come
// ===========================================================================

namespace {

/// The latest preciseOriginTimestamp that is a time: one nanosecond short of 2^62 ns.
auto latest_time() -> Timestamp
{
    return Timestamp(4611686017U, 999'999'999U);
}

auto sync_with_correction(uint16_t seq_id, int64_t correction_raw, SourcePortIdentity const& source) -> SyncMessage
{
    SyncMessage sync{};
    sync.init(seq_id);
    sync.header.source_port_identity = source;
    sync.header.log_message_interval = static_cast<uint8_t>(-3);
    sync.header.set_correction_field(correction_raw);
    return sync;
}

auto follow_up_with(uint16_t seq_id, Timestamp origin, int64_t correction_raw, SourcePortIdentity const& source) -> FollowUpMessage
{
    FollowUpMessage fup{};
    fup.init(seq_id);
    fup.precise_origin_timestamp = origin;
    fup.header.set_correction_field(correction_raw);
    fup.header.source_port_identity = source;
    return fup;
}

/// One Sync and its Follow_Up as the octets a port receives.
struct WirePair
{
    std::array<uint8_t, SyncMessage::LENGTH> sync{};
    std::array<uint8_t, FollowUpMessage::LENGTH> follow_up{};
};

auto wire_pair(uint16_t seq_id, int64_t sync_correction_raw, Timestamp origin, int64_t follow_up_correction_raw) -> WirePair
{
    WirePair pair{};
    auto const gm = gm_port_identity();
    (void)store_unchecked(std::span<uint8_t>(pair.sync), sync_with_correction(seq_id, sync_correction_raw, gm));
    (void)store_unchecked(std::span<uint8_t>(pair.follow_up), follow_up_with(seq_id, origin, follow_up_correction_raw, gm));
    return pair;
}

}  // namespace

TEST(gptp_time_util, a_time_is_zero_or_later_and_before_two_to_the_62)
{
    EXPECT_TRUE(is_time_ns(0));
    EXPECT_TRUE(is_time_ns(TIME_LIMIT_NS - 1));
    EXPECT_FALSE(is_time_ns(TIME_LIMIT_NS));
    EXPECT_FALSE(is_time_ns(-1));
    EXPECT_FALSE(is_time_ns(INT64_MIN));
    EXPECT_FALSE(is_time_ns(INT64_MAX));
}

TEST(gptp_time_util, a_timestamp_off_the_wire_is_a_time_or_none)
{
    EXPECT_EQ(wire_time_ns(Timestamp(0, 0)).value_or(-1), 0);
    EXPECT_EQ(wire_time_ns(Timestamp(2, 999'999'999U)).value_or(-1), 2'999'999'999LL);
    EXPECT_EQ(wire_time_ns(latest_time()).value_or(-1), 4'611'686'017'999'999'999LL);
    EXPECT_TRUE(is_time_ns(wire_time_ns(latest_time()).value_or(-1)));
    EXPECT_FALSE(wire_time_ns(Timestamp(4611686018U, 0)).has_value());
    EXPECT_FALSE(wire_time_ns(Timestamp(9223372037U, 0)).has_value());
    EXPECT_FALSE(wire_time_ns(Timestamp((std::uint64_t{1} << 48U) - 1, 999'999'999U)).has_value());
    EXPECT_FALSE(wire_time_ns(Timestamp(0, 1'000'000'000U)).has_value());
    EXPECT_FALSE(wire_time_ns(Timestamp(0, 0xFFFF'FFFFU)).has_value());
}

TEST(gptp_time_util, a_kernel_time_is_a_time_or_none)
{
    constexpr int64_t LAST_SECOND = (TIME_LIMIT_NS / 1'000'000'000LL) - 1;
    EXPECT_EQ(kernel_time_ns(0, 0).value_or(-1), 0);
    EXPECT_EQ(kernel_time_ns(1'700'000'000, 123'456'789).value_or(-1), 1'700'000'000'123'456'789LL);
    EXPECT_EQ(kernel_time_ns(LAST_SECOND, 999'999'999).value_or(-1), 4'611'686'017'999'999'999LL);
    EXPECT_TRUE(is_kernel_time(LAST_SECOND, 999'999'999));
    EXPECT_FALSE(is_kernel_time(LAST_SECOND + 1, 0));
    EXPECT_FALSE(kernel_time_ns(LAST_SECOND + 1, 0).has_value());
    EXPECT_FALSE(kernel_time_ns(9223372037LL, 0).has_value());
    EXPECT_FALSE(kernel_time_ns(INT64_MAX, 0).has_value());
    EXPECT_FALSE(kernel_time_ns(-1, 0).has_value());
    EXPECT_FALSE(kernel_time_ns(INT64_MIN, 0).has_value());
    EXPECT_FALSE(kernel_time_ns(5, -1).has_value());
    EXPECT_FALSE(kernel_time_ns(5, 1'000'000'000).has_value());
    EXPECT_FALSE(kernel_time_ns(5, INT64_MAX).has_value());
}

TEST(gptp_time_util, a_double_converts_to_nanoseconds_within_two_to_the_62)
{
    EXPECT_TRUE(converts_to_ns(0.0));
    EXPECT_TRUE(converts_to_ns(4.6e18));
    EXPECT_TRUE(converts_to_ns(-4.6e18));
    EXPECT_FALSE(converts_to_ns(4611686018427387904.0));
    EXPECT_FALSE(converts_to_ns(-4611686018427387904.0));
    EXPECT_FALSE(converts_to_ns(1e30));
    EXPECT_FALSE(converts_to_ns(std::numeric_limits<double>::infinity()));
    EXPECT_FALSE(converts_to_ns(-std::numeric_limits<double>::infinity()));
    EXPECT_FALSE(converts_to_ns(std::numeric_limits<double>::quiet_NaN()));
}

TEST(gptp_time_util, a_sum_of_three_is_checked_at_each_step)
{
    EXPECT_EQ(checked_sum_ns(1, 2, 3).value_or(-1), 6);
    EXPECT_EQ(checked_sum_ns(INT64_MAX - 3, 1, 2).value_or(-1), INT64_MAX);
    EXPECT_EQ(checked_sum_ns(INT64_MIN + 3, -1, -2).value_or(-1), INT64_MIN);
    EXPECT_FALSE(checked_sum_ns(INT64_MAX, 1, 0).has_value());
    EXPECT_FALSE(checked_sum_ns(INT64_MAX - 1, 1, 1).has_value());
    EXPECT_FALSE(checked_sum_ns(INT64_MIN, -1, 0).has_value());
    EXPECT_FALSE(checked_sum_ns(INT64_MIN + 1, -1, -1).has_value());
    // A sum on the way that does not fit is refused even when the whole would.
    EXPECT_FALSE(checked_sum_ns(INT64_MAX, 1, -1).has_value());
}

TEST(gptp_time_util, a_time_is_stepped_to_a_time_or_none)
{
    EXPECT_EQ(stepped_time_ns(1000, 5).value_or(-1), 1005);
    EXPECT_EQ(stepped_time_ns(1000, -1000).value_or(-1), 0);
    EXPECT_EQ(stepped_time_ns(0, TIME_LIMIT_NS - 1).value_or(-1), TIME_LIMIT_NS - 1);
    EXPECT_FALSE(stepped_time_ns(std::nullopt, 5).has_value());
    EXPECT_FALSE(stepped_time_ns(1000, -1001).has_value());
    EXPECT_FALSE(stepped_time_ns(1, TIME_LIMIT_NS - 1).has_value());
    EXPECT_FALSE(stepped_time_ns(1000, INT64_MAX).has_value());
    EXPECT_FALSE(stepped_time_ns(1000, INT64_MIN).has_value());
    EXPECT_FALSE(stepped_time_ns(-1000, INT64_MIN).has_value());
}

// A preciseOriginTimestamp with a second or more of nanoseconds, or at 2^62 ns or later, is no time. The Follow_Up
// that carries it leaves the Sync waiting, and a Follow_Up with a time still pairs with it.
TEST(md_sync_receive, a_follow_up_whose_time_is_no_time_is_as_if_it_had_not_come)
{
    constexpr std::uint64_t LATEST_SECONDS = (std::uint64_t{1} << 48U) - 1;
    auto const gm = gm_port_identity();
    for (Timestamp const& bad :
         {Timestamp(2, 1'000'000'000U),
          Timestamp(2, 0xFFFF'FFFFU),
          Timestamp(4611686018U, 0),
          Timestamp(9223372037U, 0),
          Timestamp(LATEST_SECONDS, 0)}) {
        MDSyncReceive rx{};
        rx.on_sync(sync_with_correction(7, 0, gm), 1000);
        EXPECT_FALSE(rx.on_follow_up(follow_up_with(7, bad, 0, gm), {}).has_value());
        EXPECT_TRUE(rx.has_pending_sync());
        EXPECT_EQ(static_cast<int>(rx.state()), static_cast<int>(MDSyncReceive::State::WaitingForFollowUp));
        auto const ind = rx.on_follow_up(follow_up_with(7, latest_time(), 0, gm), {});
        EXPECT_TRUE(ind.has_value());
        EXPECT_FALSE(rx.has_pending_sync());
    }
}

// The two correctionFields are summed before they are scaled. A pair whose sum does not fit 64 bits has no
// correction: the Follow_Up leaves the Sync waiting.
TEST(md_sync_receive, corrections_whose_sum_does_not_fit_are_as_if_the_follow_up_had_not_come)
{
    struct Case
    {
        int64_t sync_raw;
        int64_t follow_up_raw;
    };
    auto const gm = gm_port_identity();
    for (Case const& bad :
         {Case{INT64_MAX, 0x10000},
          Case{INT64_MAX, 1},
          Case{INT64_MIN, -1},
          Case{INT64_MAX, INT64_MAX},
          Case{INT64_MIN, INT64_MIN}}) {
        MDSyncReceive rx{};
        rx.on_sync(sync_with_correction(9, bad.sync_raw, gm), 1000);
        EXPECT_FALSE(rx.on_follow_up(follow_up_with(9, Timestamp(100, 0), bad.follow_up_raw, gm), {}).has_value());
        EXPECT_TRUE(rx.has_pending_sync());
        auto const ind = rx.on_follow_up(follow_up_with(9, Timestamp(100, 0), 0, gm), {});
        EXPECT_TRUE(ind.has_value());
    }
    // The widest sums that fit are taken, scaled to nanoseconds.
    for (Case const& good : {Case{INT64_MAX, 0}, Case{INT64_MIN, 0}, Case{INT64_MAX, INT64_MIN}, Case{0x30000, 0x20000}}) {
        MDSyncReceive rx{};
        rx.on_sync(sync_with_correction(9, good.sync_raw, gm), 1000);
        auto const ind = rx.on_follow_up(follow_up_with(9, Timestamp(100, 0), good.follow_up_raw, gm), {});
        EXPECT_TRUE(ind.has_value());
        EXPECT_EQ(ind->correction_field_ns, (good.sync_raw + good.follow_up_raw) >> 16);
    }
}

// A pair off the wire whose master time cannot be formed does nothing: no step, no frequency change, no observer
// call, and the port does not synchronize on it. The next pair with a time synchronizes the port as usual.
TEST(gptp_slave_port, a_pair_whose_master_time_cannot_be_formed_changes_nothing)
{
    WirePair const bad_pairs[] = {
        wire_pair(1, 0, Timestamp(9223372037U, 0), 0),         // seconds x 1e9 is past 64 bits
        wire_pair(2, 0, Timestamp(4611686018U, 0), 0),         // the first that is no time
        wire_pair(3, 0, Timestamp(2, 1'000'000'000U), 0),      // a second of nanoseconds
        wire_pair(4, INT64_MAX, Timestamp(2, 0), 0x10000),     // the corrections' sum is past 64 bits
        wire_pair(5, 0, latest_time(), int64_t{1} << 46),      // time + correction is no time
        wire_pair(6, 0, latest_time(), 0),                     // time + link delay is no time
        wire_pair(7, -(int64_t{1} << 46), Timestamp(0, 0), 0)  // before time 0
    };
    SoftwareOps sw;
    auto cfg = GptpConfig::avnu_automotive_slave_defaults();
    cfg.pdelay_mode = PdelayMode::Disabled;
    cfg.manual_peer_delay_ns = 500'000'000;
    GptpSlavePort port{cfg, sw.make_ops()};
    TestClock clock;
    port.start(clock.now, true);

    int sync_updates = 0;
    int anchors = 0;
    Observer obs{};
    obs.on_sync_update = [&](int64_t, double) { ++sync_updates; };
    obs.on_anchor_update = [&](int64_t, int64_t, int64_t, double) { ++anchors; };
    (void)port.subscribe(obs);

    for (WirePair const& pair : bad_pairs) {
        auto const at = clock.advance(std::chrono::milliseconds(125));
        sw.current_time_ns += 125'000'000LL;
        port.receive_frame(std::span<uint8_t const>(pair.sync), sw.current_time_ns, at);
        port.receive_frame(std::span<uint8_t const>(pair.follow_up), 0, at);
        EXPECT_EQ(sync_updates, 0);
        EXPECT_EQ(anchors, 0);
        EXPECT_EQ(sw.phase_jump_count, 0);
        EXPECT_EQ(sw.freq_adjust_count, 0);
        EXPECT_FALSE(port.is_synchronized());
        EXPECT_EQ(port.last_master_offset_ns(), 0);
    }

    auto const at = clock.advance(std::chrono::milliseconds(125));
    sw.current_time_ns += 125'000'000LL;
    WirePair const good = wire_pair(8, 0, Timestamp(3, 0), 0);
    port.receive_frame(std::span<uint8_t const>(good.sync), sw.current_time_ns, at);
    port.receive_frame(std::span<uint8_t const>(good.follow_up), 0, at);
    EXPECT_EQ(sync_updates, 1);
    EXPECT_EQ(anchors, 1);
    EXPECT_TRUE(port.is_synchronized());
}

TEST_MAIN(statusbar_gptp, gptp_slave_port_test)
