// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// ControllerService seam tests: ControllerSimple driven by a FAKE backend
// (no socket, no state machines) — proving the business logic depends only
// on the ControllerService contract, the property that lets another
// platform's backend slot in.

#include "statusbar/atdecc_tools/atdecc_controller_service.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_simple.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/nanoavb/nanoavb_local_port.hpp"
#include "statusbar/test/test.hpp"

#include <unistd.h>

#include <array>
#include <cstdint>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc_tools;
using namespace statusbar::ieee;

namespace {

Eui64 const ENTITY_A{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x01};
Eui64 const ENTITY_B{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x02};

/// A ControllerService with no transport at all: records every operation,
/// exposes the sink so tests can inject events, and completes commands on
/// demand. pollable() is nullptr, like a framework-driven backend.
class FakeControllerService final : public ControllerService
{
  public:
    struct AemCall
    {
        std::string op;
        Eui64 target{};
        uint16_t a{0};
        uint16_t b{0};
        atdecc::AemCommandCompletion completion{};
        std::vector<uint8_t> payload{};
    };

    void set_sink(ControllerServiceSink sink) override { sink_ = std::move(sink); }
    void start() override { started_ = true; }
    void tick(int64_t /*now_ns*/) override {}
    [[nodiscard]] auto pollable() noexcept -> net::Pollable* override { return nullptr; }

    void discover_all() override { ++discovers_; }
    [[nodiscard]] auto find_entity(Eui64 const& id) const -> DiscoveredEntity const* override
    {
        for (auto const& e : entities_) {
            if (e.adpdu.entity_id == id) {
                return &e;
            }
        }
        return nullptr;
    }

    auto send_aem_command(
        Eui64 const& target, uint16_t command_code, std::span<uint8_t const> payload, atdecc::AemCommandCompletion c)
        -> bool override
    {
        calls_.push_back(
            {.op = "send",
             .target = target,
             .a = command_code,
             .b = 0,
             .completion = std::move(c),
             .payload = {payload.begin(), payload.end()}});
        return true;
    }

    auto register_unsolicited(Eui64 const& target, atdecc::AemCommandCompletion c) -> bool override
    {
        calls_.push_back(
            {.op = "register_unsolicited", .target = target, .a = 0, .b = 0, .completion = std::move(c), .payload = {}});
        return true;
    }
    [[nodiscard]] auto aem_inflight_count() const -> size_t override { return inflight_; }
    /// From here on each descriptor read takes a slot of the inflight table, as it does in a
    /// real backend until it is answered; @p taken are in use already.
    void count_inflight(size_t const taken)
    {
        counting_ = true;
        inflight_ = taken;
    }
    /// The inflight table has @p taken slots in use, whatever is sent.
    void hold_inflight(size_t const taken)
    {
        counting_ = false;
        inflight_ = taken;
    }

    auto read_descriptor(Eui64 const& target, uint16_t desc_type, uint16_t desc_index) -> bool override
    {
        calls_.push_back({.op = "read_descriptor", .target = target, .a = desc_type, .b = desc_index, .completion = {}});
        inflight_ += counting_ ? 1U : 0U;
        return true;
    }
    auto set_identify(Eui64 const& target, bool on, atdecc::AemCommandCompletion c) -> bool override
    {
        calls_.push_back(
            {.op = "set_identify", .target = target, .a = static_cast<uint16_t>(on ? 1 : 0), .b = 0, .completion = std::move(c)});
        return true;
    }
    auto get_counters(Eui64 const&, uint16_t, uint16_t) -> bool override { return true; }
    auto set_stream_format(Eui64 const&, uint16_t, uint16_t, uint64_t) -> bool override { return true; }
    auto start_streaming(Eui64 const&, uint16_t, uint16_t) -> bool override { return true; }
    auto stop_streaming(Eui64 const&, uint16_t, uint16_t) -> bool override { return true; }
    auto set_clock_source(Eui64 const&, uint16_t, uint16_t, atdecc::AemCommandCompletion) -> bool override { return true; }
    auto get_clock_source(Eui64 const&, uint16_t, atdecc::AemCommandCompletion) -> bool override { return true; }
    auto set_signal_selector(
        Eui64 const& target, uint16_t desc_index, uint16_t signal_type, uint16_t, uint16_t, atdecc::AemCommandCompletion c)
        -> bool override
    {
        calls_.push_back(
            {.op = "set_signal_selector", .target = target, .a = desc_index, .b = signal_type, .completion = std::move(c)});
        return true;
    }
    auto get_signal_selector(Eui64 const&, uint16_t, atdecc::AemCommandCompletion) -> bool override { return true; }

    auto connect_stream(Eui64 const&, uint16_t, Eui64 const&, uint16_t) -> bool override { return true; }
    auto disconnect_stream(Eui64 const&, uint16_t, Eui64 const&, uint16_t) -> bool override { return true; }
    auto connect_tx_stream(Eui64 const&, uint16_t, Eui64 const&, uint16_t) -> bool override { return true; }
    auto disconnect_tx_stream(Eui64 const&, uint16_t, Eui64 const&, uint16_t) -> bool override { return true; }
    auto get_rx_state(Eui64 const& listener, uint16_t uid) -> bool override
    {
        calls_.push_back({.op = "get_rx_state", .target = listener, .a = uid, .b = 0, .completion = {}});
        return true;
    }
    auto get_tx_state(Eui64 const&, uint16_t) -> bool override { return true; }

    // Test-side controls.
    void add_entity(Eui64 const& id)
    {
        DiscoveredEntity e{};
        e.adpdu.entity_id = id;
        e.valid = true;
        entities_.push_back(e);
        if (sink_.on_entity_added) {
            sink_.on_entity_added(entities_.back());
        }
    }

    /// A listener whose ADPDU says it has @p sinks stream inputs.
    void add_listener(Eui64 const& id, uint16_t const sinks)
    {
        DiscoveredEntity e{};
        e.adpdu.entity_id = id;
        e.adpdu.listener_capabilities.set_flag(atdecc::listener_capabilities::IMPLEMENTED);
        e.adpdu.listener_stream_sinks = sinks;
        e.valid = true;
        entities_.push_back(e);
        sink_.on_entity_added(entities_.back());
    }

    /// The table gives the entity's slot to another: nothing is told of it.
    void replace_silently(Eui64 const& id)
    {
        std::erase_if(entities_, [&id](DiscoveredEntity const& e) { return e.adpdu.entity_id == id; });
    }

    /// The entity announces itself again, with @p available_index.
    void announce(Eui64 const& id, uint32_t const available_index)
    {
        for (auto& e : entities_) {
            if (e.adpdu.entity_id == id) {
                e.adpdu.available_index = available_index;
                sink_.on_entity_updated(e);
            }
        }
    }

    /// An entity whose ADPDU says it has an IDENTIFY control, at @p control_index.
    void add_entity_with_identify(Eui64 const& id, uint16_t control_index)
    {
        DiscoveredEntity e{};
        e.adpdu.entity_id = id;
        e.adpdu.identify_control_index = control_index;
        e.adpdu.entity_capabilities.set_flag(atdecc::entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID);
        e.valid = true;
        entities_.push_back(e);
    }

    [[nodiscard]] auto sink() -> ControllerServiceSink& { return sink_; }
    [[nodiscard]] auto calls() -> std::vector<AemCall>& { return calls_; }
    [[nodiscard]] auto started() const -> bool { return started_; }
    [[nodiscard]] auto discovers() const -> int { return discovers_; }

  private:
    ControllerServiceSink sink_{};
    std::vector<DiscoveredEntity> entities_;
    std::vector<AemCall> calls_;
    size_t inflight_{0};
    bool counting_{false};
    bool started_{false};
    int discovers_{0};
};

/// Build a ControllerSimple on a fake backend; returns the fake (owned by
/// the ControllerSimple) for driving the test.
struct Harness
{
    FakeControllerService* fake{};
    std::unique_ptr<ControllerSimple> ctrl;

