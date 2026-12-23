// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_state_dir.hpp"

#include "statusbar/avb_entity/avb_entity_choices_test_support.hpp"
#include "statusbar/avb_entity/avb_entity_user_names_file.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"

#include <array>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

constexpr ieee::Eui64 ENTITY{0x2C, 0xCF, 0x67, 0xFF, 0xFE, 0x0A, 0x0B, 0x0C};

/// An empty directory of this test's own under the temporary directory. What a test leaves of it
/// goes when the test binary ends.
auto fresh_dir(char const* const name) -> std::filesystem::path
{
    static std::deque<statusbar::test::TempDir> made;
    return made.emplace_back(name).path();
}

constexpr ieee::Eui64 MODEL_A{0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x0A};
constexpr ieee::Eui64 MODEL_B{0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x0B};
constexpr ieee::Eui64 MODEL_C{0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x0C};
constexpr char const* A_ASIDE = "model-70b3d5edc000000a";
constexpr char const* B_ASIDE = "model-70b3d5edc000000b";
constexpr char const* C_ASIDE = "model-70b3d5edc000000c";

void write(std::filesystem::path const& file, std::string const& text)
{
    std::ofstream{file, std::ios::binary} << text;
}

auto text_of(std::filesystem::path const& file) -> std::string
{
    std::ifstream in{file, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

/// Every kind of saved state in @p dir, each file holding its own name and @p mark.
void write_every_kind(std::filesystem::path const& dir, std::string const& mark)
{
    for (auto const kind : ENTITY_STATE_KINDS_OF_ONE_MODEL) {
        write(dir / kind, std::string{kind} + mark);
    }
    for (char const* const kind : {"entity-name", "maap-range", "maap-range.1", "talker-advertises"}) {
        write(dir / kind, std::string{kind} + mark);
    }
}

/// How many of the files of one model are in @p dir with @p mark in them.
auto model_files_in(std::filesystem::path const& dir, std::string const& mark) -> size_t
{
    size_t found = 0;
    for (auto const kind : ENTITY_STATE_KINDS_OF_ONE_MODEL) {
        found += text_of(dir / kind) == std::string{kind} + mark ? 1U : 0U;
    }
    return found;
}

constexpr uint16_t IN = atdecc::aem::DESCRIPTOR_STREAM_INPUT;
constexpr uint16_t OUT = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;
constexpr uint16_t CLOCK_DOMAIN_TYPE = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
constexpr uint16_t CLOCK_SOURCE_TYPE = atdecc::aem::DESCRIPTOR_CLOCK_SOURCE;
constexpr uint16_t CONTROL = atdecc::aem::DESCRIPTOR_CONTROL;

/// The descriptors of a small model: two stream inputs, a stream output, a clock domain and its
/// source, a control.
constexpr std::array<ModelDescriptor, 6> OF_A{{
    {.configuration = 0, .type = IN, .index = 0, .hash = 0xA0},
    {.configuration = 0, .type = IN, .index = 1, .hash = 0xA1},
    {.configuration = 0, .type = OUT, .index = 0, .hash = 0xA2},
    {.configuration = 0, .type = CLOCK_DOMAIN_TYPE, .index = 0, .hash = 0xA3},
    {.configuration = 0, .type = CLOCK_SOURCE_TYPE, .index = 0, .hash = 0xA4},
    {.configuration = 0, .type = CONTROL, .index = 0, .hash = 0xA5},
}};

/// That model as an edit left it: its control changed and a second control added.
constexpr std::array<ModelDescriptor, 7> OF_A_EDITED{{
    OF_A[0],
    OF_A[1],
    OF_A[2],
    OF_A[3],
    OF_A[4],
    {.configuration = 0, .type = CONTROL, .index = 0, .hash = 0xE5},
    {.configuration = 0, .type = CONTROL, .index = 1, .hash = 0xE6},
}};

/// The names a controller gave: a group, stream input 0 and control 0.
auto names_of_a() -> SavedUserNames
{
    SavedUserNames names{.group = atdecc::aem::AtdeccString{"Band"}};
    names.objects.push_back({.descriptor_type = IN, .descriptor_index = 0, .name = atdecc::aem::AtdeccString{"Keys"}});
    names.objects.push_back({.descriptor_type = CONTROL, .descriptor_index = 0, .name = atdecc::aem::AtdeccString{"Find me"}});
    return names;
}

/// A directory of model A's: every kind saved, its names real ones, its descriptors recorded.
auto dir_of_a(char const* const name) -> std::filesystem::path
{
    auto const dir = fresh_dir(name);
    write_every_kind(dir, " of A");
    write(dir / "user-names", serialize_user_names(names_of_a()));
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A, .descriptors = OF_A}).has_value());
    return dir;
}

}  // namespace

