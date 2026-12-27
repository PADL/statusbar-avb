// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The range an option's value is held to, the options of the shared runner that are held to one,
// and how much of a model's file is loaded.

#include "statusbar/avb_entity/avb_entity_option_range.hpp"

#include "statusbar/args/args.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_blob_file.hpp"
#include "statusbar/avb_entity/avb_entity_max_transit_times_file.hpp"
#include "statusbar/avb_entity/avb_entity_runner.hpp"
#include "statusbar/avb_entity/avb_entity_tones_local_audio.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"
#include "statusbar/toml/toml_value.hpp"

#include <cstdint>
#include <fstream>
#include <limits>
#include <string_view>
#include <vector>

using namespace statusbar;
using avb_entity::OptionRangeNote;

TEST(option_range, a_value_within_its_range_is_kept_and_nothing_is_noted)
{
    OptionRangeNote note{};
    EXPECT_EQ(avb_entity::option_in_range(note, "a", int64_t{0}, 0, 10), int64_t{0});
    EXPECT_EQ(avb_entity::option_in_range(note, "a", int64_t{10}, 0, 10), int64_t{10});
    EXPECT_EQ(avb_entity::option_in_range(note, "a", uint64_t{7}, 1, 7), uint64_t{7});
    EXPECT_TRUE(note.first.empty());
    EXPECT_FALSE(avb_entity::report_option_out_of_range(note));
}

TEST(option_range, a_value_outside_its_range_is_noted_and_not_kept)
{
    OptionRangeNote below{};
    EXPECT_EQ(avb_entity::option_in_range(below, "shift", int64_t{-5}, 0, 10), int64_t{0});
    EXPECT_TRUE(below.first == std::string_view{"shift"});

    OptionRangeNote above{};
    EXPECT_EQ(avb_entity::option_in_range(above, "offset", uint64_t{1} << 62U, 0, 0x7FFFFFFF), uint64_t{0});
    EXPECT_TRUE(above.first == std::string_view{"offset"});
}

