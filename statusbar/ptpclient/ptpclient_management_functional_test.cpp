// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// PtpManagementClient against a stand-in ptp4l. They are functional tests
// because they open real sockets: each client binds a UNIX datagram socket,
// and the stand-in is another at a path in a temporary directory. The time is
// told to the client, so none of them waits. Linux only, as the client is.

#include "statusbar/ptpclient/ptpclient_management.hpp"
#include "statusbar/ptpclient/ptpclient_management_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <sys/socket.h>
#include <sys/un.h>

using namespace statusbar;
using namespace statusbar::ptpclient;
using namespace statusbar::ptpclient::management_test_support;

#if defined(__linux__)

namespace {

/// A fresh directory for a client's socket (and a stand-in ptp4l's).
auto socket_dir(char const* name) -> std::filesystem::path
{
    auto const dir = std::filesystem::temp_directory_path() / std::format("ptpmgmt-{}-{}", name, ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

/// The address @p fd is bound to.
auto bound_address(int const fd) -> std::pair<sockaddr_un, socklen_t>
{
    sockaddr_un address{};
    socklen_t length = sizeof(address);
    EXPECT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length), 0);
    return {address, length};
}

/// A message the stand-in received: its managementId, action and transportSpecific.
struct Received
{
    uint16_t id;
    ManagementAction action;
    uint8_t transport_specific;
};

/// A stand-in for ptp4l: a datagram socket at `dir`/ptp4l that records requests and answers the
/// last sender, as ptp4l's uds transport does.
struct Ptp4l
{
    explicit Ptp4l(std::filesystem::path const& dir)
        : path{(dir / "ptp4l").string()}
        , fd{::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0)}
    {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path.data(), path.size());
        EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)), 0);
    }
    Ptp4l(Ptp4l const&) = delete;
    auto operator=(Ptp4l const&) -> Ptp4l& = delete;
    ~Ptp4l() { ::close(fd); }

    /// Every request since the last drain.
    auto drain() -> std::vector<Received>
    {
        std::vector<Received> seen;
        for (;;) {
            std::array<uint8_t, 256> in{};
            sockaddr_un sender{};
            socklen_t sender_length = sizeof(sender);
            ssize_t const n = ::recvfrom(fd, in.data(), in.size(), 0, reinterpret_cast<sockaddr*>(&sender), &sender_length);
            if (n <= 0) {
                return seen;
            }
            from = sender;
            from_length = sender_length;
            auto const message = parse_management_message(std::span<uint8_t const>{in.data(), static_cast<size_t>(n)});
            EXPECT_TRUE(message.has_value());
            if (message) {
                seen.push_back(Received{message->management_id, message->action, message->transport_specific});
            }
            if (auto const* const asked = message ? std::get_if<SubscribeEventsNp>(&message->data) : nullptr) {
                subscription = *asked;
            }
        }
    }

    /// Answer the last sender with @p bytes.
    void answer(std::span<uint8_t const> const bytes) const
    {
        EXPECT_EQ(
            ::sendto(fd, bytes.data(), bytes.size(), 0, reinterpret_cast<sockaddr const*>(&from), from_length),
            static_cast<ssize_t>(bytes.size()));
    }

    std::string path;
    int fd;
    std::optional<SubscribeEventsNp> subscription;  ///< the last SUBSCRIBE_EVENTS_NP a client sent
    sockaddr_un from{};
    socklen_t from_length{0};
};

auto count(std::vector<Received> const& seen, uint16_t const id, ManagementAction const action) -> int64_t
{
    return std::ranges::count_if(seen, [&](Received const& r) { return (r.id == id) && (r.action == action); });
}

/// The subscription a client holds once ptp4l answers its SET or GET.
auto held_subscription(uint16_t const duration_s, bool const cmlds = false) -> std::vector<uint8_t>
{
    SubscribeEventsNp held{.duration_s = duration_s};
    held.add(ManagementEvent::port_state);
    held.add(ManagementEvent::parent_data_set);
    if (cmlds) {
        held.add(ManagementEvent::cmlds);
    }
    auto const data = encode(held);
    return response(management_id::subscribe_events_np, {data.begin(), data.end()});
}

constexpr int64_t SECOND = 1'000'000'000;

/// A TIME_STATUS_NP notification whose master offset is @p offset_ns.
auto time_status_message(int64_t const offset_ns) -> std::vector<uint8_t>
{
    std::vector<uint8_t> data(TimeStatusNp::SIZE);
    for (size_t i = 0; i < 8; ++i) {
        data[i] = static_cast<uint8_t>(static_cast<uint64_t>(offset_ns) >> (56 - (8 * i)));
    }
    return response(management_id::time_status_np, data);
}

}  // namespace

// Each client autobinds an abstract address of its own (Linux), so two in one process never
// share a reply address
TEST(ptp_management, two_clients_in_a_process_have_their_own_addresses)
{
    auto const dir = socket_dir("autobind");
    PtpManagementConfig const config{.uds_address = (dir / "ptp4l").string()};
    auto a = PtpManagementClient::create(config, [](PtpManagementState const&) {});
    auto b = PtpManagementClient::create(config, [](PtpManagementState const&) {});
    EXPECT_TRUE(a.has_value() && b.has_value());
    if ((!a) || (!b)) {
        return;
    }
    auto const [address_a, length_a] = bound_address((*a)->fd());
    auto const [address_b, length_b] = bound_address((*b)->fd());
    EXPECT_TRUE((length_a > offsetof(sockaddr_un, sun_path)) && (address_a.sun_path[0] == '\0'));  // abstract
    EXPECT_TRUE((length_b > offsetof(sockaddr_un, sun_path)) && (address_b.sun_path[0] == '\0'));
    EXPECT_FALSE((length_a == length_b) && (std::memcmp(&address_a, &address_b, length_a) == 0));
    EXPECT_TRUE(std::filesystem::is_empty(dir));
    std::filesystem::remove_all(dir);
}

TEST(ptp_management, create_validates_its_configuration)
{
    auto const listener = [](PtpManagementState const&) {};
    EXPECT_FALSE(PtpManagementClient::create(PtpManagementConfig{.uds_address = "relative/ptp4l"}, listener).has_value());
    EXPECT_FALSE(PtpManagementClient::create(PtpManagementConfig{.uds_address = ""}, listener).has_value());
    EXPECT_FALSE(
        PtpManagementClient::create(PtpManagementConfig{.uds_address = std::string("/tmp/a\0b", 8)}, listener).has_value());
    EXPECT_FALSE(
        PtpManagementClient::create(PtpManagementConfig{.uds_address = "/" + std::string(200, 'x')}, listener).has_value());
    EXPECT_FALSE(PtpManagementClient::create(PtpManagementConfig{.poll_period_ns = 0}, listener).has_value());
    EXPECT_FALSE(PtpManagementClient::create(PtpManagementConfig{.retry_period_ns = 0}, listener).has_value());
    EXPECT_FALSE(PtpManagementClient::create(PtpManagementConfig{.subscription_duration_s = 2}, listener).has_value());
    EXPECT_FALSE(PtpManagementClient::create(PtpManagementConfig{.subscription_duration_s = 65535}, listener).has_value());
}

