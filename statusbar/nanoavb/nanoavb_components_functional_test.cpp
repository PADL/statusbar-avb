// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// GptpAnnounceHandler: the grandmaster in force, as the Announces name it and
// as their silence takes it away. MaapNetHandler: the reactor port that owns
// the MAAP handler, and how it retires. The two ACMP implementations: which
// one the ATDECC handler feeds, and ACMP's picture of a stream from either.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/avtp/avtp_maap_handler.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::nanoavb;

namespace {

constexpr int64_t ONE_SECOND_NS = 1'000'000'000;

auto announce_from(gptp::ClockIdentity const& gm, int8_t const log_interval = 0) -> gptp::AnnounceMessage
{
    gptp::AnnounceMessage ann{};
    ann.init(1);
    ann.grandmaster_identity = gm;
    ann.header.log_message_interval = static_cast<uint8_t>(log_interval);
    return ann;
}

/// What the callbacks were told. The handler under test is on no interface:
/// its socket never opens, observe_announce() and tick() work all the same.
struct Observed
{
    std::vector<gptp::ClockIdentity> changes;
    std::optional<gptp::ClockIdentity> last_announce_gm_at_change;
    int losses{0};
};

gptp::ClockIdentity const kGmA{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x76, 0x04};

}  // namespace

TEST(gptp_announce_handler, a_callback_sees_the_announce_that_named_the_grandmaster)
{
    Observed seen;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_callbacks(GptpAnnounceCallbacks{
        .grandmaster_id_changed =
            [&](int64_t, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const&) {
                seen.changes.push_back(gm);
                if (auto const* last = handler.last_announce()) {
                    seen.last_announce_gm_at_change = last->grandmaster_identity;
                }
            },
        .grandmaster_lost = [&](int64_t) { ++seen.losses; }});
    EXPECT_FALSE(handler.has_grandmaster());

    handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA));
    EXPECT_TRUE(handler.has_grandmaster());
    EXPECT_EQ(seen.changes.size(), size_t{1});
    EXPECT_TRUE(seen.last_announce_gm_at_change.has_value());
    EXPECT_TRUE(seen.last_announce_gm_at_change.has_value() && *seen.last_announce_gm_at_change == kGmA);

    // The same grandmaster again: nothing to report.
    handler.observe_announce(2 * ONE_SECOND_NS, announce_from(kGmA));
    EXPECT_EQ(seen.changes.size(), size_t{1});
    EXPECT_EQ(seen.losses, 0);
}

TEST(gptp_announce_handler, silence_for_the_receipt_timeout_loses_the_grandmaster)
{
    Observed seen;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_callbacks(GptpAnnounceCallbacks{
        .grandmaster_id_changed =
            [&](int64_t, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const&) { seen.changes.push_back(gm); },
        .grandmaster_lost = [&](int64_t) { ++seen.losses; }});

    // logMessageInterval 0: one-second Announces, held for three.
    handler.observe_announce(10 * ONE_SECOND_NS, announce_from(kGmA, 0));
    EXPECT_EQ(handler.announce_receipt_timeout_ns(), 3 * ONE_SECOND_NS);
    handler.tick((13 * ONE_SECOND_NS) - 1);
    EXPECT_TRUE(handler.has_grandmaster());
    EXPECT_EQ(seen.losses, 0);
    handler.tick(13 * ONE_SECOND_NS);
    EXPECT_FALSE(handler.has_grandmaster());
    EXPECT_EQ(seen.losses, 1);
    // The last Announce is still readable (its domain, for the reports).
    EXPECT_TRUE(handler.last_announce() != nullptr);
    // Silence after the loss reports nothing more.
    handler.tick(20 * ONE_SECOND_NS);
    EXPECT_EQ(seen.losses, 1);

    // Announces return: the grandmaster is in force again, as a change.
    handler.observe_announce(21 * ONE_SECOND_NS, announce_from(kGmA, -3));
    EXPECT_TRUE(handler.has_grandmaster());
    EXPECT_EQ(seen.changes.size(), size_t{2});
    // logMessageInterval -3: 125 ms Announces, held for 375 ms.
    EXPECT_EQ(handler.announce_receipt_timeout_ns(), (3 * ONE_SECOND_NS) / 8);
}

TEST(gptp_announce_handler, the_path_trace_follows_the_announces_and_is_emptied_on_loss)
{
    int changes = 0;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_on_path_trace_changed([&](int64_t) { ++changes; });
    AsPath through_bridge{};
    through_bridge.push_back(kGmA.to_eui64());
    through_bridge.push_back(ieee::Eui64{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x02});

    handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA), through_bridge);
    EXPECT_EQ(changes, 1);
    EXPECT_TRUE(std::ranges::equal(handler.path_trace(), through_bridge));
    handler.observe_announce(2 * ONE_SECOND_NS, announce_from(kGmA), through_bridge);
    EXPECT_EQ(changes, 1);
    // An Announce without the TLV names its grandmaster alone.
    handler.observe_announce(3 * ONE_SECOND_NS, announce_from(kGmA));
    EXPECT_EQ(changes, 2);
    std::array const gm_alone{kGmA.to_eui64()};
    EXPECT_TRUE(std::ranges::equal(handler.path_trace(), gm_alone));
    handler.tick(6 * ONE_SECOND_NS);
    EXPECT_FALSE(handler.has_grandmaster());
    EXPECT_TRUE(handler.path_trace().empty());
    EXPECT_EQ(changes, 3);
}

TEST(gptp_announce_handler, replacing_the_callbacks_keeps_the_path_trace_observer)
{
    int changes = 0;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_on_path_trace_changed([&](int64_t) { ++changes; });
    handler.set_callbacks(GptpAnnounceCallbacks{.grandmaster_lost = [](int64_t) {}});
    handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA));
    EXPECT_EQ(changes, 1);
}

TEST(gptp_announce_handler, the_grandmaster_observer_is_told_each_change_whatever_the_callbacks)
{
    // A change to another grandmaster, the loss at the receipt timeout and the return, each once,
    // with has_grandmaster() already saying which; the callbacks replaced in between do not silence it.
    std::vector<std::pair<int64_t, bool>> told;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_on_grandmaster_changed([&](int64_t const now_ns) { told.emplace_back(now_ns, handler.has_grandmaster()); });
    gptp::ClockIdentity const gm_b{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x76, 0x05};

    handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA));
    handler.observe_announce(2 * ONE_SECOND_NS, announce_from(kGmA));  // the same: not a change
    handler.set_callbacks(GptpAnnounceCallbacks{.grandmaster_lost = [](int64_t) {}});
    handler.observe_announce(3 * ONE_SECOND_NS, announce_from(gm_b));
    handler.tick(6 * ONE_SECOND_NS);
    handler.tick(7 * ONE_SECOND_NS);  // still none: not a change
    handler.observe_announce(8 * ONE_SECOND_NS, announce_from(gm_b));

    std::vector<std::pair<int64_t, bool>> const expected{
        {ONE_SECOND_NS, true}, {3 * ONE_SECOND_NS, true}, {6 * ONE_SECOND_NS, false}, {8 * ONE_SECOND_NS, true}};
    EXPECT_TRUE(told == expected);
}

namespace {

gptp::ClockIdentity const kOwnClock{0x2C, 0xCF, 0x67, 0xFF, 0xFE, 0x00, 0x00, 0x0D};

/// What ptp4l's PARENT_DATA_SET names: @p gm in domain 0, priorities 246 and 248, two steps away.
auto followed(gptp::ClockIdentity const& gm) -> FollowedGrandmaster
{
    return FollowedGrandmaster{.identity = gm, .domain_number = 0, .priority1 = 246, .priority2 = 248, .steps_removed = 2};
}

}  // namespace

TEST(gptp_announce_handler, a_followed_grandmaster_is_the_one_in_force_whatever_the_announces_name)
{
    // The host's own ptp4l, master for a moment after a link change, announces itself; the
    // grandmaster in force is the one ptp4l follows, told by follow_grandmaster().
    Observed seen;
    std::optional<gptp::AnnounceMessage> told_announce;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_callbacks(GptpAnnounceCallbacks{
        .grandmaster_id_changed =
            [&](int64_t, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const& announce) {
                seen.changes.push_back(gm);
                told_announce = announce;
            },
        .grandmaster_lost = [&](int64_t) { ++seen.losses; }});
    handler.use_followed_grandmaster();
    EXPECT_TRUE(handler.grandmaster_source() == GrandmasterSource::followed);

    handler.observe_announce(ONE_SECOND_NS, announce_from(kOwnClock));
    EXPECT_FALSE(handler.has_grandmaster());
    EXPECT_TRUE(seen.changes.empty());
    EXPECT_TRUE(handler.last_announce() != nullptr);  // still kept, for what the reports read of it

    handler.follow_grandmaster(2 * ONE_SECOND_NS, followed(kGmA));
    EXPECT_TRUE(handler.has_grandmaster() && handler.grandmaster_identity() == kGmA);
    EXPECT_EQ(seen.changes.size(), size_t{1});
    // The callbacks get an Announce made of what ptp4l follows.
    EXPECT_TRUE(told_announce.has_value() && told_announce->grandmaster_identity == kGmA);
    EXPECT_TRUE(told_announce.has_value() && told_announce->grandmaster_priority1.get() == 246);
    EXPECT_TRUE(told_announce.has_value() && told_announce->grandmaster_priority2.get() == 248);
    EXPECT_TRUE(told_announce.has_value() && told_announce->steps_removed.get() == 2);

    // Its own clock's Announces again: no change. The same grandmaster told again: none either.
    handler.observe_announce(3 * ONE_SECOND_NS, announce_from(kOwnClock));
    handler.follow_grandmaster(3 * ONE_SECOND_NS, followed(kGmA));
    EXPECT_TRUE(handler.grandmaster_identity() == kGmA);
    EXPECT_EQ(seen.changes.size(), size_t{1});

    // ptp4l follows nothing: lost, as the Announces' silence would have it.
    handler.follow_grandmaster(4 * ONE_SECOND_NS, FollowedGrandmaster{});
    EXPECT_FALSE(handler.has_grandmaster());
    EXPECT_EQ(seen.losses, 1);
    handler.follow_grandmaster(5 * ONE_SECOND_NS, FollowedGrandmaster{});
    EXPECT_EQ(seen.losses, 1);
}

TEST(gptp_announce_handler, a_followed_grandmaster_outlives_the_announce_receipt_timeout)
{
    int losses = 0;
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.set_callbacks(GptpAnnounceCallbacks{.grandmaster_lost = [&](int64_t) { ++losses; }});
    handler.use_followed_grandmaster();
    handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA));
    handler.follow_grandmaster(ONE_SECOND_NS, followed(kGmA));

    handler.tick(60 * ONE_SECOND_NS);
    EXPECT_TRUE(handler.has_grandmaster());
    EXPECT_EQ(losses, 0);
    EXPECT_FALSE(handler.path_trace().empty());
}

TEST(gptp_announce_handler, a_followed_grandmaster_takes_its_path_trace_only_from_its_own_announces)
{
    GptpAnnounceHandler handler{"no-such-interface-0"};
    handler.use_followed_grandmaster();
    AsPath through_bridge{};
    through_bridge.push_back(kGmA.to_eui64());
    through_bridge.push_back(ieee::Eui64{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x02});
    AsPath own_alone{};
    own_alone.push_back(kOwnClock.to_eui64());

    // No grandmaster in force: no Announce gives a path.
    handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA), through_bridge);
    EXPECT_TRUE(handler.path_trace().empty());

    // Followed: the grandmaster alone until one of its Announces carries more.
    handler.follow_grandmaster(2 * ONE_SECOND_NS, followed(kGmA));
    std::array const gm_alone{kGmA.to_eui64()};
    EXPECT_TRUE(std::ranges::equal(handler.path_trace(), gm_alone));
    handler.observe_announce(3 * ONE_SECOND_NS, announce_from(kGmA), through_bridge);
    EXPECT_TRUE(std::ranges::equal(handler.path_trace(), through_bridge));
    // Another grandmaster's Announce (its own ptp4l's, another domain's) changes nothing.
    handler.observe_announce(4 * ONE_SECOND_NS, announce_from(kOwnClock), own_alone);
    EXPECT_TRUE(std::ranges::equal(handler.path_trace(), through_bridge));

    handler.follow_grandmaster(5 * ONE_SECOND_NS, FollowedGrandmaster{});
    EXPECT_TRUE(handler.path_trace().empty());
}

