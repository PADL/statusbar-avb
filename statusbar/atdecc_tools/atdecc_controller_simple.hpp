#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// ControllerSimple — a reusable ATDECC controller Pollable.
///
/// Sits on a ControllerService backend (by default the raw-socket backend
/// with our own ADP/ACMP/AECP state machines), tracking discovered
/// entities, per-stream metadata (object_name, stream format), active
/// stream connections (via passive ACMP observation), and exposing the
/// data in a form ready for ControllerApp::update_entities().
///
/// Designed for use in interactive tools such as the controller TUI, but
/// also reusable by other CLI tools that need an entity-level view of the
/// ATDECC network.

#include "statusbar/atdecc/atdecc_acmp_pdu.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aem_children.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc_tools/atdecc_aem_validate.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_limits.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_model.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_service.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace statusbar::atdecc_tools {

/// Pollable ATDECC controller with entity and connection tracking
class ControllerSimple : public net::Pollable
{
  public:
    /// The slots of the AEM inflight table kept free for a command a user asks for. Descriptor
    /// reads and stream format queries, which the controller sends on its own, fill the others.
    /// Without them a command sent while entities are still being read finds the table full and
    /// is not sent: on a network of a dozen entities that is every command, for minutes.
    static constexpr size_t COMMAND_HEADROOM = 2;
    /// The most AEM commands in flight at which the controller still sends one of its own.
    static constexpr size_t BACKGROUND_INFLIGHT = atdecc::AemControllerContext::MAX_INFLIGHT - COMMAND_HEADROOM;

    /// A pending GET_STREAM_FORMAT query tracked for retry
    struct PendingStreamFormatQuery
    {
        ieee::Eui64 target{};
        uint16_t desc_type{0};  ///< STREAM_INPUT or STREAM_OUTPUT
        uint16_t desc_index{0};
        int64_t last_sent_ns{0};  ///< Monotonic ns of last send, 0 if never sent
    };

    /// A pending READ_DESCRIPTOR work item. Every READ_DESCRIPTOR command
    /// flows through this queue (drained one per tick) so that no AEM
    /// command is sent synchronously from inside an AEM response callback,
    /// avoiding state-machine re-entrancy.
    struct PendingDescriptorRead
    {
        ieee::Eui64 target{};
        uint16_t descriptor_type{0};
        uint16_t descriptor_index{0};
        int64_t last_sent_ns{0};
    };

    /// Records a stream waiting for a STRINGS descriptor fetch to complete.
    struct StringsWaiter
    {
        uint16_t stream_desc_type{0};  ///< DESCRIPTOR_STREAM_INPUT/OUTPUT
        uint16_t stream_index{0};
        uint8_t string_offset{0};  ///< Which of the 7 strings to use (0-6)
    };

    /// Convenience: construct on the raw-socket backend.
    ControllerSimple(net::RawnetContext context, ieee::Eui64 controller_id, ControllerLimits limits = {});

    /// Construct on any ControllerService backend (tests, other platforms).
    explicit ControllerSimple(std::unique_ptr<ControllerService> service, ControllerLimits limits = {});

    // Pollable interface
    [[nodiscard]] auto fd() const noexcept -> int override;
    void on_ready(int64_t now_ns) override;
    void tick(int64_t now_ns) override;
    [[nodiscard]] auto finished() const noexcept -> bool override;

    /// Build a fresh snapshot of discovered entities.
    auto get_display_entities() -> std::vector<EntityDisplayInfo>;

    /// Whether @p id advertises an IDENTIFY control that a SET_CONTROL can be
    /// sent to: AEM_IDENTIFY_CONTROL_INDEX_VALID in the entity_capabilities of
    /// its ADPDU (IEEE 1722.1-2021 6.2.2.19; without the flag the
    /// identify_control_index field is "ignored on receive"). An entity may
    /// have none. False as well for an entity that is not discovered.
    [[nodiscard]] auto advertises_identify_control(ieee::Eui64 const& id) const -> bool;

