// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones entity's input mix, through the kit, on test ports: a talker's AAF output connected by
// ACMP to the tones entity's first AAF input, both on one media clock (gPTP time, both started at
// the same instant), and a third entity listening to both of their AAF outputs. Once the input has
// locked, every sample the tones entity sends is its own tone plus the talker's sample presented D
// before it: checked sample by sample, channel by channel, as the third entity decodes them.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_acmp_pdu.hpp"
#include "statusbar/avb_entity/avb_entity_input_mix.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_data.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;
using TimePoint = sm::TimePoint;

namespace {

constexpr Eui64 CONTROLLER{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
constexpr size_t CH = 8;
constexpr double PERIOD_NS = 1e9 / 96'000.0;
constexpr int64_t D = 96;  // the default input_mix_delay_ns, 1 ms, at 96 kHz

using Bytes = std::vector<uint8_t>;
/// The samples of a stream by their place on the grid: each a frame of CH channels.
using Frames = std::map<int64_t, std::array<float, CH>>;

/// The reactor's clock for an entity started in a test: deterministic, 1 ms a read.
struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

auto tones_blob() -> Bytes
{
    std::ifstream in(statusbar::test::functional_test_data(__FILE__, "testdata/entity_audio_tones_aaf.bin"), std::ios::binary);
    return Bytes{std::istreambuf_iterator<char>(in), {}};
}

auto ns_of(TimePoint const t) -> int64_t
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

auto raw_of(TimePoint const t) -> realtime::MonotonicRawClock::time_point
{
    return realtime::MonotonicRawClock::time_point{t.time_since_epoch()};
}

/// The packaged tones kind's configuration for entity @p id at @p mac, its streams sent whether or
/// not a listener is registered (no bridge here), on a test port.
auto entity_config(Eui64 const& id, Eui48 const& mac) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig c{};
    c.entity_id = id;
    c.interface_name = "no-such-interface";
    c.interface_mac = mac;
    c.descriptor_storage_blob = tones_blob();
    c.milan = true;
    c.atdecc_profile = "milan13-shared-acquire";
    c.gate_talker_on_listener = false;
    c.stream_address_mode = "static";
    c.stream_shaping = "none";
    c.vlan_id = 2;
    c.media_lock_to_gptp = true;
    c.sensors_hwmon.clear();
    c.sensors_cpu_times.clear();
    return c;
}

/// One tones entity on a test port, driven as a controller, the reactor and the media timer would.
class Side
{
  public:
    Side(Eui64 const& id, Eui48 const& mac)
        : id_{id}
        , entity_{std::move(*AvbEntityTones::create(entity_config(id, mac)))}
    {
        EXPECT_TRUE(entity_->kit().stream_port(0).open_test({.hardware_address = mac}).has_value());
        entity_->components().adp_advertiser.set_random_delay(
            [](std::chrono::milliseconds) { return std::chrono::milliseconds{0}; });
    }

    void start(TimePoint const now)
    {
        EXPECT_TRUE(entity_->start(reactor_, now).has_value());
        entity_->net_handlers()->atdecc_handler().set_send_tap([this](Eui48 const&, std::span<uint8_t const> f) {
            atdecc_sent.emplace_back(f.begin(), f.end());
            return true;
        });
        entity_->on_link_up(now + std::chrono::milliseconds{100});
        entity_->on_gptp_announce(now + std::chrono::milliseconds{110}, true);
    }

    void cycle(TimePoint const now)
    {
        entity_->tell_cycle_time(ns_of(now), raw_of(now));
        entity_->net_handlers()->atdecc_handler().tick(ns_of(now));
        entity_->end_cycle(ns_of(now));
    }

    void atdecc(std::span<uint8_t const> const frame, TimePoint const now)
    {
        entity_->net_handlers()->atdecc_handler().dispatch_frame(ns_of(now), Eui48{0x02, 0, 0, 0, 0, 0x0A}, frame);
    }

    /// A controller's CONNECT_RX_COMMAND: this entity's input @p sink to @p talker's output @p source.
    void connect(uint16_t const sink, Eui64 const& talker, uint16_t const source, TimePoint const now)
    {
        atdecc::AcmpCommandResponse cmd{};
        cmd.init_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
        cmd.controller_entity_id = CONTROLLER;
        cmd.talker_entity_id = talker;
        cmd.talker_unique_id = source;
        cmd.listener_entity_id = id_;
        cmd.listener_unique_id = sink;
        cmd.sequence_id = 7;
        std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
        atdecc(atdecc::acmp_serialize_2016(cmd, buf), now);
    }

    /// One media timer wake at @p now: the stream frames it sent.
    auto media(TimePoint const now) -> std::vector<Bytes>
    {
        entity_->process_audio(now, raw_of(now));
        std::vector<Bytes> sent;
        while (auto tx = entity_->kit().stream_port(0).test_port()->pop_tx()) {
            sent.emplace_back(tx->frame.begin(), tx->frame.end());
        }
        return sent;
    }

    /// @p frames off the wire, then the inputs drained at @p now.
    void receive(std::vector<Bytes> const& frames, TimePoint const now)
    {
        for (auto const& frame : frames) {
            (void)entity_->kit().stream_port(0).test_port()->inject_rx(frame);
        }
        (void)entity_->drain_stream_rx(realtime::GptpClock0::time_point{now.time_since_epoch()}, raw_of(now));
    }

