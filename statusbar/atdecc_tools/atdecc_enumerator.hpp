#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Enumerator — the headless full descriptor-tree walk behind
/// `statusbar-atdecc-monitor --enumerate`.
///
/// Walks the whole AEM model of each discovered entity (optionally one
/// --target): ENTITY -> CONFIGURATION -> every (type, index) listed in the
/// configuration's descriptor_counts, and from each descriptor read to the
/// ones it owns (IEEE 1722.1-2021 7.2.2 has the counts list the top level
/// only: a unit's stream ports, a port's clusters and maps and a LOCALE's
/// STRINGS are reached from their owners). Each descriptor read for the first
/// time goes to a hook; completion is reported so the tool can exit.
///
/// Network-free: reads go out through a hook and responses and timeouts are
/// told to it, so its in-flight accounting is testable without a controller.

#include "statusbar/atdecc/atdecc_adp_discovery.hpp"
#include "statusbar/atdecc/atdecc_adp_format.hpp"
#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_children.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_limits.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/sg14/inplace_function.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <print>
#include <set>
#include <span>
#include <tuple>
#include <utility>

namespace statusbar::atdecc_tools {

/// The entries a descriptor_counts table has room for.
constexpr uint16_t ENUMERATOR_MAX_DESCRIPTOR_TYPES = 108;

/// The big-endian doublet at `off` in `b`, or 0 when `b` is too short.
[[nodiscard]] inline auto be16_at(std::span<uint8_t const> b, size_t off) -> uint16_t
{
    if ((off + 1) >= b.size()) {
        return 0;
    }
    ieee::doublet_t v{};
    statusbar::span_load(v, b.subspan(off, sizeof(v)));
    return v.get();
}

/// What the enumerator needs from its host.
struct EnumeratorHooks
{
    /// Issue READ_DESCRIPTOR(type, index) to target. False when the controller
    /// cannot send it now (the read is kept and tried again on the next pump).
    statusbar::sg14::inplace_function<bool(ieee::Eui64 const& target, uint16_t type, uint16_t index), 64> read_descriptor;
    /// A descriptor read for the first time: its body (type and index first).
    statusbar::sg14::inplace_function<void(ieee::Eui64 const& target, std::span<uint8_t const> body), 64> on_descriptor;
    /// Trace the walk on stderr.
    bool debug{false};
};

class Enumerator
{
  public:
    /// Reads in flight at once: under the AEM controller's in-flight cap.
    static constexpr int MAX_INFLIGHT = 4;

    /// @param target  walk only this entity (and finish as soon as its tree is
    ///                walked); nullopt walks every discovered entity and waits
    ///                out `quiet_ns` without a new one before finishing.
    /// @param limits  how much is walked: what is past a limit is not read,
    ///                is counted in refused(), and is told on stderr once.
    Enumerator(std::optional<ieee::Eui64> target, int64_t quiet_ns, EnumeratorHooks hooks, EnumeratorLimits limits = {})
        : target_filter_{target}
        , quiet_ns_{quiet_ns}
        , hooks_{std::move(hooks)}
        , limits_{limits}
    {}

    /// An entity is available or updated: register it and queue its ENTITY
    /// read (once; ADP re-announces every couple of seconds). The enumerator
    /// issues every READ_DESCRIPTOR itself, the ENTITY one included, so that
    /// each read it counts out is one it counted in.
    void on_entity(atdecc::DiscoveredEntity const& e, int64_t now_ns)
    {
        ieee::Eui64 const id = e.adpdu.entity_id;
        if (target_filter_ && (!eui_eq(id, *target_filter_))) {
            return;
        }
        if (!registered(e)) {
            refuse_entity();
            return;
        }
        last_discovery_ns_ = now_ns;
        enqueue_all(targets_[id], id, atdecc::aem::DESCRIPTOR_ENTITY, 1);
    }

    /// A final AEM response. Every READ_DESCRIPTOR on this controller is one
    /// of ours, and the AEM controller ends each exactly once (a final response
    /// or a timeout), so every READ_DESCRIPTOR response releases one slot
    /// whatever it carries; nothing else touches the count.
    void on_response(ieee::Eui64 const& target, uint16_t cmd, uint8_t status, std::span<uint8_t const> data)
    {
        if (cmd != atdecc::AEM_COMMAND_READ_DESCRIPTOR) {
            return;
        }
        release_one();
        if ((!targets_.contains(target)) || (data.size() < atdecc::aem::AemReadDescriptorResponsePayload::LENGTH)) {
            return;
        }
        auto const body = data.subspan(atdecc::aem::AemReadDescriptorResponsePayload::LENGTH);
        if ((status != atdecc::AEM_STATUS_SUCCESS) || (body.size() < 4)) {
            trace("[enum] error resp: status={} data_len={}", status, data.size());
            return;
        }
        expand(target, body);
    }