// Unreachable, the client probes in both transportSpecific values; the first answer fetches every
// data set once and subscribes, after which only what ptp4l never notifies is polled
TEST(ptp_management, client_probes_then_fetches_once_and_polls_only_the_unnotified)
{
    auto const dir = socket_dir("fetch");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState seen{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .subscription_duration_s = 60}, [&](PtpManagementState const& state) {
            ++calls;
            seen = state;
        });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.tick(0);
    auto probes = ptp4l.drain();
    EXPECT_EQ(probes.size(), size_t{2});
    EXPECT_TRUE((probes.size() == 2) && (probes[0].transport_specific == 0) && (probes[1].transport_specific == 1));
    c.tick(SECOND / 2);
    EXPECT_TRUE(ptp4l.drain().empty());  // the next probe waits for retry_period_ns

    // ptp4l (a gPTP port, transportSpecific 1, minor version 1) answers the second probe.
    auto parent = response(management_id::parent_data_set, parent_data(GM), 0, 1);
    parent[1] = 0x12;
    ptp4l.answer(parent);
    c.on_ready(SECOND / 2 + 1);
    EXPECT_TRUE((seen.status == PtpManagementStatus::locked) && (seen.grandmaster == GM));
    auto const fetch = ptp4l.drain();
    EXPECT_EQ(count(fetch, management_id::parent_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(fetch, management_id::current_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(fetch, management_id::time_properties_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(fetch, management_id::default_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(fetch, management_id::subscribe_events_np, ManagementAction::set), 1);
    EXPECT_TRUE(std::ranges::all_of(fetch, [](Received const& r) { return r.transport_specific == 1; }));

    // Subscribed: a poll asks only for what ptp4l notifies no change of, DEFAULT_DATA_SET and TIME_PROPERTIES_DATA_SET.
    c.handle(held_subscription(6), SECOND);
    EXPECT_TRUE(c.state().subscribed);
    c.tick(SECOND * 5 / 2);
    EXPECT_TRUE(ptp4l.drain().empty());  // one poll period after the fetch is not yet over
    c.tick(3 * SECOND);
    auto const poll = ptp4l.drain();
    EXPECT_EQ(poll.size(), size_t{2});
    EXPECT_EQ(count(poll, management_id::default_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(poll, management_id::time_properties_data_set, ManagementAction::get), 1);
    EXPECT_EQ(calls, 2);  // locked, then subscribed
    client->reset();
    std::filesystem::remove_all(dir);
}

// Notifications: a port state change and a new parent arrive as RESPONSEs; a new parent fetches
// what ptp4l notifies nothing for, and TIME_STATUS_NP is kept without a report
TEST(ptp_management, client_receives_notifications)
{
    auto const dir = socket_dir("notify");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"}, [&](PtpManagementState const& state) {
            ++calls;
            last = state;
        });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 11);
    c.handle(PORT_RESPONSE, 12);
    EXPECT_TRUE(last.port_state == PortState::master);
    (void)ptp4l.drain();
    int const before = calls;

    auto slave = port_data(2, int64_t{74} * 65536);
    slave[10] = 0x09;
    c.handle(response(management_id::port_data_set, slave), 20);
    EXPECT_EQ(calls, before + 1);
    EXPECT_TRUE(last.port_state == PortState::slave);

    ieee::Eui64 const other{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x65, 0x43, 0x21};
    c.handle(response(management_id::parent_data_set, parent_data(other)), 30);
    EXPECT_TRUE(last.grandmaster == other);
    auto const refetch = ptp4l.drain();
    EXPECT_EQ(count(refetch, management_id::current_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(refetch, management_id::time_properties_data_set, ManagementAction::get), 1);
    int const after = calls;
    c.handle(response(management_id::time_status_np, std::vector<uint8_t>(TimeStatusNp::SIZE)), 40);
    EXPECT_EQ(calls, after);
    EXPECT_TRUE(c.state().time_status.has_value());
    client->reset();
    std::filesystem::remove_all(dir);
}

// With a servo stability rule the client subscribes to time_sync and reports the servo settled once the rule's
// number of clock updates in a row are within its offset; a settled servo is unsettled only by an update beyond the
// unsettle bound, and by a new parent or grandmaster. Its own grandmaster after a followed one is not settled.
TEST(ptp_management, client_follows_servo_stability_from_time_sync)
{
    auto const dir = socket_dir("servo");
    Ptp4l ptp4l{dir};
    std::vector<std::optional<bool>> reported;
    auto client = PtpManagementClient::create(
        PtpManagementConfig{
            .uds_address = ptp4l.path,
            .servo_stability = ServoStability{.offset_ns = 1'000, .updates = 3, .unsettle_offset_ns = 20'000}},
        [&](PtpManagementState const& state) { reported.push_back(state.servo_stable); });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);  // following GM
    (void)ptp4l.drain();
    EXPECT_TRUE(ptp4l.subscription && ptp4l.subscription->has(ManagementEvent::time_sync));
    EXPECT_TRUE(c.state().servo_stable == false);
    size_t const before = reported.size();
    c.handle(time_status_message(-900), 20);
    c.handle(time_status_message(1'000), 21);
    EXPECT_EQ(reported.size(), before);  // two of three: unsettled still, nothing to report
    c.handle(time_status_message(40), 22);
    EXPECT_TRUE(reported.size() == before + 1 && reported.back() == true);
    c.handle(time_status_message(1'200), 23);  // a settled servo's outlier, inside the unsettle bound
    EXPECT_TRUE(reported.size() == before + 1 && c.state().servo_stable == true);
    c.handle(time_status_message(-50'000), 24);  // a step-sized offset
    EXPECT_TRUE(reported.back() == false);
    c.handle(time_status_message(5), 25);
    c.handle(time_status_message(5), 26);
    c.handle(time_status_message(5), 27);
    EXPECT_TRUE(reported.back() == true);
    auto via_other_port = std::vector<uint8_t>(PARENT_RESPONSE.begin() + 54, PARENT_RESPONSE.end());
    via_other_port[9] ^= 0x01U;  // parentPortIdentity's portNumber: the same grandmaster through another parent
    c.handle(response(management_id::parent_data_set, via_other_port), 28);
    EXPECT_TRUE(reported.back() == false);
    c.handle(time_status_message(5), 29);
    c.handle(time_status_message(5), 30);
    c.handle(time_status_message(5), 31);
    EXPECT_TRUE(reported.back() == true);
    ieee::Eui64 const other{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x65, 0x43, 0x21};
    c.handle(response(management_id::parent_data_set, parent_data(other)), 32);  // a new grandmaster: the servo again
    EXPECT_TRUE(reported.back() == false);
    ieee::Eui64 const own{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0xAA, 0xBB, 0xCC};
    c.handle(response(management_id::parent_data_set, parent_data(own)), 40);  // its own, after following one
    EXPECT_TRUE(c.state().status == PtpManagementStatus::no_grandmaster && c.state().servo_stable == false);
    client->reset();
    std::filesystem::remove_all(dir);
}

// Each TIME_STATUS_NP is told to the time status listener as it is handled, in order, repeats included, where the state
// keeps only the latest and its listener hears nothing of it
TEST(ptp_management, each_time_sync_notification_is_told_to_its_listener)
{
    auto const dir = socket_dir("time-status");
    Ptp4l ptp4l{dir};
    size_t reports = 0;
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .servo_stability = ServoStability{.offset_ns = 1'000, .updates = 3}},
        [&reports](PtpManagementState const&) { ++reports; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    std::vector<int64_t> told;
    c.set_time_status_listener([&told](TimeStatusNp const& status) { told.push_back(status.master_offset_ns); });
    c.handle(PARENT_RESPONSE, 10);
    size_t const before = reports;
    for (int64_t const offset : {-5'000, -5'000, 300'000, 40}) {
        c.handle(time_status_message(offset), 20);
    }
    EXPECT_TRUE((told == std::vector<int64_t>{-5'000, -5'000, 300'000, 40}));
    EXPECT_TRUE(c.state().time_status && c.state().time_status->master_offset_ns == 40);
    EXPECT_EQ(reports, before);  // the servo never settled: nothing else changed
    c.set_time_status_listener({});
    c.handle(time_status_message(7), 21);
    EXPECT_EQ(told.size(), size_t{4});
    client->reset();
    std::filesystem::remove_all(dir);
}

// A ptp4l that has been its own grandmaster since it was found reads settled (nothing steers its clock); once it hears
// a grandmaster it reads unsettled until the servo settles, so a LISTENING -> MASTER -> SLAVE re-lock opens nothing early.
TEST(ptp_management, an_own_grandmaster_is_settled_only_until_another_is_followed)
{
    auto const dir = socket_dir("servo-own");
    Ptp4l ptp4l{dir};
    std::vector<std::optional<bool>> reported;
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .servo_stability = ServoStability{.offset_ns = 1'000, .updates = 2}},
        [&](PtpManagementState const& state) { reported.push_back(state.servo_stable); });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    ieee::Eui64 const own{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0xAA, 0xBB, 0xCC};
    c.handle(response(management_id::parent_data_set, parent_data(own)), 10);  // LISTENING, then MASTER: its own
    EXPECT_TRUE(c.state().status == PtpManagementStatus::no_grandmaster && c.state().servo_stable == true);
    c.handle(PARENT_RESPONSE, 20);  // a grandmaster's Announce received: UNCALIBRATED, then SLAVE at the servo's first lock
    EXPECT_TRUE(reported.back() == false);
    c.handle(time_status_message(10), 21);
    c.handle(time_status_message(10), 22);
    EXPECT_TRUE(reported.back() == true);
    client->reset();
    std::filesystem::remove_all(dir);
}

// A zero offset disables the rule, as linuxptp's servo_offset_threshold: nothing of it is subscribed or reported, and
// no rule is the default. A negative offset, no updates or an unsettle bound under the offset is refused.
TEST(ptp_management, a_zero_servo_offset_follows_nothing)
{
    auto const dir = socket_dir("servo-off");
    Ptp4l ptp4l{dir};
    for (auto const& rule : {ServoStability{}, ServoStability{.offset_ns = 0, .updates = 0}}) {
        ptp4l.subscription.reset();
        auto plain = PtpManagementClient::create(
            PtpManagementConfig{.uds_address = ptp4l.path, .servo_stability = rule}, [](PtpManagementState const&) {});
        EXPECT_TRUE(plain.has_value());
        if (plain) {
            (*plain)->handle(PARENT_RESPONSE, 10);
            (void)ptp4l.drain();
            (*plain)->handle(time_status_message(0), 20);
            EXPECT_TRUE(ptp4l.subscription && !ptp4l.subscription->has(ManagementEvent::time_sync));
            EXPECT_FALSE((*plain)->state().servo_stable.has_value());
        }
    }
    for (auto const& rule :
         {ServoStability{.offset_ns = -1},
          ServoStability{.offset_ns = 1'000, .updates = 0},
          ServoStability{.offset_ns = 1'000, .unsettle_offset_ns = 999}}) {
        EXPECT_FALSE(PtpManagementClient::create(
                         PtpManagementConfig{.uds_address = ptp4l.path, .servo_stability = rule}, [](PtpManagementState const&) {})
                         .has_value());
    }
    std::filesystem::remove_all(dir);
}

// The followed port: PORT_PROPERTIES_NP names it, its PORT_DATA_SET gives the peer delay to the ns
TEST(ptp_management, client_follows_the_named_port_s_peer_delay)
{
    auto const dir = socket_dir("port");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"}, [&](PtpManagementState const& state) {
            ++calls;
            last = state;
        });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    EXPECT_EQ(calls, 1);
    c.handle(PORT_RESPONSE, 20);  // before PORT_PROPERTIES_NP names the port: its state only
    EXPECT_FALSE(c.state().peer_mean_path_delay_ns.has_value());
    EXPECT_EQ(calls, 2);
    c.handle(response(management_id::port_properties_np, port_properties(1, "ens4")), 30);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 31);
    EXPECT_TRUE((c.state().port == gptp::SourcePortIdentity{BRIDGE, 2}));
    c.handle(response(management_id::port_data_set, port_data(1, int64_t{900} * 65536)), 40);  // ens4's: its state only
    EXPECT_EQ(calls, 3);
    EXPECT_FALSE(c.state().peer_mean_path_delay_ns.has_value());
    c.handle(PORT_RESPONSE, 41);
    EXPECT_EQ(calls, 4);
    EXPECT_EQ(last.peer_mean_path_delay_ns.value_or(0), int64_t{74});
    EXPECT_TRUE(last.delay_mechanism == DelayMechanism::p2p);
    c.handle(response(management_id::port_data_set, port_data(2, int64_t{74} * 65536 + 100)), 50);
    EXPECT_EQ(calls, 4);  // the same delay to the ns
    c.handle(response(management_id::port_data_set, port_data(2, int64_t{77} * 65536)), 60);
    EXPECT_EQ(last.peer_mean_path_delay_ns.value_or(0), int64_t{77});
    client->reset();
    std::filesystem::remove_all(dir);
}

// Every port's state is kept, followed port or not, and reported: a port moving SLAVE to UNCALIBRATED
// (linuxptp's servo jump) is a report, and clock_synchronized() follows it
TEST(ptp_management, client_keeps_every_port_s_state)
{
    auto const dir = socket_dir("states");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState last{};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [&](PtpManagementState const& state) {
        ++calls;
        last = state;
    });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    EXPECT_EQ(count(ptp4l.drain(), management_id::port_data_set, ManagementAction::get), 1);
    auto slave = port_data(1, 0);
    slave[10] = static_cast<uint8_t>(PortState::slave);
    c.handle(response(management_id::port_data_set, slave), 20);
    c.handle(response(management_id::port_data_set, port_data(2, 0)), 21);
    EXPECT_TRUE((last.port_states[0] == PortState::slave) && (last.port_states[1] == PortState::master));
    EXPECT_FALSE(last.port_state.has_value());  // no port followed
    EXPECT_TRUE(clock_synchronized(last));
    int const before = calls;
    slave[10] = static_cast<uint8_t>(PortState::uncalibrated);
    c.handle(response(management_id::port_data_set, slave), 30);
    EXPECT_EQ(calls, before + 1);
    EXPECT_FALSE(clock_synchronized(last));
    client->reset();
    std::filesystem::remove_all(dir);
}

// Subscribed, a port's state change asks for PARENT_DATA_SET again (a linuxptp before 4.2 holds
// the bit without sending the notification); the same state again asks nothing
TEST(ptp_management, a_port_state_change_asks_for_the_parent)
{
    auto const dir = socket_dir("parent");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    c.handle(held_subscription(180), 1);
    EXPECT_TRUE(c.state().subscribed);
    auto slave = port_data(1, 0);
    slave[10] = static_cast<uint8_t>(PortState::slave);
    c.handle(response(management_id::port_data_set, slave), 2);
    (void)ptp4l.drain();
    c.handle(response(management_id::port_data_set, slave), 3);
    EXPECT_EQ(count(ptp4l.drain(), management_id::parent_data_set, ManagementAction::get), 0);
    slave[10] = static_cast<uint8_t>(PortState::uncalibrated);
    c.handle(response(management_id::port_data_set, slave), 4);
    EXPECT_EQ(count(ptp4l.drain(), management_id::parent_data_set, ManagementAction::get), 1);
    client->reset();
    std::filesystem::remove_all(dir);
}

// The renewal: GET then SET SUBSCRIBE_EVENTS_NP three times per duration; a GET answered with no
// subscription is a restarted ptp4l, so everything is fetched and the settings sent again
TEST(ptp_management, a_renewal_finding_no_subscription_fetches_again)
{
    auto const dir = socket_dir("renew");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .poll_period_ns = 10 * SECOND, .subscription_duration_s = 6},
        [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    GrandmasterSettingsNp const settings{.clock_class = 13, .clock_accuracy = 0x22};
    EXPECT_TRUE(c.set_grandmaster_settings(settings).has_value());
    EXPECT_EQ(count(ptp4l.drain(), management_id::grandmaster_settings_np, ManagementAction::set), 1);
    c.handle(PARENT_RESPONSE, 0);  // reachable: fetch, the settings again (they may have preceded ptp4l), subscription
    EXPECT_EQ(count(ptp4l.drain(), management_id::grandmaster_settings_np, ManagementAction::set), 1);
    c.handle(held_subscription(6), 1);
    EXPECT_TRUE(c.state().subscribed);

    c.handle(PARENT_RESPONSE, SECOND);
    c.tick(SECOND);
    EXPECT_TRUE(ptp4l.drain().empty());  // nothing due before 2 s
    c.handle(PARENT_RESPONSE, 2 * SECOND);
    c.tick(2 * SECOND);
    auto const renewal = ptp4l.drain();
    EXPECT_EQ(count(renewal, management_id::grandmaster_settings_np, ManagementAction::get), 1);  // ours given
    EXPECT_EQ(count(renewal, management_id::subscribe_events_np, ManagementAction::get), 1);
    EXPECT_EQ(count(renewal, management_id::subscribe_events_np, ManagementAction::set), 1);
    c.handle(held_subscription(4), 2 * SECOND + 1);  // still held: nothing more
    EXPECT_TRUE(ptp4l.drain().empty());

    auto const nothing = encode(SubscribeEventsNp{.duration_s = 0});
    c.handle(response(management_id::subscribe_events_np, {nothing.begin(), nothing.end()}), 2 * SECOND + 2);
    EXPECT_FALSE(c.state().subscribed);
    auto const again = ptp4l.drain();
    EXPECT_EQ(count(again, management_id::parent_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(again, management_id::grandmaster_settings_np, ManagementAction::set), 1);
    EXPECT_EQ(count(again, management_id::subscribe_events_np, ManagementAction::set), 1);
    client->reset();
    std::filesystem::remove_all(dir);
}

// Silence for two renewals is unreachable, everything learnt forgotten; with no ptp4l socket a
// send fails at once, and the probes go on
TEST(ptp_management, silence_or_a_vanished_socket_is_unreachable)
{
    auto const dir = socket_dir("silence");
    int calls = 0;
    PtpManagementState last{};
    auto ptp4l = std::make_unique<Ptp4l>(dir);
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l->path, .subscription_duration_s = 6}, [&](PtpManagementState const& state) {
            ++calls;
            last = state;
        });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    c.handle(response(management_id::time_properties_data_set, {0x00, 0x25, 0x0C, 0x20}), 1);
    EXPECT_TRUE(last.status == PtpManagementStatus::locked);
    EXPECT_TRUE(c.state().time_properties.has_value());
    c.tick(4 * SECOND);
    EXPECT_TRUE(last.status == PtpManagementStatus::locked);
    c.tick(5 * SECOND);  // no answer for more than two 2 s renewals and two polls
    EXPECT_TRUE(last.status == PtpManagementStatus::unreachable);
    EXPECT_FALSE(c.state().grandmaster.has_value() || c.state().time_properties.has_value());

    // ptp4l back, then gone: its socket refuses the next send, and the client is unreachable at once.
    c.handle(PARENT_RESPONSE, 6 * SECOND);
    EXPECT_TRUE(last.status == PtpManagementStatus::locked);
    ptp4l.reset();
    std::filesystem::remove(dir / "ptp4l");
    c.tick(9 * SECOND);  // a poll
    EXPECT_TRUE(last.status == PtpManagementStatus::unreachable);
    EXPECT_TRUE((last.error == std::errc::no_such_file_or_directory) || (last.error == std::errc::connection_refused));
    EXPECT_FALSE(c.finished());
    client->reset();
    std::filesystem::remove_all(dir);
}

namespace {

/// How many datagrams one fresh socket got into `address`'s queue before a send was refused.
auto send_until_refused(sockaddr_un const& address) -> int
{
    int const fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    int sent = 0;
    char const octet = 0;
    while ((sent < 4096) &&
           (::sendto(fd, &octet, 1, MSG_DONTWAIT, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 1)) {
        ++sent;
    }
    ::close(fd);
    return sent;
}

/// Fills the queue of the socket at `path`, so the next send to it is refused with EAGAIN. Its length is
/// net.unix.max_dgram_qlen: 10 in a new network namespace, as in a container, and often 512 on a host.
/// Fresh sockets, because one sender's own buffer fills before a long queue does; the queue is full
/// when a fresh socket's first datagram is refused.
void fill_queue(std::string const& path)
{
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.data(), path.size());
    int sockets = 0;
    while ((sockets < 64) && (send_until_refused(address) != 0)) {
        ++sockets;
    }
}

}  // namespace

// A send that meets ptp4l's full queue leaves EAGAIN as the error and ptp4l reachable. When the socket
// then goes, the client is unreachable and says why: the socket, not the queue.
TEST(ptp_management, a_vanished_socket_is_reported_over_an_earlier_full_queue)
{
    auto const dir = socket_dir("full");
    PtpManagementState last{};
    auto ptp4l = std::make_unique<Ptp4l>(dir);
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l->path, .subscription_duration_s = 6},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    fill_queue(ptp4l->path);
    c.handle(PARENT_RESPONSE, 0);  // reachable: the fetches it starts meet the full queue
    EXPECT_TRUE(last.status == PtpManagementStatus::locked);
    EXPECT_TRUE(last.error == std::errc::resource_unavailable_try_again);

    ptp4l.reset();
    std::filesystem::remove(dir / "ptp4l");
    c.tick(3 * SECOND);  // a renewal
    EXPECT_TRUE(last.status == PtpManagementStatus::unreachable);
    EXPECT_TRUE((last.error == std::errc::no_such_file_or_directory) || (last.error == std::errc::connection_refused));
    client->reset();
    std::filesystem::remove_all(dir);
}

// The grandmaster settings: acknowledged, refused, and sent again when ptp4l holds others
TEST(ptp_management, client_reports_settings_and_refusals)
{
    auto const dir = socket_dir("settings");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState last{};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [&](PtpManagementState const& state) {
        ++calls;
        last = state;
    });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    GrandmasterSettingsNp const settings{.clock_class = 13, .clock_accuracy = 0x21};
    c.handle(PARENT_RESPONSE, 0);
    EXPECT_TRUE(c.set_grandmaster_settings(settings).has_value());
    (void)ptp4l.drain();
    int const before = calls;
    auto const settings_data = encode(settings);
    c.handle(response(management_id::grandmaster_settings_np, {settings_data.begin(), settings_data.end()}), 10);
    EXPECT_EQ(calls, before + 1);
    EXPECT_TRUE(last.grandmaster_settings == settings);
    EXPECT_TRUE(ptp4l.drain().empty());
    auto const defaults = encode(GrandmasterSettingsNp{});
    c.handle(response(management_id::grandmaster_settings_np, {defaults.begin(), defaults.end()}), 20);
    EXPECT_EQ(count(ptp4l.drain(), management_id::grandmaster_settings_np, ManagementAction::set), 1);

    auto error = response(0, {});
    error.resize(48);
    error.insert(error.end(), {0x00, 0x02, 0x00, 0x08, 0x00, 0x05, 0xC0, 0x01, 0x00, 0x00, 0x00, 0x00});  // NOT_SETABLE
    error[3] = static_cast<uint8_t>(error.size());
    c.handle(error, 30);
    EXPECT_EQ(last.refused.value_or(0), uint16_t{5});
    int const refused = calls;
    error[54] = 0x20;  // a refused GET is not a refusal of ours
    error[55] = 0x02;
    c.handle(error, 40);
    EXPECT_EQ(calls, refused);
    client->reset();
    std::filesystem::remove_all(dir);
}

// A port's notification arriving first, after a silence, makes ptp4l neither reachable nor gives
// the client its transportSpecific: the next clock data set's answer does
TEST(ptp_management, a_notification_first_does_not_set_the_transport_specific)
{
    auto const dir = socket_dir("tsfirst");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(response(management_id::port_data_set, port_data(2, 0), 0, 1), 0);  // the gPTP port: 1
    EXPECT_TRUE(c.state().status == PtpManagementStatus::unreachable);
    c.handle(PARENT_RESPONSE, 1);  // the UDS port: 0
    (void)ptp4l.drain();
    c.tick(3 * SECOND);
    auto const poll = ptp4l.drain();
    EXPECT_FALSE(poll.empty());
    EXPECT_TRUE(std::ranges::all_of(poll, [](Received const& r) { return r.transport_specific == 0; }));
    client->reset();
    std::filesystem::remove_all(dir);
}

// TIME_PROPERTIES_DATA_SET answers after PARENT_DATA_SET: its change (timeTraceable, say) is reported too
TEST(ptp_management, a_change_of_time_properties_is_reported)
{
    auto const dir = socket_dir("properties");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState last{};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [&](PtpManagementState const& state) {
        ++calls;
        last = state;
    });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    int const before = calls;
    std::vector<uint8_t> const traceable{0x00, 0x25, 0x1C, 0x20};  // ptpTimescale | utcOffsetValid | timeTraceable
    c.handle(response(management_id::time_properties_data_set, traceable), 10);
    EXPECT_EQ(calls, before + 1);
    EXPECT_TRUE(last.time_properties && ((last.time_properties->flags & time_flag::time_traceable) != 0));
    c.handle(response(management_id::time_properties_data_set, traceable), 20);
    EXPECT_EQ(calls, before + 1);  // the same again: no report
    client->reset();
    std::filesystem::remove_all(dir);
}

// ptp4l's own DEFAULT_DATA_SET is kept and each change of it reported: a SET PRIORITY1 moves it with no
// notification, which is why it is polled.
TEST(ptp_management, ptp4l_s_own_data_set_is_kept_and_a_change_of_it_reported)
{
    auto const dir = socket_dir("default");
    Ptp4l ptp4l{dir};
    int calls = 0;
    PtpManagementState last{};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [&](PtpManagementState const& state) {
        ++calls;
        last = state;
    });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    EXPECT_FALSE(last.default_data_set.has_value());
    int const before = calls;
    c.handle(response(management_id::default_data_set, default_data(248, 254)), 10);
    EXPECT_EQ(calls, before + 1);
    EXPECT_TRUE(last.default_data_set.has_value());
    EXPECT_TRUE(last.default_data_set && (last.default_data_set->clock_identity == BRIDGE));
    EXPECT_TRUE(last.default_data_set && (last.default_data_set->priority1 == 248) && (last.default_data_set->priority2 == 254));
    EXPECT_TRUE(last.default_data_set && (last.default_data_set->offset_scaled_log_variance == 0xFFFF));
    c.handle(response(management_id::default_data_set, default_data(248, 254)), 20);
    EXPECT_EQ(calls, before + 1);  // the same again: no report
    c.handle(response(management_id::default_data_set, default_data(200, 254)), 30);
    EXPECT_EQ(calls, before + 2);
    EXPECT_TRUE(last.default_data_set && (last.default_data_set->priority1 == 200));
    client->reset();
    std::filesystem::remove_all(dir);
}

// ptp4l keeps one clockQuality for its settings and for its own data set, and notifies no change of the data
// set. The answer to a GRANDMASTER_SETTINGS_NP that says another clockQuality than the data set held asks for
// the data set at once, ahead of the poll; one that agrees with it, or differs in something else, asks nothing.
TEST(ptp_management, a_settings_answer_of_another_clock_quality_fetches_the_own_data_set)
{
    auto const dir = socket_dir("settings-own");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    auto const fetches_after = [&](GrandmasterSettingsNp const& settings, int64_t const now_ns) {
        auto const data = encode(settings);
        c.handle(response(management_id::grandmaster_settings_np, {data.begin(), data.end()}), now_ns);
        return count(ptp4l.drain(), management_id::default_data_set, ManagementAction::get);
    };
    c.handle(PARENT_RESPONSE, 0);
    (void)ptp4l.drain();
    // No data set held yet: the fetch under way brings it.
    EXPECT_EQ(fetches_after(GrandmasterSettingsNp{.clock_class = 13}, 10), 0);
    c.handle(response(management_id::default_data_set, default_data(248, 254)), 20);  // 248, 0xFE, 0xFFFF
    (void)ptp4l.drain();

    EXPECT_EQ(fetches_after(GrandmasterSettingsNp{}, 30), 0);
    EXPECT_EQ(fetches_after(GrandmasterSettingsNp{.current_utc_offset = 36, .time_source = 0x20}, 40), 0);
    EXPECT_EQ(fetches_after(GrandmasterSettingsNp{.clock_class = 13}, 50), 1);
    EXPECT_EQ(fetches_after(GrandmasterSettingsNp{.clock_accuracy = 0x21}, 60), 1);
    EXPECT_EQ(fetches_after(GrandmasterSettingsNp{.offset_scaled_log_variance = 0x4E5D}, 70), 1);
    client->reset();
    std::filesystem::remove_all(dir);
}

// A ptp4l that is the grandmaster itself gives its parent data set its own priorities and clockQuality, and
// notifies a change of that one. A parent data set of its own clock that says other values than the own data
// set held asks for the data set at once; the parent data set of another clock says nothing of ptp4l's own.
TEST(ptp_management, the_parent_of_a_grandmaster_ptp4l_with_other_values_fetches_the_own_data_set)
{
    auto const dir = socket_dir("parent-own");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    ieee::Eui64 const self{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0xAA, 0xBB, 0xCC};  // the clock the answers come from
    // The parent data set of ptp4l as grandmaster, as default_data(248, 254) has its own, with one octet other.
    auto const fetches_after = [&](size_t const octet, uint8_t const value, int64_t const now_ns) {
        auto data = parent_data(self);
        std::ranges::copy(std::array<uint8_t, 6>{248, 248, 0xFE, 0xFF, 0xFF, 254}, data.begin() + 18);
        data.at(octet) = value;
        c.handle(response(management_id::parent_data_set, data), now_ns);
        return count(ptp4l.drain(), management_id::default_data_set, ManagementAction::get);
    };
    (void)fetches_after(18, 248, 0);
    c.handle(response(management_id::default_data_set, default_data(248, 254)), 10);
    (void)ptp4l.drain();

    EXPECT_EQ(fetches_after(18, 248, 20), 0);   // as the own data set has it
    EXPECT_EQ(fetches_after(18, 200, 30), 1);   // grandmasterPriority1
    EXPECT_EQ(fetches_after(19, 13, 40), 1);    // clockClass
    EXPECT_EQ(fetches_after(20, 0x21, 50), 1);  // clockAccuracy
    EXPECT_EQ(fetches_after(22, 0x5D, 60), 1);  // offsetScaledLogVariance
    EXPECT_EQ(fetches_after(23, 200, 70), 1);   // grandmasterPriority2
    c.handle(PARENT_RESPONSE, 80);              // another clock is the grandmaster, of other priorities and quality
    EXPECT_EQ(count(ptp4l.drain(), management_id::default_data_set, ManagementAction::get), 0);
    client->reset();
    std::filesystem::remove_all(dir);
}

// The followed port's message intervals come with its PORT_DATA_SET, and no other port's are taken.
TEST(ptp_management, the_followed_port_s_intervals_are_kept)
{
    auto const dir = socket_dir("intervals");
    Ptp4l ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "eth1"},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    c.handle(response(management_id::port_properties_np, port_properties(2, "eth1")), 10);
    c.handle(response(management_id::port_data_set, port_data(1, 0)), 20);  // another port: not the one followed
    EXPECT_FALSE(c.state().port_intervals.has_value());
    auto other = port_data(2, 74 * 65536);
    other[20] = 0x01;                      // logAnnounceInterval 1
    other[22] = static_cast<uint8_t>(-2);  // logSyncInterval -2
    other[24] = 0x03;                      // logMinPdelayReqInterval 3
    c.handle(response(management_id::port_data_set, other), 30);
    EXPECT_TRUE(last.port_intervals.has_value());
    EXPECT_TRUE(
        last.port_intervals ==
        (PortIntervals{.log_sync_interval = -2, .log_announce_interval = 1, .log_min_pdelay_req_interval = 3}));
    client->reset();
    std::filesystem::remove_all(dir);
}

// A port's notification carries that port's transportSpecific (port.c port_management_construct),
// which the client does not adopt: it keeps the UDS port's, from its first answer
TEST(ptp_management, a_port_notification_leaves_the_transport_specific)
{
    auto const dir = socket_dir("ts");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"}, [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);  // the UDS port: transportSpecific 0
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 1);
    auto slave = port_data(2, int64_t{74} * 65536);
    slave[10] = 0x09;
    c.handle(response(management_id::port_data_set, slave, 0, 1), 2);  // the gPTP port: 1
    EXPECT_TRUE(c.state().port_state == PortState::slave);
    (void)ptp4l.drain();
    c.tick(3 * SECOND);  // a poll
    auto const poll = ptp4l.drain();
    EXPECT_FALSE(poll.empty());
    EXPECT_TRUE(std::ranges::all_of(poll, [](Received const& r) { return r.transport_specific == 0; }));
    client->reset();
    std::filesystem::remove_all(dir);
}

// On the read-only socket ptp4l refuses SUBSCRIBE_EVENTS_NP: no refusal of ours is reported, the
// status waits for PARENT_DATA_SET, and with no notifications the poll asks for it too
TEST(ptp_management, without_a_subscription_the_parent_is_polled)
{
    auto const dir = socket_dir("ro");
    Ptp4l ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .subscription_duration_s = 60},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(response(management_id::time_properties_data_set, {0x00, 0x25, 0x0C, 0x20}), 0);
    EXPECT_TRUE(c.state().status == PtpManagementStatus::unreachable);  // no grandmaster known yet
    auto error = response(0, {});
    error.resize(48);
    error.insert(error.end(), {0x00, 0x02, 0x00, 0x08, 0x00, 0x03, 0xC0, 0x03, 0x00, 0x00, 0x00, 0x00});  // NOT_SUPPORTED
    error[3] = static_cast<uint8_t>(error.size());
    c.handle(error, 1);
    EXPECT_FALSE(last.refused.has_value());
    EXPECT_FALSE(c.state().subscribed);
    c.handle(PARENT_RESPONSE, 2);
    EXPECT_TRUE(last.status == PtpManagementStatus::locked);
    (void)ptp4l.drain();
    c.tick(2 * SECOND);
    auto const poll = ptp4l.drain();
    EXPECT_EQ(count(poll, management_id::parent_data_set, ManagementAction::get), 1);
    EXPECT_EQ(count(poll, management_id::time_properties_data_set, ManagementAction::get), 1);
    client->reset();
    std::filesystem::remove_all(dir);
}

// The followed port's asCapable: CMLDS_INFO_NP is fetched once and then notified (NOTIFY_CMLDS, named by
// the header's sourcePortIdentity); another port's is not the followed one's; a state change of the
// followed port fetches it once, and DISABLED or FAULTY drops it (linuxptp keeps it then); nothing polls it
TEST(ptp_management, client_follows_the_named_port_s_as_capable_from_notifications)
{
    auto const dir = socket_dir("ascapable");
    Ptp4l ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    auto const fetch = ptp4l.drain();
    EXPECT_EQ(count(fetch, management_id::cmlds_info_np, ManagementAction::get), 1);
    c.handle(held_subscription(6, true), 11);
    EXPECT_TRUE(c.state().subscribed);  // NOTIFY_CMLDS held with the others
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 12);
    c.handle(PORT_RESPONSE, 13);
    auto const from_port = [](uint16_t const port, uint8_t const as_capable) {
        std::vector<uint8_t> data(CmldsInfoNp::SIZE);  // meanLinkDelay 0, rate ratio 0
        data.back() = as_capable;
        auto out = response(management_id::cmlds_info_np, data);
        std::array<uint8_t, 8> const bridge{0x8C, 0x1F, 0x64, 0xFF, 0xFE, 0xE8, 0x90, 0x00};  // BRIDGE
        std::copy(bridge.begin(), bridge.end(), out.begin() + 20);
        out[29] = static_cast<uint8_t>(port);
        return out;
    };
    c.handle(from_port(1, 1), 14);
    EXPECT_FALSE(last.as_capable.has_value());
    c.handle(from_port(2, 1), 15);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::capable});
    c.handle(from_port(2, 0), 16);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::not_capable});
    c.handle(from_port(2, 2), 17);  // asCapable true: always
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::always_capable});
    c.handle(from_port(2, 1), 18);
    (void)ptp4l.drain();

    // DISABLED: linuxptp keeps asCapable as it was, so the client drops it without asking.
    auto const port_in = [](PortState const state) {
        auto data = port_data(2, int64_t{74} * 65536);
        data[10] = static_cast<uint8_t>(state);
        return response(management_id::port_data_set, data);
    };
    c.handle(port_in(PortState::disabled), 20);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::not_capable});
    EXPECT_EQ(count(ptp4l.drain(), management_id::cmlds_info_np, ManagementAction::get), 0);
    c.handle(port_in(PortState::disabled), 21);   // the same state: nothing
    c.handle(port_in(PortState::listening), 22);  // another change: fetched once
    EXPECT_EQ(count(ptp4l.drain(), management_id::cmlds_info_np, ManagementAction::get), 1);
    c.tick(3 * SECOND);
    EXPECT_EQ(count(ptp4l.drain(), management_id::cmlds_info_np, ManagementAction::get), 0);
    client->reset();
    std::filesystem::remove_all(dir);
}

