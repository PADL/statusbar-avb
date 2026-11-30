// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient_interface.hpp"

#include "statusbar/test/test.hpp"

#include <cerrno>
#include <map>
#include <memory>
#include <string>
#include <system_error>

using namespace statusbar;
using namespace statusbar::ptpclient;

namespace {

/// The devices a fake system has: by path, the time a read gives and the error it fails with once removed.
struct FakeSystem
{
    std::map<std::string, int64_t, std::less<>> time_of{};
    std::map<std::string, std::error_code, std::less<>> gone{};
    std::string located{"/dev/ptp0"};  ///< what a lookup of the interface answers
    std::error_code locate_error{};    ///< set: the lookup fails (the link is down)
    int lookups{0};
    int opens{0};
};

/// A device of a FakeSystem: reads its time until the system says it is gone.
class FakeDevice final : public PtpClientBase
{
  public:
    FakeDevice(FakeSystem& system, std::string path)
        : system_{&system}
        , path_{std::move(path)}
    {}
    auto open(std::string_view /*path*/) noexcept -> Status override { return success(); }
    void close() noexcept override {}
    [[nodiscard]] auto is_open() const noexcept -> bool override { return true; }
    [[nodiscard]] auto get_time_ns() const noexcept -> StatusValue<int64_t> override
    {
        if (auto const g = system_->gone.find(path_); g != system_->gone.end()) {
            return failure(g->second);
        }
        return success(system_->time_of.at(path_));
    }
    [[nodiscard]] auto device_path() const noexcept -> std::string_view override { return path_; }

  private:
    FakeSystem* system_;
    std::string path_;
};

auto client_over(FakeSystem& system) -> InterfacePtpClient
{
    return InterfacePtpClient{
        "eth0",
        [&system](std::string_view) -> StatusValue<std::string> {
            ++system.lookups;
            if (system.locate_error) {
                return failure(system.locate_error);
            }
            return success(system.located);
        },
        [&system](std::string_view const path) -> StatusValue<std::unique_ptr<PtpClientBase>> {
            ++system.opens;
            if (!system.time_of.contains(path)) {
                return failure(std::make_error_code(std::errc::no_such_file_or_directory));
            }
            return success(std::unique_ptr<PtpClientBase>(std::make_unique<FakeDevice>(system, std::string{path})));
        }};
}

auto enodev() -> std::error_code
{
    return {ENODEV, std::system_category()};
}

}  // namespace

TEST(ptpclient_interface, an_auto_device_and_a_gone_device_are_told)
{
    EXPECT_TRUE(is_auto_device("auto"));
    EXPECT_TRUE(is_auto_device(""));
    EXPECT_FALSE(is_auto_device("/dev/ptp0"));
    EXPECT_TRUE(device_is_gone(enodev()));
    EXPECT_TRUE(device_is_gone({ENXIO, std::system_category()}));
    EXPECT_TRUE(device_is_gone({EBADF, std::system_category()}));
    EXPECT_TRUE(device_is_gone(make_error_code(PtpError::device_not_open)));
    EXPECT_FALSE(device_is_gone({EINTR, std::system_category()}));
    EXPECT_FALSE(device_is_gone(make_error_code(PtpError::not_supported)));
}