    explicit Harness(atdecc_tools::ControllerLimits limits = {})
    {
        auto svc = std::make_unique<FakeControllerService>();
        fake = svc.get();
        ctrl = std::make_unique<ControllerSimple>(std::move(svc), limits);
    }
};

auto make_acmp_response(uint8_t message_type, uint8_t status) -> AcmpDu
{
    AcmpDu acmp{};
    acmp.init_response(message_type, status);
    acmp.talker_entity_id = ENTITY_A;
    acmp.talker_unique_id = 0;
    acmp.listener_entity_id = ENTITY_B;
    acmp.listener_unique_id = 1;
    return acmp;
}

/// Deliver one READ_DESCRIPTOR response through the AEM broadcast surface, the
/// way a backend does: the request payload names the descriptor asked for, the
/// response carries the 4-byte READ_DESCRIPTOR header and then `body`.
void respond_read_descriptor(
    ControllerServiceSink& sink, Eui64 const& target, uint16_t type, uint16_t index, uint8_t status, std::span<uint8_t const> body)
{
    aem::AemReadDescriptorCommandPayload request{};
    request.descriptor_type = ieee::doublet_t{type};
    request.descriptor_index = ieee::doublet_t{index};
    std::array<uint8_t, aem::AemReadDescriptorCommandPayload::LENGTH> sent{};
    span_store(std::span{sent}, request);
    std::vector<uint8_t> data(aem::AemReadDescriptorResponsePayload::LENGTH, 0);
    data.insert(data.end(), body.begin(), body.end());
    sink.on_aem_response(target, AEM_COMMAND_READ_DESCRIPTOR, status, sent, data);
}

/// A minimal descriptor body: its type and index, then zero bytes up to `size`.
auto descriptor_body(uint16_t type, uint16_t index, size_t size = 8) -> std::vector<uint8_t>
{
    std::vector<uint8_t> body(size, 0);
    ieee::doublet_t const t{type};
    ieee::doublet_t const i{index};
    span_store(std::span{body}.subspan(0, 2), t);
    span_store(std::span{body}.subspan(2, 2), i);
    return body;
}

/// A CONFIGURATION descriptor body advertising `entries` of (type, count).
auto configuration_body(std::vector<std::pair<uint16_t, uint16_t>> const& entries) -> std::vector<uint8_t>
{
    aem::DescriptorConfiguration cfg{};
    cfg.descriptor_counts_count = ieee::doublet_t{static_cast<uint16_t>(entries.size())};
    for (size_t i = 0; i < entries.size(); ++i) {
        cfg.descriptor_counts[i].descriptor_type = ieee::doublet_t{entries[i].first};
        cfg.descriptor_counts[i].count = ieee::doublet_t{entries[i].second};
    }
    std::vector<uint8_t> body(sizeof(cfg), 0);
    span_store(std::span{body}, cfg);
    body.resize(cfg.wire_size());
    return body;
}

/// @p descriptor as its octets on the wire.
template <class T>
auto octets(T const& descriptor) -> std::vector<uint8_t>
{
    std::vector<uint8_t> body(sizeof(T), 0);
    span_store(std::span{body}, descriptor);
    return body;
}

/// Whether the backend was asked to read descriptor (@p type, @p index) of ENTITY_A.
auto was_read(FakeControllerService& fake, uint16_t const type, uint16_t const index) -> bool
{
    return std::ranges::any_of(fake.calls(), [&](auto const& c) {
        return (c.op == "read_descriptor") && (c.target == ENTITY_A) && (c.a == type) && (c.b == index);
    });
}

/// An AUDIO_UNIT that owns @p ports stream port outputs, from index 0.
auto audio_unit_with_output_ports(uint16_t const ports) -> std::vector<uint8_t>
{
    aem::DescriptorAudioUnit unit{};
    unit.number_of_stream_output_ports = ieee::doublet_t{ports};
    return octets(unit);
}

auto count_detail_ready(std::vector<atdecc_tools::ControllerEvent> const& events) -> int
{
    int n = 0;
    for (auto const& ev : events) {
        n += std::holds_alternative<EntityDetailReadyEvent>(ev) ? 1 : 0;
    }
    return n;
}

}  // namespace

TEST(controller_service_seam, construction_starts_backend_and_discovers)
{
    Harness h;
    EXPECT_TRUE(h.fake->started());
    EXPECT_EQ(h.fake->discovers(), 1);
    // A backend without an OS event source (framework-style) yields no fd;
    // the consumer must tolerate that.
    EXPECT_EQ(h.ctrl->fd(), -1);
}

TEST(controller_service_seam, entity_added_seeds_descriptor_crawl)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    // The ENTITY descriptor read is queued on discovery and drained by tick.
    h.ctrl->tick(1'000'000);
    auto& calls = h.fake->calls();
    bool found = false;
    for (auto const& c : calls) {
        if ((c.op == "read_descriptor") && (c.target == ENTITY_A) && (c.a == aem::DESCRIPTOR_ENTITY) && (c.b == 0)) {
            found = true;
        }
    }
    EXPECT_TRUE(found);
}

TEST(controller_service_seam, acmp_observation_produces_connection_events)
{
    Harness h;
    auto& sink = h.fake->sink();
    EXPECT_TRUE(static_cast<bool>(sink.on_acmp_observed));

    sink.on_acmp_observed(make_acmp_response(ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE, ACMP_STATUS_SUCCESS));
    sink.on_acmp_observed(make_acmp_response(ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE, ACMP_STATUS_SUCCESS));

    auto const events = h.ctrl->drain_events();
    bool added = false;
    bool removed = false;
    for (auto const& ev : events) {
        if (auto const* a = std::get_if<ConnectionAddedEvent>(&ev)) {
            added = (a->connection.talker_entity_id == ENTITY_A) && (a->connection.listener_unique_id == 1);
        }
        if (auto const* r = std::get_if<ConnectionRemovedEvent>(&ev)) {
            removed = r->listener_entity_id == ENTITY_B;
        }
    }
    EXPECT_TRUE(added);
    EXPECT_TRUE(removed);
}

TEST(controller_service_seam, dispatched_command_completes_as_typed_event)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();

    ControllerAction action{};
    action.kind = ControllerActionKind::SetSignalSelector;
    action.request.talker_entity_id = ENTITY_A;
    action.request.desc_index = 2;
    action.request.signal_type = aem::DESCRIPTOR_AUDIO_CLUSTER;
    action.request.signal_index = 1;
    h.ctrl->dispatch(action, 0);

    // The backend recorded the operation with a live completion.
    auto& calls = h.fake->calls();
    FakeControllerService::AemCall* sel = nullptr;
    for (auto& c : calls) {
        if (c.op == "set_signal_selector") {
            sel = &c;
        }
    }
    EXPECT_TRUE(sel != nullptr);
    if (sel == nullptr) {
        return;
    }
    EXPECT_TRUE(sel->target == ENTITY_A);
    EXPECT_EQ(sel->a, 2);
    EXPECT_TRUE(static_cast<bool>(sel->completion));

    // Completing the command surfaces the typed CommandCompletedEvent.
    std::array<uint8_t, 12> const response{0x00, 0x1B, 0x00, 0x02, 0x00, 0x14, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
    sel->completion(atdecc::AemCommandResult{
        .delivery = atdecc::AemCommandDelivery::Responded,
        .status = AEM_STATUS_SUCCESS,
        .command_type = AEM_COMMAND_SET_SIGNAL_SELECTOR,
        .target_entity_id = ENTITY_A,
        .sent_payload = {},
        .response = response});

    bool completed = false;
    for (auto const& ev : h.ctrl->drain_events()) {
        if (auto const* c = std::get_if<CommandCompletedEvent>(&ev)) {
            completed = c->ok() && (c->command_type == AEM_COMMAND_SET_SIGNAL_SELECTOR) && (c->entity_id == ENTITY_A) &&
                (c->response.size() == response.size());
        }
    }
    EXPECT_TRUE(completed);
}