TEST(gptp_announce_handler, the_lost_reason_names_the_source_of_the_grandmaster)
{
    GptpAnnounceHandler handler{"no-such-interface-0"};
    EXPECT_TRUE(handler.grandmaster_lost_reason() == "no Announce for the receipt timeout");
    handler.use_followed_grandmaster();
    EXPECT_TRUE(handler.grandmaster_lost_reason() == "the host's gPTP instance follows none");
}

TEST(gptp_announce_handler, follow_grandmaster_is_ignored_while_the_announces_name_it)
{
    GptpAnnounceHandler handler{"no-such-interface-0"};
    EXPECT_TRUE(handler.grandmaster_source() == GrandmasterSource::announces);
    handler.follow_grandmaster(ONE_SECOND_NS, followed(kGmA));
    EXPECT_FALSE(handler.has_grandmaster());
    handler.observe_announce(2 * ONE_SECOND_NS, announce_from(kOwnClock));
    handler.follow_grandmaster(3 * ONE_SECOND_NS, FollowedGrandmaster{});
    EXPECT_TRUE(handler.grandmaster_identity() == kOwnClock);
}

TEST(maap_net_handler, retire_releases_the_range_and_finishes_the_port)
{
    using S = avtp::maap_sm::Def::State;
    // On no interface: the socket never opens, the handler it owns works all
    // the same, and nothing leaves the test.
    auto handler = std::make_unique<avtp::MaapHandler>(ieee::Eui48{0x00, 0x11, 0x22, 0x33, 0x44, 0x55}, 7);
    MaapNetHandler port{"no-such-interface-0", std::move(handler)};
    EXPECT_FALSE(port.valid());
    EXPECT_FALSE(port.finished());

    port.handler().acquire(2, ONE_SECOND_NS);
    EXPECT_EQ(port.handler().state(), S::Probe);
    EXPECT_TRUE(port.next_deadline_ns().has_value());

    // The entity stops: Table B.7 Release!, and the reactor is to drop the port.
    port.retire(2 * ONE_SECOND_NS);
    EXPECT_TRUE(port.finished());
    EXPECT_EQ(port.handler().state(), S::Initial);
    EXPECT_FALSE(port.next_deadline_ns().has_value());

    // A tick that still reaches the retired port drives nothing.
    port.tick(100 * ONE_SECOND_NS);
    EXPECT_EQ(port.handler().state(), S::Initial);
    EXPECT_FALSE(port.next_deadline_ns().has_value());
}

//
// The two ACMP implementations and the choice between them
//

namespace {

constexpr ieee::Eui64 ENTITY{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
constexpr ieee::Eui64 CONTROLLER{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
constexpr ieee::Eui64 REMOTE_TALKER{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11};
constexpr ieee::Eui64 STREAM{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x00, 0x01};
constexpr ieee::Eui48 DEST{0x91, 0xE0, 0xF0, 0x00, 0x0E, 0x81};
constexpr ieee::Eui48 PEER_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x09};

auto two_stream_components() -> std::unique_ptr<NanoAvbComponents>
{
    EntityModel model{EntityModelConfig{.max_configurations = 1, .max_stream_inputs = 2, .max_stream_outputs = 2}};
    atdecc::aem::DescriptorEntity entity{};
    entity.entity_id = ENTITY;
    model.set_entity(entity);
    auto built = NanoAvbComponentsBuilder{}
                     .with_entity_model(std::move(model))
                     .with_acmp_talker_streams(2, 4)
                     .with_acmp_listener_streams(2)
                     .build(sm::TimePoint{});
    EXPECT_TRUE(built.has_value());
    return std::move(*built);
}

/// An ACMP command as its 56 octets on the wire.
auto acmp_frame(uint8_t const type, ieee::Eui64 const& talker, ieee::Eui64 const& listener) -> std::vector<uint8_t>
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.init_command(type);
    cmd.controller_entity_id = CONTROLLER;
    cmd.talker_entity_id = talker;
    cmd.listener_entity_id = listener;
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    auto const wire = atdecc::acmp_serialize_2016(cmd, buf);
    return {wire.begin(), wire.end()};
}

/// The ATDECC handler of @p components on no interface, the Milan pair's
/// PDUs recorded. Frames are handed to dispatch_frame().
struct AtdeccOnNoInterface
{
    AtdeccNetHandler handler;
    std::vector<atdecc::AcmpCommandResponse> milan_sent{};

    explicit AtdeccOnNoInterface(NanoAvbComponents& components)
        : handler{
              "no-such-interface-0",
              components.adp_advertiser,
              components.acmp_talker,
              components.acmp_listener,
              components.aem_handler}
    {
        handler.set_milan_acmp(components.milan_acmp_talker.get(), components.milan_acmp_listener.get());
        auto record = [this](atdecc::AcmpCommandResponse const& pdu) {
            milan_sent.push_back(pdu);
            return true;
        };
        if (components.acmp_is_milan()) {
            components.milan_acmp_talker->set_tx_response(record);
            components.milan_acmp_listener->set_senders(record, record);
        }
    }

    void receive(std::vector<uint8_t> const& frame, int64_t const now_ns = ONE_SECOND_NS)
    {
        handler.dispatch_frame(now_ns, PEER_MAC, frame);
    }
};

}  // namespace

TEST(nanoavb_components_acmp, the_ieee_pair_runs_unless_milan_is_chosen)
{
    auto components = two_stream_components();
    EXPECT_FALSE(components->acmp_is_milan());
    EXPECT_TRUE(components->milan_acmp_talker == nullptr);
    EXPECT_TRUE(components->milan_acmp_listener == nullptr);

    components->use_milan_acmp();
    EXPECT_TRUE(components->acmp_is_milan());
    EXPECT_EQ(components->milan_acmp_talker->entity_id(), ENTITY);
    EXPECT_EQ(components->milan_acmp_listener->entity_id(), ENTITY);
    EXPECT_EQ(components->milan_acmp_talker->max_streams(), 2U);
    EXPECT_EQ(components->milan_acmp_listener->max_streams(), 2U);
    auto const* talker = components->milan_acmp_talker.get();
    components->use_milan_acmp();  // once is enough: the same objects stay
    EXPECT_TRUE(components->milan_acmp_talker.get() == talker);
}

// set_controller_side(): an AECP PDU the side handles goes no further, one it leaves reaches the AEM handler, which
// answers it; the side is ticked with the protocols, on AVB interface 1's handler as on interface 0's
TEST(nanoavb_components_aecp, the_controller_side_is_offered_each_aecp_pdu_first)
{
    auto components = two_stream_components();
    AtdeccOnNoInterface atdecc{*components};
    size_t answered = 0;
    components->aem_handler.set_send_response([&answered](Eui48 const&, std::span<uint8_t const>) {
        ++answered;
        return true;
    });
    size_t offered = 0;
    size_t ticks = 0;
    bool handle = true;
    atdecc.handler.set_controller_side({
        .on_aecp =
            [&](std::span<uint8_t const>, sm::TimePoint) {
                ++offered;
                return handle;
            },
        .on_tick = [&ticks](sm::TimePoint) { ++ticks; },
    });
    atdecc::AemDu command{};
    command.init_command(atdecc::AEM_COMMAND_ENTITY_AVAILABLE, atdecc::AemDu::AEM_DATA_LENGTH);
    command.target_entity_id = ENTITY;
    command.controller_entity_id = CONTROLLER;
    std::vector<uint8_t> frame(atdecc::AemDu::LENGTH);
    span_store(std::span<uint8_t>{frame}, command);
    atdecc.receive(frame);  // handled by the side: the AEM handler never sees it
    EXPECT_TRUE(offered == 1 && answered == 0);
    handle = false;
    atdecc.receive(frame);  // left: answered
    EXPECT_TRUE(offered == 2 && answered == 1);
    atdecc.handler.tick(2 * ONE_SECOND_NS);
    EXPECT_EQ(ticks, size_t{1});
    atdecc.handler.set_avb_interface(1);
    atdecc.handler.tick(3 * ONE_SECOND_NS);
    EXPECT_EQ(ticks, size_t{2});
}

TEST(nanoavb_components_acmp, a_milan_entity_advertises_as_milan_asks)
{
    // IEEE 1722.1 as it was: the configured valid time, sent at once.
    auto components = two_stream_components();
    EXPECT_FALSE(components->adp_advertiser.config().milan_advertise);
    EXPECT_TRUE(components->adp_advertiser.adpdu().valid_time() != MILAN_ADP_VALID_TIME);

    // Milan v1.3 5.6.2 and 5.6.3: valid_time 10, and the first
    // ENTITY_AVAILABLE waits out its random delay.
    components->use_milan_acmp();
    auto& adp = components->adp_advertiser;
    EXPECT_TRUE(adp.config().milan_advertise);
    EXPECT_EQ(adp.adpdu().valid_time(), MILAN_ADP_VALID_TIME);
    EXPECT_TRUE(adp.start(TimePoint{std::chrono::seconds{1}}).has_value());
    EXPECT_TRUE(adp.milan_advertise_delayed());
    EXPECT_EQ(adp.available_index(), 0U);
}

TEST(nanoavb_components_acmp, a_streams_parameters_go_to_and_come_from_the_pair_that_runs)
{
    auto ieee_components = two_stream_components();
    EXPECT_TRUE(ieee_components->configure_talker_stream(1, STREAM, DEST, 7).has_value());
    EXPECT_EQ(ieee_components->acmp_talker.get_stream(1)->stream_id, STREAM);
    EXPECT_EQ(ieee_components->talker_stream(1)->stream_dest_mac, DEST);
    EXPECT_EQ(ieee_components->talker_stream(1)->stream_vlan_id, 7);
    EXPECT_FALSE(ieee_components->talker_stream(2).has_value());
    EXPECT_FALSE(ieee_components->listener_sink(0)->connected);
    EXPECT_FALSE(ieee_components->listener_sink(2).has_value());

    auto milan_components = two_stream_components();
    milan_components->use_milan_acmp();
    EXPECT_TRUE(milan_components->configure_talker_stream(1, STREAM, DEST, 7).has_value());
    EXPECT_EQ(milan_components->milan_acmp_talker->get_stream(1)->stream_id, STREAM);
    EXPECT_EQ(milan_components->acmp_talker.get_stream(1)->stream_id, ieee::Eui64{});  // the idle pair is told nothing
    EXPECT_EQ(milan_components->talker_stream(1)->stream_id, STREAM);
    EXPECT_EQ(milan_components->talker_stream(1)->stream_vlan_id, 7);
    EXPECT_FALSE(milan_components->configure_talker_stream(2, STREAM, DEST, 7).has_value());
    EXPECT_FALSE(milan_components->talker_stream(2).has_value());
    EXPECT_FALSE(milan_components->listener_sink(0)->connected);
    EXPECT_FALSE(milan_components->listener_sink(2).has_value());
}

