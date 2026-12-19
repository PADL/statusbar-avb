// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for NanoAvbAemController

#include "statusbar/nanoavb/nanoavb_controller.hpp"

#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <vector>

using namespace statusbar;
using namespace statusbar::nanoavb;
using namespace statusbar::atdecc;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;

namespace {

Eui64 const CONTROLLER_ID{0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x01};
Eui64 const TARGET_ID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
Eui48 const TARGET_MAC{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};

auto test_time(int ms) -> sm::TimePoint
{
    return sm::TimePoint{} + std::chrono::milliseconds(ms);
}

}  // namespace

TEST(nanoavb_controller, construction)
{
    NanoAvbAemController controller{CONTROLLER_ID};
    EXPECT_EQ(controller.entity_id(), CONTROLLER_ID);
    EXPECT_EQ(controller.entity_count(), 0U);
    EXPECT_EQ(controller.acmp_inflight_count(), 0U);
    EXPECT_EQ(controller.aem_inflight_count(), 0U);
}

TEST(nanoavb_controller, discover_all_sends)
{
    std::vector<std::vector<uint8_t>> sent;
    AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_multicast = [&](std::span<uint8_t const> packet) {
        sent.emplace_back(packet.begin(), packet.end());
        return true;
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.discover_all(sm::TimePoint{});

    EXPECT_EQ(sent.size(), 1U);
}

TEST(nanoavb_controller, receive_adp_available)
{
    std::vector<Eui64> available;
    AemControllerEntityCallbacks callbacks;
    callbacks.on_entity_available = [&](DiscoveredEntity const& e) { available.push_back(e.adpdu.entity_id); };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};

    AdpDu adp{};
    adp.init_entity_available(TARGET_ID, 31);
    adp.available_index = 1;

    controller.receive_adp(adp, TARGET_MAC, test_time(0));

    EXPECT_EQ(controller.entity_count(), 1U);
    EXPECT_EQ(available.size(), 1U);

    auto mac = controller.mac_for_entity(TARGET_ID);
    EXPECT_TRUE(mac.has_value());
    EXPECT_TRUE(*mac == TARGET_MAC);
}

TEST(nanoavb_controller, connect_stream_sends_acmp)
{
    std::vector<std::vector<uint8_t>> sent;
    AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_multicast = [&](std::span<uint8_t const> packet) {
        sent.emplace_back(packet.begin(), packet.end());
        return true;
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});

    Eui64 const talker{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x10};
    Eui64 const listener{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x20};

    bool ok = controller.connect_stream(talker, 0, listener, 0, sm::TimePoint{});
    EXPECT_TRUE(ok);
    EXPECT_EQ(controller.acmp_inflight_count(), 1U);
}

// Regression: the controller MUST emit ACMP commands in the pre-2021 56-byte
// (control_data_length=44) "2016" short form on L2. Per IEEE 1722.1 a receiver
// must accept the 96-byte 2021 extended form and ignore the extra bytes, but
// several shipping devices (e.g. the DSP processor) silently DROP the oversized PDU -- so a
// controller that emits the 2021 form on L2 silently fails to connect them. The
// bug was tx_command serializing the whole struct via make_const_span (84-byte
// cdl) instead of acmp_serialize_2016 (the L2 short form, matching the entity
// talker/listener TX).
TEST(nanoavb_controller, connect_command_is_2016_short_form)
{
    std::vector<std::vector<uint8_t>> sent;
    AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_multicast = [&](std::span<uint8_t const> packet) {
        sent.emplace_back(packet.begin(), packet.end());
        return true;
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});

    Eui64 const talker{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x10};
    Eui64 const listener{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x20};
    EXPECT_TRUE(controller.connect_stream(talker, 0, listener, 0, sm::TimePoint{}));

    EXPECT_EQ(sent.size(), 1U);
    if (!sent.empty()) {
        auto const& pkt = sent.front();
        // 56-byte 2016 short form on the wire -- NOT the 96-byte 2021 extended form.
        EXPECT_EQ(pkt.size(), AcmpDu::LENGTH);
        // control_data_length == 44 (2016), not 84 (2021). Byte 2 low 3 bits + byte 3.
        if (pkt.size() >= 4) {
            uint16_t const cdl = static_cast<uint16_t>(((pkt[2] & 0x07) << 8) | pkt[3]);
            EXPECT_EQ(cdl, AcmpDu::DATA_LENGTH);
            EXPECT_EQ(pkt[1] & 0x0F, ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
        }
    }
}