TEST(ptpclient_interface, it_opens_the_clock_behind_the_interface_and_reads_it)
{
    FakeSystem system;
    system.time_of["/dev/ptp0"] = 1'000;
    auto client = client_over(system);
    EXPECT_FALSE(client.is_open());
    EXPECT_TRUE(client.open("auto").has_value());
    EXPECT_TRUE(client.is_open());
    EXPECT_EQ(client.current_device(), "/dev/ptp0");
    EXPECT_EQ(client.device_path(), "auto (eth0)");
    auto const t = client.get_time_ns();
    EXPECT_TRUE(t.has_value() && *t == 1'000);
    EXPECT_EQ(client.switches(), 0U);
}

TEST(ptpclient_interface, a_device_that_is_gone_is_replaced_by_the_one_now_behind_the_interface)
{
    // As after a link bounce on macb: /dev/ptp0 unregistered, the clock back as /dev/ptp1.
    FakeSystem system;
    system.time_of["/dev/ptp0"] = 1'000;
    auto client = client_over(system);
    int switched = 0;
    client.set_on_switched([&switched] { ++switched; });
    EXPECT_TRUE(client.open("").has_value());
    system.gone["/dev/ptp0"] = enodev();
    system.time_of["/dev/ptp1"] = 2'000;
    system.located = "/dev/ptp1";
    auto const t = client.get_time_ns();  // the failed read looks the clock up and reads the new one
    EXPECT_TRUE(t.has_value() && *t == 2'000);
    EXPECT_EQ(switched, 1);
    EXPECT_EQ(client.switches(), 1U);
    EXPECT_EQ(client.current_device(), "/dev/ptp1");
    EXPECT_EQ(client.device_path(), "auto (eth0)");
    auto const again = client.get_time_ns();
    EXPECT_TRUE(again.has_value() && *again == 2'000);
    EXPECT_EQ(switched, 1);
}

TEST(ptpclient_interface, while_the_clock_cannot_be_found_reads_fail_and_it_is_looked_up_now_and_then)
{
    FakeSystem system;
    system.time_of["/dev/ptp0"] = 1'000;
    auto client = client_over(system);
    int switched = 0;
    client.set_on_switched([&switched] { ++switched; });
    EXPECT_TRUE(client.open("eth0").has_value());
    int const lookups_at_open = system.lookups;
    system.gone["/dev/ptp0"] = enodev();
    system.locate_error = std::make_error_code(std::errc::no_such_device);  // the link is down
    int failed = 0;
    for (uint32_t i = 0; i < (2 * InterfacePtpClient::RELOCATE_EVERY_FAILURES) + 1; ++i) {
        auto const t = client.get_time_ns();
        failed += t.has_value() ? 0 : 1;
        EXPECT_TRUE(!t.has_value() && t.error() == enodev());
    }
    EXPECT_EQ(failed, static_cast<int>((2 * InterfacePtpClient::RELOCATE_EVERY_FAILURES) + 1));
    EXPECT_EQ(system.lookups - lookups_at_open, 3);  // at the 1st, the 51st and the 101st failure
    EXPECT_EQ(switched, 0);

    // The link comes back with the clock under a new number: found at the next lookup.
    system.locate_error = {};
    system.time_of["/dev/ptp1"] = 3'000;
    system.located = "/dev/ptp1";
    int reads = 0;
    while (!client.get_time_ns().has_value() && reads < static_cast<int>(InterfacePtpClient::RELOCATE_EVERY_FAILURES)) {
        ++reads;
    }
    EXPECT_EQ(switched, 1);
    EXPECT_EQ(client.current_device(), "/dev/ptp1");
}

TEST(ptpclient_interface, another_read_error_is_returned_without_a_lookup)
{
    FakeSystem system;
    system.time_of["/dev/ptp0"] = 1'000;
    auto client = client_over(system);
    EXPECT_TRUE(client.open("auto").has_value());
    int const lookups = system.lookups;
    system.gone["/dev/ptp0"] = std::error_code{EIO, std::system_category()};
    auto const t = client.get_time_ns();
    EXPECT_TRUE(!t.has_value() && t.error().value() == EIO);
    EXPECT_EQ(system.lookups, lookups);
    EXPECT_EQ(client.switches(), 0U);
}

TEST(ptpclient_interface, an_interface_without_a_clock_is_not_opened)
{
    FakeSystem system;
    system.locate_error = std::make_error_code(std::errc::no_such_device);
    auto client = client_over(system);
    auto const opened = client.open("auto");
    EXPECT_FALSE(opened.has_value());
    EXPECT_FALSE(client.is_open());
    // A read with no device looks the clock up too, and opens it once it is there.
    system.locate_error = {};
    system.time_of["/dev/ptp0"] = 5'000;
    auto const t = client.get_time_ns();
    EXPECT_TRUE(t.has_value() && *t == 5'000);
    EXPECT_TRUE(client.is_open());
}

TEST_MAIN(statusbar_ptpclient, ptpclient_interface_test)
