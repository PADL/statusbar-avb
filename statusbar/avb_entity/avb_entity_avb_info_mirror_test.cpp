// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#include "statusbar/avb_entity/avb_entity_avb_info_mirror.hpp"

#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using statusbar::avb_entity::AvbInfoMirror;
using statusbar::avb_entity::reactor_ns;
using statusbar::avb_entity::reactor_time;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;

namespace {

Eui64 const kController{0x70, 0xB3, 0xD5, 0xED, 0xC2, 0x00, 0xC8, 0xF0};
Eui64 const kTarget{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0xC8, 0xF0};
Eui48 const kTargetMac{0x00, 0x1C, 0xAB, 0x00, 0xC8, 0xF0};
Eui64 const kGm{0x00, 0x01, 0xF2, 0xFF, 0xFE, 0x00, 0x68, 0x82};

constexpr int64_t SEC = 1'000'000'000;
constexpr std::chrono::seconds ONE_SECOND{1};

/// The mirror under test with its sent commands captured.
struct Rig
{
    std::vector<std::vector<uint8_t>> multicast;
    std::vector<std::vector<uint8_t>> unicast;
    std::vector<std::pair<uint16_t, std::optional<DescriptorAvbInterface>>> descriptors;
    std::vector<std::pair<uint16_t, nanoavb::AvbInfo>> infos;
    AvbInfoMirror mirror;

    Rig()
        : mirror{
              AvbInfoMirror::Config{.controller_entity_id = kController, .target_entity_id = kTarget, .poll_interval_ns = 5 * SEC},
              [this](std::span<uint8_t const> p) {
                  multicast.emplace_back(p.begin(), p.end());
                  return true;
              },
              [this](Eui48 const&, std::span<uint8_t const> p) {
                  unicast.emplace_back(p.begin(), p.end());
                  return true;
              }}
    {
        mirror.set_on_update([this](uint16_t index, DescriptorAvbInterface const* d, nanoavb::AvbInfo const* i) {
            if (d != nullptr) {
                descriptors.emplace_back(index, *d);
            }
            if (i != nullptr) {
                infos.emplace_back(index, *i);
            }
        });
    }

    /// Announce the target so the mirror learns its MAC.
    void target_available(sm::TimePoint now)
    {
        AdpDu adp{};
        adp.init_entity_available(kTarget, 31);
        std::vector<uint8_t> frame(AdpDu::LENGTH);
        span_store(std::span<uint8_t>{frame}, adp);
        mirror.receive_frame(kTargetMac, frame, now);
    }

    /// The last unicast AEM command of @p code, or nullopt.
    auto last_command(uint16_t code) -> std::optional<AemDu>
    {
        for (auto it = unicast.rbegin(); it != unicast.rend(); ++it) {
            if (it->size() >= AemDu::LENGTH) {
                AemDu hdr{};
                span_load(hdr, std::span<uint8_t const>{*it}.first(AemDu::LENGTH));
                if (hdr.command_code() == code) {
                    return hdr;
                }
            }
        }
        return std::nullopt;
    }

    /// Answer the command @p cmd with @p status and @p body.
    void respond(AemDu const& cmd, uint8_t status, std::span<uint8_t const> body, sm::TimePoint now, bool unsolicited = false)
    {
        AemDu hdr = cmd;
        hdr.init_response(cmd.command_code(), status, static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + body.size()), unsolicited);
        std::vector<uint8_t> frame(AemDu::LENGTH + body.size());
        span_store(std::span<uint8_t>{frame}.first(AemDu::LENGTH), hdr);
        std::copy(body.begin(), body.end(), frame.begin() + static_cast<std::ptrdiff_t>(AemDu::LENGTH));
        mirror.receive_frame(kTargetMac, frame, now);
    }
};

auto interface_descriptor_response(uint16_t index, uint8_t priority1) -> std::vector<uint8_t>
{
    std::vector<uint8_t> body(AemReadDescriptorResponsePayload::LENGTH + DescriptorAvbInterface::LENGTH, 0);
    DescriptorAvbInterface d{};
    d.descriptor_index = index;
    d.mac_address = kTargetMac;
    d.clock_identity = Eui64{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0xC8, 0xF0};
    d.priority1 = priority1;
    d.priority2 = 248;
    d.domain_number = 0;
    d.port_number = static_cast<uint16_t>(index + 1);
    span_store(std::span<uint8_t>{body}.subspan(AemReadDescriptorResponsePayload::LENGTH), d);
    return body;
}

