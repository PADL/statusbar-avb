#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

//
// SlaveSession — reusable gPTP slave wiring for Linux tools.
//
// Owns the raw socket, PHC fd (HW path) or SoftClock (SW path),
// GptpClockOps, GptpSlavePort, and GptpTimeBridge. Exposes a single
// poll FD plus a dispatch entrypoint for callers that integrate the
// slave into their own poll() loop.
//
// SlaveSession owns all verbose gPTP stderr output (mode banner,
// per-sync line, peer-delay line, end-of-run summary) when
// cfg_.verbose is true. Composing tools (gptp_slave_linux_tool,
// owlm_tool) just construct + start + run loop + stop.
//

#if defined(__linux__)

#    include "statusbar/gptp/gptp_clock_ops.hpp"
#    include "statusbar/gptp/gptp_clock_ops_linux.hpp"
#    include "statusbar/gptp/gptp_config.hpp"
#    include "statusbar/gptp/gptp_linux_socket.hpp"
#    include "statusbar/gptp/gptp_slave_port.hpp"
#    include "statusbar/gptp/gptp_slave_session_config.hpp"
#    include "statusbar/gptp/gptp_soft_clock.hpp"
#    include "statusbar/gptp/gptp_time_bridge.hpp"
#    include "statusbar/ieee/ieee.hpp"
#    include "statusbar/sm/sm.hpp"

#    include <array>
#    include <atomic>
#    include <cstdint>
#    include <ctime>
#    include <memory>
#    include <span>
#    include <string>

namespace statusbar::gptp {

class SlaveSession
{
  public:
    explicit SlaveSession(SlaveSessionConfig cfg);
    ~SlaveSession();

    SlaveSession(SlaveSession const&) = delete;
    auto operator=(SlaveSession const&) -> SlaveSession& = delete;
    SlaveSession(SlaveSession&&) = delete;
    auto operator=(SlaveSession&&) -> SlaveSession& = delete;

    /// Open sockets, enable timestamping, start the slave port.
    /// Returns false on any setup failure (logs to stderr).
    [[nodiscard]] auto start() -> bool;

    /// Poll FDs the caller should add to its poll() set.
    [[nodiscard]] auto poll_fds() const -> std::span<int const>;

    /// Returns true if `fd` is one of ours.
    [[nodiscard]] auto owns_fd(int fd) const -> bool;

    /// Called by the caller when poll() reports POLLIN on `fd`.
    /// No-op if the fd is not ours.
    void dispatch(int fd, sm::TimePoint now);

    /// Called once per loop iteration after dispatch (drives port.tick()).
    void tick(sm::TimePoint now);

    /// Stop the port, refresh the bridge offset, print end-of-run summary.
    void stop();

    /// Bridge accessor for tools that need timestamp domain conversion.
    [[nodiscard]] auto bridge() noexcept -> GptpTimeBridge& { return bridge_; }
    [[nodiscard]] auto bridge() const noexcept -> GptpTimeBridge const& { return bridge_; }

    /// gPTP iface MAC, valid after start() returns true.
    [[nodiscard]] auto local_mac() const noexcept -> ieee::Eui48 { return mac_; }

    /// True once the gPTP slave has reached the LOCKED sync state at
    /// least once and has not since reverted to LOST. Updated by the
    /// session's internal observer; readable lock-free from any thread.
    /// Composing tools (owlm_tool) gate their TX/RX on this state.
    [[nodiscard]] auto synced() const noexcept -> bool { return is_synced_.load(std::memory_order_relaxed); }

  private:
    /// A receive stamp @p rx_ns as the port takes it: through the soft
    /// clock in software timestamping and PHC passthrough, else as it came.
    /// A stamp of 0 (none taken) stays 0.
    [[nodiscard]] auto corrected_rx_ns(int64_t rx_ns) const noexcept -> int64_t;

    // start(), step by step: the interface, the timestamping mode, the port,
    // its observers, then running.
    [[nodiscard]] auto start_on_socket() -> bool;
    [[nodiscard]] auto start_on_interface() -> bool;
    [[nodiscard]] auto start_port() -> bool;
    [[nodiscard]] auto start_observing(Observer obs) -> bool;
    [[nodiscard]] auto start_with_updates(Observer obs, bool verbose, bool show_bridge) -> bool;
    [[nodiscard]] auto start_running() -> bool;

    /// A different grandmaster is a different timeline: tell the bridge,
    /// with the time source the new one announces.
    void follow_grandmaster();

    SlaveSessionConfig cfg_;
    int raw_fd_{-1};
    int phc_fd_{-1};
    SoftClock soft_clock_{};
    GptpClockOps ops_{};
    ieee::Eui48 mac_{};
    int if_index_{-1};
    std::array<int, 1> poll_fd_storage_{-1};
    std::unique_ptr<GptpSlavePort> port_;
    GptpTimeBridge bridge_{};
    std::array<uint8_t, 1500> payload_buf_{};
    std::atomic<bool> is_synced_{false};
    uint64_t grandmaster_id_{0};
};

}  // namespace statusbar::gptp

#endif  // __linux__