// The directory says which descriptors its files name: the record of the model they were saved for.
TEST(avb_entity_state_dir, the_directory_records_the_descriptors_of_its_model)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = dir_of_a("statusbar-state-model-record");
    EXPECT_EQ(text_of(dir / "descriptors"), serialize_model_descriptors(OF_A));

    // The same model again writes nothing; a record that is not its own is put right.
    auto const written = std::filesystem::last_write_time(dir / "descriptors");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A, .descriptors = OF_A}).has_value());
    EXPECT_TRUE(std::filesystem::last_write_time(dir / "descriptors") == written);
    write(dir / "descriptors", "not a record");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A, .descriptors = OF_A}).has_value());
    EXPECT_EQ(text_of(dir / "descriptors"), serialize_model_descriptors(OF_A));

    // A model whose descriptors are not known leaves the record alone, and writes none.
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());
    EXPECT_EQ(text_of(dir / "descriptors"), serialize_model_descriptors(OF_A));
    auto const bare = fresh_dir("statusbar-state-model-no-record");
    EXPECT_TRUE(settle_entity_state_for_model(bare.string(), {.model_id = MODEL_A}).has_value());
    EXPECT_FALSE(std::filesystem::exists(bare / "descriptors"));
    std::filesystem::remove_all(dir);
    std::filesystem::remove_all(bare);
}

// Files saved under an earlier ID of the model, from before there was a record, get one.
TEST(avb_entity_state_dir, files_kept_under_an_earlier_id_get_their_record)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-earlier-record");
    write_every_kind(dir, " of A");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());
    std::array const earlier{MODEL_A};
    auto const settled =
        settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .earlier_model_ids = earlier, .descriptors = OF_A});
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000a", .under_earlier_id = true}));
    EXPECT_EQ(text_of(dir / "descriptors"), serialize_model_descriptors(OF_A));
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{9});
    std::filesystem::remove_all(dir);
}

// The model was edited: one control changed, one added. What names the streams and the clock still
// fits and is carried over; the control's value does not; a name goes with its own object.
TEST(avb_entity_state_dir, files_that_still_fit_an_edited_model_are_carried_over)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = dir_of_a("statusbar-state-model-carry");
    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .descriptors = OF_A_EDITED});
    EXPECT_TRUE(settled.has_value());
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = true, .carried_over = 8}));
    EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000b\n"});
    EXPECT_EQ(text_of(dir / "descriptors"), serialize_model_descriptors(OF_A_EDITED));

    for (char const* const kind :
         {"audio-mappings",
          "clock-sources",
          "listener-bindings",
          "max-transit-times",
          "milan-settings",
          "sampling-rates",
          "stream-formats"}) {
        EXPECT_EQ(text_of(dir / kind), std::string{kind} + " of A");
    }
    EXPECT_FALSE(std::filesystem::exists(dir / "control-values"));
    auto const names = parse_user_names(text_of(dir / "user-names"));
    EXPECT_TRUE(names.has_value() && names->group.has_value() && names->objects.size() == 1);
    EXPECT_EQ(names->objects[0].descriptor_type, IN);
    EXPECT_TRUE(names->objects[0].name.value == atdecc::aem::AtdeccString{"Keys"}.value);

    // What was set aside is whole: the copies took nothing from it.
    EXPECT_EQ(model_files_in(dir / A_ASIDE, " of A"), size_t{8});
    EXPECT_EQ(text_of(dir / A_ASIDE / "user-names"), serialize_user_names(names_of_a()));
    EXPECT_EQ(text_of(dir / A_ASIDE / "descriptors"), serialize_model_descriptors(OF_A));
    EXPECT_FALSE(std::filesystem::exists(dir / "control-values.tmp"));

    // The next start is this model's own: nothing more is carried.
    auto const again = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .descriptors = OF_A_EDITED});
    EXPECT_EQ(*again, (EntityStateModel{.previous = "70b3d5edc000000b"}));
    std::filesystem::remove_all(dir);
}

