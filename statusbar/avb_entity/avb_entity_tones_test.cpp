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
// and goes back to it: a device that gives a resource over a fixed region holds the entity there.
// The budget holds the tones model's entity, less its stream ports, to what it took when it was
// first made: 202,743 octets on a 64-bit host with two AVB interfaces, 198,743 with one. The stream
// ports are left out because their size is the platform's (a Darwin port keeps a 90 KB read
// buffer). The budget is for the build's default of 34 streams; a build with room for more skips.
TEST(tones_entity, the_tones_model_takes_its_room_from_the_resource_within_its_budget)
{
    if constexpr (srp::MAX_ENTITY_STREAMS > 34) {
        SKIP("the budget is for 34 streams or fewer");
    }
    constexpr size_t BUDGET_WITHOUT_PORTS = 210'000;
    Counting resource;
    {
        auto entity = AvbEntityTones::create(config(), &resource);
        EXPECT_TRUE(entity.has_value());
        size_t const ports = sizeof(StreamPort) * nanoavb::MAX_AVB_INTERFACES;
        EXPECT_TRUE(resource.held() > ports);
        EXPECT_TRUE(resource.held() - ports <= BUDGET_WITHOUT_PORTS);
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
