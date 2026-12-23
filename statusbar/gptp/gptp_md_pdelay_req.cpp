// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/gptp/gptp_md_pdelay_req.hpp"

#include "statusbar/gptp/gptp_time_util.hpp"

namespace statusbar::gptp {

namespace {

/// A peer's timestamp in nanoseconds; none when it is no time: a second or more of nanoseconds, or past
/// 2^62 ns, where the difference of two could overflow.
[[nodiscard]] auto peer_time_ns(Timestamp const& ts) noexcept -> std::optional<int64_t>
{
    constexpr uint64_t MAX_SECONDS = (uint64_t{1} << 62U) / 1'000'000'000U;
    if ((ts.nanos() >= 1'000'000'000U) || (ts.seconds() >= MAX_SECONDS)) {
        return std::nullopt;
    }
    return ts_to_ns(ts);
}

}  // namespace

void MDPdelayReq::enable() noexcept
{
    state_ = State::Initial;
    next_sequence_id_ = 1;
    reset_in_flight();
    previous_completed_.reset();
    neighbor_rate_ratio_ = 1.0;
    lost_responses_ = 0;
    as_capable_ = false;
}

void MDPdelayReq::disable() noexcept
{
    state_ = State::NotEnabled;
    reset_in_flight();
    as_capable_ = false;
}

auto MDPdelayReq::pdelay_interval_timer_expired() noexcept -> std::optional<uint16_t>
{
    if (state_ == State::NotEnabled) {
        return std::nullopt;
    }
    // A stale in-flight exchange means we missed something; treat
    // that as a lost response before starting the next one.
    if (state_ == State::WaitingForPdelayResp || state_ == State::WaitingForPdelayRespFollowUp) {
        complete_exchange_failure();
    }
    reset_in_flight();
    in_flight_.sequence_id = next_sequence_id_++;
    state_ = State::WaitingForPdelayResp;
    return in_flight_.sequence_id;
}

void MDPdelayReq::on_pdelay_req_tx_timestamp(uint16_t sequence_id, int64_t tx_ts_local_ns) noexcept
{
    if (state_ == State::NotEnabled) {
        return;
    }
    if (sequence_id != in_flight_.sequence_id) {
        return;  // stale TX timestamp — ignore
    }
    in_flight_.ex.t1_req_tx_local_ns = tx_ts_local_ns;
    in_flight_.have_t1 = true;
}

auto MDPdelayReq::awaits(State const state, uint16_t const sequence_id) const noexcept -> bool
{
    // Another sequence id is likely stale, or the peer misbehaving.
    return (state_ == state) && (sequence_id == in_flight_.sequence_id);
}

void MDPdelayReq::on_pdelay_resp(PdelayRespMessage const& msg, int64_t rx_ts_local_ns) noexcept
{
    if (!awaits(State::WaitingForPdelayResp, msg.header.sequence_id)) {
        return;
    }
    if (auto const t2 = peer_time_ns(msg.request_receipt_timestamp)) {
        in_flight_.ex.t2_req_rx_peer_ns = *t2;
        in_flight_.have_t2 = true;
        in_flight_.ex.t4_resp_rx_local_ns = rx_ts_local_ns;
        in_flight_.have_t4 = true;
        state_ = State::WaitingForPdelayRespFollowUp;
    }
}

auto MDPdelayReq::on_pdelay_resp_follow_up(PdelayRespFollowUpMessage const& msg) noexcept -> std::optional<MDPdelayMeasurement>
{
    if (!awaits(State::WaitingForPdelayRespFollowUp, msg.header.sequence_id)) {
        return std::nullopt;
    }
    auto const t3 = peer_time_ns(msg.response_origin_timestamp);
    auto const have_all_timestamps = in_flight_.have_t1 && in_flight_.have_t2 && t3.has_value() && in_flight_.have_t4;
    if (!have_all_timestamps) {
        // Missing a timestamp — can't compute; fail the exchange.
        complete_exchange_failure();
        return std::nullopt;
    }
    in_flight_.ex.t3_resp_tx_peer_ns = *t3;
    return measure_in_flight();
}

auto MDPdelayReq::measure_in_flight() noexcept -> std::optional<MDPdelayMeasurement>
{
    double const rate_ratio = rate_ratio_with_in_flight();
    int64_t const link_delay = compute_link_delay_ns(in_flight_.ex, rate_ratio);
    if (!is_link_delay(link_delay)) {
        complete_exchange_stray();
        return std::nullopt;
    }
    neighbor_rate_ratio_ = rate_ratio;
    previous_completed_ = in_flight_.ex;
    return complete_exchange_measured(link_delay);
}

auto MDPdelayReq::complete_exchange_measured(int64_t const link_delay_ns) noexcept -> MDPdelayMeasurement
{
    MDPdelayMeasurement const meas{
        .sequence_id = in_flight_.sequence_id,
        .mean_link_delay_ns = link_delay_ns,
        .neighbor_rate_ratio = neighbor_rate_ratio_,
        .exchange = in_flight_.ex,
    };
    complete_exchange_success();
    return meas;
}

auto MDPdelayReq::rate_ratio_with_in_flight() const noexcept -> double
{
    if (!previous_completed_.has_value()) {
        return neighbor_rate_ratio_;
    }
    double const ratio = compute_neighbor_rate_ratio(*previous_completed_, in_flight_.ex);
    bool const possible = clamp_rate_ratio_ppm(ratio, config_.max_rate_ratio_ppm) == ratio;
    return possible ? ratio : neighbor_rate_ratio_;
}

auto MDPdelayReq::is_link_delay(int64_t const link_delay_ns) const noexcept -> bool
{
    int64_t const most = config_.neighbor_prop_delay_threshold_ns;
    return (link_delay_ns >= config_.min_neighbor_prop_delay_ns) && ((most == 0) || (link_delay_ns <= most));
}

void MDPdelayReq::complete_exchange_stray() noexcept
{
    PdelayExchange const stray = in_flight_.ex;
    complete_exchange_failure();
    if (lost_responses_ >= config_.lost_response_threshold) {
        previous_completed_ = stray;
    }
}

void MDPdelayReq::on_pdelay_resp_receipt_timeout() noexcept
{
    if (state_ != State::WaitingForPdelayResp) {
        return;
    }
    complete_exchange_failure();
}

void MDPdelayReq::on_pdelay_resp_follow_up_receipt_timeout() noexcept
{
    if (state_ != State::WaitingForPdelayRespFollowUp) {
        return;
    }
    complete_exchange_failure();
}

void MDPdelayReq::reset_in_flight() noexcept
{
    in_flight_ = InFlight{};
}

void MDPdelayReq::complete_exchange_success() noexcept
{
    lost_responses_ = 0;
    as_capable_ = true;
    state_ = State::WaitingForPdelayIntervalTimer;
    reset_in_flight();
}

void MDPdelayReq::complete_exchange_failure() noexcept
{
    if (lost_responses_ < UINT16_MAX) {
        ++lost_responses_;
    }
    if (lost_responses_ >= config_.lost_response_threshold) {
        as_capable_ = false;
    }
    state_ = State::WaitingForPdelayIntervalTimer;
    reset_in_flight();
}

}  // namespace statusbar::gptp