TEST(nanoavb_components_acmp, a_milan_sinks_picture_is_its_binding_and_its_probed_parameters)
{
    auto components = two_stream_components();
    components->use_milan_acmp();
    AtdeccOnNoInterface net{*components};
    net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_EQ(net.milan_sent.size(), 2U);  // the BIND_RX_RESPONSE, then the PROBE_TX_COMMAND
    auto bound = components->listener_sink(0);
    EXPECT_FALSE(bound->connected);
    EXPECT_EQ(bound->talker_entity_id, REMOTE_TALKER);
    EXPECT_EQ(bound->stream_id, ieee::Eui64{});

    auto answer = net.milan_sent.back();
    answer.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    answer.stream_id = STREAM;
    answer.stream_dest_mac = DEST;
    answer.stream_vlan_id = 2;
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    auto const wire = atdecc::acmp_serialize_2016(answer, buf);
    net.receive({wire.begin(), wire.end()});
    auto settled = components->listener_sink(0);
    EXPECT_TRUE(settled->connected);
    EXPECT_EQ(settled->stream_id, STREAM);
    EXPECT_EQ(settled->stream_dest_mac, DEST);
    EXPECT_EQ(settled->stream_vlan_id, 2);
}

TEST(nanoavb_components_acmp, a_settled_milan_sinks_vlan_is_declared_by_mvrp_until_the_sink_is_unbound)
{
    // Milan v1.3 4.4.1. The builder has declared the entity's own VLAN, 2.
    auto components = two_stream_components();
    components->use_milan_acmp();
    AtdeccOnNoInterface net{*components};
    auto const& mvrp = components->mvrp_handler;
    EXPECT_EQ(mvrp.get_vlan_state(2), VlanState::Pending);

    net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_EQ(mvrp.get_vlan_state(7), VlanState::Unregistered);  // bound, not settled
    auto answer = net.milan_sent.back();
    answer.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    answer.stream_id = STREAM;
    answer.stream_dest_mac = DEST;
    answer.stream_vlan_id = 7;
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    auto const wire = atdecc::acmp_serialize_2016(answer, buf);
    net.receive({wire.begin(), wire.end()});
    EXPECT_TRUE(components->listener_sink(0)->connected);
    EXPECT_EQ(mvrp.get_vlan_state(7), VlanState::Pending);
    EXPECT_EQ(mvrp.sink_vlans().size(), 1U);

    net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_FALSE(components->listener_sink(0)->connected);
    EXPECT_EQ(mvrp.get_vlan_state(7), VlanState::Unregistered);
    EXPECT_EQ(mvrp.get_vlan_state(2), VlanState::Pending);
    EXPECT_TRUE(mvrp.sink_vlans().empty());
}

TEST(nanoavb_components_acmp, acmp_frames_go_to_the_milan_pair_once_it_is_chosen_and_to_the_ieee_pair_otherwise)
{
    // IEEE 1722.1: a CONNECT_RX_COMMAND is relayed to the talker and the
    // controller waits. Milan: it is a BIND_RX_COMMAND, answered at once.
    auto ieee_components = two_stream_components();
    AtdeccOnNoInterface ieee_net{*ieee_components};
    ieee_net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_TRUE(ieee_components->acmp_listener.has_pending());

    auto milan_components = two_stream_components();
    milan_components->use_milan_acmp();
    AtdeccOnNoInterface milan_net{*milan_components};
    milan_net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_FALSE(milan_components->acmp_listener.has_pending());  // the IEEE 1722.1 listener never saw it
    EXPECT_TRUE(milan_components->milan_acmp_listener->is_bound(0));
    EXPECT_EQ(milan_net.milan_sent.front().message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE);
    EXPECT_EQ(milan_net.milan_sent.front().status(), atdecc::ACMP_STATUS_SUCCESS);

    // And the talker side: a GET_TX_CONNECTION_COMMAND is not supported under Milan.
    milan_net.milan_sent.clear();
    milan_net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_COMMAND, ENTITY, REMOTE_TALKER));
    EXPECT_EQ(milan_net.milan_sent.size(), 1U);
    EXPECT_EQ(milan_net.milan_sent.front().status(), atdecc::ACMP_STATUS_NOT_SUPPORTED);
}

TEST(nanoavb_components_acmp, the_milan_listener_hears_adp_and_is_ticked_through_the_handler)
{
    auto components = two_stream_components();
    components->use_milan_acmp();
    AtdeccOnNoInterface net{*components};
    auto& listener = *components->milan_acmp_listener;
    listener.set_random_delay([]() { return std::chrono::milliseconds{50}; });
    EXPECT_TRUE(listener.restore_binding(atdecc::MilanBinding{.listener_unique_id = 1, .talker_entity_id = REMOTE_TALKER}, {}));

    atdecc::AdpDu adp{};
    adp.init_entity_available(REMOTE_TALKER, 5);
    adp.available_index = 1;
    std::array<uint8_t, atdecc::AdpDu::LENGTH> buf{};
    span_store(std::span<uint8_t>{buf}, adp);
    net.receive({buf.begin(), buf.end()}, ONE_SECOND_NS);
    EXPECT_EQ(listener.sink(1)->state(), atdecc::MilanSinkState::PrbWDelay);

    net.handler.tick(ONE_SECOND_NS + 50'000'000);
    EXPECT_EQ(listener.sink(1)->state(), atdecc::MilanSinkState::PrbWResp);
    EXPECT_EQ(net.milan_sent.size(), 1U);
    EXPECT_EQ(net.milan_sent.front().message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    EXPECT_EQ(net.milan_sent.front().talker_entity_id, REMOTE_TALKER);
}

// IEEE 1722.1-2021 8.2.2: a CONNECT_TX_COMMAND for a stream whose address the talker does not own yet waits; the
// handler's tick, which ticks the IEEE talker, answers it once the address is there, or TALKER_DEST_MAC_FAIL in time
// for the listener's 2000 ms.
TEST(nanoavb_components_acmp, the_ieee_talker_is_ticked_through_the_handler_and_answers_a_held_connect)
{
    auto components = two_stream_components();
    AtdeccOnNoInterface net{*components};
    auto& talker = components->acmp_talker;
    bool ready = false;
    talker.set_address_ready([&ready](uint16_t /*stream_index*/) { return ready; });
    std::vector<atdecc::AcmpCommandResponse> sent{};
    talker.set_tx_response([&sent](atdecc::AcmpCommandResponse const& pdu) {
        sent.push_back(pdu);
        return true;
    });
    constexpr ieee::Eui64 LISTENER{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x22};

    net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ENTITY, LISTENER), ONE_SECOND_NS);
    EXPECT_EQ(talker.held_connects(), size_t{1});
    net.handler.tick(ONE_SECOND_NS + 500'000'000);
    EXPECT_TRUE(sent.empty());
    ready = true;
    net.handler.tick(ONE_SECOND_NS + 600'000'000);
    EXPECT_EQ(sent.size(), size_t{1});
    EXPECT_EQ(talker.held_connects(), size_t{0});
    if (!sent.empty()) {
        EXPECT_EQ(sent.front().message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
        EXPECT_EQ(sent.front().status(), atdecc::ACMP_STATUS_SUCCESS);
    }

    ready = false;  // a second listener, and the address lost meanwhile
    net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ENTITY, REMOTE_TALKER), 2 * ONE_SECOND_NS);
    net.handler.tick((2 * ONE_SECOND_NS) + 1'800'000'000);
    EXPECT_EQ(sent.size(), size_t{2});
    if (sent.size() == 2) {
        EXPECT_EQ(sent.back().status(), atdecc::ACMP_STATUS_TALKER_DEST_MAC_FAIL);
    }
}

TEST(nanoavb_components_acmp, a_milan_bind_finds_its_talker_discovered_when_adp_discovery_heard_it_first)
{
    auto components = two_stream_components();
    components->use_milan_acmp();
    AtdeccOnNoInterface net{*components};
    NanoAvbAdpDiscovery discovery{};
    net.handler.set_adp_discovery(&discovery);
    auto const& sink = *components->milan_acmp_listener->sink(0);

    // The talker advertises while nothing is bound to it: only ADP discovery keeps it.
    atdecc::AdpDu adp{};
    adp.init_entity_available(REMOTE_TALKER, 5);
    adp.available_index = 1;
    std::array<uint8_t, atdecc::AdpDu::LENGTH> buf{};
    span_store(std::span<uint8_t>{buf}, adp);
    net.receive({buf.begin(), buf.end()}, ONE_SECOND_NS);
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::Stopped);

    // A controller binds a second later: the sink probes and has its talker discovered.
    net.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY), 2 * ONE_SECOND_NS);
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::PrbWResp);
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::TkDiscovered);

    // The advertisement lapses ten seconds after it was heard, not after the bind.
    net.handler.tick(11 * ONE_SECOND_NS);
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::TkNotDiscovered);
}

TEST(nanoavb_components_acmp, a_handler_that_goes_away_takes_its_senders_back)
{
    auto components = two_stream_components();
    components->use_milan_acmp();
    {
        AtdeccNetHandler handler{
            "no-such-interface-0",
            components->adp_advertiser,
            components->acmp_talker,
            components->acmp_listener,
            components->aem_handler};
        handler.set_milan_acmp(components->milan_acmp_talker.get(), components->milan_acmp_listener.get());
    }
    // Nothing left to send through: the command is taken and its answer goes nowhere.
    atdecc::AcmpCommandResponse cmd{};
    cmd.init_command(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND);
    cmd.listener_entity_id = ENTITY;
    EXPECT_TRUE(components->milan_acmp_listener->receive_controller_command(cmd, {}));
}

TEST(nanoavb_components_acmp, an_earlier_handler_going_away_leaves_a_later_ones_senders)
{
    // A control plane started again makes a second handler for the same
    // pair while the reactor may still hold the first.
    auto components = two_stream_components();
    components->use_milan_acmp();
    auto first = std::make_unique<AtdeccOnNoInterface>(*components);
    AtdeccOnNoInterface second{*components};
    first.reset();
    second.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_COMMAND, ENTITY, REMOTE_TALKER));
    EXPECT_EQ(second.milan_sent.size(), 1U);
}

//
// BIND_STREAM, UNBIND_STREAM and GET_STREAM_INPUT_INFO_EX through the handler
//

namespace {

/// An MVU command for ENTITY as its octets on the wire: @p data behind the header.
template <typename Data>
auto mvu_frame(uint16_t const command, Data const& data, uint16_t const sequence_id = 1) -> std::vector<uint8_t>
{
    atdecc::AecpMvuDu du{};
    du.init_command(command, static_cast<uint16_t>(Data::LENGTH));
    du.common.target_entity_id = ENTITY;
    du.common.controller_entity_id = CONTROLLER;
    du.common.sequence_id = sequence_id;
    std::vector<uint8_t> frame(atdecc::AecpMvuDu::LENGTH + Data::LENGTH);
    span_store(std::span<uint8_t>{frame}.first(atdecc::AecpMvuDu::LENGTH), du);
    span_store(std::span<uint8_t>{frame}.subspan(atdecc::AecpMvuDu::LENGTH), data);
    return frame;
}

auto bind_stream_frame(uint16_t const sink, ieee::Eui64 const& talker) -> std::vector<uint8_t>
{
    atdecc::MvuBindStream bind{};
    bind.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    bind.descriptor_index = sink;
    bind.talker_entity_id = talker;
    bind.talker_stream_index = 3;
    return mvu_frame(atdecc::MVU_COMMAND_BIND_STREAM, bind);
}

auto stream_input_frame(uint16_t const command, uint16_t const sink) -> std::vector<uint8_t>
{
    atdecc::MvuStreamInput input{};
    input.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    input.descriptor_index = sink;
    return mvu_frame(command, input);
}

/// A Milan device's AEM handler and Milan pair behind one ATDECC handler,
/// with what each sent kept in one list, in order: "mvu <command> <status>"
/// for an MVU response and "acmp <message type>" for an ACMP PDU.
struct MilanDeviceOnNoInterface
{
    std::unique_ptr<NanoAvbComponents> components{two_stream_components()};
    std::vector<std::string> sent{};
    std::vector<uint8_t> last_mvu{};
    std::optional<AtdeccNetHandler> handler{};