TEST(option_range, the_first_option_outside_its_range_is_the_one_noted)
{
    OptionRangeNote note{};
    (void)avb_entity::option_in_range(note, "first", int64_t{11}, 0, 10);  // the note is what is asked
    (void)avb_entity::option_in_range(note, "second", int64_t{12}, 0, 10);
    (void)avb_entity::option_as<uint16_t>(note, "third", uint64_t{70'000});
    EXPECT_TRUE(note.first == std::string_view{"first"});
}

TEST(option_range, a_value_is_narrowed_only_when_the_narrower_type_holds_it)
{
    OptionRangeNote note{};
    EXPECT_EQ(avb_entity::option_as<uint16_t>(note, "port", uint64_t{17'220}), uint16_t{17'220});
    EXPECT_EQ(avb_entity::option_as<uint16_t>(note, "port", uint64_t{65'535}), uint16_t{65'535});
    EXPECT_EQ(avb_entity::option_as<int>(note, "cpu", int64_t{-1}), -1);
    EXPECT_EQ(avb_entity::option_as<int>(note, "cpu", int64_t{3}), 3);
    EXPECT_EQ(avb_entity::option_as<int64_t>(note, "wcl", uint64_t{20'000'000}), int64_t{20'000'000});
    EXPECT_TRUE(note.first.empty());

    // 82756 is not port 17220, and core 4294967298 is not core 2.
    OptionRangeNote port{};
    EXPECT_EQ(avb_entity::option_as<uint16_t>(port, "port", uint64_t{82'756}), uint16_t{0});
    EXPECT_TRUE(port.first == std::string_view{"port"});
    OptionRangeNote cpu{};
    EXPECT_EQ(avb_entity::option_as<int>(cpu, "cpu", int64_t{4'294'967'298}), 0);
    EXPECT_TRUE(cpu.first == std::string_view{"cpu"});
    OptionRangeNote wcl{};
    EXPECT_EQ(avb_entity::option_as<int64_t>(wcl, "wcl", uint64_t{1} << 63U), int64_t{0});
    EXPECT_TRUE(wcl.first == std::string_view{"wcl"});
}

TEST(option_range, a_value_is_scaled_only_when_the_product_fits)
{
    OptionRangeNote note{};
    EXPECT_EQ(avb_entity::option_scaled(note, "us", int64_t{1'000'000}, 1'000), int64_t{1'000'000'000});
    EXPECT_EQ(avb_entity::option_scaled(note, "us", int64_t{9'223'372'036'854'775}, 1'000), int64_t{9'223'372'036'854'775'000});
    EXPECT_EQ(avb_entity::option_scaled(note, "mb", uint64_t{256}, 1024 * 1024), uint64_t{268'435'456});
    EXPECT_EQ(avb_entity::option_scaled(note, "mb", (uint64_t{1} << 44U) - 1, 1024 * 1024), 0xFFFF'FFFF'FFF0'0000ULL);
    EXPECT_TRUE(note.first.empty());

    OptionRangeNote us{};
    EXPECT_EQ(avb_entity::option_scaled(us, "us", int64_t{9'223'372'036'854'776}, 1'000), int64_t{0});
    EXPECT_TRUE(us.first == std::string_view{"us"});
    // 2^44 mebibytes used to be 0 bytes, and one more 1 mebibyte.
    OptionRangeNote mb{};
    EXPECT_EQ(avb_entity::option_scaled(mb, "mb", uint64_t{1} << 44U, 1024 * 1024), uint64_t{0});
    EXPECT_EQ(avb_entity::option_scaled(mb, "mb", (uint64_t{1} << 44U) + 1, 1024 * 1024), uint64_t{0});
    EXPECT_TRUE(mb.first == std::string_view{"mb"});
    EXPECT_TRUE(avb_entity::report_option_out_of_range(mb));
}

namespace {

/// The entity configuration the shared runner's options give for one option set to @p value.
auto config_given(std::string_view const table, std::string_view const key, int64_t const value)
    -> avb_entity::AvbEntityAudioIOConfig
{
    avb_entity::AvbEntityAudioIOConfig entity{};
    avb_entity::EntityToolOptions tool{};
    args::ArgumentSpecs specs;
    avb_entity::add_common_entity_arg_specs(specs, entity, tool);
    avb_entity::add_stream_rx_arg_specs(specs, entity);
    toml::Table root;
    if (table.empty()) {
        root.set(std::string{key}, toml::Value{value});
    } else {
        root.get_or_create_table(table)->set(std::string{key}, toml::Value{value});
    }
    EXPECT_TRUE(specs.apply(root).has_value());
    return entity;
}

}  // namespace

TEST(option_range, the_runner_notes_a_presentation_offset_beyond_the_most_a_stream_takes)
{
    auto const most = config_given("", "presentation_offset_ns", int64_t{avb_entity::MAX_PRESENTATION_OFFSET_NS});
    EXPECT_TRUE(most.option_range.first.empty());
    EXPECT_EQ(most.presentation_offset_ns, uint64_t{avb_entity::MAX_PRESENTATION_OFFSET_NS});

    auto const beyond = config_given("", "presentation_offset_ns", int64_t{avb_entity::MAX_PRESENTATION_OFFSET_NS} + 1);
    EXPECT_TRUE(beyond.option_range.first == std::string_view{"presentation_offset_ns"});
    auto const huge = config_given("", "presentation_offset_ns", int64_t{1} << 62U);
    EXPECT_TRUE(huge.option_range.first == std::string_view{"presentation_offset_ns"});
    EXPECT_EQ(huge.presentation_offset_ns, uint64_t{0});
}

TEST(option_range, the_runner_notes_a_core_number_an_int_does_not_hold)
{
    auto const core = config_given("stream_rx", "cpu", 3);
    EXPECT_TRUE(core.option_range.first.empty());
    EXPECT_EQ(core.stream_rx_cpu_affinity, 3);

    auto const wrapped = config_given("stream_rx", "cpu", int64_t{4'294'967'298});
    EXPECT_TRUE(wrapped.option_range.first == std::string_view{"stream_rx.cpu"});
}

// The most fill, at the fastest rate an entity runs, is a count of frames an int32_t holds.
TEST(option_range, the_most_local_audio_fill_is_a_count_of_frames_an_int32_holds)
{
    uint64_t const frames = (uint64_t{avb_entity::MAX_LOCAL_AUDIO_FILL_MS} * 192'000) / 1000;
    EXPECT_TRUE(frames <= static_cast<uint64_t>(std::numeric_limits<int32_t>::max()));
    OptionRangeNote note{};
    EXPECT_EQ(avb_entity::option_in_range(note, "pipewire.fill_ms", uint32_t{22}, 0, avb_entity::MAX_LOCAL_AUDIO_FILL_MS), 22U);
    EXPECT_TRUE(note.first.empty());
    EXPECT_EQ(
        avb_entity::option_in_range(note, "pipewire.fill_ms", uint32_t{44'739'243}, 0, avb_entity::MAX_LOCAL_AUDIO_FILL_MS), 0U);
    EXPECT_TRUE(note.first == std::string_view{"pipewire.fill_ms"});
}

TEST(blob_file, the_size_of_a_file_is_read_when_it_is_known_and_a_models)
{
    EXPECT_TRUE(avb_entity::blob_file_size(0) == size_t{0});
    EXPECT_TRUE(avb_entity::blob_file_size(40'000) == size_t{40'000});
    EXPECT_TRUE(
        avb_entity::blob_file_size(avb_entity::MAX_BLOB_FILE_BYTES) == static_cast<size_t>(avb_entity::MAX_BLOB_FILE_BYTES));
    EXPECT_FALSE(avb_entity::blob_file_size(-1).has_value());
    EXPECT_FALSE(avb_entity::blob_file_size(avb_entity::MAX_BLOB_FILE_BYTES + 1).has_value());
    EXPECT_FALSE(avb_entity::blob_file_size(std::numeric_limits<std::streamoff>::max()).has_value());
}

TEST(blob_file, a_file_is_loaded_whole_and_a_missing_one_is_empty)
{
    test::TempDir const scratch{"blob-file-test"};
    auto const path = scratch.path() / "model.bin";
    {
        std::ofstream out{path, std::ios::binary};
        out << "model";
    }
    auto const loaded = avb_entity::load_blob_file(path);
    EXPECT_TRUE(loaded == std::vector<uint8_t>({'m', 'o', 'd', 'e', 'l'}));
    EXPECT_TRUE(avb_entity::load_blob_file(scratch.path() / "none.bin").empty());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_option_range_test)