// Subscribed, the followed port's peer delay arrives with each CMLDS_INFO_NP (its meanLinkDelay) and its
// PORT_DATA_SET is no longer polled
TEST(ptp_management, client_follows_the_named_port_s_peer_delay_from_notifications)
{
    auto const dir = socket_dir("cmldsdelay");
    Ptp4l ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    c.handle(held_subscription(6, true), 11);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 12);
    c.handle(PORT_RESPONSE, 13);
    EXPECT_EQ(last.peer_mean_path_delay_ns.value_or(0), int64_t{74});
    std::vector<uint8_t> data(CmldsInfoNp::SIZE);
    data[5] = 0x4D;  // meanLinkDelay 77 ns
    data.back() = 1;
    auto cmlds = response(management_id::cmlds_info_np, data);
    std::array<uint8_t, 8> const bridge{0x8C, 0x1F, 0x64, 0xFF, 0xFE, 0xE8, 0x90, 0x00};  // BRIDGE
    std::copy(bridge.begin(), bridge.end(), cmlds.begin() + 20);
    cmlds[29] = 2;
    c.handle(cmlds, 14);
    EXPECT_EQ(last.peer_mean_path_delay_ns.value_or(0), int64_t{77});
    (void)ptp4l.drain();
    c.tick(3 * SECOND);
    EXPECT_EQ(count(ptp4l.drain(), management_id::port_data_set, ManagementAction::get), 0);
    client->reset();
    std::filesystem::remove_all(dir);
}

