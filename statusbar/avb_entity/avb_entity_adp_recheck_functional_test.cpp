// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// A change of grandmaster that the talker learns before the listener.
//
// Two entities on one wire, a stream input of one bound to a stream output of the other. The wire
// is cut for longer than the talker's advertisements are valid, and when it is back the network has
// another grandmaster, which the talker follows two seconds before the listener does. The talker
// says so at once, in an advertisement the listener ignores as Milan v1.3 5.6.4.5.1 has it: the
// grandmaster named is not yet its own. These tests look at when the stream input is settled again,
// with AvbEntityAudioIOConfig::milan_recheck_adp_on_grandmaster_change and without it. All of it is
// on synthetic time.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_acmp_pdu.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_data.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;
using TimePoint = sm::TimePoint;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace {

constexpr Eui64 TALKER_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x61};
constexpr Eui48 TALKER_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x61};
constexpr Eui64 LISTENER_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x51};
constexpr Eui48 LISTENER_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x51};
constexpr Eui64 CONTROLLER{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
constexpr Eui64 FIRST_GM{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x00, 0x00, 0x01};
constexpr Eui64 SECOND_GM{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x00, 0x00, 0x02};

using Bytes = std::vector<uint8_t>;

auto ns_of(TimePoint const t) -> int64_t
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

auto tones_blob() -> Bytes
{
    std::ifstream in(statusbar::test::functional_test_data(__FILE__, "testdata/entity_audio_tones_aaf.bin"), std::ios::binary);
    return Bytes{std::istreambuf_iterator<char>(in), {}};
}

/// On an interface that does not exist: what an entity sends goes to its taps.
auto entity_config(Eui64 const& id, Eui48 const& mac, bool const recheck) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig c{};
    c.entity_id = id;
    c.interface_name = "no-such-interface";
    c.interface_mac = mac;
    c.descriptor_storage_blob = tones_blob();
    c.milan = true;
    c.stream_address_mode = "static";
    c.stream_shaping = "none";
    c.vlan_id = 2;
    c.sensors_hwmon.clear();
    c.sensors_cpu_times.clear();
    c.milan_recheck_adp_on_grandmaster_change = recheck;
    return c;
}

struct FixedClock
{
    auto operator()() const noexcept -> int64_t { return 1; }
};

/// One entity, and what it has sent that the wire has not carried yet.
class Station
{
  public:
    Station(Eui64 const& id, Eui48 const& mac, bool const recheck)
        : mac_{mac}
        , entity_{std::move(*AvbEntityTones::create(entity_config(id, mac, recheck)))}
    {
        EXPECT_TRUE(entity_->kit().stream_port(0).open_test({.hardware_address = mac}).has_value());
        entity_->components().adp_advertiser.set_random_delay([](milliseconds) { return milliseconds{0}; });
    }

    void start(TimePoint const now)
    {
        EXPECT_TRUE(entity_->start(reactor_, now).has_value());
        entity_->net_handlers()->atdecc_handler().set_send_tap([this](Eui48 const&, std::span<uint8_t const> const f) {
            atdecc_out_.emplace_back(f.begin(), f.end());
            return true;
        });
        entity_->net_handlers()->msrp_handler().set_send_tap([this](Eui48 const&, std::span<uint8_t const> const f) {
            msrp_out_.emplace_back(f.begin(), f.end());
            return true;
        });
        entity_->net_handlers()->mvrp_handler().set_send_tap([](Eui48 const&, std::span<uint8_t const>) { return true; });
        entity_->on_link_up(now);
    }

    /// An Announce naming @p gm, as this station's gPTP hears it.
    void announce(Eui64 const& gm, TimePoint const now)
    {
        gptp::AnnounceMessage message{};
        message.init(1);
        message.grandmaster_identity = gptp::ClockIdentity{gm};
        entity_->net_handlers()->gptp_handler().observe_announce(ns_of(now), message);
    }

    void cycle(TimePoint const now)
    {
        entity_->tell_cycle_time(ns_of(now), realtime::MonotonicRawClock::time_point{now.time_since_epoch()});
        entity_->components().msrp_handler.tick(now);
        entity_->net_handlers()->atdecc_handler().tick(ns_of(now));
        entity_->end_cycle(ns_of(now));
    }

    /// What this station has sent, to @p other, or nowhere when the wire is cut.
    void deliver(Station& other, bool const connected, TimePoint const now)
    {
        auto const atdecc_frames = std::exchange(atdecc_out_, {});
        auto const msrp_frames = std::exchange(msrp_out_, {});
        if (!connected) {
            return;
        }
        for (auto const& frame : atdecc_frames) {
            other.entity_->net_handlers()->atdecc_handler().dispatch_frame(ns_of(now), mac_, frame);
        }
        for (auto const& frame : msrp_frames) {
            other.entity_->components().msrp_handler.receive_packet(frame, now);
        }
    }

    void receive_acmp(atdecc::AcmpCommandResponse const& pdu, TimePoint const now)
    {
        std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
        auto const frame = atdecc::acmp_serialize_2016(pdu, buf);
        entity_->net_handlers()->atdecc_handler().dispatch_frame(ns_of(now), Eui48{0x02, 0, 0, 0, 0, 0x09}, frame);
    }