    explicit MilanDeviceOnNoInterface(bool const milan_acmp = true)
    {
        components->aem_handler.set_milan_info(AemCommandHandler::MilanInfo{});
        if (milan_acmp) {
            components->use_milan_acmp();
        }
        handler.emplace(
            "no-such-interface-0",
            components->adp_advertiser,
            components->acmp_talker,
            components->acmp_listener,
            components->aem_handler);
        handler->set_milan_acmp(components->milan_acmp_talker.get(), components->milan_acmp_listener.get());
        record_what_is_sent(milan_acmp);
    }

    void record_what_is_sent(bool const milan_acmp)
    {
        components->aem_handler.set_send_response([this](ieee::Eui48 const&, std::span<uint8_t const> const response) {
            note_mvu(response);
            return true;
        });
        auto acmp = [this](atdecc::AcmpCommandResponse const& pdu) {
            sent.push_back("acmp " + std::to_string(pdu.message_type()));
            return true;
        };
        if (milan_acmp) {
            components->milan_acmp_listener->set_senders(acmp, acmp);
        }
    }

    void note_mvu(std::span<uint8_t const> const response)
    {
        atdecc::AecpMvuDu du{};
        span_load(du, response.first(atdecc::AecpMvuDu::LENGTH));
        sent.push_back(
            "mvu " + std::string{atdecc::mvu_command_name(du.command_type())} + " " +
            std::string{atdecc::mvu_status_name(du.common.status())});
        last_mvu.assign(response.begin(), response.end());
    }

    void receive(std::vector<uint8_t> const& frame, int64_t const now_ns = ONE_SECOND_NS)
    {
        handler->dispatch_frame(now_ns, PEER_MAC, frame);
    }

    /// The stream input's info, as GET_STREAM_INPUT_INFO_EX answers it now.
    auto info_of(uint16_t const sink) -> atdecc::MvuGetStreamInputInfoExResponse
    {
        receive(stream_input_frame(atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX, sink));
        atdecc::MvuGetStreamInputInfoExResponse info{};
        if (last_mvu.size() == atdecc::AecpMvuDu::LENGTH + atdecc::MvuGetStreamInputInfoExResponse::LENGTH) {
            span_load(info, std::span<uint8_t const>{last_mvu}.subspan(atdecc::AecpMvuDu::LENGTH));
        }
        return info;
    }
};

}  // namespace

TEST(nanoavb_components_mvu, a_bind_stream_binds_its_sink_and_is_answered_before_the_probe)
{
    // Milan v1.3 5.5.3.2 and 5.5.3.6.3: the response of step 3 is an MVU
    // one, to the controller, and the probe of step 5 follows it on ACMP.
    MilanDeviceOnNoInterface device;
    device.receive(bind_stream_frame(1, REMOTE_TALKER));
    EXPECT_EQ(device.sent.size(), 2U);
    if (device.sent.size() != 2) {
        return;
    }
    EXPECT_EQ(device.sent[0], std::string{"mvu BIND_STREAM SUCCESS"});
    EXPECT_EQ(device.sent[1], "acmp " + std::to_string(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND));
    auto const& sink = *device.components->milan_acmp_listener->sink(1);
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::PrbWResp);
    EXPECT_EQ(sink.context().binding->talker_entity_id, REMOTE_TALKER);
    EXPECT_EQ(sink.context().binding->talker_unique_id, 3);
    EXPECT_EQ(sink.context().binding->controller_entity_id, CONTROLLER);
    EXPECT_FALSE(device.components->milan_acmp_listener->is_bound(0));
}

TEST(nanoavb_components_mvu, get_stream_input_info_ex_follows_a_sink_from_unbound_to_probing_and_back)
{
    MilanDeviceOnNoInterface device;
    auto const unbound = device.info_of(1);
    EXPECT_EQ(device.sent.back(), std::string{"mvu GET_STREAM_INPUT_INFO_EX SUCCESS"});
    EXPECT_EQ(unbound.descriptor_type.get(), atdecc::aem::DESCRIPTOR_STREAM_INPUT);
    EXPECT_EQ(unbound.descriptor_index.get(), 1);
    EXPECT_EQ(unbound.talker_entity_id, ieee::Eui64{});
    EXPECT_EQ(unbound.pbsta(), 0);  // PROBING_DISABLED

    device.receive(bind_stream_frame(1, REMOTE_TALKER));
    auto const probing = device.info_of(1);
    EXPECT_EQ(probing.talker_entity_id, REMOTE_TALKER);
    EXPECT_EQ(probing.talker_unique_id.get(), 3);
    EXPECT_EQ(probing.pbsta(), 2);  // PROBING_ACTIVE
    EXPECT_EQ(probing.acmpsta(), 0);
    EXPECT_EQ(device.info_of(0).pbsta(), 0);  // the other sink is as it was

    // Two probes go unanswered: the sink waits to retry, and says why (5.5.3.6.25).
    device.handler->tick(ONE_SECOND_NS + 200'000'000);
    device.handler->tick(ONE_SECOND_NS + 400'000'000);
    auto const retrying = device.info_of(1);
    EXPECT_EQ(retrying.pbsta(), 2);
    EXPECT_EQ(retrying.acmpsta(), atdecc::ACMP_STATUS_LISTENER_TALKER_TIMEOUT);

    device.receive(stream_input_frame(atdecc::MVU_COMMAND_UNBIND_STREAM, 1));
    EXPECT_EQ(device.sent.back(), std::string{"mvu UNBIND_STREAM SUCCESS"});
    EXPECT_FALSE(device.components->milan_acmp_listener->is_bound(1));
    auto const after = device.info_of(1);
    EXPECT_EQ(after.talker_entity_id, ieee::Eui64{});
    EXPECT_EQ(after.pbsta(), 0);
}

TEST(nanoavb_components_mvu, a_stream_input_the_entity_does_not_have_is_no_such_descriptor)
{
    // Table 5.28, and 5.4.4.8.
    MilanDeviceOnNoInterface device;
    device.receive(bind_stream_frame(2, REMOTE_TALKER));
    EXPECT_EQ(device.sent.back(), std::string{"mvu BIND_STREAM NO_SUCH_DESCRIPTOR"});
    device.receive(stream_input_frame(atdecc::MVU_COMMAND_UNBIND_STREAM, 2));
    EXPECT_EQ(device.sent.back(), std::string{"mvu UNBIND_STREAM NO_SUCH_DESCRIPTOR"});
    device.receive(stream_input_frame(atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX, 2));
    EXPECT_EQ(device.sent.back(), std::string{"mvu GET_STREAM_INPUT_INFO_EX NO_SUCH_DESCRIPTOR"});
    EXPECT_EQ(device.sent.size(), 3U);  // and nothing on ACMP
}

TEST(nanoavb_components_mvu, a_bind_stream_from_a_controller_the_lock_shuts_out_is_entity_locked)
{
    // Tables 5.33 and 5.39. The lock is asked of whoever wired the listener.
    MilanDeviceOnNoInterface device;
    device.components->milan_acmp_listener->set_locked_out([](ieee::Eui64 const& controller) { return controller == CONTROLLER; });
    device.receive(bind_stream_frame(0, REMOTE_TALKER));
    EXPECT_EQ(device.sent.back(), std::string{"mvu BIND_STREAM ENTITY_LOCKED"});
    device.receive(stream_input_frame(atdecc::MVU_COMMAND_UNBIND_STREAM, 0));
    EXPECT_EQ(device.sent.back(), std::string{"mvu UNBIND_STREAM ENTITY_LOCKED"});
    EXPECT_FALSE(device.components->milan_acmp_listener->is_bound(0));
    EXPECT_EQ(device.sent.size(), 2U);
}

TEST(nanoavb_components_mvu, a_bind_stream_finds_its_talker_discovered_when_adp_discovery_heard_it_first)
{
    // As with a BIND_RX_COMMAND: the talker's last advertisement goes with the bind.
    MilanDeviceOnNoInterface device;
    NanoAvbAdpDiscovery discovery{};
    device.handler->set_adp_discovery(&discovery);
    atdecc::AdpDu adp{};
    adp.init_entity_available(REMOTE_TALKER, 5);
    adp.available_index = 1;
    std::array<uint8_t, atdecc::AdpDu::LENGTH> buf{};
    span_store(std::span<uint8_t>{buf}, adp);
    device.receive({buf.begin(), buf.end()}, ONE_SECOND_NS);

    device.receive(bind_stream_frame(0, REMOTE_TALKER), 2 * ONE_SECOND_NS);
    auto const& sink = *device.components->milan_acmp_listener->sink(0);
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::PrbWResp);
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::TkDiscovered);
}

TEST(nanoavb_components_mvu, an_entity_on_ieee_connection_management_does_not_implement_the_three)
{
    // It answers MVU (GET_MILAN_INFO) and has no sink machine behind it.
    MilanDeviceOnNoInterface device{false};
    device.receive(bind_stream_frame(0, REMOTE_TALKER));
    device.receive(stream_input_frame(atdecc::MVU_COMMAND_UNBIND_STREAM, 0));
    device.receive(stream_input_frame(atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX, 0));
    EXPECT_EQ(device.sent.size(), 3U);
    if (device.sent.size() != 3) {
        return;
    }
    EXPECT_EQ(device.sent[0], std::string{"mvu BIND_STREAM NOT_IMPLEMENTED"});
    EXPECT_EQ(device.sent[1], std::string{"mvu UNBIND_STREAM NOT_IMPLEMENTED"});
    EXPECT_EQ(device.sent[2], std::string{"mvu GET_STREAM_INPUT_INFO_EX NOT_IMPLEMENTED"});
    EXPECT_FALSE(device.components->acmp_listener.has_pending());
}

TEST(nanoavb_components_mvu, a_handler_that_goes_away_takes_the_stream_inputs_back)
{
    // The AEM handler outlives it and must not call into a handler that is gone.
    MilanDeviceOnNoInterface device;
    device.handler.reset();
    auto const frame = stream_input_frame(atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX, 0);
    EXPECT_TRUE(device.components->aem_handler.process_packet(PEER_MAC, frame, ENTITY));
    EXPECT_EQ(device.sent.back(), std::string{"mvu GET_STREAM_INPUT_INFO_EX NOT_IMPLEMENTED"});
}

//
// The notifications of Milan v1.3 5.4.5.3 and Table 5.21 through the handler
//

namespace {

constexpr ieee::Eui64 WATCHER{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x88};
constexpr ieee::Eui48 WATCHER_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x0A};

/// REGISTER_UNSOLICITED_NOTIFICATION for ENTITY from @p controller, as its octets on the wire.
auto register_frame(ieee::Eui64 const& controller) -> std::vector<uint8_t>
{
    atdecc::AemDu du{};
    du.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
    du.target_entity_id = ENTITY;
    du.controller_entity_id = controller;
    std::vector<uint8_t> frame(atdecc::AemDu::LENGTH);
    span_store(std::span<uint8_t>{frame}, du);
    return frame;
}

/// A Milan device with two registered controllers: CONTROLLER at PEER_MAC,
/// which sends the commands, and WATCHER at WATCHER_MAC. Every MVU
/// notification the device sends is kept with where it went.
struct WatchedMilanDevice
{
    struct Told
    {
        ieee::Eui48 dest{};
        uint16_t command{0};
        std::vector<uint8_t> data{};
    };

    MilanDeviceOnNoInterface device{};
    std::vector<Told> told{};