auto avb_info_response(uint16_t index, Eui64 const& gm, uint32_t delay, uint8_t flags) -> std::vector<uint8_t>
{
    std::vector<uint8_t> body(AemAvbInfoPayload::LENGTH + 4, 0);
    AemAvbInfoPayload p{};
    p.descriptor_type = DESCRIPTOR_AVB_INTERFACE;
    p.descriptor_index = index;
    p.gptp_grandmaster_id = tsn::ClockIdentity{gm};
    p.propagation_delay = delay;
    p.flags = flags;
    p.msrp_mappings_count = 1;
    span_store(std::span<uint8_t>{body}.first(AemAvbInfoPayload::LENGTH), p);
    body[AemAvbInfoPayload::LENGTH + 1] = 3;  // class A, pcp 3
    body[AemAvbInfoPayload::LENGTH + 3] = 2;  // vlan 2
    return body;
}

}  // namespace

TEST(avb_entity_avb_info_mirror, discovers_reads_registers_and_polls)
{
    Rig rig;
    auto now = reactor_time(SEC);

    // Until the target answers ADP the mirror only sends ENTITY_DISCOVER.
    rig.mirror.tick(now);
    EXPECT_FALSE(rig.mirror.target_seen());
    EXPECT_EQ(rig.multicast.size(), size_t{1});
    EXPECT_TRUE(rig.unicast.empty());

    rig.target_available(now);
    EXPECT_TRUE(rig.mirror.target_seen());

    // Descriptor reads, one at a time, until NO_SUCH_DESCRIPTOR.
    now += ONE_SECOND;
    rig.mirror.tick(now);
    auto read0 = rig.last_command(AEM_COMMAND_READ_DESCRIPTOR);
    EXPECT_TRUE(read0.has_value());
    rig.respond(*read0, AEM_STATUS_SUCCESS, interface_descriptor_response(0, 246), now);
    EXPECT_EQ(rig.descriptors.size(), size_t{1});
    EXPECT_EQ(rig.descriptors[0].first, 0);
    EXPECT_EQ(static_cast<uint8_t>(rig.descriptors[0].second->priority1), 246);

    now += ONE_SECOND;
    rig.mirror.tick(now);
    auto read1 = rig.last_command(AEM_COMMAND_READ_DESCRIPTOR);
    EXPECT_TRUE(read1.has_value() && read1->sequence_id.get() != read0->sequence_id.get());
    rig.respond(*read1, AEM_STATUS_SUCCESS, interface_descriptor_response(1, 250), now);
    EXPECT_EQ(rig.descriptors.size(), size_t{2});

    now += ONE_SECOND;
    rig.mirror.tick(now);
    auto read2 = rig.last_command(AEM_COMMAND_READ_DESCRIPTOR);
    EXPECT_TRUE(read2.has_value());
    rig.respond(*read2, AEM_STATUS_NO_SUCH_DESCRIPTOR, {}, now);
    EXPECT_EQ(rig.descriptors.size(), size_t{2});
    EXPECT_EQ(rig.mirror.interfaces().size(), size_t{2});

    // Descriptors done: registration, then one GET_AVB_INFO per interface.
    now += ONE_SECOND;
    rig.mirror.tick(now);
    EXPECT_TRUE(rig.last_command(AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION).has_value());
    int polls = 0;
    for (auto const& p : rig.unicast) {
        AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{p}.first(AemDu::LENGTH));
        if (hdr.command_code() == AEM_COMMAND_GET_AVB_INFO) {
            ++polls;
        }
    }
    EXPECT_EQ(polls, 2);

    // An answer surfaces once; the same answer again is quiet.
    auto poll = rig.last_command(AEM_COMMAND_GET_AVB_INFO);
    EXPECT_TRUE(poll.has_value());
    auto const flags = avb_info_flags::AS_CAPABLE | avb_info_flags::GPTP_ENABLED | avb_info_flags::SRP_ENABLED;
    rig.respond(*poll, AEM_STATUS_SUCCESS, avb_info_response(1, kGm, 412, flags), now);
    EXPECT_EQ(rig.infos.size(), size_t{1});
    EXPECT_EQ(rig.infos[0].first, 1);
    EXPECT_EQ(rig.infos[0].second.gptp_grandmaster_id, kGm);
    EXPECT_EQ(rig.infos[0].second.propagation_delay, 412U);
    EXPECT_EQ(rig.infos[0].second.msrp_mappings.size(), size_t{1});
    EXPECT_EQ(rig.infos[0].second.msrp_mappings[0].vlan_id, 2);

    // Re-poll after the interval; an unchanged answer is not reported.
    now += 6 * ONE_SECOND;
    rig.mirror.tick(now);
    poll = rig.last_command(AEM_COMMAND_GET_AVB_INFO);
    rig.respond(*poll, AEM_STATUS_SUCCESS, avb_info_response(1, kGm, 412, flags), now);
    EXPECT_EQ(rig.infos.size(), size_t{1});

    // The device's unsolicited GET_AVB_INFO with a new grandmaster is reported.
    AemDu unsol = *poll;
    unsol.sequence_id = ieee::doublet_t{0x4242};
    rig.respond(
        unsol,
        AEM_STATUS_SUCCESS,
        avb_info_response(0, Eui64{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x76, 0x04}, 400, flags),
        now,
        true);
    EXPECT_EQ(rig.infos.size(), size_t{2});
    EXPECT_EQ(rig.infos[1].first, 0);
    EXPECT_EQ(rig.infos[1].second.gptp_grandmaster_id, (Eui64{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x76, 0x04}));
    EXPECT_TRUE(rig.mirror.find(0) != nullptr && rig.mirror.find(0)->info.has_value());
}