    [[nodiscard]] auto sink() -> atdecc::MilanSink const& { return *entity_->components().milan_acmp_listener->sink(0); }

    void stop(TimePoint const now) { EXPECT_TRUE(entity_->stop(now).has_value()); }

  private:
    Eui48 mac_;
    std::vector<Bytes> atdecc_out_{};
    std::vector<Bytes> msrp_out_{};
    itc::StopToken stop_{};
    net::MessageReactor reactor_{stop_, FixedClock{}, 5};
    typename decltype(AvbEntityTones::create(AvbEntityAudioIOConfig{}))::value_type entity_;
};

/// The two stations and the wire between them, on one synthetic clock.
class Network
{
  public:
    explicit Network(bool const recheck)
        : talker{TALKER_ID, TALKER_MAC, recheck}
        , listener{LISTENER_ID, LISTENER_MAC, recheck}
    {
        talker.start(now);
        listener.start(now);
    }

    /// @p length of time, in steps of 10 ms; each second both hear an Announce of their grandmaster.
    void run(std::chrono::milliseconds const length)
    {
        for (auto const end = now + length; now < end; now += milliseconds{10}) {
            if (now.time_since_epoch() % seconds{1} == TimePoint::duration::zero()) {
                talker.announce(talker_gm, now);
                listener.announce(listener_gm, now);
            }
            talker.cycle(now);
            listener.cycle(now);
            talker.deliver(listener, connected, now);
            listener.deliver(talker, connected, now);
        }
    }

    /// The listener's own gPTP follows @p gm from now on.
    void listener_changes_to(Eui64 const& gm)
    {
        listener_gm = gm;
        listener.announce(gm, now);
    }

    /// How long from now until the stream input is settled, looking for @p limit.
    auto time_to_settle(std::chrono::milliseconds const limit) -> std::optional<std::chrono::milliseconds>
    {
        auto const from = now;
        while (!listener.sink().is_settled() && ((now - from) < limit)) {
            run(milliseconds{10});
        }
        return listener.sink().is_settled() ? std::optional{std::chrono::duration_cast<milliseconds>(now - from)} : std::nullopt;
    }

    void bind()
    {
        atdecc::AcmpCommandResponse pdu{};
        pdu.init_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
        pdu.controller_entity_id = CONTROLLER;
        pdu.talker_entity_id = TALKER_ID;
        pdu.listener_entity_id = LISTENER_ID;
        listener.receive_acmp(pdu, now);
    }

    TimePoint now{seconds{10}};
    bool connected{true};
    Eui64 talker_gm{FIRST_GM};
    Eui64 listener_gm{FIRST_GM};
    Station talker;
    Station listener;
};

/// The stream input settled, then the outage, then the talker on the new grandmaster for two
/// seconds with the listener still on the old one.
void lose_the_talker_and_let_it_change_first(Network& net)
{
    net.run(seconds{3});
    net.bind();
    EXPECT_TRUE(net.time_to_settle(seconds{5}).has_value());

    net.connected = false;
    net.run(seconds{120});
    EXPECT_FALSE(net.listener.sink().is_settled());
    EXPECT_EQ(net.listener.sink().discovery_state(), atdecc::MilanDiscoveryState::TkNotDiscovered);

    net.connected = true;
    net.talker_gm = SECOND_GM;
    net.run(seconds{2});
    EXPECT_EQ(net.listener.sink().discovery_state(), atdecc::MilanDiscoveryState::TkNotDiscovered);
}

}  // namespace

TEST(avb_entity_adp_recheck, the_stream_input_settles_at_its_own_grandmaster_change)
{
    Network net{true};
    lose_the_talker_and_let_it_change_first(net);
    net.listener_changes_to(SECOND_GM);
    auto const took = net.time_to_settle(seconds{30});
    EXPECT_TRUE(took.has_value());
    // TMR_DELAY is at most one second (Milan v1.3 5.5.3.4), and the probe is answered in the next steps.
    EXPECT_TRUE(took.value_or(seconds{30}) <= milliseconds{1100});
    net.talker.stop(net.now);
    net.listener.stop(net.now);
}

// The default, 5.6.4.5.1 as written: the ignored advertisement stays ignored and the next one, seconds
// later, discovers the talker.
TEST(avb_entity_adp_recheck, without_the_switch_it_waits_for_the_next_advertisement)
{
    EXPECT_FALSE(AvbEntityAudioIOConfig{}.milan_recheck_adp_on_grandmaster_change);
    Network net{false};
    lose_the_talker_and_let_it_change_first(net);
    net.listener_changes_to(SECOND_GM);
    net.run(milliseconds{1500});
    EXPECT_EQ(net.listener.sink().discovery_state(), atdecc::MilanDiscoveryState::TkNotDiscovered);
    EXPECT_TRUE(net.time_to_settle(seconds{30}).has_value());
    net.talker.stop(net.now);
    net.listener.stop(net.now);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_adp_recheck_functional_test)
