// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones entity (avb_entity_tones.hpp) as it is made: what it takes from the memory resource it is
// given, and what it refuses. What it answers and sends is held to the audio entity's by
// avb_entity_tones_equivalence_functional_test.cpp.

#include "statusbar/avb_entity/avb_entity_tones.hpp"

#include "statusbar/nanoavb/nanoavb_capacity.hpp"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory_resource>
#include <span>
#include <system_error>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto tones_blob() -> std::vector<uint8_t> const&
{
    static std::vector<uint8_t> const blob = [] {
        std::ifstream in(
            std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_audio_tones_aaf.bin", std::ios::binary);
        return std::vector<uint8_t>{std::istreambuf_iterator<char>(in), {}};
    }();
    return blob;
}

/// The tones model's configuration, the model given as a view of bytes the entity does not own, as a
/// device gives the one it keeps in flash.
auto config() -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig c{};
    c.entity_id = ieee::Eui64{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x71};
    c.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x71};
    c.descriptor_storage_view = std::span<uint8_t const>{tones_blob()};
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
    auto c = config();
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
    auto entity = AvbEntityTones::create(config(), &resource);
    EXPECT_TRUE(entity.has_value());
    size_t const made = resource.held();
    if (entity.has_value()) {
        (*entity)->process_audio(
            sm::TimePoint{std::chrono::seconds{1}}, realtime::MonotonicRawClock::time_point{std::chrono::seconds{1}});
    }
    EXPECT_EQ(resource.held(), made);
    EXPECT_EQ(resource.most(), made);
}

// The first packet anchors the media clock and goes at once, a packet ahead of its samples' time, so
// the second is due two packets later; each after it is due one packet's samples later on the media
// clock: 125 us at r = 1, the media clock being gPTP time until a CRF input is selected.
TEST(tones_entity, the_next_packet_is_due_one_packets_samples_later_on_the_media_clock)
{
    auto entity = AvbEntityTones::create(config());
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

// A CRF cadence no stream can have is refused before the model is read, as the audio entity refuses it.
TEST(tones_entity, a_crf_cadence_no_stream_can_have_is_refused)
{
    auto c = config();
    c.crf_timestamps_per_packet = 0;
    auto const entity = AvbEntityTones::create(std::move(c));
    EXPECT_FALSE(entity.has_value());
    EXPECT_TRUE(!entity.has_value() && entity.error() == std::make_error_code(std::errc::invalid_argument));
}

// The tones model's 24 tone controls are taken: a frequency, a gain and a mute for each of eight tones.
TEST(tones_entity, the_tones_model_gives_each_of_eight_tones_its_three_controls)
{
    auto const entity = AvbEntityTones::create(config());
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

TEST_MAIN(statusbar_avb_entity, avb_entity_tones_test)
