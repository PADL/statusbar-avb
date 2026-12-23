// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones entity (avb_entity_tones.hpp) as it is made: what it takes from the memory resource it is
// given, and what it refuses. What it answers and sends is held to the audio entity's by
// avb_entity_tones_equivalence_functional_test.cpp.

#include "statusbar/avb_entity/avb_entity_tones.hpp"

#include "statusbar/avb_entity/avb_entity_audio_io.hpp"
#include "statusbar/avb_entity/avb_entity_audio_plan.hpp"
#include "statusbar/avb_entity/avb_entity_tone_controls.hpp"
#include "statusbar/nanoavb/nanoavb_capacity.hpp"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory_resource>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto read_blob(char const* const name) -> std::vector<uint8_t>
{
    std::ifstream in(std::filesystem::path{__FILE__}.parent_path() / "testdata" / name, std::ios::binary);
    return std::vector<uint8_t>{std::istreambuf_iterator<char>(in), {}};
}

auto tones_blob() -> std::vector<uint8_t> const&
{
    static std::vector<uint8_t> const blob = read_blob("entity_audio_tones_aaf.bin");
    return blob;
}

/// The same model at 48 kHz only (examples/audio-tones-aaf-48k.json).
auto tones_48k_blob() -> std::vector<uint8_t> const&
{
    static std::vector<uint8_t> const blob = read_blob("entity_audio_tones_aaf_48k.bin");
    return blob;
}

/// The 48 kHz model with one AAF input, its mappings static (examples/audio-tones-aaf-48k-mac.json).
auto tones_48k_mac_blob() -> std::vector<uint8_t> const&
{
    static std::vector<uint8_t> const blob = read_blob("entity_audio_tones_aaf_48k_mac.bin");
    return blob;
}

/// The tones model's configuration, the model given as a view of bytes the entity does not own, as a
/// device gives the one it keeps in flash: @p blob, the 96 kHz model unless another is named.
auto tones_config(std::vector<uint8_t> const& blob = tones_blob()) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig c{};
    c.entity_id = ieee::Eui64{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x71};
    c.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x71};
    c.descriptor_storage_view = std::span<uint8_t const>{blob};
    c.milan = true;
    c.sensors_hwmon.clear();
    c.sensors_cpu_times.clear();
    return c;
}

/// A resource that counts what it holds, and the most it held, over the new and delete resource.
class Counting final : public std::pmr::memory_resource
{
  public:
    [[nodiscard]] auto held() const noexcept -> size_t { return held_; }
    [[nodiscard]] auto most() const noexcept -> size_t { return most_; }

  private:
    auto do_allocate(size_t const bytes, size_t const alignment) -> void* override
    {
        held_ += bytes;
        most_ = std::max(most_, held_);
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* const p, size_t const bytes, size_t const alignment) override
    {
        held_ -= bytes;
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }
    [[nodiscard]] auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override
    {
        return this == &other;
    }

    size_t held_{0};
    size_t most_{0};
};

}  // namespace

// The whole entity, the object and every table its model sizes, comes from the resource it is given
// and goes back to it, and its memory map names every byte of it. Without the Milan profile nothing
// of it is on the global heap, so the map's total is what the resource holds, exactly. (The tool's
// own tests, statusbar/avb/memory_map_*_counted, count the global heap as well, Milan profile and
// all, and statusbar/avb/memory_budget_* hold each part to its budget.)
TEST(tones_entity, the_memory_map_names_every_byte_the_entity_takes_from_its_resource)
{
    auto c = tones_config();
    c.milan = false;
    Counting resource;
    {
        auto entity = AvbEntityTones::create(std::move(c), &resource);
        EXPECT_TRUE(entity.has_value());
        if (entity.has_value()) {
            nanoavb::MemoryMap map;
            (*entity)->map_memory(map);
            EXPECT_EQ(map.total(), resource.held());
        }
    }
    EXPECT_EQ(resource.held(), size_t{0});  // all of it given back
}