TEST(controller_service_seam, get_and_set_control_actions)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();

    ControllerAction get{};
    get.kind = ControllerActionKind::GetControl;
    get.request.talker_entity_id = ENTITY_A;
    get.request.desc_index = 3;
    h.ctrl->dispatch(get, 0);

    ControllerAction set{};
    set.kind = ControllerActionKind::SetControl;
    set.request.talker_entity_id = ENTITY_A;
    set.request.desc_index = 3;
    set.request.control_values.assign({0x12, 0x34});
    h.ctrl->dispatch(set, 0);

    FakeControllerService::AemCall* get_call = nullptr;
    FakeControllerService::AemCall* set_call = nullptr;
    for (auto& c : h.fake->calls()) {
        if ((c.op == "send") && (c.a == AEM_COMMAND_GET_CONTROL)) {
            get_call = &c;
        }
        if ((c.op == "send") && (c.a == AEM_COMMAND_SET_CONTROL)) {
            set_call = &c;
        }
    }
    EXPECT_TRUE((get_call != nullptr) && (set_call != nullptr));
    if ((get_call == nullptr) || (set_call == nullptr)) {
        return;
    }
    // GET: just the 4-byte control header (type CONTROL, index 3).
    std::vector<uint8_t> const get_payload{0x00, 0x1A, 0x00, 0x03};
    EXPECT_TRUE(get_call->payload == get_payload);
    // SET: header + the caller's encoded values.
    std::vector<uint8_t> const set_payload{0x00, 0x1A, 0x00, 0x03, 0x12, 0x34};
    EXPECT_TRUE(set_call->payload == set_payload);
    EXPECT_TRUE(static_cast<bool>(set_call->completion));

    // The SET completion surfaces as a typed CommandCompletedEvent.
    std::array<uint8_t, 6> const response{0x00, 0x1A, 0x00, 0x03, 0x12, 0x34};
    set_call->completion(atdecc::AemCommandResult{
        .delivery = atdecc::AemCommandDelivery::Responded,
        .status = AEM_STATUS_SUCCESS,
        .command_type = AEM_COMMAND_SET_CONTROL,
        .target_entity_id = ENTITY_A,
        .sent_payload = {},
        .response = response});
    bool completed = false;
    for (auto const& ev : h.ctrl->drain_events()) {
        if (auto const* c = std::get_if<CommandCompletedEvent>(&ev)) {
            completed = c->ok() && (c->command_type == AEM_COMMAND_SET_CONTROL) && (c->response.size() == response.size());
        }
    }
    EXPECT_TRUE(completed);
}

namespace {

/// The payload of the one command of @p code the fake was sent; empty with none.
auto sent_payload(Harness& h, uint16_t const code) -> std::vector<uint8_t>
{
    for (auto const& c : h.fake->calls()) {
        if ((c.op == "send") && (c.a == code)) {
            return c.payload;
        }
    }
    return {};
}

/// The status lines among the events the controller has queued.
auto drain_status_lines(Harness& h) -> std::vector<std::string>
{
    std::vector<std::string> lines;
    for (auto const& ev : h.ctrl->drain_events()) {
        if (auto const* s = std::get_if<StatusChangedEvent>(&ev)) {
            lines.push_back(s->status);
        }
    }
    return lines;
}

}  // namespace

// SET_NAME and GET_NAME (IEEE 1722.1-2021 Clauses 7.4.17, 7.4.18): the descriptor, which of its
// names, configuration 0, and for a SET the name in 64 octets padded with zeros.
TEST(controller_service_seam, name_actions_name_the_descriptor_and_which_of_its_names)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);

    ControllerAction set{};
    set.kind = ControllerActionKind::SetName;
    set.request.talker_entity_id = ENTITY_A;
    set.request.desc_type = aem::DESCRIPTOR_STREAM_OUTPUT;
    set.request.desc_index = 2;
    std::string_view const name{"Keys"};
    set.request.control_values.assign(name.begin(), name.end());
    h.ctrl->dispatch(set, 0);
    auto const stream = sent_payload(h, AEM_COMMAND_SET_NAME);
    EXPECT_EQ(stream.size(), aem::AemNamePayload::LENGTH);
    std::vector<uint8_t> expected{0x00, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 'K', 'e', 'y', 's'};
    expected.resize(aem::AemNamePayload::LENGTH, 0);
    EXPECT_TRUE(stream == expected);

    ControllerAction get{};
    get.kind = ControllerActionKind::GetName;
    get.request.talker_entity_id = ENTITY_A;
    get.request.desc_type = aem::DESCRIPTOR_ENTITY;
    get.request.name_index = 1;  // the group name
    h.ctrl->dispatch(get, 0);
    std::vector<uint8_t> const group{0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_GET_NAME) == group);
}

TEST(controller_service_seam, a_group_name_is_set_as_name_one_and_a_long_name_is_cut_at_64_octets)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    ControllerAction set{};
    set.kind = ControllerActionKind::SetName;
    set.request.talker_entity_id = ENTITY_A;
    set.request.desc_type = aem::DESCRIPTOR_ENTITY;
    set.request.name_index = 1;
    set.request.control_values.assign(80, uint8_t{'x'});
    h.ctrl->dispatch(set, 0);
    auto const sent = sent_payload(h, AEM_COMMAND_SET_NAME);
    EXPECT_EQ(sent.size(), aem::AemNamePayload::LENGTH);
    EXPECT_TRUE((sent.size() == aem::AemNamePayload::LENGTH) && (sent[5] == 1) && (sent[8] == 'x') && (sent[71] == 'x'));
}

// SET_MAX_TRANSIT_TIME and GET_MAX_TRANSIT_TIME (Clauses 7.4.77, 7.4.78) of a STREAM_OUTPUT.
TEST(controller_service_seam, max_transit_time_actions_name_the_stream_output_and_the_time)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    ControllerAction set{};
    set.kind = ControllerActionKind::SetMaxTransitTime;
    set.request.talker_entity_id = ENTITY_A;
    set.request.desc_index = 1;
    set.request.max_transit_time_ns = 1'500'000;  // 0x16E360
    h.ctrl->dispatch(set, 0);
    std::vector<uint8_t> const set_payload{0x00, 0x06, 0x00, 0x01, 0, 0, 0, 0, 0x00, 0x16, 0xE3, 0x60};
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_SET_MAX_TRANSIT_TIME) == set_payload);

    ControllerAction get{};
    get.kind = ControllerActionKind::GetMaxTransitTime;
    get.request.talker_entity_id = ENTITY_A;
    get.request.desc_index = 1;
    h.ctrl->dispatch(get, 0);
    std::vector<uint8_t> const get_payload{0x00, 0x06, 0x00, 0x01};
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_GET_MAX_TRANSIT_TIME) == get_payload);
}

// What the entity answers is said in the status line: the time in force (also when it refuses a
// SET), and the name.
TEST(controller_service_seam, the_status_line_carries_the_time_and_the_name_the_entity_answered)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();
    auto& sink = h.fake->sink();

    std::array<uint8_t, 12> const time{0x00, 0x06, 0x00, 0x01, 0, 0, 0, 0, 0x00, 0x1E, 0x84, 0x80};  // 2,000,000 ns
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_SET_MAX_TRANSIT_TIME, AEM_STATUS_STREAM_IS_RUNNING, {}, time);
    auto lines = drain_status_lines(h);
    EXPECT_EQ(lines.size(), size_t{1});
    EXPECT_TRUE((!lines.empty()) && (lines[0].find("stream_output=1 max_transit_time=2000000 ns") != std::string::npos));
    EXPECT_TRUE((!lines.empty()) && (lines[0].find(aem_status_name(AEM_STATUS_STREAM_IS_RUNNING)) != std::string::npos));

    std::vector<uint8_t> named{0x00, 0x05, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 'K', 'e', 'y', 's'};
    named.resize(aem::AemNamePayload::LENGTH, 0);
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_GET_NAME, AEM_STATUS_SUCCESS, {}, named);
    lines = drain_status_lines(h);
    EXPECT_EQ(lines.size(), size_t{1});
    EXPECT_TRUE((!lines.empty()) && (lines[0].find("3 name_index=0 name='Keys'") != std::string::npos));

    // A response too short to carry either is said as any other command's.
    std::array<uint8_t, 4> const cut{0x00, 0x06, 0x00, 0x01};
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_SET_MAX_TRANSIT_TIME, AEM_STATUS_NOT_IMPLEMENTED, {}, cut);
    lines = drain_status_lines(h);
    EXPECT_TRUE((lines.size() == 1) && (lines[0].find("max_transit_time=") == std::string::npos));
}

