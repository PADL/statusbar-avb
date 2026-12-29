// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StunClientLogic on made-up time with a made-up server: what it does, and
// that a recorded session replays to its end. No sockets.

#include "statusbar/stun/stun_client_logic.hpp"

#include "statusbar/replay/replay.hpp"
#include "statusbar/stun/stun_error.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::stun;
using namespace std::chrono_literals;
using Octets = std::vector<uint8_t>;

namespace {

auto test_key() -> crypto::Aes128SivKey
{
    crypto::Aes128SivKey key{};
    key.data.fill(0x33);
    return key;
}

/// Counts up for random octets, keeps what is sent, and fails a send when told to.
class FakeOutside final : public replay::Outside
{
  public:
    void random(std::span<uint8_t> const out) override { std::ranges::fill(out, ++drawn); }
    auto send(std::span<uint8_t const> const packet) -> std::error_code override
    {
        sent.emplace_back(packet.begin(), packet.end());
        return error;
    }

    uint8_t drawn{0};
    std::vector<Octets> sent{};
    std::error_code error{};
};

/// The answer to the request with transaction ID octets of @p drawn.
auto response(uint8_t const drawn, SessionState const state, uint32_t const refresh_ms) -> Octets
{
    RegisterResponseSuccess success{
        .xor_mapped_address = net::SocketAddress::ipv4_loopback(4000), .state = state, .refresh_interval_ms = refresh_ms};
    success.transaction_id.bytes.fill(drawn);
    if (state == SessionState::Paired) {
        success.peer_eui64 = ieee::Eui64{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
        success.peer_xor_mapped_address = net::SocketAddress::ipv4_loopback(4001);
    }
    Octets octets(max_message_length);
    size_t written = 0;
    EXPECT_FALSE(encode_register_response_success(success, test_key(), octets, written));
    octets.resize(written);
    return octets;
}

/// A client with its outside recorded, told everything through here.
struct Session
{
    std::optional<RegisterResponseSuccess> paired{};
    std::error_code failed{};
    ClientConfig config{
        .client_eui64 = ieee::Eui64{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11},
        .role = Role::Responder,
        .shared_key = test_key(),
        .on_paired = [this](RegisterResponseSuccess const& success) { paired = success; },
        .on_failure = [this](std::error_code const error) { failed = error; },
        .initial_rto_ms = 20,
        .max_retransmits = 2,
        .waiting_poll_interval_ms = 100};
    replay::Recording recording{replay::Recording::create(65'536).value()};
    FakeOutside fake{};
    replay::RecordedOutside outside{fake, recording};
    StunClientLogic logic{config, outside};

    Session() { outside.configured(encode_client_settings(config)); }

    void tick(std::chrono::nanoseconds const now)
    {
        outside.ticked(now);
        logic.tick(now);
    }
    void arrived(std::chrono::nanoseconds const now, Octets const& datagram)
    {
        outside.arrived(now, datagram);
        logic.arrived(datagram, now);
    }
};

/// The first difference in words, "complete", or "cut short".
auto replayed(replay::Recording const& recording, crypto::Aes128SivKey const& key, int64_t const extra_rto_ms = 0) -> std::string
{
    replay::Replay replay{recording};
    replay::ReplayedOutside outside{replay};
    auto config = decode_client_settings(replay.configuration(), key).value();
    config.initial_rto_ms += extra_rto_ms;
    StunClientLogic logic{config, outside};
    replay::run(replay, logic);
    if (replay.difference()) {
        return replay.difference()->to_string();
    }
    return replay.is_complete() ? "complete" : "cut short";
}

/// When there was an entry of @p kind.
auto times_of(replay::Recording const& recording, replay::EntryKind const kind) -> std::vector<std::chrono::nanoseconds>
{
    std::vector<std::chrono::nanoseconds> times;
    size_t offset = replay::Recording::first_offset();
    while (auto const entry = recording.entry_at(offset)) {
        if (entry->kind == kind) {
            times.push_back(entry->time);
        }
        offset = replay::Recording::offset_after(offset, *entry);
    }
    return times;
}

/// Start, a lost request, a wait for the peer, the pairing, a refresh, and datagrams of no use.
void run_to_pairing(Session& session)
{
    session.tick(1ms);
    session.tick(10ms);
    session.tick(21ms);                                             // the first request was lost: again after 20 ms
    session.arrived(25ms, response(1, SessionState::Paired, 500));  // the answer to the lost one, too late
    session.arrived(30ms, response(2, SessionState::Waiting, 1000));
    session.tick(100ms);
    session.tick(121ms);  // 100 ms after the last request, sooner than the server's second
    session.arrived(125ms, Octets{1, 2, 3});
    session.arrived(130ms, response(3, SessionState::Paired, 500));
    session.tick(620ms);
    session.tick(621ms);  // a refresh, half a second after the last request
}

}  // namespace

TEST(stun_client_logic, a_session_is_paired_and_kept_alive)
{
    Session session;
    run_to_pairing(session);
    EXPECT_EQ(session.fake.sent.size(), 4U);
    EXPECT_TRUE(session.paired.has_value());
    EXPECT_FALSE(session.logic.finished());
    EXPECT_TRUE(session.logic.state() == ClientDef::State::Registering);
}

TEST(stun_client_logic, a_server_that_never_answers_ends_the_session)
{
    Session session;
    for (auto now = 0ms; now < 200ms; now += 1ms) {
        session.tick(now);
    }
    // The third wait, of 80 ms, is the last.
    EXPECT_TRUE((times_of(session.recording, replay::EntryKind::sent) == std::vector<std::chrono::nanoseconds>{0ms, 20ms, 60ms}));
    EXPECT_TRUE((times_of(session.recording, replay::EntryKind::concluded) == std::vector<std::chrono::nanoseconds>{141ms}));
    EXPECT_TRUE(session.logic.finished());
    EXPECT_TRUE(session.failed == make_error_code(StunError::SessionExpired));
}

TEST(stun_client_logic, a_send_that_fails_ends_the_session_with_its_error)
{
    Session session;
    session.fake.error = std::error_code{ENETUNREACH, std::generic_category()};
    session.tick(1ms);
    EXPECT_TRUE(session.logic.finished());
    EXPECT_TRUE(session.failed == session.fake.error);
    EXPECT_EQ(replayed(session.recording, test_key()), "complete");
}

TEST(stun_client_logic_replay, a_recorded_session_replays_to_its_end)
{
    Session session;
    run_to_pairing(session);
    EXPECT_FALSE(session.recording.full());
    EXPECT_TRUE((times_of(session.recording, replay::EntryKind::concluded) == std::vector<std::chrono::nanoseconds>{130ms}));
    EXPECT_EQ(replayed(session.recording, test_key()), "complete");
}

TEST(stun_client_logic_replay, a_session_that_failed_replays_to_its_end)
{
    Session session;
    for (auto now = 0ms; now < 200ms; now += 1ms) {
        session.tick(now);
    }
    EXPECT_EQ(replayed(session.recording, test_key()), "complete");
}

TEST(stun_client_logic_replay, a_client_that_waits_longer_is_found_at_the_first_retransmission)
{
    Session session;
    run_to_pairing(session);
    EXPECT_EQ(
        replayed(session.recording, test_key(), 1), "entry 8 at 21000000 ns: recorded a transition, and the logic did nothing");
}

TEST(stun_client_logic_replay, the_wrong_key_is_found_at_the_first_request)
{
    Session session;
    run_to_pairing(session);
    auto key = test_key();
    key.data[0] ^= 1U;
    EXPECT_TRUE(replayed(session.recording, key).starts_with("entry 4 at 1000000 ns: recorded a packet sent"));
}

TEST(stun_client_logic_replay, the_key_is_not_in_a_recording)
{
    Session session;
    run_to_pairing(session);
    auto const key = test_key();
    EXPECT_TRUE(std::ranges::search(session.recording.octets(), std::span{key.data}.first(8)).empty());
}

TEST(stun_client_settings, settings_come_back_as_they_were)
{
    ClientConfig config{
        .client_eui64 = ieee::Eui64{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08},
        .role = Role::Responder,
        .initial_rto_ms = 250,
        .max_retransmits = 7,
        .waiting_poll_interval_ms = 900};
    config.session_id.bytes.fill(0x5A);
    auto const back = decode_client_settings(encode_client_settings(config), test_key()).value();
    EXPECT_TRUE(back.session_id == config.session_id);
    EXPECT_EQ(back.client_eui64.to_uint64(), config.client_eui64.to_uint64());
    EXPECT_TRUE(back.role == Role::Responder);
    EXPECT_EQ(back.initial_rto_ms, 250);
    EXPECT_EQ(back.max_retransmits, 7);
    EXPECT_EQ(back.waiting_poll_interval_ms, 900U);
    EXPECT_TRUE(back.shared_key.data == test_key().data);
}

TEST(stun_client_settings, settings_no_client_can_run_with_are_refused)
{
    auto const refused = [](ClientConfig const& config) {
        auto const settings = decode_client_settings(encode_client_settings(config), test_key());
        return (!settings) && (settings.error() == make_error_code(StunError::InvalidRecording));
    };
    EXPECT_FALSE(refused({.initial_rto_ms = 3'600'000, .max_retransmits = 20}));
    EXPECT_TRUE(refused({.initial_rto_ms = 3'600'001, .max_retransmits = 2}));
    EXPECT_TRUE(refused({.initial_rto_ms = 0, .max_retransmits = 2}));
    EXPECT_TRUE(refused({.initial_rto_ms = (int64_t{1} << 32) + 5, .max_retransmits = 2}));
    EXPECT_TRUE(refused({.initial_rto_ms = 20, .max_retransmits = 21}));
    EXPECT_TRUE(refused({.role = static_cast<Role>(2), .initial_rto_ms = 20, .max_retransmits = 2}));
    EXPECT_FALSE(decode_client_settings(Octets(36), test_key()).has_value());
    auto const valid = encode_client_settings({.initial_rto_ms = 20, .max_retransmits = 2});
    Octets longer(valid.begin(), valid.end());
    EXPECT_TRUE(decode_client_settings(longer, test_key()).has_value());
    longer.push_back(0);
    EXPECT_FALSE(decode_client_settings(longer, test_key()).has_value());
}

TEST_MAIN(statusbar_stun, stun_client_logic_test)
