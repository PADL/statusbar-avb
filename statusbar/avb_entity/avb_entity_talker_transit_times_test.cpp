// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#include "statusbar/avb_entity/avb_entity_talker_transit_times.hpp"

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"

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

// A refusal (NOT_IMPLEMENTED) and a read no one answers are reported unknown
TEST(avb_entity_talker_transit_times, a_refusal_or_no_answer_is_unknown)
{
    Rig rig;
    rig.times.ask(0, kTalker, 0);
    rig.times.ask(1, kTalker, 1);
    rig.times.tick(at(0));
    rig.answer(0, AEM_STATUS_NOT_IMPLEMENTED, 0, 10);
    for (int64_t ms = 20; ms < 3'000; ms += 10) {
        rig.times.tick(at(ms));
    }
    EXPECT_TRUE((rig.reports == Reports{{0, std::nullopt}, {1, std::nullopt}}));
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