// GET_AUDIO_MAP, ADD_AUDIO_MAPPINGS and REMOVE_AUDIO_MAPPINGS (Clauses 7.4.44 to 7.4.46) of a stream port.
TEST(controller_service_seam, audio_mapping_actions_name_the_stream_port_and_carry_the_mappings)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    ControllerAction get{};
    get.kind = ControllerActionKind::GetAudioMap;
    get.request.talker_entity_id = ENTITY_A;
    get.request.desc_type = aem::DESCRIPTOR_STREAM_PORT_INPUT;
    get.request.desc_index = 1;
    get.request.map_index = 2;
    h.ctrl->dispatch(get, 0);
    std::vector<uint8_t> const get_payload{0x00, 0x0e, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00};
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_GET_AUDIO_MAP) == get_payload);

    std::vector<uint8_t> const two{0, 1, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0};
    ControllerAction add{};
    add.kind = ControllerActionKind::AddAudioMappings;
    add.request.talker_entity_id = ENTITY_A;
    add.request.desc_type = aem::DESCRIPTOR_STREAM_PORT_INPUT;
    add.request.desc_index = 1;
    add.request.control_values.assign(two.begin(), two.end());
    h.ctrl->dispatch(add, 0);
    std::vector<uint8_t> expected{0x00, 0x0e, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00};  // the port, two mappings
    expected.insert(expected.end(), two.begin(), two.end());
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_ADD_AUDIO_MAPPINGS) == expected);
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).empty());

    ControllerAction remove = add;
    remove.kind = ControllerActionKind::RemoveAudioMappings;
    remove.request.desc_type = aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
    remove.request.control_values.resize(8);
    h.ctrl->dispatch(remove, 0);
    auto const removed = sent_payload(h, AEM_COMMAND_REMOVE_AUDIO_MAPPINGS);
    EXPECT_EQ(removed.size(), size_t{16});
    EXPECT_TRUE((removed.size() == 16) && (removed[1] == 0x0f) && (removed[5] == 1));  // an output port, one mapping
}

TEST(controller_service_seam, mappings_that_are_not_whole_or_do_not_fit_one_command_are_not_sent)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();
    ControllerAction add{};
    add.kind = ControllerActionKind::AddAudioMappings;
    add.request.talker_entity_id = ENTITY_A;
    add.request.desc_type = aem::DESCRIPTOR_STREAM_PORT_INPUT;
    add.request.control_values.assign(12, uint8_t{0});  // a mapping and a half
    h.ctrl->dispatch(add, 0);
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_ADD_AUDIO_MAPPINGS).empty());
    auto const lines = drain_status_lines(h);
    EXPECT_TRUE((lines.size() == 1) && (lines[0].find("Audio mappings not sent") != std::string::npos));

    // 63 mappings fill the command; the service takes that and no more.
    std::vector<uint8_t> const full(size_t{63} * 8, uint8_t{0});
    EXPECT_TRUE(h.fake->change_audio_mappings(ENTITY_A, true, aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, full));
    EXPECT_EQ(sent_payload(h, AEM_COMMAND_ADD_AUDIO_MAPPINGS).size(), size_t{512});
    EXPECT_EQ(audio_mappings_command_body(aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, full).size(), size_t{512});
    EXPECT_TRUE(audio_mappings_command_body(aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, std::span{full}.first(9)).empty());
    std::vector<uint8_t> const over(size_t{64} * 8, uint8_t{0});
    EXPECT_FALSE(h.fake->change_audio_mappings(ENTITY_A, false, aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, over));
    EXPECT_TRUE(sent_payload(h, AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).empty());
}

// What the entity answers is said in the status line: the mappings of the map, and the mappings
// an ADD or REMOVE was about.
TEST(controller_service_seam, the_status_line_carries_the_mappings_the_entity_answered)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();
    auto& sink = h.fake->sink();

    std::vector<uint8_t> const map{0x00, 0x0e, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0, 1,
                                   0,    1,    0,    0,    0,    0,    0,    1,    0,    0,    0,    1,    0, 0};
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_GET_AUDIO_MAP, AEM_STATUS_SUCCESS, {}, map);
    auto lines = drain_status_lines(h);
    EXPECT_EQ(lines.size(), size_t{1});
    EXPECT_TRUE(
        (!lines.empty()) && (lines[0].find("STREAM_PORT_INPUT 1 map 0 of 1 mappings=1:1:0:0,1:0:1:0") != std::string::npos));

    std::vector<uint8_t> const added{0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0, 0, 0, 3, 0, 2, 0, 0};
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_ADD_AUDIO_MAPPINGS, AEM_STATUS_BAD_ARGUMENTS, {}, added);
    lines = drain_status_lines(h);
    EXPECT_EQ(lines.size(), size_t{1});
    EXPECT_TRUE((!lines.empty()) && (lines[0].find("STREAM_PORT_INPUT 1 mappings=0:3:2:0") != std::string::npos));
    EXPECT_TRUE((!lines.empty()) && (lines[0].find(aem_status_name(AEM_STATUS_BAD_ARGUMENTS)) != std::string::npos));

    // A GET the entity refused has no map to say: it is said as any other command's.
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_GET_AUDIO_MAP, AEM_STATUS_NOT_SUPPORTED, {}, map);
    lines = drain_status_lines(h);
    EXPECT_TRUE((lines.size() == 1) && (lines[0].find("mappings=") == std::string::npos));
    EXPECT_TRUE((lines.size() == 1) && (lines[0].find(aem_status_name(AEM_STATUS_NOT_SUPPORTED)) != std::string::npos));
}

TEST(controller_service_seam, matrix_actions_pass_region_payloads_through)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();

    // GET: header {MATRIX, 2} + a 12-byte region request (whole region:
    // column 0, row 0, 16x32, count 0, offset 0).
    ControllerAction get{};
    get.kind = ControllerActionKind::GetMatrix;
    get.request.talker_entity_id = ENTITY_A;
    get.request.desc_index = 2;
    get.request.control_values.assign({0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00});
    h.ctrl->dispatch(get, 0);

    // SET: header + region (1x1 at column 4, row 2, count 1) + one float.
    ControllerAction set{};
    set.kind = ControllerActionKind::SetMatrix;
    set.request.talker_entity_id = ENTITY_A;
    set.request.desc_index = 0;
    set.request.control_values.assign(
        {0x00, 0x04, 0x00, 0x02, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xC0, 0x40, 0x00, 0x00});
    h.ctrl->dispatch(set, 0);

    FakeControllerService::AemCall* get_call = nullptr;
    FakeControllerService::AemCall* set_call = nullptr;
    for (auto& c : h.fake->calls()) {
        if ((c.op == "send") && (c.a == AEM_COMMAND_GET_MATRIX)) {
            get_call = &c;
        }
        if ((c.op == "send") && (c.a == AEM_COMMAND_SET_MATRIX)) {
            set_call = &c;
        }
    }
    EXPECT_TRUE((get_call != nullptr) && (set_call != nullptr));
    if ((get_call == nullptr) || (set_call == nullptr)) {
        return;
    }
    // MATRIX descriptor type 0x001d in the header, region verbatim after.
    std::vector<uint8_t> const get_head{0x00, 0x1D, 0x00, 0x02};
    EXPECT_TRUE((get_call->payload.size() == 16) && std::equal(get_head.begin(), get_head.end(), get_call->payload.begin()));
    std::vector<uint8_t> const set_head{0x00, 0x1D, 0x00, 0x00};
    EXPECT_TRUE((set_call->payload.size() == 20) && std::equal(set_head.begin(), set_head.end(), set_call->payload.begin()));
    EXPECT_TRUE((set_call->payload.back() == 0x00) && (set_call->payload[16] == 0xC0));
    EXPECT_TRUE(static_cast<bool>(get_call->completion) && static_cast<bool>(set_call->completion));
}