    WatchedMilanDevice()
    {
        device.components->aem_handler.set_send_response([this](ieee::Eui48 const& dest, std::span<uint8_t const> const pdu) {
            note(dest, pdu);
            return true;
        });
        device.handler->dispatch_frame(ONE_SECOND_NS, PEER_MAC, register_frame(CONTROLLER));
        device.handler->dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    }
    WatchedMilanDevice(WatchedMilanDevice const&) = delete;
    auto operator=(WatchedMilanDevice const&) -> WatchedMilanDevice& = delete;

    void note(ieee::Eui48 const& dest, std::span<uint8_t const> const pdu)
    {
        if (pdu.size() < atdecc::AecpMvuDu::LENGTH) {
            return;  // an AEM response
        }
        atdecc::AecpMvuDu du{};
        span_load(du, pdu.first(atdecc::AecpMvuDu::LENGTH));
        if (du.is_mvu() && du.is_unsolicited()) {
            auto const data = pdu.subspan(atdecc::AecpMvuDu::LENGTH);
            told.push_back(Told{.dest = dest, .command = du.command_type(), .data = {data.begin(), data.end()}});
        }
    }

    /// The notifications of @p command sent to @p dest, in order.
    [[nodiscard]] auto told_to(ieee::Eui48 const& dest, uint16_t const command) const -> std::vector<Told>
    {
        std::vector<Told> found{};
        std::ranges::copy_if(
            told, std::back_inserter(found), [&](Told const& each) { return each.dest == dest && each.command == command; });
        return found;
    }

    /// The stream input info of the last GET_STREAM_INPUT_INFO_EX notification sent to @p dest.
    [[nodiscard]] auto last_info_to(ieee::Eui48 const& dest) const -> atdecc::MvuGetStreamInputInfoExResponse
    {
        atdecc::MvuGetStreamInputInfoExResponse info{};
        auto const found = told_to(dest, atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX);
        if (!found.empty() && found.back().data.size() == atdecc::MvuGetStreamInputInfoExResponse::LENGTH) {
            span_load(info, std::span<uint8_t const>{found.back().data});
        }
        return info;
    }

    [[nodiscard]] auto infos_to(ieee::Eui48 const& dest) const -> size_t
    {
        return told_to(dest, atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX).size();
    }
};

}  // namespace

TEST(nanoavb_components_mvu_notify, a_bind_stream_is_told_to_the_other_controller_and_the_input_to_both_at_the_tick)
{
    WatchedMilanDevice watched;
    watched.device.receive(bind_stream_frame(1, REMOTE_TALKER));
    // 5.4.5.3: the command's notification, to the registered controllers but its sender.
    EXPECT_EQ(watched.told_to(WATCHER_MAC, atdecc::MVU_COMMAND_BIND_STREAM).size(), 1U);
    EXPECT_TRUE(watched.told_to(PEER_MAC, atdecc::MVU_COMMAND_BIND_STREAM).empty());
    EXPECT_EQ(watched.told.size(), 1U);

    // Table 5.21: the input has a talker and a Probing status now. Found at the tick, told to both.
    watched.device.handler->tick(ONE_SECOND_NS + 10'000'000);
    EXPECT_EQ(watched.infos_to(PEER_MAC), 1U);
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 1U);
    auto const probing = watched.last_info_to(WATCHER_MAC);
    EXPECT_EQ(probing.descriptor_index.get(), 1);
    EXPECT_EQ(probing.talker_entity_id, REMOTE_TALKER);
    EXPECT_EQ(probing.pbsta(), 2);  // PROBING_ACTIVE
    EXPECT_TRUE(watched.last_info_to(PEER_MAC) == probing);

    // Nothing changed: nothing more is said.
    watched.device.handler->tick(ONE_SECOND_NS + 20'000'000);
    EXPECT_EQ(watched.told.size(), 3U);
}

TEST(nanoavb_components_mvu_notify, the_input_is_told_again_when_its_acmp_status_changes_and_when_it_is_unbound)
{
    WatchedMilanDevice watched;
    watched.device.receive(bind_stream_frame(1, REMOTE_TALKER));
    watched.device.handler->tick(ONE_SECOND_NS + 10'000'000);
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 1U);

    // The first probe times out and is sent again: the input reads as before.
    watched.device.handler->tick(ONE_SECOND_NS + 200'000'000);
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 1U);
    // The second times out too: the ACMP status says so (5.5.3.6.25).
    watched.device.handler->tick(ONE_SECOND_NS + 400'000'000);
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 2U);
    EXPECT_EQ(watched.infos_to(PEER_MAC), 2U);
    EXPECT_EQ(watched.last_info_to(WATCHER_MAC).acmpsta(), atdecc::ACMP_STATUS_LISTENER_TALKER_TIMEOUT);

    // Unbound: the command's notification at once, the input's at the tick.
    watched.device.receive(stream_input_frame(atdecc::MVU_COMMAND_UNBIND_STREAM, 1));
    EXPECT_EQ(watched.told_to(WATCHER_MAC, atdecc::MVU_COMMAND_UNBIND_STREAM).size(), 1U);
    EXPECT_TRUE(watched.told_to(PEER_MAC, atdecc::MVU_COMMAND_UNBIND_STREAM).empty());
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 2U);
    watched.device.handler->tick(ONE_SECOND_NS + 410'000'000);
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 3U);
    EXPECT_EQ(watched.last_info_to(WATCHER_MAC).pbsta(), 0);  // PROBING_DISABLED
    EXPECT_EQ(watched.last_info_to(WATCHER_MAC).talker_entity_id, ieee::Eui64{});
}

TEST(nanoavb_components_mvu_notify, a_bind_over_acmp_is_told_as_the_changed_input_and_not_as_a_bind_stream)
{
    // BIND_RX_COMMAND is no MVU command, so 5.4.5.3 asks for no BIND_STREAM
    // notification; Table 5.21 has every registered controller told of the input.
    WatchedMilanDevice watched;
    watched.device.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_TRUE(watched.device.components->milan_acmp_listener->is_bound(0));
    EXPECT_TRUE(watched.told.empty());
    watched.device.handler->tick(ONE_SECOND_NS + 10'000'000);
    EXPECT_EQ(watched.infos_to(PEER_MAC), 1U);
    EXPECT_EQ(watched.infos_to(WATCHER_MAC), 1U);
    EXPECT_EQ(watched.told.size(), 2U);
    EXPECT_EQ(watched.last_info_to(WATCHER_MAC).descriptor_index.get(), 0);
    EXPECT_EQ(watched.last_info_to(WATCHER_MAC).talker_entity_id, REMOTE_TALKER);
}

namespace {

/// A watched Milan device whose sink 0 a controller binds over ACMP, with the probe it sends
/// kept so the test can answer it as the talker would.
struct BoundWatchedDevice
{
    WatchedMilanDevice watched{};
    std::vector<atdecc::AcmpCommandResponse> acmp_sent{};

    BoundWatchedDevice()
    {
        auto keep = [this](atdecc::AcmpCommandResponse const& pdu) {
            acmp_sent.push_back(pdu);
            return true;
        };
        watched.device.components->milan_acmp_listener->set_senders(keep, keep);
        watched.device.receive(acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    }
    BoundWatchedDevice(BoundWatchedDevice const&) = delete;
    auto operator=(BoundWatchedDevice const&) -> BoundWatchedDevice& = delete;

    /// The talker's PROBE_TX_RESPONSE to the probe last sent arrives.
    void probe_is_answered()
    {
        auto answer = acmp_sent.back();
        answer.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
        answer.stream_id = STREAM;
        answer.stream_dest_mac = DEST;
        answer.stream_vlan_id = 2;
        std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
        auto const wire = atdecc::acmp_serialize_2016(answer, buf);
        watched.device.receive({wire.begin(), wire.end()});
    }

    /// The Probing status of each GET_STREAM_INPUT_INFO_EX notification sent to the watcher, in order.
    [[nodiscard]] auto told_probing() const -> std::vector<uint8_t>
    {
        std::vector<uint8_t> statuses{};
        for (auto const& each : watched.told_to(WATCHER_MAC, atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX)) {
            atdecc::MvuGetStreamInputInfoExResponse info{};
            span_load(info, std::span<uint8_t const>{each.data});
            statuses.push_back(info.pbsta());
        }
        return statuses;
    }
};

constexpr uint8_t PROBING_ACTIVE = 2;
constexpr uint8_t PROBING_COMPLETED = 3;

}  // namespace

TEST(nanoavb_components_mvu_notify, a_probe_answered_a_cycle_after_its_bind_is_told_as_active_and_then_completed)
{
    // Table 5.21: the Probing status is one of the things a change of which is told. The change
    // is looked for once a cycle, after the cycle's frames (the reactor serves, then ticks).
    BoundWatchedDevice bound;
    bound.watched.device.handler->tick(ONE_SECOND_NS + 10'000'000);
    EXPECT_TRUE((bound.told_probing() == std::vector<uint8_t>{PROBING_ACTIVE}));

    bound.probe_is_answered();
    bound.watched.device.handler->tick(ONE_SECOND_NS + 20'000'000);
    EXPECT_TRUE((bound.told_probing() == std::vector<uint8_t>{PROBING_ACTIVE, PROBING_COMPLETED}));
    EXPECT_TRUE(bound.watched.device.components->milan_acmp_listener->is_settled(0));
}

TEST(nanoavb_components_mvu_notify, a_probe_answered_within_the_cycle_of_its_bind_is_told_once_as_completed)
{
    // The talker's answer is read in the cycle that sent the probe, before the look: the sink
    // was ACTIVE for less than a cycle, and a notification says what the input is, not what it
    // passed through. One notification, COMPLETED; the controller ends with the same state.
    BoundWatchedDevice bound;
    bound.probe_is_answered();
    EXPECT_TRUE(bound.told_probing().empty());
    bound.watched.device.handler->tick(ONE_SECOND_NS + 10'000'000);
    EXPECT_TRUE((bound.told_probing() == std::vector<uint8_t>{PROBING_COMPLETED}));
    EXPECT_TRUE(bound.watched.device.components->milan_acmp_listener->is_settled(0));

    // Nothing more is owed for the state that went by.
    bound.watched.device.handler->tick(ONE_SECOND_NS + 20'000'000);
    EXPECT_EQ(bound.told_probing().size(), 1U);
}

TEST(nanoavb_net_handlers, a_handler_whose_socket_did_not_open_can_still_be_reached)
{
    // On no interface nothing opens and the reactor is given nothing; the
    // accessors must answer for the handlers all the same.
    auto components = two_stream_components();
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    NanoAvbNetHandlers handlers{"no-such-interface-0", *components};
    handlers.add_to_reactor(reactor);
    EXPECT_FALSE(handlers.atdecc_handler().valid());
    EXPECT_FALSE(handlers.gptp_handler().valid());
    EXPECT_FALSE(handlers.mvrp_handler().valid());
    EXPECT_FALSE(handlers.msrp_handler().valid());
    EXPECT_EQ(handlers.atdecc_handler().tick_count(), 0);
}

// A socket that did not open is known by the error its open gave, and valid() is that as a bool.
// A test's send tap stands in for the socket: the handler then counts as open.
TEST(nanoavb_net_handlers, a_handler_whose_socket_did_not_open_says_why)
{
    auto components = two_stream_components();
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    NanoAvbNetHandlers handlers{"no-such-interface-0", *components};
    handlers.add_to_reactor(reactor);
    Status const atdecc = handlers.atdecc_handler().open_status();
    EXPECT_FALSE(atdecc.has_value());
    // The open's own error, not the not_connected of a socket that opened and was closed.
    EXPECT_TRUE(!atdecc.has_value() && atdecc.error() != std::make_error_code(std::errc::not_connected));
    EXPECT_FALSE(handlers.gptp_handler().open_status().has_value());
    EXPECT_FALSE(handlers.msrp_handler().open_status().has_value());
    EXPECT_EQ(handlers.mvrp_handler().valid(), handlers.mvrp_handler().open_status().has_value());

    handlers.mvrp_handler().set_send_tap([](ieee::Eui48 const&, std::span<uint8_t const>) { return true; });
    EXPECT_TRUE(handlers.mvrp_handler().open_status().has_value());
    EXPECT_TRUE(handlers.mvrp_handler().valid());
}

// socket_status(): open is success; never opened is the open's own error; opened and closed since
// is not_connected, so a socket that is not there never reads as open.
TEST(nanoavb_net_handlers, a_sockets_status_is_its_opens_error_or_not_connected)
{
    Status const refused{failure(std::make_error_code(std::errc::no_such_device))};
    EXPECT_TRUE(socket_status(true, Status{}).has_value());
    EXPECT_TRUE(socket_status(true, refused).has_value());  // a tap stands in for a socket that did not open
    EXPECT_TRUE(socket_status(false, refused) == refused);
    EXPECT_TRUE(socket_status(false, Status{}) == Status{failure(std::make_error_code(std::errc::not_connected))});
}

//
// setup_nanoavb_callbacks(): the components wired to the reactor's handlers,
// as an entity host wires them
//

namespace {

/// two_stream_components() wired by setup_nanoavb_callbacks() to handlers on
/// no interface: nothing opens, and the handlers are driven by hand.
struct WiredOnNoInterface
{
    std::unique_ptr<NanoAvbComponents> components{two_stream_components()};
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    NanoAvbNetHandlers handlers{"no-such-interface-0", *components};