namespace {

/// A CMLDS_INFO_NP notification from port @p port of BRIDGE with @p as_capable (meanLinkDelay 0).
auto cmlds_from(uint16_t const port, uint8_t const as_capable) -> std::vector<uint8_t>
{
    std::vector<uint8_t> data(CmldsInfoNp::SIZE);
    data.back() = as_capable;
    auto out = response(management_id::cmlds_info_np, data);
    std::array<uint8_t, 8> const bridge{0x8C, 0x1F, 0x64, 0xFF, 0xFE, 0xE8, 0x90, 0x00};  // BRIDGE
    std::copy(bridge.begin(), bridge.end(), out.begin() + 20);
    out[29] = static_cast<uint8_t>(port);
    return out;
}

/// The followed port's (BRIDGE port 2) PORT_DATA_SET in @p state.
auto port_in(PortState const state) -> std::vector<uint8_t>
{
    auto data = port_data(2, int64_t{74} * 65536);
    data[10] = static_cast<uint8_t>(state);
    return response(management_id::port_data_set, data);
}

}  // namespace

// A ptp4l before 4.3 holds the cmlds bit but never sends CMLDS_INFO_NP: asCapable stays unknown, a
// fault included, and the followed port's PORT_DATA_SET is still polled for its peer delay
TEST(ptp_management, without_cmlds_notifications_as_capable_stays_unknown_and_the_port_is_polled)
{
    auto const dir = socket_dir("precmlds");
    Ptp4l ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    c.handle(held_subscription(6, true), 11);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 12);
    c.handle(PORT_RESPONSE, 13);
    c.handle(port_in(PortState::faulty), 14);
    EXPECT_FALSE(last.as_capable.has_value());
    (void)ptp4l.drain();
    c.tick(3 * SECOND);
    EXPECT_EQ(count(ptp4l.drain(), management_id::port_data_set, ManagementAction::get), 1);

    // A first CMLDS_INFO_NP (a 4.3 ptp4l): the notifications serve from now on.
    c.handle(port_in(PortState::master), 20);
    c.handle(cmlds_from(2, 1), 21);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::capable});
    (void)ptp4l.drain();
    c.tick(6 * SECOND);
    EXPECT_EQ(count(ptp4l.drain(), management_id::port_data_set, ManagementAction::get), 0);
    client->reset();
    std::filesystem::remove_all(dir);
}