TEST(nanoavb_controller, send_aem_needs_discovered_mac)
{
    std::vector<std::vector<uint8_t>> unicast_sent;
    AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_unicast = [&](Eui48 const&, std::span<uint8_t const> packet) {
        unicast_sent.emplace_back(packet.begin(), packet.end());
        return true;
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});

    // AEM command to unknown entity - should fail (no MAC)
    // The command will be queued but tx_command returns false
    auto ok = controller.read_descriptor(TARGET_ID, 0x0000, 0x0000, sm::TimePoint{});
    // Command was accepted internally but send failed
    EXPECT_TRUE(ok);
    EXPECT_EQ(unicast_sent.size(), 0U);  // No packet sent because MAC unknown
}

TEST(nanoavb_controller, send_aem_after_discovery)
{
    std::vector<std::vector<uint8_t>> unicast_sent;
    AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_unicast = [&](Eui48 const&, std::span<uint8_t const> packet) {
        unicast_sent.emplace_back(packet.begin(), packet.end());
        return true;
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});

    // Discover entity first
    AdpDu adp{};
    adp.init_entity_available(TARGET_ID, 31);
    adp.available_index = 1;
    controller.receive_adp(adp, TARGET_MAC, test_time(0));

    // Now AEM command should succeed
    controller.read_descriptor(TARGET_ID, 0x0000, 0x0000, sm::TimePoint{});
    EXPECT_EQ(unicast_sent.size(), 1U);
    EXPECT_EQ(controller.aem_inflight_count(), 1U);
}

// The controller's inflight match is on sequence_id, responding entity and
// command code, so another entity's response carrying our sequence_id leaves
// our command inflight and is not reported as that entity's answer.
TEST(nanoavb_controller, another_entitys_response_with_our_sequence_id_completes_nothing)
{
    std::vector<std::vector<uint8_t>> unicast_sent;
    std::vector<Eui64> answered_by;
    AemControllerEntityCallbacks callbacks;
    callbacks.send_atdecc_unicast = [&](Eui48 const&, std::span<uint8_t const> packet) {
        unicast_sent.emplace_back(packet.begin(), packet.end());
        return true;
    };
    callbacks.on_aem_response = [&](Eui64 target, uint16_t, uint8_t, std::span<uint8_t const>, std::span<uint8_t const>) {
        answered_by.push_back(target);
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});
    AdpDu adp{};
    adp.init_entity_available(TARGET_ID, 31);
    adp.available_index = 1;
    controller.receive_adp(adp, TARGET_MAC, test_time(0));
    controller.read_descriptor(TARGET_ID, 0x0000, 0x0000, sm::TimePoint{});
    EXPECT_EQ(unicast_sent.size(), 1U);
    EXPECT_EQ(controller.aem_inflight_count(), 1U);

    AemDu sent{};
    span_load(sent, make_const_span(unicast_sent[0]));

    // Another entity answers with the same sequence_id (its own counter): dropped.
    Eui64 const OTHER_ID{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x99};
    AemDu du{};
    du.init_response(AEM_COMMAND_READ_DESCRIPTOR, AEM_STATUS_SUCCESS, AemDu::AEM_DATA_LENGTH);
    du.controller_entity_id = CONTROLLER_ID;
    du.target_entity_id = OTHER_ID;
    du.sequence_id = sent.sequence_id;
    auto const other_header = make_const_span(du);
    controller.receive_aecp(std::vector<uint8_t>(other_header.begin(), other_header.end()), test_time(10));
    EXPECT_EQ(controller.aem_inflight_count(), 1U);
    EXPECT_TRUE(answered_by.empty());

    // The entity we asked answers: completed and reported as its answer.
    du.target_entity_id = TARGET_ID;
    auto const header = make_const_span(du);
    controller.receive_aecp(std::vector<uint8_t>(header.begin(), header.end()), test_time(20));
    EXPECT_EQ(controller.aem_inflight_count(), 0U);
    EXPECT_EQ(answered_by.size(), 1U);
    EXPECT_TRUE(!answered_by.empty() && answered_by[0] == TARGET_ID);
}