    auto operator->() -> AvbEntityTones* { return entity_.get(); }

    std::vector<Bytes> atdecc_sent;

  private:
    Eui64 id_;
    itc::StopToken stop_{};
    std::atomic<int64_t> now_ns_{1};
    net::MessageReactor reactor_{stop_, FakeClock{&now_ns_}, 5};
    decltype(AvbEntityTones::create(AvbEntityAudioIOConfig{}))::value_type entity_;
};

/// The ATDECC each of @p sides sent from @p heard on, given to the others, until none has more to say.
void carry_atdecc(std::span<Side* const> const sides, std::vector<size_t>& heard, TimePoint const now)
{
    for (int round = 0; round < 6; ++round) {
        for (size_t from = 0; from < sides.size(); ++from) {
            for (; heard[from] < sides[from]->atdecc_sent.size(); ++heard[from]) {
                for (size_t to = 0; to < sides.size(); ++to) {
                    if (to != from) {
                        sides[to]->atdecc(sides[from]->atdecc_sent[heard[from]], now);
                    }
                }
            }
        }
    }
}

/// A frame decoded by the third entity, kept at its place on the grid from @p origin_ns.
void keep(Frames& into, uint8_t const ch, std::span<float const> const samples, int64_t const pts_ns, int64_t const origin_ns)
{
    auto const first = std::llround(static_cast<double>(pts_ns - origin_ns) / PERIOD_NS);
    for (size_t i = 0; ch < CH && i < samples.size(); ++i) {
        into[first + static_cast<int64_t>(i)][ch] = samples[i];
    }
}

constexpr TimePoint START{std::chrono::seconds{1}};
constexpr Eui64 TALKER_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x61};
constexpr Eui64 MIXER_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x51};
constexpr Eui64 PROBE_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x71};

}  // namespace

TEST(input_mix_functional, a_connected_talkers_samples_are_added_d_after_they_were_presented)
{
    Side talker{TALKER_ID, Eui48{0x02, 0, 0, 0, 0, 0x61}};
    Side mixer{MIXER_ID, Eui48{0x02, 0, 0, 0, 0, 0x51}};
    Side probe{PROBE_ID, Eui48{0x02, 0, 0, 0, 0, 0x71}};
    std::array<Side*, 3> const all{&talker, &mixer, &probe};
    std::vector<size_t> heard(all.size(), 0);
    for (auto* side : all) {
        side->start(START);
    }
    // The talker's AAF output to the mixer's first AAF input, and the probe's two AAF inputs to the
    // mixer's output and the talker's: input 0 and output 0 are the model's first AAF ones.
    TimePoint now = START + std::chrono::seconds{1};
    mixer.connect(0, TALKER_ID, 0, now);
    probe.connect(0, MIXER_ID, 0, now);
    probe.connect(1, TALKER_ID, 0, now);
    for (int i = 0; i < 16; ++i) {
        now += std::chrono::milliseconds{125};
        carry_atdecc(all, heard, now);
        for (auto* side : all) {
            side->cycle(now);
        }
    }
    Frames mixed;
    Frames talked;
    int64_t const origin = ns_of(now);
    auto* const probe_listener = probe->kit().listener();
    probe_listener->set_consume_timed(
        0, [&mixed, origin](uint8_t ch, std::span<float const> s, avtp::Nanoseconds pts, avtp::Nanoseconds) {
            keep(mixed, ch, s, pts.count(), origin);
        });
    probe_listener->set_consume_timed(
        1, [&talked, origin](uint8_t ch, std::span<float const> s, avtp::Nanoseconds pts, avtp::Nanoseconds) {
            keep(talked, ch, s, pts.count(), origin);
        });
    // 1,200 wakes: the input locks after 800 of the talker's packets, then 400 more are checked.
    for (int k = 0; k < 1'200; ++k) {
        now += std::chrono::microseconds{125};
        auto const from_talker = talker.media(now);
        mixer.receive(from_talker, now);
        auto const from_mixer = mixer.media(now);
        probe.receive(from_talker, now);
        probe.receive(from_mixer, now);
    }
    auto const counts = mixer->input_mix().counts(0);
    EXPECT_TRUE(counts.locked);
    EXPECT_EQ(counts.lock_losses, uint64_t{0});
    EXPECT_EQ(counts.frames_late, uint64_t{0});
    EXPECT_EQ(counts.blocks_dropped, uint64_t{0});
    EXPECT_EQ(mixer->input_mix().clips(), uint64_t{0});
    // The mixer's tones are the talker's (one model, one configuration, one clock): each sample it
    // sent once locked is the talker's sample at its place plus half the talker's sample D before it
    // (the mix's input gain).
    size_t checked = 0;
    size_t wrong = 0;
    int64_t const locked_from = mixed.rbegin()->first - (300 * 12);
    for (auto const& [at, frame] : mixed) {
        auto const own = talked.find(at);
        auto const delayed = talked.find(at - D);
        if (at < locked_from || own == talked.end() || delayed == talked.end()) {
            continue;
        }
        for (size_t ch = 0; ch < CH; ++ch) {
            float const want = own->second[ch] + (delayed->second[ch] * InputMix::INPUT_GAIN);
            wrong += std::fabs(frame[ch] - want) <= 4e-7F ? 0U : 1U;
            ++checked;
        }
    }
    EXPECT_TRUE(checked >= 250 * 12 * CH);
    EXPECT_EQ(wrong, size_t{0});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_input_mix_functional_test)