    /// Raw descriptors cached for an entity from the READ_DESCRIPTOR crawl
    /// (run fetch_entity_descriptors first and wait for EntityDetailReadyEvent).
    /// Only successfully-read descriptors are returned. For model validation.
    [[nodiscard]] auto cached_descriptors(ieee::Eui64 const& id) const -> std::vector<RawDescriptor>;

    /// Dispatch a controller action (from TUI, Lua, autonomous service, etc.).
    void dispatch(ControllerAction const& action, int64_t now_ns);

    /// Begin reading all descriptors for an entity.
    /// When complete, an EntityDetailReadyEvent will be emitted via drain_events().
    void fetch_entity_descriptors(ieee::Eui64 entity_id, int64_t now_ns);

    /// Queue GET_RX_STATE for all known listener entities (e.g. on refresh).
    /// No-op unless auto rx-state probing is enabled (see set_auto_probe_rx_state).
    void queue_rx_state_for_all();

    /// Enable/disable automatic GET_RX_STATE probing of every listener sink on
    /// entity discovery (and on DiscoverAll). OFF by default: a one-shot command
    /// like connect/list must not fan GET_RX_STATE at every sink on the LAN --
    /// an unresponsive multi-sink entity (e.g. a 18-sink the DSP processor) would peg the
    /// ACMP in-flight window and starve the actual CONNECT_RX_COMMAND. Live
    /// connection-tracking UIs (TUI) turn it ON to keep RX state fresh.
    void set_auto_probe_rx_state(bool on) noexcept { auto_probe_rx_state_ = on; }

    /// Enable/disable raw ACMP tracing. When ON, every observed ACMP PDU (command
    /// or response) surfaces as an AcmpTraceEvent via drain_events(), letting a
    /// diagnostic caller reconstruct a connect handshake leg by leg. OFF by
    /// default so normal callers (supervise/list) aren't flooded with bus traffic.
    void set_acmp_trace(bool on) noexcept { acmp_trace_ = on; }

    /// Immediately send one ACMP GET_RX_STATE to a specific listener sink. The
    /// reply (or its absence) surfaces as an RxStateEvent via drain_events().
    void query_rx_state(ieee::Eui64 listener_id, uint16_t unique_id, int64_t now_ns);

    /// Immediately send one ACMP GET_TX_STATE to a specific talker source (for
    /// comparing talker vs listener responsiveness during diagnosis).
    void query_tx_state(ieee::Eui64 talker_id, uint16_t unique_id, int64_t now_ns);

    /// Drain pending events (connection changes, detail ready, status, etc.).
    auto drain_events() -> std::vector<ControllerEvent>;

    /// Emit a status event from outside (e.g. tool-layer messages).
    void emit_status(std::string_view msg);

    /// READ_DESCRIPTORs queued or in flight through the unified queue (a
    /// diagnostic: the crawl's backlog).
    [[nodiscard]] auto queued_descriptor_reads() const noexcept -> size_t { return descriptor_read_queue_.size(); }

    /// READ_DESCRIPTORs of entity @p id queued or in flight: what is left of
    /// its crawl. It is zero once every descriptor the configuration counts,
    /// and every one a descriptor read since names as its own, has been
    /// answered, with the descriptor or with a refusal. A descriptor a block
    /// or a unit owns is queued inside the answer that names it, so the
    /// number does not touch zero between an owner and what it owns. A read
    /// that is never answered stays counted.
    [[nodiscard]] auto queued_descriptor_reads(ieee::Eui64 const& id) const noexcept -> size_t;

    /// What the controller keeps for each entity.
    [[nodiscard]] auto limits() const noexcept -> ControllerLimits const& { return limits_; }

    /// Descriptors and streams refused so far because @p limit was reached.
    [[nodiscard]] auto refused(ControllerLimit limit) const noexcept -> uint64_t { return refused_[static_cast<size_t>(limit)]; }