// A descriptor a kind names changed: that kind starts afresh, the others are carried.
TEST(avb_entity_state_dir, a_kind_whose_descriptors_changed_is_not_carried_over)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = dir_of_a("statusbar-state-model-carry-some");
    auto changed = OF_A;
    changed[1].hash = 0xEE;  // stream input 1
    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .descriptors = changed});
    EXPECT_EQ(settled->carried_over, size_t{6});
    for (char const* const kind : {"audio-mappings", "listener-bindings", "stream-formats"}) {
        EXPECT_FALSE(std::filesystem::exists(dir / kind));
    }
    for (char const* const kind : {"clock-sources", "control-values", "max-transit-times", "milan-settings", "sampling-rates"}) {
        EXPECT_EQ(text_of(dir / kind), std::string{kind} + " of A");
    }
    EXPECT_EQ(parse_user_names(text_of(dir / "user-names"))->objects.size(), size_t{2});  // neither name was input 1's
    std::filesystem::remove_all(dir);
}

// With no record of the model the files were saved for, or none of the model of now, nothing can
// be known to fit: all of it is set aside, as before there were records.
TEST(avb_entity_state_dir, nothing_is_carried_over_without_both_records)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const unrecorded = fresh_dir("statusbar-state-model-carry-no-record");
    write_every_kind(unrecorded, " of A");
    EXPECT_TRUE(settle_entity_state_for_model(unrecorded.string(), {.model_id = MODEL_A}).has_value());
    auto const settled = settle_entity_state_for_model(unrecorded.string(), {.model_id = MODEL_B, .descriptors = OF_A});
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = true}));
    EXPECT_EQ(model_files_in(unrecorded, " of A"), size_t{0});
    EXPECT_EQ(model_files_in(unrecorded / A_ASIDE, " of A"), size_t{9});

    auto const dir = dir_of_a("statusbar-state-model-carry-unknown-now");
    auto const unknown = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B});
    EXPECT_EQ(*unknown, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = true}));
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{0});
    EXPECT_FALSE(std::filesystem::exists(dir / "descriptors"));
    EXPECT_EQ(text_of(dir / A_ASIDE / "descriptors"), serialize_model_descriptors(OF_A));

    // A record that does not parse is no record.
    auto const corrupt = dir_of_a("statusbar-state-model-carry-corrupt");
    write(corrupt / "descriptors", "statusbar-model-descriptors v1\n0 5 0 nonsense\n");
    EXPECT_EQ(settle_entity_state_for_model(corrupt.string(), {.model_id = MODEL_B, .descriptors = OF_A})->carried_over, size_t{0});
    for (auto const& made : {unrecorded, dir, corrupt}) {
        std::filesystem::remove_all(made);
    }
}