// An unknown asCapable stays unknown on a FAULTY port; an answer for one carries the asCapable linuxptp kept
// from before the fault: not capable
TEST(ptp_management, a_cmlds_answer_for_a_faulty_port_is_not_capable)
{
    auto const dir = socket_dir("faulty");
    Ptp4l const ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 11);
    c.handle(port_in(PortState::faulty), 12);
    EXPECT_FALSE(last.as_capable.has_value());  // never known: not made not_capable
    c.handle(cmlds_from(2, 1), 13);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::not_capable});
    c.handle(port_in(PortState::listening), 14);
    c.handle(cmlds_from(2, 1), 15);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::capable});
    client->reset();
    std::filesystem::remove_all(dir);
}

// Without a subscription (the read-only socket) everything is polled, the followed port's CMLDS_INFO_NP too
TEST(ptp_management, without_a_subscription_the_followed_port_s_cmlds_is_polled)
{
    auto const dir = socket_dir("pollcmlds");
    Ptp4l ptp4l{dir};
    PtpManagementState last{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0"},
        [&](PtpManagementState const& state) { last = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 10);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 11);
    (void)ptp4l.drain();
    c.tick(3 * SECOND);
    auto const poll = ptp4l.drain();
    EXPECT_EQ(count(poll, management_id::cmlds_info_np, ManagementAction::get), 1);
    EXPECT_EQ(count(poll, management_id::port_data_set, ManagementAction::get), 1);
    c.handle(cmlds_from(2, 0), 20);
    EXPECT_TRUE(last.as_capable == std::optional{AsCapable::not_capable});
    client->reset();
    std::filesystem::remove_all(dir);
}