    WiredOnNoInterface()
    {
        handlers.add_to_reactor(reactor);
        setup_nanoavb_callbacks(*components, handlers);
    }
    WiredOnNoInterface(WiredOnNoInterface const&) = delete;
    auto operator=(WiredOnNoInterface const&) -> WiredOnNoInterface& = delete;

    [[nodiscard]] auto advertised_grandmaster() const -> gptp::ClockIdentity
    {
        return components->adp_advertiser.adpdu().gptp_grandmaster_id;
    }
};

}  // namespace

TEST(nanoavb_wiring, the_grandmaster_the_announces_name_is_advertised_until_it_is_lost)
{
    WiredOnNoInterface wired;
    auto& gptp_handler = wired.handlers.gptp_handler();
    EXPECT_TRUE(wired.advertised_grandmaster() == gptp::ClockIdentity{});

    gptp_handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA));
    EXPECT_TRUE(wired.advertised_grandmaster() == kGmA);

    // logMessageInterval 0: held for three seconds of silence.
    gptp_handler.tick(4 * ONE_SECOND_NS);
    EXPECT_FALSE(gptp_handler.has_grandmaster());
    EXPECT_TRUE(wired.advertised_grandmaster() == gptp::ClockIdentity{});
}

TEST(nanoavb_wiring, a_new_path_trace_is_told_to_a_registered_controller_as_get_as_path)
{
    WiredOnNoInterface wired;
    auto& aem = wired.components->aem_handler;
    auto& gptp_handler = wired.handlers.gptp_handler();
    aem.set_get_as_path([&gptp_handler](uint16_t const index, AsPath& path) {
        std::ranges::copy(gptp_handler.path_trace(), std::back_inserter(path));
        return index == 0;
    });
    std::vector<ieee::Eui48> as_path_told_to{};
    aem.set_send_response([&as_path_told_to](ieee::Eui48 const& dest, std::span<uint8_t const> const pdu) {
        atdecc::AemDu du{};
        if (pdu.size() >= atdecc::AemDu::LENGTH) {
            span_load(du, pdu.first(atdecc::AemDu::LENGTH));
        }
        if (du.is_unsolicited() && du.command_code() == atdecc::AEM_COMMAND_GET_AS_PATH) {
            as_path_told_to.push_back(dest);
        }
        return true;
    });
    wired.handlers.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));

    AsPath through_bridge{};
    through_bridge.push_back(kGmA.to_eui64());
    through_bridge.push_back(ieee::Eui64{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x02});
    gptp_handler.observe_announce(ONE_SECOND_NS, announce_from(kGmA), through_bridge);
    EXPECT_TRUE((as_path_told_to == std::vector<ieee::Eui48>{WATCHER_MAC}));

    // The same path again is no change.
    gptp_handler.observe_announce(2 * ONE_SECOND_NS, announce_from(kGmA), through_bridge);
    EXPECT_EQ(as_path_told_to.size(), size_t{1});
}

//
// Two AVB interfaces - Milan v1.3 8.2, 8.3.3-8.3.5
//

namespace {

/// What each of an entity's two AVB interfaces sent, by protocol.
struct Sent
{
    std::vector<std::vector<uint8_t>> atdecc{};
    std::vector<std::vector<uint8_t>> mvrp{};
    std::vector<std::vector<uint8_t>> msrp{};
};

/// two_stream_components() on two AVB interfaces, each with its handlers on
/// no interface and a tap in place of every socket.
struct WiredOnTwoInterfaces
{
    std::unique_ptr<NanoAvbComponents> components{two_stream_components()};
    bool milan{false};
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    NanoAvbNetHandlers primary{"no-such-interface-0", *components, 0};
    NanoAvbNetHandlers secondary{"no-such-interface-1", *components, 1};
    std::array<Sent, 2> sent{};

    explicit WiredOnTwoInterfaces(bool const run_milan = false)
        : milan{run_milan}
    {
        if (milan) {
            components->use_milan_acmp();
        }
        EXPECT_TRUE(components->add_avb_interface() == StatusValue<uint16_t>{uint16_t{1}});
        wire(primary, sent[0]);
        wire(secondary, sent[1]);
    }
    WiredOnTwoInterfaces(WiredOnTwoInterfaces const&) = delete;
    auto operator=(WiredOnTwoInterfaces const&) -> WiredOnTwoInterfaces& = delete;

    void wire(NanoAvbNetHandlers& handlers, Sent& to)
    {
        handlers.add_to_reactor(reactor);
        handlers.atdecc_handler().set_send_tap(keep(to.atdecc));
        handlers.mvrp_handler().set_send_tap(keep(to.mvrp));
        handlers.msrp_handler().set_send_tap(keep(to.msrp));
        setup_nanoavb_callbacks(*components, handlers);
    }

    static auto keep(std::vector<std::vector<uint8_t>>& frames) -> TappableRawnetContext::SendTapFn
    {
        return [&frames](ieee::Eui48 const& /*dest*/, std::span<uint8_t const> const payload) {
            frames.emplace_back(payload.begin(), payload.end());
            return true;
        };
    }
};

/// The interface_index of the ADPDU @p frame.
auto adp_interface_index(std::vector<uint8_t> const& frame) -> uint16_t
{
    atdecc::AdpDu adp{};
    span_load(adp, std::span<uint8_t const>{frame});
    return adp.interface_index.get();
}

}  // namespace

// IEEE 1722.1-2021 6.2.2.20: each AVB interface advertises the entity with its own interface_index, out of itself.
TEST(nanoavb_two_interfaces, each_interface_advertises_the_entity_out_of_itself)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    EXPECT_EQ(wired.components->avb_interface_count(), size_t{2});
    EXPECT_TRUE(&wired.components->adp(1) != &wired.components->adp_advertiser);
    EXPECT_TRUE(&wired.components->mvrp(1) != &wired.components->mvrp_handler);
    EXPECT_TRUE(&wired.components->msrp(1) != &wired.components->msrp_handler);
    EXPECT_TRUE(wired.components->adp(1).adpdu().entity_id == wired.components->adp_advertiser.adpdu().entity_id);
    (void)wired.components->adp(1).start(sm::TimePoint{std::chrono::seconds{1}});
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{0});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});
    EXPECT_TRUE(!wired.sent[1].atdecc.empty() && adp_interface_index(wired.sent[1].atdecc.front()) == 1);
    (void)wired.components->adp(0).start(sm::TimePoint{std::chrono::seconds{1}});
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_TRUE(!wired.sent[0].atdecc.empty() && adp_interface_index(wired.sent[0].atdecc.front()) == 0);
}

// Milan v1.3 8.3.2.5: an AECP command is answered out of the AVB interface it came in on, and an ACMP command is taken
// on the interface of its stream alone (here interface 0's).
TEST(nanoavb_two_interfaces, an_aecp_command_is_answered_out_of_the_interface_it_came_in_on)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{0});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});  // the REGISTER_UNSOLICITED_NOTIFICATION response
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});

    (void)wired.components->acmp_talker.configure_stream(0, ieee::Eui64{}, ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x01});
    constexpr ieee::Eui64 LISTENER{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x22};
    wired.secondary.atdecc_handler().dispatch_frame(
        ONE_SECOND_NS, PEER_MAC, acmp_frame(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, ENTITY, LISTENER));
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});  // no ACMP response anywhere
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.components->aem_handler.avb_interface_count(), 2);  // IDENTIFY goes out of both
}

// A controller that departs, or ages out, on one network loses its registration there and keeps the other.
TEST(nanoavb_two_interfaces, a_controller_gone_from_one_interface_keeps_its_registration_on_the_other)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto& aem = wired.components->aem_handler;
    auto adp_from_watcher = [](uint8_t const message_type) {
        atdecc::AdpDu adp{};
        if (message_type == atdecc::ADP_MESSAGE_TYPE_ENTITY_DEPARTING) {
            adp.init_entity_departing(WATCHER);
        } else {
            adp.init_entity_available(WATCHER, 2);  // valid for 4 s
        }
        std::vector<uint8_t> frame(atdecc::AdpDu::LENGTH);
        span_store(std::span<uint8_t>{frame}, adp);
        return frame;
    };
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{2});
    wired.secondary.atdecc_handler().dispatch_frame(
        ONE_SECOND_NS, WATCHER_MAC, adp_from_watcher(atdecc::ADP_MESSAGE_TYPE_ENTITY_DEPARTING));
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{1});

    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    wired.secondary.atdecc_handler().dispatch_frame(
        ONE_SECOND_NS, WATCHER_MAC, adp_from_watcher(atdecc::ADP_MESSAGE_TYPE_ENTITY_AVAILABLE));
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{2});
    wired.secondary.atdecc_handler().tick(20 * ONE_SECOND_NS);  // silent past its valid time: aged out there
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{1});
}

// Milan v1.3 5.4.5.4: "If the controller does not reply then the PAAD-AE shall remove it from the list of registered
// controllers and send an unsolicited DEREGISTER_UNSOLICITED_NOTIFICATION to this controller only." Nothing else
// removes it: a controller whose ADP departs or ages out stays registered until the monitor finds it silent.
TEST(nanoavb_two_interfaces, under_milan13_a_departed_controller_stays_registered_for_the_monitor)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto& aem = wired.components->aem_handler;
    aem.set_profile(AemCommandHandler::Profile::milan13);
    auto adp_from_watcher = [](bool const departing) {
        atdecc::AdpDu adp{};
        if (departing) {
            adp.init_entity_departing(WATCHER);
        } else {
            adp.init_entity_available(WATCHER, 2);  // valid for 4 s
        }
        std::vector<uint8_t> frame(atdecc::AdpDu::LENGTH);
        span_store(std::span<uint8_t>{frame}, adp);
        return frame;
    };
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, adp_from_watcher(true));
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{2});

    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, adp_from_watcher(false));
    wired.primary.atdecc_handler().tick(20 * ONE_SECOND_NS);  // silent past its valid time: aged out there
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{2});
}