    /// Whether some of entity @p id's descriptors are not read because a limit
    /// was reached: what its CONFIGURATION counts will not all be cached.
    [[nodiscard]] auto descriptors_cut_short(ieee::Eui64 const& id) const -> bool;

    /// Entities the controller holds a record for (a diagnostic).
    [[nodiscard]] auto entity_records() const noexcept -> size_t { return entities_.size(); }

    /// GET_RX_STATE queries waiting to be sent (a diagnostic).
    [[nodiscard]] auto queued_rx_state_queries() const noexcept -> size_t { return rx_state_query_queue_.size(); }

    /// GET_STREAM_FORMAT queries still awaiting an answer (a diagnostic).
    [[nodiscard]] auto pending_stream_format_queries() const noexcept -> size_t { return stream_format_queries_.size(); }

  private:
    void wire_service();

    /// A per-command completion that surfaces the outcome as a typed
    /// CommandCompletedEvent (the scriptable alternative to matching
    /// StatusChangedEvent text).
    [[nodiscard]] auto make_command_completion() -> atdecc::AemCommandCompletion;

    /// Synthesize the SendFailed completion event for a command that was
    /// refused before reaching the state machine (e.g. entity unknown).
    void emit_command_send_failure(ieee::Eui64 const& target, uint16_t command_type);

    /// An ENTITY_AVAILABLE from an entity not known before.
    void entity_added(atdecc::DiscoveredEntity const& e);
    /// Forget the entity: it departed, or the backend holds it no longer.
    void entity_gone(ieee::Eui64 const& id);
    /// Forget each entity the backend no longer holds. Its table has a fixed
    /// size: a new entity takes the slot of the one heard longest ago, and
    /// that one is not told as departed.
    void forget_replaced_entities();
    /// Up to @p wanted reads taken from what the configuration may still queue; the rest are refused.
    auto taken_from_budget(ieee::Eui64 const& target, size_t wanted) -> size_t;
    /// @p count of @p id's descriptors or streams were refused at @p limit.
    void refuse(ieee::Eui64 const& id, ControllerLimit limit, size_t count);
    /// The value of @p limit.
    [[nodiscard]] auto maximum_of(ControllerLimit limit) const noexcept -> size_t;
    /// How many of @p count streams are kept; the others are refused.
    [[nodiscard]] auto streams_kept(ieee::Eui64 const& id, uint16_t count) -> uint16_t;
    void forget_entity_metadata(ieee::Eui64 const& id);
    void queue_rx_state_for_entity(atdecc::AdpDu const& adp);
    auto make_active_connection(atdecc::AcmpDu const& acmp) -> ActiveConnection;
    void handle_acmp_observed(atdecc::AcmpDu const& acmp);
    void handle_aem_response(
        ieee::Eui64 target, uint16_t cmd, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data);
    /// Surface a successful GET_COUNTERS response as a CountersReadyEvent;
    /// false if the response was not one to surface.
    auto handle_get_counters_response(ieee::Eui64 const& target, uint8_t status, std::span<uint8_t const> data) -> bool;
    /// The status line for a command with no typed handler.
    void report_command_status(ieee::Eui64 const& target, uint16_t cmd, uint8_t status, std::span<uint8_t const> data);
    /// ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS as @p action asks; a status line when it could not be sent.
    void send_audio_mappings(ControllerAction const& action);
    /// The status line of a GET_AUDIO_MAP, ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS response
    /// from the entity called @p name, with the mappings it carries; false, and nothing said,
    /// for any other command, a GET the entity refused, or a response too short to carry them.
    [[nodiscard]] auto report_audio_map(uint16_t cmd, std::string_view name, uint8_t status, std::span<uint8_t const> data) -> bool;
    /// The status line of a GET/SET_NAME or GET/SET_MAX_TRANSIT_TIME response from the entity
    /// called @p name, with the name or the time it answered; false, and nothing said, for any
    /// other command or a response too short to carry one.
    [[nodiscard]] auto report_name_or_transit_time(
        uint16_t cmd, std::string_view name, uint8_t status, std::span<uint8_t const> data) -> bool;
    void report_transit_time(uint16_t cmd, std::string_view name, uint8_t status, std::span<uint8_t const> data);
    void report_name(uint16_t cmd, std::string_view name, uint8_t status, std::span<uint8_t const> data);
    void handle_read_descriptor_response(
        ieee::Eui64 target, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data);
    void handle_stream_descriptor_response(
        ieee::Eui64 target, uint8_t status, uint16_t desc_type, uint16_t desc_index, std::span<uint8_t const> desc_payload);
    void handle_strings_descriptor_response(
        ieee::Eui64 target, uint8_t status, uint16_t strings_desc_idx, std::span<uint8_t const> desc_payload);
    /// `sent_payload` is the GET_STREAM_FORMAT request: the response's echoed
    /// descriptor_type/index are zeroed by some entities on an error.
    void handle_get_stream_format_response(
        ieee::Eui64 target, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data);
    void clear_pending_format_query(ieee::Eui64 const& target, uint16_t desc_type, uint16_t idx);
    /// Enqueue a GET_STREAM_FORMAT query. Deduplicates against the queue.
    void enqueue_stream_format_query(ieee::Eui64 const& target, uint16_t desc_type, uint16_t desc_index);