    /// An AEM command's retry timed out too: the other way a read ends.
    void on_timeout(ieee::Eui64 const& /*target*/, uint16_t cmd)
    {
        if (cmd == atdecc::AEM_COMMAND_READ_DESCRIPTOR) {
            release_one();
        }
    }

    /// Issue queued reads up to MAX_INFLIGHT. Called from the main loop, never
    /// from inside a response: issuing a read re-entrantly would mutate the
    /// controller's in-flight list mid-dispatch.
    void pump()
    {
        while ((outstanding_ < MAX_INFLIGHT) && (!queue_.empty())) {
            auto const [t, type, index] = queue_.front();
            queue_.pop_front();
            bool const ok = hooks_.read_descriptor && hooks_.read_descriptor(t, type, index);
            trace("[enum] read type={:#06x} idx={} ok={}", type, index, ok);
            if (!ok) {
                queue_.push_front({t, type, index});  // controller busy; retry next pump
                return;
            }
            ++outstanding_;
        }
    }

    [[nodiscard]] auto finished(int64_t now_ns) const -> bool
    {
        if (targets_.empty() || (!queue_.empty()) || (outstanding_ > 0)) {
            return false;
        }
        for (auto const& [id, st] : targets_) {
            if ((!st.seen_entity) || (!st.seen_config)) {
                return false;
            }
        }
        // Explicit single target: done as soon as its tree is walked. Otherwise
        // wait out a quiet window so slow-to-advertise entities aren't missed.
        return target_filter_.has_value() || ((now_ns - last_discovery_ns_) > quiet_ns_);
    }

    [[nodiscard]] auto entity_count() const noexcept -> size_t { return targets_.size(); }

    /// Descriptors not read, and entities not walked, because of a limit.
    [[nodiscard]] auto refused() const noexcept -> uint64_t { return refused_; }

    /// Reads queued and not issued yet.
    [[nodiscard]] auto queued() const noexcept -> size_t { return queue_.size(); }

    /// Reads issued and not yet answered or timed out.
    [[nodiscard]] auto outstanding() const noexcept -> int { return outstanding_; }

  private:
    struct TargetState
    {
        bool seen_entity{false};
        bool seen_config{false};
        /// From each descriptor read to the ones it owns.
        atdecc::aem::DescriptorChildWalk owned;
        size_t reads{0};  ///< descriptors queued so far, over the whole entity
        bool told_cut_short{false};
    };
    using ReadKey = std::tuple<ieee::Eui64, uint16_t, uint16_t>;

    static auto eui_eq(ieee::Eui64 const& a, ieee::Eui64 const& b) -> bool { return (!(a < b)) && (!(b < a)); }

    template <class... Args>
    void trace(std::format_string<Args...> fmt, Args&&... args) const
    {
        if (hooks_.debug) {
            std::println(stderr, fmt, std::forward<Args>(args)...);
        }
    }

    void release_one() noexcept
    {
        if (outstanding_ > 0) {
            --outstanding_;
        }
    }

    void refuse_entity()
    {
        if (refused_++ == 0) {
            std::println(stderr, "[enum] more than {} entities: the others are not walked", limits_.entities);
        }
    }

    /// @p count descriptors of @p t are not read.
    void refuse(TargetState& state, ieee::Eui64 const& t, size_t count)
    {
        refused_ += count;
        if (!std::exchange(state.told_cut_short, true)) {
            std::println(
                stderr,
                "[enum] entity {}: more descriptors than are read (limits: {} of a type, {} in all); the walk is cut short",
                ieee::to_string(t).view(),
                limits_.descriptors_per_type,
                limits_.descriptors_per_entity);
        }
    }

    /// Whether @p e is one of the entities walked: known, or begun here while there is room.
    auto registered(atdecc::DiscoveredEntity const& e) -> bool
    {
        ieee::Eui64 const id = e.adpdu.entity_id;
        if (targets_.contains(id)) {
            return true;
        }
        if (targets_.size() >= limits_.entities) {
            return false;
        }
        targets_[id].owned =
            atdecc::aem::DescriptorChildWalk::for_reads(limits_.descriptors_per_entity, limits_.descriptors_per_type);
        std::println(
            "\n=== entity {}  caps=[{}] ===",
            ieee::to_string(id).view(),
            atdecc::entity_capabilities_to_string(e.adpdu.entity_capabilities.get()));
        return true;
    }

    /// Queue the read of one descriptor, once. False when the entity has had
    /// all the reads it is allowed.
    auto enqueue(ieee::Eui64 const& t, uint16_t type, uint16_t index) -> bool
    {
        ReadKey const key{t, type, index};
        if (queued_.contains(key)) {
            return true;
        }
        auto& state = targets_[t];
        bool const room = state.reads < limits_.descriptors_per_entity;
        if (room) {
            ++state.reads;
            queued_.insert(key);
            queue_.push_back(key);
        }
        return room;
    }

