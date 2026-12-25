// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_gptp_slave_reference.hpp"

#include "statusbar/gptp/gptp_slave_session.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/udptun/udptun_session_helpers.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <poll.h>

#include <chrono>
#include <memory>
#include <system_error>

namespace statusbar::udptun {

namespace {

class GptpSlaveReference final : public TimeReference
{
  public:
    explicit GptpSlaveReference(GptpSlaveReferenceSettings const& settings)
        : slave_{settings.slave}
        , window_{settings.stable_samples, static_cast<int64_t>(settings.stable_rate_ppm * 1'000'000.0), settings.stable_offset_ns}
    {}

    [[nodiscard]] auto start() -> bool { return slave_.start(); }

    [[nodiscard]] auto name() const noexcept -> std::string_view override { return GPTP_SLAVE_REFERENCE_NAME; }

    /// The bridge's offset-only line, with the line's own worst-case error.
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime override
    {
        return line_(raw);
    }

    /// Reads what the slave's sockets hold, runs the slave's timers, and
    /// gives the warm-up window the bridge's latest anchor. Nothing once
    /// the slave is stopped.
    void service(realtime::MonotonicRawClock::time_point /*raw*/) noexcept override
    {
        if (stopped_) {
            return;
        }
        // The slave's protocol timers run on its own steady clock.
        auto const now = std::chrono::steady_clock::now();
        dispatch_ready(now);
        slave_.tick(now);
        follow_warm_up();
    }

    [[nodiscard]] auto ready() const noexcept -> bool override { return warmed_up_; }

    /// The quality of the line wire() stamps with. It is refreshed at each
    /// Sync and coasts in between and through a loss, drifting at the whole
    /// rate offset once Syncs stop.
    [[nodiscard]] auto quality() const noexcept -> TimeReferenceQuality override
    {
        return {
            .link = slave_.bridge().gptp_offset_line().load().quality,
            .has_link = true,
            .tracks_utc = false,
            .line_overruns = slave_.bridge().rated_buffer_overruns()};
    }

    [[nodiscard]] auto wait_on() const noexcept -> std::span<int const> override { return slave_.poll_fds(); }

    void stop() noexcept override
    {
        slave_.stop();
        stopped_ = true;
    }

    /// The bridge's rated line.
    [[nodiscard]] auto timer_line() const noexcept -> TimerLine const* override { return &slave_.bridge().gptp_line(); }

  private:
    using PollFds = sg14::inplace_vector<pollfd, 4>;

    /// Hands the slave each of its sockets that has something to read now.
    void dispatch_ready(std::chrono::steady_clock::time_point const now) noexcept
    {
        PollFds fds{};
        for (int const fd : slave_.poll_fds()) {
            (void)fds.try_push_back(pollfd{.fd = fd, .events = POLLIN, .revents = 0});
        }
        if (::poll(fds.data(), fds.size(), /*timeout_ms*/ 0) <= 0) {
            return;
        }
        for (pollfd const& each : fds) {
            if ((each.revents & POLLIN) != 0) {
                slave_.dispatch(each.fd, now);
            }
        }
    }

    /// Once the slave is synchronized, each new anchor of the bridge goes to
    /// the window until the window finds it stable.
    void follow_warm_up() noexcept
    {
        if (warmed_up_ || !slave_.synced()) {
            return;
        }
        auto const& bridge = slave_.bridge();
        warmed_up_ = window_.add(bridge.last_anchor_gptp_ns(), bridge.rate_offset_ppt(), bridge.offset());
    }

    gptp::SlaveSession slave_;
    WireClock::Line line_{make_gptp_slave_line(slave_.bridge())};
    BridgeStabilityWindow window_;
    bool warmed_up_{false};
    bool stopped_{false};
};

[[nodiscard]] auto make_gptp_slave_reference(GptpSlaveReferenceSettings const& settings)
    -> StatusValue<std::unique_ptr<TimeReference>>
{
    if (!settings.slave.bridge) {
        logging::console().error("gptp: the slave session must keep its bridge: the udptun wire timeline is read through it");
        return std::unexpected{std::make_error_code(std::errc::invalid_argument)};
    }
    auto reference = std::make_unique<GptpSlaveReference>(settings);
    if (!reference->start()) {
        return std::unexpected{std::make_error_code(std::errc::io_error)};
    }
    return reference;
}

}  // namespace

void offer_gptp_slave_reference(TimeReferenceMenu& menu, GptpSlaveReferenceSettings const& settings)
{
    menu.offer(GPTP_SLAVE_REFERENCE_NAME, [&settings]() { return make_gptp_slave_reference(settings); });
}

}  // namespace statusbar::udptun