TEST(nanoavb_controller, unsolicited_response_reaches_callback)
{
    std::vector<uint8_t> body_seen;
    Eui64 from{};
    uint16_t cmd_seen = 0;
    uint8_t status_seen = 0xFF;
    AemControllerEntityCallbacks callbacks;
    callbacks.on_unsolicited = [&](Eui64 target, uint16_t cmd, uint8_t status, std::span<uint8_t const> data, sm::TimePoint) {
        from = target;
        cmd_seen = cmd;
        status_seen = status;
        body_seen.assign(data.begin(), data.end());
    };
    bool solicited_response_seen = false;
    callbacks.on_aem_response = [&](Eui64, uint16_t, uint8_t, std::span<uint8_t const>, std::span<uint8_t const>) {
        solicited_response_seen = true;
    };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});

    // An unsolicited SET_CONTROL response: the entity's own sequence
    // counter (no matching in-flight command), U bit set.
    AemDu du{};
    du.init_response(AEM_COMMAND_SET_CONTROL, AEM_STATUS_SUCCESS, 20, /*unsolicited=*/true);
    du.controller_entity_id = CONTROLLER_ID;
    du.target_entity_id = TARGET_ID;
    du.sequence_id = 0x1234;
    std::array<uint8_t, 6> const body{0x00, 0x1A, 0x00, 0x03, 0xAB, 0xCD};

    std::vector<uint8_t> frame;
    auto const header = make_const_span(du);
    frame.assign(header.begin(), header.end());
    frame.insert(frame.end(), body.begin(), body.end());
    controller.receive_aecp(frame, test_time(10));

    EXPECT_TRUE(from == TARGET_ID);
    EXPECT_EQ(cmd_seen, AEM_COMMAND_SET_CONTROL);
    EXPECT_EQ(status_seen, AEM_STATUS_SUCCESS);
    EXPECT_EQ(body_seen.size(), body.size());
    EXPECT_TRUE(!body_seen.empty() && body_seen[4] == 0xAB);
    // It must not masquerade as a solicited response.
    EXPECT_FALSE(solicited_response_seen);

    // A NON-unsolicited response with an unknown sequence stays dropped.
    body_seen.clear();
    du.init_response(AEM_COMMAND_SET_CONTROL, AEM_STATUS_SUCCESS, 20, /*unsolicited=*/false);
    du.controller_entity_id = CONTROLLER_ID;
    du.target_entity_id = TARGET_ID;
    du.sequence_id = 0x4321;
    auto const header2 = make_const_span(du);
    frame.assign(header2.begin(), header2.end());
    frame.insert(frame.end(), body.begin(), body.end());
    controller.receive_aecp(frame, test_time(20));
    EXPECT_TRUE(body_seen.empty());
    EXPECT_FALSE(solicited_response_seen);
}

TEST(nanoavb_controller, a_response_longer_than_524_octets_is_handed_on_whole)
{
    // Milan v1.3 5.4.1: "A PAAD-AE is allowed to transmit AECP response
    // packets with no limitation of the control_data_length field", against
    // IEEE 1722.1-2021 9.2.2.6 and its 524. A full GET_AUDIO_MAP partition is
    // 176 mappings, 1420 octets after the AEM header. The controller does
    // not ask AemDu::is_valid(), which holds a PDU to the 524, and hands the
    // whole body on.
    constexpr size_t MILAN_AUDIO_MAP_BODY = 1420;
    std::vector<uint8_t> body_seen;
    AemControllerEntityCallbacks callbacks;
    callbacks.on_unsolicited = [&](Eui64, uint16_t, uint8_t, std::span<uint8_t const> data, sm::TimePoint) {
        body_seen.assign(data.begin(), data.end());
    };
    NanoAvbAemController controller{CONTROLLER_ID, callbacks};
    controller.start(sm::TimePoint{});

    AemDu du{};
    du.init_response(
        AEM_COMMAND_GET_AUDIO_MAP, AEM_STATUS_SUCCESS, static_cast<uint16_t>(AemDu::AEM_DATA_LENGTH + MILAN_AUDIO_MAP_BODY), true);
    du.controller_entity_id = CONTROLLER_ID;
    du.target_entity_id = TARGET_ID;
    EXPECT_FALSE(du.is_valid());  // over the 524 of 9.2.2.6
    std::vector<uint8_t> frame;
    auto const header = make_const_span(du);
    frame.assign(header.begin(), header.end());
    frame.resize(frame.size() + MILAN_AUDIO_MAP_BODY, 0x5A);
    frame.back() = 0xA5;
    controller.receive_aecp(frame, test_time(10));

    EXPECT_EQ(body_seen.size(), MILAN_AUDIO_MAP_BODY);
    EXPECT_TRUE(!body_seen.empty() && body_seen.front() == 0x5A && body_seen.back() == 0xA5);
}

TEST(nanoavb_controller, tick_expires_entities)
{
    std::vector<Eui64> departed;
    AemControllerEntityCallbacks callbacks;
    callbacks.on_entity_available = [](DiscoveredEntity const&) {};
    callbacks.on_entity_departing = [&](Eui64 id) { departed.push_back(id); };

    NanoAvbAemController controller{CONTROLLER_ID, callbacks};

    AdpDu adp{};
    adp.init_entity_available(TARGET_ID, 1);  // valid_time=1 -> 2 seconds
    adp.available_index = 1;
    controller.receive_adp(adp, TARGET_MAC, test_time(0));
    EXPECT_EQ(controller.entity_count(), 1U);

    controller.tick(test_time(3000));
    EXPECT_EQ(controller.entity_count(), 0U);
    EXPECT_EQ(departed.size(), 1U);
}

//
// Test Runner
//

TEST_MAIN(statusbar_nanoavb, nanoavb_controller_test)