// A model that ran here before has files of its own: those come back, and nothing of the other
// model's is laid over them.
TEST(avb_entity_state_dir, a_model_with_files_of_its_own_carries_nothing_over)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = dir_of_a("statusbar-state-model-carry-own-first");
    EXPECT_EQ(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .descriptors = OF_A})->carried_over, size_t{9});
    write_every_kind(dir, " of B");

    auto const back = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A, .descriptors = OF_A});
    EXPECT_EQ(*back, (EntityStateModel{.previous = "70b3d5edc000000b", .set_aside = true}));
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{8});
    EXPECT_EQ(text_of(dir / "user-names"), serialize_user_names(names_of_a()));
    EXPECT_EQ(model_files_in(dir / B_ASIDE, " of B"), size_t{9});
    EXPECT_FALSE(std::filesystem::exists(dir / A_ASIDE));
    std::filesystem::remove_all(dir);
}

TEST(avb_entity_state_dir, the_files_of_one_model_are_the_nine_kinds_that_name_descriptors)
{
    EXPECT_EQ(ENTITY_STATE_KINDS_OF_ONE_MODEL.size(), size_t{9});
    for (char const* const kind :
         {"audio-mappings",
          "clock-sources",
          "control-values",
          "listener-bindings",
          "max-transit-times",
          "milan-settings",
          "sampling-rates",
          "stream-formats",
          "user-names"}) {
        EXPECT_TRUE(std::ranges::contains(ENTITY_STATE_KINDS_OF_ONE_MODEL, std::string_view{kind}));
    }
}

TEST(avb_entity_state_dir, a_directory_no_model_had_claimed_keeps_its_files_and_is_this_models_from_now_on)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-adopt");
    write_every_kind(dir, " old");
    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A});
    EXPECT_TRUE(settled.has_value());
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "", .set_aside = false}));
    EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000a\n"});
    EXPECT_EQ(model_files_in(dir, " old"), size_t{9});
    EXPECT_FALSE(std::filesystem::exists(dir / A_ASIDE));

    // The same model again: nothing moves, and it says whose the files were.
    auto const again = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A});
    EXPECT_TRUE(again.has_value());
    EXPECT_EQ(*again, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = false}));
    EXPECT_EQ(model_files_in(dir, " old"), size_t{9});
    std::filesystem::remove_all(dir);
}

TEST(avb_entity_state_dir, another_models_files_are_set_aside_and_what_is_the_entitys_own_stays)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-aside");
    write_every_kind(dir, " of A");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());

    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B});
    EXPECT_TRUE(settled.has_value());
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = true}));
    EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000b\n"});
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{0});
    EXPECT_EQ(model_files_in(dir / A_ASIDE, " of A"), size_t{9});
    for (auto const kind : ENTITY_STATE_KINDS_OF_ONE_MODEL) {
        EXPECT_FALSE(std::filesystem::exists(dir / kind));
    }
    // Its name, its MAAP blocks and what its outputs declared are the entity's under any model.
    for (char const* const kind : {"entity-name", "maap-range", "maap-range.1", "talker-advertises"}) {
        EXPECT_EQ(text_of(dir / kind), std::string{kind} + " of A");
        EXPECT_FALSE(std::filesystem::exists(dir / A_ASIDE / kind));
    }
    std::filesystem::remove_all(dir);
}

TEST(avb_entity_state_dir, a_model_that_comes_back_finds_its_own_files_again)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-back");
    write(dir / "user-names", "names of A");
    write(dir / "clock-sources", "sources of A");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B}).has_value());
    write(dir / "user-names", "names of B");

    auto const back = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A});
    EXPECT_TRUE(back.has_value());
    EXPECT_EQ(*back, (EntityStateModel{.previous = "70b3d5edc000000b", .set_aside = true}));
    EXPECT_EQ(text_of(dir / "user-names"), std::string{"names of A"});
    EXPECT_EQ(text_of(dir / "clock-sources"), std::string{"sources of A"});
    EXPECT_EQ(text_of(dir / B_ASIDE / "user-names"), std::string{"names of B"});
    EXPECT_FALSE(std::filesystem::exists(dir / B_ASIDE / "clock-sources"));  // B saved none
    EXPECT_FALSE(std::filesystem::exists(dir / A_ASIDE));                    // emptied, so gone
    EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000a\n"});
    std::filesystem::remove_all(dir);
}