namespace {

/// The GET_AVB_INFO commands among @p sent.
auto avb_info_polls(std::vector<std::vector<uint8_t>> const& sent) -> size_t
{
    size_t polls = 0;
    for (auto const& p : sent) {
        AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{p}.first(AemDu::LENGTH));
        polls += hdr.command_code() == AEM_COMMAND_GET_AVB_INFO ? 1U : 0U;
    }
    return polls;
}

/// @p rig brought to the point where interface 0's descriptor is read and its first poll is
/// sent, at @p start and the three seconds after it. The time of that first poll.
auto bring_to_first_poll(Rig& rig, sm::TimePoint const start) -> sm::TimePoint
{
    rig.mirror.tick(start);
    rig.target_available(start);
    rig.mirror.tick(start + ONE_SECOND);
    rig.respond(
        *rig.last_command(AEM_COMMAND_READ_DESCRIPTOR),
        AEM_STATUS_SUCCESS,
        interface_descriptor_response(0, 246),
        start + ONE_SECOND);
    rig.mirror.tick(start + (2 * ONE_SECOND));
    rig.respond(*rig.last_command(AEM_COMMAND_READ_DESCRIPTOR), AEM_STATUS_NO_SUCH_DESCRIPTOR, {}, start + (2 * ONE_SECOND));
    rig.mirror.tick(start + (3 * ONE_SECOND));
    return start + (3 * ONE_SECOND);
}

}  // namespace

// ENTITY_DISCOVER goes out at the first tick and then once each discover interval, to the
// nanosecond, until the target answers.
TEST(avb_entity_avb_info_mirror, discovery_is_sent_once_each_interval)
{
    Rig rig;
    auto const start = reactor_time(7 * SEC);
    auto const interval = std::chrono::nanoseconds{rig.mirror.config().discover_interval_ns};
    rig.mirror.tick(start);
    EXPECT_EQ(rig.multicast.size(), size_t{1});
    rig.mirror.tick(start + interval - std::chrono::nanoseconds{1});
    EXPECT_EQ(rig.multicast.size(), size_t{1});
    rig.mirror.tick(start + interval);
    EXPECT_EQ(rig.multicast.size(), size_t{2});
    rig.mirror.tick(start + interval + ONE_SECOND);
    EXPECT_EQ(rig.multicast.size(), size_t{2});
    rig.mirror.tick(start + (2 * interval));
    EXPECT_EQ(rig.multicast.size(), size_t{3});
}