TEST(controller_service_seam, unsolicited_responses_surface_as_events)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();

    // Registration flows through the dedicated backend hook.
    ControllerAction reg{};
    reg.kind = ControllerActionKind::RegisterUnsolicited;
    reg.request.talker_entity_id = ENTITY_A;
    h.ctrl->dispatch(reg, 0);
    bool registered = false;
    for (auto const& c : h.fake->calls()) {
        registered = registered || ((c.op == "register_unsolicited") && (c.target == ENTITY_A));
    }
    EXPECT_TRUE(registered);

    // An unsolicited SET_CONTROL response fans out as UnsolicitedEvent.
    auto& sink = h.fake->sink();
    EXPECT_TRUE(static_cast<bool>(sink.on_unsolicited));
    std::array<uint8_t, 6> const body{0x00, 0x1A, 0x00, 0x03, 0xAB, 0xCD};
    sink.on_unsolicited(ENTITY_A, AEM_COMMAND_SET_CONTROL, AEM_STATUS_SUCCESS, body);

    bool surfaced = false;
    for (auto const& ev : h.ctrl->drain_events()) {
        if (auto const* u = std::get_if<UnsolicitedEvent>(&ev)) {
            surfaced = (u->entity_id == ENTITY_A) && (u->command_type == AEM_COMMAND_SET_CONTROL) &&
                (u->aem_status == AEM_STATUS_SUCCESS) && (u->response.size() == body.size()) && (u->response[4] == 0xAB);
        }
    }
    EXPECT_TRUE(surfaced);
}

// The detail builder completes on the descriptors IT asked for, not on any
// READ_DESCRIPTOR response: the background crawl's responses used to count
// toward completion and finish the detail early with empty sections.
TEST(controller_service_seam, entity_detail_counts_only_the_descriptors_it_asked_for)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    (void)h.ctrl->drain_events();
    auto& sink = h.fake->sink();

    // No streams advertised: the detail is ENTITY, CONFIGURATION, AVB_INTERFACE,
    // CLOCK_SOURCE and CLOCK_DOMAIN, five descriptors.
    h.ctrl->fetch_entity_descriptors(ENTITY_A, 0);
    EXPECT_EQ(count_detail_ready(h.ctrl->drain_events()), 0);

    // Five responses from the background crawl, for descriptors the detail did
    // not ask for: not complete.
    for (uint16_t i = 0; i < 5; ++i) {
        auto const body = descriptor_body(aem::DESCRIPTOR_STRINGS, i);
        respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_STRINGS, i, AEM_STATUS_SUCCESS, body);
    }
    EXPECT_EQ(count_detail_ready(h.ctrl->drain_events()), 0);

    // Four of the five it asked for, one of them twice: still not complete.
    for (uint16_t type :
         {aem::DESCRIPTOR_ENTITY, aem::DESCRIPTOR_AVB_INTERFACE, aem::DESCRIPTOR_CLOCK_SOURCE, aem::DESCRIPTOR_CLOCK_DOMAIN}) {
        auto const body = descriptor_body(type, 0);
        respond_read_descriptor(sink, ENTITY_A, type, 0, AEM_STATUS_SUCCESS, body);
    }
    auto const dup = descriptor_body(aem::DESCRIPTOR_CLOCK_DOMAIN, 0);
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CLOCK_DOMAIN, 0, AEM_STATUS_SUCCESS, dup);
    EXPECT_EQ(count_detail_ready(h.ctrl->drain_events()), 0);

    // The last one, answered with an error: counted, and the detail is ready once.
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_NO_SUCH_DESCRIPTOR, {});
    auto const events = h.ctrl->drain_events();
    EXPECT_EQ(count_detail_ready(events), 1);
    for (auto const& ev : events) {
        if (auto const* d = std::get_if<EntityDetailReadyEvent>(&ev)) {
            EXPECT_TRUE(d->detail.entity_id == ENTITY_A);
        }
    }
}

// One CONFIGURATION cannot enqueue more than descriptors_per_configuration
// reads: the per-type cap alone let 108 types x 60000 reads be enqueued
// synchronously inside one response callback.
TEST(controller_service_seam, a_configuration_enqueues_at_most_the_per_configuration_budget)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    auto const before = h.ctrl->queued_descriptor_reads();

    // Two types of 60000 each (each within the per-type cap): 120000 advertised.
    auto const body = configuration_body({{aem::DESCRIPTOR_CONTROL, 60000}, {aem::DESCRIPTOR_MATRIX, 60000}});
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, body);

    EXPECT_EQ(h.ctrl->queued_descriptor_reads() - before, ControllerLimits{}.descriptors_per_configuration);
}

// The controller's own reads leave slots of the inflight table for a command a user asks for.
// With the table filled by them, a command sent while entities are being read is not sent.
TEST(controller_service_seam, descriptor_reads_leave_room_in_flight_for_a_users_command)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    respond_read_descriptor(
        sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, configuration_body({{aem::DESCRIPTOR_CONTROL, 40}}));
    EXPECT_TRUE(h.ctrl->queued_descriptor_reads() >= 40);
    auto const reads = [&h] {
        return std::ranges::count(h.fake->calls(), std::string{"read_descriptor"}, &FakeControllerService::AemCall::op);
    };

    // Nothing in flight: the reads fill the table up to the slots kept back.
    auto const before = reads();
    h.fake->count_inflight(0);
    h.ctrl->tick(1'000'000'000);
    EXPECT_EQ(static_cast<size_t>(reads() - before), ControllerSimple::BACKGROUND_INFLIGHT);
    EXPECT_EQ(h.fake->aem_inflight_count(), AemControllerContext::MAX_INFLIGHT - ControllerSimple::COMMAND_HEADROOM);
    EXPECT_EQ(ControllerSimple::COMMAND_HEADROOM, size_t{2});

    // With that many in flight no further read goes out, however many are queued.
    h.ctrl->tick(3'000'000'000);
    EXPECT_EQ(static_cast<size_t>(reads() - before), ControllerSimple::BACKGROUND_INFLIGHT);
    // One answered: one more read takes its place.
    h.fake->count_inflight(ControllerSimple::BACKGROUND_INFLIGHT - 1);
    h.ctrl->tick(5'000'000'000);
    EXPECT_EQ(static_cast<size_t>(reads() - before), ControllerSimple::BACKGROUND_INFLIGHT + 1);
}

TEST(controller_service_seam, stream_format_queries_leave_the_same_room)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    respond_read_descriptor(
        sink,
        ENTITY_A,
        aem::DESCRIPTOR_CONFIGURATION,
        0,
        AEM_STATUS_SUCCESS,
        configuration_body({{aem::DESCRIPTOR_STREAM_INPUT, 1}}));
    EXPECT_EQ(h.ctrl->pending_stream_format_queries(), 1U);
    auto const queries = [&h] {
        return std::ranges::count_if(h.fake->calls(), [](FakeControllerService::AemCall const& c) {
            return (c.op == "send") && (c.a == AEM_COMMAND_GET_STREAM_FORMAT);
        });
    };
    // The table is as full as the controller's own commands may make it: the query waits.
    h.fake->hold_inflight(ControllerSimple::BACKGROUND_INFLIGHT);
    h.ctrl->tick(1'000'000'000);
    EXPECT_EQ(queries(), 0);
    h.fake->hold_inflight(ControllerSimple::BACKGROUND_INFLIGHT - 1);
    h.ctrl->tick(3'000'000'000);
    EXPECT_EQ(queries(), 1);
}

// IEEE 1722.1-2021 7.2.2: descriptor_counts lists the top level descriptors.
// What a unit, a stream port or a LOCALE owns is named by its owner and is
// read from there.
TEST(controller_service_seam, a_descriptor_read_enqueues_the_descriptors_it_owns)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    auto const counts = configuration_body({{aem::DESCRIPTOR_AUDIO_UNIT, 1}, {aem::DESCRIPTOR_LOCALE, 1}});
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, counts);

    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_AUDIO_UNIT, 0, AEM_STATUS_SUCCESS, audio_unit_with_output_ports(2));
    h.ctrl->tick(1'000'000'000);  // the two ports are asked for before one of them answers
    aem::DescriptorStreamPort port{};
    port.descriptor_type = ieee::doublet_t{aem::DESCRIPTOR_STREAM_PORT_OUTPUT};
    port.descriptor_index = ieee::doublet_t{1};
    port.base_cluster = ieee::doublet_t{8};
    port.number_of_clusters = ieee::doublet_t{2};
    port.base_map = ieee::doublet_t{1};
    port.number_of_maps = ieee::doublet_t{1};
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 1, AEM_STATUS_SUCCESS, octets(port));
    aem::DescriptorLocale locale{};
    locale.base_strings = ieee::doublet_t{3};
    locale.number_of_strings = ieee::doublet_t{1};
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_LOCALE, 0, AEM_STATUS_SUCCESS, octets(locale));

    h.ctrl->tick(2'000'000'000);
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 0));
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 1));
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_AUDIO_CLUSTER, 8));
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_AUDIO_CLUSTER, 9));
    EXPECT_FALSE(was_read(*h.fake, aem::DESCRIPTOR_AUDIO_CLUSTER, 10));
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_AUDIO_MAP, 1));
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_STRINGS, 3));
}

