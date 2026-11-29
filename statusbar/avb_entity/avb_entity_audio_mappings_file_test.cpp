// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_audio_mappings_file.hpp"

#include "statusbar/test/test.hpp"

#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;
using atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
using atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_audio_mappings(text).has_value();
}

constexpr std::string_view MAGIC_LINE = "statusbar-audio-mappings v1\n";

}  // namespace

TEST(audio_mappings_file, the_text_is_the_magic_and_each_port_with_its_mappings_after_it)
{
    SavedAudioMappings saved{};
    saved.push_back(
        {.port_type = DESCRIPTOR_STREAM_PORT_INPUT,
         .port_index = 1,
         .mappings = {
             {.stream_index = 1, .stream_channel = 3, .cluster_offset = 0, .cluster_channel = 0},
             {.stream_index = 1, .stream_channel = 0, .cluster_offset = 7, .cluster_channel = 0}}});
    saved.push_back({.port_type = DESCRIPTOR_STREAM_PORT_INPUT, .port_index = 0, .mappings = {}});
    saved.push_back(
        {.port_type = DESCRIPTOR_STREAM_PORT_OUTPUT,
         .port_index = 2,
         .mappings = {{.stream_index = 4, .stream_channel = 5, .cluster_offset = 6, .cluster_channel = 1}}});
    EXPECT_EQ(
        serialize_audio_mappings(saved),
        std::string{"statusbar-audio-mappings v1\n"
                    "port input 1\nmap input 1 1 3 0 0\nmap input 1 1 0 7 0\n"
                    "port input 0\n"
                    "port output 2\nmap output 2 4 5 6 1\n"});
}

TEST(audio_mappings_file, what_was_written_is_read_back_a_port_with_no_mapping_too)
{
    SavedAudioMappings saved{};
    saved.push_back(
        {.port_type = DESCRIPTOR_STREAM_PORT_INPUT,
         .port_index = 0,
         .mappings = {{.stream_index = 0, .stream_channel = 65535, .cluster_offset = 511, .cluster_channel = 2}}});
    saved.push_back({.port_type = DESCRIPTOR_STREAM_PORT_OUTPUT, .port_index = 0, .mappings = {}});
    auto const back = parse_audio_mappings(serialize_audio_mappings(saved));
    EXPECT_TRUE(back.has_value());
    EXPECT_EQ(back->size(), size_t{2});
    EXPECT_TRUE(back->at(0).port_type == DESCRIPTOR_STREAM_PORT_INPUT && back->at(0).port_index == 0);
    EXPECT_TRUE(back->at(0).mappings == saved[0].mappings);
    EXPECT_TRUE(back->at(1).port_type == DESCRIPTOR_STREAM_PORT_OUTPUT && back->at(1).mappings.empty());

    auto const none = parse_audio_mappings("# no port has saved mappings\nstatusbar-audio-mappings v1\n\n");
    EXPECT_TRUE(none.has_value() && none->empty());
}

TEST(audio_mappings_file, a_file_that_is_not_one_is_refused_whole)
{
    std::string const magic{MAGIC_LINE};
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-audio-mappings v2\n"));
    EXPECT_FALSE(parses("port input 0\n"));                                   // no magic
    EXPECT_FALSE(parses(magic + "port input\n"));                             // no index
    EXPECT_FALSE(parses(magic + "port inward 0\n"));                          // no such direction
    EXPECT_FALSE(parses(magic + "port input 0 1\n"));                         // more than a port
    EXPECT_FALSE(parses(magic + "port input 0\nport input 0\n"));             // one port twice
    EXPECT_FALSE(parses(magic + "map input 0 0 0 0 0\n"));                    // a mapping before its port
    EXPECT_FALSE(parses(magic + "port input 0\nmap input 1 0 0 0 0\n"));      // of another port
    EXPECT_FALSE(parses(magic + "port input 0\nmap output 0 0 0 0 0\n"));     // of the other direction
    EXPECT_FALSE(parses(magic + "port input 0\nmap input 0 0 0 0\n"));        // three numbers
    EXPECT_FALSE(parses(magic + "port input 0\nmap input 0 0 0 0 0 0\n"));    // five
    EXPECT_FALSE(parses(magic + "port input 0\nmap input 0 0 65536 0 0\n"));  // past a doublet
    EXPECT_FALSE(parses(magic + "port input 0\nmap input 0 0 x 0 0\n"));
    EXPECT_FALSE(parses(magic + "cluster 0\n"));  // another kind of line
    EXPECT_TRUE(parses(magic + "port input 0\nmap input 0 0 0 0 0\nport output 0\nmap output 0 1 1 1 1\n"));
}

TEST(audio_mappings_file, more_ports_than_a_file_may_name_fail_it)
{
    std::string text{MAGIC_LINE};
    for (size_t i = 0; i < MAX_SAVED_MAPPED_PORTS; ++i) {
        text += "port input " + std::to_string(i) + "\n";
    }
    EXPECT_TRUE(parses(text));
    EXPECT_FALSE(parses(text + "port output 0\n"));
}

TEST(audio_mappings_file, a_missing_file_names_no_port)
{
    auto const loaded = load_audio_mappings("/no-such-directory-of-statusbar/audio-mappings");
    EXPECT_TRUE(loaded.has_value() && loaded->empty());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_audio_mappings_file_test)
