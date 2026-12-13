// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The room a DescriptorStorageHandler lays out for its model: taken when the handler is made,
// enough for everything the model declares, and nothing taken after.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory_resource>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::nanoavb;
using statusbar::atdecc::AEM_STATUS_SUCCESS;
using statusbar::atdecc::aem::AtdeccString;
using statusbar::atdecc::aem::DescriptorStorage;

namespace {

/// Counts what is taken from it, and takes it from the new/delete resource.
class CountingResource : public std::pmr::memory_resource
{
  public:
    size_t allocations{0};
    size_t bytes{0};

  private:
    auto do_allocate(size_t const n, size_t const alignment) -> void* override
    {
        ++allocations;
        bytes += n;
        return std::pmr::new_delete_resource()->allocate(n, alignment);
    }
    void do_deallocate(void* const p, size_t const n, size_t const alignment) override
    {
        std::pmr::new_delete_resource()->deallocate(p, n, alignment);
    }
    [[nodiscard]] auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override
    {
        return this == &other;
    }
};

/// Every entity model committed as a test blob (avb_entity/testdata).
auto committed_models() -> std::vector<std::vector<uint8_t>>
{
    std::vector<std::vector<uint8_t>> models;
    auto const dir = std::filesystem::path{__FILE__}.parent_path().parent_path() / "avb_entity" / "testdata";
    for (auto const& entry : std::filesystem::directory_iterator{dir}) {
        if (entry.path().extension() == ".bin") {
            std::ifstream in(entry.path(), std::ios::binary);
            models.emplace_back(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
    }
    return models;
}

/// Give each CONTROL of configuration 0 its own current values back, as a SET_CONTROL of them
/// would; the number refused.
auto controls_refused(DescriptorStorage const& storage, DescriptorStorageHandler& handler) -> size_t
{
    size_t refused = 0;
    std::array<uint8_t, 512> values{};
    storage.for_each_descriptor(
        atdecc::aem::DESCRIPTOR_CONTROL, [&](uint16_t const configuration, uint16_t const index, std::span<uint8_t const>) {
            size_t const n = configuration == 0 ? handler.current_control_values(index, values) : 0;
            bool const taken =
                n == 0 || handler.restore_control_values(index, std::span<uint8_t const>{values}.first(n)) == AEM_STATUS_SUCCESS;
            refused += taken ? 0U : 1U;
        });
    return refused;
}

/// Name each CONTROL, CONTROL_BLOCK and STREAM_INPUT and STREAM_OUTPUT of @p storage's model; the number refused.
auto names_refused(DescriptorStorage const& storage, DescriptorStorageHandler& handler) -> size_t
{
    size_t refused = 0;
    for (uint16_t const type :
         {atdecc::aem::DESCRIPTOR_CONTROL,
          atdecc::aem::DESCRIPTOR_CONTROL_BLOCK,
          atdecc::aem::DESCRIPTOR_STREAM_INPUT,
          atdecc::aem::DESCRIPTOR_STREAM_OUTPUT}) {
        storage.for_each_descriptor(type, [&](uint16_t const configuration, uint16_t const index, std::span<uint8_t const>) {
            DescriptorRef const ref{.configuration_index = configuration, .descriptor_type = type, .descriptor_index = index};
            refused += handler.on_set_name(DescriptorId{.ref = ref}, 0, AtdeccString{"named"}) == AEM_STATUS_SUCCESS ? 0U : 1U;
        });
    }
    return refused;
}

}  // namespace

// For each committed model the handler's room holds every control's values and every object's
// name, and all of it was taken when the handler was made: setting them takes nothing more.
TEST(aem_handler_room, the_room_a_model_needs_is_taken_when_the_handler_is_made)
{
    auto const models = committed_models();
    EXPECT_TRUE(models.size() >= 10);
    for (auto const& model : models) {
        auto const storage = DescriptorStorage::create(std::span<uint8_t const>{model});
        EXPECT_TRUE(storage.has_value());
        CountingResource resource;
        DescriptorStorageHandler handler{*storage, &resource};
        handler.manage_object_names();
        handler.manage_user_names();
        size_t const taken = resource.allocations;
        EXPECT_EQ(controls_refused(*storage, handler), 0U);
        EXPECT_EQ(names_refused(*storage, handler), 0U);
        EXPECT_EQ(resource.allocations, taken);
    }
}

// A model with no controls and no names to keep takes no room for them.
TEST(aem_handler_room, a_model_with_nothing_to_keep_takes_no_room)
{
    constexpr uint32_t HEADER = atdecc::aem::DescriptorStorageHeader::LENGTH;
    std::vector<uint8_t> blob(HEADER, 0);
    atdecc::aem::DescriptorStorageHeader const header{
        .magic = DescriptorStorage::MAGIC, .toc_count = 0, .toc_offset = HEADER, .symbol_count = 0, .symbol_offset = HEADER};
    span_store(std::span<uint8_t>{blob}, header);
    auto const storage = DescriptorStorage::create(std::span<uint8_t const>{blob});
    EXPECT_TRUE(storage.has_value());
    CountingResource resource;
    DescriptorStorageHandler const handler{*storage, &resource};
    EXPECT_EQ(resource.bytes, 0U);
}

TEST_MAIN(statusbar_nanoavb, nanoavb_aem_handler_room_test)