    /// Enqueue a READ_DESCRIPTOR work item. Deduplicates against the queue
    /// and against the per-entity already-read set. The actual send happens
    /// from tick(). False when the descriptor had been asked for already.
    auto enqueue_descriptor_read(ieee::Eui64 const& target, uint16_t desc_type, uint16_t desc_index) -> bool;
    /// A READ_DESCRIPTOR answer: which descriptor was asked for (taken from the
    /// request, which an entity's error answer may not echo), the status, and
    /// the descriptor's octets.
    struct ReadDescriptorAnswer
    {
        uint16_t type;
        uint16_t index;
        uint8_t status;
        std::span<uint8_t const> payload;

        [[nodiscard]] auto succeeded() const noexcept -> bool { return status == statusbar::atdecc::AEM_STATUS_SUCCESS; }
    };
    struct EntityRecord;
    /// Take the answer off the read queue, cache it, and give it to a detail build in progress.
    void record_descriptor_answer(ieee::Eui64 const& target, ReadDescriptorAnswer const& answer);
    void feed_detail_builder(EntityRecord& rec, ReadDescriptorAnswer const& answer);
    /// What the answer leads to: the type's own handling, or the reads of what the descriptor owns.
    void follow_descriptor_answer(ieee::Eui64 const& target, ReadDescriptorAnswer const& answer);
    /// An ENTITY descriptor: take its name and read its current CONFIGURATION.
    void follow_entity_descriptor(ieee::Eui64 const& target, std::span<uint8_t const> desc_payload);
    /// Queue the reads of what the descriptor in @p desc_payload owns, within
    /// what is left of its configuration's budget.
    void enqueue_owned_descriptor_reads(ieee::Eui64 const& target, std::span<uint8_t const> desc_payload);
    /// Remove a queued READ_DESCRIPTOR (called when the response arrives).
    void clear_descriptor_read(ieee::Eui64 const& target, uint16_t desc_type, uint16_t desc_index);
    /// Send the next eligible READ_DESCRIPTOR from the queue (one per tick).
    void send_next_descriptor_read(int64_t now_ns);
    /// Send the next eligible GET_STREAM_FORMAT (one per tick).
    void send_next_stream_format_query(int64_t now_ns);

    /// Parse a CONFIGURATION descriptor's descriptor_counts table and queue
    /// READ_DESCRIPTOR for every entry, in declaration order, within the
    /// limits. Also queues GET_STREAM_FORMAT for stream descriptors.
    void handle_configuration_descriptor_response(ieee::Eui64 const& target, std::span<uint8_t const> desc_payload);

