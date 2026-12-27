// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for AemModelStore: blob + symbol table persisted per
// fingerprint, regenerated only for unseen fingerprints, round-trippable.

#include "statusbar/nanoavb/nanoavb_aem_model_store.hpp"

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc::aem;
using namespace statusbar::nanoavb;

namespace {

std::vector<AemRawDescriptor> tiny_model()
{
    DescriptorEntity e;
    DescriptorConfiguration cfg;
    std::vector<AemRawDescriptor> out;
    auto ev = make_const_span(e);
    out.push_back({0, DESCRIPTOR_ENTITY, 0, {ev.begin(), ev.end()}});
    auto cv = make_const_span(cfg).first(cfg.wire_size());
    out.push_back({0, DESCRIPTOR_CONFIGURATION, 0, {cv.begin(), cv.end()}});
    return out;
}

std::string temp_dir()
{
    auto dir = std::filesystem::temp_directory_path() / ("aem-store-test-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    return dir.string();
}

}  // namespace

TEST(aem_model_store, store_load_list_round_trip)
{
    auto dir = temp_dir();
    AemModelStore store(dir);
    EXPECT_EQ(store.list().size(), 0u);

    auto model = tiny_model();
    auto fp = store.store(model);
    EXPECT_TRUE(fp.has_value());
    EXPECT_TRUE(store.contains(*fp));
    EXPECT_EQ(store.list().size(), 1u);
    EXPECT_TRUE(store.list()[0] == *fp);

    // Storing the same model again is a no-op with the same key.
    auto fp2 = store.store(model);
    EXPECT_TRUE(fp2.has_value());
    EXPECT_TRUE(*fp2 == *fp);
    EXPECT_EQ(store.list().size(), 1u);

    // The blob reads back through the standard storage reader.
    auto blob = store.load_blob(*fp);
    EXPECT_TRUE(blob.has_value());
    auto storage = DescriptorStorage::create(*blob);
    EXPECT_TRUE(storage.has_value());
    EXPECT_TRUE(storage->get_descriptor(0, DESCRIPTOR_ENTITY, 0).has_value());

    // The stored symbol table reads back with its flags.
    auto symbols = store.load_symbols(*fp);
    EXPECT_TRUE(symbols.has_value());
    EXPECT_EQ(symbols->size(), model.size());
    bool saw_entity = false;
    for (auto const& s : *symbols) {
        if (s.descriptor_type == DESCRIPTOR_ENTITY) {
            saw_entity = true;
            EXPECT_TRUE(s.symbol == "entity");
            EXPECT_FALSE(s.orphan);
        }
    }
    EXPECT_TRUE(saw_entity);

    EXPECT_FALSE(store.load_blob("no-such-fingerprint").has_value());
    std::filesystem::remove_all(dir);
}

// A line of a symbols file whose configuration, type or index is no 16-bit number is left out: it
// is not read as that number cut to 16 bits.
TEST(aem_model_store, a_symbol_line_with_a_number_past_16_bits_is_left_out)
{
    test::TempDir const dir{"aem-store-test"};
    AemModelStore const store(dir.path().string());
    {
        std::ofstream out(dir.path() / "fp.symbols.tsv");
        out << "# aem-symbols v1\n"
            << "0\t001a\t7\tcfg0/ctl:gain/0\tok\n"
            << "65535\tffff\t65535\tlast\torphan\n"
            << "65536\t001a\t1\tconfiguration-past\tok\n"
            << "70000\t001a\t2\tconfiguration-wraps\tok\n"
            << "0\t1001a\t3\ttype-past\tok\n"
            << "0\t001a\t65536\tindex-past\tok\n"
            << "0\t001a\t4294967296\tindex-wraps-32\tok\n"
            << "0\t001a\t18446744073709551616\tindex-wraps-64\tok\n"
            << "-1\t001a\t5\tnegative\tok\n"
            << "0\t001a\t8\tcfg0/ctl:gain/1\tok\n";
    }
    auto const symbols = store.load_symbols("fp");
    EXPECT_TRUE(symbols.has_value());
    EXPECT_EQ(symbols->size(), 3U);
    EXPECT_TRUE((symbols->size() == 3U) && (symbols->at(0).descriptor_index == 7) && (symbols->at(2).descriptor_index == 8));
    bool const last = (symbols->size() == 3U) && (symbols->at(1).configuration == 0xFFFF) &&
        (symbols->at(1).descriptor_type == 0xFFFF) && (symbols->at(1).descriptor_index == 0xFFFF) && symbols->at(1).orphan;
    EXPECT_TRUE(last);
}

//
// Test Runner
//

//
// A file of the store is read only up to a ceiling
//

TEST(aem_model_store, a_blob_up_to_the_store_s_ceiling_is_loaded_and_one_octet_more_is_not)
{
    test::TempDir const dir{"aem-store-test"};
    AemModelStore const store{dir.path().string(), 40000};
    {
        std::ofstream at{dir.path() / "at.aem", std::ios::binary};
        at << std::string(40000, 'm');
        std::ofstream past{dir.path() / "past.aem", std::ios::binary};
        past << std::string(40001, 'm');
    }
    auto const loaded = store.load_blob("at");
    EXPECT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded.value_or(std::vector<std::uint8_t>{}).size(), std::size_t{40000});
    EXPECT_FALSE(store.load_blob("past").has_value());
    EXPECT_FALSE(store.load_blob("absent").has_value());
}

TEST(aem_model_store, a_symbols_file_past_the_ceiling_is_not_loaded)
{
    test::TempDir const dir{"aem-store-test"};
    {
        std::ofstream out{dir.path() / "fp.symbols.tsv"};
        out << "# aem-symbols v1\n"
            << "0\t001a\t7\tcfg0/ctl:gain/0\tok\n"
            << std::string(1000, '\n');
    }
    AemModelStore const roomy{dir.path().string(), 2000};
    EXPECT_TRUE(roomy.load_symbols("fp").has_value());
    AemModelStore const tight{dir.path().string(), 1000};
    EXPECT_FALSE(tight.load_symbols("fp").has_value());
}

TEST(aem_model_store, a_store_made_without_a_number_reads_to_the_default_ceiling)
{
    test::TempDir const dir{"aem-store-test"};
    AemModelStore const store{dir.path().string()};
    {
        std::ofstream at{dir.path() / "at.aem", std::ios::binary};
        at << std::string(AemModelStore::DEFAULT_MAX_FILE_OCTETS, 'm');
        std::ofstream past{dir.path() / "past.aem", std::ios::binary};
        past << std::string(AemModelStore::DEFAULT_MAX_FILE_OCTETS + 1, 'm');
    }
    EXPECT_TRUE(store.load_blob("at").has_value());
    EXPECT_FALSE(store.load_blob("past").has_value());
    EXPECT_EQ(store.list().size(), std::size_t{2});
}

TEST(aem_model_store, the_list_of_a_directory_that_is_not_there_is_empty)
{
    test::TempDir const dir{"aem-store-test"};
    AemModelStore const store{dir.path().string()};
    std::filesystem::remove_all(dir.path());
    EXPECT_TRUE(store.list().empty());
}

TEST_MAIN(statusbar_nanoavb, nanoavb_aem_model_store_test)
