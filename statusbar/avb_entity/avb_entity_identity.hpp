#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Per-node identity defaults for AVB entities. Centralizes the "make every
/// node on the wire unique" logic the entity tools otherwise hand-roll (or
/// forget — a hardcoded entity_id makes two nodes running the same descriptor
/// blob collide).

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_state_carry.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/net/net_interface_address.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace statusbar::avb_entity {

/// Fill per-node identity defaults in place:
///  - `entity_id` (when unset): the `interface_name` MAC as a modified EUI-64
///    so every node is unique; falls back to `fallback_id` if the MAC can't be
///    read (with a warning).
///  - `entity_name` (when empty): the host's name, so a controller can address
///    the node by name; falls back to `fallback_name`.
///
/// Idempotent: an already-set id / non-empty name (e.g. from `--entity.id` /
/// `--entity.name`) is left untouched.
/// Globally-unique IEEE 1722 stream_id: the talker's NIC MAC (unique per
/// interface) in the high 6 bytes plus the per-stream index in the low 16
/// bits. MAC-based — NOT entity_id-based — so two entities whose ids share
/// their high 48 bits still get distinct stream_ids (identical stream_ids
/// are indistinguishable to a listener's RX demux and MSRP reservations).
/// A stream on AVB_INTERFACE @p avb_interface has it in the seventh octet (0
/// for interface 0): two interfaces whose MACs could not be read, both
/// falling back on the entity id, still name their streams apart.
[[nodiscard]] inline auto stream_id_for(ieee::Eui48 const& base_mac, uint16_t const index, uint16_t const avb_interface = 0)
    -> ieee::Eui64
{
    ieee::Eui64 sid{};
    span_copy(sid.span().first(6), make_const_span(base_mac).first(6));
    sid.span()[6] = static_cast<uint8_t>(avb_interface & 0xFFU);
    sid.span()[7] = static_cast<uint8_t>(index & 0xFFU);
    return sid;
}

/// The NIC MAC for @p interface_name, falling back to @p entity_id's high
/// 6 bytes when the interface can't be read (the stream-id / MAAP base).
[[nodiscard]] inline auto stream_base_mac_for(std::string_view const interface_name, ieee::Eui64 const& entity_id) -> ieee::Eui48
{
    if (auto const mac = net::interface_hardware_address(interface_name)) {
        return *mac;
    }
    ieee::Eui48 fallback{};
    span_copy(fallback.span(), make_const_span(entity_id).first(6));
    return fallback;
}

/// The same, for a caller that may have been told the NIC MAC: the told
/// address when there is one, and the system is not asked.
[[nodiscard]] inline auto stream_base_mac_for(
    std::optional<ieee::Eui48> const& told_mac, std::string_view const interface_name, ieee::Eui64 const& entity_id) -> ieee::Eui48
{
    return told_mac ? *told_mac : stream_base_mac_for(interface_name, entity_id);
}

/// The first 36 bits of an entity model ID made by derived_entity_model_id(): the OUI-36 70-B3-D5-ED-C.
inline constexpr uint64_t DERIVED_MODEL_ID_PREFIX = 0x70B3'D5ED'C000'0000ULL;
/// The 28 bits after it, which the model's hash fills.
inline constexpr uint64_t DERIVED_MODEL_ID_HASH_MASK = 0x0000'0000'0FFF'FFFFULL;

/// 64-bit FNV-1a of @p bytes, carried on from @p hash.
template <typename Bytes>
[[nodiscard]] constexpr auto fnv1a_64(Bytes const& bytes, uint64_t hash = 0xCBF2'9CE4'8422'2325ULL) noexcept -> uint64_t
{
    for (auto const b : bytes) {
        hash = (hash ^ static_cast<uint8_t>(b)) * 0x0000'0100'0000'01B3ULL;
    }
    return hash;
}

/// The ENTITY descriptor's firmware_version inside @p blob: empty where @p blob is no descriptor
/// storage, or holds no whole ENTITY descriptor.
[[nodiscard]] inline auto firmware_version_in(std::span<uint8_t const> const blob) noexcept -> std::span<uint8_t const>
{
    using atdecc::aem::DescriptorEntity;
    auto const storage = atdecc::aem::DescriptorStorage::create(blob);
    if (!storage.has_value()) {
        return {};
    }
    auto const entity = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_ENTITY, 0);
    bool const whole = entity.has_value() && entity->size() >= DescriptorEntity::LENGTH;
    return whole ? entity->subspan(offsetof(DescriptorEntity, firmware_version), sizeof(DescriptorEntity::firmware_version))
                 : std::span<uint8_t const>{};
}

/// 64-bit FNV-1a of @p blob read with @p firmware_version, zero filled, where its ENTITY
/// descriptor's firmware_version is; of @p blob as it is where it has none.
[[nodiscard]] inline auto model_hash(std::span<uint8_t const> const blob, std::string_view const firmware_version) noexcept
    -> uint64_t
{
    auto const field = firmware_version_in(blob);
    if (field.empty()) {
        return fnv1a_64(blob);
    }
    std::array<uint8_t, sizeof(atdecc::aem::DescriptorEntity::firmware_version)> stand_in{};
    std::ranges::copy_n(firmware_version.begin(), std::min(firmware_version.size(), stand_in.size()), stand_in.begin());
    auto const before = blob.first(static_cast<size_t>(field.data() - blob.data()));
    return fnv1a_64(blob.subspan(before.size() + field.size()), fnv1a_64(stand_in, fnv1a_64(before)));
}

/// DERIVED_MODEL_ID_PREFIX and 28 bits of @p model_hash, the ATDECC version and the profile.
[[nodiscard]] inline auto derived_entity_model_id_of_hash(
    uint64_t const model_hash, std::string_view const atdecc_version, bool const milan) noexcept -> ieee::Eui64
{
    std::string_view const profile = milan ? "milan" : "ieee";
    uint64_t const hash = fnv1a_64(profile, fnv1a_64(atdecc_version, model_hash));
    uint64_t const folded = (hash ^ (hash >> 28U) ^ (hash >> 56U)) & DERIVED_MODEL_ID_HASH_MASK;
    return ieee::Eui64{}.from_uint64(DERIVED_MODEL_ID_PREFIX | folded);
}

/// An entity model ID for a model nobody gave one: DERIVED_MODEL_ID_PREFIX, then 28 bits of a hash of
/// everything that decides the static model a controller reads: the descriptor @p blob, the
/// @p atdecc_version its descriptors are sent in, and whether it is served under the Milan profile.
///
/// A controller keeps a model it has read by this ID (IEEE 1722.1-2021 6.2.2.8: entities with one ID have
/// one model), so two models must not share one and one model must keep its own: the same blob, version
/// and profile give the same ID on every device and every start, and a change of any gives another.
/// Nothing a controller can set (a name, a format, a sampling rate) is in the hash.
///
/// Nor is the ENTITY descriptor's firmware_version: a packaged blob carries its package's version
/// there, the entity reports its own build's, and a model a new release leaves alone is the same
/// model. The hash reads the field as empty.
[[nodiscard]] inline auto derived_entity_model_id(
    std::span<uint8_t const> const blob, std::string_view const atdecc_version, bool const milan) noexcept -> ieee::Eui64
{
    return derived_entity_model_id_of_hash(model_hash(blob, {}), atdecc_version, milan);
}

/// The releases whose derived IDs hashed the blob whole, firmware_version and all: every release
/// gave every model another ID.
inline constexpr std::array<std::string_view, 5> RELEASES_OF_WHOLE_BLOB_MODEL_IDS{"4.0.0", "4.1.0", "4.1.1", "4.1.2", "4.1.3"};

/// The IDs this same model went by in those releases: one for the blob as it is (a blob that kept
/// its firmware_version, as one not made by a package does), then one for each release's packaged
/// blob, which differed from this one in that field alone. Saved state under one of them is this
/// model's (EntityStateOwner::earlier_model_ids).
[[nodiscard]] inline auto earlier_derived_entity_model_ids(
    std::span<uint8_t const> const blob, std::string_view const atdecc_version, bool const milan) noexcept
    -> std::array<ieee::Eui64, RELEASES_OF_WHOLE_BLOB_MODEL_IDS.size() + 1>
{
    std::array<ieee::Eui64, RELEASES_OF_WHOLE_BLOB_MODEL_IDS.size() + 1> ids{};
    ids[0] = derived_entity_model_id_of_hash(fnv1a_64(blob), atdecc_version, milan);
    for (size_t i = 0; i < RELEASES_OF_WHOLE_BLOB_MODEL_IDS.size(); ++i) {
        ids[i + 1] = derived_entity_model_id_of_hash(model_hash(blob, RELEASES_OF_WHOLE_BLOB_MODEL_IDS[i]), atdecc_version, milan);
    }
    return ids;
}

/// The descriptors of the model in @p blob as its saved state records them (ModelDescriptor,
/// avb_entity_state_carry.hpp): each with a hash of its octets, of the @p atdecc_version it is
/// sent in and of the profile, so a change of any of the three is a change of the descriptor.
/// The ENTITY descriptor is left out: it holds what is the device's and the build's, and nothing
/// saved for one model names it. Empty where @p blob is no descriptor storage.
[[nodiscard]] inline auto model_descriptors_of(
    std::span<uint8_t const> const blob, std::string_view const atdecc_version, bool const milan) -> ModelDescriptors
{
    ModelDescriptors found{};
    auto const storage = atdecc::aem::DescriptorStorage::create(blob);
    if (!storage.has_value()) {
        return found;
    }
    std::string_view const profile = milan ? "milan" : "ieee";
    storage->for_every_descriptor(
        [&](uint16_t const type, uint16_t const configuration, uint16_t const index, std::span<uint8_t const> const bytes) {
            if (type != atdecc::aem::DESCRIPTOR_ENTITY) {
                uint64_t const hash = fnv1a_64(profile, fnv1a_64(atdecc_version, fnv1a_64(bytes)));
                found.push_back({.configuration = configuration, .type = type, .index = index, .hash = hash});
            }
        });
    return found;
}

/// The entity model ID @p config's entity reports: the one it gives ([entity] model_id), else the one
/// derived from its model (derived_entity_model_id).
[[nodiscard]] inline auto entity_model_id_of(AvbEntityAudioIOConfig const& config) -> ieee::Eui64
{
    return config.entity_model_id.is_set()
        ? config.entity_model_id
        : derived_entity_model_id(model_blob(config), effective_atdecc_version(config), is_milan_profile(config));
}

/// The descriptor handler of the entity @p config describes. Symbol-aware: the
/// descriptors are served from the blob through a DescriptorStorageHandler
/// (which keeps the blob and its symbol table) instead of a parsed EntityModel,
/// and the handler patches in what a static blob cannot hold: the ENTITY
/// identity and the AVB_INTERFACE's network and gPTP fields. The interface's
/// MAC is the one the config tells, else the one the system reports.
/// Its run-time tables take their room from @p resource.
[[nodiscard]] inline auto identity_handler(
    AvbEntityAudioIOConfig const& config,
    nanoavb::DescriptorStorage const& storage,
    std::pmr::memory_resource* const resource = std::pmr::get_default_resource()) -> EntityIdentityDescriptorHandler
{
    return EntityIdentityDescriptorHandler{
        storage,
        config.entity_id,
        entity_model_id_of(config),
        config.firmware_version,
        config.entity_name,
        config.interface_mac ? config.interface_mac : net::interface_hardware_address(config.interface_name),
        /*patch_avb_interface=*/true,
        resource};
}

inline void apply_node_identity_defaults(
    std::string_view interface_name,
    ieee::Eui64& entity_id,
    std::string& entity_name,
    ieee::Eui64 const& fallback_id,
    std::string_view fallback_name)
{
    if (!entity_id.is_set()) {
        if (auto const mac = net::interface_hardware_address(interface_name)) {
            entity_id = mac->to_modified_eui64();
        } else {
            logging::console().warning(
                "Warning: could not read MAC of {}; using fallback entity ID", logging::embed<16>(interface_name));
            entity_id = fallback_id;
        }
    }
    if (entity_name.empty()) {
        std::array<char, 256> host{};
        entity_name = (::gethostname(host.data(), host.size() - 1) == 0) ? std::string{host.data()} : std::string{fallback_name};
    }
}

}  // namespace statusbar::avb_entity
