#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// A PTP client that reads the PHC behind a network interface, and follows it when the device is replaced.
///
/// The number of a NIC's /dev/ptpN is not fixed: a driver that registers its clock when the link comes up (macb on the
/// Raspberry Pi 5 does) takes the clock away when the link goes down and registers a new one, under the next free
/// number, when it comes back. A client that opened /dev/ptp0 by name keeps a descriptor of a device that is gone:
/// every read fails, and /dev/ptp0 no longer exists to open again. ptp4l looks the clock up from the interface and
/// switches; this client does the same.
///
/// It finds the device with `locate` (the interface's ETHTOOL_GET_TS_INFO phc_index, net::phc::phc_index) and opens
/// it with `open_device` (a LinuxPtpClient). A read that fails because the device is gone (ENODEV, ENXIO, EBADF), or
/// that has no device, looks the clock up again: at the first failure, then every RELOCATE_EVERY_FAILURES failures,
/// so a link that stays down costs one lookup a few times a second at the bridge's sample rate. When a device is
/// opened again `on_switched` is called, before the read from it is returned: a PtpTimeBridge resets its epoch there
/// (make_app_context does so), as the new device's time need not continue the old one's. Other read errors are
/// returned as they are.
///
/// get_time_ns() changes which device is held. It is called from one thread at a time, as a PtpTimeBridge's sampler
/// does; device_path() and switches() may be read from any thread.

#include "statusbar/ptpclient/ptpclient_base.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/status/status.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::ptpclient {

/// The value of ptp.device that asks for the interface's own clock.
inline constexpr std::string_view DEVICE_AUTO = "auto";

/// Whether @p device_path asks for the interface's own clock: "auto" or empty.
[[nodiscard]] constexpr auto is_auto_device(std::string_view const device_path) noexcept -> bool
{
    return device_path.empty() || device_path == DEVICE_AUTO;
}

/// Whether a read error says the device itself is gone (unregistered, or never there), so looking the clock up again
/// can help: ENODEV, ENXIO, EBADF, and PtpError::device_not_open.
[[nodiscard]] auto device_is_gone(std::error_code const& error) noexcept -> bool;

class InterfacePtpClient final : public PtpClientBase
{
  public:
    /// The path of the clock behind an interface, or why there is none.
    using LocateFn = statusbar::sg14::inplace_function<StatusValue<std::string>(std::string_view interface_name), 64>;
    /// A client opened at a device path.
    using OpenFn = statusbar::sg14::inplace_function<StatusValue<std::unique_ptr<PtpClientBase>>(std::string_view path), 64>;
    /// Called on the reading thread when another device is opened, before its first reading is returned.
    using SwitchedFn = statusbar::sg14::inplace_function<void(), 64>;

    /// Failed reads between two lookups while the device stays gone.
    static constexpr uint32_t RELOCATE_EVERY_FAILURES = 50;

    /// A client for @p interface_name with these lookup and open functions (a test's fakes, or system_locate() and
    /// system_open() through make_interface_client()). Nothing is opened until open().
    InterfacePtpClient(std::string interface_name, LocateFn locate, OpenFn open_device);

    /// Look the interface's clock up and open it. @p interface_name replaces the interface given at construction
    /// unless it is empty or "auto".
    [[nodiscard]] auto open(std::string_view interface_name) noexcept -> Status override;
    void close() noexcept override;
    [[nodiscard]] auto is_open() const noexcept -> bool override { return device_ != nullptr; }
    [[nodiscard]] auto get_time_ns() const noexcept -> StatusValue<int64_t> override;
    /// "auto (<interface>)": stable for the client's life, whichever device it holds.
    [[nodiscard]] auto device_path() const noexcept -> std::string_view override { return label_; }

    void set_on_switched(SwitchedFn on_switched) { on_switched_ = std::move(on_switched); }

    [[nodiscard]] auto interface_name() const noexcept -> std::string_view { return interface_name_; }
    /// The device path held now; the reading thread's, as get_time_ns() changes it.
    [[nodiscard]] auto current_device() const noexcept -> std::string_view { return current_path_; }
    /// How many times another device was opened after the first.
    [[nodiscard]] auto switches() const noexcept -> uint32_t { return switches_.load(std::memory_order_relaxed); }

  private:
    /// Look the clock up and open it; true when a device is held after.
    auto relocate() const noexcept -> bool;
    /// Look the interface's clock up, open it and hold it.
    auto open_located() const noexcept -> Status;
    /// Hold @p device, opened at @p path, in place of the one held.
    void hold(std::unique_ptr<PtpClientBase> device, std::string_view path) const noexcept;
    /// What a failed read does: look the clock up when it is due, and read the new device.
    auto after_failure(std::error_code error) const noexcept -> StatusValue<int64_t>;

    std::string interface_name_;
    std::string label_;
    LocateFn locate_;
    OpenFn open_device_;
    SwitchedFn on_switched_{};
    mutable std::unique_ptr<PtpClientBase> device_{};
    mutable std::string current_path_{};
    mutable uint32_t failures_{0};
    mutable std::atomic<uint32_t> switches_{0};
};

#if defined(__linux__)
/// The /dev/ptpN behind @p interface_name (net::phc::phc_index): no_such_device for an interface without one.
[[nodiscard]] auto system_locate(std::string_view interface_name) -> StatusValue<std::string>;
/// A LinuxPtpClient opened at @p path.
[[nodiscard]] auto system_open(std::string_view path) -> StatusValue<std::unique_ptr<PtpClientBase>>;
/// An InterfacePtpClient over system_locate() and system_open(), opened.
[[nodiscard]] auto make_interface_client(std::string_view interface_name) -> StatusValue<std::unique_ptr<PtpClientBase>>;
#endif

}  // namespace statusbar::ptpclient