// A model that went by another ID before (a release derived its ID otherwise) knows its files by
// that ID: they stay where they are, and `model` names them by the ID of now.
TEST(avb_entity_state_dir, files_saved_under_an_earlier_id_of_this_model_stay)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-earlier-id");
    write_every_kind(dir, " of A");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());

    std::array const earlier{MODEL_C, MODEL_A};
    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .earlier_model_ids = earlier});
    EXPECT_TRUE(settled.has_value());
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = false, .under_earlier_id = true}));
    EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000b\n"});
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{9});
    EXPECT_FALSE(std::filesystem::exists(dir / A_ASIDE));
    EXPECT_FALSE(std::filesystem::exists(dir / B_ASIDE));

    // The next start finds its own ID there: nothing more to say.
    auto const again = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .earlier_model_ids = earlier});
    EXPECT_EQ(*again, (EntityStateModel{.previous = "70b3d5edc000000b", .set_aside = false, .under_earlier_id = false}));
    std::filesystem::remove_all(dir);
}

// An ID the model never went by is another model's, whatever IDs it did go by.
TEST(avb_entity_state_dir, files_saved_under_an_id_this_model_never_went_by_are_set_aside)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-not-earlier");
    write_every_kind(dir, " of A");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());

    std::array const earlier{MODEL_C};
    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .earlier_model_ids = earlier});
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000a", .set_aside = true, .under_earlier_id = false}));
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{0});
    EXPECT_EQ(model_files_in(dir / A_ASIDE, " of A"), size_t{9});
    std::filesystem::remove_all(dir);
}

// The model's files were set aside under its earlier ID while another model ran: they come back.
TEST(avb_entity_state_dir, a_model_takes_back_what_it_left_under_an_earlier_id)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = fresh_dir("statusbar-state-model-back-earlier");
    write_every_kind(dir, " of A");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_A}).has_value());
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_C}).has_value());
    write(dir / "user-names", "user-names of C");

    std::array const earlier{MODEL_A};
    auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .earlier_model_ids = earlier});
    EXPECT_EQ(*settled, (EntityStateModel{.previous = "70b3d5edc000000c", .set_aside = true, .under_earlier_id = false}));
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{9});
    EXPECT_EQ(text_of(dir / C_ASIDE / "user-names"), std::string{"user-names of C"});
    EXPECT_FALSE(std::filesystem::exists(dir / A_ASIDE));
    EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000b\n"});

    // Files left under the ID of now come first: an earlier ID's are not looked for.
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_C}).has_value());
    EXPECT_EQ(text_of(dir / "user-names"), std::string{"user-names of C"});
    std::filesystem::create_directory(dir / A_ASIDE);
    write(dir / A_ASIDE / "user-names", "stale");
    EXPECT_TRUE(settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B, .earlier_model_ids = earlier}).has_value());
    EXPECT_EQ(model_files_in(dir, " of A"), size_t{9});
    EXPECT_EQ(text_of(dir / A_ASIDE / "user-names"), std::string{"stale"});
    std::filesystem::remove_all(dir);
}

TEST(avb_entity_state_dir, a_model_file_that_names_no_model_is_as_good_as_none)
{
    SKIP_WITHOUT_STATE_STORE();
    for (char const* const text :
         {"",
          "70b3d5edc000000",
          "70B3D5EDC000000A\n",
          "not a model id!!\n",
          "zzzzzzzzzzzzzzzz\n",
          "/000000000000000\n",
          "70b3d5edc00000:a\n",
          "70b3d5edc00000`a\n"}) {
        auto const dir = fresh_dir("statusbar-state-model-garbled");
        write(dir / "model", text);
        write(dir / "user-names", "names");
        auto const settled = settle_entity_state_for_model(dir.string(), {.model_id = MODEL_B});
        EXPECT_TRUE(settled.has_value());
        EXPECT_EQ(*settled, (EntityStateModel{.previous = "", .set_aside = false}));
        EXPECT_EQ(text_of(dir / "user-names"), std::string{"names"});
        EXPECT_EQ(text_of(dir / "model"), std::string{"70b3d5edc000000b\n"});
        std::filesystem::remove_all(dir);
    }
}