    std::unique_ptr<ControllerService> service_;
    ControllerLimits limits_;
    std::array<uint64_t, CONTROLLER_LIMIT_COUNT> refused_{};

    // Auto GET_RX_STATE probing on discovery. OFF by default so one-shot commands
    // (connect/list) don't saturate the ACMP in-flight window; the TUI opts in.
    bool auto_probe_rx_state_{false};
    bool acmp_trace_{false};

    std::vector<ieee::Eui64> known_entity_ids_;

    // Streams waiting on a STRINGS descriptor fetch. Keyed by
    // {entity_id, strings_descriptor_index}. Multiple streams can reference
    // the same STRINGS descriptor, so each entry is a list.
    std::map<std::pair<ieee::Eui64, uint16_t>, std::vector<StringsWaiter>> strings_waiters_;

    // Cached STRINGS descriptor payloads, keyed by
    // {entity_id, strings_descriptor_index}. Populated by the STRINGS response
    // handler so that stream descriptors arriving AFTER the STRINGS descriptor
    // (the new normal under the unified CONFIGURATION-driven crawl) can
    // resolve their localized name from cached data instead of being stranded
    // with no waiter to fire.
    std::map<std::pair<ieee::Eui64, uint16_t>, std::vector<uint8_t>> strings_cache_;

    // Pending GET_STREAM_FORMAT queries — retry every STREAM_QUERY_RETRY_NS
    // until a response clears them.
    std::vector<PendingStreamFormatQuery> stream_format_queries_;
    size_t stream_format_cursor_{0};

    // Unified pending READ_DESCRIPTOR queue. EVERY READ_DESCRIPTOR command
    // (ENTITY, CONFIGURATION, STREAM_INPUT/OUTPUT, STRINGS, AVB_INTERFACE,
    // CLOCK_*, AUDIO_*, JACK_*, …) is enqueued here and drained one item
    // per tick. This avoids re-entering the AEM state machine from inside
    // a response callback and gives us deterministic ordering for the
    // full descriptor crawl.
    std::vector<PendingDescriptorRead> descriptor_read_queue_;
    size_t descriptor_read_cursor_{0};
    static constexpr int64_t STREAM_QUERY_RETRY_NS = 1'000'000'000;  // 1 second

    // Cached READ_DESCRIPTOR response bytes for one (type, index). Populated by
    // every READ_DESCRIPTOR response (success or failure) so the detail builder
    // can be seeded from already-fetched descriptors instead of re-issuing reads
    // the dedup set (EntityRecord::requested_descriptors) would skip.
    struct CachedDescriptor
    {
        bool success{false};
        std::vector<uint8_t> data;
    };

    // Entity detail builder for descriptor browsing.
    // Completes when every (descriptor_type, descriptor_index) it asked for has
    // answered, once each: a response for a descriptor it did not ask for (the
    // background crawl's STRINGS, CONTROLs, ...) or a duplicate from the stream
    // query path neither corrupts the detail view nor completes it early.
    struct EntityDetailBuilder
    {
        ieee::Eui64 entity_id{};
        std::set<std::pair<uint16_t, uint16_t>> expected;  ///< the descriptors the detail is built from
        std::set<std::pair<uint16_t, uint16_t>> seen;      ///< those of them that have answered
        std::vector<uint8_t> entity_desc_data;             // raw ENTITY descriptor payload
        std::vector<uint8_t> avb_iface_data;               // raw AVB_INTERFACE descriptor payload
        std::vector<uint8_t> clock_domain_data;            // raw CLOCK_DOMAIN descriptor payload
        std::vector<std::pair<uint16_t, std::vector<uint8_t>>> clock_source_descs;
        std::vector<std::pair<uint16_t, std::vector<uint8_t>>> stream_output_descs;
        std::vector<std::pair<uint16_t, std::vector<uint8_t>>> stream_input_descs;