    /// Queue descriptors 0 to @p count - 1 of @p type, up to the limits.
    void enqueue_all(TargetState& state, ieee::Eui64 const& t, uint16_t type, uint16_t count)
    {
        size_t const wanted = std::min<size_t>(count, limits_.descriptors_per_type);
        size_t index = 0;
        while ((index < wanted) && enqueue(t, type, static_cast<uint16_t>(index))) {
            ++index;
        }
        if (index < count) {
            refuse(state, t, count - index);
        }
    }

    /// A descriptor arrived: hand it on the first time, and walk ENTITY and
    /// CONFIGURATION into the reads beneath them, once each.
    void expand(ieee::Eui64 const& target, std::span<uint8_t const> body)
    {
        uint16_t const dtype = be16_at(body, 0);
        uint16_t const dindex = be16_at(body, 2);
        trace("[enum] resp type={:#06x} idx={} blen={} q={} out={}", dtype, dindex, body.size(), queue_.size(), outstanding_);
        ReadKey const key{target, dtype, dindex};
        if (printed_.insert(key).second && hooks_.on_descriptor) {
            hooks_.on_descriptor(target, body);
        }
        if (expanded_.insert(key).second) {
            expand_tree(targets_[target], target, dtype, body);
        }
    }

    void expand_tree(TargetState& state, ieee::Eui64 const& target, uint16_t dtype, std::span<uint8_t const> body)
    {
        if (dtype == atdecc::aem::DESCRIPTOR_ENTITY) {
            expand_entity(state, target, body);
        } else if (dtype == atdecc::aem::DESCRIPTOR_CONFIGURATION) {
            expand_configuration(state, target, body);
        } else {
            expand_owned(state, target, body);
        }
    }

    /// Queue the reads of what the descriptor in @p body owns. What the
    /// counts listed as well is queued once: enqueue() knows it.
    void expand_owned(TargetState& state, ieee::Eui64 const& target, std::span<uint8_t const> body)
    {
        state.owned.descriptor(body, [this, &state, &target](uint16_t const type, uint16_t const index) {
            if (!enqueue(target, type, index)) {
                refuse(state, target, 1);
            }
        });
        if (state.owned.exhausted()) {
            refuse(state, target, 0);
        }
    }

    void expand_entity(TargetState& state, ieee::Eui64 const& target, std::span<uint8_t const> body)
    {
        state.seen_entity = true;
        // configurations_count at offset 308 of the ENTITY descriptor.
        uint16_t const n_configs = be16_at(body, 308);
        trace("[enum] ENTITY n_configs={}", n_configs);
        enqueue_all(state, target, atdecc::aem::DESCRIPTOR_CONFIGURATION, n_configs);
    }

    void expand_configuration(TargetState& state, ieee::Eui64 const& target, std::span<uint8_t const> body)
    {
        state.seen_config = true;
        // descriptor_counts: count at offset 70, table offset at 72. Both
        // counts are the entity's word: the table's is cut to the room a
        // table has, each entry's to the limits.
        uint16_t const counts = std::min<uint16_t>(be16_at(body, 70), ENUMERATOR_MAX_DESCRIPTOR_TYPES);
        uint16_t const off = std::max<uint16_t>(be16_at(body, 72), 74);
        for (uint16_t i = 0; i < counts; ++i) {
            enqueue_counted(state, target, body, static_cast<size_t>(off) + (static_cast<size_t>(i) * 4));
        }
    }

    /// Queue the reads for the descriptor_counts entry at `base`.
    void enqueue_counted(TargetState& state, ieee::Eui64 const& target, std::span<uint8_t const> body, size_t base)
    {
        uint16_t const t = be16_at(body, base);
        uint16_t const cnt = be16_at(body, base + 2);
        if ((t == atdecc::aem::DESCRIPTOR_ENTITY) || (t == atdecc::aem::DESCRIPTOR_CONFIGURATION)) {
            return;  // already covered; avoid recursion
        }
        enqueue_all(state, target, t, cnt);
    }

    std::optional<ieee::Eui64> target_filter_;
    int64_t quiet_ns_;
    EnumeratorHooks hooks_;
    EnumeratorLimits limits_;
    uint64_t refused_{0};
    int64_t last_discovery_ns_{0};
    std::map<ieee::Eui64, TargetState> targets_;
    std::deque<ReadKey> queue_;
    std::set<ReadKey> queued_;
    std::set<ReadKey> printed_;
    std::set<ReadKey> expanded_;
    int outstanding_{0};
};

}  // namespace statusbar::atdecc_tools
