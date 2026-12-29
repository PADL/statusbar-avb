// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/stun/stun_client_replay.hpp"

#include "statusbar/stun/stun_error.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <span>
#include <system_error>

using namespace statusbar;
using namespace statusbar::stun;
using namespace std::chrono_literals;

namespace {

auto test_key() -> crypto::Aes128SivKey
{
    crypto::Aes128SivKey key{};
    key.data.fill(0x5A);
    return key;
}

/// Random octets that count up, and a network that takes every packet or refuses every one.
class FakeOutside final : public replay::Outside
{
  public:
    explicit FakeOutside(std::error_code const error)
        : error_{error}
    {}

    void random(std::span<uint8_t> const out) override
    {
        for (auto& octet : out) {
            octet = ++last_;
        }
    }

    [[nodiscard]] auto send(std::span<uint8_t const>) -> std::error_code override { return error_; }

  private:
    std::error_code error_;
    uint8_t last_{0};
};

/// A client that is never answered, or whose requests cannot be sent.
auto recorded_failure(std::error_code const send_error) -> replay::Recording
{
    auto recording = replay::Recording::create(65'536).value();
    FakeOutside fake{send_error};
    replay::RecordedOutside outside{fake, recording};
    ClientConfig const config{.shared_key = test_key(), .initial_rto_ms = 20, .max_retransmits = 2};
    outside.configured(encode_client_settings(config));
    StunClientLogic logic{config, outside};
    for (auto now = 0ms; now < 200ms; now += 1ms) {
        outside.ticked(now);
        logic.tick(now);
    }
    return recording;
}

}  // namespace

TEST(stun_client_replay, a_failed_session_fails_again_with_the_same_error)
{
    std::error_code failed{};
    auto const outcome = replay_client_session(
        recorded_failure({}), {.shared_key = test_key(), .on_failure = [&](std::error_code ec) { failed = ec; }});
    EXPECT_TRUE(outcome.has_value());
    EXPECT_TRUE(outcome->complete);
    EXPECT_FALSE(outcome->difference.has_value());
    EXPECT_TRUE(outcome->state == ClientDef::State::Failed);
    EXPECT_TRUE(failed == make_error_code(StunError::SessionExpired));
}

TEST(stun_client_replay, the_error_of_a_send_is_told_again)
{
    std::error_code const unreachable{ENETUNREACH, std::generic_category()};
    std::error_code failed{};
    auto const outcome = replay_client_session(
        recorded_failure(unreachable), {.shared_key = test_key(), .on_failure = [&](std::error_code ec) { failed = ec; }});
    EXPECT_TRUE(outcome->complete);
    EXPECT_EQ(failed.value(), ENETUNREACH);
}

TEST(stun_client_replay, another_key_is_a_difference)
{
    auto const outcome = replay_client_session(recorded_failure({}), {});
    EXPECT_TRUE(outcome.has_value());
    EXPECT_FALSE(outcome->complete);
    EXPECT_TRUE(outcome->difference->recorded.kind == replay::EntryKind::sent);
}

TEST(stun_client_replay, a_recording_without_a_client_is_refused)
{
    auto recording = replay::Recording::create(4096).value();
    EXPECT_TRUE(replay_client_session(recording, {}).error() == make_error_code(StunError::InvalidRecording));
    EXPECT_TRUE(recording.add(replay::EntryKind::configuration, 0ns, std::array<uint8_t, 3>{1, 2, 3}));
    EXPECT_TRUE(replay_client_session(recording, {}).error() == make_error_code(StunError::InvalidRecording));
}

TEST_MAIN(statusbar_stun, stun_client_replay_test)