        [[nodiscard]] auto is_complete() const noexcept -> bool { return seen.size() >= expected.size(); }

        /// Record a response for this (type, index). A descriptor not in
        /// `expected`, or one already seen, is ignored. On success, stores the
        /// descriptor data. On error, the (type, index) is marked as received
        /// but no data is stored.
        void receive(uint16_t desc_type, uint16_t desc_index, bool success, std::span<uint8_t const> data);

        [[nodiscard]] auto build() const -> EntityDetail;
    };

    // GET_RX_STATE query queue: {listener_entity_id, unique_id}
    std::vector<std::pair<ieee::Eui64, uint16_t>> rx_state_query_queue_;

    // Queue of events ready to be drained by drain_events().
    std::vector<ControllerEvent> pending_events_;

    // Last seen available_index per entity. A new value strictly less than the
    // previous value indicates the entity rebooted (sequence reset). Kept SEPARATE
    // from EntityRecord because it has a distinct lifecycle: it must survive
    // forget_entity_metadata (a reboot forgets the metadata but keeps tracking the
    // index for the next comparison).
    std::map<ieee::Eui64, uint32_t> last_available_index_;

    // Per-entity actual descriptor counts from the entity's CONFIGURATION
    // descriptor. The ADPDU's talker_stream_sources / listener_stream_sinks
    // are upper bounds, not exact counts; the configuration's
    // descriptor_counts table is authoritative.
    struct EntityDescriptorCounts
    {
        uint16_t stream_inputs{0};
        uint16_t stream_outputs{0};
    };

    // All per-entity metadata that forget_entity_metadata() clears, gathered in one
    // record. Adding a field here can never leave a stale-data leak in
    // forget_entity_metadata (which is now a single entities_.erase). Keyed by
    // entity_id; the stream-indexed vectors are indexed by stream unique_id.
    struct EntityRecord
    {
        std::string name;
        std::vector<std::string> talker_formats;
        std::vector<std::string> listener_formats;
        std::vector<std::string> talker_stream_names;
        std::vector<std::string> listener_stream_names;
        // (descriptor_type, descriptor_index) pairs already enqueued or read (dedup).
        std::set<std::pair<uint16_t, uint16_t>> requested_descriptors;
        // Cached READ_DESCRIPTOR responses, keyed by (type, index).
        std::map<std::pair<uint16_t, uint16_t>, CachedDescriptor> descriptor_cache;
        // Present only while a detail build is in progress for this entity.
        std::optional<EntityDetailBuilder> detail_builder;
        bool identify_on{false};
        // Set once the CONFIGURATION descriptor is read; optional so a legitimate
        // {0,0} (controller-only entity) is distinguished from "not yet read".
        std::optional<EntityDescriptorCounts> descriptor_counts;
        // READ_DESCRIPTORs the configuration may still enqueue: set to
        // ControllerLimits::descriptors_per_configuration when it is read, taken
        // from by its descriptor_counts and then by each descriptor an owner names.
        size_t read_budget{0};
        // The limits an event was raised for already.
        std::array<bool, CONTROLLER_LIMIT_COUNT> told_limit{};
        // From each descriptor read to the ones it owns.
        statusbar::atdecc::aem::DescriptorChildWalk owned;
    };
    std::map<ieee::Eui64, EntityRecord> entities_;

