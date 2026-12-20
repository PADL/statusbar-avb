// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The kit's talker streams and the SR class domain: ACMP's picture of each
// stream and the MSRP Talker Advertise carry the VLAN and priority the
// frames are tagged with, configured or adopted from the wire (Milan v1.3
// 4.2.7.2.1), never the headers' defaults. Connection management: which
// ACMP a kit runs, and a listener kit and a talker kit taken through a
// connection under each, their PDUs carried between them by hand.

#include "statusbar/atdecc/atdecc_aecp_mvu.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_choices_test_support.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_interface_watch.hpp"
#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"
#include "statusbar/avb_entity/avb_entity_maap.hpp"
#include "statusbar/avb_entity/avb_entity_ptp4l_grandmaster.hpp"
#include "statusbar/avb_entity/avb_entity_runner.hpp"
#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/avb_entity/avb_entity_stream_counters.hpp"
#include "statusbar/avb_entity/avb_entity_stream_formats_file.hpp"
#include "statusbar/avb_entity/avb_entity_stream_info.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avb_entity/avb_entity_upkeep.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_common_header.hpp"
#include "statusbar/avtp/avtp_crf.hpp"
#include "statusbar/avtp/avtp_crf_stream_output.hpp"
#include "statusbar/avtp/avtp_maap.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/logging/logging_collector.hpp"
#include "statusbar/logging/logging_sink.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_test_port.hpp"
#include "statusbar/net/net_vlan_link.hpp"
#include "statusbar/ptpclient/ptpclient_management.hpp"
#include "statusbar/ptpclient/ptpclient_management_test_support.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/srp/srp_msrp_carried_test_support.hpp"
#include "statusbar/srp/srp_msrp_participant.hpp"
#include "statusbar/srp/srp_mvrp.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_data.hpp"
#include "statusbar/tsn/tsn_stream_id.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#if defined(__linux__)
#    include <sys/socket.h>
#    include <sys/un.h>
#endif

using namespace statusbar;
using namespace statusbar::avb_entity;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;
using statusbar::nanoavb::DomainInfo;
using TimePoint = statusbar::sm::TimePoint;

namespace {

auto load_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Talker-only descriptor blob (committed fixture; source: examples/tone.json).
auto entity_tone_bin_path() -> std::filesystem::path
{
    return statusbar::test::functional_test_data(__FILE__, "testdata/entity_tone.bin");
}

/// The reactor's clock for a kit started in a test: deterministic, 1 ms a read.
struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

/// A MAAP set-up's port with no socket: the handler the set-up made (seeded,
/// prepared, wired) is kept here, and the test drives it as the reactor would.
struct HeldMaapPort
{
    std::unique_ptr<avtp::MaapHandler> handler{};

    /// Take the handler of each set-up @p maap makes from now on.
    void open(MaapAddressAcquirer& maap)
    {
        maap.set_port_opener([this](std::unique_ptr<avtp::MaapHandler> made) {
            handler = std::move(made);
            handler->set_send([](Eui48 const&, std::span<uint8_t const>) { return true; });
            return true;
        });
    }

    /// PortOperational! at @p from_ns, then the probes and the announce until the block is defended (B.3).
    void defend(int64_t const from_ns) const
    {
        constexpr int64_t SEC = 1'000'000'000;
        handler->port_operational(from_ns);
        for (int k = 1; (k <= 12) && (!handler->is_acquired()); ++k) {
            handler->tick(from_ns + (k * SEC));
        }
    }

    /// An ANNOUNCE of the defended block at @p now_ns from a station whose MAC wins the
    /// comparison (B.3.6.4), so the block is lost and another is probed (Table B.7 rAnnounce).
    void lose(int64_t const now_ns) const
    {
        avtp::MaapDu du{};
        du.init_announce(avtp::StreamId{}, handler->address(), handler->count());
        std::array<uint8_t, avtp::MaapDu::LENGTH> frame{};
        (void)protocol::store_unchecked(frame, du);
        handler->receive(Eui48{}, frame, now_ns);
    }
};

/// A kit over the tone blob, the way the tone generator builds its own, with
/// the collaborators the kit binds declared before it. start() brings up its
/// control plane on an interface that does not exist: every socket fails to
/// open (the handlers say so and carry on), so no frame leaves the test, and
/// the protocol handlers are fed by hand.
class KitUnderTest
{
  public:
    /// @p crf_clock_source: the clock source index that follows the CRF input, in force from the
    /// start (the kit is made with clock source 0 active); none by default.
    /// @p edit_talkers, @p edit_listeners: a change to the table the blob gives, made before the kit is (a stream moved to
    /// another AVB interface, a redundant pair named).
    using SpecsEdit = std::function<void(StreamSpecs&)>;
    explicit KitUnderTest(
        AvbEntityAudioIOConfig config,
        std::optional<uint16_t> const crf_clock_source = std::nullopt,
        SpecsEdit const& edit_talkers = {},
        SpecsEdit const& edit_listeners = {})
        : config_{std::move(config)}
        , storage_{*atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{config_.descriptor_storage_blob})}
        , handler_{storage_, config_.entity_id, config_.entity_model_id, "1.0", "kit test", std::nullopt, true}
        , talker_specs_{edited(*talker_stream_specs(storage_, 0), edit_talkers)}
        , listener_specs_{edited(*listener_stream_specs(storage_, 0), edit_listeners)}
        , kit_{
              config_,
              handler_,
              talker_specs_,
              listener_specs_,
              48000,
              0,
              crf_clock_source,
              media_clock_,
              last_gptp_ns_,
              nullptr,
              std::pmr::get_default_resource()}
    {}

    auto operator->() noexcept -> AvbEntityKit* { return &kit_; }
    [[nodiscard]] auto talker_specs() const noexcept -> StreamSpecs const& { return talker_specs_; }

    /// One media tick at gPTP time @p gptp_ns, as an entity's media thread makes it: the rate
    /// from the kit, then the generator advanced by a 48 kHz Class A packet. Returns the rate.
    auto media_tick(int64_t const gptp_ns) -> double
    {
        last_gptp_ns_.store(gptp_ns, std::memory_order_relaxed);
        double const r = kit_.media_rate(1.0);
        (void)media_clock_.advance(static_cast<uint64_t>(gptp_ns), r, 6);
        return r;
    }

    /// Bring the control plane up (or up again), as the tool does at @p now.
    [[nodiscard]] auto start(TimePoint const now) -> bool { return kit_.start(reactor_, now).has_value(); }
    [[nodiscard]] auto stop(TimePoint const now) -> bool { return kit_.stop(now).has_value(); }
    /// The reactor the control plane joins, for a test that serves its sockets (poll_once).
    [[nodiscard]] auto reactor() noexcept -> net::MessageReactor& { return reactor_; }

  private:
    [[nodiscard]] static auto edited(StreamSpecs specs, SpecsEdit const& edit) -> StreamSpecs
    {
        if (edit) {
            edit(specs);
        }
        return specs;
    }

    AvbEntityAudioIOConfig config_;
    itc::StopToken stop_{};
    std::atomic<int64_t> now_ns_{1};
    net::MessageReactor reactor_{stop_, FakeClock{&now_ns_}, 5};
    atdecc::aem::DescriptorStorage storage_;
    EntityIdentityDescriptorHandler handler_;
    StreamSpecs talker_specs_;
    StreamSpecs listener_specs_;
    ptpclient::MediaClockGenerator media_clock_{{.sample_rate_hz = 48000.0, .presentation_offset_ns = 2'000'000}};
    std::atomic<int64_t> last_gptp_ns_{0};
    AvbEntityKit kit_;
};

auto make_config(uint16_t const vlan_id, std::string_view const profile, bool const milan = false) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig config{};
    config.entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.descriptor_storage_blob = load_file(entity_tone_bin_path());
    config.vlan_id = vlan_id;
    config.atdecc_profile = std::string{profile};
    config.milan = milan;
    config.interface_name = "no-such-interface-0";
    // The fixture's interface has no MAAP socket: a test of MAAP says "maap" and opens its
    // port with set_port_opener(); the rest are not about addresses.
    config.stream_address_mode = "static";
    // No sensor of the host the test runs on is read: a test of the readings names files of its own.
    config.sensors_hwmon.clear();
    config.sensors_cpu_times.clear();
    return config;
}

/// What the kit says the Class A VLAN is, from every place it is said:
/// the SRP handler's Domain, the frames, ACMP's picture of each stream.
void expect_kit_on_vlan(KitUnderTest& kit, uint16_t const vlan_id, uint8_t const priority)
{
    EXPECT_EQ(kit->host().components().msrp_handler.domain().sr_class_vid, vlan_id);
    EXPECT_EQ(kit->host().components().msrp_handler.domain().sr_class_priority, priority);
    EXPECT_EQ(kit->talker().vlan_id(), vlan_id);
    for (auto const& spec : kit.talker_specs()) {
        auto const stream = kit->host().components().talker_stream(spec.index);
        EXPECT_TRUE(stream.has_value());
        if (stream.has_value()) {
            EXPECT_EQ(stream->stream_vlan_id, vlan_id);
        }
        auto const info = kit->make_talker_srp_info(spec);
        EXPECT_EQ(info.vlan_id, vlan_id);
        EXPECT_EQ(info.priority, priority);
    }
}

/// A bridge on the wire declaring a Class A Domain, its PDUs handed to the
/// kit's MSRP handler.
/// A bridge on AVB interface @p avb_interface of @p kit (0 by default) declares @p domain.
void bridge_declares_domain(KitUnderTest& kit, DomainInfo const& domain, uint16_t const avb_interface = 0)
{
    std::vector<std::vector<uint8_t>> out;
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&out](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};
    bridge.set_domain(domain);
    TimePoint now{std::chrono::seconds{1}};
    (void)bridge.declare_domain(now);
    for (int round = 0; round < 6; ++round) {
        now += std::chrono::milliseconds{120};
        bridge.tick(now);
        kit->host().components().msrp(avb_interface).tick(now);
        for (auto const& p : out) {
            kit->host().components().msrp(avb_interface).receive_packet(p, now);
            EXPECT_EQ(kit->host().components().msrp(avb_interface).malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
        out.clear();
    }
}

/// Whether ADP is advertising (NanoAvbAdpAdvertiser started, Milan v1.3 Table 5.54's DELAY or WAITING).
auto adp_advertising(nanoavb::NanoAvbAdpAdvertiser const& adp) -> bool
{
    return adp.state() == nanoavb::AdpAdvertiserState::Advertising;
}

}  // namespace

TEST(avb_entity_kit_domain, a_started_kit_follows_the_domain_it_adopts)
{
    // The adoption hook is installed at construction; bringing the control
    // plane up installs the senders. A Domain adopted after start must still
    // move the frames, ACMP and the Talker Advertise, or the SRP handler
    // declares VLAN 5 for frames that go out on VLAN 7.
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_domain, after_a_restart_mvrp_registers_the_vlan_the_domain_declares)
{
    // stop() withdraws the VLAN and the Domain; start() registers the VLAN
    // again. It must be the one the Domain in force names, whatever that
    // is after an adoption, or MVRP and the declared Domain disagree until
    // the next adoption.
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{3}}));

    auto const& domain = kit->host().components().msrp_handler.domain();
    auto const& mvrp = kit->host().components().mvrp_handler;
    EXPECT_EQ(kit->talker().vlan_id(), domain.sr_class_vid);
    for (uint16_t const vlan_id : {uint16_t{5}, uint16_t{7}}) {
        auto const want = vlan_id == domain.sr_class_vid ? nanoavb::VlanState::Pending : nanoavb::VlanState::Unregistered;
        EXPECT_EQ(mvrp.get_vlan_state(vlan_id), want);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

/// MVRP's registrations, from the kit's point of view: @p registered Pending
/// (or Registered), every other VLAN in @p others Unregistered.
void expect_mvrp_on(KitUnderTest& kit, uint16_t const registered, std::initializer_list<uint16_t> const others)
{
    auto const& mvrp = kit->host().components().mvrp_handler;
    EXPECT_NE(mvrp.get_vlan_state(registered), nanoavb::VlanState::Unregistered);
    for (uint16_t const other : others) {
        EXPECT_EQ(mvrp.get_vlan_state(other), nanoavb::VlanState::Unregistered);
    }
}

TEST(avb_entity_kit_domain, start_returns_to_the_configured_domain)
{
    // Milan v1.3 4.2.7.2.1: "After startup ... a PAAD shall use SR Class
    // Priority 3 and Default VLAN ID 2 for Class A" (the configured Domain).
    // Whatever was adopted before, start() brings the frames, ACMP, the
    // Talker Advertise and MVRP back to it.
    KitUnderTest kit{make_config(7, "milan13")};
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);

    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    expect_kit_on_vlan(kit, 7, 3);
    expect_mvrp_on(kit, 7, {5});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_domain, a_link_up_returns_to_the_configured_domain)
{
    // Milan v1.3 4.2.7.2.1: "... or a Link Up event". A link that bounces
    // onto another bridge starts from the configured Domain and adopts what
    // that bridge declares, not what the last one did.
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);
    expect_mvrp_on(kit, 5, {7});

    kit->on_link_up(TimePoint{std::chrono::seconds{3}});
    expect_kit_on_vlan(kit, 7, 3);
    expect_mvrp_on(kit, 7, {5});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

namespace {

/// One Class A Domain value an MSRPDU carries, and whether its event declares it (New, JoinIn, JoinMt).
struct CarriedClassA
{
    uint8_t priority{0};
    uint16_t vid{0};
    bool declared{false};
};

/// Whether @p event declares its value: New, JoinIn or JoinMt.
auto declares(statusbar::srp::mrp::AttributeEvent const event) -> bool
{
    using statusbar::srp::mrp::AttributeEvent;
    return (event == AttributeEvent::New) || (event == AttributeEvent::JoinIn) || (event == AttributeEvent::JoinMt);
}

/// The Class A Domain values of @p pdu, in order, as a receiver reads them.
auto class_a_domains_carried(std::span<uint8_t const> const pdu) -> std::vector<CarriedClassA>
{
    namespace msrp = statusbar::srp::msrp;
    std::vector<CarriedClassA> out{};
    for (auto const& carried : msrp::test_support::values_carried<msrp::DomainFirstValue>(pdu, msrp::AttributeType::Domain)) {
        if (carried.value.sr_class_id.get() == msrp::SR_CLASS_A) {
            out.push_back(CarriedClassA{
                .priority = carried.value.sr_class_priority.get(),
                .vid = carried.value.sr_class_vid.get(),
                .declared = declares(carried.event)});
        }
    }
    return out;
}

/// One VID an MVRPDU carries, and whether its event declares it.
struct CarriedVid
{
    uint16_t vid{0};
    bool declared{false};
};

/// The VIDs of @p pdu, in order, as a receiver reads them (mrp::read_pdu with mvrp::PDU_FORMAT): each value
/// of a vector is the VID after the one before (IEEE 802.1Q 11.2.3.1.7).
auto vids_carried(std::span<uint8_t const> const pdu) -> std::vector<CarriedVid>
{
    struct Visitor : statusbar::srp::mrp::PduVisitor
    {
        std::vector<CarriedVid> vids{};
        void value(statusbar::srp::mrp::PduVector const& vector, statusbar::srp::mrp::PduValue const& value)
        {
            statusbar::srp::mvrp::VlanIdentifierFirstValue first{};
            (void)statusbar::srp::mvrp::load_unchecked(vector.first_value, &first);
            vids.push_back(
                CarriedVid{.vid = static_cast<uint16_t>(first.get_vid() + value.index), .declared = declares(value.event)});
        }
    };
    Visitor visitor{};
    (void)statusbar::srp::mrp::read_pdu(pdu, statusbar::srp::mvrp::PDU_FORMAT, visitor);
    return visitor.vids;
}

}  // namespace

// Milan v1.3 4.2.7.2.1: "After startup or a Link Up event, a PAAD shall use SR Class Priority 3 and Default VLAN ID
// 2 for Class A, and send MSRPDUs declaring an MSRP Domain for Class A using these parameters." The first MSRPDU
// on the new link is the LeaveAll of the port's restart, which goes out at once with what is declared: it
// carries the configured Domain, and no MSRPDU after the Link Up declares the one adopted on the old link.
TEST(avb_entity_kit_domain, after_a_link_up_no_msrpdu_declares_the_domain_adopted_before_it)
{
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);
    std::vector<std::vector<uint8_t>> sent;
    std::vector<std::vector<uint8_t>> sent_mvrp;
    auto& msrp = kit->host().components().msrp_handler;
    auto& mvrp = kit->host().components().mvrp_handler;
    msrp.set_send_packet([&sent](std::span<uint8_t const> const packet) {
        sent.emplace_back(packet.begin(), packet.end());
        return true;
    });
    mvrp.set_send_packet([&sent_mvrp](std::span<uint8_t const> const packet) {
        sent_mvrp.emplace_back(packet.begin(), packet.end());
        return true;
    });

    TimePoint now{std::chrono::seconds{3}};
    kit->on_link_up(now);
    for (int round = 0; round < 12; ++round) {
        now += std::chrono::milliseconds{100};
        msrp.tick(now);
        mvrp.tick(now);
    }
    // The first MSRPDU declares the configured Domain and names no other; none after it does either.
    EXPECT_FALSE(sent.empty());
    auto const first = sent.empty() ? std::vector<CarriedClassA>{} : class_a_domains_carried(sent.front());
    EXPECT_EQ(first.size(), size_t{1});
    EXPECT_TRUE((first.size() == 1) && first.front().declared && (first.front().priority == 3) && (first.front().vid == 7));
    for (auto const& pdu : sent) {
        for (auto const& domain : class_a_domains_carried(pdu)) {
            EXPECT_TRUE((domain.priority == 3) && (domain.vid == 7));
        }
    }
    // And MVRP: the first MVRPDU declares the configured VLAN, and none declares the one left behind.
    EXPECT_FALSE(sent_mvrp.empty());
    auto const first_vids = sent_mvrp.empty() ? std::vector<CarriedVid>{} : vids_carried(sent_mvrp.front());
    EXPECT_TRUE(std::ranges::any_of(first_vids, [](CarriedVid const& v) { return (v.vid == 7) && v.declared; }));
    for (auto const& pdu : sent_mvrp) {
        for (auto const& vid : vids_carried(pdu)) {
            EXPECT_TRUE((vid.vid == 7) || (!vid.declared));
        }
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

// Milan v1.3 4.3.5.1: "A PAAD shall implement Multicast Address Allocation Protocol (MAAP) as defined by [AVTP, Annex
// B]."
TEST(avb_entity_kit_maap, a_maap_kit_is_stopped_started_and_bounced_without_a_port_left_behind)
{
    // The MAAP port is the test's, not the reactor's. The stop/start and
    // Link Up bookkeeping around the acquirer must hold: each start sets up
    // afresh with the streams gated until a block is defended, no deadline
    // from a reactor port that is not there, nothing dangling across a
    // restart (Table B.7 Release! on stop, PortOperational! on Link Up).
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    for (int round = 0; round < 2; ++round) {
        auto const base = std::chrono::seconds{1 + (round * 10)};
        EXPECT_TRUE(kit.start(TimePoint{base}));
        EXPECT_FALSE(kit->maap().ready());
        kit->on_link_up(TimePoint{base + std::chrono::seconds{1}});
        EXPECT_EQ(kit->poll_timeout_ms(100, 0), 100);  // no reactor port bounds the loop
        port.defend(std::chrono::nanoseconds{base + std::chrono::seconds{1}}.count());
        EXPECT_TRUE(kit->maap().ready());
        kit->on_link_up(TimePoint{base + std::chrono::seconds{2}});  // a bounce
        EXPECT_TRUE(kit.stop(TimePoint{base + std::chrono::seconds{3}}));
    }
}

TEST(avb_entity_kit_maap, an_adopted_vlan_survives_the_acquisition_of_a_block)
{
    // The block is acquired on every Link Up (B.3.5.9); publishing it writes
    // each stream's dest MAC into ACMP's picture of the stream, and that
    // picture also carries the VLAN. The VLAN is the Domain's - here the one
    // adopted from the bridge - and must come through the publication as it
    // was, or every Link Up would move the Talker Advertise, the
    // CONNECT_TX_RESPONSE and GET_STREAM_INFO back to the default VLAN while
    // the frames stayed on the adopted one.
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));  // the talker slots exist from here
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);

    std::vector<uint16_t> indices;
    for (auto const& spec : kit.talker_specs()) {
        indices.push_back(spec.index);
    }
    Eui48 const block{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, block);

    for (size_t pos = 0; pos < indices.size(); ++pos) {
        auto const stream = kit->host().components().talker_stream(indices[pos]);
        EXPECT_TRUE(stream.has_value());
        if (stream.has_value()) {
            EXPECT_EQ(stream->stream_vlan_id, 5U);
            EXPECT_TRUE(stream->stream_dest_mac == avtp::maap_block_address(block, static_cast<uint16_t>(pos)));
        }
        auto const* slot = kit->talker().slot_for(indices[pos]);
        EXPECT_TRUE((slot != nullptr) && (slot->dest_mac == avtp::maap_block_address(block, static_cast<uint16_t>(pos))));
    }
    expect_kit_on_vlan(kit, 5, 5);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_maap, a_link_up_while_the_link_is_up_is_a_repeat_and_a_restart_starts_afresh)
{
    // The runner raises the start-up Link Up itself and then installs a link
    // monitor that reports the first state it sees, so a kit sees two Link
    // Ups within milliseconds. The second must not reach MAAP, or it restarts
    // the probe sequence the first began (B.3.5.9 PortOperational! from
    // PROBE: five PROBEs for four). What on_link_up() tells the two apart by
    // is the link-up state, which a Link Down ends, and which stop() ends so
    // that the Link Up after a restart begins the acquisition again.
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_FALSE(kit->link_up());

    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_FALSE(kit->link_up());
    auto const down = std::string{kit->host().state_string()};
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(kit->link_up());
    auto const after_first = std::string{kit->host().state_string()};
    EXPECT_NE(after_first, down);                                                        // the supervisor left Down on the first
    kit->on_link_up(TimePoint{std::chrono::seconds{2} + std::chrono::milliseconds{3}});  // the monitor's first report
    EXPECT_TRUE(kit->link_up());
    EXPECT_EQ(std::string{kit->host().state_string()}, after_first);  // and the repeat changed nothing

    kit->on_link_down(TimePoint{std::chrono::seconds{3}});
    EXPECT_FALSE(kit->link_up());
    kit->on_link_up(TimePoint{std::chrono::seconds{4}});  // a genuine bounce
    EXPECT_TRUE(kit->link_up());

    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
    EXPECT_FALSE(kit->link_up());  // the next start's Link Up is a first one
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{6}}));
    EXPECT_FALSE(kit->link_up());
    kit->on_link_up(TimePoint{std::chrono::seconds{7}});
    EXPECT_TRUE(kit->link_up());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{8}}));
}

// Milan v1.3 5.6.1: "A talker shall start ADP only when it is ready to accept AECP commands and probe requests from a
// listener"; and 4.3.5.1: its output streams use addresses MAAP allocated.
TEST(avb_entity_kit_maap, the_first_entity_available_waits_for_the_talker_addresses)
{
    // A Milan listener that receives ENTITY_AVAILABLE while the block is still
    // being probed probes at once, is told TALKER_DEST_MAC_FAIL and sits out
    // TMR_RETRY. Under the hold the host's Link Up starts ADP held, its
    // TMR_DELAY running, and owes the ENTITY_AVAILABLE; the acquirer's ready
    // callback releases it. A Link Down cancels the debt and the next Link Up
    // incurs it again. Driven at the host, since the fixture's MAAP socket
    // never opens (see below).
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& host = kit->host();
    auto const advertising = [&host] { return adp_advertising(host.components().adp_advertiser); };
    auto const held = [&host] { return host.components().adp_advertiser.held(); };
    host.hold_adp(true);
    host.on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(advertising() && held());  // its TMR_DELAY runs, held
    EXPECT_TRUE(host.adp_owed());
    host.release_adp(TimePoint{std::chrono::seconds{3}});  // the block is defended
    EXPECT_TRUE(advertising() && !held());
    EXPECT_FALSE(host.adp_owed());
    host.release_adp(TimePoint{std::chrono::seconds{3}});  // a re-defend owes nothing
    EXPECT_TRUE(advertising());

    host.on_link_down(TimePoint{std::chrono::seconds{4}});
    EXPECT_FALSE(host.adp_owed());
    EXPECT_FALSE(advertising());
    host.on_link_up(TimePoint{std::chrono::seconds{5}});
    EXPECT_TRUE(host.adp_owed());  // the bounce asks again
    host.on_link_down(TimePoint{std::chrono::seconds{6}});
    EXPECT_FALSE(host.adp_owed());  // and a Link Down before the defend cancels it
    host.release_adp(TimePoint{std::chrono::seconds{7}});
    EXPECT_FALSE(advertising());  // nothing owed: stays down

    host.hold_adp(false);
    host.on_link_up(TimePoint{std::chrono::seconds{8}});
    EXPECT_TRUE(advertising());  // no hold: at once, as a static kit
    EXPECT_FALSE(host.adp_owed());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{9}}));
}

// A tester that keeps MAAP from ever acquiring (to have a talker with no destination address) must still discover
// the entity: the hold of the Link Up ends at its limit, the ENTITY_AVAILABLE goes, and the defend that comes
// later, if one does, finds nothing owed on the wire.
TEST(avb_entity_kit_maap, the_first_entity_available_does_not_wait_for_ever)
{
    using nanoavb::AdpAdvertiserState;
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& host = kit->host();
    auto& adp = host.components().adp_advertiser;
    size_t available = 0;
    nanoavb::AdpAdvertiserCallbacks callbacks;
    callbacks.send_adpdu = [&available](atdecc::AdpDu const& pdu) {
        available += pdu.is_entity_available() ? 1U : 0U;
        return true;
    };
    adp.set_callbacks(callbacks);
    host.hold_adp(true);
    TimePoint now{std::chrono::seconds{2}};
    host.on_link_up(now);
    for (auto const end = now + nanoavb::ADP_HOLD_LIMIT - std::chrono::milliseconds{10}; now < end;) {
        now += std::chrono::milliseconds{10};
        adp.tick(now);
    }
    EXPECT_TRUE(adp.held());
    EXPECT_EQ(available, size_t{0});
    adp.tick(now + std::chrono::milliseconds{10});
    EXPECT_TRUE((adp.state() == AdpAdvertiserState::Advertising) && (!adp.held()));
    EXPECT_EQ(available, size_t{1});
    host.release_adp(now + std::chrono::seconds{1});  // the block defended late
    EXPECT_EQ(available, size_t{1});
    EXPECT_TRUE(kit.stop(now + std::chrono::seconds{2}));
}

namespace {

/// What an advertiser sent: (ENTITY_AVAILABLE or not, available_index), and TMR_DELAY drawn as nothing.
auto record_adp(nanoavb::NanoAvbAdpAdvertiser& adp, std::vector<std::pair<bool, uint32_t>>& sent) -> void
{
    nanoavb::AdpAdvertiserCallbacks callbacks;
    callbacks.send_adpdu = [&sent](atdecc::AdpDu const& pdu) {
        sent.emplace_back(pdu.is_entity_available(), pdu.available_index.get());
        return true;
    };
    adp.set_callbacks(callbacks);
    adp.set_random_delay([](std::chrono::milliseconds) { return std::chrono::milliseconds{0}; });
}

auto departures(std::vector<std::pair<bool, uint32_t>> const& sent) -> size_t
{
    return static_cast<size_t>(std::count_if(sent.begin(), sent.end(), [](auto const& s) { return !s.first; }));
}

}  // namespace

// Milan v1.3 5.6.3.5.6 and 5.6.3.5.10: a Link Down sends no ENTITY_DEPARTING; IEEE 1722.1-2021 6.2.2.15: so the
// available_index goes on, and a Milan listener bound to this talker does not take it for departed (5.6.4.5.2).
TEST(avb_entity_kit_adp, a_link_bounce_sends_no_departing_and_the_available_index_goes_on)
{
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto& host = kit->host();
    auto& adp = host.components().adp_advertiser;
    std::vector<std::pair<bool, uint32_t>> sent{};
    record_adp(adp, sent);

    host.on_link_up(TimePoint{seconds{2}});
    adp.tick(TimePoint{seconds{2}});
    adp.tick(TimePoint{seconds{7}});  // TMR_ADVERTISE ended: the next one
    EXPECT_EQ(sent.size(), size_t{2});
    EXPECT_EQ(adp.available_index(), 2U);

    host.on_link_down(TimePoint{seconds{8}});
    host.on_link_up(TimePoint{seconds{11}});
    adp.tick(TimePoint{seconds{11}});
    EXPECT_EQ(departures(sent), size_t{0});
    EXPECT_TRUE((!sent.empty()) && (sent.back() == std::make_pair(true, 2U)));

    EXPECT_TRUE(kit.stop(TimePoint{seconds{12}}));  // a stop departs, the link up
    EXPECT_EQ(departures(sent), size_t{1});
    EXPECT_EQ(adp.available_index(), 0U);
}

// The entity tools shut down by reporting the link down and then stopping (avb_entity_audio_io_tool.cpp and the
// others): the stop still sends ENTITY_DEPARTING (Milan v1.3 5.6.3.5.8, 5.6.3.5.11), once.
TEST(avb_entity_kit_adp, a_shutdown_after_a_link_down_departs_once)
{
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto& host = kit->host();
    auto& adp = host.components().adp_advertiser;
    std::vector<std::pair<bool, uint32_t>> sent{};
    record_adp(adp, sent);

    host.on_link_up(TimePoint{seconds{2}});
    adp.tick(TimePoint{seconds{2}});
    EXPECT_EQ(adp.available_index(), 1U);
    kit->on_link_down(TimePoint{seconds{5}});
    EXPECT_EQ(departures(sent), size_t{0});
    EXPECT_TRUE(kit.stop(TimePoint{seconds{5}}));
    EXPECT_EQ(departures(sent), size_t{1});
    EXPECT_EQ(adp.available_index(), 0U);
}

// Milan v1.3 5.6.3, Table 5.56: an interface leaves ADP on LINK_DOWN and SHUTDOWN alone. With no gPTP lock
// within the watchdog's time the entity is still there for a controller: no ENTITY_DEPARTING, its
// available_index going on, and Ready once gPTP locks, however late.
TEST(avb_entity_kit_adp, a_gptp_lock_timeout_leaves_the_entity_advertised_and_waiting)
{
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto& host = kit->host();
    auto& adp = host.components().adp_advertiser;
    std::vector<std::pair<bool, uint32_t>> sent{};
    record_adp(adp, sent);

    host.on_link_up(TimePoint{seconds{2}});
    adp.tick(TimePoint{seconds{2}});
    EXPECT_EQ(adp.available_index(), 1U);
    host.on_timeout(TimePoint{seconds{12}});  // no gPTP lock yet
    host.on_timeout(TimePoint{seconds{22}});  // nor now
    EXPECT_EQ(std::string{host.state_string()}, std::string{"Init"});
    EXPECT_EQ(departures(sent), size_t{0});
    EXPECT_EQ(adp.available_index(), 1U);
    size_t const advertised = sent.size();
    adp.tick(TimePoint{seconds{30}});  // its advertising goes on
    EXPECT_TRUE(sent.size() > advertised);
    EXPECT_EQ(departures(sent), size_t{0});

    host.on_gptp_announce(TimePoint{seconds{31}}, true);  // a grandmaster, half a minute late
    EXPECT_TRUE(host.is_ready());
    EXPECT_EQ(departures(sent), size_t{0});
    EXPECT_TRUE(kit.stop(TimePoint{seconds{32}}));
    EXPECT_EQ(departures(sent), size_t{1});  // the stop is the one departure
}

// Milan v1.3 5.6.1: ADP starts when the talker is ready. A MAAP kit's Link Up holds the first ENTITY_AVAILABLE
// until the block is defended; a static kit, whose addresses are ready from the start, holds nothing.
TEST(avb_entity_kit_maap, the_kits_link_up_holds_adp_for_the_block_and_a_static_kit_holds_nothing)
{
    using nanoavb::AdpAdvertiserState;
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    auto const& adp = kit->host().components().adp_advertiser;
    EXPECT_TRUE((adp.state() == AdpAdvertiserState::Advertising) && adp.held());
    EXPECT_TRUE(kit->host().adp_owed());
    port.defend(3'000'000'000);
    EXPECT_TRUE((adp.state() == AdpAdvertiserState::Advertising) && (!adp.held()));
    EXPECT_FALSE(kit->host().adp_owed());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{20}}));

    KitUnderTest fixed{make_config(2, "milan13")};  // the fixture's "static"
    EXPECT_TRUE(fixed.start(TimePoint{std::chrono::seconds{1}}));
    fixed->on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(fixed->host().components().adp_advertiser.state() == AdpAdvertiserState::Advertising);
    EXPECT_FALSE(fixed->host().adp_owed());
    EXPECT_TRUE(fixed.stop(TimePoint{std::chrono::seconds{3}}));
}

namespace {

/// Hand ACMP PDU @p pdu to @p kit as a frame off the wire at @p now: the
/// kit's ATDECC handler gives it to whichever ACMP the kit runs.
void receive_acmp(KitUnderTest& kit, atdecc::AcmpCommandResponse const& pdu, TimePoint const now, uint16_t const avb_interface = 0)
{
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    auto const frame = atdecc::acmp_serialize_2016(pdu, buf);
    auto const now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    kit->host().net_handlers(avb_interface)->atdecc_handler().dispatch_frame(now_ns, Eui48{0x02, 0, 0, 0, 0, 0x09}, frame);
}

/// A PROBE_TX_COMMAND for talker stream @p index of @p kit, received at @p now on AVB interface @p avb_interface.
void probe_talker_stream(KitUnderTest& kit, uint16_t const index, TimePoint const now, uint16_t const avb_interface = 0)
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.init_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    cmd.talker_entity_id = kit->host().components().acmp_talker.entity_id();
    cmd.talker_unique_id = index;
    cmd.listener_entity_id = Eui64{0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17};
    cmd.listener_unique_id = 0;
    receive_acmp(kit, cmd, now, avb_interface);
}

/// The MSRP state of talker stream @p spec of @p kit, Idle when the handler does not know the stream.
auto talker_state(KitUnderTest& kit, StreamSpec const& spec) -> nanoavb::TalkerReservationState
{
    auto const* stream = kit->host().components().msrp_handler.get_talker_stream(kit->make_talker_srp_info(spec).stream_id);
    return stream != nullptr ? stream->state : nanoavb::TalkerReservationState::Idle;
}

/// Start @p kit and take it to Ready: Link Up, then a grandmaster.
void bring_up(KitUnderTest& kit)
{
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    kit->on_gptp_announce(TimePoint{std::chrono::seconds{3}}, true);
    EXPECT_TRUE(kit->host().is_ready());
}

}  // namespace

TEST(avb_entity_kit_talker, a_milan_kit_declares_a_stream_when_it_is_probed_and_a_classic_kit_at_once)
{
    // Milan v1.3 4.3.3.1: no Talker attribute for a stream no listener has
    // asked for. The probe reaches the SRP handler through ACMP, and only
    // the stream it names is declared. IEEE 1722.1 as written declares
    // every stream once the entity is ready.
    using nanoavb::TalkerReservationState;
    KitUnderTest milan{make_config(2, "milan13")};
    bring_up(milan);
    EXPECT_TRUE(milan.talker_specs().size() >= 2);
    for (auto const& spec : milan.talker_specs()) {
        EXPECT_EQ(talker_state(milan, spec), TalkerReservationState::Waiting);
    }
    auto const& probed = milan.talker_specs().front();
    probe_talker_stream(milan, probed.index, TimePoint{std::chrono::seconds{4}});
    for (auto const& spec : milan.talker_specs()) {
        EXPECT_EQ(
            talker_state(milan, spec),
            spec.index == probed.index ? TalkerReservationState::Advertising : TalkerReservationState::Waiting);
    }
    EXPECT_TRUE(milan.stop(TimePoint{std::chrono::seconds{5}}));

    KitUnderTest classic{make_config(2, "classic")};
    bring_up(classic);
    for (auto const& spec : classic.talker_specs()) {
        EXPECT_EQ(talker_state(classic, spec), TalkerReservationState::Advertising);
    }
    EXPECT_TRUE(classic.stop(TimePoint{std::chrono::seconds{5}}));
}

TEST(avb_entity_kit_talker, a_restarted_milan_kit_holds_its_addresses_valid_again)
{
    // A stop gives the stream addresses up; the start after it must not
    // leave the SRP handler believing they are still gone, or a kit on
    // static addresses would never declare a talker again.
    KitUnderTest kit{make_config(2, "milan13")};
    bring_up(kit);
    kit->host().components().msrp_handler.set_talker_addresses_valid(false);  // what a MAAP stop leaves behind
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{6}}));
    EXPECT_TRUE(kit->host().components().msrp_handler.talker_addresses_valid());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{7}}));
}

namespace {

/// A bridge on the wire declares Listener Ready for @p stream_id from @p from on, its PDUs handed
/// to the kit's MSRP handler: what a bridge does toward a talker whose stream a listener behind it
/// has asked for.
void bridge_declares_listener_ready(KitUnderTest& kit, nanoavb::StreamId const& stream_id, TimePoint const from)
{
    std::vector<std::vector<uint8_t>> out;
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&out](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};
    TimePoint now = from;
    (void)bridge.listener_ready(stream_id, now);
    for (int round = 0; round < 6; ++round) {
        now += std::chrono::milliseconds{120};
        bridge.tick(now);
        kit->host().components().msrp_handler.tick(now);
        for (auto const& p : std::exchange(out, {})) {
            kit->host().components().msrp_handler.receive_packet(p, now);
            EXPECT_EQ(kit->host().components().msrp_handler.malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
    }
}

}  // namespace

// A talker that restarts finds its bridge still declaring the Listener of the stream it was
// sending, and its port registers that Listener as soon as the link is up: before gPTP has a
// grandmaster, so before the kit hands its streams to MSRP. MRP indicates a registration once
// (IEEE 802.1Q-2022 Table 10-4), and that once is past by the handover. The gate opens at the
// handover all the same, or the stream would be declared (Milan v1.3 4.3.3.1: a Listener is
// registered) and never sent until the next restart. A Milan kit: its gate waits for nothing
// but the Listener (5.5.4.1), where a classic kit's waits for an ACMP connection as well.
TEST(avb_entity_kit_talker, a_listener_registered_before_the_streams_are_handed_over_opens_the_gate)
{
    KitUnderTest kit{make_config(2, "milan13")};
    auto const& spec = kit.talker_specs().front();
    auto const stream_id = kit->make_talker_srp_info(spec).stream_id;
    auto const raw = realtime::MonotonicRawClock::time_point{std::chrono::seconds{4}};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    bridge_declares_listener_ready(kit, stream_id, TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(kit->host().components().msrp_handler.get_talker_stream(stream_id) == nullptr);
    EXPECT_FALSE(kit->talker_should_transmit(spec.index, raw));

    kit->on_gptp_announce(TimePoint{std::chrono::seconds{3}}, true);
    EXPECT_EQ(talker_state(kit, spec), nanoavb::TalkerReservationState::Advertising);
    EXPECT_TRUE(kit->talker_should_transmit(spec.index, raw));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

//
// Connection management: IEEE 1722.1-2021 ACMP or Milan v1.3's, by the profile
//

namespace {

// Descriptor blob with stream inputs and outputs (committed fixture; source: examples/dual.json).
auto entity_audio_bin_path() -> std::filesystem::path
{
    return statusbar::test::functional_test_data(__FILE__, "testdata/entity_audio.bin");
}

constexpr Eui64 LISTENER_ID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0A};
constexpr Eui64 TALKER_ID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0B};
constexpr Eui64 CONTROLLER_ID{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
constexpr Eui64 OTHER_CONTROLLER_ID{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x99};

/// A configuration over the blob with both stream inputs and outputs. The
/// interface address is told and differs per entity, so each kit's stream
/// ids are its own.
auto make_io_config(Eui64 const& entity_id, std::string_view const profile, std::string bindings_path = {})
    -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig config = make_config(2, profile);
    config.entity_id = entity_id;
    config.descriptor_storage_blob = load_file(entity_audio_bin_path());
    config.interface_mac = Eui48{0x02, 0x00, 0x00, 0x00, 0x00, static_cast<uint8_t>(entity_id.to_uint64() & 0xFFU)};
    config.listener_bindings_path = std::move(bindings_path);
    return config;
}

auto ns_of(TimePoint const now) -> int64_t
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
}

/// A controller's ACMP command, listener side or talker side by @p type.
auto controller_command(uint8_t const type, Eui64 const& talker, uint16_t const source, Eui64 const& listener, uint16_t const sink)
    -> atdecc::AcmpCommandResponse
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.init_command(type);
    cmd.controller_entity_id = CONTROLLER_ID;
    cmd.talker_entity_id = talker;
    cmd.talker_unique_id = source;
    cmd.listener_entity_id = listener;
    cmd.listener_unique_id = sink;
    cmd.sequence_id = 1;
    return cmd;
}

/// A listener kit and a talker kit on one wire with a controller: every
/// ACMP PDU either sends reaches the other and is kept for the controller
/// to read, and MSRP runs between the two as between two end stations.
struct KitPair
{
    KitUnderTest listener;
    KitUnderTest talker;
    TimePoint now{std::chrono::seconds{10}};
    std::vector<atdecc::AcmpCommandResponse> wire{};  ///< every ACMP PDU the kits sent, in order
    std::vector<atdecc::AcmpCommandResponse> acmp_to_listener{};
    std::vector<atdecc::AcmpCommandResponse> acmp_to_talker{};
    std::vector<std::vector<uint8_t>> msrp_to_listener{};
    std::vector<std::vector<uint8_t>> msrp_to_talker{};
    uint16_t source{0};
    uint16_t sink{0};

    explicit KitPair(std::string_view const profile, std::string bindings_path = {})
        : KitPair{profile, make_io_config(LISTENER_ID, profile, std::move(bindings_path))}
    {}
    /// The listener from @p listener_config, the talker a plain one of @p profile, @p before_start done to both first.
    KitPair(
        std::string_view const profile,
        AvbEntityAudioIOConfig listener_config,
        std::function<void(KitUnderTest& listener, KitUnderTest& talker)> const& before_start = {})
        : listener{std::move(listener_config)}
        , talker{make_io_config(TALKER_ID, profile)}
    {
        if (before_start) {
            before_start(listener, talker);
        }
        bring_up(listener);
        bring_up(talker);
        hook(listener, acmp_to_talker, msrp_to_talker);
        hook(talker, acmp_to_listener, msrp_to_listener);
        source = talker.talker_specs().front().index;
        sink = listener->listener_specs().front().index;
    }
    KitPair(KitPair const&) = delete;
    auto operator=(KitPair const&) -> KitPair& = delete;

    /// Send what @p kit transmits to the other kit's queues and the controller's record.
    void hook(KitUnderTest& kit, std::vector<atdecc::AcmpCommandResponse>& acmp_out, std::vector<std::vector<uint8_t>>& msrp_out)
    {
        auto send = [this, &acmp_out](atdecc::AcmpCommandResponse const& pdu) {
            wire.push_back(pdu);
            acmp_out.push_back(pdu);
            return true;
        };
        auto& components = kit->host().components();
        if (components.acmp_is_milan()) {
            components.milan_acmp_talker->set_tx_response(send);
            components.milan_acmp_listener->set_senders(send, send);
        } else {
            components.acmp_talker.set_tx_response(send);
            components.acmp_listener.set_senders(send, send);
        }
        components.msrp_handler.set_send_packet([&msrp_out](std::span<uint8_t const> const packet) {
            msrp_out.emplace_back(packet.begin(), packet.end());
            return true;
        });
    }

    /// Carry everything in flight to where it is going, until nothing is.
    void deliver()
    {
        while ((!acmp_to_listener.empty()) || (!acmp_to_talker.empty()) || (!msrp_to_listener.empty()) ||
               (!msrp_to_talker.empty())) {
            for (auto const& pdu : std::exchange(acmp_to_listener, {})) {
                receive_acmp(listener, pdu, now);
            }
            for (auto const& pdu : std::exchange(acmp_to_talker, {})) {
                receive_acmp(talker, pdu, now);
            }
            for (auto const& packet : std::exchange(msrp_to_listener, {})) {
                listener->host().components().msrp_handler.receive_packet(packet, now);
                EXPECT_EQ(listener->host().components().msrp_handler.malformed_pdu_count(), 0U);  // every PDU sent is read whole
            }
            for (auto const& packet : std::exchange(msrp_to_talker, {})) {
                talker->host().components().msrp_handler.receive_packet(packet, now);
                EXPECT_EQ(talker->host().components().msrp_handler.malformed_pdu_count(), 0U);  // every PDU sent is read whole
            }
        }
    }

    /// @p rounds of 125 ms: both kits' protocol timers, then the wire.
    void run(int const rounds)
    {
        for (int i = 0; i < rounds; ++i) {
            now += std::chrono::milliseconds{125};
            for (auto* kit : {&listener, &talker}) {
                (*kit)->host().components().msrp_handler.tick(now);
                (*kit)->host().net_handlers()->atdecc_handler().tick(ns_of(now));
            }
            deliver();
        }
    }

    /// Neither kit originates a LeaveAll from here on. A kit's leavealltimer
    /// is drawn at random, 10 to 15 s, and a LeaveAll that falls in the round
    /// of a withdrawal carries the departure in place of a Leave: the peer
    /// then lets go a LeaveTime later, five seconds under Milan's timers,
    /// and not at once. A test that times a departure takes that case out,
    /// so that what it sees does not depend on the draw.
    void no_leave_alls()
    {
        for (auto* kit : {&listener, &talker}) {
            (*kit)->host().components().msrp_handler.set_suppress_leaveall(true);
        }
    }

    /// The controller sends @p cmd; both kits hear it, as on the ACMP multicast.
    void controller_sends(atdecc::AcmpCommandResponse const& cmd)
    {
        receive_acmp(listener, cmd, now);
        receive_acmp(talker, cmd, now);
        deliver();
    }

    void bind()
    {
        controller_sends(controller_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, TALKER_ID, source, LISTENER_ID, sink));
    }

    /// The last PDU of @p type on the wire (a copy: the record grows), nullopt with none.
    [[nodiscard]] auto last(uint8_t const type) const -> std::optional<atdecc::AcmpCommandResponse>
    {
        for (auto it = wire.rbegin(); it != wire.rend(); ++it) {
            if (it->message_type() == type) {
                return *it;
            }
        }
        return std::nullopt;
    }

    /// The talker's stream as SRP knows it.
    [[nodiscard]] auto stream_id() -> nanoavb::StreamId
    {
        return talker->make_talker_srp_info(talker.talker_specs().front()).stream_id;
    }

    [[nodiscard]] auto listener_srp_state() -> nanoavb::ListenerReservationState
    {
        auto const* stream = listener->host().components().msrp_handler.get_listener_stream(stream_id());
        return stream != nullptr ? stream->state : nanoavb::ListenerReservationState::Idle;
    }

    [[nodiscard]] auto talker_transmits() -> bool
    {
        // The gate's grace runs on the media timer's clock: here the pair's own time.
        return talker->talker_should_transmit(source, realtime::MonotonicRawClock::time_point{now.time_since_epoch()});
    }
};

constexpr int ROUNDS_PER_SECOND = 8;

/// The talker kit's ENTITY_AVAILABLE as it stands, handed to the listener kit.
void talker_advertises(KitPair& pair, uint32_t const available_index)
{
    atdecc::AdpDu adp = pair.talker->host().components().adp_advertiser.adpdu();
    adp.set_message_type(atdecc::ADP_MESSAGE_TYPE_ENTITY_AVAILABLE);
    adp.set_valid_time(5);
    adp.available_index = available_index;
    std::array<uint8_t, atdecc::AdpDu::LENGTH> buf{};
    span_store(std::span<uint8_t>{buf}, adp);
    pair.listener->host().net_handlers()->atdecc_handler().dispatch_frame(ns_of(pair.now), Eui48{0x02, 0, 0, 0, 0, 0x0B}, buf);
}

/// Lock @p kit to @p controller with an AEM LOCK_ENTITY command.
void lock_entity(KitUnderTest& kit, Eui64 const& controller)
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, 12);
    header.controller_entity_id = controller;
    std::array<uint8_t, 16> const lock_entity_command{};  // flags 0 (lock), locked id, ENTITY 0
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, lock_entity_command, out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit->host().components().aem_handler.is_locked());
}

}  // namespace

//
// GET_AS_PATH - IEEE 1722.1-2021 Clause 7.4.41
//

namespace {

/// The unsolicited GET_AS_PATH responses among @p sent.
auto as_path_notifications(std::vector<std::vector<uint8_t>> const& sent) -> std::vector<std::vector<uint8_t>>
{
    std::vector<std::vector<uint8_t>> found;
    for (auto const& frame : sent) {
        atdecc::AemDu header{};
        span_load(header, std::span<uint8_t const>{frame});
        if (header.is_unsolicited() && (header.command_code() == atdecc::AEM_COMMAND_GET_AS_PATH)) {
            found.emplace_back(frame.begin() + atdecc::AemDu::LENGTH, frame.end());
        }
    }
    return found;
}

/// The path a GET_AS_PATH response @p body carries.
auto path_of(std::span<uint8_t const> const body) -> std::vector<Eui64>
{
    atdecc::aem::AemAsPathResponseHeader header{};
    span_load(header, body);
    std::vector<Eui64> path(header.count.get());
    for (size_t i = 0; i < path.size(); ++i) {
        span_load(path[i], body.subspan(atdecc::aem::AemAsPathResponseHeader::LENGTH + (i * Eui64::LENGTH)));
    }
    return path;
}

}  // namespace

TEST(avb_entity_kit_as_path, a_new_path_trace_is_notified_after_the_gptp_callbacks_are_replaced)
{
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& aem = kit->host().components().aem_handler;
    std::vector<std::vector<uint8_t>> sent;
    aem.set_send_response([&sent](Eui48 const&, std::span<uint8_t const> const frame) {
        sent.emplace_back(frame.begin(), frame.end());
        return true;
    });
    atdecc::AemDu reg{};
    reg.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
    reg.target_entity_id = TALKER_ID;
    reg.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, atdecc::AemDu::LENGTH> reg_frame{};
    span_store(reg_frame, reg);
    (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x77}, reg_frame, TALKER_ID);

    // An integrator's own gPTP callbacks, installed whole after start, as the tools do.
    auto& announces = kit->host().net_handlers()->gptp_handler();
    announces.set_callbacks(nanoavb::GptpAnnounceCallbacks{});
    Eui64 const gm{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55};
    Eui64 const bridge{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x02};
    nanoavb::AsPath trace{};
    trace.push_back(gm);
    trace.push_back(bridge);
    gptp::AnnounceMessage announce{};
    announce.init(1);
    announce.grandmaster_identity = gptp::ClockIdentity{gm};
    announces.observe_announce(2'000'000'000, announce, trace);
    announces.observe_announce(3'000'000'000, announce, trace);  // the same path: nothing new

    auto const notified = as_path_notifications(sent);
    EXPECT_EQ(notified.size(), size_t{1});
    nanoavb::AsPath answered{};
    EXPECT_TRUE(kit->host().as_path(0, answered));
    std::array const announced{gm, bridge};
    EXPECT_TRUE(std::ranges::equal(std::span{answered}.first(std::min(answered.size(), announced.size())), announced));
    auto const notified_path = notified.empty() ? std::vector<Eui64>{} : path_of(notified.back());
    EXPECT_TRUE(std::ranges::equal(notified_path, answered));

    // Announces stop: the path is gone, and that is notified too.
    announces.tick(10'000'000'000);
    EXPECT_EQ(as_path_notifications(sent).size(), size_t{2});
    EXPECT_TRUE(path_of(as_path_notifications(sent).back()).empty());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

//
// SET_MAX_TRANSIT_TIME / GET_MAX_TRANSIT_TIME - IEEE 1722.1-2021 Clauses 7.4.77, 7.4.78
//

namespace {

/// @p kit's answer to MAX_TRANSIT_TIME @p command for talker stream @p index, @p time_ns asked
/// of a SET: the status and the time the response carries.
auto transit_time_command(KitUnderTest& kit, uint16_t const command, uint16_t const index, uint64_t const time_ns = 0)
    -> std::pair<uint8_t, uint64_t>
{
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> body{};
    span_store(
        body,
        atdecc::aem::AemSetMaxTransitTimePayload{
            .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = index, .max_transit_time = time_ns});
    bool const set = command == atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME;
    auto const sent = set ? std::span<uint8_t const>{body} : std::span<uint8_t const>{body}.first(4);
    atdecc::AemDu header{};
    header.init_command(command, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + sent.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const r = kit->host().components().aem_handler.handle_command(header, sent, out);
    atdecc::aem::AemSetMaxTransitTimePayload answer{};
    span_load(answer, std::span<uint8_t const>{out});
    return {r.status, r.size >= body.size() ? answer.max_transit_time.get() : 0};
}

}  // namespace

TEST(avb_entity_kit_max_transit_time, without_an_entity_hook_the_kit_s_talker_shifts_the_one_stream)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    uint16_t const index = kit.talker_specs().front().index;
    uint16_t const other = kit.talker_specs().back().index;
    EXPECT_NE(index, other);
    uint64_t const configured = kit->presentation_offset_ns(index);
    EXPECT_EQ(configured, uint64_t{1'000'000});  // the classic default
    auto const get = transit_time_command(kit, atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, index);
    EXPECT_EQ(get.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(get.second, configured);
    EXPECT_EQ(kit->talker().presentation_shift(index), 0);

    // The media clock carries the configured offset: the stream is shifted by the difference.
    auto const set = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 1'500'000);
    EXPECT_EQ(set.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set.second, uint64_t{1'500'000});
    EXPECT_EQ(kit->presentation_offset_ns(index), 1'500'000U);
    EXPECT_EQ(kit->talker().presentation_shift(index), 500'000);
    EXPECT_EQ(transit_time_command(kit, atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, index).second, uint64_t{1'500'000});
    // Each stream output has its own.
    EXPECT_EQ(uint64_t{kit->presentation_offset_ns(other)}, configured);
    EXPECT_EQ(kit->talker().presentation_shift(other), 0);

    // IEEE 1722.1-2021 7.4.77.1: "Setting this field to zero (0) in the command causes the value of the
    // Max Transit Time to be returned to the default value", and "The response always contains the
    // current value".
    auto const zero = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 0);
    EXPECT_EQ(zero.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(zero.second, configured);
    EXPECT_EQ(uint64_t{kit->presentation_offset_ns(index)}, configured);
    EXPECT_EQ(kit->talker().presentation_shift(index), 0);
    EXPECT_EQ(transit_time_command(kit, atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, index).second, configured);

    // "any value in the range between 0x0 and 0x7FFFFFFF nanoseconds" (Milan v1.3 5.3.7.6): the
    // least offset that is one, and the greatest.
    EXPECT_EQ(transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 1).first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(kit->presentation_offset_ns(index), 1U);
    EXPECT_EQ(kit->talker().presentation_shift(index), 1 - 1'000'000);
    EXPECT_EQ(
        transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 0x7FFFFFFF).first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(kit->talker().presentation_shift(index), int64_t{0x7FFFFFFF} - 1'000'000);
    EXPECT_NE(
        transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 0x80000000ULL).first,
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(kit->presentation_offset_ns(index), 0x7FFFFFFFU);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_max_transit_time, a_stream_output_that_is_streaming_refuses_a_new_offset)
{
    // Milan v1.3 5.4.2.30: "If the STREAM_OUTPUT is streaming then the PAAD-AE shall refuse the
    // command with the STREAM_IS_RUNNING error code."
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the test times the departure of a Listener attribute
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.talker_transmits());
    auto const running = transit_time_command(pair.talker, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, pair.source, 1'500'000);
    EXPECT_EQ(running.first, atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    // The offset in force named again is refused as well: the text makes no exception of it.
    auto const again = transit_time_command(pair.talker, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, pair.source, 2'000'000);
    EXPECT_EQ(again.first, atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(pair.talker->presentation_offset_ns(pair.source), 2'000'000U);  // the Milan default, as before
    EXPECT_EQ(pair.talker->talker().presentation_shift(pair.source), 0);

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    pair.run(ROUNDS_PER_SECOND);
    EXPECT_FALSE(pair.talker_transmits());
    auto const stopped = transit_time_command(pair.talker, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, pair.source, 1'500'000);
    EXPECT_EQ(stopped.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(pair.talker->talker().presentation_shift(pair.source), -500'000);
}

TEST(avb_entity_kit_max_transit_time, an_entity_hook_puts_a_new_offset_in_force_or_refuses_it)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    uint16_t const index = kit.talker_specs().front().index;
    std::vector<std::pair<uint16_t, uint32_t>> applied;
    uint8_t answer = atdecc::AEM_STATUS_SUCCESS;
    kit->set_on_presentation_offset_changed([&](uint16_t const idx, uint32_t const offset_ns) -> uint8_t {
        applied.emplace_back(idx, offset_ns);
        return answer;
    });

    auto const set = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 1'500'000);
    EXPECT_EQ(set.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(applied == (std::vector<std::pair<uint16_t, uint32_t>>{{index, 1'500'000}}));
    EXPECT_EQ(transit_time_command(kit, atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, index).second, uint64_t{1'500'000});
    std::array<uint8_t, 4> const stream_output{0x00, 0x06, 0x00, static_cast<uint8_t>(index)};
    atdecc::AemDu get_info{};
    get_info.init_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, atdecc::AemDu::AEM_DATA_LENGTH + 4);
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(kit->host().components().aem_handler.handle_command(get_info, stream_output, out).status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemStreamInfoPayload info{};
    span_load(info, std::span<uint8_t const>{out});
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 1'500'000U);

    // The entity cannot while the stream runs: the time in force stays.
    answer = atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    auto const refused = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 3'000'000);
    EXPECT_EQ(refused.first, atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(refused.second, uint64_t{1'500'000});
    EXPECT_EQ(kit->presentation_offset_ns(index), 1'500'000U);

    // The kit holds no deferred offset: an IN_PROGRESS is refused, nothing deferred or kept.
    answer = atdecc::AEM_STATUS_IN_PROGRESS;
    auto const deferred = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 3'000'000);
    EXPECT_EQ(deferred.first, atdecc::AEM_STATUS_ENTITY_MISBEHAVING);
    EXPECT_EQ(deferred.second, uint64_t{1'500'000});
    EXPECT_EQ(kit->host().components().aem_handler.pending_command_count(), size_t{0});

    // Zero asks for the default: the entity is told the configured offset, and that is the answer.
    answer = atdecc::AEM_STATUS_SUCCESS;
    auto const zero = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 0);
    EXPECT_EQ(zero.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(zero.second, uint64_t{1'000'000});
    EXPECT_TRUE(applied.back() == (std::pair<uint16_t, uint32_t>{index, 1'000'000}));
    EXPECT_EQ(kit->presentation_offset_ns(index), 1'000'000U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_acmp, the_profile_chooses_which_acmp_runs)
{
    // The milan13 profile, or a Milan model with no profile named, runs
    // Milan v1.3 connection management; anything else IEEE 1722.1-2021's.
    KitUnderTest milan{make_config(2, "milan13")};
    EXPECT_TRUE(milan->host().components().acmp_is_milan());
    KitUnderTest classic{make_config(2, "classic")};
    EXPECT_FALSE(classic->host().components().acmp_is_milan());
    EXPECT_TRUE(classic->host().components().milan_acmp_talker == nullptr);
    KitUnderTest milan_model{make_config(2, "", true)};
    EXPECT_TRUE(milan_model->host().components().acmp_is_milan());
    KitUnderTest milan_model_held_to_1722_1{make_config(2, "classic", true)};
    EXPECT_FALSE(milan_model_held_to_1722_1->host().components().acmp_is_milan());
    KitUnderTest plain_model{make_config(2, "")};
    EXPECT_FALSE(plain_model->host().components().acmp_is_milan());

    // ACMP's picture of the stream outputs is in the pair that runs.
    for (auto const& spec : milan.talker_specs()) {
        EXPECT_TRUE(milan->host().components().milan_acmp_talker->get_stream(spec.index)->stream_id != Eui64{});
        EXPECT_TRUE(classic->host().components().acmp_talker.get_stream(spec.index)->stream_id != Eui64{});
    }
}

// IEEE 802.1Q 10.3, 10.7.5.2, 10.7.5.3: a link that went away and came back
// is a topology change. At the Link Up the listener forgets the Talker
// attribute it registered before (the bridge forgot its Listener with the
// link) and declares again with a LeaveAll; the sink, its talker discovered
// over ADP, probes again (5.5.2.6), and the stream is reserved and sent
// again within two seconds of gPTP's return. On the bench a 3 s link drop cost 40 s of
// audio: the old registration stayed In, the listener declared nothing new,
// and the reservation waited for the bridge's next LeaveAll.
TEST(avb_entity_kit_acmp, after_a_link_bounce_the_listener_is_reserved_and_streamed_to_again_once_gptp_is_back)
{
    KitPair pair{"milan13"};
    talker_advertises(pair, 1);  // discovered, as on the network
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());
    auto const& msrp = pair.listener->host().components().msrp_handler;

    pair.listener->on_link_down(pair.now);
    pair.now += std::chrono::seconds{3};
    pair.listener->on_link_up(pair.now);
    EXPECT_FALSE(msrp.registered_talker(pair.stream_id()).has_value());  // Flush!
    pair.run(ROUNDS_PER_SECOND / 2);
    pair.listener->on_gptp_announce(pair.now, true);  // the grandmaster heard again
    pair.run(2 * ROUNDS_PER_SECOND);                  // the random delay before the probe is at most a second
    EXPECT_TRUE(msrp.registered_talker(pair.stream_id()).has_value());
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());
}

// Milan v1.3 Annex B.1: across a grandmaster change the media clocks hold
// over and the streams keep flowing. A lost grandmaster takes both ends to
// Degraded, a reported state: the talker stays advertised and sending, the
// listener stays reserved, and the relock returns both to Ready with no
// second bring-up (no new advertise, nothing withdrawn).
TEST(avb_entity_kit_acmp, a_lost_grandmaster_degrades_both_ends_and_the_stream_keeps_flowing)
{
    KitPair pair{"milan13"};
    talker_advertises(pair, 1);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());
    auto const& talker_msrp = pair.talker->host().components().msrp_handler;
    auto const declared = talker_msrp.get_talker_stream(pair.stream_id())->state;
    EXPECT_TRUE((declared == nanoavb::TalkerReservationState::Advertising) || (declared == nanoavb::TalkerReservationState::Ready));

    pair.talker->on_gptp_announce(pair.now, false);
    pair.listener->on_gptp_announce(pair.now, false);
    EXPECT_EQ(pair.talker->host().state_string(), "Degraded");
    EXPECT_EQ(pair.listener->host().state_string(), "Degraded");
    EXPECT_TRUE(pair.talker->host().streams_up());

    pair.run(6 * ROUNDS_PER_SECOND);  // past Milan's five seconds of holdover
    EXPECT_EQ(talker_msrp.get_talker_stream(pair.stream_id())->state, declared);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());

    pair.talker->on_gptp_announce(pair.now, true);
    pair.listener->on_gptp_announce(pair.now, true);
    EXPECT_EQ(pair.talker->host().state_string(), "Ready");
    EXPECT_EQ(pair.listener->host().state_string(), "Ready");
    pair.run(ROUNDS_PER_SECOND);
    EXPECT_EQ(talker_msrp.get_talker_stream(pair.stream_id())->state, declared);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());
}

TEST(avb_entity_kit_acmp, a_milan_listener_bound_to_a_milan_talker_settles_reserves_and_is_streamed_to)
{
    using atdecc::MilanSinkState;
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the unbind below is timed
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    EXPECT_EQ(
        pair.talker->host().components().msrp_handler.get_talker_stream(pair.stream_id())->state,
        nanoavb::TalkerReservationState::Waiting);  // 4.3.3.1: nothing declared unasked
    EXPECT_FALSE(pair.talker_transmits());

    // 5.5.2.4: the bind is answered at once, and does not involve the talker.
    pair.bind();
    auto const bound = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE);
    EXPECT_TRUE(bound.has_value());
    EXPECT_EQ(bound->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(bound->connection_count.get(), 1);
    EXPECT_EQ(bound->stream_id, Eui64{});

    // 5.5.2.6: the listener probed by itself, the talker answered with its
    // parameters and no connection (5.5.4.1), and the sink settled on them.
    auto const probe = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    auto const answer = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    EXPECT_TRUE(probe.has_value() && answer.has_value());
    EXPECT_EQ(probe->controller_entity_id, CONTROLLER_ID);
    EXPECT_EQ(probe->flags.get(), atdecc::acmp_flags::FAST_CONNECT);
    EXPECT_EQ(answer->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(answer->connection_count.get(), 0);
    EXPECT_EQ(answer->stream_id, pair.talker->host().components().talker_stream(pair.source)->stream_id);
    EXPECT_TRUE(sink.is_settled());
    EXPECT_EQ(sink.context().srp.stream_dest_mac, pair.talker->host().components().talker_stream(pair.source)->stream_dest_mac);
    EXPECT_EQ(sink.context().srp.stream_vlan_id, 2);
    EXPECT_EQ(pair.talker->host().components().acmp_talker.connection_count(pair.source), 0U);

    // SRP does the rest: the probe declared the Talker attribute (4.3.3.1),
    // the listener registers it and declares Ready, the talker streams.
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);
    EXPECT_EQ(sink.context().probing_status, atdecc::MilanProbingStatus::Completed);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());  // on the reservation alone: no ACMP connection exists
    // 5.3.8.5: the Listener declaration follows the Talker attribute that was probed, and no other.
    auto const followed = pair.listener->host().components().msrp_handler.get_listener_stream(pair.stream_id())->follows;
    EXPECT_TRUE(followed.has_value());
    EXPECT_TRUE(followed.has_value() && (followed->dest_address == sink.context().srp.stream_dest_mac) && (followed->vlan_id == 2));

    // It holds with no further ACMP: past the probe's 15 seconds and through
    // several LeaveAlls, at every round, with no grace to carry it (the
    // registrar keeps the Listener registered for LeaveTime).
    size_t const acmp_so_far = pair.wire.size();
    bool held = true;
    for (int round = 0; round < (40 * ROUNDS_PER_SECOND); ++round) {
        pair.run(1);
        held = held && pair.talker_transmits() && (sink.state() == MilanSinkState::SettledRsvOk);
    }
    EXPECT_TRUE(held);
    EXPECT_EQ(pair.wire.size(), acmp_so_far);

    // GET_RX_STATE and GET_TX_STATE as Milan has them (Tables 5.44 and 5.52).
    pair.controller_sends(controller_command(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND, Eui64{}, 0, LISTENER_ID, pair.sink));
    auto const rx_state = pair.last(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE);
    EXPECT_EQ(rx_state->talker_entity_id, TALKER_ID);
    EXPECT_EQ(rx_state->connection_count.get(), 1);
    EXPECT_EQ(rx_state->flags.get(), atdecc::acmp_flags::FAST_CONNECT);
    EXPECT_EQ(rx_state->stream_id, answer->stream_id);
    pair.controller_sends(controller_command(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, TALKER_ID, pair.source, Eui64{}, 0));
    auto const tx_state = pair.last(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_RESPONSE);
    EXPECT_EQ(tx_state->connection_count.get(), 0);
    EXPECT_EQ(tx_state->flags.get(), 0);
    EXPECT_EQ(tx_state->stream_id, answer->stream_id);
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_COMMAND, TALKER_ID, pair.source, Eui64{}, 0));
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_RESPONSE)->status(), atdecc::ACMP_STATUS_NOT_SUPPORTED);

    // 5.5.2.5: the unbind is answered at once, the Listener declaration goes,
    // and the talker, told nothing, stops when SRP shows nobody listening.
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE)->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_FALSE(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND).has_value());
    EXPECT_EQ(sink.state(), MilanSinkState::Unbound);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Idle);
    // The gate has no grace under Milan: the stream stops with the Listener's
    // registration, a join time after the unbind, not five seconds later.
    pair.run(ROUNDS_PER_SECOND);
    EXPECT_FALSE(pair.talker_transmits());
    pair.run(7 * ROUNDS_PER_SECOND);
    EXPECT_FALSE(pair.talker_transmits());
    EXPECT_EQ(
        pair.talker->host().components().msrp_handler.get_talker_stream(pair.stream_id())->state,
        nanoavb::TalkerReservationState::Waiting);

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_acmp, a_milan_sink_whose_talker_withdraws_its_attribute_probes_again)
{
    // 5.5.2.6: an interrupted stream. The talker's stop takes its Talker
    // attribute away; the sink drops its parameters and its declaration and
    // waits for the talker's ADP before it asks again.
    using atdecc::MilanSinkState;
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the withdrawal below is timed
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);

    (void)pair.talker->host().components().msrp_handler.talker_withdraw(pair.stream_id(), pair.now);
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWAvail);  // the talker was never discovered over ADP
    EXPECT_TRUE(sink.is_bound());
    EXPECT_EQ(sink.context().srp.stream_id, Eui64{});
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Idle);

    // The talker back on the network: its ADP, a random delay of at most a second, a probe, and the stream again.
    (void)pair.talker->host().components().msrp_handler.talker_advertise(
        pair.talker->make_talker_srp_info(pair.talker.talker_specs().front()), pair.now);
    size_t const before = pair.wire.size();
    talker_advertises(pair, 1);
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWDelay);
    pair.run(3 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.wire.size() > before);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);
    EXPECT_TRUE(pair.talker_transmits());

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_acmp, a_classic_pair_connects_as_ieee_1722_1_has_it)
{
    // The same two kits held to IEEE 1722.1-2021: the listener relays the
    // connect to the talker, the talker counts the listener, and the
    // controller is answered once the talker has answered.
    KitPair pair{"classic"};
    EXPECT_EQ(
        pair.talker->host().components().msrp_handler.get_talker_stream(pair.stream_id())->state,
        nanoavb::TalkerReservationState::Advertising);  // declared from the start
    pair.bind();
    auto const relayed = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    auto const answer = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    auto const connected = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE);
    EXPECT_TRUE(relayed.has_value() && answer.has_value() && connected.has_value());
    EXPECT_EQ(answer->connection_count.get(), 1);
    EXPECT_EQ(connected->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(connected->stream_id, pair.talker->host().components().acmp_talker.get_stream(pair.source)->stream_id);
    EXPECT_TRUE(pair.listener->host().components().acmp_listener.is_connected(pair.sink));
    EXPECT_EQ(pair.talker->host().components().acmp_talker.connection_count(pair.source), 1U);
    EXPECT_TRUE(pair.listener->host().components().listener_sink(pair.sink)->connected);

    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());
    // An IEEE 1722.1 connection follows any Talker attribute of its StreamID.
    EXPECT_FALSE(pair.listener->host().components().msrp_handler.get_listener_stream(pair.stream_id())->follows.has_value());

    // The disconnect goes through the talker, which forgets the listener and stops.
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_TRUE(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND).has_value());
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE)->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(pair.talker->host().components().acmp_talker.connection_count(pair.source), 0U);
    EXPECT_FALSE(pair.talker_transmits());

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

// Milan v1.3 5.5.2.2 leaves DISCONNECT_TX_COMMAND "to provide compatibility with non-Milan 1722
// devices". A talker of IEEE 1722.1 puts the Milan listener that probes it on its connection list,
// and nothing else takes it off again.
TEST(avb_entity_kit_acmp, a_milan_listener_that_leaves_an_ieee_1722_1_talker_is_taken_off_its_connection_list)
{
    using atdecc::MilanSinkState;
    KitPair pair{"classic", make_io_config(LISTENER_ID, "milan13")};
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    auto const& talker = pair.talker->host().components().acmp_talker;

    pair.bind();
    auto const answer = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    EXPECT_TRUE(answer.has_value());
    EXPECT_EQ(answer->connection_count.get(), 1);  // the talker counts the listener
    EXPECT_EQ(talker.connection_count(pair.source), 1U);
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);
    EXPECT_TRUE(pair.talker_transmits());

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE)->status(), atdecc::ACMP_STATUS_SUCCESS);
    auto const told = pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND);
    EXPECT_TRUE(told.has_value());
    EXPECT_EQ(told->talker_entity_id, TALKER_ID);
    EXPECT_EQ(told->talker_unique_id.get(), pair.source);
    EXPECT_EQ(told->listener_entity_id, LISTENER_ID);
    EXPECT_EQ(told->listener_unique_id.get(), pair.sink);
    // The talker answered and forgot the listener; its answer changes nothing at the sink.
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_RESPONSE)->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(talker.connection_count(pair.source), 0U);
    EXPECT_EQ(sink.state(), MilanSinkState::Unbound);
    EXPECT_FALSE(pair.talker_transmits());

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_acmp, a_milan_talker_without_a_valid_address_says_so_to_a_probe)
{
    // 5.5.4.1 step 3: after MAAP reports the range lost, a listener that
    // probes is told, and retries in four seconds (5.5.3.6.18 step 3).
    KitUnderTest kit{make_config(2, "milan13")};
    bring_up(kit);
    std::vector<atdecc::AcmpCommandResponse> sent{};
    kit->host().components().milan_acmp_talker->set_tx_response([&sent](atdecc::AcmpCommandResponse const& pdu) {
        sent.push_back(pdu);
        return true;
    });
    uint16_t const index = kit.talker_specs().front().index;
    probe_talker_stream(kit, index, TimePoint{std::chrono::seconds{4}});
    EXPECT_EQ(sent.back().status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(sent.back().stream_dest_mac, kit->host().components().talker_stream(index)->stream_dest_mac);

    kit->host().components().msrp_handler.set_talker_addresses_valid(false);  // what the MAAP helper does on a conflict
    probe_talker_stream(kit, index, TimePoint{std::chrono::seconds{5}});
    EXPECT_EQ(sent.back().status(), atdecc::ACMP_STATUS_TALKER_DEST_MAC_FAIL);

    kit->host().components().msrp_handler.set_talker_addresses_valid(true);
    probe_talker_stream(kit, index, TimePoint{std::chrono::seconds{6}});
    EXPECT_EQ(sent.back().status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{7}}));
}

TEST(avb_entity_kit_acmp, a_milan_talker_stream_without_a_destination_says_so_to_a_probe)
{
    // 5.5.4.1 step 3: a stream with no destination address (none configured for its kind) has no
    // valid one, whatever MAAP says.
    auto config = make_config(2, "milan13");
    config.aaf_talker_dest_mac = Eui48{};
    config.am824_talker_dest_mac = Eui48{};
    config.crf_talker_dest_mac = Eui48{};
    KitUnderTest kit{std::move(config)};
    bring_up(kit);
    std::vector<atdecc::AcmpCommandResponse> sent{};
    kit->host().components().milan_acmp_talker->set_tx_response([&sent](atdecc::AcmpCommandResponse const& pdu) {
        sent.push_back(pdu);
        return true;
    });
    uint16_t const index = kit.talker_specs().front().index;
    auto const stream = kit->host().components().talker_stream(index);
    EXPECT_TRUE(stream.has_value() && stream->stream_dest_mac == Eui48{});
    probe_talker_stream(kit, index, TimePoint{std::chrono::seconds{4}});
    EXPECT_FALSE(sent.empty());
    EXPECT_EQ(sent.back().status(), atdecc::ACMP_STATUS_TALKER_DEST_MAC_FAIL);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

TEST(avb_entity_kit_acmp, a_locked_milan_entity_refuses_another_controllers_bind)
{
    // 5.5.2.4: the lock is the AEM handler's; ACMP asks it.
    KitPair pair{"milan13"};
    lock_entity(pair.listener, OTHER_CONTROLLER_ID);
    pair.bind();
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE)->status(), atdecc::ACMP_STATUS_CONTROLLER_NOT_AUTHORIZED);
    EXPECT_FALSE(pair.listener->host().components().milan_acmp_listener->is_bound(pair.sink));
    EXPECT_FALSE(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND).has_value());

    pair.listener->host().components().aem_handler.release_lock();
    lock_entity(pair.listener, CONTROLLER_ID);  // the controller that binds holds the lock
    pair.bind();
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE)->status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_TRUE(pair.listener->host().components().milan_acmp_listener->is_bound(pair.sink));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_acmp, a_milan_binding_is_in_the_file_before_the_answer_and_starts_the_next_entity_bound)
{
    SKIP_WITHOUT_STATE_STORE();
    // 5.5.2.4 and 5.5.3.6.2
    using atdecc::MilanSinkState;
    auto const path = (std::filesystem::temp_directory_path() / "statusbar_milan_bindings_functional_test.txt").string();
    (void)std::filesystem::remove(path);
    uint16_t sink_index = 0;
    {
        KitPair pair{"milan13", path};
        sink_index = pair.sink;
        auto bind =
            controller_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink);
        bind.flags = atdecc::acmp_flags::STREAMING_WAIT;
        pair.controller_sends(bind);
        EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE)->status(), atdecc::ACMP_STATUS_SUCCESS);
        auto const saved = load_saved_listener_bindings(path);
        EXPECT_TRUE(saved.has_value());
        EXPECT_EQ(saved->size(), 1U);
        EXPECT_EQ(saved->front().listener_unique_id, pair.sink);
        EXPECT_EQ(saved->front().talker_entity_id, TALKER_ID);
        EXPECT_EQ(saved->front().talker_unique_id, pair.source);
        EXPECT_EQ(saved->front().controller_entity_id, CONTROLLER_ID);
        EXPECT_TRUE(saved->front().streaming_wait);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }

    // The entity started again, as after a power cycle: bound, and waiting for its talker's ADP.
    KitPair again{"milan13", path};
    auto const& sink = *again.listener->host().components().milan_acmp_listener->sink(sink_index);
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWAvail);
    EXPECT_EQ(sink.context().binding->talker_entity_id, TALKER_ID);
    EXPECT_EQ(sink.context().binding->controller_entity_id, CONTROLLER_ID);
    EXPECT_TRUE(sink.context().binding->streaming_wait);
    // 5.3.8.7: the stopped state is restored with the binding, before any frame can arrive.
    EXPECT_TRUE(again.listener->listener()->stream_stopped(sink_index));
    again.run(8 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(again.wire.empty());  // nothing is asked of a talker not yet heard from

    talker_advertises(again, 1);
    again.run(3 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);
    EXPECT_TRUE(again.talker_transmits());

    // An unbind takes it out of the file too.
    again.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, again.source, LISTENER_ID, sink_index));
    EXPECT_TRUE(load_saved_listener_bindings(path)->empty());
    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
    (void)std::filesystem::remove(path);
}

TEST(avb_entity_kit_acmp, without_a_bindings_file_a_milan_binding_lasts_a_stop_and_start_of_the_kit)
{
    using atdecc::MilanSinkState;
    KitPair pair{"milan13"};
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.listener.start(pair.now));
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWAvail);  // as after a power cycle (5.5.1.4)
    EXPECT_TRUE(sink.is_bound());
    EXPECT_EQ(sink.context().srp.stream_id, Eui64{});
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Idle);

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

//
// BIND_STREAM, UNBIND_STREAM and GET_STREAM_INPUT_INFO_EX - Milan v1.3 5.4.4.6 to 5.4.4.8
//

namespace {

/// A Milan pair whose listener is a Milan model, so that it answers MVU, and
/// a controller that speaks MVU to it: each response is kept.
struct MvuKitPair
{
    KitPair pair;
    std::vector<std::vector<uint8_t>> responses{};

    MvuKitPair()
        : pair{"milan13", milan_listener_config()}
    {
        pair.listener->host().components().aem_handler.set_send_response(
            [this](Eui48 const&, std::span<uint8_t const> const response) {
                responses.emplace_back(response.begin(), response.end());
                return true;
            });
    }

    static auto milan_listener_config() -> AvbEntityAudioIOConfig
    {
        auto config = make_io_config(LISTENER_ID, "milan13");
        config.milan = true;
        return config;
    }

    /// The controller sends @p data as the MVU command @p command to the listener.
    template <typename Data>
    void controller_sends(uint16_t const command, Data const& data, Eui64 const& controller = CONTROLLER_ID)
    {
        atdecc::AecpMvuDu du{};
        du.init_command(command, static_cast<uint16_t>(Data::LENGTH));
        du.common.target_entity_id = LISTENER_ID;
        du.common.controller_entity_id = controller;
        std::vector<uint8_t> frame(atdecc::AecpMvuDu::LENGTH + Data::LENGTH);
        span_store(std::span<uint8_t>{frame}.first(atdecc::AecpMvuDu::LENGTH), du);
        span_store(std::span<uint8_t>{frame}.subspan(atdecc::AecpMvuDu::LENGTH), data);
        pair.listener->host().net_handlers()->atdecc_handler().dispatch_frame(
            ns_of(pair.now), Eui48{0x02, 0, 0, 0, 0, 0x09}, frame);
        pair.deliver();
    }

    void bind_stream()
    {
        atdecc::MvuBindStream bind{};
        bind.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT;
        bind.descriptor_index = pair.sink;
        bind.talker_entity_id = TALKER_ID;
        bind.talker_stream_index = pair.source;
        controller_sends(atdecc::MVU_COMMAND_BIND_STREAM, bind);
    }

    [[nodiscard]] auto sink_named() const -> atdecc::MvuStreamInput
    {
        atdecc::MvuStreamInput input{};
        input.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT;
        input.descriptor_index = pair.sink;
        return input;
    }

    /// The status of the last response.
    [[nodiscard]] auto last_status() const -> uint8_t
    {
        atdecc::AecpMvuDu du{};
        span_load(du, std::span<uint8_t const>{responses.back()}.first(atdecc::AecpMvuDu::LENGTH));
        return du.common.status();
    }

    /// The sink's info, as GET_STREAM_INPUT_INFO_EX answers it now.
    auto info() -> atdecc::MvuGetStreamInputInfoExResponse
    {
        controller_sends(atdecc::MVU_COMMAND_GET_STREAM_INPUT_INFO_EX, sink_named());
        atdecc::MvuGetStreamInputInfoExResponse answer{};
        span_load(answer, std::span<uint8_t const>{responses.back()}.subspan(atdecc::AecpMvuDu::LENGTH));
        return answer;
    }
};

}  // namespace

TEST(avb_entity_kit_mvu, a_milan_listener_bound_with_bind_stream_settles_and_says_how_far_it_is)
{
    using atdecc::MilanSinkState;
    MvuKitPair mvu;
    auto& pair = mvu.pair;
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    EXPECT_EQ(mvu.info().pbsta(), 0);  // PROBING_DISABLED

    // 5.5.3.2: the bind is the sink's, whichever protocol brought it. The
    // answer is the MVU one and no BIND_RX_RESPONSE goes out beside it.
    mvu.bind_stream();
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_SUCCESS);
    EXPECT_FALSE(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE).has_value());
    EXPECT_TRUE(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND).has_value());
    EXPECT_EQ(pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND)->controller_entity_id, CONTROLLER_ID);
    EXPECT_TRUE(sink.is_settled());

    auto const settled = mvu.info();
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_SUCCESS);
    EXPECT_EQ(settled.talker_entity_id, TALKER_ID);
    EXPECT_EQ(settled.talker_unique_id.get(), pair.source);
    EXPECT_EQ(settled.pbsta(), 3);  // PROBING_COMPLETED
    EXPECT_EQ(settled.acmpsta(), 0);

    // The reservation follows as after an ACMP bind.
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);

    mvu.controller_sends(atdecc::MVU_COMMAND_UNBIND_STREAM, mvu.sink_named());
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_SUCCESS);
    EXPECT_FALSE(sink.is_bound());
    EXPECT_FALSE(pair.last(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE).has_value());
    auto const unbound = mvu.info();
    EXPECT_EQ(unbound.talker_entity_id, Eui64{});
    EXPECT_EQ(unbound.pbsta(), 0);

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_mvu, a_locked_milan_entity_answers_another_controllers_bind_stream_entity_locked)
{
    // Tables 5.33 and 5.39: the same lock that refuses a BIND_RX_COMMAND
    // CONTROLLER_NOT_AUTHORIZED, under the name AECP has for it.
    MvuKitPair mvu;
    auto& pair = mvu.pair;
    lock_entity(pair.listener, OTHER_CONTROLLER_ID);
    mvu.bind_stream();
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_ENTITY_LOCKED);
    EXPECT_FALSE(pair.listener->host().components().milan_acmp_listener->is_bound(pair.sink));
    EXPECT_TRUE(pair.wire.empty());

    pair.listener->host().components().aem_handler.release_lock();
    lock_entity(pair.listener, CONTROLLER_ID);  // the controller that binds holds the lock
    mvu.bind_stream();
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_SUCCESS);
    EXPECT_TRUE(pair.listener->host().components().milan_acmp_listener->is_bound(pair.sink));

    // Locked out of the unbind too, and of nothing that only reads.
    pair.listener->host().components().aem_handler.release_lock();
    lock_entity(pair.listener, OTHER_CONTROLLER_ID);
    mvu.controller_sends(atdecc::MVU_COMMAND_UNBIND_STREAM, mvu.sink_named());
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_ENTITY_LOCKED);
    EXPECT_TRUE(pair.listener->host().components().milan_acmp_listener->is_bound(pair.sink));
    EXPECT_EQ(mvu.info().talker_entity_id, TALKER_ID);
    EXPECT_EQ(mvu.last_status(), atdecc::MVU_STATUS_SUCCESS);

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_mvu, a_milan_model_held_to_ieee_1722_1_says_it_does_not_implement_bind_stream)
{
    // It answers GET_MILAN_INFO, without MVU_BINDING, and has no sink to bind.
    auto config = make_io_config(LISTENER_ID, "classic");
    config.milan = true;
    KitUnderTest kit{config};
    bring_up(kit);
    std::vector<std::vector<uint8_t>> responses{};
    kit->host().components().aem_handler.set_send_response([&responses](Eui48 const&, std::span<uint8_t const> const response) {
        responses.emplace_back(response.begin(), response.end());
        return true;
    });
    atdecc::MvuBindStream bind{};
    bind.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    bind.talker_entity_id = TALKER_ID;
    atdecc::AecpMvuDu du{};
    du.init_command(atdecc::MVU_COMMAND_BIND_STREAM, atdecc::MvuBindStream::LENGTH);
    du.common.target_entity_id = LISTENER_ID;
    du.common.controller_entity_id = CONTROLLER_ID;
    std::vector<uint8_t> frame(atdecc::AecpMvuDu::LENGTH + atdecc::MvuBindStream::LENGTH);
    span_store(std::span<uint8_t>{frame}.first(atdecc::AecpMvuDu::LENGTH), du);
    span_store(std::span<uint8_t>{frame}.subspan(atdecc::AecpMvuDu::LENGTH), bind);
    kit->host().net_handlers()->atdecc_handler().dispatch_frame(0, Eui48{0x02, 0, 0, 0, 0, 0x09}, frame);
    EXPECT_EQ(responses.size(), 1U);
    if (responses.size() == 1) {
        atdecc::AecpMvuDu answer{};
        span_load(answer, std::span<uint8_t const>{responses.front()}.first(atdecc::AecpMvuDu::LENGTH));
        EXPECT_EQ(answer.common.status(), atdecc::MVU_STATUS_NOT_IMPLEMENTED);
    }
    EXPECT_TRUE(kit.stop(TimePoint{}));
}

//
// The media clock follows a CRF stream in frequency and phase - Milan v1.3 7.6.1
//

TEST(avb_entity_kit_crf_clock, the_media_rate_holds_the_media_clock_on_the_crf_streams_events)
{
    // A remote clock 20 ppm fast: a CRF timestamp every 96 of its events, each read 100 us
    // after it was made and 2 ms before the event it names.
    constexpr double RATIO = 1.0 + 20e-6;
    constexpr double PERIOD_NS = (1e9 / 48000.0) * RATIO;
    constexpr int64_t START = 5'000'000'000;
    KitUnderTest kit{make_config(2, "classic"), uint16_t{0}};
    uint64_t sent = 0;
    auto const event_of = [](uint64_t const k) {
        return static_cast<uint64_t>(START + 2'007'000 + std::llround(static_cast<double>(k) * 96.0 * PERIOD_NS));
    };
    double furthest = 0.0;
    for (int64_t now = START; now < (START + 10'000'000'000); now += 125'000) {
        for (; (static_cast<int64_t>(event_of(sent)) - 2'000'000) <= now; ++sent) {
            kit->crf_recovery().on_crf_timestamp(event_of(sent), static_cast<int64_t>(event_of(sent)) - 1'900'000);
        }
        double const r = kit.media_tick(now);
        furthest = std::max(furthest, std::abs(r - RATIO));
    }
    // The rate went off the recovered one to close the phase, and is back on it.
    EXPECT_TRUE(furthest > 1e-6);
    EXPECT_TRUE(std::abs(kit.media_tick(START + 10'000'000'000) - RATIO) < 1e-8);
    auto const error = kit->crf_phase_error_ns();
    EXPECT_TRUE(error.has_value() && (std::abs(*error) < 5.0));
}

TEST(avb_entity_kit_crf_clock, a_kit_whose_clock_source_is_not_the_crf_input_keeps_its_own_rate)
{
    KitUnderTest kit{make_config(2, "classic")};
    for (int i = 0; i < 64; ++i) {
        kit->crf_recovery().on_crf_timestamp(
            uint64_t{5'002'000'000} + (uint64_t{2'000'040} * static_cast<uint64_t>(i)), 5'000'000'000 + (2'000'040 * i));
    }
    EXPECT_TRUE(kit->crf_recovery().estimate().locked);
    EXPECT_TRUE(kit.media_tick(5'200'000'000) == 1.0);
    EXPECT_FALSE(kit->crf_phase_error_ns().has_value());
}

//
// A stopped stream input - Milan v1.3 5.3.8.7, 5.4.2.19, 5.4.2.20
//

namespace {

/// One stream descriptor of a kit.
struct StreamOf
{
    KitUnderTest& kit;
    uint16_t index{0};
    uint16_t type{atdecc::aem::DESCRIPTOR_STREAM_INPUT};
};

/// START_STREAMING or STOP_STREAMING (@p command) for @p stream, from @p controller: the status.
auto streaming_command(StreamOf const stream, uint16_t const command, Eui64 const& controller = CONTROLLER_ID) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(command, atdecc::aem::AemStreamingPayload::LENGTH);
    header.controller_entity_id = controller;
    atdecc::aem::AemStreamingPayload payload{};
    payload.descriptor_type = stream.type;
    payload.descriptor_index = stream.index;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return stream.kit->host().components().aem_handler.handle_command(header, make_const_span(payload), out).status;
}

/// START_STREAMING or STOP_STREAMING (@p command) for STREAM_INPUT @p index of @p kit.
auto streaming_command(KitUnderTest& kit, uint16_t const command, uint16_t const index, Eui64 const& controller = CONTROLLER_ID)
    -> uint8_t
{
    return streaming_command(StreamOf{.kit = kit, .index = index}, command, controller);
}

/// Whether GET_STREAM_INFO reports @p index of @p kit, a STREAM_INPUT unless @p type says otherwise, as STREAMING_WAIT.
auto reports_streaming_wait(KitUnderTest& kit, uint16_t const index, uint16_t const type = atdecc::aem::DESCRIPTOR_STREAM_INPUT)
    -> bool
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, atdecc::aem::AemGetStreamInfoCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetStreamInfoCommandPayload asked{};
    asked.descriptor_type = type;
    asked.descriptor_index = index;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemStreamInfoPayload info{};
    span_load(info, std::span<uint8_t const>{out}.first(atdecc::aem::AemStreamInfoPayload::LENGTH));
    return (info.flags.get() & atdecc::aem::stream_info_flags::STREAMING_WAIT) != 0;
}

}  // namespace

TEST(avb_entity_kit_stopped, a_milan_input_bound_stopped_discards_until_it_is_started)
{
    // A bind with STREAMING_WAIT binds the input in the stopped state
    // (Table 5.19 and its ACMP twin). The sink probes, settles and reserves
    // all the same, and the talker streams: only the input's own taking of
    // the frames is off (5.3.8.7, 5.5.4.1).
    KitPair pair{"milan13"};
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    auto const* const inputs = pair.listener->listener();
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));
    EXPECT_FALSE(reports_streaming_wait(pair.listener, pair.sink));

    auto bind = controller_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink);
    bind.flags = atdecc::acmp_flags::STREAMING_WAIT;
    pair.controller_sends(bind);
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(inputs->stream_stopped(pair.sink));
    EXPECT_TRUE(reports_streaming_wait(pair.listener, pair.sink));
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::SettledRsvOk);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.talker_transmits());

    // 5.4.2.19: START_STREAMING on a bound and stopped input starts it, and the state is saved with the binding.
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_START_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));
    EXPECT_FALSE(reports_streaming_wait(pair.listener, pair.sink));
    EXPECT_FALSE(sink.context().binding->streaming_wait);
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::SettledRsvOk);

    // 5.4.2.20, and back.
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(inputs->stream_stopped(pair.sink));
    EXPECT_TRUE(sink.context().binding->streaming_wait);
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_TRUE(pair.last(atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE)->is_streaming_wait());

    // A bind without the flag starts it: the state is the binding's.
    pair.bind();
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_stopped, an_unbound_milan_input_is_not_stopped_and_a_command_for_it_has_no_effect)
{
    // "The started/stopped state is undefined when the Stream Input is not
    // bound", and START and STOP_STREAMING have "no effect on a Stream Input
    // that is not already bound": they are answered, and change nothing.
    KitPair pair{"milan13"};
    auto const* const inputs = pair.listener->listener();
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));
    EXPECT_FALSE(reports_streaming_wait(pair.listener, pair.sink));

    // Bound and stopped, then unbound: the binding's state goes with the binding.
    pair.bind();
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(inputs->stream_stopped(pair.sink));
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));
    EXPECT_FALSE(reports_streaming_wait(pair.listener, pair.sink));
    // A new bind does not find the old state.
    pair.bind();
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_stopped, a_locked_milan_entity_refuses_another_controllers_stop_streaming)
{
    // 5.4.2.20: "it shall not accept a STOP_STREAMING command from a different controller".
    KitPair pair{"milan13"};
    pair.bind();
    lock_entity(pair.listener, OTHER_CONTROLLER_ID);
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink), atdecc::AEM_STATUS_ENTITY_LOCKED);
    EXPECT_FALSE(pair.listener->listener()->stream_stopped(pair.sink));
    EXPECT_EQ(
        streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink, OTHER_CONTROLLER_ID),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(pair.listener->listener()->stream_stopped(pair.sink));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_stopped, a_milan_stream_output_cannot_be_stopped)
{
    // Milan v1.3 5.4.2.19, 5.4.2.20: "shall not support ... for a Stream
    // Output (NOT_SUPPORTED shall be returned)". 5.3.7.3: an output streams
    // while its Talker attribute is declared and a Listener registered.
    KitPair pair{"milan13"};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.talker_transmits());
    StreamOf const output{.kit = pair.talker, .index = pair.source, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};

    EXPECT_EQ(streaming_command(output, atdecc::AEM_COMMAND_STOP_STREAMING), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_FALSE(pair.talker->talker().stream_stopped(pair.source));
    EXPECT_TRUE(pair.talker_transmits());
    EXPECT_FALSE(reports_streaming_wait(pair.talker, pair.source, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT));  // Table 5.9: always 0
    EXPECT_EQ(streaming_command(output, atdecc::AEM_COMMAND_START_STREAMING), atdecc::AEM_STATUS_NOT_SUPPORTED);
    pair.run(ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.talker_transmits());

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_stopped, an_ieee_1722_1_stream_output_is_stopped_and_started_as_before)
{
    // IEEE 1722.1-2021 7.4.35, 7.4.36 and Table 7-145: the classic profile is unchanged.
    KitPair pair{"classic"};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.talker_transmits());
    StreamOf const output{.kit = pair.talker, .index = pair.source, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};

    // The latch is the talker streams' own, beside the gate: a stopped stream is not sent.
    EXPECT_EQ(streaming_command(output, atdecc::AEM_COMMAND_STOP_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(pair.talker->talker().stream_stopped(pair.source));
    EXPECT_TRUE(reports_streaming_wait(pair.talker, pair.source, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT));
    EXPECT_EQ(streaming_command(output, atdecc::AEM_COMMAND_START_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(pair.talker->talker().stream_stopped(pair.source));
    EXPECT_FALSE(reports_streaming_wait(pair.talker, pair.source, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_stopped, an_ieee_1722_1_input_is_stopped_and_started_by_the_two_commands)
{
    // Under IEEE 1722.1 connection management the state is the command's
    // alone (7.4.35, 7.4.36): nothing binds an input stopped, nothing saves it.
    KitPair pair{"classic"};
    pair.bind();
    auto const* const inputs = pair.listener->listener();
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(inputs->stream_stopped(pair.sink));
    EXPECT_TRUE(reports_streaming_wait(pair.listener, pair.sink));
    EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_START_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(inputs->stream_stopped(pair.sink));
    EXPECT_FALSE(reports_streaming_wait(pair.listener, pair.sink));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

namespace {

/// An empty state directory of the test's own, and the listener's directory inside it.
struct StateDir
{
    std::filesystem::path state;
    std::filesystem::path entity;

    explicit StateDir(char const* const name)
        : state{std::filesystem::temp_directory_path() / name}
        , entity{state / entity_state_dir_name(LISTENER_ID)}
    {
        std::filesystem::remove_all(state);
        std::filesystem::create_directories(state);
    }
    StateDir(StateDir const&) = delete;
    auto operator=(StateDir const&) -> StateDir& = delete;
    ~StateDir() { std::filesystem::remove_all(state); }

    [[nodiscard]] auto bindings() const -> std::string { return (entity / entity_state_file::LISTENER_BINDINGS).string(); }

    /// The listener's configuration under @p profile with this state directory.
    [[nodiscard]] auto listener_config(std::string_view const profile, std::string bindings_path = {}) const
        -> AvbEntityAudioIOConfig
    {
        auto config = make_io_config(LISTENER_ID, profile, std::move(bindings_path));
        config.state_dir = state.string();
        return config;
    }
};

}  // namespace

TEST(avb_entity_kit_state, a_milan_kit_saves_its_bindings_in_its_own_state_directory_and_starts_bound_from_them)
{
    SKIP_WITHOUT_STATE_STORE();
    // Milan v1.3 5.3.8.3 with no file named: <state>/<entity ID>/listener-bindings.
    using atdecc::MilanSinkState;
    StateDir const dir{"statusbar_state_dir_functional_test"};
    uint16_t sink_index = 0;
    {
        KitPair pair{"milan13", dir.listener_config("milan13")};
        sink_index = pair.sink;
        EXPECT_EQ(dir.entity.filename().string(), std::string{"000102030405060a"});
        EXPECT_TRUE(std::filesystem::is_directory(dir.entity));
        pair.bind();
        auto const saved = load_saved_listener_bindings(dir.bindings());
        EXPECT_TRUE(saved.has_value());
        EXPECT_EQ(saved->size(), 1U);
        EXPECT_EQ(saved->front().talker_entity_id, TALKER_ID);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
    KitPair again{"milan13", dir.listener_config("milan13")};
    auto const& sink = *again.listener->host().components().milan_acmp_listener->sink(sink_index);
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWAvail);
    EXPECT_EQ(sink.context().binding->talker_entity_id, TALKER_ID);
    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
}

// With the kit's engines as the data plane (kit_data_plane) a Milan kit's bindings are the same listener-bindings
// file, and it starts bound from them; its directory keeps one file per kind and nothing else of the kit's.
TEST(avb_entity_kit_state, a_kit_data_plane_starts_bound_from_its_saved_bindings)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_data_plane_functional_test"};
    auto config = dir.listener_config("milan13");
    config.kit_data_plane = true;
    uint16_t sink_index = 0;
    {
        KitPair pair{"milan13", config};
        sink_index = pair.sink;
        pair.bind();
        auto const saved = load_saved_listener_bindings(dir.bindings());
        EXPECT_TRUE(saved.has_value() && saved->size() == 1U && saved->front().talker_entity_id == TALKER_ID);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
    KitPair again{"milan13", config};
    auto const& sink = *again.listener->host().components().milan_acmp_listener->sink(sink_index);
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::PrbWAvail);
    EXPECT_EQ(sink.context().binding->talker_entity_id, TALKER_ID);
    EXPECT_FALSE(std::filesystem::exists(dir.entity / "entity-state"));
    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
}

// A Milan listener's bindings name stream inputs by index (Milan v1.3 Section 5.3.8.3), so after a move to
// another entity model the old model's are set aside with its other files, not restored onto other inputs, and come
// back when that model runs again.
TEST(avb_entity_kit_state, a_milan_kit_of_another_model_sets_the_old_models_bindings_aside)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_model_changed_functional_test"};
    auto const old_model = entity_state_dir_name(ieee::Eui64{}.from_uint64(0x0123456789abcdefULL));
    std::filesystem::create_directories(dir.entity);
    {
        std::ofstream out{dir.entity / ENTITY_STATE_MODEL_FILE};
        out << old_model << "\n";
    }
    std::vector<SavedListenerBinding> bindings;
    for (uint16_t k = 0; k < 16; ++k) {
        bindings.push_back(SavedListenerBinding{.listener_unique_id = k, .talker_entity_id = TALKER_ID, .talker_unique_id = k});
    }
    EXPECT_TRUE(save_milan_listener_bindings(dir.bindings(), bindings));
    KitPair pair{"milan13", dir.listener_config("milan13")};
    auto const& listener = *pair.listener->host().components().milan_acmp_listener;
    EXPECT_EQ(listener.sink(pair.sink)->state(), atdecc::MilanSinkState::Unbound);
    auto const aside = dir.entity / (std::string{ENTITY_STATE_OTHER_MODEL_PREFIX} + old_model);
    auto const kept = load_saved_listener_bindings((aside / entity_state_file::LISTENER_BINDINGS).string());
    EXPECT_TRUE(kept.has_value() && kept->size() == 16U);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_state, a_named_bindings_file_is_used_and_the_state_directory_left_alone)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_named_functional_test"};
    auto const named = (dir.state / "named-bindings.txt").string();
    // Static addresses: a kit that asks MAAP for its own keeps the range it
    // defends in the state directory (the test after next).
    auto config = dir.listener_config("milan13", named);
    config.stream_address_mode = "static";
    KitPair pair{"milan13", std::move(config)};
    pair.bind();
    EXPECT_EQ(load_saved_listener_bindings(named)->size(), 1U);
    EXPECT_FALSE(std::filesystem::exists(dir.entity));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_state, an_ieee_1722_1_kit_saves_its_connections_in_its_own_state_directory)
{
    SKIP_WITHOUT_STATE_STORE();
    // With no file named, as under Milan: <state>/<entity ID>/listener-bindings, here the connection
    // the listener makes again after a restart (the Fast Connect mode of IEEE 1722.1-2013).
    StateDir const dir{"statusbar_state_dir_classic_functional_test"};
    KitPair pair{"classic", dir.listener_config("classic")};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.listener->host().components().acmp_listener.is_connected(pair.sink));
    auto const saved = load_listener_bindings(dir.bindings());
    EXPECT_TRUE(saved.has_value() && (saved->size() == 1));
    if (saved.has_value() && (saved->size() == 1)) {
        EXPECT_EQ(saved->front().listener_unique_id, pair.sink);
        EXPECT_EQ(saved->front().talker_entity_id, TALKER_ID);
        EXPECT_EQ(saved->front().talker_unique_id, pair.source);
    }
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_state, a_restarted_ieee_1722_1_kit_takes_its_saved_connections_up_as_fast_connect_goals)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_classic_restart_functional_test"};
    {
        KitPair pair{"classic", dir.listener_config("classic")};
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
    KitPair again{"classic", dir.listener_config("classic")};
    auto const& listener = again.listener->host().components().acmp_listener;
    auto const goals = listener.fast_connect_goals();
    EXPECT_EQ(goals.size(), size_t{1});
    if (goals.size() == 1) {
        EXPECT_EQ(goals[0].listener_unique_id, again.sink);
        EXPECT_EQ(goals[0].talker_entity_id, TALKER_ID);
        EXPECT_EQ(goals[0].talker_unique_id, again.source);
    }
    // And with no controller in the loop the listener connects to its talker again.
    again.run(4 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(listener.is_connected(again.sink));
    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
}

TEST(avb_entity_kit_state, with_an_empty_state_dir_an_ieee_1722_1_kit_saves_nothing)
{
    // An empty state.dir turns the derived files off: no connection is remembered, so no file is
    // written, here or anywhere.
    StateDir const dir{"statusbar_state_dir_classic_off_functional_test"};
    auto config = dir.listener_config("classic");
    config.state_dir.clear();
    KitPair pair{"classic", std::move(config)};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.listener->host().components().acmp_listener.is_connected(pair.sink));
    EXPECT_TRUE(pair.listener->host().components().acmp_listener.fast_connect_goals().empty());
    EXPECT_TRUE(std::filesystem::is_empty(dir.state));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_state, a_saved_connection_for_a_stream_input_the_model_lacks_is_left_out)
{
    SKIP_WITHOUT_STATE_STORE();
    // The file is the entity ID's, and every kind of node on one interface has the same entity ID:
    // one with fewer stream inputs than the last finds goals for inputs it does not have. Such a
    // goal is left out, and so does not hold up the goal after it.
    StateDir const dir{"statusbar_state_dir_classic_unknown_functional_test"};
    std::filesystem::create_directories(dir.entity);
    uint16_t const missing = 7;
    std::array<ListenerBinding, 2> const saved{{
        {.listener_unique_id = missing, .talker_entity_id = TALKER_ID, .talker_unique_id = 0},
        {.listener_unique_id = 0, .talker_entity_id = TALKER_ID, .talker_unique_id = 0},
    }};
    EXPECT_TRUE(static_cast<bool>(save_listener_bindings(dir.bindings(), saved)));

    KitPair pair{"classic", dir.listener_config("classic")};
    EXPECT_EQ(pair.sink, uint16_t{0});
    EXPECT_EQ(pair.source, uint16_t{0});
    EXPECT_TRUE(pair.listener->listener_specs().size() <= missing);
    auto const& listener = pair.listener->host().components().acmp_listener;
    auto const goals = listener.fast_connect_goals();
    EXPECT_EQ(goals.size(), size_t{1});
    if (goals.size() == 1) {
        EXPECT_EQ(goals[0].listener_unique_id, uint16_t{0});
    }
    pair.run(4 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(listener.is_connected(pair.sink));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_state, where_the_state_directory_is_not_there_a_milan_kit_makes_none_and_keeps_its_bindings)
{
    using atdecc::MilanSinkState;
    StateDir const dir{"statusbar_state_dir_absent_functional_test"};
    std::filesystem::remove_all(dir.state);
    KitPair pair{"milan13", dir.listener_config("milan13")};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(pair.listener->host().components().milan_acmp_listener->sink(pair.sink)->state(), MilanSinkState::SettledRsvOk);
    EXPECT_FALSE(std::filesystem::exists(dir.state));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

namespace {

/// The kit's own talker-advertises file inside @p dir.
auto talker_advertises_path(StateDir const& dir, AvbEntityAudioIOConfig const& config) -> std::string
{
    return (dir.state / entity_state_dir_name(config.entity_id) / entity_state_file::TALKER_ADVERTISES).string();
}

/// A classic kit on static addresses with @p dir as its state directory and the SRP gate as @p gated.
auto talker_config(StateDir const& dir, bool const gated) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "classic");
    config.state_dir = dir.state.string();
    config.gate_talker_on_listener = gated;
    return config;
}

/// One reactor cycle of @p kit ends at @p seconds.
void end_cycle_at(KitUnderTest& kit, int64_t const seconds)
{
    kit->end_cycle(seconds * 1'000'000'000LL);
}

}  // namespace

// IEEE 802.1Q 35.2.2.8 needs two LeaveAll periods between a stream's old value
// and another under its StreamID, and a restarted entity knows the old value
// only if it kept it. The kit writes what it hands to MSRP into its state
// directory, one line per stream output.
TEST(avb_entity_kit_talker_hold, a_kit_keeps_what_it_declares_for_its_next_start)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_talker_keep_functional_test"};
    auto const config = talker_config(dir, true);
    KitUnderTest kit{config};
    // Nothing is kept of streams MSRP has not been handed yet: before the
    // link is up and a grandmaster is there, their parameters are not final.
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    end_cycle_at(kit, 1);
    EXPECT_FALSE(std::filesystem::exists(talker_advertises_path(dir, config)));
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    kit->on_gptp_announce(TimePoint{std::chrono::seconds{3}}, true);
    EXPECT_FALSE(std::filesystem::exists(talker_advertises_path(dir, config)));  // nor before a cycle has looked
    end_cycle_at(kit, 4);
    auto const kept = load_talker_advertises(talker_advertises_path(dir, config));
    EXPECT_TRUE(kept.has_value());
    EXPECT_EQ(kept->size(), kit.talker_specs().size());
    for (size_t i = 0; (i < kept->size()) && (i < kit.talker_specs().size()); ++i) {
        EXPECT_TRUE((*kept)[i] == saved_talker_advertise(kit->make_talker_srp_info(kit.talker_specs()[i])));
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

// Started again with the parameters it kept, the kit holds nothing back.
// Started with another destination address than the last run declared for
// one stream, it holds that stream's Advertise back: MSRP says so, the gate
// is shut for it though the SRP gate is off, the stream beside it runs, and
// the file keeps the old line until the wait is over, so that a restart
// inside the wait would hold the stream back again.
TEST(avb_entity_kit_talker_hold, a_kit_restarted_with_another_address_holds_that_stream_back_and_no_other)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_talker_hold_functional_test"};
    auto const config = talker_config(dir, false);
    auto const raw = [](int64_t const seconds) { return realtime::MonotonicRawClock::time_point{std::chrono::seconds{seconds}}; };
    SavedTalkerAdvertises declared{};
    {
        KitUnderTest first{config};
        bring_up(first);
        end_cycle_at(first, 4);
        declared = *load_talker_advertises(talker_advertises_path(dir, config));
        EXPECT_TRUE(declared.size() >= 2);
        EXPECT_TRUE(first.stop(TimePoint{std::chrono::seconds{5}}));
    }
    {
        KitUnderTest same{config};
        bring_up(same);
        end_cycle_at(same, 4);
        for (auto const& spec : same.talker_specs()) {
            EXPECT_FALSE(same->host().components().msrp_handler.talker_held(same->make_talker_srp_info(spec).stream_id));
            EXPECT_TRUE(same->talker_should_transmit(spec.index, raw(4)));
        }
        EXPECT_TRUE(same.stop(TimePoint{std::chrono::seconds{5}}));
    }

    // What the last run is said to have declared for the first stream: another address.
    auto before = declared;
    before[0].dest_address ^= 0x40U;
    EXPECT_TRUE(save_talker_advertises(talker_advertises_path(dir, config), before).has_value());

    KitUnderTest changed{config};
    bring_up(changed);
    end_cycle_at(changed, 4);
    auto const& msrp = changed->host().components().msrp_handler;
    auto const& held = changed.talker_specs()[0];
    auto const& beside = changed.talker_specs()[1];
    EXPECT_TRUE(msrp.talker_held(changed->make_talker_srp_info(held).stream_id));
    EXPECT_FALSE(msrp.talker_held(changed->make_talker_srp_info(beside).stream_id));
    EXPECT_FALSE(changed->talker_should_transmit(held.index, raw(4)));
    EXPECT_TRUE(changed->talker_should_transmit(beside.index, raw(4)));
    auto const kept = load_talker_advertises(talker_advertises_path(dir, config));
    EXPECT_TRUE(kept.has_value() && (kept->size() == before.size()) && ((*kept)[0] == before[0]));
    EXPECT_TRUE(changed.stop(TimePoint{std::chrono::seconds{5}}));
}

// A file that cannot be read holds nothing back, and is written afresh.
TEST(avb_entity_kit_talker_hold, a_corrupt_file_holds_nothing_back_and_is_replaced)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_talker_corrupt_functional_test"};
    auto const config = talker_config(dir, false);
    std::filesystem::create_directories(std::filesystem::path{talker_advertises_path(dir, config)}.parent_path());
    std::ofstream{talker_advertises_path(dir, config)} << "not the file\n";

    KitUnderTest kit{config};
    bring_up(kit);
    end_cycle_at(kit, 4);
    for (auto const& spec : kit.talker_specs()) {
        EXPECT_FALSE(kit->host().components().msrp_handler.talker_held(kit->make_talker_srp_info(spec).stream_id));
    }
    auto const kept = load_talker_advertises(talker_advertises_path(dir, config));
    EXPECT_TRUE(kept.has_value() && (kept->size() == kit.talker_specs().size()));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

// IEEE 802.1Q-2022 35.2.2.8 across a switch between two configurations of one entity ID, each with
// its own state directory and the one talker-advertises file: a stream whose TSpec the second has
// otherwise is held back two LeaveAll periods from its start, and then declared; the other is not.
TEST(avb_entity_kit_talker_hold, configurations_naming_one_file_hold_back_a_stream_whose_tspec_differs)
{
    StateDir const first_dir{"statusbar_state_dir_talker_first_configuration_functional_test"};
    StateDir const second_dir{"statusbar_state_dir_talker_second_configuration_functional_test"};
    auto const shared = (first_dir.state / "device-talker-advertises").string();
    auto first = talker_config(first_dir, false);
    first.talker_advertises_file = shared;
    auto second = talker_config(second_dir, false);
    second.talker_advertises_file = shared;
    second.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x78};
    {
        KitUnderTest kit{first};
        bring_up(kit);
        end_cycle_at(kit, 4);
        auto const kept = load_talker_advertises(shared);
        EXPECT_TRUE(kept.has_value() && kept->size() == kit.talker_specs().size());
        EXPECT_FALSE(std::filesystem::exists(talker_advertises_path(first_dir, first)));
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
    }

    auto const audio = [](StreamSpec const& spec) { return spec.format.kind != StreamKind::crf; };
    auto const fewer_channels = [&audio](StreamSpecs& specs) {
        auto const spec = std::ranges::find_if(specs, audio);
        if (spec != specs.end()) {
            spec->format.channels = static_cast<uint16_t>(spec->format.channels - 1U);
        }
    };
    KitUnderTest kit{second, std::nullopt, fewer_channels};
    auto const changed = *std::ranges::find_if(kit.talker_specs(), audio);
    auto const beside =
        *std::ranges::find_if(kit.talker_specs(), [&changed](StreamSpec const& s) { return s.index != changed.index; });
    bring_up(kit);
    auto& msrp = kit->host().components().msrp_handler;
    auto const changed_id = kit->make_talker_srp_info(changed).stream_id;
    auto const raw = [](int64_t const seconds) { return realtime::MonotonicRawClock::time_point{std::chrono::seconds{seconds}}; };
    // Started at 1 s: the two LeaveAll periods run to 30 s at least, and the value goes out with the next PDU.
    for (int64_t seconds = 4; seconds <= 30; ++seconds) {
        msrp.tick(TimePoint{std::chrono::seconds{seconds}});
        end_cycle_at(kit, seconds);
        EXPECT_TRUE(msrp.talker_held(changed_id));
        EXPECT_FALSE(kit->talker_should_transmit(changed.index, raw(seconds)));
    }
    EXPECT_FALSE(msrp.talker_held(kit->make_talker_srp_info(beside).stream_id));
    EXPECT_TRUE(kit->talker_should_transmit(beside.index, raw(30)));
    for (int64_t seconds = 31; seconds <= 47; ++seconds) {
        msrp.tick(TimePoint{std::chrono::seconds{seconds}});
        end_cycle_at(kit, seconds);
    }
    EXPECT_FALSE(msrp.talker_held(changed_id));
    EXPECT_TRUE(kit->talker_should_transmit(changed.index, raw(47)));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{48}}));
}

// With no state directory nothing is kept and nothing is held back.
TEST(avb_entity_kit_talker_hold, with_no_state_directory_nothing_is_kept)
{
    KitUnderTest kit{make_config(2, "classic")};
    bring_up(kit);
    end_cycle_at(kit, 4);
    for (auto const& spec : kit.talker_specs()) {
        EXPECT_FALSE(kit->host().components().msrp_handler.talker_held(kit->make_talker_srp_info(spec).stream_id));
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

TEST(avb_entity_kit_state, a_maap_kit_has_its_state_directory_for_the_range_it_defends)
{
    SKIP_WITHOUT_STATE_STORE();
    // No block is acquired here; the place its range would be saved is the entity's.
    StateDir const dir{"statusbar_state_dir_maap_functional_test"};
    auto config = dir.listener_config("classic");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(std::filesystem::is_directory(dir.entity));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_state, a_milan_kit_given_no_address_mode_asks_maap_and_so_has_its_state_directory)
{
    SKIP_WITHOUT_STATE_STORE();
    // Milan v1.3 4.3.3.1: nothing said of the addresses, a Milan talker takes them from MAAP.
    StateDir const dir{"statusbar_state_dir_milan_maap_functional_test"};
    auto config = dir.listener_config("milan13");
    config.stream_address_mode.clear();  // the fixture's is "static": here, what nobody names
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(port.handler != nullptr);  // it set MAAP up
    EXPECT_TRUE(std::filesystem::is_directory(dir.entity));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

//
// The format of a stream input - Milan v1.3 5.3.8.1, 5.4.2.7 and 6.5
//

namespace {

// examples/dual.json: STREAM_INPUT 1 and STREAM_OUTPUT 1 are the AAF pair,
// 96 kHz, 32 bit, eight channels of twelve samples. The input lists that
// format "up to" eight channels.
constexpr uint16_t AAF_STREAM = 1;
constexpr uint64_t AAF_96K_8CH = 0x020702200200C000ULL;

constexpr auto aaf_96k_of(uint64_t const channels) noexcept -> uint64_t
{
    return (AAF_96K_8CH & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
}

/// SET_STREAM_FORMAT of @p stream to @p format, from CONTROLLER_ID: the status.
auto set_stream_format(StreamOf const stream, uint64_t const format) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, atdecc::aem::AemStreamFormatPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, atdecc::aem::AemStreamFormatPayload::LENGTH> body{};
    span_store(
        std::span<uint8_t>{body},
        atdecc::aem::AemStreamFormatPayload{.descriptor_type = stream.type, .descriptor_index = stream.index});
    span_store(
        std::span<uint8_t>{body}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)), ieee::octlet_t{format});
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return stream.kit->host().components().aem_handler.handle_command(header, body, out).status;
}

/// The format GET_STREAM_FORMAT reports for @p stream.
auto reported_stream_format(StreamOf const stream) -> uint64_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_FORMAT, atdecc::aem::AemGetStreamFormatCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetStreamFormatCommandPayload const asked{.descriptor_type = stream.type, .descriptor_index = stream.index};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = stream.kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    ieee::octlet_t format{0};
    span_load(format, std::span<uint8_t const>{out}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format), 8));
    return format.get();
}

/// The format GET_STREAM_INFO reports for @p stream, which it marks valid.
auto stream_info_format(StreamOf const stream) -> uint64_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, atdecc::aem::AemGetStreamInfoCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetStreamInfoCommandPayload const asked{.descriptor_type = stream.type, .descriptor_index = stream.index};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = stream.kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemStreamInfoPayload info{};
    span_load(info, std::span<uint8_t const>{out}.first(atdecc::aem::AemStreamInfoPayload::LENGTH));
    EXPECT_TRUE((info.flags.get() & atdecc::aem::stream_info_flags::STREAM_FORMAT_VALID) != 0);
    ieee::octlet_t format{0};
    span_load(format, make_const_span(info.stream_format));
    return format.get();
}

/// The AAF input of the listener kit of a pair, with the pair's bind aimed at the AAF output.
auto aaf_input_of(KitPair& pair) -> StreamOf
{
    pair.sink = AAF_STREAM;
    pair.source = AAF_STREAM;
    return StreamOf{.kit = pair.listener, .index = AAF_STREAM};
}

/// Take every audio mapping off the stream port input of @p input: Milan v1.3 5.4.2.7 refuses a
/// format that leaves out a channel a mapping names, and a port starts with all of them mapped.
void unmap(StreamOf const input)
{
    auto const held = input.kit->audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, input.index);
    std::vector<nanoavb::DynamicAudioMapping> const all{held.begin(), held.end()};
    auto& aem = input.kit->host().components().aem_handler;
    EXPECT_EQ(
        aem.apply_local_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, input.index, {}, all),
        atdecc::AEM_STATUS_SUCCESS);
}

/// aaf_input_of() with no audio mapping on its port, so that it takes a format of any channel count.
auto unmapped_aaf_input_of(KitPair& pair) -> StreamOf
{
    auto const input = aaf_input_of(pair);
    unmap(input);
    return input;
}

}  // namespace

TEST(avb_entity_kit_format, a_stream_input_takes_each_base_channel_count_and_its_listener_follows)
{
    // Milan v1.3 6.5: an input that lists one Base format at a rate takes all
    // of them. The model says so with one "up to" entry (6.6).
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        KitPair pair{profile};
        auto const input = unmapped_aaf_input_of(pair);
        EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);
        for (uint64_t const channels : {1U, 2U, 4U, 6U, 8U}) {
            EXPECT_EQ(set_stream_format(input, aaf_96k_of(channels)), atdecc::AEM_STATUS_SUCCESS);
            EXPECT_EQ(reported_stream_format(input), aaf_96k_of(channels));
            EXPECT_EQ(stream_info_format(input), aaf_96k_of(channels));  // GET_STREAM_INFO says the same
            EXPECT_EQ(pair.listener->listener()->stream_format(AAF_STREAM), aaf_96k_of(channels));
        }
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
}

TEST(avb_entity_kit_format, a_format_the_input_does_not_list_is_refused_and_nothing_changes)
{
    KitPair pair{"milan13"};
    auto const input = unmapped_aaf_input_of(pair);
    uint64_t const at_48k = (aaf_96k_of(2) & ~0x000F000000000000ULL) | 0x0005000000000000ULL;
    for (uint64_t const refused : {aaf_96k_of(9), at_48k, aaf_96k_of(8) | avtp::AAF_STREAM_FORMAT_UT_BIT}) {
        EXPECT_EQ(set_stream_format(input, refused), atdecc::AEM_STATUS_NOT_SUPPORTED);
    }
    EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);
    EXPECT_EQ(pair.listener->listener()->stream_format(AAF_STREAM), AAF_96K_8CH);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_format, a_bound_milan_input_answers_stream_is_running)
{
    // Milan v1.3 5.4.2.7: "The PAAD-AE shall not accept a SET_STREAM_FORMAT
    // command on a Stream Input if the Stream Input is bound ... In these
    // cases, the STREAM_IS_RUNNING error code shall be returned."
    KitPair pair{"milan13"};
    auto const input = unmapped_aaf_input_of(pair);
    pair.bind();
    EXPECT_TRUE(pair.listener->host().components().milan_acmp_listener->sink(AAF_STREAM)->is_bound());
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);
    EXPECT_EQ(pair.listener->listener()->stream_format(AAF_STREAM), AAF_96K_8CH);

    // Unbound, it takes the format.
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_FALSE(pair.listener->host().components().milan_acmp_listener->sink(AAF_STREAM)->is_bound());
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(reported_stream_format(input), aaf_96k_of(2));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

// Milan v1.3 5.4.2.7 and IEEE 1722.1-2021 7.4.9.2 make no exception of the format in force: a stream that
// runs is set no format at all. 5.4.2.7 has the mappings checked "in addition", before accepting: an input
// that runs, its port fully mapped, answers STREAM_IS_RUNNING and not BAD_ARGUMENTS.
TEST(avb_entity_kit_format, a_running_input_refuses_the_format_in_force_too_and_before_its_mappings_are_looked_at)
{
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        KitPair pair{profile};
        auto const input = aaf_input_of(pair);  // every channel of it mapped
        EXPECT_EQ(set_stream_format(input, AAF_96K_8CH), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        EXPECT_EQ(set_stream_format(input, AAF_96K_8CH), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
        EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
        EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
}

// Milan v1.3 5.4.2.7: "... or on a Stream Output if the Stream Output is streaming."
TEST(avb_entity_kit_format, a_streaming_output_refuses_the_format_in_force_too)
{
    KitPair pair{"milan13"};
    StreamOf const output{.kit = pair.talker, .index = pair.source, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    auto const in_force = reported_stream_format(output);
    EXPECT_EQ(set_stream_format(output, in_force), atdecc::AEM_STATUS_SUCCESS);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.talker_transmits());
    EXPECT_EQ(set_stream_format(output, in_force), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_format, a_connected_ieee_1722_1_input_answers_stream_is_running)
{
    // IEEE 1722.1-2021 7.4.9.2: "If the stream is currently streaming then
    // the ATDECC Entity responds with a STREAM_IS_RUNNING status."
    KitPair pair{"classic"};
    auto const input = unmapped_aaf_input_of(pair);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(pair.listener->host().components().acmp_listener.is_connected(AAF_STREAM));
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    pair.run(ROUNDS_PER_SECOND);
    EXPECT_FALSE(pair.listener->host().components().acmp_listener.is_connected(AAF_STREAM));
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_format, a_stream_output_that_is_not_streaming_has_the_one_format_and_naming_it_is_no_change)
{
    // Under IEEE 1722.1 the command reaches the kit, which has nothing to change.
    KitPair pair{"classic"};
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    EXPECT_EQ(set_stream_format(output, AAF_96K_8CH), atdecc::AEM_STATUS_SUCCESS);
    // The output lists no other format: its mappings hold in that one (5.3.3.4).
    EXPECT_EQ(set_stream_format(output, aaf_96k_of(2)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(reported_stream_format(output), AAF_96K_8CH);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_format, the_format_of_an_input_is_saved_and_restored_at_the_next_start)
{
    SKIP_WITHOUT_STATE_STORE();
    // Milan v1.3 5.3.8.1: "The current format shall be saved in a
    // non-volatile memory and restored after a power cycle."
    StateDir const dir{"statusbar_state_dir_format_functional_test"};
    auto const file = (dir.entity / entity_state_file::STREAM_FORMATS).string();
    {
        KitPair pair{"milan13", dir.listener_config("milan13")};
        auto const input = unmapped_aaf_input_of(pair);
        EXPECT_FALSE(std::filesystem::exists(file));  // no format set, none saved
        EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_SUCCESS);
        auto const saved = load_stream_formats(file);
        EXPECT_TRUE(saved.has_value());
        EXPECT_EQ(saved->size(), pair.listener->listener_specs().size());  // one line per input
        EXPECT_TRUE(
            saved->at(AAF_STREAM) ==
            (SavedStreamFormat{
                .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT, .descriptor_index = AAF_STREAM, .format = aaf_96k_of(2)}));
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
    // Another process, the same entity: its input is on two channels from the start.
    KitPair again{"milan13", dir.listener_config("milan13")};
    auto const input = aaf_input_of(again);
    EXPECT_EQ(reported_stream_format(input), aaf_96k_of(2));
    EXPECT_EQ(stream_info_format(input), aaf_96k_of(2));
    EXPECT_EQ(again.listener->listener()->stream_format(AAF_STREAM), aaf_96k_of(2));
    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
}

TEST(avb_entity_kit_format, a_classic_input_restores_its_saved_format_at_the_next_start)
{
    // IEEE 1722.1 ACMP with a state directory: the fast-connect goals are restored from the
    // entity's state, and the input's format from the stream-formats file all the same.
    StateDir const dir{"statusbar_state_dir_classic_format_functional_test"};
    auto const file = (dir.entity / entity_state_file::STREAM_FORMATS).string();
    {
        KitPair pair{"classic", dir.listener_config("classic")};
        EXPECT_EQ(set_stream_format(unmapped_aaf_input_of(pair), aaf_96k_of(2)), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(load_stream_formats(file).has_value());
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
    KitPair again{"classic", dir.listener_config("classic")};
    auto const input = aaf_input_of(again);
    EXPECT_EQ(reported_stream_format(input), aaf_96k_of(2));
    EXPECT_EQ(again.listener->listener()->stream_format(AAF_STREAM), aaf_96k_of(2));
    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
}

namespace {

/// The lines a log channel holds, as a tool's collector hands them to its sink.
struct LinesSink final : logging::LogSink
{
    std::vector<std::string> lines;
    void write(logging::LogLevel /*level*/, std::string_view const line) override { lines.emplace_back(line); }
};

/// What @p kit has said on its control log since it was last asked.
[[nodiscard]] auto ctl_lines_of(KitUnderTest& kit) -> std::vector<std::string>
{
    logging::LogCollector collector{};
    LinesSink sink{};
    EXPECT_TRUE(collector.add(kit->host().ctl_log_channel()));
    while (collector.poll(sink) != 0) {
    }
    return std::move(sink.lines);
}

[[nodiscard]] auto any_line_has(std::vector<std::string> const& lines, std::string_view const text) -> bool
{
    return std::ranges::any_of(lines, [text](std::string const& line) { return line.find(text) != std::string::npos; });
}

}  // namespace

TEST(avb_entity_kit_format, a_saved_format_that_is_the_one_in_force_is_left_alone_and_nothing_is_said_of_it)
{
    SKIP_WITHOUT_STATE_STORE();
    // The format file holds a line for every input once one format was set, most of them the
    // format the input has. An entity that opens its inputs from fields alone, as the audio
    // entity does, has no format word to know that format by: it is still not told at each
    // start that the saved format "is not one it has now".
    StateDir const dir{"statusbar_state_dir_format_in_force_functional_test"};
    std::filesystem::create_directories(dir.entity);
    std::vector<SavedStreamFormat> saved{};
    auto const from_fields_alone = [&saved](StreamSpecs& specs) {
        for (auto& spec : specs) {
            saved.push_back(SavedStreamFormat{
                .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT,
                .descriptor_index = spec.index,
                .format = spec.format_word});
            spec.format_word = 0;
            spec.format.aaf_samples_per_frame = 0;
        }
    };
    KitUnderTest listener{dir.listener_config("milan13"), std::nullopt, {}, from_fields_alone};
    EXPECT_FALSE(saved.empty());
    EXPECT_TRUE(save_stream_formats((dir.entity / entity_state_file::STREAM_FORMATS).string(), saved).has_value());

    bring_up(listener);
    auto const lines = ctl_lines_of(listener);
    EXPECT_FALSE(any_line_has(lines, "is not one it has now"));
    if (logging::compiled_in) {
        EXPECT_TRUE(any_line_has(lines, "state: saved in"));  // the lines of the start are the ones read
    }
    for (auto const& one : saved) {
        StreamOf const input{.kit = listener, .index = one.descriptor_index, .type = atdecc::aem::DESCRIPTOR_STREAM_INPUT};
        EXPECT_EQ(reported_stream_format(input), one.format);
    }
    EXPECT_TRUE(listener.stop(TimePoint{std::chrono::seconds{10}}));
}

TEST(avb_entity_kit_format, a_saved_format_the_model_does_not_describe_is_left_and_the_input_keeps_its_own)
{
    SKIP_WITHOUT_STATE_STORE();
    // The model changed since the format was saved: 48 kHz is not this input's.
    StateDir const dir{"statusbar_state_dir_stale_format_functional_test"};
    std::filesystem::create_directories(dir.entity);
    auto const file = (dir.entity / entity_state_file::STREAM_FORMATS).string();
    uint64_t const at_48k = (aaf_96k_of(2) & ~0x000F000000000000ULL) | 0x0005000000000000ULL;
    std::array const stale{
        SavedStreamFormat{
            .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT, .descriptor_index = AAF_STREAM, .format = at_48k},
        SavedStreamFormat{
            .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = AAF_STREAM, .format = aaf_96k_of(2)}};
    EXPECT_TRUE(save_stream_formats(file, stale).has_value());

    KitPair pair{"milan13", dir.listener_config("milan13")};
    auto const input = aaf_input_of(pair);
    EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);
    EXPECT_EQ(pair.listener->listener()->stream_format(AAF_STREAM), AAF_96K_8CH);
    StreamOf const output{.kit = pair.listener, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    EXPECT_EQ(reported_stream_format(output), AAF_96K_8CH);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_format, an_ieee_1722_1_kit_writes_a_format_file_when_a_format_is_first_set)
{
    SKIP_WITHOUT_STATE_STORE();
    // Static addresses: the state directory is there from the start, for the
    // listener's connections, and it holds no format file until a controller
    // sets something.
    StateDir const dir{"statusbar_state_dir_classic_format_functional_test"};
    KitPair pair{"classic", dir.listener_config("classic")};
    auto const input = aaf_input_of(pair);
    EXPECT_FALSE(std::filesystem::exists(dir.entity / entity_state_file::AUDIO_MAPPINGS));
    EXPECT_FALSE(std::filesystem::exists(dir.entity / entity_state_file::STREAM_FORMATS));
    // The first thing set writes one: here the mappings a format of four channels has no place for.
    unmap(input);
    EXPECT_TRUE(std::filesystem::exists(dir.entity / entity_state_file::AUDIO_MAPPINGS));
    EXPECT_FALSE(std::filesystem::exists(dir.entity / entity_state_file::STREAM_FORMATS));
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(4)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(dir.entity / entity_state_file::STREAM_FORMATS));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_format, with_no_state_directory_the_format_is_set_and_nothing_is_saved)
{
    StateDir const dir{"statusbar_state_dir_absent_format_functional_test"};
    std::filesystem::remove_all(dir.state);
    KitPair pair{"classic", dir.listener_config("classic")};
    auto const input = unmapped_aaf_input_of(pair);
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(4)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(reported_stream_format(input), aaf_96k_of(4));
    EXPECT_FALSE(std::filesystem::exists(dir.state));
    // A stop and a start of the same kit keep it: the descriptor and the listener hold it.
    EXPECT_TRUE(pair.listener.stop(pair.now));
    bring_up(pair.listener);
    EXPECT_EQ(reported_stream_format(input), aaf_96k_of(4));
    EXPECT_EQ(pair.listener->listener()->stream_format(AAF_STREAM), aaf_96k_of(4));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

//
// The kit's Milan inputs on the NIC: VLANs and multicast groups - Milan v1.3 Section 4.4.1
//

namespace {

/// A talker the pair has no kit for: the test answers the sink's probe for it.
constexpr Eui64 ANSWERED_TALKER_ID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0C};

/// Bind @p pair's input to stream 0 of @p talker and answer the sink's probe with @p stream_id
/// to @p group on VLAN @p vid: the input settles on those.
void bind_answered(
    KitPair& pair, uint64_t const stream_id, Eui48 const& group, uint16_t const vid, Eui64 const& talker = ANSWERED_TALKER_ID)
{
    pair.controller_sends(controller_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, talker, 0, LISTENER_ID, pair.sink));
    auto answer = pair.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    EXPECT_TRUE(answer.has_value() && answer->talker_entity_id == talker);
    if (answer.has_value()) {
        answer->set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
        answer->stream_id = Eui64{}.from_uint64(stream_id);
        answer->stream_dest_mac = group;
        answer->stream_vlan_id = vid;
        receive_acmp(pair.listener, *answer, pair.now);
    }
}

/// Start @p pair's stopped listener kit again at the pair's time and bring it to Ready, its sends hooked again.
void restart_listener(KitPair& pair)
{
    EXPECT_TRUE(pair.listener.start(pair.now));
    pair.listener->on_link_up(pair.now);
    pair.listener->on_gptp_announce(pair.now, true);
    EXPECT_TRUE(pair.listener->host().is_ready());
    pair.hook(pair.listener, pair.acmp_to_talker, pair.msrp_to_talker);
}

/// @p pair's listener kit stopped and started again on a test port, every join and leave in @p log; that port.
auto listener_on_test_port(KitPair& pair, std::vector<net::TestPortContext::MembershipChange>* const log = nullptr)
    -> net::TestPortContext&
{
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.listener->stream_port().open_test({.hardware_address = Eui48{0x02, 0, 0, 0, 0, 0x0A}}).has_value());
    auto& port = *pair.listener->stream_port().test_port();
    port.record_memberships(log);
    restart_listener(pair);
    return port;
}

/// A bridge port declaring @p declare to @p kit over MSRP from @p now, until it is registered; @p now moves on.
template <typename Declare>
void bridge_declares(KitUnderTest& kit, TimePoint& now, Declare&& declare)
{
    std::vector<std::vector<uint8_t>> out;
    srp::msrp::MsrpParticipant bridge{srp::msrp::MsrpConfig{}, 0xb1d9e};
    bridge.set_send_pdu([&out](std::span<uint8_t const> const pdu) {
        out.emplace_back(pdu.begin(), pdu.end());
        return true;
    });
    bridge.start(now);
    std::forward<Declare>(declare)(bridge, now);
    for (int i = 0; i < 4; ++i) {
        now += std::chrono::milliseconds{250};
        bridge.tick(now);
        for (auto const& pdu : std::exchange(out, {})) {
            kit->host().components().msrp_handler.receive_packet(pdu, now);
        }
    }
}

#if defined(__linux__)
/// The NIC's VLAN links as the kit asks for them: "add <link>" and "del <link>", in order.
class VlanRecorder final : public net::vlan::VlanControl
{
  public:
    std::vector<std::string> requests;

    auto add_vlan(int /*parent_ifindex*/, std::string_view const name, uint16_t /*vid*/)
        -> StatusValue<net::vlan::LinkOwnership> override
    {
        requests.push_back("add " + std::string{name});
        return net::vlan::LinkOwnership::created;
    }
    auto remove_link(std::string_view const name) -> Status override
    {
        requests.push_back("del " + std::string{name});
        return success();
    }
    auto bring_up(std::string_view /*name*/) -> Status override { return success(); }
    [[nodiscard]] auto last_message() const noexcept -> std::string const& override { return message_; }

  private:
    std::string message_{};
};

/// @p pair's listener kit stopped and started again with its VLAN filter on @p vlans.
void listener_on_vlans(KitPair& pair, VlanRecorder& vlans)
{
    EXPECT_TRUE(pair.listener.stop(pair.now));
    pair.listener->bind_listener_vlan(vlans, 9);
    restart_listener(pair);
}
#endif

}  // namespace

TEST(avb_entity_kit_input_vlan, an_input_settled_on_another_vid_joins_it_with_mvrp_and_leaves_it_at_its_unbind)
{
    KitPair pair{"milan13"};
    auto const& mvrp = pair.listener->host().components().mvrp_handler;
    bind_answered(pair, 0x0200000000000777ULL, Eui48{0x91, 0xE0, 0xF0, 0x00, 0x07, 0x77}, 5);
    EXPECT_TRUE(pair.listener->host().components().milan_acmp_listener->sink(pair.sink)->is_settled());
    EXPECT_TRUE(mvrp.get_vlan_state(5) != nanoavb::VlanState::Unregistered);
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, ANSWERED_TALKER_ID, 0, LISTENER_ID, pair.sink));
    EXPECT_TRUE(mvrp.get_vlan_state(5) == nanoavb::VlanState::Unregistered);
    EXPECT_TRUE(mvrp.get_vlan_state(2) != nanoavb::VlanState::Unregistered);  // the Class A VID stays
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_input_vlan, a_rebound_input_leaves_its_group_before_it_joins_the_next)
{
    KitPair pair{"milan13"};
    auto const& port = listener_on_test_port(pair);
    Eui48 const first{0x91, 0xE0, 0xF0, 0x00, 0x07, 0x01};
    Eui48 const second{0x91, 0xE0, 0xF0, 0x00, 0x07, 0x02};
    auto const joins = [&port](Eui48 const& group) { return std::ranges::count(port.joined_multicast_groups(), group); };
    bind_answered(pair, 0x0200000000000777ULL, first, 2);
    EXPECT_EQ(joins(first), 1);
    bind_answered(pair, 0x0200000000000042ULL, second, 2, Eui64{}.from_uint64(0x0200000000000042ULL));
    EXPECT_EQ(joins(first), 0);
    EXPECT_EQ(joins(second), 1);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_input_vlan, a_stop_leaves_the_connected_group_and_closes_the_port)
{
    std::vector<net::TestPortContext::MembershipChange> log;  // outlives the port
    KitPair pair{"milan13"};
    (void)listener_on_test_port(pair, &log);
    Eui48 const group{0x91, 0xE0, 0xF0, 0x00, 0x07, 0x03};
    auto const held = [&log](Eui48 const& g) {
        return std::ranges::count(log, net::TestPortContext::MembershipChange{.group = g, .joined = true}) -
            std::ranges::count(log, net::TestPortContext::MembershipChange{.group = g, .joined = false});
    };
    bind_answered(pair, 0x0200000000000777ULL, group, 2);
    EXPECT_EQ(held(group), 1);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_FALSE(pair.listener->stream_port().valid());
    EXPECT_EQ(held(group), 0);
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_input_vlan, a_restarted_input_joins_its_group_again_once_its_saved_binding_settles)
{
    // stop() leaves the group with the connection, not the binding: after a restart the input is
    // unconnected until the binding settles again, then reserves and joins anew (Milan v1.3 Section 5.3.8.3).
    KitPair pair{"milan13"};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    auto const group = pair.listener->host().components().milan_acmp_listener->sink(pair.sink)->context().srp.stream_dest_mac;

    auto const& port = listener_on_test_port(pair);
    auto const joins = [&port, &group] { return std::ranges::count(port.joined_multicast_groups(), group); };
    auto const static_joins = joins();  // the model's pre-joined group of the input may be the same
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    EXPECT_TRUE(sink.is_bound());
    EXPECT_FALSE(sink.is_settled());
    talker_advertises(pair, 1);
    pair.run(3 * ROUNDS_PER_SECOND);  // TMR_DELAY, the probe, the reservation
    EXPECT_EQ(sink.state(), atdecc::MilanSinkState::SettledRsvOk);
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_EQ(joins(), static_joins + 1);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

#if defined(__linux__)
TEST(avb_entity_kit_input_vlan, an_input_settled_on_another_vlan_holds_its_vid_on_the_filter)
{
    // VID 3 beside the Class A VID 2. When an adopted Domain moves Class A onto 3, the link both
    // use stays and 2's goes; the input's unbind leaves 3 to the Class A VID.
    VlanRecorder vlans;  // first: it outlives the kit, which deletes its links through it
    KitPair pair{"milan13"};
    listener_on_vlans(pair, vlans);
    auto const link = [](uint16_t const vid) { return net::vlan::vlan_link_name("no-such-interface-0", vid); };
    bind_answered(pair, 0x0200000000000777ULL, Eui48{0x91, 0xE0, 0xF0, 0x00, 0xFE, 0x10}, 3);
    EXPECT_TRUE(vlans.requests == (std::vector<std::string>{"add " + link(2), "add " + link(3)}));

    bridge_declares(pair.listener, pair.now, [](srp::msrp::MsrpParticipant& bridge, TimePoint const now) {
        srp::msrp::DomainFirstValue class_a{};
        class_a.sr_class_vid = 3;
        (void)bridge.declare_domain(class_a, now);
    });
    EXPECT_EQ(pair.listener->host().components().msrp_handler.domain().sr_class_vid, 3);
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, ANSWERED_TALKER_ID, 0, LISTENER_ID, pair.sink));
    EXPECT_TRUE(vlans.requests == (std::vector<std::string>{"add " + link(2), "add " + link(3), "del " + link(2)}));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_input_vlan, an_input_probed_without_a_vlan_joins_its_talker_advertises)
{
    // A probe answer naming VLAN 0 matches the Talker Advertise on any VLAN; the input joins the
    // VLAN that Advertise is on (3) once it is registered, and leaves it at its unbind.
    VlanRecorder vlans;
    KitPair pair{"milan13"};
    listener_on_vlans(pair, vlans);
    auto const link = [](uint16_t const vid) { return net::vlan::vlan_link_name("no-such-interface-0", vid); };
    Eui48 const group{0x91, 0xE0, 0xF0, 0x00, 0xFE, 0x11};
    uint64_t const stream = 0x0200000000000888ULL;
    bind_answered(pair, stream, group, 0);
    EXPECT_TRUE(pair.listener->host().components().milan_acmp_listener->sink(pair.sink)->is_settled());
    EXPECT_TRUE(vlans.requests == (std::vector<std::string>{"add " + link(2)}));  // no VID yet

    bridge_declares(pair.listener, pair.now, [&](srp::msrp::MsrpParticipant& bridge, TimePoint const now) {
        srp::msrp::TalkerAdvertiseFirstValue fv{};
        (void)tsn::load_unchecked(Eui64{}.from_uint64(stream).span(), &fv.stream_id);
        fv.destination_address = group;
        fv.vlan_identifier = 3;
        fv.max_frame_size = 416;
        fv.max_interval_frames = 1;
        (void)bridge.declare_talker_advertise(fv, now);
    });
    EXPECT_TRUE(vlans.requests == (std::vector<std::string>{"add " + link(2), "add " + link(3)}));
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, ANSWERED_TALKER_ID, 0, LISTENER_ID, pair.sink));
    EXPECT_TRUE(vlans.requests == (std::vector<std::string>{"add " + link(2), "add " + link(3), "del " + link(3)}));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_input_vlan, an_input_probed_without_a_vlan_follows_its_talker_to_another_vlan)
{
    // Settled on a probe answer naming VLAN 0, the input follows the Talker Advertise when it is
    // declared again on another VLAN (4 after 3): the new VID joined, then the old one left.
    VlanRecorder vlans;
    KitPair pair{"milan13"};
    listener_on_vlans(pair, vlans);
    auto const link = [](uint16_t const vid) { return net::vlan::vlan_link_name("no-such-interface-0", vid); };
    Eui48 const group{0x91, 0xE0, 0xF0, 0x00, 0xFE, 0x12};
    uint64_t const stream = 0x0200000000000889ULL;
    bind_answered(pair, stream, group, 0);
    auto const advertise_on = [&](uint16_t const vid) {
        bridge_declares(pair.listener, pair.now, [&](srp::msrp::MsrpParticipant& bridge, TimePoint const now) {
            srp::msrp::TalkerAdvertiseFirstValue fv{};
            (void)tsn::load_unchecked(Eui64{}.from_uint64(stream).span(), &fv.stream_id);
            fv.destination_address = group;
            fv.vlan_identifier = vid;
            fv.max_frame_size = 416;
            fv.max_interval_frames = 1;
            (void)bridge.declare_talker_advertise(fv, now);
        });
    };
    advertise_on(3);
    EXPECT_TRUE(vlans.requests == (std::vector<std::string>{"add " + link(2), "add " + link(3)}));
    advertise_on(4);
    EXPECT_TRUE(
        vlans.requests == (std::vector<std::string>{"add " + link(2), "add " + link(3), "add " + link(4), "del " + link(3)}));
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, ANSWERED_TALKER_ID, 0, LISTENER_ID, pair.sink));
    EXPECT_TRUE(vlans.requests.back() == "del " + link(4));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}
#endif

//
// A Milan input's counters - Milan v1.3 Section 5.3.8.10, Table 5.16
//

namespace {

// examples/dual.json: STREAM_INPUT 2 and STREAM_OUTPUT 2 are the CRF pair, 48 kHz, 96 events a timestamp.
constexpr uint16_t CRF_STREAM = 2;

/// GET_COUNTERS of STREAM_INPUT @p index of @p kit.
auto input_counters(KitUnderTest& kit, uint16_t const index) -> atdecc::aem::AemCountersPayload
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_COUNTERS, atdecc::AemDu::AEM_DATA_LENGTH + 4);
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, 4> const body{0x00, 0x05, 0x00, static_cast<uint8_t>(index)};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(kit->host().components().aem_handler.handle_command(header, body, out).status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemCountersPayload counters{};
    span_load(counters, std::span<uint8_t const>{out}.first(sizeof(atdecc::aem::AemCountersPayload)));
    return counters;
}

// Table 5.16's positions in the counters block.
constexpr size_t MEDIA_LOCKED = 0;
constexpr size_t MEDIA_UNLOCKED = 1;
constexpr size_t STREAM_INTERRUPTED = 2;
constexpr size_t SEQ_NUM_MISMATCH = 3;
constexpr size_t TIMESTAMP_UNCERTAIN = 5;
constexpr size_t UNSUPPORTED_FORMAT = 8;
constexpr size_t FRAMES_RX = 11;

/// A KitPair with the listener's CRF input bound to the talker's CRF output, settled and reserved.
struct CrfPair
{
    KitPair pair{"milan13"};
    ListenerStreams* inputs{nullptr};
    avtp::CrfStreamOutputContext tx;
    std::array<uint8_t, avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE> frame{};
    uint64_t ts{9'000'000'000ULL};
    int64_t poll_ns{1'000'000'000};

    CrfPair()
        : tx{crf_context(96)}
    {
        pair.source = CRF_STREAM;
        pair.sink = CRF_STREAM;
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        inputs = pair.listener->listener();
        EXPECT_TRUE(inputs != nullptr);
        if (inputs != nullptr) {
            EXPECT_TRUE(inputs->slot_for(CRF_STREAM) != nullptr);
        }
        pair.listener->end_cycle(poll_ns);  // the first interval starts
    }
    CrfPair(CrfPair const&) = delete;
    auto operator=(CrfPair const&) -> CrfPair& = delete;
    ~CrfPair() = default;

    /// Both kits stopped.
    void stop()
    {
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }

    /// The talker's CRF stream as a sender at @p interval events a timestamp.
    [[nodiscard]] auto crf_context(uint16_t const interval) -> avtp::CrfStreamOutputContext
    {
        StreamSpec const* spec = nullptr;
        for (auto const& s : pair.talker.talker_specs()) {
            spec = s.index == CRF_STREAM ? &s : spec;
        }
        auto const sid = spec != nullptr ? pair.talker->make_talker_srp_info(*spec).stream_id : nanoavb::StreamId{};
        return {sid, avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, interval, 1};
    }

    /// The next PDU of @p ctx, its header changed by @p edit, @p length octets of it received.
    template <typename Edit>
    void send(avtp::CrfStreamOutputContext& ctx, Edit&& edit, size_t const length)
    {
        std::array<uint64_t, 1> const one{ts};
        EXPECT_EQ(serialize_crf_raw(ctx, frame, one), frame.size());
        avtp::CrfPdu pdu{};
        span_load(pdu, std::span<uint8_t const>{frame}.first(avtp::CrfPdu::HEADER_LENGTH));
        std::forward<Edit>(edit)(pdu);
        span_store(std::span{frame}.first(avtp::CrfPdu::HEADER_LENGTH), pdu);
        inputs->on_stream_rx_frame(std::span{frame}.first(length), static_cast<int64_t>(ts) - 2'000'000);
        ts += 2'000'000;  // 96 events at 48 kHz
    }
    void send()
    {
        send(tx, [](avtp::CrfPdu&) {}, frame.size());
    }

    /// The counters a second on, as GET_COUNTERS answers them.
    auto counters_after_a_second() -> atdecc::aem::AemCountersPayload
    {
        pair.listener->end_cycle(poll_ns += AvbEntityKit::COUNTERS_INTERVAL_NS);
        return input_counters(pair.listener, CRF_STREAM);
    }
};

}  // namespace

TEST(avb_entity_kit_input_counters, a_bind_zeroes_an_inputs_counters_and_an_unbind_keeps_them)
{
    // Milan v1.3 Section 5.3.8.10: zeroed when the input becomes bound, not when it is unbound.
    KitPair pair{"milan13"};
    auto* const slot = pair.listener->listener()->slot_for(pair.sink);
    EXPECT_TRUE(slot != nullptr);
    int64_t t = 1'000'000'000;
    pair.listener->end_cycle(t);
    slot->counters.frames_rx.store(10);
    slot->counters.seq_num_mismatch.store(3);
    pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    auto counters = input_counters(pair.listener, pair.sink);
    EXPECT_EQ(counters.counters_valid.get(), StreamInputIntervals::VALID);
    EXPECT_EQ(counters.counters[FRAMES_RX].get(), 1U);  // one interval
    EXPECT_EQ(counters.counters[SEQ_NUM_MISMATCH].get(), 1U);

    pair.bind();
    counters = input_counters(pair.listener, pair.sink);
    EXPECT_EQ(counters.counters[FRAMES_RX].get(), 0U);
    EXPECT_EQ(counters.counters[SEQ_NUM_MISMATCH].get(), 0U);
    slot->counters.frames_rx.store(20);
    pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS - 1);  // not yet a second
    EXPECT_EQ(input_counters(pair.listener, pair.sink).counters[FRAMES_RX].get(), 0U);
    pair.listener->end_cycle(t + 1);
    EXPECT_EQ(input_counters(pair.listener, pair.sink).counters[FRAMES_RX].get(), 1U);

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_EQ(input_counters(pair.listener, pair.sink).counters[FRAMES_RX].get(), 1U);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_input_counters, a_crf_input_counts_media_lock_from_its_timestamps)
{
    // A CRF input locks on a steady timestamp step (IEEE 1722-2016 Clause 10.4) and unlocks on a
    // lost PDU; a PDU of another format is discarded and counted in UNSUPPORTED_FORMAT.
    CrfPair crf;
    for (int k = 0; k < 20; ++k) {
        crf.send();
    }
    auto counters = crf.counters_after_a_second();
    EXPECT_EQ(counters.counters[MEDIA_LOCKED].get(), 1U);
    EXPECT_EQ(counters.counters[MEDIA_UNLOCKED].get(), 0U);
    EXPECT_EQ(counters.counters[FRAMES_RX].get(), 1U);  // one interval, however many PDUs
    EXPECT_EQ(counters.counters[UNSUPPORTED_FORMAT].get(), 0U);

    crf.ts += 2'000'000;  // one PDU lost
    crf.send();
    auto other = crf.crf_context(160);
    crf.send(other, [](avtp::CrfPdu&) {}, crf.frame.size());
    counters = crf.counters_after_a_second();
    EXPECT_EQ(counters.counters[MEDIA_UNLOCKED].get(), 1U);
    EXPECT_EQ(counters.counters[STREAM_INTERRUPTED].get(), 1U);
    EXPECT_EQ(counters.counters[UNSUPPORTED_FORMAT].get(), 1U);
    crf.stop();
}

TEST(avb_entity_kit_input_counters, a_rejected_crf_pdu_is_unsupported_and_keeps_its_place_in_the_sequence)
{
    // Milan v1.3 Section 5.3.8.10: a CRF PDU the input rejects is still a Stream Data AVTPDU of the
    // stream (tally_rejected_pdu), counted in the interval it came in; one with sv=0 is ignored
    // (IEEE 1722-2025 Clause 10.4.2).
    CrfPair crf;
    auto const typed = [](uint8_t const type, bool const sv) {
        return [type, sv](avtp::CrfPdu& pdu) {
            pdu.set_type(type);
            pdu.set_sv(sv);
        };
    };
    crf.send(crf.tx, typed(1, true), crf.frame.size());
    crf.send(crf.tx, typed(7, true), crf.frame.size());  // a CRF type IEEE 1722-2016 does not define
    crf.send(crf.tx, typed(1, true), crf.frame.size());
    auto counters = crf.counters_after_a_second();
    EXPECT_EQ(counters.counters[UNSUPPORTED_FORMAT].get(), 1U);
    EXPECT_EQ(counters.counters[SEQ_NUM_MISMATCH].get(), 0U);
    crf.send(crf.tx, typed(1, false), crf.frame.size());
    EXPECT_EQ(crf.counters_after_a_second().counters[UNSUPPORTED_FORMAT].get(), 1U);  // not the sv=0 one
    crf.stop();
}

TEST(avb_entity_kit_input_counters, a_short_crf_pdu_is_unsupported_and_keeps_its_place_in_the_sequence)
{
    CrfPair crf;
    crf.send();
    crf.send(crf.tx, [](avtp::CrfPdu&) {}, avtp::AVTP_COMMON_HEADER_LENGTH + 4);  // the common header, then cut short
    crf.send();
    auto const counters = crf.counters_after_a_second();
    EXPECT_EQ(counters.counters[UNSUPPORTED_FORMAT].get(), 1U);
    EXPECT_EQ(counters.counters[SEQ_NUM_MISMATCH].get(), 0U);
    crf.stop();
}

TEST(avb_entity_kit_input_counters, a_frame_of_another_subtype_on_an_inputs_stream_is_an_unsupported_format)
{
    // A frame of another AVTP subtype carrying the input's stream_id is a Stream Data AVTPDU of that
    // stream in a format it does not accept (Milan v1.3 Section 5.3.8.10).
    CrfPair crf;
    auto const subtype = [](uint8_t const value) { return [value](avtp::CrfPdu& pdu) { pdu.subtype = value; }; };
    crf.send(crf.tx, subtype(avtp::AvtpSubtype::crf), crf.frame.size());
    crf.send(crf.tx, subtype(avtp::AvtpSubtype::aaf), crf.frame.size());
    crf.send(crf.tx, subtype(avtp::AvtpSubtype::crf), crf.frame.size());
    auto const counters = crf.counters_after_a_second();
    EXPECT_EQ(counters.counters[UNSUPPORTED_FORMAT].get(), 1U);
    EXPECT_EQ(counters.counters[SEQ_NUM_MISMATCH].get(), 0U);
    crf.stop();
}

//
// GET_STREAM_INFO and GET_TX_STATE of Milan streams - Milan v1.2 Section 5.4.2.10, Table 5.9
//

namespace {

namespace sif = atdecc::aem::stream_info_flags;

/// GET_STREAM_INFO of stream @p index of @p kit (a STREAM_INPUT unless @p type says otherwise), in
/// Milan v1.3's 84 octets (IEEE 1722.1-2021's): the payload and the IP tail.
auto milan_stream_info(KitUnderTest& kit, uint16_t const index, uint16_t const type = atdecc::aem::DESCRIPTOR_STREAM_INPUT)
    -> std::pair<atdecc::aem::AemStreamInfoPayload, atdecc::aem::AemStreamInfoIpExtension>
{
    auto& aem = kit->host().components().aem_handler;
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, atdecc::aem::AemGetStreamInfoCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetStreamInfoCommandPayload asked{};
    asked.descriptor_type = type;
    asked.descriptor_index = index;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = aem.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(result.size, atdecc::aem::AEM_STREAM_INFO_2021_LENGTH);
    atdecc::aem::AemStreamInfoPayload info{};
    atdecc::aem::AemStreamInfoIpExtension ip{};
    span_load(info, std::span<uint8_t const>{out}.first(atdecc::aem::AemStreamInfoPayload::LENGTH));
    span_load(ip, std::span<uint8_t const>{out}.subspan(atdecc::aem::AemStreamInfoPayload::LENGTH));
    return {info, ip};
}

/// A bridge port declaring a Listener @p declaration for @p kit's talker stream @p spec.
void bridge_listener(KitUnderTest& kit, TimePoint& now, StreamSpec const& spec, srp::msrp::ListenerDeclaration const declaration)
{
    auto const sid = kit->make_talker_srp_info(spec).stream_id;
    bridge_declares(kit, now, [&sid, declaration](srp::msrp::MsrpParticipant& bridge, TimePoint const at) {
        (void)bridge.declare_listener(sid, declaration, at);
    });
}

/// GET_TX_STATE of @p kit's talker stream @p index: its response.
auto tx_state(KitUnderTest& kit, uint16_t const index, TimePoint const now) -> atdecc::AcmpCommandResponse
{
    std::vector<atdecc::AcmpCommandResponse> answers;
    kit->host().components().milan_acmp_talker->set_tx_response([&answers](atdecc::AcmpCommandResponse const& pdu) {
        answers.push_back(pdu);
        return true;
    });
    receive_acmp(kit, controller_command(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, TALKER_ID, index, Eui64{}, 0), now);
    EXPECT_EQ(answers.size(), 1U);
    return answers.empty() ? atdecc::AcmpCommandResponse{} : answers.back();
}

}  // namespace

TEST(avb_entity_kit_stream_info, a_bound_milan_input_says_how_far_it_has_come)
{
    // Bound and settled, the Talker attribute not yet registered: NOT_REGISTERING_SRP and no accumulated
    // latency; registered and reserved: the latency, NOT_REGISTERING_SRP clear (Milan v1.3 Table 5.8).
    KitPair pair{"milan13"};
    auto const settled = sif::STREAM_FORMAT_VALID | sif::BOUND | sif::FAST_CONNECT | sif::SAVED_STATE | sif::STREAM_ID_VALID |
        sif::STREAM_DEST_MAC_VALID | sif::STREAM_VLAN_ID_VALID;
    bind_answered(pair, 0x0200000000000777ULL, Eui48{0x91, 0xE0, 0xF0, 0x00, 0x07, 0x77}, 2);
    auto info = milan_stream_info(pair.listener, pair.sink).first;
    EXPECT_EQ(info.flags.get(), settled | sif::NOT_REGISTERING_SRP);
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, ANSWERED_TALKER_ID, 0, LISTENER_ID, pair.sink));

    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    info = milan_stream_info(pair.listener, pair.sink).first;
    EXPECT_EQ(info.flags.get(), settled | sif::MSRP_ACC_LAT_VALID);
    EXPECT_EQ(
        info.stream_id,
        pair.talker->host().components().talker_stream(pair.source).value_or(nanoavb::NanoAvbComponents::TalkerStream{}).stream_id);
    EXPECT_EQ(info.stream_vlan_id.get(), 2);

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_EQ(milan_stream_info(pair.listener, pair.sink).first.flags.get(), sif::STREAM_FORMAT_VALID);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_stream_info, a_probed_milan_output_says_it_declares_until_its_probe_runs_out)
{
    // Probed and declared, no Listener yet: the stream's identity and latency, nothing of a
    // binding; 15 s after the probe with no Listener it waits again (Milan v1.3 Section 4.3.3.1).
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    bring_up(kit);
    auto const& spec = kit.talker_specs().front();
    TimePoint const now{std::chrono::seconds{4}};
    probe_talker_stream(kit, spec.index, now);
    EXPECT_EQ(talker_state(kit, spec), nanoavb::TalkerReservationState::Advertising);
    auto const info = milan_stream_info(kit, spec.index, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT).first;
    uint32_t const flags = info.flags.get();
    EXPECT_EQ(
        flags & (sif::STREAM_FORMAT_VALID | sif::STREAM_ID_VALID | sif::MSRP_ACC_LAT_VALID | sif::STREAM_VLAN_ID_VALID),
        sif::STREAM_FORMAT_VALID | sif::STREAM_ID_VALID | sif::MSRP_ACC_LAT_VALID | sif::STREAM_VLAN_ID_VALID);
    EXPECT_EQ(flags & (sif::BOUND | sif::FAST_CONNECT | sif::SAVED_STATE | sif::STREAMING_WAIT | sif::REGISTERING_FAILED), 0U);
    EXPECT_NE(flags & sif::NOT_REGISTERING_SRP, 0U);  // declaring, no Listener (Milan v1.3 Table 5.9)

    auto& msrp = kit->host().components().msrp_handler;
    msrp.tick(now + std::chrono::seconds{5});
    EXPECT_EQ(talker_state(kit, spec), nanoavb::TalkerReservationState::Advertising);
    msrp.tick(now + nanoavb::MsrpHandler<>::TALKER_PROBE_VALIDITY + std::chrono::milliseconds{1});
    EXPECT_EQ(talker_state(kit, spec), nanoavb::TalkerReservationState::Waiting);
    EXPECT_TRUE(kit.stop(now + std::chrono::seconds{20}));
}

TEST(avb_entity_kit_stream_info, a_milan_output_reports_a_registered_listener_and_its_failure)
{
    // A Listener Asking Failed: REGISTERING_FAILED in GET_TX_STATE (Milan v1.3 Table 5.23) and
    // GET_STREAM_INFO (Milan v1.3 Table 5.9); Listener Ready: CONNECTED, and streamed.
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    bring_up(kit);
    auto const& spec = kit.talker_specs().front();
    TimePoint now{std::chrono::seconds{4}};
    probe_talker_stream(kit, spec.index, now);

    bridge_listener(kit, now, spec, srp::msrp::ListenerDeclaration::AskingFailed);
    EXPECT_EQ(tx_state(kit, spec.index, now).flags.get(), atdecc::acmp_flags::SRP_REGISTRATION_FAILED);
    auto info = milan_stream_info(kit, spec.index, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT).first;
    EXPECT_NE(info.flags.get() & sif::REGISTERING_FAILED, 0U);
    EXPECT_FALSE(kit->talker_should_transmit(spec.index, realtime::MonotonicRawClock::time_point{now.time_since_epoch()}));

    bridge_listener(kit, now, spec, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_EQ(tx_state(kit, spec.index, now).flags.get(), 0);
    info = milan_stream_info(kit, spec.index, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT).first;
    EXPECT_EQ(info.flags.get() & sif::REGISTERING_FAILED, 0U);
    EXPECT_NE(info.flags.get() & sif::CONNECTED, 0U);
    EXPECT_TRUE(kit->talker_should_transmit(spec.index, realtime::MonotonicRawClock::time_point{now.time_since_epoch()}));
    EXPECT_TRUE(kit.stop(now));
}

TEST(avb_entity_kit_stream_info, a_stopped_milan_talker_withdraws_and_a_restarted_one_declares_at_the_next_probe)
{
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    bring_up(kit);
    auto const& spec = kit.talker_specs().front();
    TimePoint now{std::chrono::seconds{4}};
    probe_talker_stream(kit, spec.index, now);
    bridge_listener(kit, now, spec, srp::msrp::ListenerDeclaration::Ready);
    auto const raw = [&now] { return realtime::MonotonicRawClock::time_point{now.time_since_epoch()}; };
    EXPECT_TRUE(kit->talker_should_transmit(spec.index, raw()));

    EXPECT_TRUE(kit.stop(now));
    EXPECT_NE(talker_state(kit, spec), nanoavb::TalkerReservationState::Advertising);
    EXPECT_FALSE(kit->talker_should_transmit(spec.index, raw()));

    now += std::chrono::seconds{30};  // the old probe long gone
    EXPECT_TRUE(kit.start(now));
    kit->on_link_up(now);
    kit->on_gptp_announce(now, true);
    EXPECT_EQ(talker_state(kit, spec), nanoavb::TalkerReservationState::Waiting);
    probe_talker_stream(kit, spec.index, now);
    EXPECT_EQ(talker_state(kit, spec), nanoavb::TalkerReservationState::Advertising);
    EXPECT_TRUE(kit.stop(now));
}

//
// Saved state over a restart - Milan v1.3 Sections 5.3.8.3, 5.3.8.7, 7.6.1.1
//

namespace {

/// The MVU command @p command with @p body to @p kit, as a controller sends it: the response's status.
auto mvu_command(KitUnderTest& kit, uint16_t const command, std::span<uint8_t const> const body) -> uint8_t
{
    auto& aem = kit->host().components().aem_handler;
    atdecc::AecpMvuDu header{};
    header.init_command(command, static_cast<uint16_t>(body.size()));
    header.common.target_entity_id = LISTENER_ID;
    header.common.controller_entity_id = CONTROLLER_ID;
    std::vector<uint8_t> frame(atdecc::AecpMvuDu::LENGTH + body.size());
    span_store(std::span<uint8_t>{frame}.first(atdecc::AecpMvuDu::LENGTH), header);
    std::ranges::copy(body, frame.begin() + atdecc::AecpMvuDu::LENGTH);
    std::vector<uint8_t> response;
    aem.set_send_response([&response](Eui48 const&, std::span<uint8_t const> const bytes) {
        response.assign(bytes.begin(), bytes.end());
        return true;
    });
    (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x77}, frame, LISTENER_ID);
    atdecc::AecpMvuDu reply{};
    if (response.size() < atdecc::AecpMvuDu::LENGTH) {
        return atdecc::MVU_STATUS_NOT_IMPLEMENTED;  // no answer
    }
    span_load(reply, std::span<uint8_t const>{response});
    return reply.common.status();
}

}  // namespace

TEST(avb_entity_kit_state, the_configured_default_mcr_priority_holds_until_a_controller_sets_one)
{
    // Milan v1.3 Section 7.6.1.1: the configured priority is the clock domain's default and its user
    // priority's; unset keeps MVU_MCR_PRIO_DEFAULT. A user priority is saved only away from the default,
    // so one a controller set survives another default.
    StateDir const dir{"statusbar_state_dir_mcr_default_functional_test"};
    auto const milan_config = [&dir](std::vector<uint8_t> priorities) {
        auto config = dir.listener_config("milan13");
        config.milan = true;  // a Milan model: GET_MILAN_INFO and the MVU commands answered
        config.default_mcr_priorities = std::move(priorities);
        return config;
    };
    {
        KitUnderTest kit{milan_config({})};
        bring_up(kit);
        auto const info = kit->host().components().aem_handler.media_clock_reference_info(0);
        EXPECT_EQ(info.default_mcr_prio.get(), atdecc::MVU_MCR_PRIO_DEFAULT);
        EXPECT_EQ(info.user_mcr_prio.get(), atdecc::MVU_MCR_PRIO_DEFAULT);
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
    }
    {
        KitUnderTest kit{milan_config({atdecc::MVU_MCR_PRIO_ROUTER, uint8_t{100}})};
        bring_up(kit);
        auto const info = kit->host().components().aem_handler.media_clock_reference_info(0);
        EXPECT_EQ(info.default_mcr_prio.get(), atdecc::MVU_MCR_PRIO_ROUTER);
        EXPECT_EQ(info.user_mcr_prio.get(), atdecc::MVU_MCR_PRIO_ROUTER);
        atdecc::MvuMediaClockReferenceInfoPayload mcr{};
        mcr.flags = atdecc::MVU_MCR_FLAGS_MEDIA_CLOCK_REFERENCE_PRIORITY_VALID;
        mcr.user_mcr_prio = atdecc::MVU_MCR_PRIO_AUDIO_INTERFACE;
        EXPECT_EQ(
            mvu_command(kit, atdecc::MVU_COMMAND_SET_MEDIA_CLOCK_REFERENCE_INFO, make_const_span(mcr)), atdecc::MVU_STATUS_SUCCESS);
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
    }
    KitUnderTest kit{milan_config({atdecc::MVU_MCR_PRIO_ROUTER})};
    bring_up(kit);
    EXPECT_EQ(
        kit->host().components().aem_handler.media_clock_reference_info(0).user_mcr_prio.get(),
        atdecc::MVU_MCR_PRIO_AUDIO_INTERFACE);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

TEST(avb_entity_kit_state, a_binding_saved_stopped_starts_stopped_and_settles_after_its_talkers_adp)
{
    // The binding comes back with its stopped state: STREAMING_WAIT, unsettled until the
    // talker's ADP, then probed and reserved, still stopped (Milan v1.3 Sections 5.3.8.3, 5.3.8.7).
    using atdecc::MilanSinkState;
    StateDir const dir{"statusbar_state_dir_stopped_binding_functional_test"};
    {
        KitPair pair{"milan13", dir.listener_config("milan13")};
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        EXPECT_EQ(streaming_command(pair.listener, atdecc::AEM_COMMAND_STOP_STREAMING, pair.sink), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
    KitPair pair{"milan13", dir.listener_config("milan13")};
    auto const& sink = *pair.listener->host().components().milan_acmp_listener->sink(pair.sink);
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWAvail);
    EXPECT_TRUE(pair.listener->listener()->stream_stopped(pair.sink));
    auto info = milan_stream_info(pair.listener, pair.sink).first;
    EXPECT_EQ(
        info.flags.get(),
        sif::STREAM_FORMAT_VALID | sif::BOUND | sif::FAST_CONNECT | sif::SAVED_STATE | sif::STREAMING_WAIT |
            sif::NOT_REGISTERING_SRP);
    pair.run(3 * ROUNDS_PER_SECOND);  // no ADP from the talker: it waits
    EXPECT_EQ(sink.state(), MilanSinkState::PrbWAvail);

    talker_advertises(pair, 1);
    pair.run(3 * ROUNDS_PER_SECOND);  // TMR_DELAY (at most 1 s), the probe, the reservation
    EXPECT_EQ(sink.state(), MilanSinkState::SettledRsvOk);
    EXPECT_TRUE(pair.listener->listener()->stream_stopped(pair.sink));
    EXPECT_TRUE(reports_streaming_wait(pair.listener, pair.sink));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_state, a_restarted_ieee_1722_1_input_connects_again_from_its_fast_connect_goal)
{
    // A stop disconnects a classic input and keeps its fast-connect goal in the file it was given:
    // after a start the goal connects it again (IEEE 1722.1-2021 Clause 8.2.2.5.2.1).
    StateDir const dir{"statusbar_state_dir_classic_restart_functional_test"};
    KitPair pair{"classic", (dir.state / "fast-connect").string()};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    auto const& acmp = pair.listener->host().components().acmp_listener;
    EXPECT_TRUE(acmp.is_connected(pair.sink));

    EXPECT_TRUE(pair.listener.stop(pair.now));
    restart_listener(pair);
    EXPECT_FALSE(acmp.is_connected(pair.sink));
    EXPECT_EQ(acmp.fast_connect_goals().size(), 1U);
    talker_advertises(pair, 1);
    pair.run(4 * ROUNDS_PER_SECOND);  // the CONNECT_TX, the reservation
    EXPECT_TRUE(acmp.is_connected(pair.sink));
    EXPECT_EQ(pair.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

//
// From the upstream series: counters, tu and mr, admission, the stream port and its gates
//
TEST(avb_entity_kit_acmp, an_ieee_1722_1_listener_started_with_a_saved_connection_connects_to_its_talker_again)
{
    SKIP_WITHOUT_STATE_STORE();
    // The Fast Connect mode of IEEE 1722.1-2013 (1722.1-2021 Table 8-4 and its
    // NOTE): a listener restoring a saved connection is its own controller. Its
    // CONNECT_TX_COMMAND crosses the wire as octets here, so the talker answers
    // only a well-formed ACMPDU.
    auto const path = (std::filesystem::temp_directory_path() / "statusbar_ieee_bindings_functional_test.txt").string();
    (void)std::filesystem::remove(path);
    {
        KitPair pair{"classic", path};
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        EXPECT_TRUE(pair.listener->host().components().acmp_listener.is_connected(pair.sink));
        EXPECT_EQ(load_saved_listener_bindings(path)->size(), 1U);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }

    // Both entities started again, as after a power cycle, and no controller anywhere.
    KitPair again{"classic", path};
    EXPECT_FALSE(again.listener->host().components().acmp_listener.is_connected(again.sink));
    again.run(4 * ROUNDS_PER_SECOND);
    auto const asked = again.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    auto const answer = again.last(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    EXPECT_TRUE(asked.has_value() && answer.has_value());
    EXPECT_EQ(asked.value_or(atdecc::AcmpCommandResponse{}).controller_entity_id, LISTENER_ID);
    EXPECT_EQ(answer.value_or(atdecc::AcmpCommandResponse{}).connection_count.get(), 1);
    EXPECT_TRUE(again.listener->host().components().acmp_listener.is_connected(again.sink));
    EXPECT_EQ(again.listener_srp_state(), nanoavb::ListenerReservationState::Ready);
    EXPECT_TRUE(again.talker_transmits());

    EXPECT_TRUE(again.listener.stop(again.now));
    EXPECT_TRUE(again.talker.stop(again.now));
    (void)std::filesystem::remove(path);
}

//
// Stream counters - Milan v1.3 Sections 5.3.8.10, 5.4.2.25; IEEE 1722.1-2021 Clause 7.4.42
//

namespace {

using atdecc::aem::AemCountersPayload;
using I = StreamInputIntervals;

/// GET_COUNTERS of stream @p stream as its kit answers CONTROLLER_ID.
auto counters_of(StreamOf const stream) -> AemCountersPayload
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_COUNTERS, atdecc::aem::AemGetCountersCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetCountersCommandPayload const asked{.descriptor_type = stream.type, .descriptor_index = stream.index};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = stream.kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    AemCountersPayload counters{};
    span_load(counters, std::span<uint8_t const>{out}.first(AemCountersPayload::LENGTH));
    return counters;
}

/// A controller registered for a kit's notifications: the GET_COUNTERS ones it is sent.
struct CountersWatcher
{
    std::vector<AemCountersPayload> notified{};

    explicit CountersWatcher(KitUnderTest& kit, Eui64 const& entity = LISTENER_ID)
    {
        auto& aem = kit->host().components().aem_handler;
        aem.set_send_response([this](Eui48 const&, std::span<uint8_t const> const frame) {
            atdecc::AemDu header{};
            span_load(header, frame);
            if (header.is_unsolicited() && (header.command_code() == atdecc::AEM_COMMAND_GET_COUNTERS)) {
                AemCountersPayload body{};
                span_load(body, frame.subspan(atdecc::AemDu::LENGTH));
                notified.push_back(body);
            }
            return true;
        });
        atdecc::AemDu reg{};
        reg.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
        reg.target_entity_id = entity;
        reg.controller_entity_id = OTHER_CONTROLLER_ID;
        std::array<uint8_t, atdecc::AemDu::LENGTH> frame{};
        span_store(frame, reg);
        (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x99}, frame, entity);
    }

    /// The notifications of stream (@p type, @p index).
    [[nodiscard]] auto of(uint16_t const index, uint16_t const type) const -> size_t
    {
        return static_cast<size_t>(std::ranges::count_if(notified, [index, type](AemCountersPayload const& c) {
            return (c.descriptor_type.get() == type) && (c.descriptor_index.get() == index);
        }));
    }
    [[nodiscard]] auto of_input(uint16_t const index) const -> size_t { return of(index, atdecc::aem::DESCRIPTOR_STREAM_INPUT); }
    /// The last notification of descriptor (@p type, @p index); a zeroed one with none.
    [[nodiscard]] auto last_of(uint16_t const index, uint16_t const type) const -> AemCountersPayload
    {
        auto const found = std::ranges::find_if(notified.rbegin(), notified.rend(), [index, type](AemCountersPayload const& c) {
            return (c.descriptor_type.get() == type) && (c.descriptor_index.get() == index);
        });
        return found != notified.rend() ? *found : AemCountersPayload{};
    }
};

/// The pair's AAF stream as its talker numbers and stamps it, handed to the
/// listener kit's input as received a millisecond before presentation.
struct AafSender
{
    KitPair& pair;
    avtp::AafStreamOutputContext context;
    int64_t next_ns{1'000'000'000};

    explicit AafSender(KitPair& sending)
        : pair{sending}
        , context{context_for(sending)}
    {}

    /// The talker kit's AAF stream, eight channels at 96 kHz.
    static auto context_for(KitPair& pair) -> avtp::AafStreamOutputContext
    {
        tsn::StreamId sid{};
        for (auto const& spec : pair.talker.talker_specs()) {
            sid = spec.index == AAF_STREAM ? pair.talker->make_talker_srp_info(spec).stream_id : sid;
        }
        auto const format = decode_stream_format(AAF_96K_8CH);
        return avtp::AafStreamOutputContext{
            sid,
            format.aaf_format,
            avtp::aaf_sample_rate_from_hz(format.sample_rate_hz).value_or(avtp::AafSampleRate::rate_96_khz),
            format.channels,
            format.bit_depth,
            0};
    }

    /// @p count AVTPDUs, 125 us apart, after @p skip more the talker sent and the network lost.
    void send(int const count, int const skip = 0)
    {
        for (int i = 0; i < (count + skip); ++i, next_ns += 125'000) {
            std::vector<uint8_t> frame(avtp::AafPdu::HEADER_LENGTH + (size_t{12} * 8 * 4), 0);
            avtp::AafPdu pdu{};
            auto const payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
            (void)avtp::aaf_stream_serialize(
                context, pdu, payload, 12, avtp::Nanoseconds{next_ns}, [](uint8_t, std::span<float>) {});
            span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
            if (i >= skip) {
                pair.listener->listener()->on_stream_rx_frame(frame, next_ns - 1'000'000);
            }
        }
    }
};

}  // namespace

TEST(avb_entity_kit_input_counters, a_milan_input_whose_talker_withdraws_is_interrupted_and_an_unbound_one_is_not)
{
    // Milan v1.3 Table 5.6: STREAM_INTERRUPTED "for any reason other than a
    // Controller Unbind operation", the Talker attribute withdrawn among them.
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the withdrawal below is timed
    (void)aaf_input_of(pair);
    auto const& counters = pair.listener->listener()->slot_for(AAF_STREAM)->counters;
    AafSender talker{pair};
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    talker.send(20);
    EXPECT_TRUE(counters.is_locked.load());
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_EQ(counters.media_unlocked.load(), 1U);
    EXPECT_EQ(counters.stream_interrupted.load(), 0U);

    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    talker.send(20);
    EXPECT_TRUE(counters.is_locked.load());
    EXPECT_TRUE(pair.talker->host().components().msrp_handler.talker_withdraw(talker.context.stream_id, pair.now).has_value());
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_EQ(counters.media_locked.load(), 2U);
    EXPECT_EQ(counters.media_unlocked.load(), 2U);
    EXPECT_EQ(counters.stream_interrupted.load(), 1U);
}
TEST(avb_entity_kit_input_counters, a_milan_input_is_notified_at_every_second_interval_and_an_ieee_one_never)
{
    // Milan v1.3 Table 5.20: a GET_COUNTERS notification when a counter is updated, at most one a
    // second per descriptor. The interval is half a second (Tables 5.4 and 5.6 allow a second), so a
    // change is told at every second end of one. IEEE 1722.1 asks for no such notification: its
    // controller reads the counters. Under either profile a locked input that receives nothing for an
    // interval has lost its stream (Table 5.6).
    static_assert((AvbEntityKit::COUNTERS_INTERVAL_NS == 500'000'000) && (AvbEntityKit::COUNTERS_NOTIFY_FOLDS == 2));
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        size_t const told = profile == "milan13" ? 1 : 0;  // a Milan entity tells, an IEEE 1722.1 one does not
        KitPair pair{profile};
        auto const input = aaf_input_of(pair);
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        CountersWatcher const watcher{pair.listener};
        AafSender talker{pair};
        int64_t t = 1'000'000'000;
        pair.listener->end_cycle(t);  // the first interval starts

        talker.send(50);
        talker.send(49, 1);  // one AVTPDU lost: the lock goes and comes back
        pair.listener->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS - 1);
        EXPECT_EQ(watcher.of_input(AAF_STREAM), size_t{0});  // the interval is not over
        pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
        EXPECT_EQ(watcher.of_input(AAF_STREAM), size_t{0});  // the first end of an interval: half a second

        // A second interval with nothing received: the stream stopped while locked. Its end is the
        // second, and the changes of both are told at once.
        pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
        EXPECT_EQ(watcher.of_input(AAF_STREAM), told);
        auto const counters = counters_of(input);
        EXPECT_EQ(counters.counters[I::MEDIA_LOCKED].get(), 2U);
        EXPECT_EQ(counters.counters[I::MEDIA_UNLOCKED].get(), 2U);
        EXPECT_EQ(counters.counters[I::STREAM_INTERRUPTED].get(), 2U);

        // Two more that change nothing: nothing is told.
        pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
        pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
        EXPECT_EQ(watcher.of_input(AAF_STREAM), told);

        // A change in the interval after a notification waits for the second end after it.
        talker.send(50);
        pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
        EXPECT_EQ(watcher.of_input(AAF_STREAM), told);
        pair.listener->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS);
        EXPECT_EQ(watcher.of_input(AAF_STREAM), 2 * told);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
}
TEST(avb_entity_kit_input_counters, a_stopped_milan_input_loses_its_lock_without_an_interruption)
{
    // STOP_STREAMING discards the stream on purpose (5.3.8.7): when nothing
    // arrives after it, the lock goes as MEDIA_UNLOCKED alone.
    KitPair pair{"milan13"};
    auto const input = aaf_input_of(pair);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    AafSender talker{pair};
    int64_t t = 1'000'000'000;
    pair.listener->end_cycle(t);
    talker.send(30);
    pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(streaming_command(input, atdecc::AEM_COMMAND_STOP_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    pair.listener->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS);
    auto const counters = counters_of(input);
    EXPECT_EQ(counters.counters[I::MEDIA_LOCKED].get(), 1U);
    EXPECT_EQ(counters.counters[I::MEDIA_UNLOCKED].get(), 1U);
    EXPECT_EQ(counters.counters[I::STREAM_INTERRUPTED].get(), 0U);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}
TEST(avb_entity_kit_input_counters, a_milan_input_counts_intervals_and_a_classic_one_avtpdus)
{
    // Milan v1.3 Table 5.6: an interval counter counts the observation
    // intervals in which its condition was seen, an event counter each event
    // at once, and GET_COUNTERS answers Table 5.13's bits; IEEE 1722.1-2021
    // Clause 7.4.42 counts AVTPDUs.
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        bool const milan = profile == "milan13";
        KitPair pair{profile};
        auto const input = aaf_input_of(pair);
        pair.bind();
        pair.run(2 * ROUNDS_PER_SECOND);
        AafSender talker{pair};
        int64_t const t = 1'000'000'000;
        pair.listener->end_cycle(t);  // the first interval starts

        talker.send(50);
        talker.send(49, 1);  // one AVTPDU lost: the lock goes and comes back
        auto counters = counters_of(input);
        EXPECT_EQ(counters.counters[I::MEDIA_LOCKED].get(), 2U);  // at once
        EXPECT_EQ(counters.counters[I::FRAMES_RX].get(), milan ? 0U : 99U);
        pair.listener->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS);
        counters = counters_of(input);
        EXPECT_EQ(counters.counters_valid.get(), milan ? I::VALID : 0x0000'0FFFU);
        EXPECT_EQ(counters.counters[I::MEDIA_LOCKED].get(), 2U);
        EXPECT_EQ(counters.counters[I::MEDIA_UNLOCKED].get(), 1U);
        EXPECT_EQ(counters.counters[I::STREAM_INTERRUPTED].get(), 1U);
        EXPECT_EQ(counters.counters[I::SEQ_NUM_MISMATCH].get(), 1U);
        EXPECT_EQ(counters.counters[I::FRAMES_RX].get(), milan ? 1U : 99U);
        EXPECT_TRUE(pair.listener.stop(pair.now));
        EXPECT_TRUE(pair.talker.stop(pair.now));
    }
}
TEST(avb_entity_kit_input_counters, a_bind_zeroes_a_milan_inputs_counters_and_an_unbind_keeps_them)
{
    // Milan v1.3 Section 5.3.8.10: reset each time the input changes from not
    // bound to bound, not when it changes from bound to not bound.
    KitPair pair{"milan13"};
    auto const input = aaf_input_of(pair);
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    CountersWatcher const watcher{pair.listener};
    AafSender talker{pair};
    int64_t t = 1'000'000'000;
    pair.listener->end_cycle(t);
    talker.send(20);
    talker.send(20, 1);
    pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(counters_of(input).counters[I::FRAMES_RX].get(), 1U);
    EXPECT_EQ(counters_of(input).counters[I::SEQ_NUM_MISMATCH].get(), 1U);

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_EQ(counters_of(input).counters[I::MEDIA_UNLOCKED].get(), 2U);  // at once, not at the interval's end
    pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    auto counters = counters_of(input);
    EXPECT_EQ(counters.counters[I::FRAMES_RX].get(), 1U);
    EXPECT_EQ(counters.counters[I::SEQ_NUM_MISMATCH].get(), 1U);
    EXPECT_EQ(counters.counters[I::MEDIA_LOCKED].get(), 2U);
    EXPECT_EQ(counters.counters[I::MEDIA_UNLOCKED].get(), 2U);      // the unbind drops the lock
    EXPECT_EQ(counters.counters[I::STREAM_INTERRUPTED].get(), 1U);  // the lost AVTPDU's alone

    size_t const notified = watcher.of_input(AAF_STREAM);
    pair.bind();
    counters = counters_of(input);
    EXPECT_TRUE(std::ranges::all_of(counters.counters, [](ieee::quadlet_t const v) { return v.get() == 0; }));
    // Told at the second end of an interval after the last notification, as any change is.
    pair.listener->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(watcher.of_input(AAF_STREAM), notified);
    pair.listener->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(watcher.of_input(AAF_STREAM), notified + 1);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}
TEST(avb_entity_kit_output_counters, a_classic_output_counts_its_starts_stops_and_avtpdus)
{
    // IEEE 1722.1-2021 Table 7-158: STREAM_START, STREAM_STOP, MEDIA_RESET,
    // TIMESTAMP_UNCERTAIN and FRAMES_TX, counted as the talker's media
    // thread sends: here the tick is driven by hand, with the gate it is told.
    KitPair pair{"classic"};
    (void)aaf_input_of(pair);
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    auto& talker = pair.talker->talker();
    auto* const slot = talker.slot_for(AAF_STREAM);
    EXPECT_TRUE(slot != nullptr);
    auto media_tick = [&] { talker.transmit_if_due(*slot, {}, pair.talker_transmits(), 0, {}); };
    media_tick();
    auto counters = counters_of(output);
    EXPECT_EQ(counters.counters_valid.get(), 0x0000'009BU);
    EXPECT_EQ(counters.counters[0].get(), 0U);  // not yet streaming

    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    media_tick();
    for (int i = 0; i < 10; ++i) {
        talker.count_sent(*slot, /*tu=*/i >= 8, /*mr=*/i >= 5);
    }
    counters = counters_of(output);
    EXPECT_EQ(counters.counters[0].get(), 1U);   // STREAM_START
    EXPECT_EQ(counters.counters[1].get(), 0U);   // STREAM_STOP
    EXPECT_EQ(counters.counters[3].get(), 1U);   // MEDIA_RESET: one toggle
    EXPECT_EQ(counters.counters[4].get(), 2U);   // TIMESTAMP_UNCERTAIN
    EXPECT_EQ(counters.counters[7].get(), 10U);  // FRAMES_TX

    EXPECT_EQ(streaming_command(output, atdecc::AEM_COMMAND_STOP_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    media_tick();
    counters = counters_of(output);
    EXPECT_EQ(counters.counters[0].get(), 1U);
    EXPECT_EQ(counters.counters[1].get(), 1U);
    EXPECT_EQ(counters.counters[7].get(), 10U);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}
TEST(avb_entity_kit_output_counters, a_milan_output_counts_intervals_and_starts_them_again_at_each_start)
{
    // Milan v1.3 Table 5.4: MEDIA_RESET, TIMESTAMP_UNCERTAIN and FRAMES_TX
    // count observation intervals and are reset to 0 at each start,
    // STREAM_START and STREAM_STOP each start and stop at once; GET_COUNTERS
    // answers Table 5.14's bits.
    using O = StreamOutputIntervals;
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the unbind below is timed
    (void)aaf_input_of(pair);
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    CountersWatcher const watcher{pair.talker, TALKER_ID};
    auto& talker = pair.talker->talker();
    auto* const slot = talker.slot_for(AAF_STREAM);
    EXPECT_TRUE(slot != nullptr);
    auto media_tick = [&](int const sent) {
        talker.transmit_if_due(*slot, {}, pair.talker_transmits(), 0, {});
        for (int i = 0; i < sent; ++i) {
            talker.count_sent(*slot, /*tu=*/false, /*mr=*/false);
        }
    };
    int64_t t = 1'000'000'000;
    pair.talker->end_cycle(t);

    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    media_tick(100);
    auto counters = counters_of(output);
    EXPECT_EQ(counters.counters[O::STREAM_START].get(), 1U);  // at once
    EXPECT_EQ(counters.counters[O::FRAMES_TX].get(), 0U);     // when the interval ends
    pair.talker->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    counters = counters_of(output);
    EXPECT_EQ(counters.counters_valid.get(), O::VALID);
    EXPECT_EQ(counters.counters[O::STREAM_START].get(), 1U);
    EXPECT_EQ(counters.counters[O::FRAMES_TX].get(), 1U);
    EXPECT_EQ(watcher.of(AAF_STREAM, output.type), size_t{0});  // the first end of an interval
    media_tick(100);
    pair.talker->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(counters_of(output).counters[O::FRAMES_TX].get(), 2U);
    EXPECT_EQ(watcher.of(AAF_STREAM, output.type), size_t{1});  // the second: told

    // Unbound, the listener's registration goes and the talker stops streaming.
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    pair.run(ROUNDS_PER_SECOND);
    media_tick(0);
    EXPECT_EQ(counters_of(output).counters[O::STREAM_STOP].get(), 1U);  // at once
    pair.talker->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    counters = counters_of(output);
    EXPECT_EQ(counters.counters[O::STREAM_STOP].get(), 1U);
    EXPECT_EQ(counters.counters[O::FRAMES_TX].get(), 2U);

    // Bound again: a second start, and FRAMES_TX counts from zero.
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    media_tick(100);
    pair.talker->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS);
    counters = counters_of(output);
    EXPECT_EQ(counters.counters[O::STREAM_START].get(), 2U);
    EXPECT_EQ(counters.counters[O::STREAM_STOP].get(), 1U);
    EXPECT_EQ(counters.counters[O::FRAMES_TX].get(), 1U);
    EXPECT_EQ(watcher.of(AAF_STREAM, output.type), size_t{2});  // four intervals, each with a change: told twice
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}
TEST(avb_entity_kit_output_counters, signal_presence_puts_channel_0_at_the_msb_within_the_streams_channels)
{
    // Milan v1.3 Section 5.3.7.7.1: ENTITY_SPECIFIC_9 for channels 0-31, _10 for 32-59, channel 0
    // at the MSB; bits for channels the output does not have stay 0.
    uint64_t const ends = (uint64_t{1} << 0U) | (uint64_t{1} << 31U) | (uint64_t{1} << 32U) | (uint64_t{1} << 59U);
    EXPECT_EQ(signal_presence_quadlet(ends, 0), 0x8000'0001U);
    EXPECT_EQ(signal_presence_quadlet(ends, 32), 0x8000'0010U);
    EXPECT_EQ(signal_presence_quadlet(~uint64_t{0} << 60U, 32), 0U);  // no channel past 59
    EXPECT_EQ(reported_signal_presence(~uint64_t{0}, 8), uint64_t{0xFF});
    EXPECT_EQ(reported_signal_presence(~uint64_t{0}, 64), (uint64_t{1} << 60U) - 1U);
    EXPECT_EQ(reported_signal_presence(~uint64_t{0}, 0), uint64_t{0});

    std::array<uint32_t, 32> out{};
    EXPECT_EQ(store_signal_presence(std::nullopt, 8, out), 0U);  // not reported: nothing valid
    EXPECT_EQ(store_signal_presence(ends, 8, out), (1U << 23U) | (1U << 22U));
    EXPECT_EQ(out[23], 0x8000'0000U);  // channel 0 alone of the eight
    EXPECT_EQ(out[22], 0U);
}
TEST(avb_entity_kit_output_counters, a_milan_output_answers_the_signal_presence_reported_when_asked)
{
    // Milan v1.3 Section 5.3.7.7.1: GET_COUNTERS answers the latest report, within the eight
    // channels of the stream; a change is told as any counter's is (Table 5.20).
    using O = StreamOutputIntervals;
    constexpr uint32_t presence_valid = (1U << 23U) | (1U << 22U);
    KitPair pair{"milan13"};
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    CountersWatcher const watcher{pair.talker, TALKER_ID};
    int64_t t = 1'000'000'000;
    pair.talker->end_cycle(t);
    EXPECT_EQ(counters_of(output).counters_valid.get(), O::VALID);  // not reported
    size_t const notified = watcher.of(AAF_STREAM, output.type);

    auto& talker = pair.talker->talker();
    uint64_t const channels = (uint64_t{1} << 0U) | (uint64_t{1} << 7U) | (uint64_t{1} << 8U) | (uint64_t{1} << 59U);
    EXPECT_TRUE(talker.set_signal_presence(AAF_STREAM, channels).has_value());
    auto counters = counters_of(output);  // at once, no fold between
    EXPECT_EQ(counters.counters_valid.get(), O::VALID | presence_valid);
    EXPECT_EQ(counters.counters[23].get(), 0x8100'0000U);  // channels 0 and 7; 8 and 59 dropped
    EXPECT_EQ(counters.counters[22].get(), 0U);
    pair.talker->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(watcher.of(AAF_STREAM, output.type), notified);  // the first end of an interval
    EXPECT_TRUE(talker.set_signal_presence(AAF_STREAM, uint64_t{1} << 7U).has_value());
    EXPECT_EQ(counters_of(output).counters[23].get(), 0x0100'0000U);  // the latest, between folds
    pair.talker->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(watcher.of(AAF_STREAM, output.type), notified + 1);  // the second: told once
    EXPECT_EQ(watcher.last_of(AAF_STREAM, output.type).counters[23].get(), 0x0100'0000U);

    // A channel the stream does not have is no change.
    EXPECT_TRUE(talker.set_signal_presence(AAF_STREAM, (uint64_t{1} << 7U) | (uint64_t{1} << 40U)).has_value());
    pair.talker->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    pair.talker->end_cycle(t + AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(watcher.of(AAF_STREAM, output.type), notified + 1);
    EXPECT_TRUE(pair.talker.stop(pair.now));
}
TEST(avb_entity_kit_output_counters, a_classic_output_reports_no_signal_presence)
{
    // IEEE 1722.1-2021 Table 7-158 has no signal presence: the running counts alone.
    KitPair pair{"classic"};
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    EXPECT_TRUE(pair.talker->talker().set_signal_presence(AAF_STREAM, 1).has_value());
    pair.talker->end_cycle(1'000'000'000);
    pair.talker->end_cycle(1'000'000'000 + AvbEntityKit::COUNTERS_INTERVAL_NS);
    EXPECT_EQ(counters_of(output).counters_valid.get(), stream_output_counters_valid);
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

TEST(avb_entity_kit_output_counters, an_output_marks_stream_interrupted_valid_when_configured)
{
    // IEEE 1722.1-2021 Table 7-158 bit 2 as 0 beside Milan v1.3 Table 5.14's bits: 0x9F
    // also holds the bits 0-4 that Milan before v1.3 numbered its mandatory counters.
    auto config = make_io_config(TALKER_ID, "milan13");
    config.stream_interrupted_counter = true;
    KitUnderTest kit{std::move(config)};
    bring_up(kit);
    auto const counters = counters_of(StreamOf{.kit = kit, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT});
    EXPECT_EQ(counters.counters_valid.get(), 0x0000'009FU);
    EXPECT_EQ(counters.counters[stream_output_stream_interrupted_bit].get(), 0U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

TEST(avb_entity_kit_output_counters, an_output_leaves_stream_interrupted_unmarked_by_default)
{
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    bring_up(kit);
    auto const counters = counters_of(StreamOf{.kit = kit, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT});
    EXPECT_EQ(counters.counters_valid.get(), 0x0000'009BU);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

//
// AVB_INTERFACE and CLOCK_DOMAIN counters - Milan v1.3 5.3.6.3, 5.3.11.2, 5.4.2.25
//

namespace {

constexpr uint16_t AVB_INTERFACE = atdecc::aem::DESCRIPTOR_AVB_INTERFACE;
constexpr uint16_t CLOCK_DOMAIN = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;

/// GET_COUNTERS of descriptor (@p type, @p index) of @p kit: its status and its answer.
auto entity_counters(KitUnderTest& kit, uint16_t const type, uint16_t const index) -> std::pair<uint8_t, AemCountersPayload>
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_COUNTERS, atdecc::aem::AemGetCountersCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetCountersCommandPayload const asked{.descriptor_type = type, .descriptor_index = index};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    AemCountersPayload counters{};
    span_load(counters, std::span<uint8_t const>{out}.first(AemCountersPayload::LENGTH));
    return {result.status, counters};
}

/// LINK_UP and LINK_DOWN of AVB_INTERFACE 0.
auto link_counts(KitUnderTest& kit) -> std::pair<uint32_t, uint32_t>
{
    auto const counters = entity_counters(kit, AVB_INTERFACE, 0).second;
    return {counters.counters[AvbInterfaceCounters::LINK_UP].get(), counters.counters[AvbInterfaceCounters::LINK_DOWN].get()};
}

/// LOCKED and UNLOCKED of CLOCK_DOMAIN 0.
auto lock_counts(KitUnderTest& kit) -> std::pair<uint32_t, uint32_t>
{
    auto const counters = entity_counters(kit, CLOCK_DOMAIN, 0).second;
    return {counters.counters[ClockDomainCounters::LOCKED].get(), counters.counters[ClockDomainCounters::UNLOCKED].get()};
}

/// An Announce of grandmaster @p last_octet arrives at @p kit at @p now_ns.
void announce_grandmaster(KitUnderTest& kit, uint8_t const last_octet, int64_t const now_ns)
{
    gptp::AnnounceMessage announce{};
    announce.init(1);
    announce.grandmaster_identity = gptp::ClockIdentity{Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, last_octet}};
    kit->host().net_handlers()->gptp_handler().observe_announce(now_ns, announce);
}

}  // namespace

// Milan v1.3 5.3.12: "When value is 255, the PAAD is expected to show, by some visual/audible effect (for
// example blinking some LEDs), that it is in identification mode", until the control is back at 0. With an
// LED named in the configuration, a controller's SET_CONTROL of IDENTIFY blinks it and its 0 puts it back.
TEST(avb_entity_kit_identify, a_controllers_identify_blinks_the_configured_led_and_its_end_puts_it_back)
{
    auto const dir = std::filesystem::temp_directory_path() / std::format("kit-identify-led-{}", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::ofstream{dir / "trigger"} << "none timer [mmc0] heartbeat\n";
    auto const trigger = [&dir] {
        std::ifstream in{dir / "trigger"};
        std::string line;
        std::getline(in, line);
        return line;
    };
    {
        auto config = make_io_config(LISTENER_ID, "milan13");  // the audio-io model, which has an IDENTIFY control
        config.identify_led = dir.string();
        KitUnderTest kit{config};
        bring_up(kit);
        auto& aem = kit->host().components().aem_handler;
        auto const index = aem.identify_control_index();
        EXPECT_TRUE(index.has_value());
        auto const set_identify = [&aem, &index](uint8_t const value) {
            atdecc::aem::AemControlPayloadHeader const named{
                .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index.value_or(0)};
            std::array<uint8_t, atdecc::aem::AemControlPayloadHeader::LENGTH + 1> body{};
            span_store(std::span<uint8_t>{body}, named);
            body.back() = value;
            atdecc::AemDu header{};
            header.init_command(
                atdecc::AEM_COMMAND_SET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
            header.controller_entity_id = CONTROLLER_ID;
            std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
            return aem.handle_command(header, body, out).status;
        };
        EXPECT_EQ(trigger(), std::string{"none timer [mmc0] heartbeat"});
        EXPECT_EQ(set_identify(255), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(trigger(), std::string{"timer"});
        EXPECT_EQ(set_identify(0), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(trigger(), std::string{"mmc0"});
        // Left on when the entity goes away: the LED is put back all the same. (The kernel's file names
        // the trigger in force in brackets on every read; the stand-in is told so again.)
        std::ofstream{dir / "trigger"} << "none timer [mmc0] heartbeat\n";
        EXPECT_EQ(set_identify(255), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(trigger(), std::string{"timer"});
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
    }
    EXPECT_EQ(trigger(), std::string{"mmc0"});
    std::filesystem::remove_all(dir);
}

// The tools' loop reads each interface's grandmaster as a number, 0 while it follows none: a change of it is
// a change of what the interface's time offset rests on (GptpOffsetGate).
TEST(avb_entity_kit_entity_counters, the_grandmaster_an_interface_follows_is_read_as_a_number)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    bring_up(kit);
    EXPECT_EQ(entity_grandmaster(kit->host(), 0), uint64_t{0});
    announce_grandmaster(kit, 0x0D, 1'000'000'000);
    EXPECT_EQ(entity_grandmaster(kit->host(), 0), uint64_t{0x0011'22FF'FE33'440D});
    announce_grandmaster(kit, 0x0E, 2'000'000'000);
    EXPECT_EQ(entity_grandmaster(kit->host(), 0), uint64_t{0x0011'22FF'FE33'440E});
    EXPECT_EQ(entity_grandmaster(kit->host(), 1), uint64_t{0});       // no such interface
    kit->host().net_handlers()->gptp_handler().tick(60'000'000'000);  // its Announces stop: it follows none
    EXPECT_FALSE(kit->host().net_handlers()->gptp_handler().has_grandmaster());
    EXPECT_EQ(entity_grandmaster(kit->host(), 0), uint64_t{0});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

// Milan v1.3 5.4.2.25: GET_COUNTERS "for each AVB Interface, Clock Domain, Stream Input and Stream Output of the
// currently set Configuration", with Table 5.10's and Table 5.12's counters valid.
TEST(avb_entity_kit_entity_counters, an_avb_interface_and_a_clock_domain_answer_get_counters_under_either_profile)
{
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        KitUnderTest kit{make_io_config(LISTENER_ID, profile)};
        bring_up(kit);
        auto const [interface_status, interface] = entity_counters(kit, AVB_INTERFACE, 0);
        EXPECT_EQ(interface_status, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(interface.counters_valid.get(), 0x0000'0023U);  // LINK_UP, LINK_DOWN, GPTP_GM_CHANGED
        auto const [domain_status, domain] = entity_counters(kit, CLOCK_DOMAIN, 0);
        EXPECT_EQ(domain_status, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(domain.counters_valid.get(), 0x0000'0003U);  // LOCKED, UNLOCKED
        // An interface or a domain the model does not have.
        EXPECT_EQ(entity_counters(kit, AVB_INTERFACE, 1).first, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
        EXPECT_EQ(entity_counters(kit, CLOCK_DOMAIN, 1).first, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
    }
}

// Milan v1.3 5.3.6.3: "either LINK_UP=LINK_DOWN (in this case, the link is currently down), or LINK_UP=LINK_DOWN+1
// (in this case, the link is currently up)".
TEST(avb_entity_kit_entity_counters, link_up_and_link_down_count_each_change_of_the_link_and_nothing_else)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{0, 0}));  // not up yet
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{1, 0}));
    kit->on_link_up(TimePoint{std::chrono::seconds{3}});  // a repeat: no change of the link
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{1, 0}));
    kit->on_link_down(TimePoint{std::chrono::seconds{4}});
    kit->on_link_down(TimePoint{std::chrono::seconds{5}});
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{1, 1}));
    kit->on_link_up(TimePoint{std::chrono::seconds{6}});
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{2, 1}));
    // A stop sees no link any more, and the next start's Link Up is a change again: the rule holds across it.
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{7}}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{8}}));
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{2, 2}));
    kit->on_link_up(TimePoint{std::chrono::seconds{9}});
    EXPECT_TRUE((link_counts(kit) == std::pair<uint32_t, uint32_t>{3, 2}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

// Milan v1.3 Table 5.1, GPTP_GM_CHANGED: "Number of gPTP GM changes". A grandmaster coming into force is one, the
// first included; the Announces stopping takes it away and changes no grandmaster.
TEST(avb_entity_kit_entity_counters, gptp_gm_changed_counts_each_grandmaster_that_comes_into_force)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    bring_up(kit);
    auto const changes = [&kit] {
        return entity_counters(kit, AVB_INTERFACE, 0).second.counters[AvbInterfaceCounters::GPTP_GM_CHANGED].get();
    };
    EXPECT_EQ(changes(), 0U);
    announce_grandmaster(kit, 0x01, 1'000'000'000);
    EXPECT_EQ(changes(), 1U);
    announce_grandmaster(kit, 0x01, 1'125'000'000);  // the same one again
    EXPECT_EQ(changes(), 1U);
    announce_grandmaster(kit, 0x02, 1'250'000'000);
    EXPECT_EQ(changes(), 2U);
    kit->host().net_handlers()->gptp_handler().tick(10'000'000'000);  // the Announces stopped
    EXPECT_EQ(changes(), 2U);
    announce_grandmaster(kit, 0x02, 11'000'000'000);  // back
    EXPECT_EQ(changes(), 3U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{20}}));
}

// IEEE 1722.1-2021 6.2.2.16: ADP's gptp_grandmaster_id is the primary PTP instance's grandmaster. Taken from ptp4l
// (the tools' gptp.grandmaster_source), the host's own clock announcing itself for a moment after a link change is
// neither named in ADP nor counted as a GM change (Milan v1.3 Table 5.1), and the Announces' silence loses nothing.
TEST(avb_entity_kit_entity_counters, a_grandmaster_followed_from_ptp4l_is_the_one_adp_names_and_counts)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    bring_up(kit);
    auto& announces = kit->host().net_handlers()->gptp_handler();
    announces.use_followed_grandmaster();
    auto const changes = [&kit] {
        return entity_counters(kit, AVB_INTERFACE, 0).second.counters[AvbInterfaceCounters::GPTP_GM_CHANGED].get();
    };
    auto const adp_names = [&kit] { return kit->host().components().adp_advertiser.adpdu().gptp_grandmaster_id; };
    Eui64 const followed{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x01};
    Eui64 const own_clock{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x0D};

    announce_grandmaster(kit, 0x0D, 1'000'000'000);  // its own ptp4l, master for a moment
    EXPECT_EQ(changes(), 0U);
    EXPECT_EQ(adp_names(), Eui64{});

    announces.follow_grandmaster(2'000'000'000, nanoavb::FollowedGrandmaster{.identity = gptp::ClockIdentity{followed}});
    EXPECT_EQ(changes(), 1U);
    EXPECT_EQ(adp_names(), followed);
    announce_grandmaster(kit, 0x0D, 2'500'000'000);
    EXPECT_EQ(changes(), 1U);
    EXPECT_EQ(adp_names(), followed);
    EXPECT_NE(adp_names(), own_clock);

    announces.tick(60'000'000'000);  // no Announce for a minute: ptp4l still follows it
    EXPECT_EQ(adp_names(), followed);

    announces.follow_grandmaster(61'000'000'000, nanoavb::FollowedGrandmaster{});  // ptp4l listening
    EXPECT_EQ(adp_names(), Eui64{});
    EXPECT_EQ(changes(), 1U);
    announces.follow_grandmaster(62'000'000'000, nanoavb::FollowedGrandmaster{.identity = gptp::ClockIdentity{followed}});
    EXPECT_EQ(changes(), 2U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{70}}));
}

#if defined(__linux__)

namespace {

/// A stand-in for ptp4l's management socket: a datagram socket at @p dir/ptp4l that takes requests and
/// answers the last sender, as ptp4l's uds transport does.
struct StandInPtp4l
{
    explicit StandInPtp4l(std::filesystem::path const& dir, std::string_view const name = "ptp4l")
        : path{(dir / name).string()}
        , fd{::socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0)}
    {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::memcpy(address.sun_path, path.data(), path.size());
        EXPECT_EQ(::bind(fd, reinterpret_cast<sockaddr const*>(&address), sizeof(address)), 0);
    }
    StandInPtp4l(StandInPtp4l const&) = delete;
    auto operator=(StandInPtp4l const&) -> StandInPtp4l& = delete;
    ~StandInPtp4l() { ::close(fd); }

    /// How many requests came since the last drain.
    auto drain() -> int
    {
        int requests = 0;
        while (receive_one()) {
            ++requests;
        }
        return requests;
    }

    /// One waiting request, its sender kept to answer; false when none waits. The sender is kept only
    /// from a request received: a client's autobound abstract address is as long as recvfrom says,
    /// and a failed call must leave no other length behind.
    auto receive_one() -> bool
    {
        std::array<uint8_t, 256> in{};
        sockaddr_un sender{};
        socklen_t sender_length = sizeof(sender);
        if (::recvfrom(fd, in.data(), in.size(), 0, reinterpret_cast<sockaddr*>(&sender), &sender_length) <= 0) {
            return false;
        }
        keep_sender(sender, sender_length);
        return true;
    }

    void keep_sender(sockaddr_un const& sender, socklen_t const length)
    {
        from = sender;
        from_length = length;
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
    sockaddr_un from{};
    socklen_t from_length{0};
};

}  // namespace

// The tools' gptp.grandmaster_source=ptp4l: the host asks ptp4l over its management socket which grandmaster it
// follows (its PARENT_DATA_SET), and that is the one ADP names, whatever clock the Announces on the wire name.
TEST(avb_entity_kit_ptp4l, the_grandmaster_comes_from_ptp4l_over_its_management_socket)
{
    namespace mts = ptpclient::management_test_support;
    auto const dir = std::filesystem::temp_directory_path() / std::format("kit-ptp4l-{}", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    StandInPtp4l ptp4l{dir};
    auto config = make_io_config(LISTENER_ID, "milan13");
    config.gptp_grandmaster_source = "ptp4l";
    config.gptp_ptp4l_uds = ptp4l.path;
    KitUnderTest kit{config};
    bring_up(kit);
    auto const adp_names = [&kit] { return kit->host().components().adp_advertiser.adpdu().gptp_grandmaster_id; };
    Eui64 const followed{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x76, 0x04};

    (void)kit.reactor().poll_once(0);  // the client probes ptp4l
    EXPECT_TRUE(ptp4l.drain() > 0);
    announce_grandmaster(kit, 0x0D, 1'000'000'000);  // its own ptp4l, master for a moment
    EXPECT_EQ(adp_names(), Eui64{});

    ptp4l.answer(mts::response(ptpclient::management_id::parent_data_set, mts::parent_data(followed)));
    (void)kit.reactor().poll_once(0);
    auto const* state = kit->host().ptp4l_state();
    EXPECT_TRUE((state != nullptr) && (state->status == ptpclient::PtpManagementStatus::locked));
    EXPECT_EQ(adp_names(), followed);
    announce_grandmaster(kit, 0x0D, 2'000'000'000);
    EXPECT_EQ(adp_names(), followed);

    // The kit asked for the port on its interface too: once ptp4l names it and tells its PORT_DATA_SET,
    // its peerMeanPathDelay is the propagation_delay of GET_AVB_INFO (IEEE 1722.1-2021 7.4.40.2).
    EXPECT_EQ(kit->host().avb_info(0).propagation_delay, uint32_t{0});
    ptp4l.answer(mts::response(ptpclient::management_id::port_properties_np, mts::port_properties(1, config.interface_name)));
    (void)kit.reactor().poll_once(0);
    ptp4l.answer(mts::response(ptpclient::management_id::port_data_set, mts::port_data(1, int64_t{326} << 16U)));
    (void)kit.reactor().poll_once(0);
    EXPECT_EQ(kit->host().avb_info(0).propagation_delay, uint32_t{326});

    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
    EXPECT_TRUE(kit->host().ptp4l_state() == nullptr);
    std::filesystem::remove_all(dir);
}

namespace {

/// AVB_INTERFACE 0 of @p kit as READ_DESCRIPTOR answers it (IEEE 1722.1-2021 Clauses 7.2.8, 7.4.5).
auto read_avb_interface(KitUnderTest& kit) -> atdecc::aem::DescriptorAvbInterface
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, atdecc::aem::AemReadDescriptorCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemReadDescriptorCommandPayload asked{};
    asked.descriptor_type = atdecc::aem::DESCRIPTOR_AVB_INTERFACE;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::DescriptorAvbInterface desc{};
    span_load_padded(desc, std::span<uint8_t const>{out}.subspan(atdecc::aem::AemReadDescriptorResponsePayload::LENGTH));
    return desc;
}

}  // namespace

// A host telling the kit ptp4l's facts as a bridge does (tell_gptp, followed_instance): of a ptp4l over
// two ports whose second is the AVB interface's, AVB_INTERFACE reports that port's portIdentity: ptp4l's clock_identity
// and port_number 2 (IEEE 1722.1-2021 Clause 7.2.8), not the model's.
TEST(avb_entity_kit_ptp4l, avb_interface_reports_the_port_number_of_ptp4ls_port_on_its_link)
{
    namespace mts = ptpclient::management_test_support;
    using ptpclient::management_id::default_data_set;
    using ptpclient::management_id::port_data_set;
    using ptpclient::management_id::port_properties_np;
    auto const dir = std::filesystem::temp_directory_path() / std::format("kit-ptp4l-port-{}", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    StandInPtp4l ptp4l{dir};
    auto config = make_io_config(LISTENER_ID, "milan13");
    KitUnderTest kit{config};
    kit->host().tell_gptp_from_start();
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_NE(read_avb_interface(kit).port_number.get(), uint16_t{2});  // the model's

    auto client = ptpclient::PtpManagementClient::create(
        ptpclient::PtpManagementConfig{.uds_address = ptp4l.path, .port_interface = config.interface_name},
        [&](ptpclient::PtpManagementState const& state) {
            if (avb_entity::ptp4l_report_settled(state)) {
                kit->host().tell_gptp(
                    0, 5'000'000'000, avb_entity::followed_grandmaster(state, 0), {}, avb_entity::followed_instance(state));
            }
        });
    EXPECT_TRUE(client.has_value());
    if (!client) {
        return;
    }
    auto& c = **client;
    auto two_ports = mts::default_data(128, 128);
    two_ports[3] = 2;  // numberPorts
    c.handle(mts::response(default_data_set, two_ports), 10);
    c.handle(mts::PARENT_RESPONSE, 11);
    c.handle(mts::response(port_properties_np, mts::port_properties(1, "aes67-port")), 12);
    c.handle(mts::response(port_properties_np, mts::port_properties(2, config.interface_name)), 13);
    c.handle(mts::response(port_data_set, mts::port_data(1, 0)), 14);
    c.handle(mts::response(port_data_set, mts::port_data(2, 0)), 15);

    auto const desc = read_avb_interface(kit);
    EXPECT_EQ(desc.clock_identity.to_uint64(), mts::BRIDGE.get());
    EXPECT_EQ(desc.port_number.get(), uint16_t{2});
    client->reset();
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
    std::filesystem::remove_all(dir);
}

#else

// Off Linux no management client can be made: gptp.grandmaster_source=ptp4l leaves the Announces naming it.
TEST(avb_entity_kit_ptp4l, without_a_management_client_the_announces_name_the_grandmaster)
{
    auto config = make_io_config(LISTENER_ID, "milan13");
    config.gptp_grandmaster_source = "ptp4l";
    KitUnderTest kit{config};
    bring_up(kit);
    EXPECT_TRUE(kit->host().ptp4l_state() == nullptr);
    EXPECT_TRUE(kit->host().net_handlers()->gptp_handler().grandmaster_source() == nanoavb::GrandmasterSource::announces);
    announce_grandmaster(kit, 0x01, 1'000'000'000);
    EXPECT_EQ(
        kit->host().components().adp_advertiser.adpdu().gptp_grandmaster_id,
        (Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x01}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

#endif

// Milan v1.3 5.3.11.2: LOCKED and UNLOCKED count each time the media clock gets locked or unlocked, "the definition
// of 'locked' ... left open to each manufacturer". Here the media clock is made on gPTP time: locked while a
// grandmaster is in force.
TEST(avb_entity_kit_entity_counters, the_clock_domain_is_locked_while_a_grandmaster_is_in_force)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    bring_up(kit);
    end_cycle_at(kit, 1);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{0, 0}));  // no grandmaster yet: unlocked
    announce_grandmaster(kit, 0x01, 2'000'000'000);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{0, 0}));  // counted at the end of the cycle
    end_cycle_at(kit, 2);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 0}));
    announce_grandmaster(kit, 0x02, 2'500'000'000);  // another grandmaster: the clock is still made on gPTP time
    end_cycle_at(kit, 3);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 0}));
    kit->host().net_handlers()->gptp_handler().tick(10'000'000'000);  // the Announces stopped
    end_cycle_at(kit, 10);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 1}));
    end_cycle_at(kit, 11);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 1}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{20}}));
}

// With the CRF input as the clock source in force the media clock is the CRF stream's: the domain is locked while
// that input is locked on its stream, whatever the grandmaster does.
TEST(avb_entity_kit_entity_counters, under_the_crf_clock_source_the_clock_domain_follows_the_crf_inputs_lock)
{
    KitUnderTest kit{make_config(2, "classic"), uint16_t{1}};  // the tone model: source 1 is its CRF input
    bring_up(kit);
    announce_grandmaster(kit, 0x01, 1'000'000'000);
    end_cycle_at(kit, 1);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 0}));  // the internal source: the grandmaster's
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemClockSourcePayload const crf_source{
        .descriptor_type = CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = 1};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(
        kit->host().components().aem_handler.handle_command(header, make_const_span(crf_source), out).status,
        atdecc::AEM_STATUS_SUCCESS);
    end_cycle_at(kit, 2);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 1}));  // the CRF input is not locked yet

    auto const crf = std::ranges::find(kit->listener_specs(), StreamKind::crf, [](StreamSpec const& s) { return s.format.kind; });
    EXPECT_TRUE(crf != kit->listener_specs().end());
    auto* const slot = crf != kit->listener_specs().end() ? kit->listener()->slot_for(crf->index) : nullptr;
    EXPECT_TRUE(slot != nullptr);
    if (slot == nullptr) {
        return;
    }
    // A stopped input is not synchronized (Milan v1.3 5.3.8.7): started, as a connection starts it, it may lock.
    EXPECT_EQ(
        streaming_command(StreamOf{.kit = kit, .index = crf->index}, atdecc::AEM_COMMAND_START_STREAMING),
        atdecc::AEM_STATUS_SUCCESS);
    // As the receive thread has it: AVTPDUs arriving, and the input locked at its MEDIA_LOCKED. An interval with
    // none would be an interruption.
    auto const receiving = [slot] { slot->counters.frames_rx.fetch_add(1); };
    slot->counters.is_locked.store(true);
    receiving();
    end_cycle_at(kit, 3);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{2, 1}));
    kit->host().net_handlers()->gptp_handler().tick(10'000'000'000);  // the grandmaster goes: not this clock's
    receiving();
    end_cycle_at(kit, 10);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{2, 1}));
    slot->counters.is_locked.store(false);
    end_cycle_at(kit, 11);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{2, 2}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{20}}));
}

// Under the CRF clock source, AVTPDUs whose stamps leave the input's lead window (its talker's seconds now sign-extended,
// the low 32 bits as steady as before) unlock the input, and the CLOCK_DOMAIN that counts its lock with it; the stream
// goes on, so no STREAM_INTERRUPTED, no media clock restart, and no stream output toggles mr (IEEE 1722-2025 Clause
// 4.7.4.4 asks that for a disruption).
TEST(avb_entity_kit_entity_counters, a_crf_input_outside_its_lead_window_unlocks_its_clock_domain_without_a_restart)
{
    KitUnderTest kit{make_config(2, "classic"), uint16_t{1}};  // the tone model: source 1 is its CRF input
    bring_up(kit);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemClockSourcePayload const crf_source{
        .descriptor_type = CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = 1};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(
        kit->host().components().aem_handler.handle_command(header, make_const_span(crf_source), out).status,
        atdecc::AEM_STATUS_SUCCESS);
    auto const crf = std::ranges::find(kit->listener_specs(), StreamKind::crf, [](StreamSpec const& s) { return s.format.kind; });
    EXPECT_TRUE(crf != kit->listener_specs().end());
    if (crf == kit->listener_specs().end()) {
        return;
    }
    uint16_t const index = crf->index;
    EXPECT_EQ(
        streaming_command(StreamOf{.kit = kit, .index = index}, atdecc::AEM_COMMAND_START_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    constexpr uint64_t STREAM = 0x001C'AB00'0000'0042ULL;
    constexpr uint64_t SECONDS_2_32_NS = (uint64_t{1} << 32U) * 1'000'000'000U;
    kit->listener()->set_crf_lead_window(CrfLeadWindow{.behind_ns = 100'000'000, .ahead_ns = 100'000'000});
    kit->listener()->on_listener_connected(index, Eui64{}.from_uint64(STREAM), Eui48{0x91, 0xE0, 0xF0, 0, 0x12, 0x34}, TimePoint{});
    avtp::CrfStreamOutputContext talker{
        tsn::StreamId{}.from_uint64(STREAM), avtp::CrfType::audio_sample, 48'000, avtp::CrfPull::multiply_1_0, 96, 1};
    int64_t now = 1'795'000'000'000'000'000;
    auto const send = [&kit, &talker, &now](int const count, uint64_t const early_ns) {
        for (int k = 0; k < count; ++k, now += 2'000'000) {
            std::vector<uint8_t> frame(avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE);
            avtp::CrfPdu pdu{};
            auto const data = std::span<uint8_t>{frame}.subspan(avtp::CrfPdu::HEADER_LENGTH);
            (void)talker.build_packet(pdu, data, static_cast<uint64_t>(now) + 2'000'000);
            span_store(std::span<uint8_t>{frame}.first(avtp::CrfPdu::HEADER_LENGTH), pdu);
            ieee::octlet_t first{};
            span_load(first, std::span<uint8_t const>{data});
            span_store(data, ieee::octlet_t{first.get() - early_ns});
            kit->listener()->on_stream_rx_frame(frame, now);
        }
    };
    auto const input = [&kit, index] { return entity_counters(kit, atdecc::aem::DESCRIPTOR_STREAM_INPUT, index).second; };
    auto const mr_toggles = [&kit] {
        uint32_t sum = 0;
        for (auto const& spec : kit->talker_specs()) {
            auto const* const c = kit->talker().tx_counters(spec.index);
            sum += c != nullptr ? c->mr_toggles.load() : 0U;
        }
        return sum;
    };
    send(20, 0);
    end_cycle_at(kit, 2);
    EXPECT_EQ(input().counters[MEDIA_LOCKED].get(), 1U);
    auto const locked = lock_counts(kit);
    uint32_t const toggles = mr_toggles();
    send(20, SECONDS_2_32_NS);
    end_cycle_at(kit, 3);
    EXPECT_EQ(input().counters[MEDIA_UNLOCKED].get(), 1U);
    EXPECT_EQ(input().counters[STREAM_INTERRUPTED].get(), 0U);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{locked.first, locked.second + 1}));
    EXPECT_EQ(mr_toggles(), toggles);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{20}}));
}

// With the AM824 input's clock source in force the media clock is the AM824 talker's: the domain is locked while
// that input is locked on its stream, whatever the grandmaster does, as under a CRF input's.
TEST(avb_entity_kit_entity_counters, under_the_am824_input_clock_source_the_clock_domain_follows_that_inputs_lock)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "classic"), uint16_t{2}};  // the dual model: source 1 is its AM824 input
    EXPECT_TRUE(kit->am824_clock_source() == std::optional<uint16_t>{1});
    bring_up(kit);
    announce_grandmaster(kit, 0x01, 1'000'000'000);
    end_cycle_at(kit, 1);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 0}));  // the internal source: the grandmaster's
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemClockSourcePayload const am824_source{
        .descriptor_type = CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = 1};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(
        kit->host().components().aem_handler.handle_command(header, make_const_span(am824_source), out).status,
        atdecc::AEM_STATUS_SUCCESS);
    end_cycle_at(kit, 2);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{1, 1}));  // the AM824 input is not locked yet

    auto* const slot = kit->listener()->slot_for(0);
    EXPECT_TRUE((slot != nullptr) && slot->am824.has_value());
    if (slot == nullptr) {
        return;
    }
    EXPECT_EQ(streaming_command(StreamOf{.kit = kit, .index = 0}, atdecc::AEM_COMMAND_START_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    auto const receiving = [slot] { slot->counters.frames_rx.fetch_add(1); };
    slot->counters.is_locked.store(true);
    receiving();
    end_cycle_at(kit, 3);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{2, 1}));
    kit->host().net_handlers()->gptp_handler().tick(10'000'000'000);  // the grandmaster goes: not this clock's
    receiving();
    end_cycle_at(kit, 10);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{2, 1}));
    slot->counters.is_locked.store(false);
    end_cycle_at(kit, 11);
    EXPECT_TRUE((lock_counts(kit) == std::pair<uint32_t, uint32_t>{2, 2}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{20}}));
}

// Milan v1.3 Table 5.20: a GET_COUNTERS notification when a counter is updated, one a second per descriptor at most.
TEST(avb_entity_kit_entity_counters, a_change_of_the_interface_or_domain_counters_is_notified_under_milan_once_a_second)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    bring_up(kit);
    CountersWatcher watcher{kit};
    int64_t t = 1'000'000'000;
    kit->end_cycle(t);  // the first look starts the interval
    kit->on_link_down(TimePoint{std::chrono::seconds{2}});
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    announce_grandmaster(kit, 0x01, t);
    for (int i = 0; i < 20; ++i) {
        kit->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    }
    EXPECT_EQ(watcher.of(0, AVB_INTERFACE), 1U);  // three changes, one notification
    EXPECT_EQ(watcher.last_of(0, AVB_INTERFACE).counters[AvbInterfaceCounters::LINK_UP].get(), 2U);
    EXPECT_EQ(watcher.of(0, CLOCK_DOMAIN), 1U);
    EXPECT_EQ(watcher.last_of(0, CLOCK_DOMAIN).counters[ClockDomainCounters::LOCKED].get(), 1U);
    // A change of the link alone is told too.
    kit->on_link_down(TimePoint{std::chrono::seconds{20}});
    for (int i = 0; i < 4; ++i) {
        kit->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    }
    EXPECT_EQ(watcher.of(0, AVB_INTERFACE), 2U);
    EXPECT_EQ(watcher.last_of(0, AVB_INTERFACE).counters[AvbInterfaceCounters::LINK_DOWN].get(), 2U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{30}}));

    // IEEE 1722.1 asks for no counter notification, as for the stream counters.
    KitUnderTest classic{make_io_config(LISTENER_ID, "classic")};
    bring_up(classic);
    CountersWatcher quiet{classic};
    classic->end_cycle(t = 1'000'000'000);
    classic->on_link_down(TimePoint{std::chrono::seconds{2}});
    for (int i = 0; i < 20; ++i) {
        classic->end_cycle(t += AvbEntityKit::COUNTERS_INTERVAL_NS);
    }
    EXPECT_EQ(quiet.of(0, AVB_INTERFACE), 0U);
    EXPECT_TRUE(classic.stop(TimePoint{std::chrono::seconds{30}}));
}

//
// AVTP tu - IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2 and Annex B.1.1
//

TEST(avb_entity_kit_tu, the_talker_follows_the_announced_grandmaster_whatever_the_callbacks)
{
    // A start knows no grandmaster: tu. One announced opens the 0.25 s window, after an
    // integrator replaced the gPTP callbacks whole, as the tools do; the receipt timeout sets tu again.
    KitPair pair{"classic"};
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    auto& talker = pair.talker->talker();
    auto* const slot = talker.slot_for(AAF_STREAM);
    EXPECT_TRUE(slot != nullptr);
    constexpr int64_t LATER_NS = 1'000'000'000;  // past the window
    constexpr auto CYCLE = realtime::MonotonicRawClock::time_point{std::chrono::seconds{500}};
    // A media wake @p ahead_ns after CYCLE: the kit is asked about the stream, which tells the
    // talker the wake's instant, and the AVTPDU takes its tu at it, as transmit_* stores and counts.
    auto send = [&](int64_t const ahead_ns) {
        (void)pair.talker->talker_should_transmit(AAF_STREAM, CYCLE + std::chrono::nanoseconds{ahead_ns});
        talker.count_sent(*slot, talker.wake_timestamp_uncertain(), false);
    };
    send(0);
    send(LATER_NS);

    // The reactor cycle the Announce arrives in, as the loop tells it: the window opens there.
    pair.talker->tell_cycle_time(2'000'000'000, CYCLE);
    auto& announces = pair.talker->host().net_handlers()->gptp_handler();
    announces.set_callbacks(nanoavb::GptpAnnounceCallbacks{});
    gptp::AnnounceMessage announce{};
    announce.init(1);
    announce.grandmaster_identity = gptp::ClockIdentity{Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55}};
    announces.observe_announce(2'000'000'000, announce);
    send(0);
    send(LATER_NS);
    send(LATER_NS);
    auto counters = counters_of(output);
    EXPECT_EQ(counters.counters[4].get(), 3U);  // TIMESTAMP_UNCERTAIN: none, none, the window
    EXPECT_EQ(counters.counters[7].get(), 5U);  // FRAMES_TX

    announces.tick(10'000'000'000);  // the Announces stopped
    send(LATER_NS);
    counters = counters_of(output);
    EXPECT_EQ(counters.counters[4].get(), 4U);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

//
// AVTP mr - IEEE 1722-2016 Clause 4.4.4.3
//

TEST(avb_entity_kit_mr, another_clock_source_toggles_mr_on_the_domains_outputs_as_media_reset)
{
    KitPair pair{"classic"};
    StreamOf const output{.kit = pair.talker, .index = AAF_STREAM, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    auto& talker = pair.talker->talker();
    auto* const slot = talker.slot_for(AAF_STREAM);
    EXPECT_TRUE(slot != nullptr);
    auto send = [&](int const count) {  // what transmit_* stores and counts
        for (int i = 0; i < count; ++i) {
            talker.count_sent(*slot, false, talker.next_mr(*slot));
        }
    };
    auto set_clock_source = [&](uint16_t const source) {
        atdecc::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
        header.controller_entity_id = CONTROLLER_ID;
        atdecc::aem::AemClockSourcePayload const asked{
            .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = source};
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        return pair.talker->host().components().aem_handler.handle_command(header, make_const_span(asked), out).status;
    };
    send(2);
    EXPECT_EQ(set_clock_source(1), atdecc::AEM_STATUS_SUCCESS);
    send(TalkerStreams::MR_HOLD_PDUS);
    EXPECT_EQ(set_clock_source(1), atdecc::AEM_STATUS_SUCCESS);  // the source in force: no restart
    send(TalkerStreams::MR_HOLD_PDUS);
    auto const counters = counters_of(output);
    EXPECT_EQ(counters.counters[3].get(), 1U);                                       // MEDIA_RESET
    EXPECT_EQ(counters.counters[7].get(), 2U + (2U * TalkerStreams::MR_HOLD_PDUS));  // FRAMES_TX
    EXPECT_TRUE(slot->mr);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

//
// GET_STREAM_INFO of a Milan stream input (Milan v1.3 5.4.2.10.1, Table 5.8)
// and the notifications of its changes (Table 5.20).
//

namespace {

namespace info_flag = atdecc::aem::stream_info_flags;
constexpr uint32_t INFO_BOUND = info_flag::FAST_CONNECT | info_flag::SAVED_STATE | info_flag::CONNECTED;
constexpr uint32_t INFO_SETTLED = info_flag::STREAM_ID_VALID | info_flag::STREAM_DEST_MAC_VALID | info_flag::STREAM_VLAN_ID_VALID;
constexpr Eui64 ABSENT_TALKER{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x7E};

/// GET_STREAM_INFO of @p stream, as a controller reads it.
auto stream_info_of(StreamOf const stream) -> atdecc::aem::AemStreamInfoPayload
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, atdecc::aem::AemGetStreamInfoCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetStreamInfoCommandPayload const asked{.descriptor_type = stream.type, .descriptor_index = stream.index};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = stream.kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemStreamInfoPayload info{};
    span_load(info, std::span<uint8_t const>{out}.first(atdecc::aem::AemStreamInfoPayload::LENGTH));
    return info;
}

/// A controller registered for a kit's notifications: the GET_STREAM_INFO ones it is sent for
/// the streams of one descriptor type, the stream inputs unless told otherwise.
struct StreamInfoWatcher
{
    std::vector<atdecc::aem::AemStreamInfoPayload> notified{};
    uint16_t type{atdecc::aem::DESCRIPTOR_STREAM_INPUT};

    explicit StreamInfoWatcher(
        KitUnderTest& kit, Eui64 const& entity = LISTENER_ID, uint16_t const of_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT)
        : type{of_type}
    {
        auto& aem = kit->host().components().aem_handler;
        aem.set_send_response([this](Eui48 const&, std::span<uint8_t const> const frame) {
            note(frame);
            return true;
        });
        atdecc::AemDu reg{};
        reg.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
        reg.target_entity_id = entity;
        reg.controller_entity_id = OTHER_CONTROLLER_ID;
        std::array<uint8_t, atdecc::AemDu::LENGTH> frame{};
        span_store(frame, reg);
        (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x99}, frame, entity);
    }
    StreamInfoWatcher(StreamInfoWatcher const&) = delete;
    auto operator=(StreamInfoWatcher const&) -> StreamInfoWatcher& = delete;

    void note(std::span<uint8_t const> const frame)
    {
        atdecc::AemDu header{};
        span_load(header, frame);
        if ((!header.is_unsolicited()) || (header.command_code() != atdecc::AEM_COMMAND_GET_STREAM_INFO)) {
            return;
        }
        atdecc::aem::AemStreamInfoPayload body{};
        span_load(body, frame.subspan(atdecc::AemDu::LENGTH).first(atdecc::aem::AemStreamInfoPayload::LENGTH));
        if (body.descriptor_type.get() == type) {
            notified.push_back(body);
        }
    }

    /// The flags of the last notification, the format's bit left out; 0 with none.
    [[nodiscard]] auto last_flags() const -> uint32_t
    {
        return notified.empty() ? 0U : notified.back().flags.get() & ~info_flag::STREAM_FORMAT_VALID;
    }
};

/// The listener kit's cycle ends at the pair's time: what changed since the last one is told.
void end_cycle(KitPair& pair)
{
    pair.listener->end_cycle(ns_of(pair.now));
}

}  // namespace

TEST(avb_entity_kit_stream_info, a_milan_stream_input_reads_as_table_5_8_has_it_from_unbound_to_registered)
{
    KitPair pair{"milan13"};
    auto const input = aaf_input_of(pair);

    // Not bound: the format, and nothing else.
    auto info = stream_info_of(input);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID);
    EXPECT_EQ(info.stream_id, Eui64{});

    // Bound to a talker that is not there: bound, never settled.
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, ABSENT_TALKER, pair.source, LISTENER_ID, pair.sink));
    info = stream_info_of(input);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID | INFO_BOUND | info_flag::NOT_REGISTERING_SRP);
    EXPECT_EQ(info.stream_id, Eui64{});
    EXPECT_EQ(info.stream_dest_mac, Eui48{});
    EXPECT_EQ(info.stream_vlan_id.get(), 0);

    // Bound to the pair's talker, which answers the probe: settled, its Talker attribute not yet registered.
    pair.bind();
    auto const source = pair.talker->host().components().talker_stream(pair.source);
    info = stream_info_of(input);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID | INFO_BOUND | INFO_SETTLED | info_flag::NOT_REGISTERING_SRP);
    EXPECT_EQ(info.stream_id, source->stream_id);
    EXPECT_EQ(info.stream_dest_mac, source->stream_dest_mac);
    EXPECT_EQ(info.stream_vlan_id.get(), source->stream_vlan_id);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 0U);

    // MSRP runs: the matching Talker Advertise is registered, and its latency is the talker's.
    pair.run(2 * ROUNDS_PER_SECOND);
    info = stream_info_of(input);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID | INFO_BOUND | INFO_SETTLED | info_flag::MSRP_ACC_LAT_VALID);
    // What the pair's talker declares: its port's latency, and no bridge between the two adds to it.
    auto const declared = pair.talker->make_talker_srp_info(pair.talker.talker_specs()[pair.source]);
    EXPECT_NE(declared.accumulated_latency, 0U);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), declared.accumulated_latency);
    EXPECT_EQ(info.msrp_failure_code.get(), 0);

    // Stopped, then unbound.
    EXPECT_EQ(streaming_command(input, atdecc::AEM_COMMAND_STOP_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE((stream_info_of(input).flags.get() & info_flag::STREAMING_WAIT) != 0);
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    info = stream_info_of(input);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID);
    EXPECT_EQ(info.stream_id, Eui64{});
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 0U);
}

// set_on_upstream_max_transit_time(), set before start: a Milan sink that settles has its talker's offset read and
// reported (unknown here: the fixture's ATDECC socket sends nothing); one that unsettles is reported unknown, and one
// that settles again is read again
TEST(avb_entity_kit_stream_info, a_settled_sink_s_talker_offset_is_read_through_the_kit)
{
    std::vector<std::pair<uint16_t, std::optional<uint64_t>>> reports;
    KitPair pair{"milan13", make_io_config(LISTENER_ID, "milan13"), [&reports](KitUnderTest& listener, KitUnderTest&) {
                     listener->set_on_upstream_max_transit_time(
                         [&reports](uint16_t const index, std::optional<uint64_t> const ns) { reports.emplace_back(index, ns); });
                 }};
    talker_advertises(pair, 1);  // discovered: the reader has the talker's MAC
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE((!reports.empty()) && (reports.front().first == pair.sink) && (!reports.front().second.has_value()));
    size_t const settled = reports.size();
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    EXPECT_TRUE((reports.size() == (settled + 1)) && (reports.back().first == pair.sink) && (!reports.back().second.has_value()));

    pair.bind();  // settled again: read again
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE((reports.size() > (settled + 1)) && (reports.back().first == pair.sink));
    size_t const again = reports.size();
    EXPECT_TRUE(pair.listener->read_upstream_max_transit_time(pair.sink));  // the owner's read on the running binding
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE((reports.size() > again) && (reports.back().first == pair.sink));
    EXPECT_FALSE(pair.listener->read_upstream_max_transit_time(uint16_t{60}));        // no such sink
    EXPECT_FALSE(pair.listener->upstream_transit_source_for(pair.sink).has_value());  // unknown: from neither command
}

TEST(avb_entity_kit_stream_info, each_change_of_a_milan_stream_input_is_told_once_at_the_end_of_its_cycle)
{
    KitPair pair{"milan13"};
    auto const input = aaf_input_of(pair);
    StreamInfoWatcher watcher{pair.listener};
    end_cycle(pair);  // the first look only looks
    end_cycle(pair);
    EXPECT_TRUE(watcher.notified.empty());

    // Bound and settled inside one cycle: one notification, of the state at its end.
    pair.bind();
    EXPECT_TRUE(watcher.notified.empty());
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);
    EXPECT_EQ(watcher.notified.back().descriptor_index.get(), input.index);
    EXPECT_EQ(watcher.last_flags(), INFO_BOUND | INFO_SETTLED | info_flag::NOT_REGISTERING_SRP);
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);

    // The Talker attribute registers: its registration state changed.
    pair.run(2 * ROUNDS_PER_SECOND);
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 2U);
    EXPECT_EQ(watcher.last_flags(), INFO_BOUND | INFO_SETTLED | info_flag::MSRP_ACC_LAT_VALID);

    // STOP_STREAMING is told as it is answered, and not a second time at the end of the cycle.
    EXPECT_EQ(streaming_command(input, atdecc::AEM_COMMAND_STOP_STREAMING), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(watcher.notified.size(), 3U);
    EXPECT_TRUE((watcher.last_flags() & info_flag::STREAMING_WAIT) != 0);
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 3U);

    // Unbound: connected state, stream ID, address, VLAN and registration all go in one notification.
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    end_cycle(pair);
    EXPECT_EQ(watcher.last_flags(), 0U);
    EXPECT_EQ(watcher.notified.back().stream_id, Eui64{});
    auto const told = watcher.notified.size();
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), told);
}

TEST(avb_entity_kit_stream_info, a_format_change_alone_is_not_told_as_stream_info)
{
    KitPair pair{"milan13"};
    auto const input = unmapped_aaf_input_of(pair);
    StreamInfoWatcher watcher{pair.listener};
    end_cycle(pair);
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_SUCCESS);
    end_cycle(pair);
    EXPECT_TRUE(watcher.notified.empty());
}

// IEEE 1722.1-2021 7.5.2: "An unsolicited notification is generated when the ATDECC Entity internally, either through
// a front panel interface or its normal operation, updates an object in a similar way to one of the above commands",
// SET_STREAM_INFO among them. A connection made or lost changes what GET_STREAM_INFO of the input answers.
TEST(avb_entity_kit_stream_info, each_change_of_a_classic_stream_input_is_told_once_at_the_end_of_its_cycle)
{
    KitPair pair{"classic"};
    auto const input = aaf_input_of(pair);
    StreamInfoWatcher watcher{pair.listener};
    end_cycle(pair);  // the first look only looks
    end_cycle(pair);
    EXPECT_TRUE(watcher.notified.empty());

    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    EXPECT_TRUE(watcher.notified.empty());  // nothing is told before the cycle ends
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);
    EXPECT_EQ(watcher.notified.back().descriptor_index.get(), input.index);
    uint32_t const connected = watcher.last_flags();
    EXPECT_TRUE(((connected & info_flag::CONNECTED) != 0) && ((connected & info_flag::STREAM_ID_VALID) != 0));
    EXPECT_TRUE(watcher.notified.back().stream_id != Eui64{});
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);  // told once

    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
    pair.run(ROUNDS_PER_SECOND);
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 2U);
    EXPECT_EQ(watcher.last_flags() & info_flag::CONNECTED, 0U);
    end_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 2U);
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

//
// GET_STREAM_INFO of a stream output - Milan v1.3 5.4.2.10.2, Table 5.9, Table 5.20
//

namespace {

/// What Table 5.9 marks valid for a stream output at any time: its id, address, VLAN and latency.
constexpr uint32_t OUTPUT_KNOWN =
    info_flag::STREAM_ID_VALID | info_flag::STREAM_DEST_MAC_VALID | info_flag::STREAM_VLAN_ID_VALID | info_flag::MSRP_ACC_LAT_VALID;

/// The AAF output of the talker kit of a pair, with the pair's bind aimed at it.
auto aaf_output_of(KitPair& pair) -> StreamOf
{
    (void)aaf_input_of(pair);
    return StreamOf{.kit = pair.talker, .index = pair.source, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
}

/// The controller unbinds the pair's input.
void unbind(KitPair& pair)
{
    pair.controller_sends(
        controller_command(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, TALKER_ID, pair.source, LISTENER_ID, pair.sink));
}

/// The talker kit's cycle ends at the pair's time.
void end_talker_cycle(KitPair& pair)
{
    pair.talker->end_cycle(ns_of(pair.now));
}

}  // namespace

TEST(avb_entity_kit_stream_info, a_milan_stream_output_reads_as_table_5_9_has_it_from_undeclared_to_connected)
{
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the test times the departure of a Listener attribute
    auto const output = aaf_output_of(pair);
    auto const source = pair.talker->host().components().talker_stream(pair.source);
    auto const declared = pair.talker->make_talker_srp_info(pair.talker.talker_specs()[pair.source]);

    // No listener wants the stream, so nothing is declared (4.3.3.1). The stream's own
    // parameters are known all the same, and the latency it will declare.
    auto info = stream_info_of(output);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN);
    EXPECT_EQ(info.stream_id, source->stream_id);
    EXPECT_EQ(info.stream_dest_mac, source->stream_dest_mac);
    EXPECT_EQ(info.stream_vlan_id.get(), source->stream_vlan_id);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), declared.accumulated_latency);

    // A listener probed: the Talker Advertise is declared, and no Listener attribute registered yet.
    pair.bind();
    info = stream_info_of(output);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN | info_flag::NOT_REGISTERING_SRP);

    // MSRP runs: the listener's Listener Ready is registered.
    pair.run(2 * ROUNDS_PER_SECOND);
    info = stream_info_of(output);
    EXPECT_EQ(info.flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN | info_flag::CONNECTED);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), declared.accumulated_latency);
    // The entity declares no Talker Failed: no failure is ever marked valid.
    EXPECT_EQ(info.msrp_failure_code.get(), 0);
    EXPECT_EQ(info.msrp_failure_bridge_id, Eui64{});

    // Unbound: the Listener attribute goes, the Talker Advertise stays while the probe is recent.
    unbind(pair);
    pair.run(ROUNDS_PER_SECOND);
    EXPECT_EQ(stream_info_of(output).flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN | info_flag::NOT_REGISTERING_SRP);

    // Fifteen seconds after the last probe nobody wants the stream: nothing is declared.
    pair.run(16 * ROUNDS_PER_SECOND);
    EXPECT_EQ(stream_info_of(output).flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN);
}

TEST(avb_entity_kit_stream_info, each_change_of_a_milan_stream_output_is_told_once_at_the_end_of_its_cycle)
{
    KitPair pair{"milan13"};
    pair.no_leave_alls();  // the test times the departure of a Listener attribute
    auto const output = aaf_output_of(pair);
    StreamInfoWatcher watcher{pair.talker, TALKER_ID, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    end_talker_cycle(pair);  // the first look only looks
    end_talker_cycle(pair);
    EXPECT_TRUE(watcher.notified.empty());

    // Table 5.20, "MSRP Talker attribute declaration state (Stream Output only)".
    pair.bind();
    EXPECT_TRUE(watcher.notified.empty());
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);
    EXPECT_EQ(watcher.notified.back().descriptor_index.get(), output.index);
    EXPECT_EQ(watcher.last_flags(), OUTPUT_KNOWN | info_flag::NOT_REGISTERING_SRP);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);

    // "MSRP Listener attribute registration state (Stream Output only)".
    pair.run(2 * ROUNDS_PER_SECOND);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 2U);
    EXPECT_EQ(watcher.last_flags(), OUTPUT_KNOWN | info_flag::CONNECTED);

    // The Listener attribute withdrawn, then the declaration: one notification each.
    unbind(pair);
    pair.run(ROUNDS_PER_SECOND);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 3U);
    EXPECT_EQ(watcher.last_flags(), OUTPUT_KNOWN | info_flag::NOT_REGISTERING_SRP);
    pair.run(16 * ROUNDS_PER_SECOND);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 4U);
    EXPECT_EQ(watcher.last_flags(), OUTPUT_KNOWN);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 4U);
}

TEST(avb_entity_kit_stream_info, a_classic_stream_output_keeps_its_ieee_flags_and_tells_each_change_of_them)
{
    KitPair pair{"classic"};
    auto const output = aaf_output_of(pair);
    StreamInfoWatcher watcher{pair.talker, TALKER_ID, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    end_talker_cycle(pair);  // the first look only looks
    end_talker_cycle(pair);
    EXPECT_TRUE(watcher.notified.empty());
    // IEEE 1722.1-2021 7.5.2: "An unsolicited notification is generated when the ATDECC Entity internally ... or its
    // normal operation, updates an object in a similar way to one of the above commands." A connection is one.
    pair.bind();
    pair.run(2 * ROUNDS_PER_SECOND);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);
    EXPECT_EQ(watcher.notified.back().descriptor_index.get(), output.index);
    EXPECT_EQ(watcher.last_flags(), OUTPUT_KNOWN | info_flag::CONNECTED);
    end_talker_cycle(pair);
    EXPECT_EQ(watcher.notified.size(), 1U);  // told once
    // Table 7-145: CONNECTED is the ACMP connection, and no flag is made of MSRP.
    uint32_t const flags = stream_info_of(output).flags.get();
    EXPECT_EQ(flags, info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN | info_flag::CONNECTED);
    // The 48 octets of IEEE 1722.1-2013 carry the presentation time offset in the latency field.
    EXPECT_EQ(stream_info_of(output).msrp_accumulated_latency.get(), pair.talker->presentation_offset_ns(output.index));
}

TEST(avb_entity_kit_stream_info, an_output_that_answers_in_84_octets_reports_the_latency_it_declares_whatever_its_acmp)
{
    // IEEE 1722.1-2021 7.4.16.2: in its layout the field "is the value that is being advertised by the Talker
    // itself". The layout decides, not the connection management: here IEEE 1722.1's, answering in 84 octets.
    KitPair pair{"classic"};
    auto const output = aaf_output_of(pair);
    pair.talker->host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
    EXPECT_NE(pair.talker->talker_accumulated_latency_ns(), pair.talker->presentation_offset_ns(output.index));
    EXPECT_EQ(stream_info_of(output).msrp_accumulated_latency.get(), pair.talker->talker_accumulated_latency_ns());
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

// Milan v1.3 Table 5.9 requires STREAM_DEST_MAC_VALID only while a Talker Advertise or Talker Failed is declared, and
// leaves the field undefined otherwise. An output that declares nothing and has lost its MAAP block clears the flag
// until a block is defended again; the address it reports stays the one it had.
TEST(avb_entity_kit_stream_info, a_milan_output_that_lost_its_block_marks_no_address_valid_until_one_is_defended)
{
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    port.defend(std::chrono::nanoseconds{std::chrono::seconds{2}}.count());
    EXPECT_TRUE(kit->maap().ready());
    StreamOf const output{.kit = kit, .index = kit.talker_specs().front().index, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    auto const defended = stream_info_of(output);
    EXPECT_EQ(defended.flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN);

    port.lose(std::chrono::nanoseconds{std::chrono::seconds{20}}.count());
    EXPECT_FALSE(kit->maap().ready());
    auto const lost = stream_info_of(output);
    EXPECT_EQ(lost.flags.get(), info_flag::STREAM_FORMAT_VALID | (OUTPUT_KNOWN & ~info_flag::STREAM_DEST_MAC_VALID));
    EXPECT_EQ(lost.stream_dest_mac, defended.stream_dest_mac);

    port.defend(std::chrono::nanoseconds{std::chrono::seconds{21}}.count());
    EXPECT_TRUE(kit->maap().ready());
    auto const again = stream_info_of(output);
    EXPECT_EQ(again.flags.get(), info_flag::STREAM_FORMAT_VALID | OUTPUT_KNOWN);
    EXPECT_EQ(again.stream_dest_mac, kit->host().components().talker_stream(output.index)->stream_dest_mac);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{40}}));
}

//
// Clock sources: which the entity runs, and the one chosen kept across a
// restart (Milan v1.3 5.3.11.1). The model is examples/crf-generator.json.
//

namespace {

constexpr uint16_t LOCAL_SOURCE = 0;
constexpr uint16_t GPTP_SOURCE = 1;
constexpr uint16_t SYSTEM_SOURCE = 2;
constexpr uint16_t PTP_SOURCE = 3;

/// The configuration of a kit over the CRF generator model, with the state directory @p state.
auto crf_generator_config(std::string state_dir = {}) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "classic");
    config.descriptor_storage_blob =
        load_file(statusbar::test::functional_test_data(__FILE__, "testdata/entity_crf_generator.bin"));
    config.state_dir = std::move(state_dir);
    return config;
}

/// A state directory of this process's own, removed with the object.
struct OwnStateDir
{
    std::filesystem::path state{
        std::filesystem::temp_directory_path() / ("statusbar_clock_sources_test_" + std::to_string(::getpid()))};

    OwnStateDir()
    {
        std::filesystem::remove_all(state);
        std::filesystem::create_directories(state);
    }
    OwnStateDir(OwnStateDir const&) = delete;
    auto operator=(OwnStateDir const&) -> OwnStateDir& = delete;
    ~OwnStateDir() { std::filesystem::remove_all(state); }

    /// The file a kit of crf_generator_config() saves its clock sources in.
    [[nodiscard]] auto file() const -> std::filesystem::path
    {
        return state / entity_state_dir_name(crf_generator_config().entity_id) / entity_state_file::CLOCK_SOURCES;
    }

    /// Put @p text where an earlier run would have saved its clock sources.
    void save(std::string_view const text) const
    {
        std::filesystem::create_directories(file().parent_path());
        std::ofstream{file(), std::ios::binary} << text;
    }

    [[nodiscard]] auto saved() const -> std::string
    {
        std::ifstream in(file(), std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
};

/// SET_CLOCK_SOURCE of clock domain 0 to @p source, as a controller asks it; the status answered.
auto ask_clock_source(KitUnderTest& kit, uint16_t const source) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemClockSourcePayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = source};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out).status;
}

/// The clock source GET_CLOCK_SOURCE reports for clock domain 0.
auto reported_clock_source(KitUnderTest& kit) -> uint16_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_CLOCK_SOURCE, atdecc::aem::AemGetClockSourceCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetClockSourceCommandPayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemClockSourcePayload answered{};
    span_load(answered, std::span<uint8_t const>{out}.first(atdecc::aem::AemClockSourcePayload::LENGTH));
    return answered.clock_source_index.get();
}

constexpr TimePoint CLOCK_TEST_START{std::chrono::seconds{1}};

}  // namespace

TEST(avb_entity_kit_clock_source, the_kit_knows_what_each_clock_source_of_the_model_is)
{
    KitUnderTest kit{crf_generator_config()};
    EXPECT_TRUE(kit->clock_source_kind(LOCAL_SOURCE) == ClockSourceKind::Internal);
    EXPECT_TRUE(kit->clock_source_kind(GPTP_SOURCE) == ClockSourceKind::Gptp);
    EXPECT_TRUE(kit->clock_source_kind(SYSTEM_SOURCE) == ClockSourceKind::External);
    EXPECT_TRUE(kit->clock_source_kind(PTP_SOURCE) == ClockSourceKind::External);
    EXPECT_FALSE(kit->clock_source_kind(4).has_value());
    EXPECT_TRUE(kit->clock_source_runs(LOCAL_SOURCE));
    EXPECT_TRUE(kit->clock_source_runs(GPTP_SOURCE));
    EXPECT_FALSE(kit->clock_source_runs(SYSTEM_SOURCE));
    EXPECT_FALSE(kit->clock_source_runs(PTP_SOURCE));
}
TEST(avb_entity_kit_clock_source, a_source_nothing_can_follow_is_refused_not_supported_and_the_source_in_force_stays)
{
    KitUnderTest kit{crf_generator_config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_EQ(ask_clock_source(kit, GPTP_SOURCE), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit->active_clock_source_kind() == ClockSourceKind::Gptp);

    // IEEE 1722.1-2021 7.4.23: the response carries the old value when the command fails.
    for (uint16_t const refused : {SYSTEM_SOURCE, PTP_SOURCE}) {
        EXPECT_EQ(ask_clock_source(kit, refused), atdecc::AEM_STATUS_NOT_SUPPORTED);
        EXPECT_EQ(reported_clock_source(kit), GPTP_SOURCE);
        EXPECT_EQ(kit->active_clock_source(), GPTP_SOURCE);
    }
    // A source that is not of the clock domain's list is another matter.
    EXPECT_EQ(ask_clock_source(kit, 4), atdecc::AEM_STATUS_BAD_ARGUMENTS);

    EXPECT_EQ(ask_clock_source(kit, LOCAL_SOURCE), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(reported_clock_source(kit), LOCAL_SOURCE);
    EXPECT_TRUE(kit->active_clock_source_kind() == ClockSourceKind::Internal);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}
TEST(avb_entity_kit_clock_source, a_source_the_entity_names_by_its_symbol_is_taken)
{
    KitUnderTest kit{crf_generator_config()};
    kit->run_clock_source("system_clock");
    kit->run_clock_source("no_such_symbol");  // the blob has none: nothing bound
    kit->run_clock_source("crf_out");         // a stream output's symbol is no clock source
    EXPECT_TRUE(kit->clock_source_runs(SYSTEM_SOURCE));
    EXPECT_FALSE(kit->clock_source_runs(PTP_SOURCE));
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));

    EXPECT_EQ(ask_clock_source(kit, SYSTEM_SOURCE), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(reported_clock_source(kit), SYSTEM_SOURCE);
    EXPECT_TRUE(kit->active_clock_source_kind() == ClockSourceKind::External);
    EXPECT_EQ(ask_clock_source(kit, PTP_SOURCE), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(reported_clock_source(kit), SYSTEM_SOURCE);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}
TEST(avb_entity_kit_clock_source, the_chosen_source_is_saved_and_in_force_again_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    {
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_FALSE(std::filesystem::exists(dir.file()));  // nothing chosen, nothing saved
        EXPECT_EQ(ask_clock_source(kit, GPTP_SOURCE), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(dir.saved(), std::string{"statusbar-clock-sources v1\ndomain 0 1\n"});
        // A refused source saves nothing.
        EXPECT_EQ(ask_clock_source(kit, PTP_SOURCE), atdecc::AEM_STATUS_NOT_SUPPORTED);
        EXPECT_EQ(dir.saved(), std::string{"statusbar-clock-sources v1\ndomain 0 1\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    // Another process: the fixture builds its kit on source 0 until the start restores the saved one.
    KitUnderTest again{crf_generator_config(dir.state.string())};
    EXPECT_EQ(again->active_clock_source(), LOCAL_SOURCE);
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_EQ(again->active_clock_source(), GPTP_SOURCE);
    EXPECT_TRUE(again->active_clock_source_kind() == ClockSourceKind::Gptp);
    EXPECT_EQ(reported_clock_source(again), GPTP_SOURCE);

    // And the next choice replaces the saved one.
    EXPECT_EQ(ask_clock_source(again, LOCAL_SOURCE), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(dir.saved(), std::string{"statusbar-clock-sources v1\ndomain 0 0\n"});
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}
TEST(avb_entity_kit_clock_source, a_saved_source_the_entity_names_is_restored_and_one_nothing_follows_is_not)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    dir.save("statusbar-clock-sources v1\ndomain 0 2\n");
    {
        // Nothing follows the system time here: the model's authored source, gPTP, stays reported.
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(kit->active_clock_source(), LOCAL_SOURCE);  // as the fixture built it
        EXPECT_EQ(reported_clock_source(kit), GPTP_SOURCE);
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest follows{crf_generator_config(dir.state.string())};
    follows->run_clock_source("system_clock");
    EXPECT_TRUE(follows.start(CLOCK_TEST_START));
    EXPECT_EQ(follows->active_clock_source(), SYSTEM_SOURCE);
    EXPECT_EQ(reported_clock_source(follows), SYSTEM_SOURCE);
    EXPECT_TRUE(follows.stop(CLOCK_TEST_START));
}

//
// The value of a CONTROL the entity keeps is saved, no more than once a second, and is the control's again
// after a restart (AvbEntityKit::keep_control_value)
//

namespace {

/// CONTROL 3 and CONTROL 4 of examples/audio-tones-aaf.json: tone 1's frequency (20 to 20000 Hz, 1000 in the
/// model) and its gain, each one LINEAR_FLOAT value. CONTROL 1 is the temperatures and CONTROL 2 the usage
/// of the CPUs, each a read-only ARRAY_INT16 control whose items are tenths: two items and four.
constexpr uint16_t TONE_FREQUENCY = 3;
constexpr uint16_t TONE_GAIN = 4;
constexpr uint16_t TEMPERATURES = 1;
constexpr uint16_t CPU_USAGE = 2;
constexpr std::string_view TONE_FREQUENCY_SYMBOL{"tone_1_frequency_hz"};

auto tones_config(std::string state_dir) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "classic");
    config.descriptor_storage_blob =
        load_file(statusbar::test::functional_test_data(__FILE__, "testdata/entity_audio_tones_aaf.bin"));
    config.state_dir = std::move(state_dir);
    return config;
}

/// A state directory of this process's own for the control values, removed with the object.
struct ControlValuesDir
{
    std::filesystem::path state{
        std::filesystem::temp_directory_path() / ("statusbar_control_values_test_" + std::to_string(::getpid()))};

    ControlValuesDir()
    {
        std::filesystem::remove_all(state);
        std::filesystem::create_directories(state);
    }
    ControlValuesDir(ControlValuesDir const&) = delete;
    auto operator=(ControlValuesDir const&) -> ControlValuesDir& = delete;
    ~ControlValuesDir() { std::filesystem::remove_all(state); }

    [[nodiscard]] auto file() const -> std::filesystem::path
    {
        return state / entity_state_dir_name(tones_config({}).entity_id) / entity_state_file::CONTROL_VALUES;
    }
    void save(std::string_view const text) const
    {
        std::filesystem::create_directories(file().parent_path());
        std::ofstream{file(), std::ios::binary} << text;
    }
    [[nodiscard]] auto saved() const -> std::string
    {
        std::ifstream in(file(), std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
};

/// A SET_CONTROL of CONTROL @p index to the one float @p value, as a controller asks it; the status answered.
auto set_float_control(KitUnderTest& kit, uint16_t const index, float const value) -> uint8_t
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH + sizeof(float), 0);
    span_store(std::span<uint8_t>{body}, payload);
    span_store(
        std::span<uint8_t>{body}.subspan(atdecc::aem::AemControlPayloadHeader::LENGTH),
        ieee::quadlet_t{std::bit_cast<uint32_t>(value)});
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return kit->host().components().aem_handler.handle_command(header, body, out).status;
}

/// The one float a GET_CONTROL of CONTROL @p index answers; 0 when it answers anything else.
auto get_float_control(KitUnderTest& kit, uint16_t const index) -> float
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH, 0);
    span_store(std::span<uint8_t>{body}, payload);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const response = kit->host().components().aem_handler.handle_command(header, body, out);
    auto const values = std::span<uint8_t const>{out}.first(response.size).subspan(atdecc::aem::AemControlPayloadHeader::LENGTH);
    ieee::quadlet_t raw{};
    if (values.size() != sizeof(float)) {
        return 0.0F;
    }
    span_load(raw, values);
    return std::bit_cast<float>(raw.get());
}

/// A frequency the model's control allows and KeepingKit's handler refuses.
constexpr float REFUSED_HZ = 666.0F;

/// A kit of the tones model that keeps tone 1's frequency, and says what its handler was last handed.
struct KeepingKit
{
    KitUnderTest kit;
    float handed{0.0F};

    explicit KeepingKit(std::string state_dir)
        : kit{tones_config(std::move(state_dir))}
    {
        kit->on_control_symbol(symbol_code(TONE_FREQUENCY_SYMBOL), [this](std::span<uint8_t const> const value) -> uint8_t {
            ieee::quadlet_t raw{};
            span_load(raw, value);
            handed = std::bit_cast<float>(raw.get());
            return handed == REFUSED_HZ ? atdecc::AEM_STATUS_BAD_ARGUMENTS : atdecc::AEM_STATUS_SUCCESS;
        });
        kit->keep_control_value(symbol_code(TONE_FREQUENCY_SYMBOL));
    }
};

constexpr int64_t CONTROL_TEST_NS = 5'000'000'000;
constexpr int64_t CONTROL_TEST_MS = 1'000'000;
constexpr int64_t CONTROL_TEST_SECOND = 1'000'000'000;
constexpr std::string_view SAVED_440{"statusbar-control-values v1\ncontrol 3 43dc0000\n"};
constexpr std::string_view SAVED_442{"statusbar-control-values v1\ncontrol 3 43dd0000\n"};
constexpr std::string_view SAVED_443{"statusbar-control-values v1\ncontrol 3 43dd8000\n"};

}  // namespace

TEST(avb_entity_kit_control_values, a_kept_controls_value_is_saved_at_the_end_of_the_cycle_it_was_set_in)
{
    SKIP_WITHOUT_STATE_STORE();
    ControlValuesDir const dir;
    KeepingKit keeping{dir.state.string()};
    auto& kit = keeping.kit;
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_FALSE(std::filesystem::exists(dir.file()));  // nothing set, nothing saved

    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 440.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(keeping.handed, 440.0F);
    EXPECT_FALSE(std::filesystem::exists(dir.file()));  // the command saves nothing itself
    kit->end_cycle(CONTROL_TEST_NS + (10 * CONTROL_TEST_MS));
    EXPECT_EQ(dir.saved(), std::string{SAVED_440});

    // A control the entity does not keep is set and not saved; a value refused saves nothing, be it by
    // the model's range or by the control's handler.
    EXPECT_EQ(set_float_control(kit, TONE_GAIN, -6.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 5.0F), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, REFUSED_HZ), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(get_float_control(kit, TONE_FREQUENCY), 440.0F);
    std::filesystem::remove(dir.file());
    kit->end_cycle(CONTROL_TEST_NS + (5 * CONTROL_TEST_SECOND));
    EXPECT_FALSE(std::filesystem::exists(dir.file()));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    EXPECT_FALSE(std::filesystem::exists(dir.file()));  // nothing waited at the stop
}

TEST(avb_entity_kit_control_values, values_set_within_a_second_of_a_save_are_saved_once_when_the_second_is_over)
{
    SKIP_WITHOUT_STATE_STORE();
    ControlValuesDir const dir;
    KeepingKit keeping{dir.state.string()};
    auto& kit = keeping.kit;
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 440.0F), atdecc::AEM_STATUS_SUCCESS);
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_EQ(dir.saved(), std::string{SAVED_440});

    // A value every 10 ms, as a moving slider gives them: none is written until a second after the save.
    int writes = 0;
    for (int64_t ms = 10; ms < 1000; ms += 10) {
        EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 441.0F + static_cast<float>(ms)), atdecc::AEM_STATUS_SUCCESS);
        kit->end_cycle(CONTROL_TEST_NS + (ms * CONTROL_TEST_MS));
        writes += dir.saved() == SAVED_440 ? 0 : 1;
    }
    EXPECT_EQ(writes, 0);
    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 442.0F), atdecc::AEM_STATUS_SUCCESS);
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND - 1);
    EXPECT_EQ(dir.saved(), std::string{SAVED_440});
    // The second is over: the last value set is the one saved, with no further command.
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND);
    EXPECT_EQ(dir.saved(), std::string{SAVED_442});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_control_values, a_value_that_waits_at_a_stop_is_saved_and_is_the_controls_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    ControlValuesDir const dir;
    {
        KeepingKit keeping{dir.state.string()};
        auto& kit = keeping.kit;
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 440.0F), atdecc::AEM_STATUS_SUCCESS);
        kit->end_cycle(CONTROL_TEST_NS);
        EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 443.0F), atdecc::AEM_STATUS_SUCCESS);
        kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_MS);
        EXPECT_EQ(dir.saved(), std::string{SAVED_440});  // held back by the pacer
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
        EXPECT_EQ(dir.saved(), std::string{SAVED_443});  // a stop is not
    }
    // Another process: the model's 1000 Hz until the start puts the saved value back, through the handler.
    KeepingKit again{dir.state.string()};
    EXPECT_EQ(get_float_control(again.kit, TONE_FREQUENCY), 1000.0F);
    EXPECT_TRUE(again.kit.start(CLOCK_TEST_START));
    EXPECT_EQ(again.handed, 443.0F);
    EXPECT_EQ(get_float_control(again.kit, TONE_FREQUENCY), 443.0F);
    // Putting it back was no change: nothing is written again.
    std::filesystem::remove(dir.file());
    again.kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_FALSE(std::filesystem::exists(dir.file()));
    EXPECT_TRUE(again.kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_control_values, a_saved_value_is_put_back_only_where_the_entity_keeps_it_and_the_model_takes_it)
{
    ControlValuesDir const dir;
    // 5 Hz, below the control's range, for the kept control; -6 dBFS for one nobody keeps.
    dir.save("statusbar-control-values v1\ncontrol 3 40a00000\ncontrol 4 c0c00000\n");
    {
        KeepingKit keeping{dir.state.string()};
        EXPECT_TRUE(keeping.kit.start(CLOCK_TEST_START));
        EXPECT_EQ(keeping.handed, 0.0F);
        EXPECT_EQ(get_float_control(keeping.kit, TONE_FREQUENCY), 1000.0F);
        EXPECT_EQ(get_float_control(keeping.kit, TONE_GAIN), -20.0F);
        EXPECT_TRUE(keeping.kit.stop(CLOCK_TEST_START));
    }
    // A file that is not one: the model's values, and the kit starts.
    dir.save("statusbar-control-values v1\ncontrol 3 zz\n");
    KeepingKit corrupt{dir.state.string()};
    EXPECT_TRUE(corrupt.kit.start(CLOCK_TEST_START));
    EXPECT_EQ(get_float_control(corrupt.kit, TONE_FREQUENCY), 1000.0F);
    EXPECT_TRUE(corrupt.kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_control_values, with_no_state_directory_a_kept_control_is_set_and_nothing_is_saved)
{
    ControlValuesDir const dir;
    KeepingKit keeping{std::string{}};
    auto& kit = keeping.kit;
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 440.0F), atdecc::AEM_STATUS_SUCCESS);
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_EQ(get_float_control(kit, TONE_FREQUENCY), 440.0F);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    EXPECT_TRUE(std::filesystem::is_empty(dir.state));
}

//
// The host's own readings as read-only CONTROLs (avb_entity_host_sensors.hpp)
//

namespace {

/// Files of this process's own that stand for the host's sensors, removed with the object.
struct SensorFiles
{
    std::filesystem::path dir{
        std::filesystem::temp_directory_path() / ("statusbar_host_sensors_test_" + std::to_string(::getpid()))};

    SensorFiles()
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir / "hwmon");
    }
    SensorFiles(SensorFiles const&) = delete;
    auto operator=(SensorFiles const&) -> SensorFiles& = delete;
    ~SensorFiles() { std::filesystem::remove_all(dir); }

    /// The hardware monitor numbered @p number, named @p name, holding @p text for its temperature.
    void monitor(int const number, std::string_view const name, std::string_view const text) const
    {
        auto const at = dir / "hwmon" / ("hwmon" + std::to_string(number));
        std::filesystem::create_directories(at);
        std::ofstream{at / "name", std::ios::binary} << name << "\n";
        std::ofstream{at / "temp1_input", std::ios::binary} << text;
    }
    /// The processor's sensor and the I/O controller's, as a Raspberry Pi 5 numbers and names them.
    void soc(std::string_view const text) const { monitor(0, "cpu_thermal", text); }
    void rp1(std::string_view const text) const { monitor(1, "rp1_adc", text); }
    void cpu_times(std::string_view const text) const { std::ofstream{dir / "stat", std::ios::binary} << text; }

    /// The tones model, its sensors read from these files.
    [[nodiscard]] auto config(std::string_view const profile = "classic") const -> AvbEntityAudioIOConfig
    {
        auto config = tones_config({});
        config.atdecc_profile = std::string{profile};
        config.sensors_hwmon = (dir / "hwmon").string();
        config.sensors_cpu_times = (dir / "stat").string();
        return config;
    }
};

/// The items of a reading: whole numbers, tenths of a kelvin or of a percent in the tones model.
using Items = std::vector<int16_t>;

/// The INT16 items of @p values, one after another as a control's values are carried.
auto items_of(std::span<uint8_t const> values) -> Items
{
    Items items{};
    for (; values.size() >= sizeof(int16_t); values = values.subspan(sizeof(int16_t))) {
        ieee::doublet_t raw{};
        span_load(raw, values);
        items.push_back(static_cast<int16_t>(raw.get()));
    }
    return items;
}

/// The octets @p items are carried as.
auto octets_of(Items const& items) -> std::vector<uint8_t>
{
    std::vector<uint8_t> octets(items.size() * sizeof(int16_t), 0);
    for (size_t i = 0; i < items.size(); ++i) {
        span_store(
            std::span<uint8_t>{octets}.subspan(i * sizeof(int16_t), sizeof(int16_t)),
            ieee::doublet_t{static_cast<uint16_t>(items[i])});
    }
    return octets;
}

/// Every item a GET_CONTROL of CONTROL @p index answers: the items of an array control.
auto get_items(KitUnderTest& kit, uint16_t const index) -> Items
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH, 0);
    span_store(std::span<uint8_t>{body}, payload);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const response = kit->host().components().aem_handler.handle_command(header, body, out);
    return items_of(std::span<uint8_t const>{out}.first(response.size).subspan(atdecc::aem::AemControlPayloadHeader::LENGTH));
}

/// A SET_CONTROL of CONTROL @p index to @p values, as a controller asks it; the status answered.
auto set_items(KitUnderTest& kit, uint16_t const index, Items const& values) -> uint8_t
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH, 0);
    span_store(std::span<uint8_t>{body}, payload);
    std::ranges::copy(octets_of(values), std::back_inserter(body));
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return kit->host().components().aem_handler.handle_command(header, body, out).status;
}

/// The control_value_type READ_DESCRIPTOR serves for CONTROL @p index, with its r and u bits; 0 when
/// the descriptor is not read.
auto served_value_type(KitUnderTest& kit, uint16_t const index) -> uint16_t
{
    atdecc::aem::AemReadDescriptorCommandPayload asked{};
    asked.descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL;
    asked.descriptor_index = index;
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, atdecc::AemDu::AEM_DATA_LENGTH + sizeof(asked));
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const r = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    constexpr size_t field = 4 + offsetof(atdecc::aem::DescriptorControl, control_value_type);
    if ((r.status != atdecc::AEM_STATUS_SUCCESS) || (r.size < (field + 2))) {
        return 0;
    }
    ieee::doublet_t raw{};
    span_load(raw, std::span<uint8_t const>{out}.subspan(field, 2));
    return raw.get();
}

/// What the tones model authors for each reading: a read-only array of INT16. With the u bit, as an
/// entity that could not read one of the items serves it.
constexpr uint16_t KNOWN_READING = atdecc::aem::CONTROL_VALUE_TYPE_READONLY_FLAG | atdecc::aem::CONTROL_ARRAY_INT16;
constexpr uint16_t UNKNOWN_READING = KNOWN_READING | atdecc::aem::CONTROL_VALUE_TYPE_UNKNOWN_FLAG;

/// A controller registered for a kit's notifications: the unsolicited control responses it is sent.
struct ControlWatcher
{
    struct Notice
    {
        uint16_t command{0};
        uint16_t control{0};
        Items values{};
        auto operator==(Notice const&) const noexcept -> bool = default;
    };
    std::vector<Notice> notified{};

    explicit ControlWatcher(KitUnderTest& kit)
    {
        auto& aem = kit->host().components().aem_handler;
        aem.set_send_response([this](Eui48 const&, std::span<uint8_t const> const frame) {
            take(frame);
            return true;
        });
        atdecc::AemDu reg{};
        reg.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
        reg.target_entity_id = tones_config({}).entity_id;
        reg.controller_entity_id = OTHER_CONTROLLER_ID;
        std::array<uint8_t, atdecc::AemDu::LENGTH> frame{};
        span_store(frame, reg);
        (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x99}, frame, reg.target_entity_id);
    }

    void take(std::span<uint8_t const> const frame)
    {
        atdecc::AemDu header{};
        span_load(header, frame);
        bool const of_a_control = (header.command_code() == atdecc::AEM_COMMAND_GET_CONTROL) ||
            (header.command_code() == atdecc::AEM_COMMAND_SET_CONTROL);
        auto const body = frame.subspan(atdecc::AemDu::LENGTH);
        if ((!header.is_unsolicited()) || (!of_a_control) || (body.size() < atdecc::aem::AemControlPayloadHeader::LENGTH)) {
            return;
        }
        atdecc::aem::AemControlPayloadHeader control{};
        span_load(control, body);
        notified.push_back(
            {.command = header.command_code(),
             .control = control.descriptor_index.get(),
             .values = items_of(body.subspan(atdecc::aem::AemControlPayloadHeader::LENGTH))});
    }
};

/// 45.678 and 47.123 degrees Celsius as the kit shows them, in tenths of a kelvin: the processor's
/// readings in these tests, 318.8 K and 320.3 K. 51.234 is the I/O controller's, 324.4 K.
constexpr int16_t KELVIN_45_678 = 3188;
constexpr int16_t KELVIN_47_123 = 3203;
constexpr int16_t KELVIN_51_234 = 3244;

/// The tones model's own value of each item of its temperature control, 323.1 K: what an item
/// nothing was read for still holds.
constexpr int16_t MODEL_KELVIN = 3231;

/// /proc/stat lines of four CPUs: @p busy and @p idle time of each, in that order.
auto stat_of(std::array<std::array<uint64_t, 2>, 4> const& cpus) -> std::string
{
    std::string text{"cpu  0 0 0 0 0 0 0 0 0 0\n"};
    for (size_t cpu = 0; cpu < cpus.size(); ++cpu) {
        text += "cpu" + std::to_string(cpu) + " " + std::to_string(cpus[cpu][0]) + " 0 0 " + std::to_string(cpus[cpu][1]) +
            " 0 0 0 0 0 0\n";
    }
    return text + "intr 1 2 3\n";
}

}  // namespace

// The temperatures are one read-only TEMPERATURE control in kelvin (IEEE 1722.1-2021 7.3.5.13) of an array
// value type (7.3.6.2.3): an item for the processor's sensor and one for the I/O controller's. The kit
// reads the sensors once a second, and tells the registered controllers a reading that changed with one
// unsolicited GET_CONTROL response that carries every item (7.5.2: "If the object, such as a CONTROL, is
// read only then the GET version of the response is sent").
TEST(avb_entity_kit_host_sensors, the_temperatures_are_read_each_second_and_told_once_when_any_changed)
{
    SKIP_WITHOUT_HOST_SENSORS();
    using Notice = ControlWatcher::Notice;
    SensorFiles const files;
    files.soc("45678\n");
    files.rp1("51234\n");
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    // Nothing is read before the first cycle: each item has the model's value, and the descriptor is
    // as the model has it.
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{MODEL_KELVIN, MODEL_KELVIN}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), KNOWN_READING);

    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_45_678, KELVIN_51_234}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), KNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    EXPECT_TRUE(watcher.notified.back() == (Notice{atdecc::AEM_COMMAND_GET_CONTROL, TEMPERATURES, {KELVIN_45_678, KELVIN_51_234}}));

    // One sensor moves, and is not looked at until a second after the reading before. The notice of it
    // carries the other's item too.
    files.soc("47123\n");
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND - 1);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_45_678, KELVIN_51_234}));
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_47_123, KELVIN_51_234}));
    EXPECT_EQ(watcher.notified.size(), size_t{2});
    EXPECT_TRUE(watcher.notified.back() == (Notice{atdecc::AEM_COMMAND_GET_CONTROL, TEMPERATURES, {KELVIN_47_123, KELVIN_51_234}}));

    // Readings that are the ones before are told to nobody, and neither is one that moved by less than a tenth.
    kit->end_cycle(CONTROL_TEST_NS + (2 * CONTROL_TEST_SECOND));
    files.soc("47149\n");
    kit->end_cycle(CONTROL_TEST_NS + (3 * CONTROL_TEST_SECOND));
    EXPECT_EQ(watcher.notified.size(), size_t{2});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_host_sensors, the_time_between_two_readings_is_the_configurations)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;
    files.soc("45678\n");
    auto config = files.config();
    config.sensors_period_ms = 250;
    KitUnderTest kit{std::move(config)};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    kit->end_cycle(CONTROL_TEST_NS);
    files.soc("47123\n");
    kit->end_cycle(CONTROL_TEST_NS + (249 * CONTROL_TEST_MS));
    EXPECT_EQ(get_items(kit, TEMPERATURES).front(), KELVIN_45_678);
    kit->end_cycle(CONTROL_TEST_NS + (250 * CONTROL_TEST_MS));
    EXPECT_EQ(get_items(kit, TEMPERATURES).front(), KELVIN_47_123);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// A monitor is found by the name it gives itself: the number of its directory is the kernel's to choose,
// and is another after the next boot. The items are in the order the configuration names the sensors.
TEST(avb_entity_kit_host_sensors, a_sensor_is_found_by_its_monitors_name_and_shown_in_the_configurations_order)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;
    files.monitor(0, "rpi_volt", "1\n");
    files.monitor(3, "rp1_adc", "51234\n");
    files.monitor(7, "cpu_thermal", "45678\n");
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_45_678, KELVIN_51_234}));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));

    auto turned = files.config();
    turned.sensors_temperatures = " rp1_adc , cpu_thermal ";
    KitUnderTest other{std::move(turned)};
    EXPECT_TRUE(other.start(CLOCK_TEST_START));
    other->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(get_items(other, TEMPERATURES) == (Items{KELVIN_51_234, KELVIN_45_678}));
    EXPECT_TRUE(other.stop(CLOCK_TEST_START));
}

// The model says how many items the control has and the configuration which sensors there are. Fewer
// sensors than items leaves the last items as they were, and the control marked as not known, since
// nothing reads them; more sensors than items shows the first, and every item is read.
TEST(avb_entity_kit_host_sensors, the_items_shown_are_as_many_as_the_model_and_the_configuration_both_have)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;
    files.soc("45678\n");
    files.rp1("51234\n");
    files.monitor(2, "third", "47123\n");
    auto one = files.config();
    one.sensors_temperatures = "rp1_adc";
    KitUnderTest kit{std::move(one)};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_51_234, MODEL_KELVIN}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), UNKNOWN_READING);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));

    auto three = files.config();
    three.sensors_temperatures = "third,,cpu_thermal";
    KitUnderTest other{std::move(three)};
    EXPECT_TRUE(other.start(CLOCK_TEST_START));
    other->end_cycle(CONTROL_TEST_NS);
    // The name left empty is an item nothing is read for; the third name has no item.
    EXPECT_TRUE(get_items(other, TEMPERATURES) == (Items{KELVIN_47_123, MODEL_KELVIN}));
    EXPECT_EQ(served_value_type(other, TEMPERATURES), UNKNOWN_READING);
    EXPECT_TRUE(other.stop(CLOCK_TEST_START));

    auto more = files.config();
    more.sensors_temperatures = "third,rp1_adc,cpu_thermal";
    KitUnderTest first_two{std::move(more)};
    EXPECT_TRUE(first_two.start(CLOCK_TEST_START));
    first_two->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(get_items(first_two, TEMPERATURES) == (Items{KELVIN_47_123, KELVIN_51_234}));
    EXPECT_EQ(served_value_type(first_two, TEMPERATURES), KNOWN_READING);
    EXPECT_TRUE(first_two.stop(CLOCK_TEST_START));
}

// How busy the CPUs are is one read-only control in tenths of a percent, an item for each CPU: the share
// of the time since the reading before that the CPU was not idle. The first reading has none before it:
// it shows nothing, and the control says its values are not known yet. A reading in which any CPU's
// figure changed is told once, with every item.
TEST(avb_entity_kit_host_sensors, each_cpus_usage_is_its_busy_share_of_the_time_since_the_reading_before)
{
    SKIP_WITHOUT_HOST_SENSORS();
    using Notice = ControlWatcher::Notice;
    SensorFiles const files;
    files.cpu_times(stat_of({{{200, 800}, {0, 1000}, {500, 500}, {7, 7}}}));
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(watcher.notified.empty());
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{0, 0, 0, 0}));
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);

    // A second on: CPU 1 was busy for 50 of 100, CPU 2 for none, CPU 3 for all, CPU 4 for 1 of 3,
    // which is 33.3 to a tenth. Every item is measured now.
    files.cpu_times(stat_of({{{250, 850}, {0, 1100}, {600, 500}, {8, 9}}}));
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND);
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{500, 0, 1000, 333}));
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), KNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    EXPECT_TRUE(watcher.notified.back() == (Notice{atdecc::AEM_COMMAND_GET_CONTROL, CPU_USAGE, {500, 0, 1000, 333}}));

    // The figure is of the last second alone: idle since, CPU 1 is at 0, whatever it did before. No
    // time passed on CPU 3 and CPU 4, so there is no share of it to measure: they show the figure
    // they had, and the control says not all of its values are known.
    files.cpu_times(stat_of({{{250, 950}, {100, 1100}, {600, 500}, {8, 9}}}));
    kit->end_cycle(CONTROL_TEST_NS + (2 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{0, 1000, 1000, 333}));
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{2});

    // Nothing moved in the next second on any CPU: nobody is told.
    kit->end_cycle(CONTROL_TEST_NS + (3 * CONTROL_TEST_SECOND));
    EXPECT_EQ(watcher.notified.size(), size_t{2});

    // Time passes on every CPU again: all four are measured, and known.
    files.cpu_times(stat_of({{{250, 1050}, {100, 1200}, {700, 500}, {9, 9}}}));
    kit->end_cycle(CONTROL_TEST_NS + (4 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{0, 0, 1000, 1000}));
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), KNOWN_READING);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// The model has an item for each of four CPUs. A host with two has nothing behind the other two items:
// they stay as the model has them, the two that are there are measured and told as they change, and the
// control says its values are not all known for as long as that is so.
TEST(avb_entity_kit_host_sensors, an_item_with_no_cpu_behind_it_leaves_the_usage_marked_not_known)
{
    SKIP_WITHOUT_HOST_SENSORS();
    using Notice = ControlWatcher::Notice;
    SensorFiles const files;
    files.cpu_times("cpu  0 0 0 0 0 0 0 0 0 0\ncpu0 200 0 0 800 0 0 0 0 0 0\ncpu1 0 0 0 1000 0 0 0 0 0 0\n");
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);

    files.cpu_times("cpu  0 0 0 0 0 0 0 0 0 0\ncpu0 250 0 0 850 0 0 0 0 0 0\ncpu1 25 0 0 1075 0 0 0 0 0 0\n");
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND);
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{500, 250, 0, 0}));
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    EXPECT_TRUE(watcher.notified.back() == (Notice{atdecc::AEM_COMMAND_GET_CONTROL, CPU_USAGE, {500, 250, 0, 0}}));

    files.cpu_times("cpu  0 0 0 0 0 0 0 0 0 0\ncpu0 250 0 0 950 0 0 0 0 0 0\ncpu1 125 0 0 1075 0 0 0 0 0 0\n");
    kit->end_cycle(CONTROL_TEST_NS + (2 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{0, 1000, 0, 0}));
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{2});
    // The temperature control is its own: both of its sensors are missing here too.
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), UNKNOWN_READING);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// IEEE 1722.1-2021 Table 7-126, NOT_SUPPORTED: "trying to set the value of a read only control". The
// response carries the value in force, and nobody is told of a change there was not.
TEST(avb_entity_kit_host_sensors, a_reading_is_not_a_controllers_to_set)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;
    files.soc("45678\n");
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    kit->end_cycle(CONTROL_TEST_NS);
    ControlWatcher watcher{kit};
    EXPECT_EQ(set_items(kit, TEMPERATURES, {3000, 3000}), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(set_items(kit, CPU_USAGE, {500, 500, 500, 500}), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_45_678, MODEL_KELVIN}));
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{0, 0, 0, 0}));
    EXPECT_TRUE(watcher.notified.empty());
    // A control a controller may set is set as before.
    EXPECT_EQ(set_float_control(kit, TONE_FREQUENCY, 440.0F), atdecc::AEM_STATUS_SUCCESS);

    // The refusal is of a controller's command. An entity still puts values in a read-only control of
    // its own as it puts them in any control, which a proxy that mirrors a device's meters relies on:
    // as many as the control has items, and no other number.
    auto const local = [&kit](Items const& values) {
        std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH, 0);
        span_store(
            std::span<uint8_t>{body},
            atdecc::aem::AemControlPayloadHeader{
                .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = TEMPERATURES});
        std::ranges::copy(octets_of(values), std::back_inserter(body));
        return kit->host().components().aem_handler.apply_local_descriptor_value(atdecc::AEM_COMMAND_SET_CONTROL, body);
    };
    EXPECT_EQ(local({2731, 2800}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{2731, 2800}));
    EXPECT_EQ(local({2731}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(local({2731, 2800, 2900}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{2731, 2800}));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// IEEE 1722.1-2021 7.3.5.13: the current value "may be beyond the range specified by minimum and maximum
// ... an ATDECC Controller interprets this as a signal that there is a problem with the temperature". So
// a reading above the model's 358.1 K is shown, where a SET_CONTROL of it to a control would be refused:
// 91 degrees Celsius is 364.15 K, and 3642 tenths.
TEST(avb_entity_kit_host_sensors, a_reading_beyond_the_controls_range_is_shown)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;
    files.rp1("91000\n");
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{MODEL_KELVIN, 3642}));
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// Milan v1.3 5.3.4.1 keeps a locked entity's state from being changed by other than the controller that
// locked it. A reading is no such change: the entity goes on measuring, and telling, while it is locked.
TEST(avb_entity_kit_host_sensors, a_locked_entity_goes_on_measuring)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;
    files.soc("45678\n");
    KitUnderTest kit{files.config("milan13")};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    atdecc::AemDu lock{};
    lock.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, atdecc::aem::AemLockEntityPayload::LENGTH);
    lock.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemLockEntityPayload const asked{};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto& aem = kit->host().components().aem_handler;
    EXPECT_EQ(aem.handle_command(lock, make_const_span(asked), out).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(aem.is_locked());
    // What the lock does hold back: a change the entity makes of its own.
    EXPECT_EQ(aem.set_local_identify(true), atdecc::AEM_STATUS_ENTITY_LOCKED);

    kit->end_cycle(CONTROL_TEST_NS);
    EXPECT_EQ(get_items(kit, TEMPERATURES).front(), KELVIN_45_678);
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// IEEE 1722.1-2021 7.3.6.1: the u bit of control_value_type says the "Control value stated in this
// descriptor is not known or does not yet exist". An item the entity could not read keeps the number it
// had, with no number set aside to mean "not known": the control's descriptor is served with the bit
// set while any item of the latest reading was not read, and without it once every one was. A
// GET_CONTROL carries values alone, so the bit is in READ_DESCRIPTOR; the values that do change are
// told as before, and nothing is told of the bit.
TEST(avb_entity_kit_host_sensors, a_reading_with_an_item_that_was_not_read_is_marked_not_known)
{
    SKIP_WITHOUT_HOST_SENSORS();
    SensorFiles const files;  // and no monitor in it
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    // Before anything is read the descriptors are the model's, which authors no u bit.
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), KNOWN_READING);
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), KNOWN_READING);

    kit->end_cycle(CONTROL_TEST_NS);
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND);
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{MODEL_KELVIN, MODEL_KELVIN}));
    EXPECT_TRUE(get_items(kit, CPU_USAGE) == (Items{0, 0, 0, 0}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), UNKNOWN_READING);
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);
    EXPECT_TRUE(watcher.notified.empty());

    // One sensor of the two: its item is shown, the other's stays, and the control is still not
    // known. A monitor whose file holds no temperature is the same as none, and is read again when
    // it has one: then both are read, and the control is known.
    files.rp1("51234\n");
    files.soc("warm\n");
    kit->end_cycle(CONTROL_TEST_NS + (2 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{MODEL_KELVIN, KELVIN_51_234}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), UNKNOWN_READING);
    files.soc("45678\n");
    kit->end_cycle(CONTROL_TEST_NS + (3 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_45_678, KELVIN_51_234}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), KNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{2});

    // A sensor that goes away leaves the last reading of it where it is, and the control not known
    // again. No value changed, so nobody is told: a controller finds the bit when it reads the
    // descriptor. The usage control, with no file to read, has been not known throughout.
    std::filesystem::remove_all(files.dir / "hwmon" / "hwmon1");
    kit->end_cycle(CONTROL_TEST_NS + (4 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_45_678, KELVIN_51_234}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), UNKNOWN_READING);
    EXPECT_EQ(served_value_type(kit, CPU_USAGE), UNKNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{2});
    // The other item goes on being read and told while its neighbour is missing.
    files.soc("47123\n");
    kit->end_cycle(CONTROL_TEST_NS + (5 * CONTROL_TEST_SECOND));
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{KELVIN_47_123, KELVIN_51_234}));
    EXPECT_EQ(served_value_type(kit, TEMPERATURES), UNKNOWN_READING);
    EXPECT_EQ(watcher.notified.size(), size_t{3});
    // A control the entity measures nothing of is served as its model has it.
    EXPECT_EQ(served_value_type(kit, TONE_FREQUENCY), uint16_t{atdecc::aem::CONTROL_LINEAR_FLOAT});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// The code is a menu and the model the selection. An entity publishes a reading of its own by the
// control's symbol: taken for a read-only control, as many values as it has items, and for nothing else.
TEST(avb_entity_kit_host_sensors, an_entity_publishes_a_reading_by_its_controls_symbol)
{
    SensorFiles const files;
    KitUnderTest kit{files.config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    ControlWatcher watcher{kit};
    auto const value = octets_of({3005, 3015});
    auto const tone = octets_of({3005});

    EXPECT_TRUE(kit->publish_control_value(symbol_code("temperature_k"), value));
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{3005, 3015}));
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    // The same values again are taken, and are no news.
    EXPECT_TRUE(kit->publish_control_value(symbol_code("temperature_k"), value));
    EXPECT_EQ(watcher.notified.size(), size_t{1});

    // Not as many values as the control has items; a control a controller sets; a symbol the model lacks;
    // one that is no control.
    EXPECT_FALSE(kit->publish_control_value(symbol_code("temperature_k"), tone));
    EXPECT_FALSE(kit->publish_control_value(symbol_code("temperature_k"), octets_of({1, 2, 3})));
    EXPECT_FALSE(kit->publish_control_value(symbol_code(TONE_FREQUENCY_SYMBOL), tone));
    EXPECT_FALSE(kit->publish_control_value(symbol_code("cpu_temperature_k"), tone));
    EXPECT_FALSE(kit->publish_control_value(symbol_code("aaf_static_in"), tone));
    EXPECT_TRUE(get_items(kit, TEMPERATURES) == (Items{3005, 3015}));
    EXPECT_EQ(get_float_control(kit, TONE_FREQUENCY), 1000.0F);
    EXPECT_EQ(watcher.notified.size(), size_t{1});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

// A model with no control for a reading has nothing read and nothing told.
TEST(avb_entity_kit_host_sensors, a_model_without_the_controls_reads_nothing)
{
    SensorFiles const files;
    files.soc("45678\n");
    files.cpu_times(stat_of({{{200, 800}, {0, 1000}, {500, 500}, {7, 7}}}));
    auto config = make_config(2, "classic");
    config.sensors_hwmon = (files.dir / "hwmon").string();
    config.sensors_cpu_times = (files.dir / "stat").string();
    KitUnderTest kit{std::move(config)};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    int sent = 0;
    kit->host().components().aem_handler.set_send_response([&sent](Eui48 const&, std::span<uint8_t const>) {
        ++sent;
        return true;
    });
    kit->end_cycle(CONTROL_TEST_NS);
    kit->end_cycle(CONTROL_TEST_NS + CONTROL_TEST_SECOND);
    EXPECT_EQ(sent, 0);
    std::array<uint8_t, 2 * sizeof(int16_t)> const value{};
    EXPECT_FALSE(kit->publish_control_value(symbol_code("temperature_k"), value));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

//
// The entity name a controller set is kept across a restart (Milan v1.3 5.3.13)
//

namespace {

/// The file a kit of crf_generator_config() saves its entity name in.
auto entity_name_file_of(OwnStateDir const& dir) -> std::filesystem::path
{
    return dir.state / entity_state_dir_name(crf_generator_config().entity_id) / entity_state_file::ENTITY_NAME;
}

auto text_of(std::filesystem::path const& file) -> std::string
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// One name of a descriptor: its type, its index and the name's index in it.
struct NameOf
{
    uint16_t type{atdecc::aem::DESCRIPTOR_ENTITY};
    uint16_t index{0};
    uint16_t name_index{0};
};

/// SET_NAME (or GET_NAME, with no @p name) of @p which, as a controller sends it: the status and
/// the name in the answer.
auto name_command(KitUnderTest& kit, NameOf const which, std::optional<std::string_view> const name = std::nullopt)
    -> std::pair<uint8_t, std::string>
{
    // descriptor_type, descriptor_index, name_index, configuration_index 0, then the name.
    std::array<uint8_t, 8 + atdecc::aem::AtdeccString::LENGTH> body{
        static_cast<uint8_t>(which.type >> 8U),
        static_cast<uint8_t>(which.type),
        static_cast<uint8_t>(which.index >> 8U),
        static_cast<uint8_t>(which.index),
        0,
        static_cast<uint8_t>(which.name_index)};
    atdecc::aem::AtdeccString const sent{name.value_or(std::string_view{})};
    std::ranges::copy(sent.value, body.begin() + 8);
    std::span<uint8_t const> const payload{body.data(), name.has_value() ? body.size() : size_t{8}};
    atdecc::AemDu header{};
    header.init_command(
        name.has_value() ? atdecc::AEM_COMMAND_SET_NAME : atdecc::AEM_COMMAND_GET_NAME,
        static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + payload.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const r = kit->host().components().aem_handler.handle_command(header, payload, out);
    atdecc::aem::AtdeccString answered{};
    std::copy_n(out.begin() + 8, atdecc::aem::AtdeccString::LENGTH, answered.value.begin());
    return {r.status, std::string{reinterpret_cast<char const*>(answered.value.data()), answered.length()}};
}

/// The same for the entity name.
auto entity_name_command(KitUnderTest& kit, std::optional<std::string_view> const name = std::nullopt)
    -> std::pair<uint8_t, std::string>
{
    return name_command(kit, NameOf{}, name);
}

/// The object_name READ_DESCRIPTOR shows for descriptor @p index of @p type; empty when it is not read.
auto read_object_name(KitUnderTest& kit, uint16_t const type, uint16_t const index) -> std::string
{
    std::array<uint8_t, 8> const asked{
        0,
        0,
        0,
        0,
        static_cast<uint8_t>(type >> 8U),
        static_cast<uint8_t>(type),
        static_cast<uint8_t>(index >> 8U),
        static_cast<uint8_t>(index)};
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + asked.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const r = kit->host().components().aem_handler.handle_command(header, asked, out);
    // The answer: configuration_index, reserved, then the descriptor, whose object_name is 4 octets in.
    atdecc::aem::AtdeccString name{};
    std::copy_n(out.begin() + 8, atdecc::aem::AtdeccString::LENGTH, name.value.begin());
    bool const read = r.status == atdecc::AEM_STATUS_SUCCESS;
    return read ? std::string{reinterpret_cast<char const*>(name.value.data()), name.length()} : std::string{};
}

/// The group_name READ_DESCRIPTOR shows in the ENTITY descriptor.
auto read_group_name(KitUnderTest& kit) -> std::string
{
    std::array<uint8_t, 8> const asked{};  // configuration 0, ENTITY 0
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + asked.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    (void)kit->host().components().aem_handler.handle_command(header, asked, out);
    atdecc::aem::DescriptorEntity entity{};
    span_load(entity, std::span<uint8_t const>{out}.subspan(4));
    return std::string{reinterpret_cast<char const*>(entity.group_name.value.data()), entity.group_name.length()};
}

/// The file a kit of crf_generator_config() saves its group name and object names in.
auto user_names_file_of(OwnStateDir const& dir) -> std::filesystem::path
{
    return dir.state / entity_state_dir_name(crf_generator_config().entity_id) / entity_state_file::USER_NAMES;
}

constexpr NameOf GROUP_NAME{.name_index = 1};

}  // namespace

//
// The sampling rate a controller set is kept across a restart (Milan v1.3 5.3.5.1)
//

namespace {

/// The configuration of a kit over the model whose AUDIO_UNIT 0 lists 48, 96 and 192 kHz
/// (testdata/entity_rates.bin), with the state directory @p state.
auto rates_config(std::string state_dir = {}) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "classic");
    config.descriptor_storage_blob = load_file(statusbar::test::functional_test_data(__FILE__, "testdata/entity_rates.bin"));
    config.state_dir = std::move(state_dir);
    return config;
}

/// The file a kit of rates_config() saves its sampling rate in.
auto sampling_rates_file_of(OwnStateDir const& dir) -> std::filesystem::path
{
    return dir.state / entity_state_dir_name(rates_config().entity_id) / entity_state_file::SAMPLING_RATES;
}

/// SET_SAMPLING_RATE of AUDIO_UNIT 0 (or GET_SAMPLING_RATE, with no @p rate), as a controller
/// sends it: the status and the rate in the answer.
auto rate_command(KitUnderTest& kit, std::optional<uint32_t> const rate = std::nullopt) -> std::pair<uint8_t, uint32_t>
{
    std::array<uint8_t, atdecc::aem::AemSamplingRatePayload::LENGTH> body{};
    span_store(
        std::span{body},
        atdecc::aem::AemSamplingRatePayload{
            .descriptor_type = atdecc::aem::DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0, .sampling_rate = rate.value_or(0U)});
    std::span<uint8_t const> const payload{body.data(), rate.has_value() ? body.size() : size_t{4}};
    atdecc::AemDu header{};
    header.init_command(
        rate.has_value() ? atdecc::AEM_COMMAND_SET_SAMPLING_RATE : atdecc::AEM_COMMAND_GET_SAMPLING_RATE,
        static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + payload.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const r = kit->host().components().aem_handler.handle_command(header, payload, out);
    atdecc::aem::AemSamplingRatePayload answer{};
    span_load(answer, std::span<uint8_t const>{out}.first(atdecc::aem::AemSamplingRatePayload::LENGTH));
    return {r.status, answer.sampling_rate.get()};
}

/// The entity's data plane: the rates it was asked to run at, each taken or refused with `answer`.
struct UnitRateHook
{
    std::vector<uint32_t> asked{};
    uint8_t answer{atdecc::AEM_STATUS_SUCCESS};

    void install(KitUnderTest& kit)
    {
        kit->set_on_unit_rate_changed([this](uint32_t const rate, std::span<AvbEntityKit::RetimedFormat const>) {
            asked.push_back(rate);
            return answer;
        });
    }
};

}  // namespace

TEST(avb_entity_kit_rate_kept, a_rate_a_controller_sets_is_saved_and_asked_of_the_data_plane_again_at_the_next_start)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    {
        KitUnderTest kit{rates_config(dir.state.string())};
        UnitRateHook data_plane;
        data_plane.install(kit);
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_TRUE(data_plane.asked.empty());  // nothing saved, nothing asked
        EXPECT_FALSE(std::filesystem::exists(sampling_rates_file_of(dir)));
        EXPECT_EQ(rate_command(kit, 96'000).first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(text_of(sampling_rates_file_of(dir)), std::string{"statusbar-sampling-rates v1\nunit 0 96000\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{rates_config(dir.state.string())};
    UnitRateHook data_plane;
    data_plane.install(again);
    EXPECT_EQ(rate_command(again).second, 48'000U);  // the model's, before the start
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_TRUE(data_plane.asked == std::vector<uint32_t>{96'000});
    EXPECT_EQ(rate_command(again).second, 96'000U);
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_rate_kept, a_rate_the_data_plane_refuses_is_not_saved_and_a_saved_one_it_refuses_is_not_in_force)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    {
        KitUnderTest kit{rates_config(dir.state.string())};
        UnitRateHook data_plane;
        data_plane.answer = atdecc::AEM_STATUS_NOT_SUPPORTED;
        data_plane.install(kit);
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_NE(rate_command(kit, 96'000).first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_FALSE(std::filesystem::exists(sampling_rates_file_of(dir)));
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    std::filesystem::create_directories(sampling_rates_file_of(dir).parent_path());
    std::ofstream{sampling_rates_file_of(dir), std::ios::binary} << "statusbar-sampling-rates v1\nunit 0 96000\n";
    KitUnderTest again{rates_config(dir.state.string())};
    UnitRateHook data_plane;
    data_plane.answer = atdecc::AEM_STATUS_NOT_SUPPORTED;
    data_plane.install(again);
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_TRUE(data_plane.asked == std::vector<uint32_t>{96'000});
    EXPECT_EQ(rate_command(again).second, 48'000U);
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_rate_kept, a_saved_rate_is_left_by_an_entity_with_no_rate_hook_or_when_the_file_is_not_one)
{
    for (std::string_view const text :
         {"statusbar-sampling-rates v1\nunit 0 96000\n", "not the file\n", "statusbar-sampling-rates v1\nunit 0 44100\n"}) {
        OwnStateDir const dir;
        std::filesystem::create_directories(sampling_rates_file_of(dir).parent_path());
        std::ofstream{sampling_rates_file_of(dir), std::ios::binary} << text;
        KitUnderTest kit{rates_config(dir.state.string())};
        UnitRateHook data_plane;
        if (text.ends_with("44100\n")) {
            data_plane.install(kit);  // a rate the model does not list is not asked of the data plane at all
        }
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_TRUE(data_plane.asked.empty());
        EXPECT_EQ(rate_command(kit).second, 48'000U);
        EXPECT_EQ(text_of(sampling_rates_file_of(dir)), std::string{text});  // and the file is as it was
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
}

TEST(avb_entity_kit_rate_kept, a_rate_put_back_at_a_start_is_told_to_no_controller)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    std::filesystem::create_directories(sampling_rates_file_of(dir).parent_path());
    std::ofstream{sampling_rates_file_of(dir), std::ios::binary} << "statusbar-sampling-rates v1\nunit 0 96000\n";
    KitUnderTest kit{rates_config(dir.state.string())};
    UnitRateHook data_plane;
    data_plane.install(kit);
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_EQ(rate_command(kit).second, 96'000U);

    // The re-timed streams were notified at the start, to nobody: a controller that registers
    // afterwards is sent no SET_STREAM_FORMAT held over from it.
    int stream_format_notices = 0;
    auto& aem = kit->host().components().aem_handler;
    aem.set_send_response([&](Eui48 const&, std::span<uint8_t const> const frame) {
        atdecc::AemDu header{};
        span_load(header, frame);
        stream_format_notices +=
            header.is_unsolicited() && (header.command_code() == atdecc::AEM_COMMAND_SET_STREAM_FORMAT) ? 1 : 0;
        return true;
    });
    atdecc::AemDu reg{};
    reg.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
    reg.target_entity_id = rates_config().entity_id;
    reg.controller_entity_id = OTHER_CONTROLLER_ID;
    std::array<uint8_t, atdecc::AemDu::LENGTH> frame{};
    span_store(frame, reg);
    (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x99}, frame, reg.target_entity_id);
    (void)rate_command(kit);
    EXPECT_EQ(stream_format_notices, 0);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

//
// What the Milan vendor unique commands set is kept across a restart (Milan v1.3 5.4.4.2, 5.4.4.4)
//

namespace {

/// A Milan device over the tone generator's model, with the state directory @p state.
auto milan_device_config(std::string state_dir = {}) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "milan13", true);
    config.state_dir = std::move(state_dir);
    return config;
}

/// The file a kit of milan_device_config() saves its Milan settings in.
auto milan_settings_file_of(OwnStateDir const& dir) -> std::filesystem::path
{
    return dir.state / entity_state_dir_name(milan_device_config().entity_id) / entity_state_file::MILAN_SETTINGS;
}

/// A controller sends MVU @p command with @p body to @p kit.
void send_mvu(KitUnderTest& kit, uint16_t const command, std::span<uint8_t const> const body)
{
    Eui64 const entity = milan_device_config().entity_id;
    atdecc::AecpMvuDu cmd{};
    cmd.init_command(command, static_cast<uint16_t>(body.size()));
    cmd.protocol_id = atdecc::MVU_PROTOCOL_ID;
    cmd.common.target_entity_id = entity;
    cmd.common.controller_entity_id = CONTROLLER_ID;
    std::vector<uint8_t> packet(atdecc::AecpMvuDu::LENGTH + body.size());
    span_copy(std::span<uint8_t>{packet}.first(atdecc::AecpMvuDu::LENGTH), make_const_span(cmd));
    std::ranges::copy(body, packet.begin() + static_cast<std::ptrdiff_t>(atdecc::AecpMvuDu::LENGTH));
    (void)kit->host().components().aem_handler.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x99}, packet, entity);
}

/// SET_MEDIA_CLOCK_REFERENCE_INFO of clock domain 0: the user priority and the domain name, or
/// the fields @p flags mark.
void set_media_clock_reference(
    KitUnderTest& kit,
    uint8_t const priority,
    std::string_view const name,
    uint8_t const flags = atdecc::MVU_MCR_FLAGS_MEDIA_CLOCK_REFERENCE_PRIORITY_VALID |
        atdecc::MVU_MCR_FLAGS_MEDIA_CLOCK_DOMAIN_NAME_VALID)
{
    atdecc::MvuMediaClockReferenceInfoPayload payload{};
    payload.flags = flags;
    payload.user_mcr_prio = priority;
    payload.media_clock_domain_name = atdecc::aem::AtdeccString{name};
    send_mvu(kit, atdecc::MVU_COMMAND_SET_MEDIA_CLOCK_REFERENCE_INFO, make_const_span(payload));
}

void set_system_unique_id(KitUnderTest& kit, uint64_t const id, std::string_view const name)
{
    atdecc::MvuSystemUniqueIdPayload const payload{.system_unique_id = id, .system_name = atdecc::aem::AtdeccString{name}};
    send_mvu(kit, atdecc::MVU_COMMAND_SET_SYSTEM_UNIQUE_ID, make_const_span(payload));
}

}  // namespace

TEST(avb_entity_kit_milan_settings, what_a_controller_sets_is_saved_and_in_force_again_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    {
        KitUnderTest kit{milan_device_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_FALSE(std::filesystem::exists(milan_settings_file_of(dir)));  // nothing set, nothing kept
        set_media_clock_reference(kit, 200, "Stage");
        EXPECT_EQ(text_of(milan_settings_file_of(dir)), std::string{"statusbar-milan-settings v1\ndomain 0 200 5374616765\n"});
        set_system_unique_id(kit, 0x1122334455667788ULL, "Hall");
        EXPECT_EQ(
            text_of(milan_settings_file_of(dir)),
            std::string{"statusbar-milan-settings v1\nsystem 1122334455667788 48616c6c\ndomain 0 200 5374616765\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{milan_device_config(dir.state.string())};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    auto const& aem = again->host().components().aem_handler;
    EXPECT_EQ(aem.media_clock_reference_info(0).user_mcr_prio.get(), 200);
    EXPECT_TRUE(aem.media_clock_reference_info(0).media_clock_domain_name.as_string_view() == "Stage");
    EXPECT_EQ(aem.system_unique_id().system_unique_id.get(), 0x1122334455667788ULL);
    EXPECT_TRUE(aem.system_unique_id().system_name.as_string_view() == "Hall");
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_milan_settings, a_saved_file_that_cannot_be_read_leaves_the_defaults)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    std::filesystem::create_directories(milan_settings_file_of(dir).parent_path());
    std::ofstream{milan_settings_file_of(dir), std::ios::binary} << "not the file\n";
    KitUnderTest kit{milan_device_config(dir.state.string())};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    auto const& aem = kit->host().components().aem_handler;
    EXPECT_TRUE(aem.media_clock_reference_info(0).media_clock_domain_name.as_string_view() == "DEFAULT");
    EXPECT_FALSE(aem.user_mcr_priority(0).has_value());
    EXPECT_EQ(aem.system_unique_id().system_unique_id.get(), uint64_t{0});
    // A setting is still taken, and saved over what was there: a name with no user priority.
    set_media_clock_reference(kit, 64, "Pit", atdecc::MVU_MCR_FLAGS_MEDIA_CLOCK_DOMAIN_NAME_VALID);
    EXPECT_EQ(text_of(milan_settings_file_of(dir)), std::string{"statusbar-milan-settings v1\ndomain 0 - 506974\n"});
    // A system with a name and the id 0 is kept too.
    set_system_unique_id(kit, 0, "Hall");
    EXPECT_EQ(
        text_of(milan_settings_file_of(dir)),
        std::string{"statusbar-milan-settings v1\nsystem 0000000000000000 48616c6c\ndomain 0 - 506974\n"});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

//
// The presentation time offset a controller set is kept across a restart (Milan v1.3 5.3.7.6)
//

namespace {

/// The file a kit of crf_generator_config() saves its presentation time offsets in.
auto max_transit_times_file_of(OwnStateDir const& dir) -> std::filesystem::path
{
    return dir.state / entity_state_dir_name(crf_generator_config().entity_id) / entity_state_file::MAX_TRANSIT_TIMES;
}

}  // namespace

TEST(avb_entity_kit_max_transit_time, an_offset_a_controller_sets_is_saved_and_in_force_again_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    uint16_t index = 0;
    {
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        index = kit.talker_specs().front().index;
        EXPECT_FALSE(std::filesystem::exists(max_transit_times_file_of(dir)));  // nothing set, nothing kept
        EXPECT_EQ(
            transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 1'500'000).first,
            atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(
            text_of(max_transit_times_file_of(dir)),
            "statusbar-max-transit-times v1\noutput " + std::to_string(index) + " 1500000\n");
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{crf_generator_config(dir.state.string())};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_EQ(again->presentation_offset_ns(index), 1'500'000U);
    EXPECT_EQ(transit_time_command(again, atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, index).second, uint64_t{1'500'000});
    EXPECT_EQ(again->talker().presentation_shift(index), 500'000);  // the model is not Milan: 1 ms configured
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_max_transit_time, a_saved_file_that_cannot_be_read_or_names_no_stream_output_leaves_the_configured_offset)
{
    for (std::string_view const text : {"not the file\n", "statusbar-max-transit-times v1\noutput 7 1500000\n"}) {
        OwnStateDir const dir;
        std::filesystem::create_directories(max_transit_times_file_of(dir).parent_path());
        std::ofstream{max_transit_times_file_of(dir), std::ios::binary} << text;
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        uint16_t const index = kit.talker_specs().front().index;
        EXPECT_EQ(kit->presentation_offset_ns(index), 1'000'000U);
        EXPECT_EQ(kit->talker().presentation_shift(index), 0);
        EXPECT_EQ(kit->talker().presentation_shift(7), 0);  // no stream output 7: nothing is shifted for it
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
}

TEST(avb_entity_kit_max_transit_time, only_the_stream_outputs_a_controller_set_have_a_line)
{
    SKIP_WITHOUT_STATE_STORE();
    // The tone generator's model has two stream outputs.
    OwnStateDir const dir;
    auto config = make_config(2, "classic");
    config.state_dir = dir.state.string();
    KitUnderTest kit{config};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    uint16_t const index = kit.talker_specs().back().index;
    EXPECT_NE(index, kit.talker_specs().front().index);
    EXPECT_EQ(
        transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 3'000'000).first, atdecc::AEM_STATUS_SUCCESS);
    auto const file = dir.state / entity_state_dir_name(config.entity_id) / entity_state_file::MAX_TRANSIT_TIMES;
    EXPECT_EQ(text_of(file), "statusbar-max-transit-times v1\noutput " + std::to_string(index) + " 3000000\n");

    // Set back to the default with zero, the stream output has no line again.
    EXPECT_EQ(transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 0).first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(text_of(file), "statusbar-max-transit-times v1\n");
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_max_transit_time, an_offset_below_the_latency_the_stream_declares_is_put_in_force_and_said)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    uint16_t const index = kit.talker_specs().front().index;
    uint32_t const declared = kit->talker_accumulated_latency_ns(kit.talker_specs().front().avb_interface_index);
    constexpr std::string_view SAID = "is less than the";
    EXPECT_TRUE(declared > 12'836U);
    EXPECT_TRUE(kit->presentation_offset_covers_latency(index));  // the configured offset
    (void)ctl_lines_of(kit);

    // What one controller sent a talker on a direct cable: the transit time of the link alone.
    auto const set = transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 12'836);
    EXPECT_EQ(set.first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(kit->presentation_offset_ns(index), 12'836U);
    EXPECT_FALSE(kit->presentation_offset_covers_latency(index));
    EXPECT_TRUE(any_line_has(ctl_lines_of(kit), SAID));

    // The bound is the declared latency itself: one nanosecond below it is short, and it is not.
    EXPECT_EQ(
        transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, declared - 1U).first,
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(kit->presentation_offset_covers_latency(index));
    EXPECT_TRUE(any_line_has(ctl_lines_of(kit), SAID));
    EXPECT_EQ(
        transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, declared).first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit->presentation_offset_covers_latency(index));
    EXPECT_FALSE(any_line_has(ctl_lines_of(kit), SAID));

    // An index that is no stream output's has nothing to cover.
    EXPECT_TRUE(kit->presentation_offset_covers_latency(999));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_max_transit_time, a_saved_offset_below_the_declared_latency_is_said_again_at_the_start)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    auto config = make_config(2, "classic");
    config.state_dir = dir.state.string();
    uint16_t index = 0;
    {
        KitUnderTest kit{config};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        index = kit.talker_specs().front().index;
        EXPECT_EQ(
            transit_time_command(kit, atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, index, 12'836).first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest kit{config};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_EQ(kit->presentation_offset_ns(index), 12'836U);
    EXPECT_FALSE(kit->presentation_offset_covers_latency(index));
    EXPECT_TRUE(any_line_has(ctl_lines_of(kit), "is less than the"));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

//
// The other names of Milan v1.3 5.3.13: the group name and the object names
//

TEST(avb_entity_kit_user_names, each_kind_of_object_the_model_has_takes_a_name_and_read_descriptor_shows_it)
{
    using namespace atdecc::aem;
    KitUnderTest kit{crf_generator_config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    int named = 0;
    for (uint16_t const type :
         {DESCRIPTOR_CONFIGURATION,
          DESCRIPTOR_AUDIO_UNIT,
          DESCRIPTOR_STREAM_INPUT,
          DESCRIPTOR_STREAM_OUTPUT,
          DESCRIPTOR_AVB_INTERFACE,
          DESCRIPTOR_CLOCK_SOURCE,
          DESCRIPTOR_AUDIO_CLUSTER,
          DESCRIPTOR_CLOCK_DOMAIN,
          DESCRIPTOR_CONTROL,
          DESCRIPTOR_TIMING,
          DESCRIPTOR_PTP_INSTANCE,
          DESCRIPTOR_PTP_PORT}) {
        NameOf const object{.type = type};
        if (name_command(kit, object).first != atdecc::AEM_STATUS_SUCCESS) {
            continue;  // the model has no such descriptor
        }
        std::string const name = "Object " + std::to_string(type);
        EXPECT_EQ(name_command(kit, object, name).first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(name_command(kit, object).second, name);
        EXPECT_EQ(read_object_name(kit, type, 0), name);
        ++named;
    }
    // The CRF generator's model has nine of the twelve kinds: no audio unit, stream input or audio cluster.
    EXPECT_EQ(named, 9);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));

    // The tone generator's model has those three.
    KitUnderTest tone{make_config(2, "milan13")};
    EXPECT_TRUE(tone.start(CLOCK_TEST_START));
    for (uint16_t const type : {DESCRIPTOR_AUDIO_UNIT, DESCRIPTOR_STREAM_INPUT, DESCRIPTOR_AUDIO_CLUSTER}) {
        EXPECT_EQ(name_command(tone, NameOf{.type = type}, "Renamed").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(read_object_name(tone, type, 0), std::string{"Renamed"});
    }
    EXPECT_TRUE(tone.stop(CLOCK_TEST_START));
}

// Milan v1.3 5.4.2.11: "The PAAD-AE shall support setting all the names contained in the descriptors it
// implements." 5.4.2.12 says it of GET_NAME. A jack's name is none of 5.3.13's list.
TEST(avb_entity_kit_user_names, a_jack_takes_a_name_too_and_keeps_it_over_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    using namespace atdecc::aem;
    OwnStateDir const dir;
    auto config = make_io_config(LISTENER_ID, "milan13");
    config.state_dir = dir.state.string();
    {
        KitUnderTest kit{config};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        for (uint16_t const type : {DESCRIPTOR_JACK_INPUT, DESCRIPTOR_JACK_OUTPUT}) {
            NameOf const jack{.type = type};
            EXPECT_EQ(name_command(kit, jack).first, atdecc::AEM_STATUS_SUCCESS);
            EXPECT_FALSE(name_command(kit, jack).second.empty());  // the model's
            std::string const name = "Jack " + std::to_string(type);
            EXPECT_EQ(name_command(kit, jack, name).first, atdecc::AEM_STATUS_SUCCESS);
            EXPECT_EQ(name_command(kit, jack).second, name);
            EXPECT_EQ(read_object_name(kit, type, 0), name);
        }
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{config};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_EQ(name_command(again, NameOf{.type = DESCRIPTOR_JACK_INPUT}).second, std::string{"Jack 7"});
    EXPECT_EQ(read_object_name(again, DESCRIPTOR_JACK_OUTPUT, 0), std::string{"Jack 8"});
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

// Every kind of node on one interface has the same entity ID. What a controller set on one model is
// not applied to another, and is there again when the first model is back.
TEST(avb_entity_kit_user_names, a_name_saved_for_one_model_is_not_given_to_another_model_of_the_same_entity)
{
    SKIP_WITHOUT_STATE_STORE();
    using namespace atdecc::aem;
    OwnStateDir const dir;
    NameOf const output{.type = DESCRIPTOR_STREAM_OUTPUT};
    auto audio = make_io_config(LISTENER_ID, "milan13");
    audio.state_dir = dir.state.string();
    auto generator = crf_generator_config(dir.state.string());
    generator.entity_id = LISTENER_ID;
    // Neither is given a model ID: each has the one derived from its model, as the tools' entities do.
    audio.entity_model_id = Eui64{};
    generator.entity_model_id = Eui64{};
    EXPECT_NE(entity_model_id_of(audio), entity_model_id_of(generator));
    auto const entity_dir = dir.state / entity_state_dir_name(LISTENER_ID);
    {
        KitUnderTest kit{audio};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(name_command(kit, output, "Mix out").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    EXPECT_EQ(text_of(entity_dir / "model"), entity_state_dir_name(entity_model_id_of(audio)) + "\n");
    {
        KitUnderTest kit{generator};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_NE(name_command(kit, output).second, std::string{"Mix out"});
        EXPECT_FALSE(name_command(kit, output).second.empty());  // the generator model's own
        EXPECT_EQ(name_command(kit, output, "Clock out").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    EXPECT_EQ(text_of(entity_dir / "model"), entity_state_dir_name(entity_model_id_of(generator)) + "\n");
    EXPECT_TRUE(std::filesystem::exists(entity_dir / ("model-" + entity_state_dir_name(entity_model_id_of(audio))) / "user-names"));
    KitUnderTest again{audio};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_EQ(name_command(again, output).second, std::string{"Mix out"});
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

// Releases 4.0.0 to 4.1.3 derived a model's ID from its blob with the package's version in it, so an
// entity updated from one of them finds its files under another ID than it has now. They are its own.
TEST(avb_entity_kit_user_names, a_name_saved_under_the_id_an_earlier_release_gave_the_model_is_kept)
{
    SKIP_WITHOUT_STATE_STORE();
    using namespace atdecc::aem;
    OwnStateDir const dir;
    NameOf const output{.type = DESCRIPTOR_STREAM_OUTPUT};
    auto audio = make_io_config(LISTENER_ID, "milan13");
    audio.state_dir = dir.state.string();
    audio.entity_model_id = Eui64{};
    auto const entity_dir = dir.state / entity_state_dir_name(LISTENER_ID);
    {
        KitUnderTest kit{audio};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(name_command(kit, output, "Mix out").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    auto const earlier =
        earlier_derived_entity_model_ids(model_blob(audio), effective_atdecc_version(audio), is_milan_profile(audio));
    for (auto const& was : earlier) {
        EXPECT_NE(was, entity_model_id_of(audio));
        std::ofstream{entity_dir / "model", std::ios::binary} << entity_state_dir_name(was) << "\n";
        KitUnderTest updated{audio};
        EXPECT_TRUE(updated.start(CLOCK_TEST_START));
        EXPECT_EQ(name_command(updated, output).second, std::string{"Mix out"});
        EXPECT_TRUE(updated.stop(CLOCK_TEST_START));
        EXPECT_EQ(text_of(entity_dir / "model"), entity_state_dir_name(entity_model_id_of(audio)) + "\n");
        EXPECT_FALSE(std::filesystem::exists(entity_dir / ("model-" + entity_state_dir_name(was))));
    }
}

// A build edited the model: one stream input reads otherwise, the rest is as it was. The model has
// another ID and its saved files are set aside, but what names an unchanged descriptor is carried
// over: the output keeps the name a controller gave it, and the edited input has its model's again.
TEST(avb_entity_kit_user_names, a_name_is_carried_over_an_edit_of_the_model_with_its_unchanged_object)
{
    SKIP_WITHOUT_STATE_STORE();
    using namespace atdecc::aem;
    OwnStateDir const dir;
    NameOf const output{.type = DESCRIPTOR_STREAM_OUTPUT};
    NameOf const input{.type = DESCRIPTOR_STREAM_INPUT};
    auto audio = make_io_config(LISTENER_ID, "milan13");
    audio.state_dir = dir.state.string();
    audio.entity_model_id = Eui64{};
    auto const entity_dir = dir.state / entity_state_dir_name(LISTENER_ID);
    {
        KitUnderTest kit{audio};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(name_command(kit, output, "Mix out").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(name_command(kit, input, "Mix in").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(name_command(kit, GROUP_NAME, "Band").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    auto edited = audio;
    auto const descriptor =
        *DescriptorStorage::create(audio.descriptor_storage_blob)->get_descriptor(0, DESCRIPTOR_STREAM_INPUT, 0);
    auto const at =
        static_cast<size_t>(descriptor.data() - audio.descriptor_storage_blob.data()) + offsetof(DescriptorStream, object_name);
    edited.descriptor_storage_blob[at] = edited.descriptor_storage_blob[at] == 'X' ? 'Y' : 'X';
    EXPECT_NE(entity_model_id_of(edited), entity_model_id_of(audio));

    KitUnderTest kit{edited};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_EQ(name_command(kit, output).second, std::string{"Mix out"});
    EXPECT_EQ(name_command(kit, GROUP_NAME).second, std::string{"Band"});
    EXPECT_NE(name_command(kit, input).second, std::string{"Mix in"});
    EXPECT_TRUE(name_command(kit, input).second.starts_with(edited.descriptor_storage_blob[at] == 'X' ? "X" : "Y"));
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    EXPECT_EQ(text_of(entity_dir / "model"), entity_state_dir_name(entity_model_id_of(edited)) + "\n");
    auto const aside = entity_dir / ("model-" + entity_state_dir_name(entity_model_id_of(audio)));
    EXPECT_EQ(parse_user_names(text_of(aside / "user-names"))->objects.size(), size_t{2});  // whole, where it was set aside
    EXPECT_TRUE(std::filesystem::exists(aside / "descriptors") && std::filesystem::exists(entity_dir / "descriptors"));
}

TEST(avb_entity_kit_user_names, the_group_name_and_object_names_are_saved_and_in_force_again_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    using namespace atdecc::aem;
    OwnStateDir const dir;
    NameOf const output{.type = DESCRIPTOR_STREAM_OUTPUT};
    NameOf const domain{.type = DESCRIPTOR_CLOCK_DOMAIN};
    std::string authored_output;
    std::string authored_group;
    {
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        authored_output = name_command(kit, output).second;
        authored_group = name_command(kit, GROUP_NAME).second;
        EXPECT_FALSE(std::filesystem::exists(user_names_file_of(dir)));  // nothing renamed, nothing kept
        EXPECT_EQ(name_command(kit, GROUP_NAME, "Band").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(name_command(kit, output, "Clock out").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(name_command(kit, domain, "House").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(
            text_of(user_names_file_of(dir)),
            std::string{"statusbar-user-names v1\ngroup 42616e64\nobject 6 0 436c6f636b206f7574\nobject 36 0 486f757365\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{crf_generator_config(dir.state.string())};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_EQ(name_command(again, GROUP_NAME).second, std::string{"Band"});
    EXPECT_EQ(read_group_name(again), std::string{"Band"});
    EXPECT_EQ(name_command(again, output).second, std::string{"Clock out"});
    EXPECT_EQ(read_object_name(again, DESCRIPTOR_STREAM_OUTPUT, 0), std::string{"Clock out"});
    EXPECT_EQ(name_command(again, domain).second, std::string{"House"});

    // An empty name is the authored one again, and its line goes.
    EXPECT_EQ(name_command(again, output, "").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(name_command(again, output).second, authored_output);
    EXPECT_EQ(name_command(again, GROUP_NAME, "").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(name_command(again, GROUP_NAME).second, authored_group);
    EXPECT_EQ(read_group_name(again), authored_group);
    EXPECT_EQ(text_of(user_names_file_of(dir)), std::string{"statusbar-user-names v1\nobject 36 0 486f757365\n"});
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_user_names, a_name_that_is_none_of_the_list_is_still_refused)
{
    using namespace atdecc::aem;
    KitUnderTest kit{crf_generator_config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    // A second name of a stream output, a third of the entity, a stream output the model has not.
    EXPECT_NE(name_command(kit, NameOf{.type = DESCRIPTOR_STREAM_OUTPUT, .name_index = 1}, "x").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_NE(name_command(kit, NameOf{.name_index = 2}, "x").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_NE(name_command(kit, NameOf{.type = DESCRIPTOR_STREAM_OUTPUT, .index = 99}, "x").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_user_names, a_saved_file_that_cannot_be_read_or_names_objects_now_gone_leaves_the_models_names)
{
    SKIP_WITHOUT_STATE_STORE();
    using namespace atdecc::aem;
    NameOf const output{.type = DESCRIPTOR_STREAM_OUTPUT};
    KitUnderTest plain{crf_generator_config()};
    EXPECT_TRUE(plain.start(CLOCK_TEST_START));
    std::string const authored = name_command(plain, output).second;
    EXPECT_TRUE(plain.stop(CLOCK_TEST_START));
    for (std::string_view const text : {"not the file\n", "statusbar-user-names v1\nobject 6 99 4141\nobject 77 0 4141\n"}) {
        OwnStateDir const dir;
        std::filesystem::create_directories(user_names_file_of(dir).parent_path());
        std::ofstream{user_names_file_of(dir), std::ios::binary} << text;
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(name_command(kit, output).second, authored);
        // The entity still takes a name, and saves what is in force over what was there.
        EXPECT_EQ(name_command(kit, output, "Pit").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(text_of(user_names_file_of(dir)), std::string{"statusbar-user-names v1\nobject 6 0 506974\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
}

TEST(avb_entity_kit_entity_name, a_name_a_controller_sets_is_saved_and_the_entitys_again_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    std::string configured;
    {
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        configured = entity_name_command(kit).second;
        EXPECT_FALSE(configured.empty());
        // An entity nobody named keeps no file.
        EXPECT_FALSE(std::filesystem::exists(entity_name_file_of(dir)));
        EXPECT_EQ(entity_name_command(kit, "Stage left").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(entity_name_command(kit).second, std::string{"Stage left"});
        EXPECT_EQ(text_of(entity_name_file_of(dir)), std::string{"statusbar-entity-name v1\nname 5374616765206c656674\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{crf_generator_config(dir.state.string())};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_EQ(entity_name_command(again).second, std::string{"Stage left"});
    // A later name replaces the one kept.
    EXPECT_EQ(entity_name_command(again, "Stage right").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(text_of(entity_name_file_of(dir)), serialize_entity_name(atdecc::aem::AtdeccString{"Stage right"}));
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
    EXPECT_NE(configured, std::string{"Stage left"});
}

TEST(avb_entity_kit_entity_name, a_saved_name_that_cannot_be_read_leaves_the_configured_one)
{
    SKIP_WITHOUT_STATE_STORE();
    OwnStateDir const dir;
    std::filesystem::create_directories(entity_name_file_of(dir).parent_path());
    std::ofstream{entity_name_file_of(dir), std::ios::binary} << "not the file\n";
    KitUnderTest kit{crf_generator_config(dir.state.string())};
    KitUnderTest plain{crf_generator_config()};
    EXPECT_TRUE(kit.start(CLOCK_TEST_START));
    EXPECT_TRUE(plain.start(CLOCK_TEST_START));
    EXPECT_EQ(entity_name_command(kit).second, entity_name_command(plain).second);
    // The entity still takes a name, and saves it over what was there.
    EXPECT_EQ(entity_name_command(kit, "Pit").first, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(text_of(entity_name_file_of(dir)), std::string{"statusbar-entity-name v1\nname 506974\n"});
    EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    EXPECT_TRUE(plain.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_entity_name, with_no_state_directory_a_name_is_taken_and_not_kept)
{
    {
        KitUnderTest kit{crf_generator_config()};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(entity_name_command(kit, "Stage left").first, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(entity_name_command(kit).second, std::string{"Stage left"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
    KitUnderTest again{crf_generator_config()};
    EXPECT_TRUE(again.start(CLOCK_TEST_START));
    EXPECT_NE(entity_name_command(again).second, std::string{"Stage left"});
    EXPECT_TRUE(again.stop(CLOCK_TEST_START));
}

TEST(avb_entity_kit_clock_source, a_saved_file_that_names_no_source_of_the_model_or_cannot_be_read_changes_nothing)
{
    SKIP_WITHOUT_STATE_STORE();
    for (std::string_view const text :
         {"statusbar-clock-sources v1\ndomain 0 9\n", "statusbar-clock-sources v1\ndomain 3 1\n", "not the file\n"}) {
        OwnStateDir const dir;
        dir.save(text);
        KitUnderTest kit{crf_generator_config(dir.state.string())};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        EXPECT_EQ(kit->active_clock_source(), LOCAL_SOURCE);
        EXPECT_EQ(reported_clock_source(kit), GPTP_SOURCE);
        // The entity still takes a choice, and saves it over what was there.
        EXPECT_EQ(ask_clock_source(kit, LOCAL_SOURCE), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(dir.saved(), std::string{"statusbar-clock-sources v1\ndomain 0 0\n"});
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
}

//
// The AccumulatedLatency a stream output declares - IEEE 802.1Q-2022 35.2.2.8.6
//

namespace {

/// The port of @p kit as avb_entity_talker_latency.hpp sums it, on a link of @p link_mbps (0: told none).
auto port_of(KitUnderTest& kit, uint32_t const link_mbps) -> TalkerPortLatency
{
    TalkerPortLatency port{.link_mbps = link_mbps};
    for (auto const& spec : kit.talker_specs()) {
        port.class_interval_octets += stream_interval_octets(kit->make_talker_srp_info(spec).max_frame_size, 1);
    }
    return port;
}

}  // namespace

TEST(avb_entity_kit_talker_latency, a_stream_output_declares_its_ports_latency_for_the_link_speed_told)
{
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    // Told no speed: the slowest link a stream runs on, so that the value is never too small.
    uint32_t const untold = port_tc_max_latency_ns(port_of(kit, 0));
    EXPECT_EQ(untold, port_tc_max_latency_ns(port_of(kit, SLOWEST_STREAM_LINK_MBPS)));
    EXPECT_EQ(kit->talker_accumulated_latency_ns(), untold);
    EXPECT_EQ(kit->make_talker_srp_info(kit.talker_specs().front()).accumulated_latency, untold);

    kit->tell_link_speed(1000);
    uint32_t const gigabit = port_tc_max_latency_ns(port_of(kit, 1000));
    EXPECT_TRUE(gigabit < untold);
    EXPECT_EQ(kit->talker_accumulated_latency_ns(), gigabit);
    for (auto const& spec : kit.talker_specs()) {
        EXPECT_EQ(kit->make_talker_srp_info(spec).accumulated_latency, gigabit);  // one port, one class: one value
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_talker_latency, each_link_speed_told_is_logged_with_the_latency_then_declared)
{
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    (void)ctl_lines_of(kit);  // what the start said
    kit->tell_link_speed(1000);
    kit->tell_link_speed(1000);                              // the same speed again is a tell again
    kit->tell_link_speed(nanoavb::MAX_AVB_INTERFACES, 100);  // an interface no kit runs is told nothing
    std::string const told = std::format(
        "link: AVB interface 0 told 1000 Mbit/s; its stream outputs declare an accumulated latency of {} ns",
        kit->talker_accumulated_latency_ns());
    auto const lines = ctl_lines_of(kit);
    EXPECT_EQ(std::ranges::count_if(lines, [&told](std::string const& line) { return line.find(told) != std::string::npos; }), 2);
    EXPECT_FALSE(any_line_has(lines, "told 100 Mbit/s"));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_talker_latency, the_configured_internal_share_is_part_of_what_is_declared)
{
    auto config = make_config(2, "milan13");
    config.talker_internal_latency_ns = 40'000;
    KitUnderTest kit{config};
    KitUnderTest by_default{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(by_default.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_EQ(
        by_default->talker_accumulated_latency_ns() - kit->talker_accumulated_latency_ns(),
        DEFAULT_TALKER_INTERNAL_LATENCY_NS - 40'000U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_TRUE(by_default.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_talker_latency, a_milan_stream_output_reports_the_latency_it_declares)
{
    // Milan v1.3 5.4.2.10.2: "The msrp_accumulated_latency field shall be set to the value the talker
    // announces for this Stream Output in the accumulated_latency field of the Talker Advertise".
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->tell_link_speed(1000);
    uint16_t const index = kit.talker_specs().front().index;
    auto const info = stream_info_of(StreamOf{.kit = kit, .index = index, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT});
    EXPECT_TRUE((info.flags.get() & info_flag::MSRP_ACC_LAT_VALID) != 0);
    EXPECT_EQ(info.msrp_accumulated_latency.get(), kit->make_talker_srp_info(kit.talker_specs().front()).accumulated_latency);
    EXPECT_NE(info.msrp_accumulated_latency.get(), kit->presentation_offset_ns(index));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

//
// Audio mappings of the stream port inputs (Milan v1.3 5.3.10.1, 5.4.2.26 to 5.4.2.28)
//

namespace {

using nanoavb::DynamicAudioMapping;
using Mappings = std::vector<DynamicAudioMapping>;

constexpr uint16_t PORT_INPUT = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
constexpr uint16_t PORT_OUTPUT = atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
/// Stream port input p is fed by stream input p.
constexpr uint16_t AAF_PORT = AAF_STREAM;
constexpr uint16_t AM824_PORT = 0;

/// Channel @p stream_channel of the AAF stream input to the one-channel cluster @p cluster of its port.
constexpr auto aaf_to_cluster(uint16_t const stream_channel, uint16_t const cluster) -> DynamicAudioMapping
{
    return {.stream_index = AAF_STREAM, .stream_channel = stream_channel, .cluster_offset = cluster, .cluster_channel = 0};
}

/// The mappings a port of eight one-channel clusters starts with: cluster k from channel k of stream @p stream.
auto first_eight(uint16_t const stream) -> Mappings
{
    Mappings all;
    for (uint16_t k = 0; k < 8; ++k) {
        all.push_back({.stream_index = stream, .stream_channel = k, .cluster_offset = k, .cluster_channel = 0});
    }
    return all;
}

/// ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS (@p command) of @p mappings on stream port
/// (@p type, @p port) of @p kit, from CONTROLLER_ID: the status.
auto mapping_command(
    KitUnderTest& kit, uint16_t const command, uint16_t const port, Mappings const& mappings, uint16_t const type = PORT_INPUT)
    -> uint8_t
{
    using atdecc::aem::AemAudioMapping;
    using atdecc::aem::AemAudioMappingsCommandHeader;
    std::vector<uint8_t> body(AemAudioMappingsCommandHeader::LENGTH + (mappings.size() * AemAudioMapping::LENGTH));
    span_store(
        std::span{body},
        AemAudioMappingsCommandHeader{
            .descriptor_type = type, .descriptor_index = port, .number_of_mappings = static_cast<uint16_t>(mappings.size())});
    for (size_t i = 0; i < mappings.size(); ++i) {
        span_store(
            std::span{body}.subspan(AemAudioMappingsCommandHeader::LENGTH + (i * AemAudioMapping::LENGTH)),
            AemAudioMapping{
                .stream_index = mappings[i].stream_index,
                .stream_channel = mappings[i].stream_channel,
                .cluster_offset = mappings[i].cluster_offset,
                .cluster_channel = mappings[i].cluster_channel});
    }
    atdecc::AemDu header{};
    header.init_command(command, static_cast<uint16_t>(body.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return kit->host().components().aem_handler.handle_command(header, body, out).status;
}

auto add_mappings(KitUnderTest& kit, uint16_t const port, Mappings const& mappings) -> uint8_t
{
    return mapping_command(kit, atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS, port, mappings);
}

auto remove_mappings(KitUnderTest& kit, uint16_t const port, Mappings const& mappings) -> uint8_t
{
    return mapping_command(kit, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, port, mappings);
}

/// What GET_AUDIO_MAP of map 0 answers for a port.
struct ReportedMap
{
    uint8_t status{0};
    uint16_t number_of_maps{0};
    Mappings mappings{};
};

auto reported_map(KitUnderTest& kit, uint16_t const port, uint16_t const type = PORT_INPUT) -> ReportedMap
{
    using atdecc::aem::AemAudioMapping;
    using atdecc::aem::AemAudioMapResponseHeader;
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_AUDIO_MAP, atdecc::aem::AemGetAudioMapCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetAudioMapCommandPayload const asked{.descriptor_type = type, .descriptor_index = port};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    ReportedMap reported{.status = result.status};
    if (result.status != atdecc::AEM_STATUS_SUCCESS) {
        return reported;
    }
    AemAudioMapResponseHeader answer{};
    span_load(answer, std::span<uint8_t const>{out}.first(AemAudioMapResponseHeader::LENGTH));
    reported.number_of_maps = answer.number_of_maps.get();
    for (size_t i = 0; i < answer.number_of_mappings.get(); ++i) {
        AemAudioMapping one{};
        span_load(one, std::span<uint8_t const>{out}.subspan(AemAudioMapResponseHeader::LENGTH + (i * AemAudioMapping::LENGTH), 8));
        reported.mappings.push_back(
            {.stream_index = one.stream_index.get(),
             .stream_channel = one.stream_channel.get(),
             .cluster_offset = one.cluster_offset.get(),
             .cluster_channel = one.cluster_channel.get()});
    }
    return reported;
}

/// The first eight entries of the table the kit's listener follows for the AAF input; all
/// 0xEE while it hands the channels on as they are.
auto aaf_table(KitUnderTest& kit) -> std::array<uint8_t, 8>
{
    std::array<uint8_t, 8> first{};
    first.fill(0xEE);
    if (auto const sources = kit->listener()->channel_sources(AAF_STREAM)) {
        std::copy_n(sources->begin(), first.size(), first.begin());
    }
    return first;
}

constexpr std::array<uint8_t, 8> AS_THEY_ARE{0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE};
constexpr uint8_t NONE = NO_SOURCE_CHANNEL;

/// The first two cluster channels of the AAF port each fed from the other's channel.
void swap_the_first_two(KitUnderTest& kit)
{
    EXPECT_EQ(remove_mappings(kit, AAF_PORT, {aaf_to_cluster(0, 0), aaf_to_cluster(1, 1)}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(add_mappings(kit, AAF_PORT, {aaf_to_cluster(1, 0), aaf_to_cluster(0, 1)}), atdecc::AEM_STATUS_SUCCESS);
}

void stop_both(KitPair& pair)
{
    EXPECT_TRUE(pair.listener.stop(pair.now));
    EXPECT_TRUE(pair.talker.stop(pair.now));
}

}  // namespace

TEST(avb_entity_kit_mappings, an_input_port_starts_with_its_cluster_channels_fed_in_order_from_its_own_stream)
{
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        KitPair pair{profile};
        for (uint16_t const port : {AM824_PORT, AAF_PORT}) {
            auto const map = reported_map(pair.listener, port);
            EXPECT_EQ(map.status, atdecc::AEM_STATUS_SUCCESS);
            EXPECT_EQ(map.number_of_maps, 1);  // one partition of its eight cluster channels (5.4.2.26)
            EXPECT_TRUE(map.mappings == first_eight(port));
        }
        // Each channel from itself: the listener hands the stream on as it is.
        EXPECT_TRUE(aaf_table(pair.listener) == AS_THEY_ARE);
        // A stream port output has AUDIO_MAPs: its mappings are static (5.4.2.26, 5.4.2.27).
        EXPECT_EQ(reported_map(pair.listener, 0, PORT_OUTPUT).status, atdecc::AEM_STATUS_NOT_SUPPORTED);
        EXPECT_EQ(
            mapping_command(pair.listener, atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS, 0, {aaf_to_cluster(0, 0)}, PORT_OUTPUT),
            atdecc::AEM_STATUS_NOT_SUPPORTED);
        stop_both(pair);
    }
}

TEST(avb_entity_kit_mappings, a_controller_changes_the_mappings_and_the_listener_follows)
{
    KitPair pair{"milan13"};
    swap_the_first_two(pair.listener);
    auto expected = first_eight(AAF_STREAM);
    expected[0] = aaf_to_cluster(1, 0);
    expected[1] = aaf_to_cluster(0, 1);
    EXPECT_TRUE(reported_map(pair.listener, AAF_PORT).mappings == expected);
    EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{1, 0, 2, 3, 4, 5, 6, 7}));
    EXPECT_TRUE(reported_map(pair.listener, AM824_PORT).mappings == first_eight(0));  // the other port is as it was

    // 5.4.2.27: a cluster channel is fed from one stream channel; a second is BAD_ARGUMENTS.
    EXPECT_EQ(add_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(5, 0)}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(reported_map(pair.listener, AAF_PORT).mappings == expected);
    // One stream channel may feed several cluster channels.
    EXPECT_EQ(remove_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(7, 7)}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{1, 0, 2, 3, 4, 5, 6, NONE}));
    EXPECT_EQ(add_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(2, 7)}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{1, 0, 2, 3, 4, 5, 6, 2}));

    // With every mapping gone the port's channels are all silent, and it still answers for its one map.
    unmap(StreamOf{.kit = pair.listener, .index = AAF_STREAM});
    EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE}));
    auto const map = reported_map(pair.listener, AAF_PORT);
    EXPECT_TRUE((map.status == atdecc::AEM_STATUS_SUCCESS) && (map.number_of_maps == 1) && map.mappings.empty());
    stop_both(pair);
}

TEST(avb_entity_kit_mappings, a_mapping_from_another_stream_than_the_ports_own_is_refused_and_nothing_changes)
{
    // The kit receives each stream on its own: stream port input p is fed by stream input p.
    KitPair pair{"milan13"};
    EXPECT_EQ(remove_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(0, 0)}), atdecc::AEM_STATUS_SUCCESS);
    auto const before = reported_map(pair.listener, AAF_PORT).mappings;
    EXPECT_EQ(before.size(), size_t{7});
    DynamicAudioMapping const from_am824{.stream_index = 0, .stream_channel = 0, .cluster_offset = 0, .cluster_channel = 0};
    EXPECT_EQ(add_mappings(pair.listener, AAF_PORT, {from_am824}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    // Among good ones too: all or none (5.4.2.27).
    EXPECT_EQ(add_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(0, 0), from_am824}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(reported_map(pair.listener, AAF_PORT).mappings == before);
    EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{NONE, 1, 2, 3, 4, 5, 6, 7}));
    stop_both(pair);
}

TEST(avb_entity_kit_mappings, an_entity_with_its_own_data_plane_is_asked_in_place_of_the_kits)
{
    SKIP_WITHOUT_STATE_STORE();
    // Mappings saved by an earlier run: the first two cluster channels of the AAF port, swapped.
    StateDir const dir{"statusbar_state_dir_own_plane_functional_test"};
    std::filesystem::create_directories(dir.entity);
    auto const file = dir.entity / entity_state_file::AUDIO_MAPPINGS;
    std::ofstream{file, std::ios::binary}
        << "statusbar-audio-mappings v1\nport input 1\nmap input 1 1 1 0 0\nmap input 1 1 0 1 0\n";
    KitUnderTest kit{dir.listener_config("milan13")};
    struct Asked
    {
        uint16_t type{0};
        uint16_t port{0};
        Mappings mappings{};
    };
    std::vector<Asked> asked;
    uint8_t answer = atdecc::AEM_STATUS_SUCCESS;
    kit->set_on_audio_mappings_changed(
        [&asked, &answer](uint16_t const type, uint16_t const port, std::span<DynamicAudioMapping const> const mappings) {
            asked.push_back({.type = type, .port = port, .mappings = {mappings.begin(), mappings.end()}});
            return answer;
        });
    bring_up(kit);
    // The saved mappings are put in force without the hook: the entity reads them at its start.
    EXPECT_TRUE(asked.empty());
    EXPECT_TRUE(
        std::ranges::equal(kit->audio_mappings(PORT_INPUT, AAF_PORT), Mappings{aaf_to_cluster(1, 0), aaf_to_cluster(0, 1)}));
    // The kit's listener is not the data plane here: it hands the stream on as it is.
    EXPECT_TRUE(aaf_table(kit) == AS_THEY_ARE);

    // The hook is handed all of the port's mappings as they would be, one of another stream too.
    DynamicAudioMapping const from_am824{.stream_index = 0, .stream_channel = 3, .cluster_offset = 2, .cluster_channel = 0};
    EXPECT_EQ(add_mappings(kit, AAF_PORT, {from_am824}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(asked.size(), size_t{1});
    EXPECT_TRUE((asked.back().type == PORT_INPUT) && (asked.back().port == AAF_PORT) && (asked.back().mappings.size() == 3));
    EXPECT_TRUE(asked.back().mappings.back() == from_am824);
    EXPECT_TRUE(aaf_table(kit) == AS_THEY_ARE);
    // What it took is saved as the kit's own would be.
    auto const saved = load_audio_mappings(file.string());
    EXPECT_TRUE(saved.has_value() && (saved->size() == 2) && (saved->at(1).mappings.size() == 3));
    // Its refusal is the command's, and leaves the port and the file as they were.
    answer = atdecc::AEM_STATUS_NOT_SUPPORTED;
    EXPECT_EQ(remove_mappings(kit, AAF_PORT, {from_am824}), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(kit->audio_mappings(PORT_INPUT, AAF_PORT).size(), size_t{3});
    EXPECT_EQ(load_audio_mappings(file.string())->at(1).mappings.size(), size_t{3});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

TEST(avb_entity_kit_mappings, an_entity_that_gives_the_handler_its_own_store_keeps_its_mappings_itself)
{
    StateDir const dir{"statusbar_state_dir_own_store_functional_test"};
    KitUnderTest kit{dir.listener_config("milan13")};
    auto& aem = kit->host().components().aem_handler;
    nanoavb::DynamicAudioMaps own{aem.dynamic_mapping_room()};
    aem.set_dynamic_audio_maps(&own);
    bring_up(kit);
    // The kit seeds nothing into a store that is not its own, and its listener is left alone.
    EXPECT_EQ(own.size(), size_t{0});
    EXPECT_TRUE(reported_map(kit, AAF_PORT).mappings.empty());
    EXPECT_TRUE(aaf_table(kit) == AS_THEY_ARE);
    // A change is the entity's to keep: the kit saves no file of it.
    EXPECT_EQ(add_mappings(kit, AAF_PORT, {aaf_to_cluster(1, 0)}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(own.size(), size_t{1});
    EXPECT_FALSE(std::filesystem::exists(dir.entity / entity_state_file::AUDIO_MAPPINGS));
    // The kit's hook was left on the handler, so its listener follows the change.
    EXPECT_TRUE((aaf_table(kit) == std::array<uint8_t, 8>{1, NONE, NONE, NONE, NONE, NONE, NONE, NONE}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
    aem.set_dynamic_audio_maps(nullptr);
}

TEST(avb_entity_kit_mappings, a_format_that_leaves_out_a_mapped_channel_is_refused_until_the_mapping_is_removed)
{
    // Milan v1.3 5.4.2.7: "the PAAD-AE shall check that all channels of the Stream Input/Output
    // that are referenced by existing mappings (static or dynamic) still exist in the new format.
    // If not, the PAAD-AE shall refuse the command with the BAD_ARGUMENTS error code."
    KitPair pair{"milan13"};
    auto const input = aaf_input_of(pair);
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(reported_stream_format(input), AAF_96K_8CH);
    auto const upper = first_eight(AAF_STREAM);
    EXPECT_EQ(remove_mappings(pair.listener, AAF_PORT, {upper.begin() + 3, upper.end()}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_BAD_ARGUMENTS);  // channel 2 is still mapped
    EXPECT_EQ(remove_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(2, 2)}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_stream_format(input, aaf_96k_of(2)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(reported_stream_format(input), aaf_96k_of(2));
    EXPECT_EQ(reported_map(pair.listener, AAF_PORT).mappings.size(), size_t{2});
    // 5.4.2.27: a mapping of a channel the format in force has not is invalid.
    EXPECT_EQ(add_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(2, 2)}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(add_mappings(pair.listener, AAF_PORT, {aaf_to_cluster(1, 2)}), atdecc::AEM_STATUS_SUCCESS);
    stop_both(pair);
}

TEST(avb_entity_kit_mappings, the_mappings_a_controller_sets_are_saved_and_in_force_again_after_a_restart)
{
    SKIP_WITHOUT_STATE_STORE();
    // Milan v1.3 5.3.10.1: "This list shall be saved in a non-volatile memory and restored after
    // a power cycle."
    StateDir const dir{"statusbar_state_dir_mappings_functional_test"};
    auto const file = dir.entity / entity_state_file::AUDIO_MAPPINGS;
    auto expected = first_eight(AAF_STREAM);
    expected[0] = aaf_to_cluster(1, 0);
    expected[1] = aaf_to_cluster(0, 1);
    {
        KitPair pair{"milan13", dir.listener_config("milan13")};
        EXPECT_FALSE(std::filesystem::exists(file));  // nothing set, nothing saved
        swap_the_first_two(pair.listener);
        // Every port that has dynamic mappings is named, the one nobody touched with those it has.
        auto const saved = load_audio_mappings(file.string());
        EXPECT_TRUE(saved.has_value() && (saved->size() == 2));
        EXPECT_TRUE((saved->at(0).port_type == PORT_INPUT) && (saved->at(0).port_index == AM824_PORT));
        EXPECT_TRUE(saved->at(0).mappings == first_eight(0));
        EXPECT_TRUE((saved->at(1).port_type == PORT_INPUT) && (saved->at(1).port_index == AAF_PORT));
        EXPECT_TRUE(saved->at(1).mappings == expected);
        stop_both(pair);
    }
    // Another process, the same entity.
    KitPair again{"milan13", dir.listener_config("milan13")};
    EXPECT_TRUE(reported_map(again.listener, AAF_PORT).mappings == expected);
    EXPECT_TRUE((aaf_table(again.listener) == std::array<uint8_t, 8>{1, 0, 2, 3, 4, 5, 6, 7}));
    EXPECT_TRUE(reported_map(again.listener, AM824_PORT).mappings == first_eight(0));
    stop_both(again);
}

TEST(avb_entity_kit_mappings, a_port_a_controller_left_with_no_mapping_starts_with_none)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_unmapped_functional_test"};
    {
        KitPair pair{"milan13", dir.listener_config("milan13")};
        unmap(StreamOf{.kit = pair.listener, .index = AAF_STREAM});
        EXPECT_EQ(
            text_of(dir.entity / entity_state_file::AUDIO_MAPPINGS).substr(0, 41),
            std::string{"statusbar-audio-mappings v1\nport input 0\n"});
        stop_both(pair);
    }
    KitPair again{"milan13", dir.listener_config("milan13")};
    auto const map = reported_map(again.listener, AAF_PORT);
    EXPECT_TRUE((map.status == atdecc::AEM_STATUS_SUCCESS) && (map.number_of_maps == 1) && map.mappings.empty());
    EXPECT_TRUE((aaf_table(again.listener) == std::array<uint8_t, 8>{NONE, NONE, NONE, NONE, NONE, NONE, NONE, NONE}));
    EXPECT_EQ(reported_map(again.listener, AM824_PORT).mappings.size(), size_t{8});
    stop_both(again);
}

TEST(avb_entity_kit_mappings, saved_mappings_that_hold_no_longer_and_a_file_that_cannot_be_read_give_the_first_ones)
{
    SKIP_WITHOUT_STATE_STORE();
    StateDir const dir{"statusbar_state_dir_stale_mappings_functional_test"};
    std::filesystem::create_directories(dir.entity);
    auto const file = dir.entity / entity_state_file::AUDIO_MAPPINGS;
    // The AAF input was saved on two channels; a mapping saved for its port names channel 7.
    std::array const narrow{SavedStreamFormat{
        .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT, .descriptor_index = AAF_STREAM, .format = aaf_96k_of(2)}};
    EXPECT_TRUE(save_stream_formats((dir.entity / entity_state_file::STREAM_FORMATS).string(), narrow).has_value());
    std::ofstream{file, std::ios::binary} << "statusbar-audio-mappings v1\nport input 1\nmap input 1 1 7 0 0\n";
    {
        KitPair pair{"milan13", dir.listener_config("milan13")};
        // The port's first mappings for the format it has: two channels.
        EXPECT_TRUE((reported_map(pair.listener, AAF_PORT).mappings == Mappings{aaf_to_cluster(0, 0), aaf_to_cluster(1, 1)}));
        EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{0, 1, NONE, NONE, NONE, NONE, NONE, NONE}));
        // The port the file does not name has its first ones too.
        EXPECT_TRUE(reported_map(pair.listener, AM824_PORT).mappings == first_eight(0));
        stop_both(pair);
    }
    std::ofstream{file, std::ios::binary | std::ios::trunc} << "not the file\n";
    KitPair again{"milan13", dir.listener_config("milan13")};
    EXPECT_EQ(reported_map(again.listener, AAF_PORT).mappings.size(), size_t{2});
    EXPECT_EQ(reported_map(again.listener, AM824_PORT).mappings.size(), size_t{8});
    stop_both(again);
}

TEST(avb_entity_kit_mappings, a_kit_started_again_with_no_state_directory_keeps_the_mappings_it_had)
{
    StateDir const dir{"statusbar_state_dir_absent_mappings_functional_test"};
    std::filesystem::remove_all(dir.state);
    KitPair pair{"classic", dir.listener_config("classic")};
    swap_the_first_two(pair.listener);
    EXPECT_FALSE(std::filesystem::exists(dir.state));
    EXPECT_TRUE(pair.listener.stop(pair.now));
    bring_up(pair.listener);
    EXPECT_EQ(reported_map(pair.listener, AAF_PORT).mappings.front(), aaf_to_cluster(1, 0));
    EXPECT_TRUE((aaf_table(pair.listener) == std::array<uint8_t, 8>{1, 0, 2, 3, 4, 5, 6, 7}));
    stop_both(pair);
}

// examples/audio-tones-aaf.json has two AAF inputs, each with a stream port of its own. The first port's
// mappings are dynamic, as Milan has them (v1.3 5.3.3.7): they begin in order from its own stream and take
// no other stream's channels. The second port has the model's AUDIO_MAP, for a controller that reads a
// listener's channels from static maps alone: no controller changes it. Both inputs are open at once.
TEST(avb_entity_kit_mappings, of_the_tones_models_two_aaf_inputs_the_first_is_mapped_dynamically_and_the_second_statically)
{
    for (std::string_view const profile : {std::string_view{"milan13"}, std::string_view{"classic"}}) {
        auto config = tones_config({});
        config.atdecc_profile = std::string{profile};
        KitUnderTest kit{std::move(config)};
        EXPECT_TRUE(kit.start(CLOCK_TEST_START));
        auto const& aem = kit->host().components().aem_handler;
        EXPECT_TRUE(aem.has_dynamic_map(PORT_INPUT, 0));
        EXPECT_FALSE(aem.has_dynamic_map(PORT_INPUT, 1));

        auto const map = reported_map(kit, 0);
        EXPECT_EQ(map.status, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(map.mappings == first_eight(0));
        DynamicAudioMapping const from_the_static_input{
            .stream_index = 1, .stream_channel = 0, .cluster_offset = 0, .cluster_channel = 0};
        EXPECT_EQ(remove_mappings(kit, 0, {first_eight(0).front()}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(add_mappings(kit, 0, {from_the_static_input}), atdecc::AEM_STATUS_BAD_ARGUMENTS);

        // "its mappings are static" (5.4.2.26, 5.4.2.27): read with READ_DESCRIPTOR of its AUDIO_MAP.
        EXPECT_EQ(reported_map(kit, 1).status, atdecc::AEM_STATUS_NOT_SUPPORTED);
        EXPECT_EQ(add_mappings(kit, 1, {from_the_static_input}), atdecc::AEM_STATUS_NOT_SUPPORTED);
        EXPECT_EQ(remove_mappings(kit, 1, {from_the_static_input}), atdecc::AEM_STATUS_NOT_SUPPORTED);

        auto const* const listener = kit->listener();
        EXPECT_TRUE((listener != nullptr) && (listener->slot_for(0) != nullptr) && (listener->slot_for(1) != nullptr));
        EXPECT_TRUE((listener != nullptr) && (listener->slot_for(0)->spec.format.kind == StreamKind::aaf));
        EXPECT_TRUE((listener != nullptr) && (listener->slot_for(1)->spec.format.kind == StreamKind::aaf));
        EXPECT_TRUE((listener != nullptr) && (listener->slot_for(2)->spec.format.kind == StreamKind::crf));
        EXPECT_TRUE(kit.stop(CLOCK_TEST_START));
    }
}

//
// READ_DESCRIPTOR of a STREAM descriptor - IEEE 1722.1-2021 Table 7-8
//

namespace {

/// READ_DESCRIPTOR of (@p type, @p index) of @p kit: the descriptor's octets, empty when it is refused.
auto read_descriptor_octets(KitUnderTest& kit, uint16_t const type, uint16_t const index) -> std::vector<uint8_t>
{
    std::array<uint8_t, 8> const asked{
        0,
        0,
        0,
        0,
        static_cast<uint8_t>(type >> 8U),
        static_cast<uint8_t>(type),
        static_cast<uint8_t>(index >> 8U),
        static_cast<uint8_t>(index)};
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + asked.size()));
    header.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const r = kit->host().components().aem_handler.handle_command(header, asked, out);
    bool const read = (r.status == atdecc::AEM_STATUS_SUCCESS) && (r.size > 4);
    // The answer: configuration_index and reserved, then the descriptor.
    return read ? std::vector<uint8_t>(out.begin() + 4, out.begin() + r.size) : std::vector<uint8_t>{};
}

auto doublet_at(std::vector<uint8_t> const& d, size_t const at) -> uint16_t
{
    return (at + 2) <= d.size() ? static_cast<uint16_t>((d[at] << 8U) | d[at + 1]) : uint16_t{0xFFFF};
}

}  // namespace

// A Milan entity serves the 2021 STREAM descriptor (cece865): redundant_offset "is 138 + 8*N for this version of
// AEM", so a controller that takes it as the end of the formats list reads every format, on each stream input and
// output. A classic entity serves the 2013 layout, which has no such field.
TEST(avb_entity_kit_descriptors, a_milan_stream_descriptor_s_redundant_offset_ends_its_formats)
{
    KitUnderTest kit{make_io_config(LISTENER_ID, "milan13")};
    bring_up(kit);
    size_t streams = 0;
    for (uint16_t const type : {atdecc::aem::DESCRIPTOR_STREAM_INPUT, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT}) {
        auto const& specs = type == atdecc::aem::DESCRIPTOR_STREAM_INPUT ? kit->listener_specs() : kit->talker_specs();
        for (auto const& spec : specs) {
            auto const d = read_descriptor_octets(kit, type, spec.index);
            EXPECT_EQ(doublet_at(d, 82), 138U);  // formats_offset of the 2021 layout
            EXPECT_EQ(doublet_at(d, 132), 138U + (8U * doublet_at(d, 84)));
            EXPECT_EQ(doublet_at(d, 132) + (2U * doublet_at(d, 134)), d.size());
            ++streams;
        }
    }
    EXPECT_TRUE(streams >= 2);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));

    KitUnderTest classic{make_io_config(LISTENER_ID, "classic")};
    bring_up(classic);
    auto const d = read_descriptor_octets(classic, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, classic->talker_specs().front().index);
    EXPECT_EQ(doublet_at(d, 82), 132U);  // formats right after buffer_length
    EXPECT_EQ(d.size(), 132U + (8U * doublet_at(d, 84)));
    EXPECT_TRUE(classic.stop(TimePoint{std::chrono::seconds{10}}));
}

// An entity on two AVB interfaces (Milan v1.3 8.3.4): the host runs a control plane on each, added
// before the start.
TEST(avb_entity_kit_two_interfaces, a_second_interface_is_added_before_the_start_and_not_after)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    auto& host = kit->host();
    EXPECT_EQ(host.avb_interface_count(), size_t{1});
    auto const added = host.add_avb_interface("no-such-interface-1");
    EXPECT_TRUE(added.has_value());
    EXPECT_EQ(added.value_or(0), uint16_t{1});
    EXPECT_EQ(host.avb_interface_count(), size_t{2});
    EXPECT_EQ(host.components().avb_interface_count(), size_t{2});
    auto const third = host.add_avb_interface("no-such-interface-2");
    EXPECT_TRUE((!third.has_value()) && (third.error() == std::make_error_code(std::errc::result_out_of_range)));

    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    EXPECT_TRUE(host.net_handlers(0) != nullptr);
    EXPECT_TRUE(host.net_handlers(1) != nullptr);
    EXPECT_TRUE(host.net_handlers(1) != host.net_handlers(0));
    EXPECT_EQ(host.net_handlers(0)->avb_interface(), uint16_t{0});
    EXPECT_EQ(host.net_handlers(1)->avb_interface(), uint16_t{1});  // serves interface 1's ADP, MVRP and MSRP
    auto const running = host.add_avb_interface("no-such-interface-2");
    EXPECT_TRUE((!running.has_value()) && (running.error() == std::make_error_code(std::errc::already_connected)));
    EXPECT_TRUE(kit.stop(TimePoint{seconds{2}}));
    EXPECT_TRUE(host.net_handlers(1) == nullptr);
}

namespace {

/// How many unsolicited GET_AVB_INFO responses for AVB_INTERFACE @p index are among @p sent.
auto avb_info_notifications(std::vector<std::vector<uint8_t>> const& sent, uint16_t const index) -> int
{
    int found = 0;
    for (auto const& frame : sent) {
        atdecc::AemDu header{};
        span_load(header, std::span<uint8_t const>{frame});
        atdecc::aem::AemGetAvbInfoCommandPayload named{};
        span_load(named, std::span<uint8_t const>{frame}.subspan(atdecc::AemDu::LENGTH));
        bool const is_avb_info = header.is_unsolicited() && (header.command_code() == atdecc::AEM_COMMAND_GET_AVB_INFO);
        found += is_avb_info && (named.descriptor_index.get() == index) ? 1 : 0;
    }
    return found;
}

/// Register CONTROLLER_ID for @p kit's notifications; every response it sends from then on lands in @p sent.
void record_notifications(KitUnderTest& kit, Eui64 const& entity_id, std::vector<std::vector<uint8_t>>& sent)
{
    auto& aem = kit->host().components().aem_handler;
    aem.set_send_response([&sent](Eui48 const&, std::span<uint8_t const> const frame) {
        sent.emplace_back(frame.begin(), frame.end());
        return true;
    });
    atdecc::AemDu reg{};
    reg.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, atdecc::AemDu::AEM_DATA_LENGTH);
    reg.target_entity_id = entity_id;
    reg.controller_entity_id = CONTROLLER_ID;
    std::array<uint8_t, atdecc::AemDu::LENGTH> reg_frame{};
    span_store(reg_frame, reg);
    (void)aem.process_packet(Eui48{0x02, 0, 0, 0, 0, 0x77}, reg_frame, entity_id);
    sent.clear();
}

}  // namespace

// IEEE 1722.1-2021 7.2.8: the AVB_INTERFACE's clock_identity is the PTP instance's. Where one ptp4l serves
// an interface whose address is not the one its identity is from, the descriptor, and the identity GET_AS_PATH
// ends with, are ptp4l's own and not one made from the interface's address.
TEST(avb_entity_kit_avb_info, the_interfaces_clock_identity_is_the_one_its_ptp4l_has)
{
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& host = kit->host();
    Eui64 const ptp4l_clock{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x09};
    Eui64 const gm{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55};
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked, .grandmaster = gm};
    state.parent = ptpclient::ParentDataSet{.grandmaster_priority1 = 246, .grandmaster_identity = gm};
    state.default_data_set = ptpclient::DefaultDataSet{
        .priority1 = 248,
        .clock_class = 248,
        .clock_accuracy = 0xFE,
        .offset_scaled_log_variance = 0xFFFF,
        .priority2 = 254,
        .clock_identity = ptp4l_clock};
    // The path a tapped Announce gives, as GET_AS_PATH answers it: it ends with the interface's own clock.
    auto const path = [&host, &gm](int64_t const now_ns) {
        nanoavb::AsPath trace{};
        trace.push_back(gm);
        gptp::AnnounceMessage announce{};
        announce.init(1);
        announce.grandmaster_identity = gptp::ClockIdentity{gm};
        host.net_handlers()->gptp_handler().observe_announce(now_ns, announce, trace);
        nanoavb::AsPath answered{};
        EXPECT_TRUE(host.as_path(0, answered));
        return answered;
    };

    // No ptp4l is followed: what one would say of itself is not taken.
    host.on_ptp4l_state(0, 2'000'000'000, state);
    auto const before = path(2'500'000'000);
    EXPECT_FALSE(before.empty());
    EXPECT_TRUE(std::ranges::find(before, ptp4l_clock) == before.end());

    host.follow_ptp4l_grandmaster(
        ptpclient::PtpManagementConfig{.uds_address = "/no-such-directory/ptp4l", .port_interface = "no-such-interface-0"});
    host.on_ptp4l_state(0, 3'000'000'000, state);
    auto const followed = path(3'500'000'000);
    EXPECT_EQ(followed.size(), size_t{2});
    EXPECT_TRUE((!followed.empty()) && (followed.front() == gm) && (followed.back() == ptp4l_clock));

    // ptp4l gone: its identity is no longer the interface's.
    host.on_ptp4l_state(0, 5'000'000'000, ptpclient::PtpManagementState{});
    auto const after = path(5'500'000'000);
    EXPECT_TRUE(std::ranges::find(after, ptp4l_clock) == after.end());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

// Milan v1.3 5.4.2.23, GET_AVB_INFO, as IEEE 1722.1-2021 7.4.40.2: propagation_delay is the link's measured
// delay and AS_CAPABLE the port's asCapable, both as the interface's ptp4l tells them. Table 5.20: a change
// of either is notified; a delay that wanders a few nanoseconds is read by a GET and not told each time.
TEST(avb_entity_kit_avb_info, the_link_delay_and_as_capable_are_what_ptp4l_tells)
{
    using namespace atdecc::aem::avb_info_flags;
    using ptpclient::AsCapable;
    KitUnderTest kit{make_io_config(TALKER_ID, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& host = kit->host();
    std::vector<std::vector<uint8_t>> sent;
    record_notifications(kit, TALKER_ID, sent);

    // No ptp4l is followed: what one would say is not taken, and the delay reads 0.
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked};
    state.peer_mean_path_delay_ns = 326;
    host.on_ptp4l_state(0, 2'000'000'000, state);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{0});
    EXPECT_EQ(avb_info_notifications(sent, 0), 0);

    // Followed (its client never attached here: the states below are told by hand). A ptp4l before 4.3
    // tells the delay and no asCapable: the interface, not locked, reports none.
    host.follow_ptp4l_grandmaster(
        ptpclient::PtpManagementConfig{.uds_address = "/no-such-directory/ptp4l", .port_interface = "no-such-interface-0"});
    host.on_ptp4l_state(0, 3'000'000'000, state);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{326});
    EXPECT_TRUE((host.avb_info(0).flags & AS_CAPABLE) == 0);
    EXPECT_EQ(avb_info_notifications(sent, 0), 1);

    state.peer_mean_path_delay_ns = 324;  // wander: a GET reads it, nobody is told
    host.on_ptp4l_state(0, 4'000'000'000, state);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{324});
    EXPECT_EQ(avb_info_notifications(sent, 0), 1);

    state.peer_mean_path_delay_ns = 400;  // a longer cable
    host.on_ptp4l_state(0, 5'000'000'000, state);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{400});
    EXPECT_EQ(avb_info_notifications(sent, 0), 2);

    state.as_capable = AsCapable::capable;  // ptp4l 4.3 on tells it
    host.on_ptp4l_state(0, 6'000'000'000, state);
    EXPECT_TRUE((host.avb_info(0).flags & AS_CAPABLE) != 0);
    EXPECT_EQ(avb_info_notifications(sent, 0), 3);

    state.as_capable = AsCapable::not_capable;
    host.on_ptp4l_state(0, 7'000'000'000, state);
    EXPECT_TRUE((host.avb_info(0).flags & AS_CAPABLE) == 0);
    EXPECT_EQ(avb_info_notifications(sent, 0), 4);

    // ptp4l gone: nothing of its link is known any more.
    host.on_ptp4l_state(0, 8'000'000'000, ptpclient::PtpManagementState{});
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{0});
    EXPECT_EQ(avb_info_notifications(sent, 0), 5);

    // An owner that measures the delay itself tells it, and it stands before ptp4l's.
    host.set_propagation_delay_ns(1000);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{1000});
    EXPECT_EQ(avb_info_notifications(sent, 0), 6);
    // ptp4l back at 400 ns, not capable: GET_AVB_INFO answers as the last notification said, so no news.
    host.on_ptp4l_state(0, 9'000'000'000, state);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{1000});
    EXPECT_EQ(avb_info_notifications(sent, 0), 6);
    state.peer_mean_path_delay_ns = 9000;  // ptp4l's delay is not the one reported: no news
    host.on_ptp4l_state(0, 10'000'000'000, state);
    host.set_propagation_delay_ns(1001);
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{1001});
    EXPECT_EQ(avb_info_notifications(sent, 0), 6);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
}

// Milan v1.3 8.3.4: each AVB interface is its own gPTP end station, Ready on its own; its link
// starts its own ADP (5.6.1), and GET_AVB_INFO of it (5.4.2.23) reports its own state.
TEST(avb_entity_kit_two_interfaces, each_interface_comes_up_on_its_own_link_and_lock)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    using namespace atdecc::aem::avb_info_flags;
    KitUnderTest kit{make_config(2, "milan13")};
    auto& host = kit->host();
    EXPECT_TRUE(host.add_avb_interface("no-such-interface-1").has_value());
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    std::vector<std::pair<bool, uint32_t>> sent0{};
    std::vector<std::pair<bool, uint32_t>> sent1{};
    record_adp(host.components().adp(0), sent0);
    record_adp(host.components().adp(1), sent1);
    std::string const before{host.state_string(0)};

    host.on_link_up(1, TimePoint{seconds{2}});
    host.components().adp(0).tick(TimePoint{seconds{2}});
    host.components().adp(1).tick(TimePoint{seconds{2}});
    EXPECT_EQ(sent1.size(), size_t{1});
    EXPECT_TRUE(sent0.empty());
    EXPECT_EQ(std::string{host.state_string(1)}, std::string{"Init"});
    EXPECT_EQ(std::string{host.state_string(0)}, before);
    EXPECT_TRUE((host.avb_info(1).flags & AVTP_DOWN) == 0);
    EXPECT_TRUE((host.avb_info(0).flags & AVTP_DOWN) != 0);

    host.on_gptp_announce(1, TimePoint{seconds{3}}, true);
    EXPECT_TRUE(host.is_ready(1));
    EXPECT_TRUE(host.streams_up(1));
    EXPECT_TRUE(host.gptp_locked(1));
    EXPECT_FALSE(host.is_ready(0));
    EXPECT_FALSE(host.streams_up(0));
    EXPECT_FALSE(host.gptp_locked(0));
    EXPECT_TRUE((host.avb_info(1).flags & AS_CAPABLE) != 0);
    EXPECT_TRUE((host.avb_info(0).flags & AS_CAPABLE) == 0);

    host.on_link_down(1, TimePoint{seconds{4}});
    EXPECT_EQ(std::string{host.state_string(1)}, std::string{"Down"});
    EXPECT_FALSE(host.streams_up(1));
    EXPECT_EQ(departures(sent1), size_t{0});  // a Link Down pauses ADP (5.6.3.5.6)
    host.on_link_up(0, TimePoint{seconds{4}});
    host.components().adp(0).tick(TimePoint{seconds{4}});
    EXPECT_EQ(sent0.size(), size_t{1});
    EXPECT_TRUE(kit.stop(TimePoint{seconds{5}}));
    EXPECT_EQ(departures(sent0), size_t{1});  // a stop departs on each interface,
    EXPECT_EQ(departures(sent1), size_t{1});  // as after a Link Down on one (5.6.3.5.8)
}

// The entity's state is that of the interface that has come furthest. An entity on two networks that
// loses one is Ready while the other is: its streams there flow.
TEST(avb_entity_kit_two_interfaces, the_entity_is_ready_while_any_interface_is)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    auto& host = kit->host();
    EXPECT_TRUE(host.add_avb_interface("no-such-interface-1").has_value());
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    // The entity's state, then interface 0's and interface 1's.
    auto const states = [&host] {
        return std::array<std::string, 3>{
            std::string{host.entity_state_string()}, std::string{host.state_string(0)}, std::string{host.state_string(1)}};
    };
    using States = std::array<std::string, 3>;
    EXPECT_TRUE(states()[0] == states()[1]);  // neither link is up: the state both are in

    host.on_link_up(1, TimePoint{seconds{2}});
    EXPECT_TRUE((states()[0] == "Init") && (states()[2] == "Init"));  // one waits for gPTP, the other for its link
    host.on_link_up(0, TimePoint{seconds{2}});
    host.on_gptp_announce(0, TimePoint{seconds{3}}, true);
    host.on_gptp_announce(1, TimePoint{seconds{3}}, true);
    EXPECT_TRUE((states() == States{"Ready", "Ready", "Ready"}));

    host.on_link_down(0, TimePoint{seconds{4}});  // interface 0's network fails
    EXPECT_TRUE((states() == States{"Ready", "Down", "Ready"}));
    host.on_gptp_announce(1, TimePoint{seconds{5}}, false);  // and interface 1 loses its grandmaster
    EXPECT_TRUE((states() == States{"Degraded", "Down", "Degraded"}));
    host.on_link_up(0, TimePoint{seconds{6}});  // streams held over on 1 are further than a wait for gPTP on 0
    EXPECT_TRUE((states() == States{"Degraded", "Init", "Degraded"}));
    host.on_gptp_announce(0, TimePoint{seconds{7}}, true);
    EXPECT_TRUE((states() == States{"Ready", "Ready", "Degraded"}));

    host.on_link_down(1, TimePoint{seconds{8}});
    EXPECT_TRUE((states() == States{"Ready", "Ready", "Down"}));
    host.on_link_down(0, TimePoint{seconds{8}});
    EXPECT_TRUE((states() == States{"Down", "Down", "Down"}));
    EXPECT_TRUE(kit.stop(TimePoint{seconds{9}}));

    // On one interface the entity's state is that interface's.
    KitUnderTest single{make_config(2, "milan13")};
    EXPECT_TRUE(single.start(TimePoint{seconds{1}}));
    single->host().on_link_up(0, TimePoint{seconds{2}});
    EXPECT_TRUE(single->host().entity_state_string() == single->host().state_string());
    single->host().on_gptp_announce(0, TimePoint{seconds{3}}, true);
    EXPECT_TRUE(single->host().entity_state_string() == "Ready");
    EXPECT_TRUE(single.stop(TimePoint{seconds{4}}));
}

// With EntityStateRule::every_ready an entity on two networks that loses one reads Partial while the other
// carries its streams, Ready only while both are, and Down when neither is up. One interface reads as before.
TEST(avb_entity_kit_two_interfaces, every_ready_reads_partial_while_one_interface_is_down)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    auto& host = kit->host();
    host.set_entity_state_rule(EntityStateRule::every_ready);
    EXPECT_TRUE(host.add_avb_interface("no-such-interface-1").has_value());
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto const states = [&host] {
        return std::array<std::string, 3>{
            std::string{host.entity_state_string()}, std::string{host.state_string(0)}, std::string{host.state_string(1)}};
    };
    using States = std::array<std::string, 3>;
    host.on_link_up(0, TimePoint{seconds{2}});
    host.on_link_up(1, TimePoint{seconds{2}});
    host.on_gptp_announce(1, TimePoint{seconds{3}}, true);
    EXPECT_TRUE((states() == States{"Partial", "Init", "Ready"}));  // interface 0 still waits for gPTP
    host.on_gptp_announce(0, TimePoint{seconds{3}}, true);
    EXPECT_TRUE((states() == States{"Ready", "Ready", "Ready"}));

    host.on_link_down(0, TimePoint{seconds{4}});  // interface 0's network fails; interface 1 streams on
    EXPECT_TRUE((states() == States{"Partial", "Down", "Ready"}));
    host.on_link_down(1, TimePoint{seconds{5}});
    EXPECT_TRUE((states() == States{"Down", "Down", "Down"}));
    host.on_link_up(0, TimePoint{seconds{6}});
    EXPECT_TRUE((states() == States{"Init", "Init", "Down"}));  // none up: the furthest
    EXPECT_TRUE(kit.stop(TimePoint{seconds{7}}));

    KitUnderTest single{make_config(2, "milan13")};
    single->host().set_entity_state_rule(EntityStateRule::every_ready);
    EXPECT_TRUE(single.start(TimePoint{seconds{1}}));
    single->host().on_link_up(0, TimePoint{seconds{2}});
    single->host().on_gptp_announce(0, TimePoint{seconds{3}}, true);
    EXPECT_TRUE(single->host().entity_state_string() == "Ready");
    single->host().on_link_down(0, TimePoint{seconds{4}});
    EXPECT_TRUE(single->host().entity_state_string() == "Down");
    EXPECT_TRUE(single.stop(TimePoint{seconds{5}}));
}

// The gPTP lock timeout and the ADP hold are of their interface.
TEST(avb_entity_kit_two_interfaces, the_lock_timeout_and_the_adp_hold_are_of_their_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    auto& host = kit->host();
    EXPECT_TRUE(host.add_avb_interface("no-such-interface-1").has_value());
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    std::vector<std::pair<bool, uint32_t>> sent1{};
    record_adp(host.components().adp(1), sent1);

    host.hold_adp(1, true);
    host.on_link_up(0, TimePoint{seconds{2}});
    host.on_link_up(1, TimePoint{seconds{2}});
    EXPECT_FALSE(host.adp_owed(0));
    EXPECT_TRUE(host.adp_owed(1));
    host.components().adp(1).tick(TimePoint{seconds{2}});
    EXPECT_TRUE(sent1.empty());  // held for the addresses
    host.release_adp(0, TimePoint{seconds{3}});
    EXPECT_TRUE(host.adp_owed(1));
    host.release_adp(1, TimePoint{seconds{3}});
    EXPECT_FALSE(host.adp_owed(1));
    host.components().adp(1).tick(TimePoint{seconds{3}});
    EXPECT_EQ(sent1.size(), size_t{1});

    host.on_timeout(1, TimePoint{seconds{12}});  // no gPTP lock on interface 1: it waits, still advertised
    EXPECT_EQ(std::string{host.state_string(1)}, std::string{"Init"});
    EXPECT_EQ(std::string{host.state_string(0)}, std::string{"Init"});
    EXPECT_EQ(departures(sent1), size_t{0});
    EXPECT_TRUE(kit.stop(TimePoint{seconds{13}}));
}

// The streams hooks with the interface are told which interface's MSRP advertises; without them
// the hook of interface 0 is told of interface 0 only.
TEST(avb_entity_kit_two_interfaces, the_streams_hooks_are_told_the_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    auto& host = kit->host();
    EXPECT_TRUE(host.add_avb_interface("no-such-interface-1").has_value());
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    host.set_advertise_streams_on({});  // the kit's, for the host's own rule below
    size_t plain = 0;
    host.set_advertise_streams([&plain](TimePoint) { ++plain; });
    host.on_link_up(1, TimePoint{seconds{2}});
    host.on_gptp_announce(1, TimePoint{seconds{3}}, true);
    EXPECT_EQ(plain, size_t{0});
    host.on_link_up(0, TimePoint{seconds{3}});
    host.on_gptp_announce(0, TimePoint{seconds{4}}, true);
    EXPECT_EQ(plain, size_t{1});

    std::vector<uint16_t> told{};
    host.set_advertise_streams_on([&told](uint16_t const i, TimePoint) { told.push_back(i); });
    host.on_link_down(1, TimePoint{seconds{5}});
    host.on_link_up(1, TimePoint{seconds{6}});
    host.on_gptp_announce(1, TimePoint{seconds{6}}, true);
    host.on_link_down(0, TimePoint{seconds{7}});
    host.on_link_up(0, TimePoint{seconds{8}});
    host.on_gptp_announce(0, TimePoint{seconds{8}}, true);
    EXPECT_TRUE(told == (std::vector<uint16_t>{1, 0}));
    EXPECT_EQ(plain, size_t{1});
    EXPECT_TRUE(kit.stop(TimePoint{seconds{9}}));
}

namespace {

Eui48 const MAC_0{0x02, 0x00, 0x00, 0x00, 0x00, 0x10};
Eui48 const MAC_1{0x02, 0x00, 0x00, 0x00, 0x00, 0x11};

/// A kit configuration on two AVB interfaces, interface 1 on a network interface that does not exist.
auto two_interface_config(std::string_view const profile, bool const told_macs = true) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, profile, true);
    config.further_interfaces.push_back({.name = "no-such-interface-1"});
    if (told_macs) {
        config.interface_mac = MAC_0;
        config.further_interfaces.back().mac = MAC_1;
    }
    return config;
}

/// Talker stream 1 of the tone blob moved to AVB interface 1, the redundant peer of stream 0.
void second_stream_on_interface_1(StreamSpecs& specs)
{
    specs[1].avb_interface_index = 1;
    specs[0].redundant_peer = specs[1].index;
    specs[1].redundant_peer = specs[0].index;
}

}  // namespace

// Milan v1.3 5.6.2: every ADPDU of a PAAD-AE has VENDOR_UNIQUE_SUPPORTED and AEM_INTERFACE_INDEX_VALID set, and
// AEM_IDENTIFY_CONTROL_INDEX_VALID with the index of its IDENTIFY control: the ADPDU advertised out of AVB
// interface 1 as much as interface 0's.
TEST(avb_entity_kit_two_interfaces, each_interface_advertises_the_milan_capabilities_and_the_identify_control)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using namespace atdecc::entity_capabilities;
    uint32_t const milan_bits = VENDOR_UNIQUE_SUPPORTED | AEM_INTERFACE_INDEX_VALID;
    KitUnderTest kit{two_interface_config("milan13")};
    auto& components = kit->host().components();
    EXPECT_EQ(components.adp(0).adpdu().entity_capabilities.get() & milan_bits, milan_bits);
    EXPECT_EQ(components.adp(1).adpdu().entity_capabilities.get() & milan_bits, milan_bits);
    EXPECT_EQ(components.adp(1).adpdu().entity_capabilities.get(), components.adp(0).adpdu().entity_capabilities.get());
    EXPECT_TRUE((components.adp(1).adpdu().entity_capabilities.get() & AEM_IDENTIFY_CONTROL_INDEX_VALID) != 0);
    // The tone model's IDENTIFY control is CONTROL 0: an index of 0 says nothing, so the advertiser is asked.
    EXPECT_TRUE(components.adp(1).identify_control_index() == components.adp(0).identify_control_index());
    EXPECT_TRUE(components.adp(1).identify_control_index().has_value());
}

// Milan v1.3 8.3.1: the two AVB interfaces are two Ethernet ports with two MAC addresses. A second
// interface on the first one's network interface, or with its MAC address, does not start; MAC addresses
// that are neither told nor readable are not compared.
TEST(avb_entity_kit_two_interfaces, the_second_interface_is_another_port_with_another_mac)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto const starts = [](AvbEntityAudioIOConfig config) {
        KitUnderTest kit{std::move(config), std::nullopt, second_stream_on_interface_1};
        bool const started = kit.start(TimePoint{std::chrono::seconds{1}});
        if (started) {
            EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
        }
        return started;
    };
    EXPECT_TRUE(starts(two_interface_config("milan13")));
    EXPECT_TRUE(starts(two_interface_config("milan13", false)));  // no MAC known: nothing to compare

    auto same_port = two_interface_config("milan13");
    same_port.further_interfaces.back().name = same_port.interface_name;
    EXPECT_FALSE(starts(std::move(same_port)));

    auto same_mac = two_interface_config("milan13");
    same_mac.further_interfaces.back().mac = same_mac.interface_mac;
    EXPECT_FALSE(starts(std::move(same_mac)));

    auto one_told = two_interface_config("milan13");
    one_told.further_interfaces.back().mac = std::nullopt;  // the other's cannot be read: not compared
    EXPECT_TRUE(starts(std::move(one_told)));
}

// Milan v1.3 8.3.4: each interface is its own gPTP end station with its own ptp4l. Under
// gptp.grandmaster_source=ptp4l interface 1 asks its own socket: by default the one linuxptp4avb's
// gptp@<interface> instance opens; empty leaves it on the Announces it sees.
TEST(avb_entity_kit_two_interfaces, each_interface_asks_its_own_ptp4l)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto const sockets = [](std::string_view const source, std::string_view const uds_1) {
        auto config = two_interface_config("milan13");
        config.gptp_grandmaster_source = std::string{source};
        config.gptp_ptp4l_uds_1 = std::string{uds_1};
        KitUnderTest kit{config, std::nullopt, second_stream_on_interface_1};
        EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
        auto const asked = std::pair{kit->host().ptp4l_socket(0), kit->host().ptp4l_socket(1)};
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
        return asked;
    };
    auto const by_default = sockets("ptp4l", "auto");
    EXPECT_TRUE(by_default.first == std::optional<std::string>{"/var/run/ptp4l"});
    EXPECT_TRUE(by_default.second == std::optional<std::string>{"/var/run/ptp4l-no-such-interface-1"});
    EXPECT_TRUE(sockets("ptp4l", "/run/other-ptp4l").second == std::optional<std::string>{"/run/other-ptp4l"});
    EXPECT_FALSE(sockets("ptp4l", "").second.has_value());
    auto const announces = sockets("announces", "auto");
    EXPECT_FALSE(announces.first.has_value() || announces.second.has_value());

    KitUnderTest one{make_config(2, "milan13")};  // one interface: no socket for a second
    EXPECT_FALSE(one->host().ptp4l_socket(1).has_value());
}

#if defined(__linux__)

// Each interface's grandmaster is the one its own ptp4l follows, whatever the other's follows.
TEST(avb_entity_kit_two_interfaces, interface_1s_grandmaster_comes_from_its_own_ptp4l)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    namespace mts = ptpclient::management_test_support;
    auto const dir = std::filesystem::temp_directory_path() / std::format("kit-ptp4l-two-{}", ::getpid());
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    StandInPtp4l ptp4l_0{dir, "ptp4l"};
    StandInPtp4l ptp4l_1{dir, "ptp4l-1"};
    auto config = two_interface_config("milan13");
    config.gptp_grandmaster_source = "ptp4l";
    config.gptp_ptp4l_uds = ptp4l_0.path;
    config.gptp_ptp4l_uds_1 = ptp4l_1.path;
    KitUnderTest kit{config, std::nullopt, second_stream_on_interface_1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& host = kit->host();
    EXPECT_TRUE(host.net_handlers(1)->gptp_handler().grandmaster_source() == nanoavb::GrandmasterSource::followed);
    Eui64 const on_a{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x00, 0x0A};
    Eui64 const on_b{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x00, 0x0B};

    (void)kit.reactor().poll_once(0);  // each client probes its ptp4l
    EXPECT_TRUE(ptp4l_0.drain() > 0);
    EXPECT_TRUE(ptp4l_1.drain() > 0);
    ptp4l_1.answer(mts::response(ptpclient::management_id::parent_data_set, mts::parent_data(on_b)));
    ptp4l_0.answer(mts::response(ptpclient::management_id::parent_data_set, mts::parent_data(on_a)));
    (void)kit.reactor().poll_once(0);
    EXPECT_EQ(host.net_handlers(0)->gptp_handler().grandmaster_identity().to_eui64(), on_a);
    EXPECT_EQ(host.net_handlers(1)->gptp_handler().grandmaster_identity().to_eui64(), on_b);
    auto const* state = host.ptp4l_state(1);
    EXPECT_TRUE((state != nullptr) && (state->status == ptpclient::PtpManagementStatus::locked));

    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{10}}));
    EXPECT_TRUE(host.ptp4l_state(1) == nullptr);
    std::filesystem::remove_all(dir);
}

#endif

// Milan v1.3 8.3.2.5: a stream's ACMP goes by its interface; its StreamID is that interface's NIC's
// (IEEE 1722-2025 4.4.4.11); GET_MILAN_INFO says REDUNDANCY for an entity running a pair (5.4.4.1).
TEST(avb_entity_kit_two_interfaces, a_stream_on_the_second_interface_is_routed_and_named_by_it)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    auto const& components = kit->host().components();
    auto const s0 = kit.talker_specs()[0].index;
    auto const s1 = kit.talker_specs()[1].index;
    EXPECT_EQ(kit->host().avb_interface_count(), size_t{2});
    EXPECT_EQ(components.talker_stream_interface(s0), uint16_t{0});
    EXPECT_EQ(components.talker_stream_interface(s1), uint16_t{1});
    EXPECT_EQ(components.talker_stream(s0)->stream_id, avb_entity::stream_id_for(MAC_0, s0, 0));
    EXPECT_EQ(components.talker_stream(s1)->stream_id, avb_entity::stream_id_for(MAC_1, s1, 1));
    EXPECT_EQ(components.aem_handler.milan_info()->features_flags & atdecc::MVU_FEATURE_REDUNDANCY, atdecc::MVU_FEATURE_REDUNDANCY);
    EXPECT_EQ(components.msrp(1).domain().sr_class_vid, uint16_t{2});  // each interface's SRP has the configured Domain

    KitUnderTest single{make_config(2, "milan13", true), std::nullopt, second_stream_on_interface_1};
    EXPECT_EQ(single->host().components().aem_handler.milan_info()->features_flags & atdecc::MVU_FEATURE_REDUNDANCY, 0U);
}

// Each interface's MSRP is told, before any link is up, how many talker
// streams it will be handed, and keeps a Talker Advertise record for each:
// the streams a large network declares arrive from link-up on and would
// otherwise take every record before the entity hands its own over. What is
// kept is what is handed over later, interface by interface.
TEST(avb_entity_kit_two_interfaces, each_interface_keeps_a_talker_record_for_each_stream_it_is_handed)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    for (char const* const profile : {"classic", "milan13"}) {
        KitUnderTest kit{two_interface_config(profile), std::nullopt, second_stream_on_interface_1};
        auto const& components = kit->host().components();
        auto const kept_0 = components.msrp(0).talker_records_kept();
        auto const kept_1 = components.msrp(1).talker_records_kept();
        EXPECT_EQ(kept_1, size_t{1});
        EXPECT_EQ(kept_0 + kept_1, kit.talker_specs().size());
        // And for the talker of each of its inputs.
        auto const inputs = components.msrp(0).input_records_kept() + components.msrp(1).input_records_kept();
        EXPECT_EQ(inputs, kit->listener_specs().size());
        // And each interface's MVRP keeps a record for the VLAN of the entity's Domain.
        EXPECT_EQ(components.mvrp(0).vlan_records_kept(), size_t{1});
        EXPECT_EQ(components.mvrp(1).vlan_records_kept(), size_t{1});

        EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
        for (uint16_t const i : {uint16_t{0}, uint16_t{1}}) {
            kit->on_link_up(i, TimePoint{seconds{2}});
            kit->on_gptp_announce(i, TimePoint{seconds{3}}, true);
        }
        EXPECT_EQ(components.msrp(0).talker_streams().size(), kept_0);
        EXPECT_EQ(components.msrp(1).talker_streams().size(), kept_1);
        EXPECT_TRUE(kit.stop(TimePoint{seconds{4}}));
    }
}

// Two interfaces whose MACs cannot be read fall back on the entity id alike: the interface in the
// StreamID keeps their streams apart.
TEST(avb_entity_kit_two_interfaces, two_unreadable_macs_still_name_the_streams_apart)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("milan13", false), std::nullopt, second_stream_on_interface_1};
    auto const& components = kit->host().components();
    auto const id0 = components.talker_stream(kit.talker_specs()[0].index)->stream_id;
    auto const id1 = components.talker_stream(kit.talker_specs()[1].index)->stream_id;
    EXPECT_TRUE(std::ranges::equal(id0.span().first(6), id1.span().first(6)));
    EXPECT_EQ(id0.span()[6], uint8_t{0});
    EXPECT_EQ(id1.span()[6], uint8_t{1});
}

// A model that puts a stream on an AVB_INTERFACE no network interface is configured for does not start.
TEST(avb_entity_kit_two_interfaces, a_stream_on_an_interface_not_configured_refuses_the_start)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{make_config(2, "classic"), std::nullopt, second_stream_on_interface_1};
    EXPECT_FALSE(kit.start(TimePoint{std::chrono::seconds{1}}));
    KitUnderTest two{two_interface_config("classic"), std::nullopt, second_stream_on_interface_1};
    EXPECT_TRUE(two.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(two.stop(TimePoint{std::chrono::seconds{2}}));
}

// The host has one talker stream for each spec and the kit addresses it by the spec's index, so the
// specs are numbered from 0 with none left out. A kit handed specs with an index left out, or one
// given twice, would leave a stream with no stream ID and no destination: it does not start.
TEST(avb_entity_kit, talker_specs_not_numbered_from_0_with_none_left_out_refuse_the_start)
{
    auto const last_one_higher = [](StreamSpecs& specs) { specs.back().index = static_cast<uint16_t>(specs.size()); };
    KitUnderTest gap{make_config(2, "classic"), std::nullopt, last_one_higher};
    EXPECT_FALSE(gap.start(TimePoint{std::chrono::seconds{1}}));

    auto const last_is_0_again = [](StreamSpecs& specs) { specs.back().index = 0; };
    KitUnderTest twice{make_config(2, "classic"), std::nullopt, last_is_0_again};
    EXPECT_FALSE(twice.start(TimePoint{std::chrono::seconds{1}}));

    KitUnderTest whole{make_config(2, "classic")};
    EXPECT_TRUE(whole.talker_specs().size() > 1);
    EXPECT_TRUE(whole.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(whole.stop(TimePoint{std::chrono::seconds{2}}));
}

// Each interface's MSRP declares the streams on that interface, once the interface is Ready.
TEST(avb_entity_kit_two_interfaces, each_interface_declares_its_own_streams)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{two_interface_config("classic"), std::nullopt, second_stream_on_interface_1};
    auto& components = kit->host().components();
    auto const id0 = kit->make_talker_srp_info(kit.talker_specs()[0]).stream_id;
    auto const id1 = kit->make_talker_srp_info(kit.talker_specs()[1]).stream_id;
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));

    kit->on_link_up(1, TimePoint{seconds{2}});
    kit->on_gptp_announce(1, TimePoint{seconds{3}}, true);
    EXPECT_TRUE(components.msrp(1).get_talker_stream(id1) != nullptr);
    EXPECT_TRUE(components.msrp(1).get_talker_stream(id0) == nullptr);
    EXPECT_TRUE(components.msrp(0).get_talker_stream(id1) == nullptr);
    EXPECT_TRUE(components.msrp(0).get_talker_stream(id0) == nullptr);  // interface 0 is not Ready

    kit->on_link_up(0, TimePoint{seconds{4}});
    kit->on_gptp_announce(0, TimePoint{seconds{5}}, true);
    EXPECT_TRUE(components.msrp(0).get_talker_stream(id0) != nullptr);
    EXPECT_TRUE(components.msrp(0).get_talker_stream(id1) == nullptr);
    EXPECT_TRUE(kit.stop(TimePoint{seconds{6}}));
}

namespace {

/// Link Up on @p avb_interface of @p kit at @p seconds, and a grandmaster a second later.
void bring_up_interface(KitUnderTest& kit, uint16_t const avb_interface, int64_t const seconds)
{
    kit->on_link_up(avb_interface, TimePoint{std::chrono::seconds{seconds}});
    kit->on_gptp_announce(avb_interface, TimePoint{std::chrono::seconds{seconds + 1}}, true);
}

}  // namespace

namespace {

/// A two-interface kit on the xdp backend, interface 0 on queue 2 pinning at @p pin_path_0, interface 1
/// on network interface "nosuch-if1" (a name a pin directory can carry).
auto xdp_two_interface_config(std::string const& pin_path_0) -> AvbEntityAudioIOConfig
{
    auto config = two_interface_config("milan13");
    config.net_backend = "xdp";
    config.net_xdp_queue = 2;
    config.net_xdp_pin_path = pin_path_0;
    config.further_interfaces.back().name = "nosuch-if1";
    return config;
}

/// What interface 1's stream port asked for, as @p kit said when it did not open on "nosuch-if1"; empty for none.
[[nodiscard]] auto interface_1_port_refusal(KitUnderTest& kit) -> std::string
{
    auto const lines = ctl_lines_of(kit);
    if (!any_line_has(lines, "stream port 1: xdp on nosuch-if1 did not open")) {
        return {};
    }
    auto const line = std::ranges::find_if(lines, [](std::string const& l) { return l.contains("stream port 1: asked for"); });
    return line != lines.end() ? *line : std::string{};
}

}  // namespace

// Milan v1.3 8.3.4: each AVB interface is a NIC of its own, and the port interface 1 opens asks for
// its own AF_XDP queue and pin directory, not interface 0's.
TEST(avb_entity_kit_two_interfaces, a_further_interface_opens_its_port_on_its_own_xdp_queue_and_pin)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    auto config = xdp_two_interface_config("/no-such-bpffs/xdp-0");
    config.further_interfaces.back().xdp_queue = 5;
    config.further_interfaces.back().xdp_pin_path = "/no-such-bpffs/xdp-1";
    KitUnderTest kit{config};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto const line = interface_1_port_refusal(kit);
    EXPECT_TRUE(line.contains("queue 5 pin '/no-such-bpffs/xdp-1'"));
    EXPECT_FALSE(line.contains("xdp-0"));
    EXPECT_TRUE(kit.stop(TimePoint{seconds{2}}));
}

// A further interface's NIC may carry launch times where interface 0's has none, or the reverse: interface 1's port
// asks for them as its own net.stream_launch_time_1 says, and as stream.launch_time when told nothing.
TEST(avb_entity_kit_two_interfaces, a_further_interface_asks_for_launch_times_as_its_own_nic_has_them)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto const asked = [](bool const primary, std::string const& own) {
        auto config = xdp_two_interface_config("");
        config.stream_launch_time = primary;
        args::ArgumentSpecs specs;
        add_xdp_interface_1_arg_specs(specs, config);
        toml::Table net;
        net.set("stream_launch_time_1", toml::Value{own});
        toml::Table root;
        root.set("net", toml::Value{std::move(net)});
        EXPECT_TRUE(specs.apply(root).has_value());
        KitUnderTest kit{config};
        EXPECT_EQ(kit->launch_time_asked(0), primary);
        return kit->launch_time_asked(1);
    };
    EXPECT_TRUE(asked(false, "true"));
    EXPECT_FALSE(asked(true, "false"));
    EXPECT_TRUE(asked(true, ""));
    EXPECT_FALSE(asked(false, ""));
    EXPECT_FALSE(asked(false, "maybe"));
}

// Told no queue and no pin of its own, interface 1 opens on net_xdp_queue, pinned in its own NIC's
// directory while interface 0 pins, and not pinned while interface 0 does not.
TEST(avb_entity_kit_two_interfaces, a_further_interface_told_none_pins_in_its_own_nics_directory)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
#if defined(__linux__) && defined(HAVE_XDP)
    std::string const own{"queue 2 pin '/sys/fs/bpf/statusbar/nosuch-if1'"};
#else
    std::string const own{"queue 2 pin ''"};  // no XDP in this build: nothing to pin
#endif
    KitUnderTest pinned{xdp_two_interface_config("/no-such-bpffs/xdp-0")};
    EXPECT_TRUE(pinned.start(TimePoint{seconds{1}}));
    EXPECT_TRUE(interface_1_port_refusal(pinned).contains(own));
    EXPECT_TRUE(pinned.stop(TimePoint{seconds{2}}));

    KitUnderTest unpinned{xdp_two_interface_config("")};
    EXPECT_TRUE(unpinned.start(TimePoint{seconds{1}}));
    EXPECT_TRUE(interface_1_port_refusal(unpinned).contains("queue 2 pin ''"));
    EXPECT_TRUE(unpinned.stop(TimePoint{seconds{2}}));
}

// One pin directory is one NIC's program: an interface told interface 0's would replace interface 0's
// program on its next open, so the start refuses it.
TEST(avb_entity_kit_two_interfaces, two_interfaces_pinning_in_one_directory_refuse_the_start)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto config = xdp_two_interface_config("/no-such-bpffs/xdp-0");
    config.further_interfaces.back().xdp_pin_path = "/no-such-bpffs/xdp-0";
    KitUnderTest kit{config};
    EXPECT_FALSE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(any_line_has(ctl_lines_of(kit), "AVB_INTERFACE 1 pins its XDP program where AVB_INTERFACE 0 does"));
}

// An interface the host added and the configuration does not name has no NIC of its own: its stream
// port is not opened, rather than opened on interface 0's NIC and queue.
TEST(avb_entity_kit_two_interfaces, an_interface_the_configuration_does_not_name_opens_no_stream_port)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit->host().add_avb_interface("no-such-interface-1").has_value());
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    EXPECT_TRUE(any_line_has(ctl_lines_of(kit), "stream port 1: no network interface configured for it; not opened"));
    EXPECT_FALSE(kit->stream_port(1).valid());
    EXPECT_TRUE(kit.stop(TimePoint{seconds{2}}));
}

// Every interface's SRP takes the profile's rules and timers, the adoption of its network's Domain
// among them (Milan v1.3 4.2.7.2.1, 8.3.5).
TEST(avb_entity_kit_two_interfaces, each_interfaces_srp_takes_the_profile)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest milan{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    auto const& components = milan->host().components();
    EXPECT_TRUE(components.msrp(1).talker_waits_for_listener());
    EXPECT_TRUE(components.msrp(1).instant_leave());
    EXPECT_TRUE(components.msrp(0).adopts_domain());
    EXPECT_TRUE(components.msrp(1).adopts_domain());
    EXPECT_TRUE(components.msrp(1).mrp_timers().leave_time == nanoavb::MILAN_MRP_TIMERS.leave_time);
    EXPECT_TRUE(components.mvrp(1).mrp_timers().leave_time == nanoavb::MILAN_MRP_TIMERS.leave_time);
    EXPECT_TRUE(nanoavb::MILAN_MRP_TIMERS.leave_time != srp::mrp::TimerConfig{}.leave_time);

    KitUnderTest classic{two_interface_config("classic"), std::nullopt, second_stream_on_interface_1};
    EXPECT_FALSE(classic->host().components().msrp(1).talker_waits_for_listener());
    EXPECT_FALSE(classic->host().components().msrp(1).instant_leave());
    EXPECT_FALSE(classic->host().components().msrp(1).adopts_domain());
}

// Milan v1.3 8.3.5: each network has its own Domain. One an interface adopts moves that interface's
// streams, frames, MVRP and GET_AVB_INFO, and leaves the other interface's on its own.
TEST(avb_entity_kit_two_interfaces, a_domain_is_adopted_on_its_own_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    auto const& components = kit->host().components();
    auto const vlan_of = [&kit, &components](size_t const k) {
        return components.talker_stream(kit.talker_specs()[k].index)->stream_vlan_id;
    };
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(components.mvrp(1).declares_vlan(2));  // the VID in force, registered on each at the start
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5}, 1);
    EXPECT_TRUE(components.mvrp(1).declares_vlan(5));
    EXPECT_FALSE(components.mvrp(1).declares_vlan(2));
    EXPECT_TRUE(components.mvrp(0).declares_vlan(2));
    EXPECT_FALSE(components.mvrp(0).declares_vlan(5));
    EXPECT_EQ(vlan_of(1), uint16_t{5});  // the stream on interface 1
    EXPECT_EQ(vlan_of(0), uint16_t{2});
    EXPECT_EQ(kit->talker().vlan_id(1), uint16_t{5});
    EXPECT_EQ(kit->talker().stream_pcp(1), uint8_t{5});
    EXPECT_EQ(kit->talker().vlan_id(0), uint16_t{2});
    EXPECT_EQ(kit->current_vlan_id(1), uint16_t{5});
    EXPECT_EQ(kit->current_vlan_id(0), uint16_t{2});

    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 4, .sr_class_vid = 9}, 0);
    EXPECT_EQ(vlan_of(0), uint16_t{9});
    EXPECT_EQ(vlan_of(1), uint16_t{5});  // interface 1 keeps its own
    EXPECT_TRUE(components.mvrp(0).declares_vlan(9));
    EXPECT_TRUE(components.mvrp(1).declares_vlan(5));
    EXPECT_FALSE(components.mvrp(1).declares_vlan(9));

    // A restart brings each interface back to the configured Domain, and MVRP registers each one's VID.
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{3}}));
    EXPECT_EQ(kit->current_vlan_id(1), uint16_t{2});
    EXPECT_EQ(kit->talker().vlan_id(1), uint16_t{2});
    EXPECT_TRUE(components.mvrp(1).declares_vlan(2));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

// A start puts each interface's SRP back: addresses an earlier run gave up are valid again.
TEST(avb_entity_kit_two_interfaces, a_restart_holds_the_addresses_valid_on_each_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    auto& components = kit->host().components();
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    components.msrp(1).set_talker_addresses_valid(false);  // what a MAAP stop leaves behind
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{3}}));
    EXPECT_TRUE(components.msrp(1).talker_addresses_valid());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

// The loop's wait counts the MRP timers of every interface.
TEST(avb_entity_kit_two_interfaces, the_control_deadline_counts_each_interfaces_srp)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{two_interface_config("classic"), std::nullopt, second_stream_on_interface_1};
    auto& components = kit->host().components();
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    kit->on_link_up(0, TimePoint{seconds{2}});
    kit->on_link_up(1, TimePoint{seconds{2}});
    TimePoint const later{seconds{1000}};  // all but interface 1's MSRP have their timers far off
    components.msrp(0).tick(later);
    components.mvrp(0).tick(later);
    components.mvrp(1).tick(later);
    auto const msrp1 = components.msrp(1).next_deadline_ns();
    EXPECT_TRUE(msrp1.has_value());
    EXPECT_TRUE(kit->next_control_deadline_ns() == msrp1);
    EXPECT_TRUE(kit.stop(TimePoint{seconds{3}}));
}

// Milan v1.3 4.3.3.1: a probe of the stream on interface 1, arriving there, declares it on interface 1.
TEST(avb_entity_kit_two_interfaces, a_probe_declares_the_stream_on_its_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using nanoavb::TalkerReservationState;
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    auto const& components = kit->host().components();
    auto const id1 = kit->make_talker_srp_info(kit.talker_specs()[1]).stream_id;
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bring_up_interface(kit, 0, 2);
    bring_up_interface(kit, 1, 2);
    EXPECT_TRUE(components.msrp(1).get_talker_stream(id1)->state == TalkerReservationState::Waiting);
    probe_talker_stream(kit, kit.talker_specs()[1].index, TimePoint{std::chrono::seconds{4}}, 1);
    EXPECT_TRUE(components.msrp(1).get_talker_stream(id1)->state == TalkerReservationState::Advertising);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

// EntityUpkeep::attach_interface() gives a further AVB interface its first Link Up and its own link watch, as
// attach() does interface 0's: interface 1 is up and interface 0 is not, until its own Link Up.
TEST(avb_entity_kit_two_interfaces, upkeep_attaches_a_further_interface_s_link)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    auto config = two_interface_config("classic");
    config.further_interfaces.back().name = "lo";  // a link watch needs an interface that exists
    KitUnderTest kit{std::move(config)};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, net::monotonic_ns, 0};
    EXPECT_FALSE(kit->link_up(1));
    EntityUpkeep::attach_interface(reactor, *kit.operator->(), 1, TimePoint{seconds{2}});
    EXPECT_TRUE(kit->link_up(1));
    EXPECT_FALSE(kit->link_up(0));
    EXPECT_TRUE(kit.stop(TimePoint{seconds{3}}));
}

// EntityUpkeep logs interface 0's state by default, as it always has, and the entity's under
// EntityStateRule::every_ready: an entity on two networks that loses interface 0's link logs that
// link's fall by default, and Partial, not Down, under every_ready while interface 1 streams on.
TEST(avb_entity_kit_two_interfaces, upkeep_logs_interface_0_s_state_unless_every_ready)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    auto const lines_under = [](EntityStateRule const rule) {
        auto config = two_interface_config("classic");
        config.further_interfaces.back().name = "lo";
        KitUnderTest kit{std::move(config)};
        kit->host().set_entity_state_rule(rule);
        EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
        LinesSink sink{};
        EntityUpkeep upkeep{*kit.operator->(), sink};
        kit->on_link_up(0, TimePoint{seconds{2}});
        kit->on_link_up(1, TimePoint{seconds{2}});
        kit->on_gptp_announce(0, TimePoint{seconds{3}}, true);
        kit->on_gptp_announce(1, TimePoint{seconds{3}}, true);
        upkeep.tick(3'000'000'000);
        kit->on_link_down(0, TimePoint{seconds{4}});  // interface 0's network fails; interface 1 streams on
        upkeep.tick(4'000'000'000);
        EXPECT_TRUE(kit.stop(TimePoint{seconds{5}}));
        return sink.lines;
    };
    auto const by_default = lines_under(EntityStateRule::furthest);
    EXPECT_TRUE(any_line_has(by_default, "entity: Ready -> "));
    EXPECT_TRUE(any_line_has(by_default, " -> Down"));
    EXPECT_FALSE(any_line_has(by_default, "Partial"));
    auto const every_ready = lines_under(EntityStateRule::every_ready);
    EXPECT_TRUE(any_line_has(every_ready, "entity: Ready -> Partial"));
    EXPECT_FALSE(any_line_has(every_ready, " -> Down"));
}

// Each interface's MAAP acquirer probes on its own link and defends its own block (IEEE 1722-2025
// Annex B on each network). A block defended releases its interface's ENTITY_AVAILABLE, opens the
// gates of its streams, and hands that interface's MSRP its streams once the interface is Ready.
TEST(avb_entity_kit_two_interfaces, each_interface_acquires_its_own_addresses)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    auto config = two_interface_config("classic");
    config.stream_address_mode = "maap";
    config.gate_talker_on_listener = false;
    KitUnderTest kit{std::move(config), std::nullopt, second_stream_on_interface_1};
    auto const& components = kit->host().components();
    auto const s0 = kit.talker_specs()[0].index;
    auto const s1 = kit.talker_specs()[1].index;
    auto const id0 = kit->make_talker_srp_info(kit.talker_specs()[0]).stream_id;
    auto const id1 = kit->make_talker_srp_info(kit.talker_specs()[1]).stream_id;
    auto const raw = realtime::MonotonicRawClock::time_point{seconds{5}};
    HeldMaapPort port0;
    HeldMaapPort port1;
    port0.open(kit->maap(0));
    port1.open(kit->maap(1));
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    EXPECT_EQ(kit->maap(1).avb_interface(), uint16_t{1});

    kit->on_link_up(1, TimePoint{seconds{2}});
    EXPECT_TRUE(kit->link_up(1));
    EXPECT_FALSE(kit->link_up(0));
    EXPECT_TRUE(kit->host().adp_owed(1));
    bring_up_interface(kit, 0, 2);
    kit->on_gptp_announce(1, TimePoint{seconds{3}}, true);
    EXPECT_TRUE(kit->host().adp_owed(0));

    port1.defend(4'000'000'000);
    EXPECT_TRUE(kit->maap(1).ready());
    EXPECT_FALSE(kit->maap(0).ready());
    EXPECT_FALSE(kit->host().adp_owed(1));
    EXPECT_TRUE(kit->host().adp_owed(0));
    EXPECT_TRUE(components.msrp(1).get_talker_stream(id1) != nullptr);
    EXPECT_TRUE(components.msrp(0).get_talker_stream(id0) == nullptr);  // interface 0's block is still being probed
    EXPECT_TRUE(kit->talker_should_transmit(s1, raw));
    EXPECT_FALSE(kit->talker_should_transmit(s0, raw));
    EXPECT_TRUE(kit->talker_gate_open(s1));
    EXPECT_FALSE(kit->talker_gate_open(s0));

    port0.defend(20'000'000'000);
    EXPECT_FALSE(kit->host().adp_owed(0));
    EXPECT_TRUE(components.msrp(0).get_talker_stream(id0) != nullptr);
    EXPECT_TRUE(kit->talker_should_transmit(s0, raw));

    kit->on_link_down(1, TimePoint{seconds{40}});
    EXPECT_FALSE(kit->link_up(1));
    EXPECT_TRUE(kit->link_up(0));
    EXPECT_TRUE(kit.stop(TimePoint{seconds{41}}));
}

/// A MAAP kit on two interfaces, its acquirers' handlers held by @p port0 and @p port1, started.
namespace {
void start_with_held_maap(KitUnderTest& kit, HeldMaapPort& port0, HeldMaapPort& port1)
{
    port0.open(kit->maap(0));
    port1.open(kit->maap(1));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
}

auto two_interface_maap_config(std::string_view const profile) -> AvbEntityAudioIOConfig
{
    auto config = two_interface_config(profile);
    config.stream_address_mode = "maap";
    return config;
}
}  // namespace

// Interface 1's block defended or lost says so to interface 1's MSRP alone (Milan v1.3 4.3.3.1).
TEST(avb_entity_kit_two_interfaces, a_block_defended_or_lost_is_told_to_its_interfaces_msrp)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_maap_config("classic"), std::nullopt, second_stream_on_interface_1};
    auto& components = kit->host().components();
    HeldMaapPort port0;
    HeldMaapPort port1;
    start_with_held_maap(kit, port0, port1);
    components.msrp(1).set_talker_addresses_valid(false);
    port1.defend(2'000'000'000);
    EXPECT_TRUE(components.msrp(1).talker_addresses_valid());
    port1.handler->port_operational(20'000'000'000);  // a Link Up re-probes the range: lost until defended again
    EXPECT_FALSE(components.msrp(1).talker_addresses_valid());
    EXPECT_TRUE(components.msrp(0).talker_addresses_valid());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{30}}));
}

// A Link Up holds the first ENTITY_AVAILABLE of its interface while that interface's block is not defended.
TEST(avb_entity_kit_two_interfaces, a_link_up_holds_adp_by_its_own_interfaces_block)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_maap_config("classic"), std::nullopt, second_stream_on_interface_1};
    HeldMaapPort port0;
    HeldMaapPort port1;
    start_with_held_maap(kit, port0, port1);
    port0.defend(2'000'000'000);
    kit->on_link_up(0, TimePoint{std::chrono::seconds{20}});
    kit->on_link_up(1, TimePoint{std::chrono::seconds{20}});
    EXPECT_FALSE(kit->host().adp_owed(0));
    EXPECT_TRUE(kit->host().adp_owed(1));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{30}}));
}

// Milan v1.3 5.5.4.1 step 3 per interface: a probe of a stream whose interface has no block defended
// is told TALKER_DEST_MAC_FAIL; one on the interface whose block is defended is answered.
TEST(avb_entity_kit_two_interfaces, a_probe_is_answered_by_its_interfaces_block)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_maap_config("milan13"), std::nullopt, second_stream_on_interface_1};
    HeldMaapPort port0;
    HeldMaapPort port1;
    start_with_held_maap(kit, port0, port1);
    port0.defend(2'000'000'000);
    bring_up_interface(kit, 0, 20);
    bring_up_interface(kit, 1, 20);
    std::vector<atdecc::AcmpCommandResponse> sent{};
    kit->host().components().milan_acmp_talker->set_tx_response([&sent](atdecc::AcmpCommandResponse const& pdu) {
        sent.push_back(pdu);
        return true;
    });
    probe_talker_stream(kit, kit.talker_specs()[0].index, TimePoint{std::chrono::seconds{22}}, 0);
    EXPECT_TRUE((!sent.empty()) && (sent.back().status() == atdecc::ACMP_STATUS_SUCCESS));
    probe_talker_stream(kit, kit.talker_specs()[1].index, TimePoint{std::chrono::seconds{23}}, 1);
    EXPECT_TRUE((!sent.empty()) && (sent.back().status() == atdecc::ACMP_STATUS_TALKER_DEST_MAC_FAIL));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{30}}));
}

// An interface with no stream output on it acquires nothing: no MAAP socket is opened for it.
TEST(avb_entity_kit_two_interfaces, an_interface_without_streams_acquires_no_addresses)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_maap_config("classic")};  // every stream on interface 0
    HeldMaapPort port0;
    port0.open(kit->maap(0));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));  // interface 1's socket would not open
    EXPECT_TRUE(kit->maap(1).ready());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

// Each interface saves the block it defends in a range file of its own: interface 0's as before,
// a further interface's with its index after a dot.
TEST(avb_entity_kit_two_interfaces, each_interface_saves_its_own_range)
{
    SKIP_WITHOUT_STATE_STORE();
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    StateDir const dir{"statusbar_state_dir_two_interface_range_functional_test"};
    auto config = two_interface_config("classic");
    config.stream_address_mode = "maap";
    config.state_dir = dir.state.string();
    auto const entity_dir = dir.state / entity_state_dir_name(config.entity_id);
    KitUnderTest kit{config, std::nullopt, second_stream_on_interface_1};
    HeldMaapPort port0;
    HeldMaapPort port1;
    port0.open(kit->maap(0));
    port1.open(kit->maap(1));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    port1.defend(2'000'000'000);
    EXPECT_TRUE(std::filesystem::exists(entity_dir / (std::string{entity_state_file::MAAP_RANGE} + ".1")));
    EXPECT_FALSE(std::filesystem::exists(entity_dir / entity_state_file::MAAP_RANGE));
    port0.defend(20'000'000'000);
    EXPECT_TRUE(std::filesystem::exists(entity_dir / entity_state_file::MAAP_RANGE));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{40}}));
}

// A stream's frames go out of the stream port of its interface, from that port's address; the other
// port carries none of them. Both ports are test ports the host opens before the start; the stop
// closes both.
TEST(avb_entity_kit_two_interfaces, a_streams_frames_go_out_of_its_interfaces_port)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    Eui48 const port_0_mac{0x02, 0x00, 0x00, 0x00, 0x00, 0x21};
    Eui48 const port_1_mac{0x02, 0x00, 0x00, 0x00, 0x00, 0x22};
    KitUnderTest kit{two_interface_config("classic"), std::nullopt, [](StreamSpecs& specs) {
                         for (auto& spec : specs) {
                             spec.avb_interface_index = spec.format.kind == StreamKind::aaf ? 1 : 0;
                         }
                     }};
    EXPECT_TRUE(kit->stream_port(0).open_test({.hardware_address = port_0_mac}).has_value());
    EXPECT_TRUE(kit->stream_port(1).open_test({.hardware_address = port_1_mac, .interface_index = 2}).has_value());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto* const wire0 = kit->stream_port(0).test_port();
    auto* const wire1 = kit->stream_port(1).test_port();
    auto* const aaf = kit->talker().slot_of(StreamKind::aaf);
    auto* const am824 = kit->talker().slot_of(StreamKind::am824);
    EXPECT_TRUE((wire0 != nullptr) && (wire1 != nullptr) && (aaf != nullptr) && (am824 != nullptr));
    if ((wire0 == nullptr) || (wire1 == nullptr) || (aaf == nullptr) || (am824 == nullptr)) {
        return;
    }
    auto const source_of = [](auto const& frame) {
        Eui48 mac{};
        std::ranges::copy(std::span<uint8_t const>{frame.data(), frame.size()}.subspan(6, 6), mac.span().begin());
        return mac;
    };

    std::vector<float> const aaf_audio(size_t{aaf->aaf_samples} * aaf->spec.format.channels);
    kit->talker().transmit_aaf(*aaf, kit->talker().presentation_for(0), aaf->aaf_samples, aaf_audio);
    auto const on1 = wire1->pop_tx();
    EXPECT_TRUE(on1.has_value() && (source_of(on1->frame) == port_1_mac));
    EXPECT_FALSE(wire0->pop_tx().has_value());

    std::vector<float> const am824_audio(size_t{6} * am824->spec.format.channels);
    kit->talker().transmit_am824(*am824, kit->talker().presentation_for(0), 6, am824_audio);
    auto const on0 = wire0->pop_tx();
    EXPECT_TRUE(on0.has_value() && (source_of(on0->frame) == port_0_mac));
    EXPECT_FALSE(wire1->pop_tx().has_value());

    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_FALSE(kit->stream_port(1).valid());
}

namespace {

/// The unsolicited GET_AS_PATH responses among @p sent for AVB_INTERFACE @p index.
auto as_path_notifications(std::vector<std::vector<uint8_t>> const& sent, uint16_t const index) -> int
{
    int found = 0;
    for (auto const& frame : sent) {
        atdecc::AemDu header{};
        span_load(header, std::span<uint8_t const>{frame});
        atdecc::aem::AemGetAsPathCommandPayload named{};
        span_load(named, std::span<uint8_t const>{frame}.subspan(atdecc::AemDu::LENGTH));
        bool const is_as_path = header.is_unsolicited() && header.command_code() == atdecc::AEM_COMMAND_GET_AS_PATH;
        found += is_as_path && named.descriptor_index.get() == index ? 1 : 0;
    }
    return found;
}

/// AVB interface @p i of @p kit told at @p now_ns (AvbEntityHost::tell_gptp) that its stack names @p grandmaster
/// (unset: none) in @p domain, through @p hops (the path trace after the grandmaster).
void report_stack(
    KitUnderTest& kit,
    uint16_t const i,
    int64_t const now_ns,
    Eui64 const& grandmaster,
    std::initializer_list<Eui64> const hops = {},
    uint8_t const domain = 0)
{
    nanoavb::FollowedGrandmaster told{.identity = gptp::ClockIdentity{grandmaster}, .domain_number = domain};
    told.path_trace = nanoavb::AsPath{};
    told.path_trace->push_back(grandmaster);
    for (auto const& hop : hops) {
        told.path_trace->push_back(hop);
    }
    kit->host().tell_gptp(i, now_ns, told, {}, std::nullopt);
}

/// AVB_INTERFACE @p index's GET_AS_PATH answer, grandmaster first.
auto as_path_ids(KitUnderTest& kit, uint16_t const index) -> std::vector<uint64_t>
{
    nanoavb::AsPath path{};
    EXPECT_TRUE(kit->host().as_path(index, path));
    std::vector<uint64_t> ids;
    std::ranges::transform(path, std::back_inserter(ids), [](Eui64 const& id) { return id.to_uint64(); });
    return ids;
}

/// two_interface_config() whose model has AVB_INTERFACE 1 too (a copy of 0), so controllers may ask for its state.
auto two_avb_interface_config() -> AvbEntityAudioIOConfig
{
    auto config = two_interface_config("milan13");
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{config.descriptor_storage_blob});
    EXPECT_TRUE(storage.has_value());
    nanoavb::AemBlobWriter writer;
    storage->for_each_descriptor(
        [&writer](uint16_t const c, uint16_t const type, uint16_t const index, std::span<uint8_t const> bytes) {
            writer.add(c, type, index, bytes);
            if (type == atdecc::aem::DESCRIPTOR_AVB_INTERFACE && index == 0) {
                std::vector<uint8_t> second(bytes.begin(), bytes.end());
                second.at(3) = 1;  // descriptor_index
                writer.add(c, type, 1, second);
            }
        });
    config.descriptor_storage_blob = writer.write();
    return config;
}

constexpr Eui64 GM_A{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0A};
constexpr Eui64 GM_B{0x00, 0x1D, 0xC1, 0xFF, 0xFE, 0x00, 0x00, 0x0B};
constexpr Eui64 BRIDGE_A{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0xA1};
constexpr Eui64 BRIDGE_B{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0xB1};

}  // namespace

// One gPTP stack per AVB interface (Milan v1.3 8.3.4: each network has its own grandmaster and path): interface 1
// told by its stack from its start beside interface 0's Announces; its lock, grandmaster and path are its own, and a
// change on it notifies interface 1's GET_AS_PATH and GET_AVB_INFO alone.
TEST(avb_entity_kit_two_interfaces, a_told_stack_on_interface_1_beside_the_announces_on_0)
{
    using nanoavb::GrandmasterSource;
    KitUnderTest kit{two_avb_interface_config(), std::nullopt, second_stream_on_interface_1};
    kit->host().tell_gptp_from_start(1);
    kit->host().tell_gptp_from_start(nanoavb::MAX_AVB_INTERFACES);  // no such interface: ignored
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(kit->host().net_handlers(0)->gptp_handler().grandmaster_source() == GrandmasterSource::announces);
    EXPECT_TRUE(kit->host().net_handlers(1)->gptp_handler().grandmaster_source() == GrandmasterSource::followed);
    std::vector<std::vector<uint8_t>> sent;
    record_notifications(kit, TALKER_ID, sent);

    bring_up_interface(kit, 0, 2);  // locked by interface 0's Announce events, as before
    bring_up_interface(kit, 1, 2);  // interface 1's are ignored: its stack names nothing yet
    EXPECT_TRUE(kit->host().gptp_locked(0));
    EXPECT_FALSE(kit->host().gptp_locked(1));
    int const paths_0 = as_path_notifications(sent, 0);
    int const infos_0 = avb_info_notifications(sent, 0);
    int const infos_1 = avb_info_notifications(sent, 1);

    report_stack(kit, 1, 3'000'000'000, GM_B, {BRIDGE_B});
    EXPECT_TRUE(kit->host().gptp_locked(1));
    EXPECT_EQ(kit->host().avb_info(1).gptp_grandmaster_id.to_uint64(), GM_B.to_uint64());
    EXPECT_TRUE(as_path_ids(kit, 1).size() >= 2 && as_path_ids(kit, 1)[1] == BRIDGE_B.to_uint64());
    EXPECT_EQ(as_path_notifications(sent, 1), 1);
    EXPECT_TRUE(avb_info_notifications(sent, 1) > infos_1);
    EXPECT_EQ(as_path_notifications(sent, 0), paths_0);
    EXPECT_EQ(avb_info_notifications(sent, 0), infos_0);

    report_stack(kit, 1, 4'000'000'000, Eui64{});  // network B's stack names none: interface 1 unlocks, 0 stays
    EXPECT_FALSE(kit->host().gptp_locked(1));
    EXPECT_TRUE(kit->host().gptp_locked(0));
    EXPECT_EQ(as_path_notifications(sent, 0), paths_0);
    EXPECT_EQ(avb_info_notifications(sent, 0), infos_0);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

// Both interfaces told by their own stacks: each locks on its own stack's grandmaster, reports its own grandmaster and
// path, and a change on one tells the controllers of that interface only.
TEST(avb_entity_kit_two_interfaces, each_interface_follows_its_own_told_stack)
{
    KitUnderTest kit{two_avb_interface_config(), std::nullopt, second_stream_on_interface_1};
    kit->host().tell_gptp_from_start(0);
    kit->host().tell_gptp_from_start(1);
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    std::vector<std::vector<uint8_t>> sent;
    record_notifications(kit, TALKER_ID, sent);
    bring_up_interface(kit, 0, 2);
    bring_up_interface(kit, 1, 2);
    EXPECT_FALSE(kit->host().gptp_locked(0));  // Announce events change nothing under a told stack
    EXPECT_FALSE(kit->host().gptp_locked(1));

    report_stack(kit, 0, 3'000'000'000, GM_A, {BRIDGE_A});
    EXPECT_TRUE(kit->host().gptp_locked(0));
    EXPECT_FALSE(kit->host().gptp_locked(1));
    report_stack(kit, 1, 3'000'000'001, GM_B, {BRIDGE_B});
    EXPECT_TRUE(kit->host().gptp_locked(1));
    EXPECT_EQ(kit->host().avb_info(0).gptp_grandmaster_id.to_uint64(), GM_A.to_uint64());
    EXPECT_EQ(kit->host().avb_info(1).gptp_grandmaster_id.to_uint64(), GM_B.to_uint64());
    EXPECT_TRUE(as_path_ids(kit, 0).size() >= 2 && as_path_ids(kit, 0)[1] == BRIDGE_A.to_uint64());
    EXPECT_TRUE(as_path_ids(kit, 1).size() >= 2 && as_path_ids(kit, 1)[1] == BRIDGE_B.to_uint64());
    int const paths_0 = as_path_notifications(sent, 0);
    int const infos_0 = avb_info_notifications(sent, 0);

    report_stack(kit, 1, 4'000'000'000, GM_B);  // network B's path shortens: interface 1 alone is told
    EXPECT_EQ(as_path_notifications(sent, 0), paths_0);
    EXPECT_EQ(avb_info_notifications(sent, 0), infos_0);
    EXPECT_EQ(as_path_notifications(sent, 1), 2);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

namespace {

/// The unsolicited GET_AVB_INFO responses among @p sent for AVB_INTERFACE @p index, in order.
auto avb_info_notified(std::vector<std::vector<uint8_t>> const& sent, uint16_t const index)
    -> std::vector<atdecc::aem::AemAvbInfoPayload>
{
    std::vector<atdecc::aem::AemAvbInfoPayload> found;
    for (auto const& frame : sent) {
        atdecc::AemDu header{};
        span_load(header, std::span<uint8_t const>{frame});
        bool const is_avb_info = header.is_unsolicited() && header.command_code() == atdecc::AEM_COMMAND_GET_AVB_INFO &&
            frame.size() >= atdecc::AemDu::LENGTH + atdecc::aem::AemAvbInfoPayload::LENGTH;
        atdecc::aem::AemAvbInfoPayload info{};
        if (is_avb_info) {
            span_load(info, std::span<uint8_t const>{frame}.subspan(atdecc::AemDu::LENGTH));
        }
        if (is_avb_info && info.descriptor_index.get() == index) {
            found.push_back(info);
        }
    }
    return found;
}

}  // namespace

// A stack telling interface 1 a grandmaster, and its loss, is notified in GET_AVB_INFO, the last notification carrying
// the grandmaster with the AS_CAPABLE the lock brings (Milan v1.3 Table 5.20), and interface 1's ADP names that
// grandmaster and domain (IEEE 1722.1-2021 Clause 6.2.2.16); interface 0's is left alone.
TEST(avb_entity_kit_two_interfaces, a_told_stack_on_interface_1_is_notified_and_its_adp)
{
    KitUnderTest kit{two_avb_interface_config(), std::nullopt, second_stream_on_interface_1};
    kit->host().tell_gptp_from_start(1);
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    std::vector<std::vector<uint8_t>> sent;
    record_notifications(kit, TALKER_ID, sent);
    bring_up_interface(kit, 0, 2);
    bring_up_interface(kit, 1, 2);
    auto const& adp_1 = kit->host().components().adp(1).adpdu();
    size_t const before = avb_info_notified(sent, 1).size();

    report_stack(kit, 1, 3'000'000'000, GM_B, {BRIDGE_B}, 3);
    auto notified = avb_info_notified(sent, 1);
    EXPECT_TRUE(notified.size() > before);
    EXPECT_TRUE(notified.back().is_as_capable());
    EXPECT_EQ(notified.back().gptp_grandmaster_id.to_uint64(), GM_B.to_uint64());
    EXPECT_EQ(adp_1.gptp_grandmaster_id.to_uint64(), GM_B.to_uint64());
    EXPECT_EQ(adp_1.gptp_domain_number.get(), 3);
    EXPECT_NE(kit->host().components().adp(0).adpdu().gptp_grandmaster_id.to_uint64(), GM_B.to_uint64());

    size_t const named = notified.size();
    report_stack(kit, 1, 4'000'000'000, Eui64{});  // lost
    notified = avb_info_notified(sent, 1);
    EXPECT_TRUE(notified.size() > named);
    EXPECT_FALSE(notified.back().is_as_capable());
    EXPECT_EQ(notified.back().gptp_grandmaster_id.to_uint64(), uint64_t{0});
    EXPECT_EQ(adp_1.gptp_grandmaster_id.to_uint64(), uint64_t{0});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

// IEEE 802.1Q 35.2.2.8 on the stream of interface 1: a restart with another address holds it back on
// interface 1's MSRP, its gate shut, the stream of interface 0 running, and the file keeps the old line.
TEST(avb_entity_kit_two_interfaces, a_changed_stream_on_interface_1_is_held_back_there)
{
    SKIP_WITHOUT_STATE_STORE();
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    StateDir const dir{"statusbar_state_dir_two_interface_hold_functional_test"};
    auto config = talker_config(dir, false);
    config.further_interfaces.push_back({.name = "no-such-interface-1", .mac = MAC_1});
    auto const raw = [](int64_t const seconds) { return realtime::MonotonicRawClock::time_point{std::chrono::seconds{seconds}}; };
    SavedTalkerAdvertises declared{};
    {
        KitUnderTest first{config, std::nullopt, second_stream_on_interface_1};
        EXPECT_TRUE(first.start(TimePoint{std::chrono::seconds{1}}));
        bring_up_interface(first, 0, 2);
        bring_up_interface(first, 1, 2);
        end_cycle_at(first, 4);
        declared = *load_talker_advertises(talker_advertises_path(dir, config));
        EXPECT_TRUE(first.stop(TimePoint{std::chrono::seconds{5}}));
    }
    KitUnderTest changed{config, std::nullopt, second_stream_on_interface_1};
    auto const s0 = changed.talker_specs()[0];
    auto const s1 = changed.talker_specs()[1];
    auto const id1 = changed->make_talker_srp_info(s1).stream_id;
    auto before = declared;
    auto* const line = std::ranges::find(before, id1.to_uint64(), &SavedTalkerAdvertise::stream_id);
    EXPECT_TRUE(line != before.end());
    line->dest_address ^= 0x40U;
    EXPECT_TRUE(save_talker_advertises(talker_advertises_path(dir, config), before).has_value());

    EXPECT_TRUE(changed.start(TimePoint{std::chrono::seconds{1}}));
    bring_up_interface(changed, 0, 2);
    bring_up_interface(changed, 1, 2);
    end_cycle_at(changed, 4);
    auto const& components = changed->host().components();
    EXPECT_TRUE(components.msrp(1).talker_held(id1));
    EXPECT_FALSE(components.msrp(0).talker_held(id1));
    EXPECT_FALSE(changed->talker_should_transmit(s1.index, raw(4)));
    EXPECT_TRUE(changed->talker_should_transmit(s0.index, raw(4)));
    auto const kept = load_talker_advertises(talker_advertises_path(dir, config));
    EXPECT_TRUE(kept.has_value() && (std::ranges::find(*kept, *line) != kept->end()));
    EXPECT_TRUE(changed.stop(TimePoint{std::chrono::seconds{5}}));
}

// Milan v1.3 5.5.4.1 step 3 on two networks: addresses lost on interface 1 fail the probes of its
// stream alone.
TEST(avb_entity_kit_two_interfaces, addresses_lost_on_one_interface_fail_its_streams_alone)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bring_up_interface(kit, 0, 2);
    bring_up_interface(kit, 1, 2);
    std::vector<atdecc::AcmpCommandResponse> sent{};
    kit->host().components().milan_acmp_talker->set_tx_response([&sent](atdecc::AcmpCommandResponse const& pdu) {
        sent.push_back(pdu);
        return true;
    });
    kit->host().components().msrp(1).set_talker_addresses_valid(false);  // a conflict on interface 1's network
    probe_talker_stream(kit, kit.talker_specs()[0].index, TimePoint{std::chrono::seconds{4}}, 0);
    EXPECT_TRUE((!sent.empty()) && (sent.back().status() == atdecc::ACMP_STATUS_SUCCESS));
    probe_talker_stream(kit, kit.talker_specs()[1].index, TimePoint{std::chrono::seconds{5}}, 1);
    EXPECT_TRUE((!sent.empty()) && (sent.back().status() == atdecc::ACMP_STATUS_TALKER_DEST_MAC_FAIL));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{6}}));
}

// Milan v1.3 8.2.4: a stream input on AVB_INTERFACE 1 is the secondary network's. The kit takes it, routes its ACMP
// there and starts; with no network interface for AVB_INTERFACE 1 it does not.
TEST(avb_entity_kit_two_interfaces, a_stream_input_on_interface_1_is_taken_and_routed_there)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto const input_on_1 = [](StreamSpecs& specs) { specs[0].avb_interface_index = 1; };
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, {}, input_on_1};
    auto const& components = kit->host().components();
    auto const input = kit->listener_specs()[0].index;
    EXPECT_EQ(components.listener_stream_interface(input), uint16_t{1});
    EXPECT_EQ(components.milan_acmp_listener->sink_interface(input), uint16_t{1});
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));

    KitUnderTest alone{make_config(2, "milan13", true), std::nullopt, {}, input_on_1};
    EXPECT_FALSE(alone.start(TimePoint{std::chrono::seconds{1}}));
}

namespace {

constexpr Eui64 REDUNDANT_TALKER{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x00, 0x10};
constexpr Eui64 TALKER_STREAM_1{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x10, 0x00, 0x01};
constexpr Eui48 TALKER_DEST_1{0x91, 0xE0, 0xF0, 0x00, 0xAA, 0x01};
constexpr Eui64 SECONDARY_GM{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x00, 0x00, 0x01};

/// The MAC REDUNDANT_TALKER's frames come from on interface 1's network.
constexpr Eui48 REDUNDANT_TALKER_MAC{0x02, 0, 0, 0, 0, 0x10};

/// One frame an ATDECC handler sent: where to, and its octets from the subtype on.
struct SentFrame
{
    Eui48 dest{};
    std::vector<uint8_t> octets{};
};

/// What AVB interface @p avb_interface's ATDECC handler of @p kit sends from here on is kept in @p sent.
void tap_atdecc(KitUnderTest& kit, uint16_t const avb_interface, std::vector<SentFrame>& sent)
{
    kit->host()
        .net_handlers(avb_interface)
        ->atdecc_handler()
        .set_send_tap([&sent](Eui48 const& dest, std::span<uint8_t const> const frame) {
            sent.push_back(SentFrame{.dest = dest, .octets = {frame.begin(), frame.end()}});
            return true;
        });
}

/// The ACMP PDUs among the ATDECC @p frames.
auto acmp_pdus(std::vector<SentFrame> const& frames) -> std::vector<atdecc::AcmpCommandResponse>
{
    std::vector<atdecc::AcmpCommandResponse> pdus{};
    for (auto const& frame : frames) {
        if ((frame.octets.size() >= atdecc::AcmpDu::LENGTH) && (frame.octets[0] == avtp::AvtpSubtype::acmp)) {
            atdecc::AcmpDu du{};
            span_load(du, std::span<uint8_t const>{frame.octets});
            pdus.push_back(atdecc::acmp_command_response_from_pdu(du));
        }
    }
    return pdus;
}

/// The GET_MAX_TRANSIT_TIME commands among the ATDECC @p frames.
auto transit_time_reads(std::vector<SentFrame> const& frames) -> std::vector<SentFrame>
{
    std::vector<SentFrame> reads{};
    for (auto const& frame : frames) {
        if ((frame.octets.size() < atdecc::AemDu::LENGTH) || (frame.octets[0] != avtp::AvtpSubtype::aecp)) {
            continue;
        }
        atdecc::AemDu header{};
        span_load(header, std::span<uint8_t const>{frame.octets}.first(atdecc::AemDu::LENGTH));
        if (header.command_code() == atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME) {
            reads.push_back(frame);
        }
    }
    return reads;
}

/// REDUNDANT_TALKER's ENTITY_AVAILABLE number @p available_index, heard by @p kit on interface 1 at @p now.
void redundant_talker_advertises(KitUnderTest& kit, uint32_t const available_index, TimePoint const now)
{
    atdecc::AdpDu adp{};
    adp.init_entity_available(REDUNDANT_TALKER, 5);
    adp.available_index = available_index;
    adp.gptp_grandmaster_id = gptp::ClockIdentity{SECONDARY_GM};
    std::array<uint8_t, atdecc::AdpDu::LENGTH> frame{};
    span_store(std::span<uint8_t>{frame}, adp);
    kit->host().net_handlers(1)->atdecc_handler().dispatch_frame(ns_of(now), REDUNDANT_TALKER_MAC, frame);
}

/// Stream input @p input of @p kit, which is on AVB interface 1, bound to REDUNDANT_TALKER's stream output 1 and
/// settled on its answer to the probe, which is looked for in @p sent_1 (interface 1's frames). Whether it probed.
auto settle_input_on_interface_1(KitUnderTest& kit, uint16_t const input, std::vector<SentFrame> const& sent_1) -> bool
{
    using std::chrono::seconds;
    auto& components = kit->host().components();
    nanoavb::report_grandmaster(components, gptp::ClockIdentity{SECONDARY_GM}, 0, 1);  // interface 1's network
    nanoavb::report_grandmaster(components, gptp::ClockIdentity{Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x00, 0x00, 0x09}}, 0, 0);
    redundant_talker_advertises(kit, 1, TimePoint{seconds{2}});

    atdecc::AcmpCommandResponse bind{};
    bind.init_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
    bind.controller_entity_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    bind.talker_entity_id = REDUNDANT_TALKER;
    bind.talker_unique_id = 1;
    bind.listener_entity_id = components.acmp_listener.entity_id();
    bind.listener_unique_id = input;
    receive_acmp(kit, bind, TimePoint{seconds{3}}, 0);  // a controller on the primary network binds the secondary sink
    // Its talker's ADP heard on interface 1 discovers it, interface 1's grandmaster being the talker's (8.3.4).
    redundant_talker_advertises(kit, 2, TimePoint{seconds{3}});
    EXPECT_EQ(components.milan_acmp_listener->sink(input)->discovery_state(), atdecc::MilanDiscoveryState::TkDiscovered);

    auto const pdus = acmp_pdus(sent_1);
    auto const probe = std::ranges::find_if(
        pdus, [](auto const& pdu) { return pdu.message_type() == atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND; });
    EXPECT_TRUE(probe != pdus.end());  // discovered on interface 1's grandmaster: probed out of interface 1
    if (probe == pdus.end()) {
        return false;
    }
    auto answer = *probe;
    answer.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    answer.stream_id = TALKER_STREAM_1;
    answer.stream_dest_mac = TALKER_DEST_1;
    answer.stream_vlan_id = 2;
    receive_acmp(kit, answer, TimePoint{seconds{3}}, 1);
    return true;
}

/// A bridge on interface 1's network registers @p talker's Talker Advertise with @p kit's MSRP there.
void bridge_on_interface_1_declares(KitUnderTest& kit, nanoavb::TalkerStreamSrpInfo const& talker, TimePoint now)
{
    std::vector<std::vector<uint8_t>> out;
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&out](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};
    bridge.set_domain(DomainInfo{.sr_class_id = 6, .sr_class_priority = 3, .sr_class_vid = 2});
    (void)bridge.declare_domain(now);
    (void)bridge.talker_advertise(talker, now);
    auto& msrp = kit->host().components().msrp(1);
    for (int round = 0; round < 6; ++round) {
        now += std::chrono::milliseconds{120};
        bridge.tick(now);
        msrp.tick(now);
        for (auto const& packet : out) {
            msrp.receive_packet(packet, now);
            EXPECT_EQ(msrp.malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
        out.clear();
    }
}

}  // namespace

// Milan v1.3 8.3 for a redundant listener: a sink on AVB interface 1 discovers its talker by interface 1's ADP against
// interface 1's grandmaster, probes it there, settles, and finds its Talker attribute registered by interface 1's MSRP.
TEST(avb_entity_kit_two_interfaces, a_sink_on_interface_1_settles_on_what_interface_1_registers)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{
        two_interface_config("milan13"), std::nullopt, {}, [](StreamSpecs& specs) { specs[0].avb_interface_index = 1; }};
    auto& components = kit->host().components();
    auto const input = kit->listener_specs()[0].index;
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    std::vector<SentFrame> sent_1{};
    tap_atdecc(kit, 1, sent_1);
    if (!settle_input_on_interface_1(kit, input, sent_1)) {
        return;
    }
    auto const* const sink = components.milan_acmp_listener->sink(input);
    EXPECT_EQ(sink->state(), atdecc::MilanSinkState::SettledNoRsv);

    nanoavb::TalkerStreamSrpInfo talker{};
    (void)tsn::load_unchecked(TALKER_STREAM_1.span(), &talker.stream_id);
    talker.dest_address = TALKER_DEST_1;
    talker.vlan_id = 2;
    talker.max_frame_size = 64;
    talker.max_interval_frames = 1;
    talker.accumulated_latency = 12'345;
    bridge_on_interface_1_declares(kit, talker, TimePoint{seconds{4}});
    EXPECT_EQ(sink->state(), atdecc::MilanSinkState::SettledRsvOk);

    // Milan v1.3 Table 5.8: GET_STREAM_INFO of the input reports the Talker attribute interface 1 registers.
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, atdecc::aem::AemGetStreamInfoCommandPayload::LENGTH);
    header.controller_entity_id = CONTROLLER_ID;
    atdecc::aem::AemGetStreamInfoCommandPayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_INPUT, .descriptor_index = input};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(components.aem_handler.handle_command(header, make_const_span(asked), out).status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemStreamInfoPayload info{};
    span_load(info, std::span<uint8_t const>{out}.first(atdecc::aem::AemStreamInfoPayload::LENGTH));
    EXPECT_EQ(info.msrp_accumulated_latency.get(), 12'345U);
    EXPECT_TRUE(kit.stop(TimePoint{seconds{6}}));
}

// A stream input's talker is on that input's network. The offset of a sink on AVB interface 1 is read there: the
// GET_MAX_TRANSIT_TIME goes out of interface 1 to the MAC interface 1's ADP learned, with interface 0 hearing no
// talker at all, and the answer interface 1 receives is the one told.
TEST(avb_entity_kit_two_interfaces, a_sink_on_interface_1_has_its_talkers_offset_read_through_interface_1)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    KitUnderTest kit{
        two_interface_config("milan13"), std::nullopt, {}, [](StreamSpecs& specs) { specs[0].avb_interface_index = 1; }};
    auto const input = kit->listener_specs()[0].index;
    std::vector<std::pair<uint16_t, std::optional<uint64_t>>> told{};
    kit->set_on_upstream_max_transit_time(
        [&told](uint16_t const index, std::optional<uint64_t> const ns) { told.emplace_back(index, ns); });
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    std::vector<SentFrame> sent_0{};
    std::vector<SentFrame> sent_1{};
    tap_atdecc(kit, 0, sent_0);
    tap_atdecc(kit, 1, sent_1);
    if (!settle_input_on_interface_1(kit, input, sent_1)) {
        return;
    }
    for (uint16_t i = 0; i < 2; ++i) {
        kit->host().net_handlers(i)->atdecc_handler().tick(ns_of(TimePoint{seconds{4}}));
    }
    EXPECT_TRUE(transit_time_reads(sent_0).empty());
    auto const reads = transit_time_reads(sent_1);
    EXPECT_EQ(reads.size(), size_t{1});
    if (reads.size() != 1) {
        return;
    }
    EXPECT_EQ(reads.front().dest, REDUNDANT_TALKER_MAC);

    // The talker's answer, on interface 1: 2 ms.
    auto const& asked_octets = reads.front().octets;
    atdecc::AemDu header{};
    span_load(header, std::span<uint8_t const>{asked_octets}.first(atdecc::AemDu::LENGTH));
    atdecc::aem::AemGetMaxTransitTimeCommandPayload asked{};
    span_load(
        asked,
        std::span<uint8_t const>{asked_octets}.subspan(
            atdecc::AemDu::LENGTH, atdecc::aem::AemGetMaxTransitTimeCommandPayload::LENGTH));
    EXPECT_EQ(asked.descriptor_index.get(), 1);  // the stream output it is bound to
    atdecc::aem::AemSetMaxTransitTimePayload const body{
        .descriptor_type = asked.descriptor_type, .descriptor_index = asked.descriptor_index, .max_transit_time = 2'000'000};
    header.init_response(
        atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME,
        atdecc::AEM_STATUS_SUCCESS,
        static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.LENGTH));
    std::vector<uint8_t> answer(atdecc::AemDu::LENGTH + atdecc::aem::AemSetMaxTransitTimePayload::LENGTH);
    span_store(std::span<uint8_t>{answer}.first(atdecc::AemDu::LENGTH), header);
    span_store(std::span<uint8_t>{answer}.subspan(atdecc::AemDu::LENGTH), body);
    kit->host().net_handlers(1)->atdecc_handler().dispatch_frame(ns_of(TimePoint{seconds{4}}), REDUNDANT_TALKER_MAC, answer);
    EXPECT_TRUE((!told.empty()) && (told.back() == std::pair{input, std::optional<uint64_t>{2'000'000}}));
    EXPECT_TRUE(kit->upstream_transit_source_for(input) == TalkerTransitTimes::Source::max_transit_time);
    EXPECT_TRUE(kit.stop(TimePoint{seconds{5}}));
}

// The time offset of interface 1 reaches the talker and the listener alike.
TEST(avb_entity_kit_two_interfaces, the_time_offset_reaches_the_talker_and_the_listener)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{
        two_interface_config("milan13"), std::nullopt, {}, [](StreamSpecs& specs) { specs[0].avb_interface_index = 1; }};
    kit->set_interface_time_offset(1, -2'500);
    EXPECT_EQ(kit->talker().interface_time_offset(1), -2'500);
    EXPECT_TRUE((kit->listener() != nullptr) && (kit->listener()->interface_time_offset(1) == -2'500));
    // As a duration it reaches both the same way, and one past the limit reaches neither.
    using statusbar::realtime::Nanoseconds;
    EXPECT_TRUE(kit->set_interface_time_offset(1, Nanoseconds{4'100}).has_value());
    EXPECT_TRUE(kit->talker().interface_offset(1) == Nanoseconds{4'100});
    EXPECT_TRUE((kit->listener() != nullptr) && (kit->listener()->interface_offset(1) == Nanoseconds{4'100}));
    auto const refused = kit->set_interface_time_offset(1, statusbar::avb_entity::MAX_INTERFACE_TIME_OFFSET + Nanoseconds{1});
    EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::errc::result_out_of_range));
    EXPECT_TRUE(kit->talker().interface_offset(1) == Nanoseconds{4'100});
    EXPECT_TRUE((kit->listener() != nullptr) && (kit->listener()->interface_offset(1) == Nanoseconds{4'100}));

    // And whether interface 1's inputs may be rendered by their redundant pairs reaches the listener.
    EXPECT_TRUE((kit->listener() != nullptr) && kit->listener()->interface_usable(1));
    kit->set_interface_usable(1, false);
    EXPECT_TRUE((kit->listener() != nullptr) && (!kit->listener()->interface_usable(1)));
    EXPECT_TRUE((kit->listener() != nullptr) && kit->listener()->interface_usable(0));
    kit->set_interface_usable(1, true);
    EXPECT_TRUE((kit->listener() != nullptr) && kit->listener()->interface_usable(1));
}

// The listener receives on interface 1's stream port too.
TEST(avb_entity_kit_two_interfaces, the_listener_receives_on_each_interfaces_port)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{
        two_interface_config("milan13"), std::nullopt, {}, [](StreamSpecs& specs) { specs[0].avb_interface_index = 1; }};
    EXPECT_TRUE(kit->stream_port(0).open_test({.hardware_address = MAC_0}).has_value());
    EXPECT_TRUE(kit->stream_port(1).open_test({.hardware_address = MAC_1, .interface_index = 2}).has_value());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    std::array<uint8_t, 64> frame{};
    EXPECT_TRUE(kit->stream_port(1).test_port()->inject_rx(frame).has_value());
    EXPECT_EQ(kit->listener()->drain_rx(realtime::GptpClock0::from_ns(4'000'000'000LL), net::RxTimePoint{}), 1U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

// GET_MILAN_INFO says REDUNDANCY for an entity whose stream inputs alone are redundant pairs.
TEST(avb_entity_kit_two_interfaces, redundant_inputs_alone_say_redundancy)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto config = make_io_config(Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x31}, "milan13");
    config.milan = true;
    config.further_interfaces.push_back({.name = "no-such-interface-1", .mac = MAC_1});
    KitUnderTest kit{std::move(config), std::nullopt, {}, [](StreamSpecs& specs) {
                         specs[1].redundant_peer = specs[2].index;
                         specs[2].redundant_peer = specs[1].index;
                         specs[2].avb_interface_index = 1;
                     }};
    auto const flags = kit->host().components().aem_handler.milan_info()->features_flags;
    EXPECT_EQ(flags & atdecc::MVU_FEATURE_REDUNDANCY, atdecc::MVU_FEATURE_REDUNDANCY);
}

// Milan v1.3 8.3.4: each AVB interface is its own gPTP end station. The talker's tu on an interface
// follows that interface's Announce handler: interface 0 losing its grandmaster marks interface 0's
// streams and leaves interface 1's as they are.
// IEEE 802.1Q-2022 35.2.2.8.6: portTcMaxLatency is a port's. Each AVB interface is a port, with its own
// queue and its own link, so a stream output counts the frames and the speed of the interface it is on.
TEST(avb_entity_kit_two_interfaces, a_stream_output_declares_the_latency_of_its_own_interfaces_port)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto const port_on = [&kit](uint16_t const avb_interface, uint32_t const link_mbps) {
        TalkerPortLatency port{.link_mbps = link_mbps};
        for (auto const& spec : kit.talker_specs()) {
            if (spec.avb_interface_index == avb_interface) {
                port.class_interval_octets += stream_interval_octets(kit->make_talker_srp_info(spec).max_frame_size, 1);
            }
        }
        return port_tc_max_latency_ns(port);
    };
    // Told no speed: each interface takes the slowest link, with its own streams alone in the queue.
    EXPECT_EQ(kit->talker_accumulated_latency_ns(0), port_on(0, SLOWEST_STREAM_LINK_MBPS));
    EXPECT_EQ(kit->talker_accumulated_latency_ns(1), port_on(1, SLOWEST_STREAM_LINK_MBPS));

    kit->tell_link_speed(0, 1000);
    EXPECT_EQ(kit->talker_accumulated_latency_ns(0), port_on(0, 1000));
    EXPECT_EQ(kit->talker_accumulated_latency_ns(1), port_on(1, SLOWEST_STREAM_LINK_MBPS));  // interface 0's is not interface 1's
    kit->tell_link_speed(1, 100);
    EXPECT_EQ(kit->talker_accumulated_latency_ns(1), port_on(1, 100));
    EXPECT_TRUE(port_on(1, 100) > port_on(0, 1000));  // the slower leg declares more, not interface 0's value
    kit->tell_link_speed(2500);                       // the form without an interface is interface 0's
    EXPECT_EQ(kit->talker_accumulated_latency_ns(), port_on(0, 2500));
    EXPECT_EQ(kit->talker_accumulated_latency_ns(1), port_on(1, 100));

    for (auto const& spec : kit.talker_specs()) {
        uint32_t const declared = kit->talker_accumulated_latency_ns(spec.avb_interface_index);
        EXPECT_EQ(kit->make_talker_srp_info(spec).accumulated_latency, declared);
        auto const info = stream_info_of(StreamOf{.kit = kit, .index = spec.index, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT});
        EXPECT_EQ(info.msrp_accumulated_latency.get(), declared);  // Milan v1.3 5.4.2.10.2: the value it announces
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

// IEEE 1722.1-2021 7.4.16.2: in the 84 octets the field "is the value that is being advertised by the Talker
// itself", and a stream output on AVB interface 1 advertises interface 1's.
TEST(avb_entity_kit_two_interfaces, an_output_that_answers_in_84_octets_reports_its_own_interfaces_latency)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    KitUnderTest kit{two_interface_config("classic"), std::nullopt, second_stream_on_interface_1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
    kit->tell_link_speed(0, 1000);
    kit->tell_link_speed(1, 100);
    EXPECT_NE(kit->talker_accumulated_latency_ns(0), kit->talker_accumulated_latency_ns(1));
    for (auto const& spec : kit.talker_specs()) {
        auto const info = stream_info_of(StreamOf{.kit = kit, .index = spec.index, .type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT});
        EXPECT_EQ(info.msrp_accumulated_latency.get(), kit->talker_accumulated_latency_ns(spec.avb_interface_index));
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_two_interfaces, a_link_speed_for_an_interface_the_kit_does_not_run_is_told_to_none)
{
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->tell_link_speed(1000);
    uint32_t const gigabit = kit->talker_accumulated_latency_ns();
    kit->tell_link_speed(nanoavb::MAX_AVB_INTERFACES, 100);
    kit->tell_link_speed(1000, 1);  // a speed given where the interface goes
    EXPECT_EQ(kit->talker_accumulated_latency_ns(), gigabit);
    // No stream output is on such an interface: what is left is the shares that are not the queue's.
    TalkerPortLatency const empty{};
    EXPECT_EQ(kit->talker_accumulated_latency_ns(nanoavb::MAX_AVB_INTERFACES), port_tc_max_latency_ns(empty));
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_two_interfaces, each_interfaces_streams_carry_tu_by_its_own_grandmaster)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using Raw = TalkerStreams::RawTimePoint;
    using std::chrono::seconds;
    constexpr std::chrono::nanoseconds WINDOW{TalkerStreams::TU_AFTER_GM_CHANGE_NS};
    KitUnderTest kit{two_interface_config("milan13"), std::nullopt, second_stream_on_interface_1};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto const& talker = kit->talker();
    gptp::AnnounceMessage announce{};
    announce.init(1);
    announce.grandmaster_identity = gptp::ClockIdentity{Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55}};
    // The Announce of a grandmaster on AVB interface @p i in the reactor cycle told at @p cycle.
    auto const announce_on = [&kit, &announce](uint16_t const i, int64_t const now_ns, Raw const cycle) {
        kit->tell_cycle_time(now_ns, cycle);
        kit->host().net_handlers(i)->gptp_handler().observe_announce(now_ns, announce);
    };

    // Neither interface follows a grandmaster yet.
    EXPECT_TRUE(talker.timestamp_uncertain(0, Raw{seconds{50}}));
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{50}}));

    announce_on(1, 2'000'000'000, Raw{seconds{100}});  // interface 1's network has one
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{100}}));
    EXPECT_FALSE(talker.timestamp_uncertain(1, Raw{seconds{100}} + WINDOW));
    EXPECT_TRUE(talker.timestamp_uncertain(0, Raw{seconds{100}} + WINDOW));  // interface 0 still follows none

    announce_on(0, 3'000'000'000, Raw{seconds{200}});  // interface 0's too: the media clock's time will move
    EXPECT_TRUE(talker.timestamp_uncertain(0, Raw{seconds{200}}));
    EXPECT_TRUE(talker.timestamp_uncertain(1, Raw{seconds{200}}));
    EXPECT_FALSE(talker.timestamp_uncertain(0, Raw{seconds{200}} + WINDOW));
    EXPECT_FALSE(talker.timestamp_uncertain(1, Raw{seconds{200}} + WINDOW));

    // Interface 0's Announces stop: its streams carry tu, interface 1's do not.
    auto& announces_0 = kit->host().net_handlers(0)->gptp_handler();
    announces_0.tick(3'000'000'000 + announces_0.announce_receipt_timeout_ns() + 1);
    EXPECT_FALSE(announces_0.has_grandmaster());
    EXPECT_TRUE(kit->host().net_handlers(1)->gptp_handler().has_grandmaster());
    EXPECT_TRUE(talker.timestamp_uncertain(0, Raw{seconds{300}}));
    EXPECT_FALSE(talker.timestamp_uncertain(1, Raw{seconds{300}}));
    EXPECT_TRUE(kit.stop(TimePoint{seconds{4}}));
}

// More further interfaces than the host runs: the entity does not start.
TEST(avb_entity_kit_two_interfaces, more_interfaces_than_the_host_runs_refuse_the_start)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto config = two_interface_config("classic");
    config.further_interfaces.push_back({.name = "no-such-interface-2"});
    KitUnderTest kit{std::move(config)};
    EXPECT_FALSE(kit.start(TimePoint{std::chrono::seconds{1}}));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_kit_functional_test)
