// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#include "statusbar/avb_entity/avb_entity_talker_transit_times.hpp"

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using statusbar::avb_entity::TalkerTransitTimes;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;

namespace {

Eui64 const kListener{0x70, 0xB3, 0xD5, 0xED, 0xC2, 0x00, 0xC8, 0xF0};
Eui64 const kTalker{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0xC8, 0xF0};
Eui64 const kOther{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0xC8, 0xF1};
Eui48 const kTalkerMac{0x00, 0x1C, 0xAB, 0x00, 0xC8, 0xF0};

using Reports = std::vector<std::pair<uint16_t, std::optional<uint64_t>>>;

auto at(int64_t const ms) -> sm::TimePoint
{
    return sm::TimePoint{std::chrono::milliseconds{ms}};
}

/// The reader under test, its commands captured, its reports kept, the talkers it may reach `discovered`.
struct Rig
{
    std::vector<std::vector<uint8_t>> sent;
    Reports reports;
    std::vector<Eui64> discovered{kTalker};
    TalkerTransitTimes times;

    Rig()
        : times{
              kListener,
              [this](Eui64 const& entity) {
                  return std::ranges::contains(discovered, entity) ? std::optional{kTalkerMac} : std::nullopt;
              },
              [this](Eui48 const&, std::span<uint8_t const> p) {
                  sent.emplace_back(p.begin(), p.end());
                  return true;
              },
              [this](uint16_t const index, std::optional<uint64_t> const ns) { reports.emplace_back(index, ns); }}
    {}

    /// Answer the `k`th GET_MAX_TRANSIT_TIME sent with `status` and `ns`.
    void answer(size_t const k, uint8_t const status, uint64_t const ns, int64_t const ms)
    {
        AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{sent.at(k)}.first(AemDu::LENGTH));
        AemGetMaxTransitTimeCommandPayload asked{};
        span_load(asked, std::span<uint8_t const>{sent.at(k)}.subspan(AemDu::LENGTH, AemGetMaxTransitTimeCommandPayload::LENGTH));
        AemSetMaxTransitTimePayload const body{
            .descriptor_type = asked.descriptor_type, .descriptor_index = asked.descriptor_index, .max_transit_time = ns};
        hdr.init_response(AEM_COMMAND_GET_MAX_TRANSIT_TIME, status, static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + body.LENGTH));
        std::vector<uint8_t> frame(AemDu::LENGTH + AemSetMaxTransitTimePayload::LENGTH);
        span_store(std::span<uint8_t>{frame}.first(AemDu::LENGTH), hdr);
        span_store(std::span<uint8_t>{frame}.subspan(AemDu::LENGTH), body);
        EXPECT_TRUE(times.receive_aecp(frame, at(ms)));
    }

    /// The command_type of the last command sent (none sent: 0xFFFF).
    [[nodiscard]] auto last_command() const -> uint16_t
    {
        if (sent.empty()) {
            return 0xFFFF;
        }
        AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{sent.back()}.first(AemDu::LENGTH));
        return hdr.command_code();
    }

    /// Answer the `k`th command sent, a GET_STREAM_INFO, with SUCCESS: `length` octets (48: IEEE 1722.1-2013, 56: Milan
    /// up to v1.2, 84: IEEE 1722.1-2021), msrp_accumulated_latency `latency_ns`, then a trailer past its length.
    void answer_stream_info(size_t const k, size_t const length, uint32_t const latency_ns, int64_t const ms)
    {
        AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{sent.at(k)}.first(AemDu::LENGTH));
        EXPECT_EQ(hdr.command_code(), AEM_COMMAND_GET_STREAM_INFO);
        AemGetStreamInfoCommandPayload asked{};
        span_load(asked, std::span<uint8_t const>{sent.at(k)}.subspan(AemDu::LENGTH, AemGetStreamInfoCommandPayload::LENGTH));
        AemStreamInfoPayload body{};
        body.descriptor_type = asked.descriptor_type;
        body.descriptor_index = asked.descriptor_index;
        body.msrp_accumulated_latency = latency_ns;
        hdr.init_response(AEM_COMMAND_GET_STREAM_INFO, AEM_STATUS_SUCCESS, static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + length));
        std::vector<uint8_t> frame(AemDu::LENGTH + length + 4, uint8_t{0});  // 4 octets past it, as a frame's padding
        span_store(std::span<uint8_t>{frame}.first(AemDu::LENGTH), hdr);
        span_store(std::span<uint8_t>{frame}.subspan(AemDu::LENGTH, AemStreamInfoPayload::LENGTH), body);
        EXPECT_TRUE(times.receive_aecp(frame, at(ms)));
    }
};

}  // namespace