// The room the model's tables take is held for the entity's life: starting nothing, the entity takes
// no more after it is made.
TEST(tones_entity, a_made_entity_takes_no_more_room)
{
    Counting resource;
    auto entity = AvbEntityTones::create(tones_config(), &resource);
    EXPECT_TRUE(entity.has_value());
    size_t const made = resource.held();
    if (entity.has_value()) {
        (*entity)->process_audio(
            sm::TimePoint{std::chrono::seconds{1}}, realtime::MonotonicRawClock::time_point{std::chrono::seconds{1}});
    }
    EXPECT_EQ(resource.held(), made);
    EXPECT_EQ(resource.most(), made);
}

// The entity tells its kit each wake's gPTP time: none before the first wake, then that wake's.
TEST(tones_entity, a_wake_tells_the_kit_its_gptp_time)
{
    auto entity = AvbEntityTones::create(tones_config());
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    EXPECT_FALSE((*entity)->kit().last_gptp_wake().has_value());
    (*entity)->process_audio(
        sm::TimePoint{std::chrono::seconds{1}}, realtime::MonotonicRawClock::time_point{std::chrono::seconds{1}});
    auto const told = (*entity)->kit().last_gptp_wake();
    auto const wake = MediaGptpClock::from_ns(1'000'000'000);
    EXPECT_TRUE(told.has_value() && (*told >= wake) && (*told < wake + std::chrono::milliseconds{1}));
}

/// The due times of @p blob's entity over 100 packets: see the test below.
void expect_packets_due_125_us_apart(std::vector<uint8_t> const& blob)
{
    auto entity = AvbEntityTones::create(tones_config(blob));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    auto& tones = **entity;
    EXPECT_FALSE(tones.next_packet_due().has_value());
    auto time = sm::TimePoint{std::chrono::seconds{1}};
    for (int k = 0; k < 100; ++k) {
        tones.process_audio(time, realtime::MonotonicRawClock::time_point{time.time_since_epoch()});
        auto const due = tones.next_packet_due();
        EXPECT_TRUE(due.has_value());
        auto const step = (due.value_or(time) - time).count();
        int64_t const packets = k == 0 ? 2 : 1;
        EXPECT_TRUE(step >= (packets * 125'000) - 1 && step <= (packets * 125'000) + 1);
        time = due.value_or(time);
    }
}

// The first packet anchors the media clock and goes at once, a packet ahead of its samples' time, so
// the second is due two packets later; each after it is due one packet's samples later on the media
// clock: 125 us at r = 1, the media clock being gPTP time until a CRF input is selected. A packet is
// 125 us at either rate: 12 samples at 96 kHz, 6 at 48 kHz.
TEST(tones_entity, the_next_packet_is_due_one_packets_samples_later_on_the_media_clock)
{
    expect_packets_due_125_us_apart(tones_blob());
    expect_packets_due_125_us_apart(tones_48k_blob());
}

// The entity runs at its model's rate: the 96 kHz model's 12 samples a packet, the 48 kHz model's 6.
TEST(tones_entity, the_sample_rate_and_a_packets_samples_come_from_the_model)
{
    auto const at_96k = AvbEntityTones::create(tones_config());
    auto const at_48k = AvbEntityTones::create(tones_config(tones_48k_blob()));
    EXPECT_TRUE(at_96k.has_value() && at_48k.has_value());
    if (!at_96k.has_value() || !at_48k.has_value()) {
        return;
    }
    EXPECT_EQ((*at_96k)->sample_rate_hz(), uint32_t{96'000});
    EXPECT_EQ((*at_96k)->samples_per_packet(), size_t{12});
    EXPECT_EQ((*at_48k)->sample_rate_hz(), uint32_t{48'000});
    EXPECT_EQ((*at_48k)->samples_per_packet(), size_t{6});
}

// Each of the model's streams gets the model's rate: the plan of the 48 kHz model has every AAF
// stream, each way, at 48 kHz, and its CRF streams at the 48 kHz base they have at either rate.
TEST(tones_entity, the_plan_gives_every_stream_the_models_rate)
{
    auto const storage = checked_audio_storage(tones_config(tones_48k_blob()));
    EXPECT_TRUE(storage.has_value());
    if (!storage.has_value()) {
        return;
    }
    auto const plan = plan_audio_io(tones_config(tones_48k_blob()), *storage);
    EXPECT_TRUE(plan.has_value());
    if (!plan.has_value()) {
        return;
    }
    EXPECT_EQ(plan->sample_rate_hz, uint32_t{48'000});
    for (auto const* const specs : {&plan->talker_specs, &plan->listener_specs}) {
        for (auto const& stream : *specs) {
            EXPECT_TRUE(stream.format.kind != StreamKind::aaf || stream.format.sample_rate_hz == 48'000);
            EXPECT_TRUE(stream.format.kind != StreamKind::crf || stream.format.crf_base_frequency_hz == AUDIO_CRF_BASE_FREQUENCY);
        }
    }
}

// The model with one AAF input: that input and then the CRF input, and the same two streams out.
TEST(tones_entity, the_one_input_model_has_one_aaf_stream_each_way)
{
    auto const storage = checked_audio_storage(tones_config(tones_48k_mac_blob()));
    EXPECT_TRUE(storage.has_value());
    if (!storage.has_value()) {
        return;
    }
    auto const plan = plan_audio_io(tones_config(tones_48k_mac_blob()), *storage);
    EXPECT_TRUE(plan.has_value());
    if (!plan.has_value()) {
        return;
    }
    EXPECT_EQ(plan->sample_rate_hz, uint32_t{48'000});
    for (auto const* const specs : {&plan->talker_specs, &plan->listener_specs}) {
        EXPECT_EQ(specs->size(), size_t{2});
        if (specs->size() == 2) {
            EXPECT_TRUE((*specs)[0].format.kind == StreamKind::aaf);
            EXPECT_TRUE((*specs)[1].format.kind == StreamKind::crf);
        }
    }
    EXPECT_TRUE(AvbEntityTones::create(tones_config(tones_48k_mac_blob())).has_value());
}

// The rates this kind runs: a whole number of samples in a Class A packet and in a CRF timestamp's
// period at the 48 kHz base.
TEST(tones_entity, a_class_a_audio_rate_is_a_multiple_of_8000_and_of_48000)
{
    EXPECT_TRUE(is_class_a_audio_rate(48'000));
    EXPECT_TRUE(is_class_a_audio_rate(96'000));
    EXPECT_TRUE(is_class_a_audio_rate(192'000));
    EXPECT_FALSE(is_class_a_audio_rate(0));
    EXPECT_FALSE(is_class_a_audio_rate(44'100));
    EXPECT_FALSE(is_class_a_audio_rate(32'000));
    EXPECT_FALSE(is_class_a_audio_rate(88'200));
}

// The audio entity runs at 96 kHz only, so it refuses the 48 kHz model rather than play it at the
// wrong rate.
TEST(tones_entity, the_audio_entity_refuses_the_48k_model)
{
    auto const entity = AvbEntityAudioIO::create(tones_config(tones_48k_blob()));
    EXPECT_FALSE(entity.has_value());
    EXPECT_TRUE(!entity.has_value() && entity.error() == std::make_error_code(std::errc::invalid_argument));
}

// A tone at 48 kHz is the frequency asked for: f Hz crosses zero upward 10 f times, give or take
// the one at the window's edge, in ten seconds of samples made at the rate the entity gives the bank.
TEST(tones_entity, a_tone_at_48k_is_the_frequency_asked_for)
{
    ToneBank bank{};
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        bank.set(tone, 1.0 / 48'000.0, 1000.0F + static_cast<float>(tone), 0.5F, 0.0);
    }
    std::array<size_t, ToneBank::TONES> rising{};
    std::array<float, ToneBank::TONES> last{};
    std::array<float, ToneBank::TONES> now{};
    for (int n = 0; n < 480'000; ++n) {
        store_tone_frame(bank(), now);
        for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
            rising[tone] += last[tone] < 0.0F && now[tone] >= 0.0F ? 1U : 0U;
        }
        last = now;
    }
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        auto const expected = static_cast<int64_t>(10 * (1000 + tone));
        EXPECT_TRUE(std::abs(static_cast<int64_t>(rising[tone]) - expected) <= 1);
    }
}

// A CRF cadence no stream can have is refused before the model is read, as the audio entity refuses it.
TEST(tones_entity, a_crf_cadence_no_stream_can_have_is_refused)
{
    auto c = tones_config();
    c.crf_timestamps_per_packet = 0;
    auto const entity = AvbEntityTones::create(std::move(c));
    EXPECT_FALSE(entity.has_value());
    EXPECT_TRUE(!entity.has_value() && entity.error() == std::make_error_code(std::errc::invalid_argument));
}

// The tones model's 24 tone controls are taken: a frequency, a gain and a mute for each of eight tones.
TEST(tones_entity, the_tones_model_gives_each_of_eight_tones_its_three_controls)
{
    auto const entity = AvbEntityTones::create(tones_config());
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    auto const counts = (*entity)->tone_control_counts();
    EXPECT_EQ(counts.frequency, size_t{8});
    EXPECT_EQ(counts.gain, size_t{8});
    EXPECT_EQ(counts.mute, size_t{8});
    EXPECT_EQ(counts.unusable, size_t{0});
    EXPECT_EQ((*entity)->channels(), size_t{8});
}

namespace {

/// What an output audio function was told, over some packets.
struct Heard
{
    size_t packets{0};
    size_t frames{0};
    size_t odd_sizes{0};  ///< packets whose audio was not their frames of eight channels
    float peak{0.0F};

    void take(std::span<float const> const audio, size_t const frames_now)
    {
        packets += 1;
        frames += frames_now;
        odd_sizes += audio.size() == (frames_now * 8) ? 0U : 1U;
        for (float const s : audio) {
            peak = std::max(peak, std::abs(s));
        }
    }
};

/// A tones entity's media timer on synthetic time: each packet at the time the one before said was
/// due, the first at one second.
struct MediaTimer
{
    AvbEntityTones& tones;
    sm::TimePoint time{std::chrono::seconds{1}};

    void run(int const packets)
    {
        for (int k = 0; k < packets; ++k) {
            tones.process_audio(time, realtime::MonotonicRawClock::time_point{time.time_since_epoch()});
            time = tones.next_packet_due().value_or(time);
        }
    }
};

}  // namespace

// The output audio function is told every packet's audio, its frames of the model's eight channels,
// with the tones in it: 800 packets of the 48 kHz model are a tenth of a second, 4,800 frames.
TEST(tones_entity, the_output_audio_function_is_told_every_packets_audio)
{
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    Heard heard;
    EXPECT_TRUE((*entity)->set_on_output_audio([&heard](std::span<float const> a, size_t f) { heard.take(a, f); }).has_value());
    MediaTimer{**entity}.run(800);
    EXPECT_EQ(heard.packets, size_t{800});
    EXPECT_EQ(heard.frames, size_t{4800});
    EXPECT_EQ(heard.odd_sizes, size_t{0});
    EXPECT_TRUE((heard.peak > 0.01F) && (heard.peak <= 1.0F));
}

// An empty function ends the telling, and an entity never given one runs as before.
TEST(tones_entity, an_empty_output_audio_function_ends_the_telling)
{
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    MediaTimer timer{**entity};
    timer.run(8);
    Heard heard;
    EXPECT_TRUE((*entity)->set_on_output_audio([&heard](std::span<float const> a, size_t f) { heard.take(a, f); }).has_value());
    timer.run(8);
    EXPECT_EQ(heard.packets, size_t{8});
    EXPECT_TRUE((*entity)->set_on_output_audio({}).has_value());
    timer.run(8);
    EXPECT_EQ(heard.packets, size_t{8});
}

// Being told the audio takes no room: the entity holds what it held when made.
TEST(tones_entity, telling_the_output_audio_takes_no_room)
{
    Counting resource;
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()), &resource);
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    size_t const made = resource.held();
    Heard heard;
    EXPECT_TRUE((*entity)->set_on_output_audio([&heard](std::span<float const> a, size_t f) { heard.take(a, f); }).has_value());
    MediaTimer{**entity}.run(16);
    EXPECT_EQ(resource.most(), made);
}

namespace {

/// Every sample an output audio function was told, in order.
struct Recorded
{
    std::vector<float> samples;

    void take(std::span<float const> const audio, size_t) { samples.insert(samples.end(), audio.begin(), audio.end()); }
};

/// What the 48 kHz model's output audio function is told over @p packets packets, with @p input as
/// the local input when it is given one.
auto told_with(int const packets, AvbEntityTones::LocalInputFn input) -> Recorded
{
    Recorded recorded;
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return recorded;
    }
    EXPECT_TRUE(
        (*entity)->set_on_output_audio([&recorded](std::span<float const> a, size_t f) { recorded.take(a, f); }).has_value());
    EXPECT_TRUE((*entity)->set_local_input(std::move(input)).has_value());
    MediaTimer{**entity}.run(packets);
    return recorded;
}

}  // namespace

// The local input is told each packet's tones, its frames of the model's eight channels, and what it
// adds is in the audio the outputs carry: the same entity with an input that adds an eighth to every
// sample is told the tones and an eighth more, sample for sample.
TEST(tones_entity, the_local_input_is_added_to_every_packet_before_the_output_audio_is_told)
{
    size_t odd_sizes = 0;
    auto const plain = told_with(80, {});
    auto const added = told_with(80, [&odd_sizes](std::span<float> const audio, size_t const frames) {
        odd_sizes += audio.size() == (frames * 8) ? 0U : 1U;
        for (float& s : audio) {
            s += 0.125F;
        }
    });
    EXPECT_EQ(odd_sizes, size_t{0});
    EXPECT_EQ(plain.samples.size(), size_t{80 * 6 * 8});
    EXPECT_EQ(added.samples.size(), plain.samples.size());
    size_t differ = 0;
    for (size_t i = 0; (i < plain.samples.size()) && (i < added.samples.size()); ++i) {
        differ += std::abs((added.samples[i] - plain.samples[i]) - 0.125F) < 1e-6F ? 0U : 1U;
    }
    EXPECT_EQ(differ, size_t{0});
}

// What the local input adds past full scale is clamped to it, and every sample clamped is counted.
TEST(tones_entity, what_the_local_input_takes_past_full_scale_is_clamped_and_counted)
{
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    Heard heard;
    EXPECT_TRUE((*entity)->set_on_output_audio([&heard](std::span<float const> a, size_t f) { heard.take(a, f); }).has_value());
    EXPECT_TRUE((*entity)
                    ->set_local_input([](std::span<float> const audio, size_t) {
                        for (float& s : audio) {
                            s += 2.0F;
                        }
                    })
                    .has_value());
    MediaTimer{**entity}.run(80);
    EXPECT_EQ(heard.frames, size_t{480});
    EXPECT_TRUE(heard.peak <= 1.0F);
    EXPECT_EQ((*entity)->local_input_clips(), itc::Count{480 * 8});
}

// An empty function ends the local input, and an entity never given one counts no clamps.
TEST(tones_entity, an_empty_local_input_ends_it)
{
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    MediaTimer timer{**entity};
    timer.run(8);
    size_t told = 0;
    EXPECT_TRUE((*entity)->set_local_input([&told](std::span<float>, size_t) { told += 1; }).has_value());
    timer.run(8);
    EXPECT_EQ(told, size_t{8});
    EXPECT_TRUE((*entity)->set_local_input({}).has_value());
    timer.run(8);
    EXPECT_EQ(told, size_t{8});
    EXPECT_EQ((*entity)->local_input_clips(), itc::Count{0});
}

// Adding the local input takes no room: the entity holds what it held when made.
TEST(tones_entity, adding_the_local_input_takes_no_room)
{
    Counting resource;
    auto entity = AvbEntityTones::create(tones_config(tones_48k_blob()), &resource);
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    size_t const made = resource.held();
    EXPECT_TRUE((*entity)
                    ->set_local_input([](std::span<float> const audio, size_t) {
                        for (float& s : audio) {
                            s += 0.25F;
                        }
                    })
                    .has_value());
    MediaTimer{**entity}.run(16);
    EXPECT_EQ(resource.most(), made);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_tones_test)