    /// The descriptor_counts walk behind handle_configuration_descriptor_response:
    /// returns the stream counts it saw.
    auto enqueue_configuration_reads(ieee::Eui64 const& target, statusbar::atdecc::aem::DescriptorConfiguration const& cfg)
        -> EntityDescriptorCounts;
    /// How many of the @p entry_count descriptors of @p entry_type the crawl
    /// reads, taken from the configuration's budget; the others are refused.
    [[nodiscard]] auto reads_kept(ieee::Eui64 const& target, uint16_t entry_type, uint16_t entry_count) -> uint16_t;
    static void note_stream_counts(EntityDescriptorCounts& counts, uint16_t entry_type, uint16_t entry_count);
    /// The format text slot for one stream descriptor, grown to hold it.
    static auto stream_format_slot(EntityRecord& rec, uint16_t desc_type, uint16_t idx) -> std::string&;
    /// The name list a stream descriptor's name goes in, grown to hold index @p idx.
    static auto stream_names_grown(EntityRecord& rec, uint16_t desc_type, uint16_t idx) -> std::vector<std::string>&;
    /// Give a stream whose object_name is empty the name its localized description
    /// refers to: from the STRINGS descriptor when that is cached, else when it
    /// arrives, which this asks for.
    void name_stream_from_localized(
        ieee::Eui64 const& target, uint16_t desc_type, uint16_t desc_index, uint16_t localized_description);
    /// The streams waiting for the STRINGS descriptor @p key names, which wait no longer.
    [[nodiscard]] auto take_strings_waiters(std::pair<ieee::Eui64, uint16_t> const& key) -> std::vector<StringsWaiter>;
    /// Give each waiting stream its name from a STRINGS descriptor, when the
    /// descriptor has that string and it is not empty.
    void name_waiting_streams(
        ieee::Eui64 const& target,
        std::vector<StringsWaiter> const& waiters,
        statusbar::atdecc::aem::DescriptorStrings const& strings_desc);

    /// The entity's name once its ENTITY descriptor is read, its entity ID as text until then.
    [[nodiscard]] auto name_or_id(ieee::Eui64 const& id) const -> std::string;
    /// What the display shows of one discovered entity: its roles from the ADPDU
    /// and the rest from its record.
    [[nodiscard]] auto display_info_of(ieee::Eui64 const& id, atdecc::AdpDu const& adp) const -> EntityDisplayInfo;
    /// The name, the stream counts and the per-stream texts of @p info: from
    /// @p rec where it has them, from the ADPDU's upper bounds where it does not.
    static void fill_from_record(EntityDisplayInfo& info, EntityRecord const* rec, atdecc::AdpDu const& adp);

    /// An ENTITY_AVAILABLE from an entity already known: a reboot starts its
    /// descriptors over, a heartbeat reads the ENTITY descriptor if its name is
    /// not known yet.
    void entity_updated(atdecc::DiscoveredEntity const& e);
    /// Record @p new_index as the entity's available_index. True when it is
    /// below the one recorded before, which says the entity rebooted.
    [[nodiscard]] auto note_available_index(ieee::Eui64 const& id, uint32_t new_index) -> bool;
    /// Forget what is cached of a rebooted entity and read it again from its
    /// ENTITY descriptor.
    void reread_rebooted_entity(atdecc::DiscoveredEntity const& e);
    /// Surface what an ACMP response says of a connection: the receive state
    /// it reports, a connection made, a connection removed.
    void track_acmp_response(atdecc::AcmpDu const& acmp);

    /// Send the queued descriptor read at @p i and move the cursor past it.
    void send_descriptor_read_at(size_t i, int64_t now_ns);
    /// Send the queued GET_STREAM_FORMAT at @p i and move the cursor past it.
    void send_stream_format_query_at(size_t i, int64_t now_ns);

    /// The record for @p id, begun if there is none.
    [[nodiscard]] auto record_of(ieee::Eui64 const& id) -> EntityRecord&;
    /// The record for @p id, or nullptr if the entity is unknown. Read-side helper
    /// for the many `if (found) use field` call sites.
    [[nodiscard]] auto find_entity(ieee::Eui64 const& id) const -> EntityRecord const*
    {
        auto const it = entities_.find(id);
        return (it != entities_.end()) ? &it->second : nullptr;
    }
};

}  // namespace statusbar::atdecc_tools