// A sink asked for is read at the next tick once its talker is discovered (not before), its STREAM_OUTPUT named, and
// the answer reported; asked again for the same binding (its talker rediscovered), it is read again, once
TEST(avb_entity_talker_transit_times, a_settled_sink_s_talker_offset_is_read_and_reported)
{
    Rig rig;
    rig.discovered.clear();
    rig.times.ask(3, kTalker, 7);
    rig.times.tick(at(0));
    EXPECT_TRUE(rig.sent.empty());  // not discovered yet: nowhere to send it
    rig.discovered = {kTalker};
    rig.times.tick(at(10));
    EXPECT_EQ(rig.sent.size(), size_t{1});
    AemDu hdr{};
    span_load(hdr, std::span<uint8_t const>{rig.sent.front()}.first(AemDu::LENGTH));
    EXPECT_TRUE(hdr.target_entity_id == kTalker && hdr.controller_entity_id == kListener);
    EXPECT_EQ(hdr.command_code(), AEM_COMMAND_GET_MAX_TRANSIT_TIME);
    rig.answer(0, AEM_STATUS_SUCCESS, 400'000, 20);
    EXPECT_TRUE((rig.reports == Reports{{3, 400'000U}}));
    rig.times.ask(3, kTalker, 7);  // rediscovered: read again, nothing voided
    rig.times.tick(at(30));
    rig.times.tick(at(40));
    EXPECT_EQ(rig.sent.size(), size_t{2});
    EXPECT_EQ(rig.reports.size(), size_t{1});
}

// A refusal (NOT_IMPLEMENTED) and a read no one answers are followed by GET_STREAM_INFO; that unanswered too, each is
// reported unknown
TEST(avb_entity_talker_transit_times, a_refusal_or_no_answer_is_unknown)
{
    Rig rig;
    rig.times.ask(0, kTalker, 0);
    rig.times.ask(1, kTalker, 1);
    rig.times.tick(at(0));
    rig.answer(0, AEM_STATUS_NOT_IMPLEMENTED, 0, 10);
    for (int64_t ms = 20; ms < 6'000; ms += 10) {
        rig.times.tick(at(ms));
    }
    EXPECT_TRUE((rig.reports == Reports{{0, std::nullopt}, {1, std::nullopt}}));
    auto const stream_infos = std::ranges::count_if(rig.sent, [](auto const& packet) {
        AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{packet}.first(AemDu::LENGTH));
        return hdr.command_code() == AEM_COMMAND_GET_STREAM_INFO;
    });
    EXPECT_TRUE(stream_infos >= 2);  // one for each sink, each perhaps retried
    EXPECT_FALSE(rig.times.source_for(0).has_value());
}

// A talker that refuses GET_MAX_TRANSIT_TIME (NOT_IMPLEMENTED) or leaves it unanswered and answers GET_STREAM_INFO in
// the pre-1.3 Milan layout (56 octets) gives its offset in msrp_accumulated_latency (Milan v1.3 5.4.2.10.2's note)
TEST(avb_entity_talker_transit_times, a_refusing_pre_1_3_talker_s_stream_info_is_its_offset)
{
    Rig rig;
    rig.times.ask(0, kTalker, 2);
    rig.times.tick(at(0));
    rig.answer(0, AEM_STATUS_NOT_IMPLEMENTED, 0, 5);
    EXPECT_TRUE(rig.reports.empty());  // GET_STREAM_INFO first
    rig.times.tick(at(10));
    EXPECT_EQ(rig.sent.size(), size_t{2});
    AemGetStreamInfoCommandPayload asked{};
    span_load(asked, std::span<uint8_t const>{rig.sent.at(1)}.subspan(AemDu::LENGTH, AemGetStreamInfoCommandPayload::LENGTH));
    EXPECT_TRUE(asked.descriptor_type.get() == DESCRIPTOR_STREAM_OUTPUT && asked.descriptor_index.get() == 2);
    rig.answer_stream_info(1, TalkerTransitTimes::PRE_1_3_MILAN_STREAM_INFO_LENGTH, 250'000, 15);
    EXPECT_TRUE((rig.reports == Reports{{0, 250'000U}}));
    EXPECT_TRUE(rig.times.source_for(0) == TalkerTransitTimes::Source::stream_info);

    rig.times.ask(0, kTalker, 2);  // read again: its PTO changed, GET_MAX_TRANSIT_TIME left unanswered
    rig.times.tick(at(20));
    EXPECT_EQ(rig.last_command(), AEM_COMMAND_GET_MAX_TRANSIT_TIME);
    int64_t ms = 30;
    for (; ms < 5'000 && rig.last_command() != AEM_COMMAND_GET_STREAM_INFO; ms += 10) {
        rig.times.tick(at(ms));  // GET_MAX_TRANSIT_TIME sent, retried and timed out
    }
    EXPECT_TRUE(rig.reports.size() == 1 && rig.last_command() == AEM_COMMAND_GET_STREAM_INFO);
    rig.answer_stream_info(rig.sent.size() - 1, TalkerTransitTimes::PRE_1_3_MILAN_STREAM_INFO_LENGTH, 125'000, ms);
    EXPECT_TRUE((rig.reports == Reports{{0, 250'000U}, {0, 125'000U}}));
}

// A GET_STREAM_INFO of IEEE 1722.1-2013's layout (48 octets) or 1722.1-2021's (84: Milan v1.3's) carries the talker's
// AccumulatedLatency, not its offset: never used as one, reported unknown; GET_MAX_TRANSIT_TIME's answer is its own
TEST(avb_entity_talker_transit_times, a_1_3_or_2013_layout_s_stream_info_is_never_its_offset)
{
    for (size_t const length : {size_t{48}, size_t{84}}) {
        Rig rig;
        rig.times.ask(1, kTalker, 0);
        rig.times.tick(at(0));
        rig.answer(0, AEM_STATUS_NOT_IMPLEMENTED, 0, 5);
        rig.times.tick(at(10));
        rig.answer_stream_info(1, length, 262'620, 15);
        EXPECT_TRUE((rig.reports == Reports{{1, std::nullopt}}));
        EXPECT_FALSE(rig.times.source_for(1).has_value());
    }
    Rig rig;
    rig.times.ask(1, kTalker, 0);
    rig.times.tick(at(0));
    rig.answer(0, AEM_STATUS_SUCCESS, 2'000'000, 5);
    EXPECT_TRUE((rig.reports == Reports{{1, 2'000'000U}}));
    EXPECT_TRUE(rig.times.source_for(1) == TalkerTransitTimes::Source::max_transit_time);
    EXPECT_EQ(rig.sent.size(), size_t{1});  // answered: no GET_STREAM_INFO
}

// Nine sinks on one talker: one read to it at a time, the next at the tick after an answer, and every one answered
TEST(avb_entity_talker_transit_times, nine_sinks_on_one_talker_are_each_answered_one_at_a_time)
{
    Rig rig;
    for (uint16_t k = 0; k < 9; ++k) {
        rig.times.ask(k, kTalker, k);
    }
    for (size_t k = 0; k < 9; ++k) {
        rig.times.tick(at(static_cast<int64_t>(10 * k)));
        EXPECT_EQ(rig.sent.size(), k + 1);
        rig.answer(k, AEM_STATUS_SUCCESS, 1'000 + k, static_cast<int64_t>((10 * k) + 5));
    }
    EXPECT_EQ(rig.reports.size(), size_t{9});
    EXPECT_TRUE(std::ranges::all_of(rig.reports, [](auto const& r) { return r.second == 1'000U + r.first; }));
}

// A read that concludes after a later one for the same sink (asked again meanwhile) is stale: its timeout does not
// overwrite the later answer
TEST(avb_entity_talker_transit_times, a_late_timeout_does_not_overwrite_a_later_answer)
{
    Rig rig;
    rig.times.ask(2, kTalker, 4);
    rig.times.tick(at(0));         // the first read
    rig.times.ask(2, kTalker, 4);  // its talker rediscovered
    rig.times.tick(at(10));        // the second
    EXPECT_EQ(rig.sent.size(), size_t{2});
    rig.answer(1, AEM_STATUS_SUCCESS, 750'000, 20);
    for (int64_t ms = 30; ms < 3'000; ms += 10) {
        rig.times.tick(at(ms));  // the first times out
    }
    EXPECT_TRUE((rig.reports == Reports{{2, 750'000U}}));
}

// A sink bound elsewhere is reported unknown at once, and the old binding's answer dropped; one forgotten is reported
// unknown and nothing more
TEST(avb_entity_talker_transit_times, a_rebound_or_forgotten_sink_is_unknown_and_a_stale_answer_dropped)
{
    Rig rig;
    rig.discovered = {kTalker, kOther};
    rig.times.ask(2, kTalker, 4);
    rig.times.tick(at(0));
    rig.times.ask(2, kOther, 1);
    EXPECT_TRUE((rig.reports == Reports{{2, std::nullopt}}));
    rig.answer(0, AEM_STATUS_SUCCESS, 2'000'000, 10);  // the old binding's: dropped
    EXPECT_EQ(rig.reports.size(), size_t{1});
    rig.times.tick(at(20));
    rig.answer(1, AEM_STATUS_SUCCESS, 750'000, 30);
    rig.times.forget(2);
    rig.times.forget(2);  // twice: once reported
    EXPECT_TRUE((rig.reports == Reports{{2, std::nullopt}, {2, 750'000U}, {2, std::nullopt}}));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_talker_transit_times_test)