// A configuration counts the CONTROLs it owns itself (7.2.2). A control of a
// CONTROL_BLOCK is the block's alone: it is asked for when the block is read,
// inside that answer, so the entity's backlog of reads does not empty between
// a block and its controls, and it empties when the last of them is answered.
TEST(controller_service_seam, a_control_blocks_controls_are_read_though_the_configuration_counts_none_of_them)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_ENTITY, 0, AEM_STATUS_SUCCESS, octets(aem::DescriptorEntity{}));
    auto const counts = configuration_body({{aem::DESCRIPTOR_CONTROL, 1}, {aem::DESCRIPTOR_CONTROL_BLOCK, 1}});
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, counts);
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONTROL, 0, AEM_STATUS_SUCCESS, octets(aem::DescriptorControl{}));
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(ENTITY_A), 1U);  // the block

    aem::DescriptorControlBlock block{};
    block.base_control = ieee::doublet_t{1};
    block.number_of_controls = ieee::doublet_t{2};
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONTROL_BLOCK, 0, AEM_STATUS_SUCCESS, octets(block));
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(ENTITY_A), 2U);  // its two controls, queued as it left
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(ENTITY_B), 0U);

    h.ctrl->tick(1'000'000'000);
    EXPECT_TRUE(was_read(*h.fake, aem::DESCRIPTOR_CONTROL, 1) && was_read(*h.fake, aem::DESCRIPTOR_CONTROL, 2));
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONTROL, 1, AEM_STATUS_SUCCESS, octets(aem::DescriptorControl{}));
    // A refusal answers a read as a descriptor does.
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONTROL, 2, AEM_STATUS_NO_SUCH_DESCRIPTOR, {});
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(ENTITY_A), 0U);
}

TEST(controller_service_seam, an_owned_descriptor_the_counts_listed_too_is_asked_for_once)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    auto const counts = configuration_body({{aem::DESCRIPTOR_AUDIO_UNIT, 1}, {aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 2}});
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, counts);
    auto const before = h.ctrl->queued_descriptor_reads();

    // The unit answers: its own read leaves the queue and its two ports, queued from the counts, add nothing.
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_AUDIO_UNIT, 0, AEM_STATUS_SUCCESS, audio_unit_with_output_ports(2));
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(), before - 1);

    // A third port, which the counts did not list, is one more read.
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_AUDIO_UNIT, 0, AEM_STATUS_SUCCESS, audio_unit_with_output_ports(3));
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(), before);
}

TEST(controller_service_seam, owned_descriptors_are_read_within_what_the_counts_left_of_the_budget)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();
    // The counts take all of the budget but two reads.
    auto const left = uint16_t{2};
    auto const second = static_cast<uint16_t>(ControllerLimits{}.descriptors_per_configuration - 60000 - left);
    auto const counts = configuration_body({{aem::DESCRIPTOR_CONTROL, 60000}, {aem::DESCRIPTOR_MATRIX_SIGNAL, second}});
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, counts);
    auto const before = h.ctrl->queued_descriptor_reads();

    aem::DescriptorLocale locale{};
    locale.number_of_strings = ieee::doublet_t{0xFFFF};
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_LOCALE, 0, AEM_STATUS_SUCCESS, octets(locale));
    EXPECT_EQ(h.ctrl->queued_descriptor_reads() - before, size_t{left});
}

/// The LimitReachedEvents among what the controller has to tell.
auto drain_limits(Harness& h) -> std::vector<atdecc_tools::LimitReachedEvent>
{
    std::vector<atdecc_tools::LimitReachedEvent> reached;
    for (auto const& event : h.ctrl->drain_events()) {
        if (auto const* const e = std::get_if<atdecc_tools::LimitReachedEvent>(&event)) {
            reached.push_back(*e);
        }
    }
    return reached;
}

/// Deliver ENTITY_A's CONFIGURATION listing @p entries.
void respond_configuration(Harness& h, std::vector<std::pair<uint16_t, uint16_t>> const& entries)
{
    respond_read_descriptor(
        h.fake->sink(), ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, configuration_body(entries));
}

TEST(controller_limits, the_descriptors_of_one_type_past_the_limit_are_refused_counted_and_told_once)
{
    Harness h{{.descriptors_per_type = 10}};
    h.fake->add_entity(ENTITY_A);
    auto const before = h.ctrl->queued_descriptor_reads();
    respond_configuration(h, {{aem::DESCRIPTOR_CONTROL, 11}, {aem::DESCRIPTOR_MATRIX, 13}, {aem::DESCRIPTOR_JACK_INPUT, 10}});

    EXPECT_EQ(h.ctrl->queued_descriptor_reads() - before, size_t{30});
    EXPECT_EQ(h.ctrl->refused(ControllerLimit::DescriptorsPerType), uint64_t{1 + 3});
    EXPECT_TRUE(h.ctrl->descriptors_cut_short(ENTITY_A));
    EXPECT_EQ(h.ctrl->refused(ControllerLimit::DescriptorsPerConfiguration), uint64_t{0});
    auto const told = drain_limits(h);
    EXPECT_EQ(told.size(), size_t{1});
    EXPECT_TRUE((told[0].limit == ControllerLimit::DescriptorsPerType) && (told[0].entity_id == ENTITY_A));
    EXPECT_EQ(told[0].maximum, size_t{10});
}

TEST(controller_limits, the_descriptors_of_a_configuration_past_the_limit_are_refused)
{
    Harness h{{.descriptors_per_configuration = 15}};
    h.fake->add_entity(ENTITY_A);
    auto const before = h.ctrl->queued_descriptor_reads();
    respond_configuration(h, {{aem::DESCRIPTOR_CONTROL, 9}, {aem::DESCRIPTOR_MATRIX, 9}});

    EXPECT_EQ(h.ctrl->queued_descriptor_reads() - before, size_t{15});
    EXPECT_EQ(h.ctrl->refused(ControllerLimit::DescriptorsPerConfiguration), uint64_t{3});
    EXPECT_TRUE(h.ctrl->descriptors_cut_short(ENTITY_A));
    EXPECT_FALSE(h.ctrl->descriptors_cut_short(ENTITY_B));
    auto const told = drain_limits(h);
    EXPECT_EQ(told.size(), size_t{1});
    EXPECT_TRUE(told[0].limit == ControllerLimit::DescriptorsPerConfiguration);
    EXPECT_EQ(atdecc_tools::controller_limit_name(told[0].limit), std::string_view{"descriptors-per-configuration"});
}