// Asked for (path_trace_period_ns), PATH_TRACE_LIST is fetched with each PARENT_DATA_SET and once a period, and its
// answer reported. A ptp4l that refuses it (a linuxptp without it) is not asked again, and the refusal is reported.
TEST(ptp_management, the_path_trace_is_polled_until_refused)
{
    auto const dir = socket_dir("path-trace");
    Ptp4l ptp4l{dir};
    PtpManagementState seen{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .subscription_duration_s = 60, .path_trace_period_ns = SECOND},
        [&](PtpManagementState const& state) { seen = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    EXPECT_EQ(count(ptp4l.drain(), management_id::path_trace_list, ManagementAction::get), 1);
    std::vector<uint8_t> const trace{
        0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x12, 0x34, 0x56, 0x00, 0x1B, 0x21, 0xFF, 0xFE, 0xAA, 0xBB, 0xCC};
    c.handle(response(management_id::path_trace_list, trace), 10);
    EXPECT_TRUE(seen.path_trace.has_value() && seen.path_trace->path.size() == 2 && seen.path_trace->path.front() == GM);
    c.tick(SECOND / 2);
    c.tick(SECOND / 2 + 1);
    EXPECT_EQ(count(ptp4l.drain(), management_id::path_trace_list, ManagementAction::get), 1);  // the first period

    auto error = response(0, {});
    error.resize(48);
    error.insert(error.end(), {0x00, 0x02, 0x00, 0x08, 0x00, 0x06, 0x20, 0x15, 0x00, 0x00, 0x00, 0x00});  // NOT_SUPPORTED
    error[3] = static_cast<uint8_t>(error.size());
    c.handle(error, SECOND);
    EXPECT_TRUE(seen.path_trace_refused);
    c.tick(3 * SECOND);
    c.handle(PARENT_RESPONSE, 3 * SECOND + 1);
    EXPECT_EQ(count(ptp4l.drain(), management_id::path_trace_list, ManagementAction::get), 0);
    client->reset();
    std::filesystem::remove_all(dir);
}

// A renewal that finds no subscription is a restarted ptp4l, a new instance: nothing the old one said stands. Its
// followed port's state is not carried over to the new instance's first PARENT_DATA_SET, which a host would read
// with it; each data set is the new instance's once it answers.
TEST(ptp_management, a_restarted_ptp4l_keeps_nothing_of_the_old_instance)
{
    auto const dir = socket_dir("restart");
    Ptp4l ptp4l{dir};
    PtpManagementState seen{};
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = "enp8s0", .subscription_duration_s = 6},
        [&](PtpManagementState const& state) { seen = state; });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);  // the old instance: two ports, port 2 (enp8s0) MASTER
    auto two_ports = default_data(248, 254);
    two_ports[3] = 2;  // numberPorts
    c.handle(response(management_id::default_data_set, two_ports), 1);
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 2);
    c.handle(port_in(PortState::master), 3);
    c.handle(held_subscription(6, true), 4);
    EXPECT_TRUE((seen.port_state == PortState::master) && seen.default_data_set.has_value());
    (void)ptp4l.drain();

    auto const nothing = encode(SubscribeEventsNp{.duration_s = 0});
    c.handle(response(management_id::subscribe_events_np, {nothing.begin(), nothing.end()}), 2 * SECOND);  // restarted
    EXPECT_TRUE(seen.status == PtpManagementStatus::unreachable);
    EXPECT_FALSE(seen.port_state.has_value() || seen.port.has_value() || seen.default_data_set.has_value());
    EXPECT_TRUE(std::ranges::none_of(seen.port_states, [](auto const& p) { return p.has_value(); }));
    EXPECT_EQ(count(ptp4l.drain(), management_id::default_data_set, ManagementAction::get), 1);  // fetched afresh

    c.handle(PARENT_RESPONSE, 2 * SECOND + 1);  // the new instance's parent, before its ports
    EXPECT_TRUE(seen.status != PtpManagementStatus::unreachable);
    EXPECT_FALSE(seen.port_state.has_value());
    c.handle(response(management_id::port_properties_np, port_properties(2, "enp8s0")), 2 * SECOND + 2);
    c.handle(port_in(PortState::listening), 2 * SECOND + 3);
    EXPECT_TRUE(seen.port_state == PortState::listening);
    client->reset();
    std::filesystem::remove_all(dir);
}