// Milan v1.3 8.3.2.3.5: a controller registers for unsolicited notifications on each interface it reaches the entity
// by; each registration hears them out of its own interface, and a deregistration on one leaves the other.
TEST(nanoavb_two_interfaces, each_registration_is_notified_out_of_its_own_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto& aem = wired.components->aem_handler;
    aem.set_get_as_path([](uint16_t const index, AsPath& path) {
        path.push_back(kGmA.to_eui64());
        return index == 0;
    });
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, WATCHER_MAC, register_frame(WATCHER));
    EXPECT_EQ(aem.unsolicited_registration_count(), size_t{2});
    wired.sent = {};
    (void)aem.notify_as_path_changed(0);
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});

    EXPECT_EQ(aem.remove_unsolicited_registrations_for(WATCHER, 1), size_t{1});
    wired.sent = {};
    (void)aem.notify_as_path_changed(0);
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{0});
}

// Milan v1.3 8.3.3, 8.3.5: MVRP and MSRP run on each interface, with nothing between them.
TEST(nanoavb_two_interfaces, each_interface_declares_its_own_vlans_and_streams)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto const t0 = sm::TimePoint{std::chrono::seconds{1}};
    (void)wired.components->mvrp(1).register_vlan(5, t0);
    TalkerStreamSrpInfo info;
    info.stream_id.set_system_address(ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01});
    info.max_frame_size = 416;
    info.max_interval_frames = 1;
    (void)wired.components->msrp(1).talker_advertise(info, t0);
    for (int ms = 0; ms <= 2000; ms += 100) {
        wired.components->mvrp(1).tick(t0 + std::chrono::milliseconds{ms});
        wired.components->msrp(1).tick(t0 + std::chrono::milliseconds{ms});
    }
    EXPECT_TRUE(!wired.sent[1].mvrp.empty());
    EXPECT_TRUE(!wired.sent[1].msrp.empty());
    EXPECT_EQ(wired.sent[0].mvrp.size(), size_t{0});
    EXPECT_EQ(wired.sent[0].msrp.size(), size_t{0});

    auto const interface_1_sent = wired.sent[1].mvrp.size();
    (void)wired.components->mvrp(0).register_vlan(7, t0);
    for (int ms = 0; ms <= 2000; ms += 100) {
        wired.components->mvrp(0).tick(t0 + std::chrono::milliseconds{ms});
    }
    EXPECT_TRUE(!wired.sent[0].mvrp.empty());  // interface 0's MVRP out of interface 0
    EXPECT_EQ(wired.sent[1].mvrp.size(), interface_1_sent);
}

// The ACMP and AEM machines are ticked once, by interface 0's ATDECC handler: a further interface's tick leaves a
// held CONNECT_TX to it (IEEE 1722.1-2021 8.2.2).
TEST(nanoavb_two_interfaces, only_interface_0_ticks_the_commands)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto& talker = wired.components->acmp_talker;
    talker.set_address_ready([](uint16_t /*stream_index*/) { return false; });
    constexpr ieee::Eui64 LISTENER{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x22};
    wired.primary.atdecc_handler().dispatch_frame(
        ONE_SECOND_NS, PEER_MAC, acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ENTITY, LISTENER));
    EXPECT_EQ(talker.held_connects(), size_t{1});
    wired.secondary.atdecc_handler().tick(3 * ONE_SECOND_NS);  // past the 1.8 s the talker waits
    EXPECT_EQ(talker.held_connects(), size_t{1});
    wired.primary.atdecc_handler().tick(3 * ONE_SECOND_NS);
    EXPECT_EQ(talker.held_connects(), size_t{0});  // answered TALKER_DEST_MAC_FAIL
}

// Milan v1.3 8.3.4: each interface is its own gPTP end station; its grandmaster is its ADP's.
TEST(nanoavb_two_interfaces, each_interface_advertises_its_own_grandmaster)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    wired.secondary.gptp_handler().observe_announce(ONE_SECOND_NS, announce_from(kGmA));
    EXPECT_TRUE(wired.components->adp(1).adpdu().gptp_grandmaster_id == kGmA);
    EXPECT_TRUE(wired.components->adp(0).adpdu().gptp_grandmaster_id == gptp::ClockIdentity{});
    report_grandmaster(*wired.components, kGmA, 0, 0);
    EXPECT_TRUE(wired.components->adp(0).adpdu().gptp_grandmaster_id == kGmA);
}

namespace {

/// Stream input N on AVB interface N, both bound to REMOTE_TALKER, whose advertisement on kGmA is heard on
/// interface 1 alone at one second, good for ten, while this entity has no grandmaster.
struct TwoWaitingInputs
{
    WiredOnTwoInterfaces wired{true};

    explicit TwoWaitingInputs(bool const recheck)
    {
        auto& components = *wired.components;
        auto& listener = *components.milan_acmp_listener;
        listener.set_sink_interface_of([](uint16_t const stream) { return stream; });
        listener.set_gptp_state([&components](uint16_t const avb_interface) {
            auto const& own = components.adp(avb_interface).adpdu();
            return atdecc::MilanGptpState{.grandmaster_id = own.gptp_grandmaster_id, .domain_number = own.gptp_domain_number.get()};
        });
        for (uint16_t input = 0; input < 2; ++input) {
            EXPECT_TRUE(listener.restore_binding(
                atdecc::MilanBinding{.listener_unique_id = input, .talker_entity_id = REMOTE_TALKER}, sm::TimePoint{}));
        }
        wired.primary.atdecc_handler().set_recheck_adp_on_grandmaster_change(recheck);
        wired.secondary.atdecc_handler().set_recheck_adp_on_grandmaster_change(recheck);
        advertise();
        tick(2);
    }

    void advertise()
    {
        atdecc::AdpDu adp{};
        adp.init_entity_available(REMOTE_TALKER, 5);
        adp.gptp_grandmaster_id = kGmA;
        std::array<uint8_t, atdecc::AdpDu::LENGTH> frame{};
        span_store(std::span<uint8_t>{frame}, adp);
        wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, frame);
    }

    void tick(int64_t const seconds)
    {
        wired.primary.atdecc_handler().tick(seconds * ONE_SECOND_NS);
        wired.secondary.atdecc_handler().tick(seconds * ONE_SECOND_NS);
    }

    /// kGmA reported for both interfaces, by a caller that is not the Announce handler.
    void both_on_the_talkers_grandmaster(uint8_t const domain = 0)
    {
        report_grandmaster(*wired.components, kGmA, domain, 0);
        report_grandmaster(*wired.components, kGmA, domain, 1);
    }

    [[nodiscard]] auto discovered(uint16_t const input) const -> bool
    {
        return wired.components->milan_acmp_listener->sink(input)->discovery_state() == atdecc::MilanDiscoveryState::TkDiscovered;
    }
};

}  // namespace

// Milan v1.3 8.3.2.2, 8.3.4: what each interface heard is looked at again for the stream inputs of that interface,
// at the first tick after its own grandmaster changed.
TEST(nanoavb_two_interfaces, a_recheck_uses_what_its_own_interface_heard)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    TwoWaitingInputs rig{true};
    EXPECT_FALSE(rig.discovered(1));
    rig.both_on_the_talkers_grandmaster();
    rig.tick(3);
    EXPECT_FALSE(rig.discovered(0));  // nothing was heard on interface 0
    EXPECT_TRUE(rig.discovered(1));
}

// The domain is half of what 5.6.4.5.1 step 1 compares: a change of it alone is looked at too.
TEST(nanoavb_two_interfaces, a_recheck_follows_a_change_of_domain_alone)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    TwoWaitingInputs rig{true};
    rig.both_on_the_talkers_grandmaster(1);
    rig.tick(3);
    EXPECT_FALSE(rig.discovered(1));
    rig.both_on_the_talkers_grandmaster();
    rig.tick(4);
    EXPECT_TRUE(rig.discovered(1));
}

// The change is what is followed, not the state: a sink that starts to wait afterwards waits as the text says.
TEST(nanoavb_two_interfaces, a_recheck_comes_once_with_the_change)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    TwoWaitingInputs rig{true};
    rig.both_on_the_talkers_grandmaster();
    rig.tick(3);
    EXPECT_TRUE(rig.discovered(1));
    EXPECT_TRUE(rig.wired.components->milan_acmp_listener->restore_binding(
        atdecc::MilanBinding{.listener_unique_id = 1, .talker_entity_id = REMOTE_TALKER}, sm::TimePoint{std::chrono::seconds{3}}));
    rig.tick(4);
    EXPECT_FALSE(rig.discovered(1));
}

// Good for ten seconds from when it was heard, and no longer; and never looked at with the switch off.
TEST(nanoavb_two_interfaces, a_recheck_takes_nothing_lapsed_and_nothing_with_the_switch_off)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    TwoWaitingInputs late{true};
    late.both_on_the_talkers_grandmaster();
    late.tick(11);
    EXPECT_FALSE(late.discovered(1));

    TwoWaitingInputs off{false};
    off.both_on_the_talkers_grandmaster();
    off.tick(3);
    EXPECT_FALSE(off.discovered(1));
}

// IEEE 1722.1-2021 6.2.2.19: the ADPDU names the entity's IDENTIFY control, and 6.2.2.9 has
// AEM_IDENTIFY_CONTROL_INDEX_VALID say that it does. An interface added after the control was found advertises
// it as interface 0 does; an entity with no such control claims none on either.
TEST(nanoavb_two_interfaces, a_further_interface_advertises_the_identify_control_interface_0_does)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    constexpr uint32_t VALID = atdecc::entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID;
    auto none = two_stream_components();
    EXPECT_TRUE(none->add_avb_interface().has_value());
    EXPECT_EQ(none->adp(0).adpdu().entity_capabilities.get() & VALID, 0U);
    EXPECT_EQ(none->adp(1).adpdu().entity_capabilities.get() & VALID, 0U);

    auto found = two_stream_components();
    found->adp_advertiser.set_identify_control_index(5);
    EXPECT_TRUE(found->add_avb_interface().has_value());
    EXPECT_EQ(found->adp(1).adpdu().entity_capabilities.get() & VALID, VALID);
    EXPECT_EQ(found->adp(1).adpdu().identify_control_index.get(), 5);
}

// MAX_AVB_INTERFACES is the most; a further interface advertises as Milan does once the entity is a Milan one,
// whichever came first.
TEST(nanoavb_two_interfaces, interfaces_are_added_up_to_the_most_and_advertise_alike)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto early = two_stream_components();
    early->use_milan_acmp();
    EXPECT_TRUE(early->add_avb_interface().has_value());
    EXPECT_FALSE(early->add_avb_interface().has_value());
    EXPECT_EQ(early->avb_interface_count(), MAX_AVB_INTERFACES);
    auto late = two_stream_components();
    EXPECT_TRUE(late->add_avb_interface().has_value());
    EXPECT_EQ(late->adp(1).adpdu().valid_time(), late->adp(0).adpdu().valid_time());
    late->use_milan_acmp();
    EXPECT_EQ(early->adp(1).adpdu().valid_time(), early->adp(0).adpdu().valid_time());
    EXPECT_EQ(late->adp(1).adpdu().valid_time(), late->adp(0).adpdu().valid_time());
    EXPECT_NE(two_stream_components()->adp(0).adpdu().valid_time(), late->adp(1).adpdu().valid_time());
}

namespace {

/// An ACMP @p type for talker stream @p talker_unique_id and listener stream @p listener_unique_id, on the wire.
auto acmp_frame_for(
    uint8_t const type,
    ieee::Eui64 const& talker,
    uint16_t const talker_unique_id,
    ieee::Eui64 const& listener,
    uint16_t const listener_unique_id) -> std::vector<uint8_t>
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.init_command(type);
    cmd.controller_entity_id = CONTROLLER;
    cmd.talker_entity_id = talker;
    cmd.talker_unique_id = talker_unique_id;
    cmd.listener_entity_id = listener;
    cmd.listener_unique_id = listener_unique_id;
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    auto const wire = atdecc::acmp_serialize_2016(cmd, buf);
    return {wire.begin(), wire.end()};
}

