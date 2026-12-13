// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// statusbar-avb-memory-map: what an entity holds once it is made, part by part.
//
// Makes the tones entity (or the audio entity) from a model, counts every byte the heap gives while
// it is made, and prints the entity's memory map: each part with the bytes that are its own, what
// decides its size (FIXED, MODEL, BUILD, PLATFORM), the totals of each kind, and what the count holds
// that the map does not name (unattributed). avb/docs/MEMORY_BUDGET.md says how to read it.
//
// Usage: statusbar-avb-memory-map <model.bin> [--entity=tones|audio-io] [--format=text|csv|md]
//                                 [--check] [--budget=<file>] [--write-budget]
//
//   --check         fail when the map's total and the bytes counted differ by more than 1024
//   --budget=<file> fail when a part holds more than its budget; skip (77) when the budget is for
//                   another build
//   --write-budget  print a budget for this build: each part's bytes and 5 % more

#include "statusbar/avb_entity/avb_entity_audio_io.hpp"
#include "statusbar/avb_entity/avb_entity_memory_map.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

// The bytes the heap holds while counting is on; each block carries its size in front.
size_t g_held = 0;
bool g_counting = false;
constexpr size_t SIZE_HEADER = alignof(std::max_align_t);

auto take(size_t const bytes) -> void*
{
    auto* const block = static_cast<unsigned char*>(std::malloc(bytes + SIZE_HEADER));  // NOLINT(cppcoreguidelines-no-malloc)
    if (block == nullptr) {
        std::abort();
    }
    *reinterpret_cast<size_t*>(block) = bytes;  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    g_held += g_counting ? bytes : 0;
    return block + SIZE_HEADER;
}

void give(void* const p) noexcept
{
    if (p == nullptr) {
        return;
    }
    auto* const block = static_cast<unsigned char*>(p) - SIZE_HEADER;
    size_t const bytes = *reinterpret_cast<size_t*>(block);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    g_held -= g_counting && g_held >= bytes ? bytes : 0;
    std::free(block);  // NOLINT(cppcoreguidelines-no-malloc)
}

}  // namespace

// Every allocation of the program goes through these, so the count sees all the entity takes.
auto operator new(size_t const n) -> void*
{
    return take(n);
}
auto operator new[](size_t const n) -> void*
{
    return take(n);
}
auto operator new(size_t const n, std::align_val_t) -> void*
{
    return take(n);
}
auto operator new[](size_t const n, std::align_val_t) -> void*
{
    return take(n);
}
void operator delete(void* const p) noexcept
{
    give(p);
}
void operator delete[](void* const p) noexcept
{
    give(p);
}
void operator delete(void* const p, size_t) noexcept
{
    give(p);
}
void operator delete[](void* const p, size_t) noexcept
{
    give(p);
}
void operator delete(void* const p, std::align_val_t) noexcept
{
    give(p);
}
void operator delete[](void* const p, std::align_val_t) noexcept
{
    give(p);
}
void operator delete(void* const p, size_t, std::align_val_t) noexcept
{
    give(p);
}
void operator delete[](void* const p, size_t, std::align_val_t) noexcept
{
    give(p);
}

namespace {

using namespace statusbar;
using namespace statusbar::avb_entity;

struct Options
{
    std::string model;
    std::string entity{"tones"};
    MemoryMapFormat format{MemoryMapFormat::text};
    bool check{false};
    bool write_budget{false};
    std::string budget;
};

constexpr size_t CHECK_TOLERANCE = 1024;
constexpr int SKIPPED = 77;

auto format_of(std::string_view const name) -> std::optional<MemoryMapFormat>
{
    if (name == "text") {
        return MemoryMapFormat::text;
    }
    if (name == "csv") {
        return MemoryMapFormat::csv;
    }
    return name == "md" ? std::optional{MemoryMapFormat::markdown} : std::nullopt;
}

/// A flag or the model's path into @p options: false when it is neither.
auto take_flag(std::string_view const arg, Options& options) -> bool
{
    if (arg == "--check" || arg == "--write-budget") {
        (arg == "--check" ? options.check : options.write_budget) = true;
        return true;
    }
    if (!arg.starts_with("--") && options.model.empty()) {
        options.model = std::string{arg};
        return true;
    }
    return false;
}

/// One argument into @p options: false when it is not one the tool takes.
auto take_argument(std::string_view const arg, Options& options) -> bool
{
    if (arg.starts_with("--entity=")) {
        options.entity = std::string{arg.substr(9)};
        return options.entity == "tones" || options.entity == "audio-io";
    }
    if (arg.starts_with("--format=")) {
        auto const format = format_of(arg.substr(9));
        options.format = format.value_or(MemoryMapFormat::text);
        return format.has_value();
    }
    if (arg.starts_with("--budget=")) {
        options.budget = std::string{arg.substr(9)};
        return true;
    }
    return take_flag(arg, options);
}

auto read_options(std::span<char* const> const args) -> std::optional<Options>
{
    Options options;
    for (auto const* const arg : args.subspan(1)) {
        if (!take_argument(arg, options)) {
            std::fprintf(stderr, "statusbar-avb-memory-map: what is %s?\n", arg);
            return std::nullopt;
        }
    }
    return options.model.empty() ? std::nullopt : std::optional{options};
}

auto read_file(std::string const& path) -> std::string
{
    std::ifstream in(path, std::ios::binary);
    return std::string{std::istreambuf_iterator<char>(in), {}};
}

/// The model's octets from @p path.
auto read_model(std::string const& path) -> std::vector<uint8_t>
{
    auto const bytes = read_file(path);
    return std::vector<uint8_t>{bytes.begin(), bytes.end()};
}

/// The packaged audio-tones-aaf kind's configuration, the model given as a view so the entity holds
/// no copy of it, and short strings, held inside.
auto entity_config(std::span<uint8_t const> const model) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig c{
        .entity_id = ieee::Eui64{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x01},
        .descriptor_storage_view = model,
        .interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
        .atdecc_profile = "milan13-shared-acquire",
        .milan = true,
        .firmware_version = "map"};
    c.sensors_hwmon.clear();  // no host's sensor is named: none is read
    c.sensors_cpu_times.clear();
    return c;
}

