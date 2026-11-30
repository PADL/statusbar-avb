// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient_interface.hpp"

#if defined(__linux__)
#    include "statusbar/net/net_phc.hpp"
#    include "statusbar/ptpclient/ptpclient_linuxptp.hpp"
#endif

#include <cerrno>
#include <utility>

namespace statusbar::ptpclient {

auto device_is_gone(std::error_code const& error) noexcept -> bool
{
    if (error == make_error_code(PtpError::device_not_open)) {
        return true;
    }
    bool const system = error.category() == std::system_category() || error.category() == std::generic_category();
    return system && (error.value() == ENODEV || error.value() == ENXIO || error.value() == EBADF);
}

InterfacePtpClient::InterfacePtpClient(std::string interface_name, LocateFn locate, OpenFn open_device)
    : interface_name_{std::move(interface_name)}
    , label_{"auto (" + interface_name_ + ")"}
    , locate_{std::move(locate)}
    , open_device_{std::move(open_device)}
{}

auto InterfacePtpClient::open(std::string_view const interface_name) noexcept -> Status
{
    if (!is_auto_device(interface_name)) {
        interface_name_ = std::string{interface_name};
        label_ = "auto (" + interface_name_ + ")";
    }
    close();
    return open_located();
}

auto InterfacePtpClient::open_located() const noexcept -> Status
{
    auto const path = locate_(interface_name_);
    if (!path) {
        return failure(path.error());
    }
    auto opened = open_device_(*path);
    if (!opened) {
        return failure(opened.error());
    }
    hold(std::move(*opened), *path);
    return success();
}

void InterfacePtpClient::hold(std::unique_ptr<PtpClientBase> device, std::string_view const path) const noexcept
{
    device_ = std::move(device);
    current_path_ = std::string{path};
    failures_ = 0;
}

void InterfacePtpClient::close() noexcept
{
    device_.reset();
    current_path_.clear();
}

auto InterfacePtpClient::get_time_ns() const noexcept -> StatusValue<int64_t>
{
    if (device_ == nullptr) {
        return after_failure(make_error_code(PtpError::device_not_open));
    }
    auto reading = device_->get_time_ns();
    if (reading) {
        failures_ = 0;
        return reading;
    }
    return device_is_gone(reading.error()) ? after_failure(reading.error()) : reading;
}

auto InterfacePtpClient::after_failure(std::error_code const error) const noexcept -> StatusValue<int64_t>
{
    bool const due = failures_ % RELOCATE_EVERY_FAILURES == 0;
    ++failures_;
    if (!due || !relocate()) {
        return failure(error);
    }
    if (on_switched_) {
        on_switched_();
    }
    return device_->get_time_ns();
}

auto InterfacePtpClient::relocate() const noexcept -> bool
{
    if (!open_located()) {
        return false;
    }
    switches_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

#if defined(__linux__)

auto system_locate(std::string_view const interface_name) -> StatusValue<std::string>
{
    auto const index = net::phc::phc_index(interface_name);
    if (!index) {
        return failure(index.error());
    }
    if (!index->has_value()) {
        return failure(std::make_error_code(std::errc::no_such_device));
    }
    return success(net::phc::phc_device_path(**index));
}

auto system_open(std::string_view const path) -> StatusValue<std::unique_ptr<PtpClientBase>>
{
    auto client = std::make_unique<LinuxPtpClient>();
    if (auto const status = client->open(path); !status) {
        return failure(status.error());
    }
    return success(std::unique_ptr<PtpClientBase>(std::move(client)));
}

auto make_interface_client(std::string_view const interface_name) -> StatusValue<std::unique_ptr<PtpClientBase>>
{
    auto client = std::make_unique<InterfacePtpClient>(
        std::string{interface_name},
        [](std::string_view const name) { return system_locate(name); },
        [](std::string_view const path) { return system_open(path); });
    if (auto const status = client->open(interface_name); !status) {
        return failure(status.error());
    }
    return success(std::unique_ptr<PtpClientBase>(std::move(client)));
}

#endif

}  // namespace statusbar::ptpclient