TEST(avb_entity_state_dir, a_directory_that_is_not_there_is_not_made_and_the_failure_is_said)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const state = fresh_dir("statusbar-state-model-missing");
    auto const settled = settle_entity_state_for_model((state / "absent").string(), {.model_id = MODEL_A});
    EXPECT_FALSE(settled.has_value());
    EXPECT_EQ(settled.error(), std::make_error_code(std::errc::io_error));
    EXPECT_FALSE(std::filesystem::exists(state / "absent"));
    std::filesystem::remove_all(state);
}

TEST(avb_entity_state_dir, the_directory_name_is_the_entity_id_as_sixteen_hex_digits)
{
    EXPECT_EQ(entity_state_dir_name(ENTITY), std::string{"2ccf67fffe0a0b0c"});
    // Leading zeros are kept: every entity's name is sixteen digits long.
    EXPECT_EQ(entity_state_dir_name(ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0A}), std::string{"000102030405060a"});
    EXPECT_EQ(entity_state_dir_name(ieee::Eui64{}), std::string{"0000000000000000"});
}

TEST(avb_entity_state_dir, the_entity_directory_is_made_inside_a_state_directory_that_is_there)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const state = fresh_dir("statusbar-state-dir-test");
    auto const made = ensure_entity_state_dir(state.string(), ENTITY);
    EXPECT_TRUE(made.has_value());
    EXPECT_EQ(*made, (state / "2ccf67fffe0a0b0c").string());
    EXPECT_TRUE(std::filesystem::is_directory(*made));

    // Asked again, the directory that is there is the answer.
    auto const again = ensure_entity_state_dir(state.string(), ENTITY);
    EXPECT_TRUE(again.has_value());
    EXPECT_EQ(*again, *made);

    // Another entity on the machine has its own.
    auto const other = ensure_entity_state_dir(state.string(), ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0A});
    EXPECT_TRUE(other.has_value());
    EXPECT_NE(*other, *made);
    std::filesystem::remove_all(state);
}

TEST(avb_entity_state_dir, nothing_is_made_where_the_state_directory_is_not_there)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const state = fresh_dir("statusbar-state-dir-absent-test");
    std::filesystem::remove_all(state);
    auto const made = ensure_entity_state_dir(state.string(), ENTITY);
    EXPECT_FALSE(made.has_value());
    EXPECT_TRUE(made.error() == std::errc::no_such_file_or_directory);
    EXPECT_FALSE(std::filesystem::exists(state));

    // No state directory named is the same answer.
    EXPECT_TRUE(ensure_entity_state_dir(std::string{}, ENTITY).error() == std::errc::no_such_file_or_directory);
}

TEST(avb_entity_state_dir, a_file_of_a_kind_of_state_is_in_the_entity_directory)
{
    SKIP_WITHOUT_STATE_STORE();
    auto const dir = (std::filesystem::path{"/var/lib/statusbar-avb"} / "2ccf67fffe0a0b0c").string();
    EXPECT_EQ(
        entity_state_file_path(dir, entity_state_file::LISTENER_BINDINGS),
        std::string{"/var/lib/statusbar-avb/2ccf67fffe0a0b0c/listener-bindings"});
    EXPECT_EQ(
        entity_state_file_path(dir, entity_state_file::MAAP_RANGE),
        std::string{"/var/lib/statusbar-avb/2ccf67fffe0a0b0c/maap-range"});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_state_dir_test)
