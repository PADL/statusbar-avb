// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient_setup.hpp"

#include "statusbar/args/args.hpp"
#include "statusbar/gptp/gptp_slave_session_config.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/toml/toml_value.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

using namespace statusbar;
using ptpclient::PtpAppConfig;

namespace {

/// A configuration after the PTP options read one integer option.
auto config_with(std::string_view const table, std::string_view const key, int64_t const value) -> PtpAppConfig
{
    PtpAppConfig config{};
    args::ArgumentSpecs specs;
    ptpclient::add_ptp_arg_specs(specs, config);
    toml::Table root;
    root.get_or_create_table(table)->set(std::string{key}, toml::Value{value});
    EXPECT_TRUE(specs.apply(root).has_value());
    return config;
}

}  // namespace

TEST(ptpclient_setup, an_int_option_is_kept_when_an_int_holds_it_and_noted_when_not)
{
    std::string_view noted{};
    EXPECT_EQ(ptpclient::ptp_option_as_int(noted, "ptp.cpu", 3), 3);
    EXPECT_EQ(ptpclient::ptp_option_as_int(noted, "ptp.cpu", -1), -1);
    EXPECT_EQ(ptpclient::ptp_option_as_int(noted, "ptp.cpu", std::numeric_limits<int>::max()), std::numeric_limits<int>::max());
    EXPECT_TRUE(noted.empty());
    // 2^32 + 3 cut to an int is core 3.
    EXPECT_EQ(ptpclient::ptp_option_as_int(noted, "ptp.cpu", 4'294'967'299), 0);
    EXPECT_TRUE(noted == "ptp.cpu");
    EXPECT_EQ(ptpclient::ptp_option_as_int(noted, "ptp.sample-hz", int64_t{std::numeric_limits<int>::min()} - 1), 0);
    EXPECT_TRUE(noted == "ptp.cpu");  // the first noted is kept
}

TEST(ptpclient_setup, a_fixed_error_is_no_more_than_the_most_a_bridge_takes)
{
    std::string_view noted{};
    EXPECT_EQ(ptpclient::ptp_fixed_error_option(noted, 80), int64_t{80});
    EXPECT_EQ(ptpclient::ptp_fixed_error_option(noted, -80), int64_t{0});
    EXPECT_EQ(ptpclient::ptp_fixed_error_option(noted, gptp::MAX_FIXED_ERROR_NS), gptp::MAX_FIXED_ERROR_NS);
    EXPECT_TRUE(noted.empty());
    EXPECT_EQ(ptpclient::ptp_fixed_error_option(noted, std::numeric_limits<int64_t>::max()), int64_t{0});
    EXPECT_TRUE(noted == "ptp.fixed_error_ns");
}

TEST(ptpclient_setup, the_options_note_the_one_outside_its_range)
{
    EXPECT_TRUE(config_with("ptp", "cpu", 2).option_out_of_range.empty());
    EXPECT_EQ(config_with("ptp", "cpu", 2).cpu_affinity, 2);
    EXPECT_TRUE(config_with("ptp", "cpu", 4'294'967'299).option_out_of_range == "ptp.cpu");
    EXPECT_TRUE(config_with("ptp", "fixed_error_ns", 80).option_out_of_range.empty());
    EXPECT_EQ(config_with("ptp", "fixed_error_ns", 80).sampling.fixed_error_ns, int64_t{80});
    auto const far = config_with("ptp", "fixed_error_ns", std::numeric_limits<int64_t>::max());
    EXPECT_TRUE(far.option_out_of_range == "ptp.fixed_error_ns");
    EXPECT_EQ(far.sampling.fixed_error_ns, int64_t{0});
}

// Nothing is opened for a configuration with an option outside its range, with the driver asked
// for or with the system clock it would fall back to.
TEST(ptpclient_setup, a_configuration_with_an_option_outside_its_range_opens_nothing)
{
    PtpAppConfig config{};
    config.verbose = false;
    config.option_out_of_range = "ptp.cpu";
    auto const opened = ptpclient::open_app_context(config);
    EXPECT_FALSE(opened.has_value());
    EXPECT_TRUE(opened.error() == std::errc::invalid_argument);

    config.driver_name = "no such driver";
    auto const fell_back = ptpclient::setup_ptp_app_with_fallback(config, [] { return false; });
    EXPECT_FALSE(fell_back.has_value());
    EXPECT_TRUE(fell_back.error() == std::errc::invalid_argument);
    EXPECT_TRUE(config.driver_name == "no such driver");  // no second try with the system clock
}

TEST_MAIN(statusbar_ptpclient, ptpclient_setup_test)
