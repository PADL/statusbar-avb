// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_ptp4l_reference.hpp"

#include "statusbar/logging/logging.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <chrono>
#include <memory>
#include <utility>

namespace statusbar::udptun {

namespace {

class Ptp4lReference final : public TimeReference
{
  public:
    explicit Ptp4lReference(ptpclient::PtpAppContext context) noexcept
        : context_{std::move(context)}
    {}

    [[nodiscard]] auto name() const noexcept -> std::string_view override { return PTP4L_REFERENCE_NAME; }

    /// The bridge's PHC line, with the line's own worst-case error.
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime override
    {
        return line_(raw);
    }

    /// Nothing: the bridge's own thread samples the PHC.
    void service(realtime::MonotonicRawClock::time_point /*raw*/) noexcept override {}

    [[nodiscard]] auto ready() const noexcept -> bool override { return true; }

    [[nodiscard]] auto quality() const noexcept -> TimeReferenceQuality override
    {
        return {
            .link = context_.bridge->phc_line().load().quality,
            .has_link = true,
            .tracks_utc = false,
            .line_overruns = context_.bridge->regression_buffer_overruns()};
    }

    [[nodiscard]] auto wait_on() const noexcept -> std::span<int const> override { return {}; }

    void stop() noexcept override {}

    [[nodiscard]] auto timer_line() const noexcept -> TimerLine const* override { return &context_.bridge->phc_line(); }

  private:
    ptpclient::PtpAppContext context_;
    WireClock::Line line_{make_ptp4l_line(*context_.bridge)};
};

/// Makes the reference, waiting for the bridge to be healthy. The wait is
/// measured from here and compared with the limit. Once it has passed, the
/// setup is told the program is shutting down, so it returns its error and
/// does not fall back to the system clock.
[[nodiscard]] auto make_ptp4l_reference(Ptp4lReferenceSettings const& settings) -> StatusValue<std::unique_ptr<TimeReference>>
{
    ptpclient::PtpAppConfig app = settings.app;
    auto const started = std::chrono::steady_clock::now();
    auto context = ptpclient::setup_ptp_app_with_fallback(app, [started, limit = settings.healthy_within]() noexcept {
        return (std::chrono::steady_clock::now() - started) >= limit;
    });
    if (!context) {
        logging::console().error("ptp4l: setup_ptp_app_with_fallback failed: {}", logging::embed<48>(context.error().message()));
        return std::unexpected{context.error()};
    }
    return std::make_unique<Ptp4lReference>(std::move(*context));
}

}  // namespace

void offer_ptp4l_reference(TimeReferenceMenu& menu, Ptp4lReferenceSettings const& settings)
{
    menu.offer(PTP4L_REFERENCE_NAME, [&settings]() { return make_ptp4l_reference(settings); });
}

}  // namespace statusbar::udptun