constexpr ieee::Eui64 OTHER_LISTENER{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x22};

}  // namespace

// Milan v1.3 8.3.2.5: a command for one of the entity's talker streams is taken on that stream's interface alone and
// answered out of it.
TEST(nanoavb_two_interfaces, a_talker_command_is_taken_and_answered_on_its_streams_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto& talker = wired.components->acmp_talker;
    (void)talker.configure_stream(0, ieee::Eui64{}, ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x01});
    (void)talker.configure_stream(1, ieee::Eui64{}, ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x02});
    wired.components->set_talker_stream_interface(1, 1);
    auto const get_tx_state = [](uint16_t const stream) {
        return acmp_frame_for(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, ENTITY, stream, OTHER_LISTENER, 0);
    };
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_tx_state(1));
    EXPECT_EQ(wired.sent[0].atdecc.size() + wired.sent[1].atdecc.size(), size_t{0});
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_tx_state(1));
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{0});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_tx_state(0));
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_tx_state(0));
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
}

// The same for a listener stream: a command to it is taken on its interface, and answered out of it.
TEST(nanoavb_two_interfaces, a_listener_command_is_taken_and_answered_on_its_streams_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    wired.components->set_listener_stream_interface(1, 1);
    auto const get_rx_state = acmp_frame_for(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND, REMOTE_TALKER, 0, ENTITY, 1);
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_rx_state);
    EXPECT_EQ(wired.sent[0].atdecc.size() + wired.sent[1].atdecc.size(), size_t{0});
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_rx_state);
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{0});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});
}

// Milan v1.3 8.3.2.5 for a stream input: a controller's command to it is treated the same on either interface, and
// answered out of the interface it came in on. Outside a dispatch, the listener's ACMP leaves by its stream's interface.
TEST(nanoavb_two_interfaces, a_milan_listener_command_is_taken_on_either_interface_and_answered_where_it_came_in)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired{true};
    wired.components->set_listener_stream_interface(1, 1);
    auto const get_rx_state = acmp_frame_for(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND, REMOTE_TALKER, 0, ENTITY, 1);
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_rx_state);
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{0});

    atdecc::AcmpCommandResponse response{};
    response.init_command(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE);
    response.listener_entity_id = ENTITY;
    response.listener_unique_id = 1;
    EXPECT_TRUE(wired.components->send_acmp(response));  // no command being dispatched now: by its stream
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});

    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, get_rx_state);
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{1});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{2});
}

namespace {

/// The ACMP PDUs among @p frames, as parsed.
auto acmp_among(std::vector<std::vector<uint8_t>> const& frames) -> std::vector<atdecc::AcmpCommandResponse>
{
    std::vector<atdecc::AcmpCommandResponse> pdus{};
    for (auto const& frame : frames) {
        if (frame.size() >= atdecc::AcmpDu::LENGTH && frame[0] == avtp::AvtpSubtype::acmp) {
            atdecc::AcmpDu du{};
            span_load(du, std::span<uint8_t const>{frame});
            pdus.push_back(atdecc::acmp_command_response_from_pdu(du));
        }
    }
    return pdus;
}

}  // namespace

// Milan v1.3 8.3.2.2, 8.3.2.5, 8.3.5.2: a sink on interface 1 hears its talker's ADP there alone, probes it out of
// interface 1, and once settled has its VLAN declared by interface 1's MVRP.
TEST(nanoavb_two_interfaces, a_milan_sink_on_interface_1_discovers_probes_and_declares_there)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired{true};
    wired.components->set_listener_stream_interface(1, 1);
    auto& listener = *wired.components->milan_acmp_listener;
    listener.set_random_delay([]() { return std::chrono::milliseconds{50}; });
    for (uint16_t sink = 0; sink < 2; ++sink) {
        EXPECT_TRUE(
            listener.restore_binding(atdecc::MilanBinding{.listener_unique_id = sink, .talker_entity_id = REMOTE_TALKER}, {}));
    }
    atdecc::AdpDu adp{};
    adp.init_entity_available(REMOTE_TALKER, 5);
    adp.available_index = 1;
    std::array<uint8_t, atdecc::AdpDu::LENGTH> buf{};
    span_store(std::span<uint8_t>{buf}, adp);
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, buf);
    EXPECT_EQ(listener.sink(0)->state(), atdecc::MilanSinkState::PrbWDelay);
    EXPECT_EQ(listener.sink(1)->state(), atdecc::MilanSinkState::PrbWAvail);
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, buf);
    EXPECT_EQ(listener.sink(1)->state(), atdecc::MilanSinkState::PrbWDelay);

    wired.primary.atdecc_handler().tick(ONE_SECOND_NS + 50'000'000);
    auto const probes_1 = acmp_among(wired.sent[1].atdecc);
    auto const probe = std::ranges::find(probes_1, uint16_t{1}, [](auto const& pdu) { return pdu.listener_unique_id.get(); });
    EXPECT_TRUE(probe != probes_1.end());
    EXPECT_TRUE(
        std::ranges::none_of(acmp_among(wired.sent[0].atdecc), [](auto const& pdu) { return pdu.listener_unique_id.get() == 1; }));
    if (probe == probes_1.end()) {
        return;
    }
    auto answer = *probe;
    answer.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    answer.stream_id = STREAM;
    answer.stream_dest_mac = DEST;
    answer.stream_vlan_id = 7;
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> wire_buf{};
    auto const wire = atdecc::acmp_serialize_2016(answer, wire_buf);
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS + 60'000'000, PEER_MAC, wire);  // not its interface
    EXPECT_FALSE(listener.sink(1)->is_settled());
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS + 60'000'000, PEER_MAC, wire);
    EXPECT_TRUE(listener.sink(1)->is_settled());
    EXPECT_EQ(wired.components->mvrp(1).sink_vlans().size(), 1U);
    EXPECT_TRUE(wired.components->mvrp(0).sink_vlans().empty());
}

// IEEE 1722.1-2021 8.2.2 on two interfaces: a CONNECT_TX held for its stream's address is answered, when interface 0's
// handler ticks the talker, out of the stream's interface.
TEST(nanoavb_two_interfaces, a_held_connect_is_answered_out_of_its_streams_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto& talker = wired.components->acmp_talker;
    (void)talker.configure_stream(1, ieee::Eui64{}, ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x02});
    talker.set_address_ready([](uint16_t /*stream_index*/) { return false; });
    wired.components->set_talker_stream_interface(1, 1);
    wired.secondary.atdecc_handler().dispatch_frame(
        ONE_SECOND_NS, PEER_MAC, acmp_frame_for(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ENTITY, 1, OTHER_LISTENER, 0));
    EXPECT_EQ(talker.held_connects(), size_t{1});
    wired.primary.atdecc_handler().tick(3 * ONE_SECOND_NS);
    EXPECT_EQ(talker.held_connects(), size_t{0});
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{0});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});  // TALKER_DEST_MAC_FAIL
}

// ACMP addressed to none of the entity's streams is interface 0's; what the entity sends leaves by its stream's
// interface: a talker's response by the talker stream's, a listener's command or response by the listener stream's.
TEST(nanoavb_two_interfaces, acmp_is_routed_by_the_stream_it_names)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired;
    auto const& components = *wired.components;
    wired.components->set_talker_stream_interface(1, 1);
    wired.components->set_listener_stream_interface(0, 1);
    atdecc::AcmpCommandResponse pdu{};
    pdu.init_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    pdu.talker_entity_id = REMOTE_TALKER;
    pdu.listener_entity_id = OTHER_LISTENER;
    EXPECT_TRUE(components.acmp_received_on(pdu, 0));
    EXPECT_FALSE(components.acmp_received_on(pdu, 1));

    pdu.listener_entity_id = ENTITY;  // our listener's CONNECT_TX to a talker, and the talker's response
    pdu.listener_unique_id = 0;
    EXPECT_EQ(components.acmp_interface_for(pdu), 1);
    pdu.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    EXPECT_TRUE(components.acmp_received_on(pdu, 1));
    EXPECT_FALSE(components.acmp_received_on(pdu, 0));

    pdu.talker_entity_id = ENTITY;  // our talker's response
    pdu.talker_unique_id = 1;
    pdu.listener_entity_id = OTHER_LISTENER;
    EXPECT_EQ(components.acmp_interface_for(pdu), 1);
    pdu.talker_unique_id = 0;
    EXPECT_EQ(components.acmp_interface_for(pdu), 0);
    pdu.set_message_type(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE);  // our listener's response
    pdu.listener_entity_id = ENTITY;
    EXPECT_EQ(components.acmp_interface_for(pdu), 1);
}

// Milan v1.3 8.3.2.5 under Milan connection management: a PROBE_TX for a talker stream on interface 1 is taken there
// and answered out of it, by the Milan talker interface 0's handler holds the senders of.
TEST(nanoavb_two_interfaces, a_milan_probe_is_taken_and_answered_on_its_streams_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired{true};
    (void)wired.components->configure_talker_stream(1, ieee::Eui64{}, ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x02}, 2);
    wired.components->set_talker_stream_interface(1, 1);
    auto const probe = acmp_frame_for(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ENTITY, 1, OTHER_LISTENER, 0);
    wired.primary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, probe);
    EXPECT_EQ(wired.sent[0].atdecc.size() + wired.sent[1].atdecc.size(), size_t{0});
    wired.secondary.atdecc_handler().dispatch_frame(ONE_SECOND_NS, PEER_MAC, probe);
    EXPECT_EQ(wired.sent[0].atdecc.size(), size_t{0});
    EXPECT_EQ(wired.sent[1].atdecc.size(), size_t{1});
    if (!wired.sent[1].atdecc.empty()) {  // the Milan talker's answer
        atdecc::AcmpDu du{};
        span_load(du, std::span<uint8_t const>{wired.sent[1].atdecc.front()});
        auto const answer = atdecc::acmp_command_response_from_pdu(du);
        EXPECT_EQ(answer.message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
        EXPECT_EQ(answer.status(), atdecc::ACMP_STATUS_SUCCESS);
    }
    EXPECT_EQ(wired.components->acmp_talker.connection_count(1), size_t{0});  // the IEEE talker stays idle
}

// The Milan listener's sinks follow their talkers' ADP heard on interface 0 until the listener runs per interface: an
// advertisement heard on interface 1 discovers no bound sink's talker.
TEST(nanoavb_two_interfaces, a_milan_sink_hears_its_talkers_adp_on_interface_0)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    WiredOnTwoInterfaces wired{true};
    auto const& sink = *wired.components->milan_acmp_listener->sink(0);
    wired.primary.atdecc_handler().dispatch_frame(
        ONE_SECOND_NS, PEER_MAC, acmp_frame(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, REMOTE_TALKER, ENTITY));
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::TkNotDiscovered);
    atdecc::AdpDu adp{};
    adp.init_entity_available(REMOTE_TALKER, 5);
    adp.available_index = 1;
    std::vector<uint8_t> frame(atdecc::AdpDu::LENGTH);
    span_store(std::span<uint8_t>{frame}, adp);
    wired.secondary.atdecc_handler().dispatch_frame(2 * ONE_SECOND_NS, PEER_MAC, frame);
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::TkNotDiscovered);
    wired.primary.atdecc_handler().dispatch_frame(2 * ONE_SECOND_NS, PEER_MAC, frame);
    EXPECT_EQ(sink.discovery_state(), atdecc::MilanDiscoveryState::TkDiscovered);
}

TEST_MAIN(statusbar_nanoavb, nanoavb_components_functional_test)