/// What @p make makes, and the bytes the heap holds after it that it did not before.
template <typename Make>
auto counted(Make&& make)
{
    g_held = 0;
    g_counting = true;
    auto made = std::forward<Make>(make)();
    size_t const held = g_held;
    g_counting = false;
    return std::pair{std::move(made), held};
}

/// The map of the entity @p options names, made from @p model, and the bytes the heap holds for it.
template <typename Entity>
auto map_of(std::span<uint8_t const> const model) -> std::optional<std::pair<nanoavb::MemoryMap, size_t>>
{
    auto config = entity_config(model);
    auto [entity, held] = counted([&config] { return Entity::create(std::move(config)); });
    if (!entity.has_value()) {
        return std::nullopt;
    }
    nanoavb::MemoryMap map;
    (*entity)->map_memory(map);
    return std::pair{std::move(map), held};
}

/// The budget check's result as the exit code: 0 within it, 1 over it, 77 for another build.
auto budget_result(nanoavb::MemoryMap const& map, Options const& options) -> int
{
    auto const check = check_memory_budget(map, read_file(options.budget), memory_budget_key(options.entity));
    if (!check.same_build) {
        std::printf(
            "budget %s is for another build than %s: not checked\n",
            options.budget.c_str(),
            memory_budget_key(options.entity).c_str());
        return SKIPPED;
    }
    for (auto const& line : check.over) {
        std::printf("over budget: %s\n", line.c_str());
    }
    for (auto const& line : check.new_parts) {
        std::printf("new part: %s\n", line.c_str());
    }
    return check.over.empty() && check.new_parts.empty() ? 0 : 1;
}

/// Whether the map's total and the bytes @p held agree within CHECK_TOLERANCE, said on stdout.
auto totals_agree(nanoavb::MemoryMap const& map, size_t const held) -> bool
{
    size_t const total = map.total();
    size_t const apart = total > held ? total - held : held - total;
    std::printf("map %zu bytes, heap %zu bytes held, %zu apart (tolerance %zu)\n", total, held, apart, CHECK_TOLERANCE);
    return apart <= CHECK_TOLERANCE;
}

auto report(nanoavb::MemoryMap const& map, size_t const held, Options const& options) -> int
{
    if (options.write_budget) {
        std::fputs(write_memory_budget(map, memory_budget_key(options.entity), 5).c_str(), stdout);
        return 0;
    }
    if (!options.budget.empty()) {
        return budget_result(map, options);
    }
    if (options.check) {
        return totals_agree(map, held) ? 0 : 1;
    }
    auto const title = std::format("Memory map: the {} entity, {}", options.entity, memory_budget_key(options.entity));
    std::fputs(format_memory_map(map, options.format, title, held).c_str(), stdout);
    return 0;
}

}  // namespace

auto main(int argc, char** argv) -> int
{
    auto const options = read_options(std::span<char* const>{argv, static_cast<size_t>(argc)});
    if (!options) {
        std::fprintf(
            stderr,
            "usage: statusbar-avb-memory-map <model.bin> [--entity=tones|audio-io] [--format=text|csv|md] [--check] "
            "[--budget=<file>] [--write-budget]\n");
        return 2;
    }
    auto const model = read_model(options->model);
    auto const mapped = options->entity == "tones" ? map_of<AvbEntityTones>(model) : map_of<AvbEntityAudioIO>(model);
    if (!mapped) {
        std::fprintf(stderr, "statusbar-avb-memory-map: no entity can be made from %s\n", options->model.c_str());
        return 1;
    }
    return report(mapped->first, mapped->second, *options);
}