TEST(controller_limits, owned_descriptors_past_the_limit_are_refused_and_one_read_already_is_not_counted)
{
    Harness h{{.descriptors_per_configuration = 3}};
    h.fake->add_entity(ENTITY_A);
    respond_configuration(h, {{aem::DESCRIPTOR_AUDIO_UNIT, 1}, {aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 1}});
    respond_read_descriptor(
        h.fake->sink(), ENTITY_A, aem::DESCRIPTOR_AUDIO_UNIT, 0, AEM_STATUS_SUCCESS, audio_unit_with_output_ports(4));

    // Ports 0 to 3: 0 was listed by the counts, 1 takes the last read, 2 and 3 are refused.
    EXPECT_EQ(h.ctrl->refused(ControllerLimit::DescriptorsPerConfiguration), uint64_t{2});
    EXPECT_EQ(drain_limits(h).size(), size_t{1});
}

TEST(controller_limits, streams_past_the_limit_are_not_shown_read_or_asked_about)
{
    Harness h{{.streams_per_entity = 4}};
    h.ctrl->set_auto_probe_rx_state(true);
    h.fake->add_listener(ENTITY_A, 65535);

    auto const shown = h.ctrl->get_display_entities();
    EXPECT_EQ(shown.size(), size_t{1});
    EXPECT_EQ(shown[0].listener_stream_sinks, uint16_t{4});
    EXPECT_EQ(h.ctrl->queued_rx_state_queries(), size_t{4});
    EXPECT_EQ(h.ctrl->refused(ControllerLimit::StreamsPerEntity), uint64_t{65531});
    EXPECT_FALSE(h.ctrl->descriptors_cut_short(ENTITY_A));
    EXPECT_EQ(drain_limits(h).size(), size_t{1});

    auto const before = h.ctrl->queued_descriptor_reads();
    respond_configuration(h, {{aem::DESCRIPTOR_STREAM_INPUT, 5}, {aem::DESCRIPTOR_STREAM_OUTPUT, 6}});
    EXPECT_EQ(h.ctrl->queued_descriptor_reads() - before, size_t{8});
    EXPECT_EQ(h.ctrl->pending_stream_format_queries(), size_t{8});
    EXPECT_EQ(h.ctrl->get_display_entities()[0].talker_stream_sources, uint16_t{4});
    EXPECT_TRUE(drain_limits(h).empty());
}

TEST(controller_limits, a_stream_answer_past_the_limit_keeps_no_name_and_no_format)
{
    Harness h{{.streams_per_entity = 4}};
    h.fake->add_entity(ENTITY_A);
    auto const answer = [&h](uint16_t const index) {
        respond_read_descriptor(
            h.fake->sink(), ENTITY_A, aem::DESCRIPTOR_STREAM_INPUT, index, AEM_STATUS_NO_SUCH_DESCRIPTOR, descriptor_body(0, 0));
        aem::AemGetStreamFormatCommandPayload asked{};
        asked.descriptor_type = ieee::doublet_t{aem::DESCRIPTOR_STREAM_INPUT};
        asked.descriptor_index = ieee::doublet_t{index};
        h.fake->sink().on_aem_response(
            ENTITY_A, AEM_COMMAND_GET_STREAM_FORMAT, AEM_STATUS_NO_SUCH_DESCRIPTOR, octets(asked), std::span<uint8_t const>{});
    };
    answer(65535);
    answer(4);
    EXPECT_TRUE(h.ctrl->get_display_entities()[0].listener_stream_names.empty());
    EXPECT_TRUE(h.ctrl->get_display_entities()[0].listener_stream_formats.empty());
    answer(3);
    EXPECT_EQ(h.ctrl->get_display_entities()[0].listener_stream_names.size(), size_t{4});
    EXPECT_EQ(h.ctrl->get_display_entities()[0].listener_stream_formats.size(), size_t{4});
}

TEST(controller_limits, the_detail_of_an_entity_asks_for_the_streams_within_the_limit)
{
    Harness h{{.streams_per_entity = 4}};
    h.fake->add_listener(ENTITY_A, 65535);
    auto const before = h.ctrl->queued_descriptor_reads();
    h.ctrl->fetch_entity_descriptors(ENTITY_A, 0);
    // CONFIGURATION, AVB_INTERFACE, CLOCK_SOURCE, CLOCK_DOMAIN and four streams; ENTITY was asked for.
    EXPECT_EQ(h.ctrl->queued_descriptor_reads() - before, size_t{8});
}

TEST(controller_limits, an_entity_that_reboots_again_and_again_is_asked_for_each_sink_once)
{
    Harness h;
    h.ctrl->set_auto_probe_rx_state(true);
    h.fake->add_listener(ENTITY_A, 20);
    h.fake->add_listener(ENTITY_B, 7);
    for (uint32_t i = 0; i < 100; ++i) {
        h.fake->announce(ENTITY_A, (i + 1) % 2);
        h.ctrl->queue_rx_state_for_all();
    }
    EXPECT_EQ(h.ctrl->queued_rx_state_queries(), size_t{27});

    h.fake->sink().on_entity_departed(ENTITY_A);
    EXPECT_EQ(h.ctrl->queued_rx_state_queries(), size_t{7});
}

TEST(controller_limits, an_entity_whose_slot_another_took_is_forgotten)
{
    Harness h;
    h.ctrl->set_auto_probe_rx_state(true);
    for (uint64_t i = 1; i <= 500; ++i) {
        auto const id = Eui64{}.from_uint64(i);
        h.fake->add_listener(id, 3);
        h.fake->replace_silently(id);
    }
    h.fake->add_listener(ENTITY_A, 3);
    EXPECT_EQ(h.ctrl->entity_records(), size_t{1});
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(), size_t{1});
    EXPECT_EQ(h.ctrl->queued_rx_state_queries(), size_t{3});
}

TEST(controller_limits, an_answer_from_an_entity_that_left_starts_no_record)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    h.fake->replace_silently(ENTITY_A);
    h.fake->sink().on_entity_departed(ENTITY_A);
    EXPECT_EQ(h.ctrl->entity_records(), size_t{0});

    respond_configuration(h, {{aem::DESCRIPTOR_CONTROL, 40}});
    aem::AemGetStreamFormatCommandPayload asked{};
    asked.descriptor_type = ieee::doublet_t{aem::DESCRIPTOR_STREAM_INPUT};
    h.fake->sink().on_aem_response(
        ENTITY_A, AEM_COMMAND_GET_STREAM_FORMAT, AEM_STATUS_SUCCESS, octets(asked), std::span<uint8_t const>{});
    EXPECT_EQ(h.ctrl->entity_records(), size_t{0});
    EXPECT_EQ(h.ctrl->queued_descriptor_reads(), size_t{0});
}

TEST(controller_limits, a_limit_is_told_again_after_the_entity_rebooted)
{
    Harness h{{.descriptors_per_type = 1}};
    h.fake->add_entity(ENTITY_A);
    h.fake->announce(ENTITY_A, 5);
    respond_configuration(h, {{aem::DESCRIPTOR_CONTROL, 2}});
    respond_configuration(h, {{aem::DESCRIPTOR_CONTROL, 2}});
    EXPECT_EQ(drain_limits(h).size(), size_t{1});
    h.fake->announce(ENTITY_A, 1);
    respond_configuration(h, {{aem::DESCRIPTOR_CONTROL, 2}});
    auto const told = drain_limits(h);
    EXPECT_EQ(told.size(), size_t{1});
    EXPECT_TRUE(atdecc_tools::to_string(told[0]).ends_with("has more than is kept: the limit descriptors-per-type is 1"));
}