// An interface is polled again once its poll interval has passed since its last poll, to the
// nanosecond, and not before.
TEST(avb_entity_avb_info_mirror, an_interface_is_polled_once_each_interval)
{
    Rig rig;
    auto const polled = bring_to_first_poll(rig, reactor_time(3 * SEC));
    auto const interval = std::chrono::nanoseconds{rig.mirror.config().poll_interval_ns};
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{1});
    EXPECT_EQ(rig.mirror.interfaces()[0].last_poll_ns, reactor_ns(polled));
    auto const flags = avb_info_flags::AS_CAPABLE | avb_info_flags::GPTP_ENABLED;
    // Each poll is answered, so that none is sent a second time for want of an answer.
    rig.respond(*rig.last_command(AEM_COMMAND_GET_AVB_INFO), AEM_STATUS_SUCCESS, avb_info_response(0, kGm, 412, flags), polled);
    rig.mirror.tick(polled + interval - std::chrono::nanoseconds{1});
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{1});
    rig.mirror.tick(polled + interval);
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{2});
    rig.respond(
        *rig.last_command(AEM_COMMAND_GET_AVB_INFO), AEM_STATUS_SUCCESS, avb_info_response(0, kGm, 412, flags), polled + interval);
    rig.mirror.tick(polled + interval + ONE_SECOND);
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{2});
    rig.mirror.tick(polled + (2 * interval));
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{3});
}

// A poll that gets no answer is sent again once the command's timeout has passed at the time the
// mirror is told, and not before: the controller under the mirror is told the same time.
TEST(avb_entity_avb_info_mirror, an_unanswered_poll_is_sent_again_after_its_timeout)
{
    Rig rig;
    auto const polled = bring_to_first_poll(rig, reactor_time(3 * SEC));
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{1});
    rig.mirror.tick(polled + std::chrono::milliseconds{AEM_TIMEOUT_MS - 150});
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{1});
    rig.mirror.tick(polled + std::chrono::milliseconds{AEM_TIMEOUT_MS + 50});
    EXPECT_EQ(avb_info_polls(rig.unicast), size_t{2});
}

// The reactor's clock handed as its count of nanoseconds is the same time: a mirror driven by
// counts sends what one driven by time points sends, frame for frame.
TEST(avb_entity_avb_info_mirror, a_mirror_told_counts_sends_what_one_told_time_points_sends)
{
    Rig typed;
    Rig counted;
    AdpDu adp{};
    adp.init_entity_available(kTarget, 31);
    std::vector<uint8_t> available(AdpDu::LENGTH);
    span_store(std::span<uint8_t>{available}, adp);
    int64_t const start = 200 * SEC;  // later than the target's valid time: a frame taken as received at 0 has expired
    for (int64_t t = start; t <= start + (30 * SEC); t += SEC / 2) {
        typed.mirror.tick(reactor_time(t));
        counted.mirror.tick(t);
        if (t == start + (5 * SEC)) {
            typed.mirror.receive_frame(kTargetMac, available, reactor_time(t));
            counted.mirror.receive_frame(kTargetMac, available, t);
        }
        auto const read = typed.last_command(AEM_COMMAND_READ_DESCRIPTOR);
        if (read.has_value() && (t == start + (8 * SEC))) {
            typed.respond(*read, AEM_STATUS_NO_SUCH_DESCRIPTOR, {}, reactor_time(t));
            counted.respond(*read, AEM_STATUS_NO_SUCH_DESCRIPTOR, {}, reactor_time(t));
        }
    }
    EXPECT_TRUE(typed.multicast.size() >= 3);  // discovery ran before the target answered
    EXPECT_TRUE(typed.unicast.size() >= 2);    // a descriptor read and the registration
    EXPECT_TRUE(typed.multicast == counted.multicast);
    EXPECT_TRUE(typed.unicast == counted.unicast);
    EXPECT_EQ(typed.mirror.target_seen(), counted.mirror.target_seen());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_avb_info_mirror_test)