// A new grandmaster's path is asked for at once, and the last one's is held until it comes (path_trace_awaited): a
// host sees the path change once per grandmaster, not to nothing and then to the new one.
TEST(ptp_management, a_new_grandmaster_holds_the_last_path_until_its_own_comes)
{
    auto const dir = socket_dir("path-held");
    Ptp4l ptp4l{dir};
    std::vector<PtpManagementState> seen;
    auto client = PtpManagementClient::create(
        PtpManagementConfig{.uds_address = ptp4l.path, .subscription_duration_s = 60, .path_trace_period_ns = SECOND},
        [&](PtpManagementState const& state) { seen.push_back(state); });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    c.handle(PARENT_RESPONSE, 0);
    EXPECT_TRUE(c.state().path_trace_awaited);  // the first grandmaster's, none held
    std::vector<uint8_t> const first{
        0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x12, 0x34, 0x56, 0x00, 0x1B, 0x21, 0xFF, 0xFE, 0xAA, 0xBB, 0xCC};
    c.handle(response(management_id::path_trace_list, first), 10);
    EXPECT_FALSE(c.state().path_trace_awaited);
    (void)ptp4l.drain();

    auto const other = ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL);
    c.handle(response(management_id::parent_data_set, parent_data(other)), 20);  // a new grandmaster, notified
    EXPECT_TRUE(seen.back().grandmaster == other);
    EXPECT_TRUE(seen.back().path_trace_awaited);
    EXPECT_TRUE(seen.back().path_trace.has_value() && seen.back().path_trace->path.front() == GM);  // the last one's
    EXPECT_EQ(count(ptp4l.drain(), management_id::path_trace_list, ManagementAction::get), 1);
    std::vector<uint8_t> second = first;
    std::ranges::copy(std::array<uint8_t, 8>{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55}, second.begin());
    c.handle(response(management_id::path_trace_list, second), 30);
    EXPECT_FALSE(seen.back().path_trace_awaited);
    EXPECT_TRUE(seen.back().path_trace.has_value() && seen.back().path_trace->path.front() == other);
    client->reset();
    std::filesystem::remove_all(dir);
}

// Not asked for (the default), PATH_TRACE_LIST is never fetched.
TEST(ptp_management, the_path_trace_is_not_asked_for_by_default)
{
    auto const dir = socket_dir("no-path-trace");
    Ptp4l ptp4l{dir};
    auto client = PtpManagementClient::create(PtpManagementConfig{.uds_address = ptp4l.path}, [](PtpManagementState const&) {});
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    (*client)->handle(PARENT_RESPONSE, 0);
    (*client)->tick(5 * SECOND);
    EXPECT_EQ(count(ptp4l.drain(), management_id::path_trace_list, ManagementAction::get), 0);
    client->reset();
    std::filesystem::remove_all(dir);
}

#endif  // __linux__

TEST_MAIN(statusbar_ptpclient, ptpclient_management_functional_test)