TEST(controller_limits, a_program_sets_its_own_and_the_others_keep_their_defaults)
{
    Harness h{{.streams_per_entity = 1000}};
    EXPECT_EQ(h.ctrl->limits().streams_per_entity, size_t{1000});
    EXPECT_EQ(h.ctrl->limits().descriptors_per_type, size_t{60000});
    EXPECT_EQ(h.ctrl->limits().descriptors_per_configuration, size_t{100000});
    h.fake->add_listener(ENTITY_A, 1000);
    EXPECT_EQ(h.ctrl->get_display_entities()[0].listener_stream_sinks, uint16_t{1000});
}

// A GET_STREAM_FORMAT response is keyed on the request it answers. Entities
// zero the echoed descriptor_type/index on an error, which used to leave the
// query pending and re-sent every retry period for ever.
TEST(controller_service_seam, an_error_stream_format_response_with_zeroed_echo_clears_its_query)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);
    auto& sink = h.fake->sink();

    // One listener sink in the configuration: one GET_STREAM_FORMAT query.
    auto const body = configuration_body({{aem::DESCRIPTOR_STREAM_INPUT, 1}});
    respond_read_descriptor(sink, ENTITY_A, aem::DESCRIPTOR_CONFIGURATION, 0, AEM_STATUS_SUCCESS, body);
    EXPECT_EQ(h.ctrl->pending_stream_format_queries(), 1U);

    auto count_format_sends = [&] {
        size_t n = 0;
        for (auto const& c : h.fake->calls()) {
            n += ((c.op == "send") && (c.a == AEM_COMMAND_GET_STREAM_FORMAT)) ? 1 : 0;
        }
        return n;
    };
    h.ctrl->tick(1'000'000'000);
    EXPECT_EQ(count_format_sends(), 1U);
    std::vector<uint8_t> request;
    for (auto const& c : h.fake->calls()) {
        if ((c.op == "send") && (c.a == AEM_COMMAND_GET_STREAM_FORMAT)) {
            request = c.payload;
        }
    }
    EXPECT_EQ(request.size(), aem::AemGetStreamFormatCommandPayload::LENGTH);

    // The entity answers NOT_SUPPORTED with the echoed type and index zeroed.
    std::array<uint8_t, aem::AemStreamFormatPayload::LENGTH> const zeroed{};
    sink.on_aem_response(ENTITY_A, AEM_COMMAND_GET_STREAM_FORMAT, AEM_STATUS_NOT_SUPPORTED, request, zeroed);

    EXPECT_EQ(h.ctrl->pending_stream_format_queries(), 0U);
    h.ctrl->tick(10'000'000'000);
    EXPECT_EQ(count_format_sends(), 1U);  // not re-sent

    // The status lands on the sink that was asked about, not slot 0 of a zeroed type.
    for (auto const& e : h.ctrl->get_display_entities()) {
        if (e.entity_id == ENTITY_A) {
            EXPECT_EQ(e.listener_stream_formats.size(), 1U);
            EXPECT_TRUE((!e.listener_stream_formats.empty()) && (e.listener_stream_formats[0] == "(Not Supported)"));
        }
    }
}

// An entity says in its ADPDU whether it has an IDENTIFY control (IEEE
// 1722.1-2021 6.2.2.19); a tool asks before it sends a SET_CONTROL nowhere.
TEST(controller_service_seam, an_identify_control_is_advertised_or_it_is_not)
{
    Harness h;
    h.fake->add_entity(ENTITY_A);                   // no flag: no identify control
    h.fake->add_entity_with_identify(ENTITY_B, 3);  // the flag and an index
    EXPECT_FALSE(h.ctrl->advertises_identify_control(ENTITY_A));
    EXPECT_TRUE(h.ctrl->advertises_identify_control(ENTITY_B));
    // An entity nobody has seen has no control to speak of.
    EXPECT_FALSE(h.ctrl->advertises_identify_control(Eui64{0xDE, 0xAD, 0, 0, 0, 0, 0, 0x01}));
}

// Responses to OUR ACMP commands surface as AcmpCommandCompletedEvents; passive
// observations of the bus (any controller's traffic, the talker's TX leg) do not.
TEST(controller_service_seam, our_acmp_responses_surface_as_command_completed_events)
{
    Harness h;
    auto& sink = h.fake->sink();
    EXPECT_TRUE(static_cast<bool>(sink.on_acmp_response));
    EXPECT_TRUE(static_cast<bool>(sink.on_acmp_timeout));

    auto count_completed = [](std::vector<atdecc_tools::ControllerEvent> const& events) {
        int n = 0;
        for (auto const& ev : events) {
            n += std::holds_alternative<AcmpCommandCompletedEvent>(ev) ? 1 : 0;
        }
        return n;
    };

    // Observed on the bus only: a connection event, no command outcome.
    sink.on_acmp_observed(make_acmp_response(ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE, ACMP_STATUS_SUCCESS));
    EXPECT_EQ(count_completed(h.ctrl->drain_events()), 0);

    // Our command's response: one outcome naming the sink.
    AcmpCommandResponse resp{};
    resp.init_response(ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE, ACMP_STATUS_SUCCESS);
    resp.talker_entity_id = ENTITY_A;
    resp.listener_entity_id = ENTITY_B;
    resp.listener_unique_id = 3;
    sink.on_acmp_response(resp);
    auto events = h.ctrl->drain_events();
    EXPECT_EQ(count_completed(events), 1);
    for (auto const& ev : events) {
        if (auto const* c = std::get_if<AcmpCommandCompletedEvent>(&ev)) {
            EXPECT_TRUE(c->ok());
            EXPECT_EQ(c->message_type, ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE);
            EXPECT_TRUE(c->listener_entity_id == ENTITY_B);
            EXPECT_EQ(c->listener_unique_id, 3);
        }
    }

    // Our command's timeout: an outcome that is not ok.
    AcmpCommandResponse cmd{};
    cmd.init_command(ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND);
    cmd.listener_entity_id = ENTITY_B;
    cmd.listener_unique_id = 3;
    sink.on_acmp_timeout(cmd);
    events = h.ctrl->drain_events();
    EXPECT_EQ(count_completed(events), 1);
    for (auto const& ev : events) {
        if (auto const* c = std::get_if<AcmpCommandCompletedEvent>(&ev)) {
            EXPECT_TRUE(c->timed_out);
            EXPECT_FALSE(c->ok());
            EXPECT_TRUE(c->listener_entity_id == ENTITY_B);
        }
    }
}

//
// Test Runner
//

// The raw backend over a local entity's ATDECC socket: discovery and the
// entity's replies travel as bare AVTPDUs, with no raw socket.
TEST(controller_service_local, discovers_an_entity_over_its_socket)
{
    auto const path = std::format("/tmp/atdecc-tools-local-{}.sock", ::getpid());
    auto entity = nanoavb::AtdeccLocalPort::open({.path = path});
    EXPECT_TRUE(entity.has_value());
    auto& port = **entity;
    size_t discovers = 0;
    port.set_receiver([&](int64_t, Eui48 const& src, std::span<uint8_t const> frame) {
        AdpDu adp{};
        span_load(adp, frame);
        if (!adp.is_entity_discover()) {
            return;
        }
        ++discovers;
        AdpDu available{};
        available.init_entity_available(ENTITY_A, 10);
        (void)port.send(src, make_const_span(available));
    });

    std::string error;
    auto service = make_local_controller_service(path, Eui64{0x0A, 0xE9, 0x1B, 0x01, 0, 0, 0, 1}, error);
    EXPECT_TRUE(service != nullptr);
    std::vector<Eui64> added;
    ControllerServiceSink sink{};
    sink.on_entity_added = [&added](DiscoveredEntity const& e) { added.push_back(e.adpdu.entity_id); };
    service->set_sink(std::move(sink));
    service->start();
    service->discover_all();
    port.on_ready(0);
    EXPECT_EQ(discovers, size_t{1});
    service->pollable()->on_ready(0);
    EXPECT_EQ(added.size(), size_t{1});
    EXPECT_TRUE(added.front() == ENTITY_A);
    EXPECT_TRUE(service->find_entity(ENTITY_A) != nullptr);
    ::unlink((path + ".lock").c_str());
}

TEST_MAIN(statusbar_atdecc_tools, atdecc_controller_service_test)
