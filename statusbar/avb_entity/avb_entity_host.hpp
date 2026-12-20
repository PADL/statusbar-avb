#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_host.hpp
/// @brief AvbEntityHost — the reusable AVB entity control plane.
///
/// Every AVB entity needs the same control-plane scaffolding: the nanoavb state
/// machines (gPTP, MVRP, MSRP talker/listener, supervisor, talker/listener
/// engines), a NanoAvbComponents (ADP advertiser + ACMP + MSRP + AEM handler),
/// the net handlers, and the lifecycle that drives them (start/stop, link up/down,
/// gPTP locked/unlocked, the SR-domain advertise cycle). That scaffolding is
/// identical across entities and is the bulk of the boilerplate; this host owns it
/// once so a concrete entity supplies only its STREAMS and its per-tick data plane.
///
/// **Building-block usage** (compose, don't inherit):
/// @code
/// class MyEntity {
///     AvbEntityHost host_;          // <- this building block
///     TalkerStreams  talker_;        // your TX
///     ListenerStreams listener_;     // your RX
///   public:
///     MyEntity(nanoavb::EntityModel model, Config cfg)
///         : host_{std::move(model), make_adp(cfg), /*talkers*/3, /*listeners_per*/4, /*listeners*/2} {}
///
///     auto start(net::MessageReactor& r, TimePoint now) -> Status {
///         if (auto s = host_.start_control_plane(r, cfg_.interface_name, now); !s) return s;
///         // attach your stream behavior via the hybrid API:
///         host_.set_advertise_streams([this](TimePoint t) { advertise_my_streams(t); });
///         host_.set_withdraw_streams([this](TimePoint t) { withdraw_my_streams(t); });
///         host_.set_on_listener_ready([this](nanoavb::StreamId const& id, bool r, TimePoint) { gate_.note_listener_ready(id, r); });
///         host_.components().acmp_talker.set_connection_callbacks(/* yours */);
///         host_.components().acmp_listener.set_connection_callbacks(/* yours */);
///         setup_my_data_plane(r);
///         return success();
///     }
///     void on_link_up(TimePoint t) { host_.on_link_up(t); }   // forward lifecycle
///     auto is_ready() const -> bool { return host_.is_ready(); }
///     void process_audio(TimePoint t);  // YOURS
///     void print_state() const;         // YOURS
/// };
/// @endcode
///
/// The host owns ALL state-machine wiring internally — the nanoavb SMs never leak
/// into entity code. A concrete entity touches the control plane only through
/// components() (ACMP/MSRP/AEM) and the three typed stream hooks below.

#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_avb_info_mirror.hpp"
#include "statusbar/avb_entity/avb_entity_gptp_facts.hpp"
// Where an interface's gPTP facts come from: the build writes the _chosen header from
// STATUSBAR_GPTP_SOURCE (avb's cmake/avb_platform_choices.cmake), and a source tree read without it
// takes ptp4l, the default.
#if __has_include("statusbar/avb_entity/avb_entity_gptp_source_chosen.hpp")
#    include "statusbar/avb_entity/avb_entity_gptp_source_chosen.hpp"
#else
#    include "statusbar/avb_entity/avb_entity_gptp_source.hpp"
#endif
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_aem_entity_handler.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/status/statusbar_deprecated.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace statusbar::ptpclient {
struct PtpManagementConfig;
struct PtpManagementState;
}  // namespace statusbar::ptpclient

namespace statusbar::avb_entity {

using statusbar::Status;

/// The default ADP advertiser identity/timing shared by every avb_entity: valid_time 31
/// (62 s) + a 5 s reannounce interval. All four entities used byte-identical local copies;
/// this is the single source of truth.
[[nodiscard]] inline auto default_adp_advertiser_config() noexcept -> nanoavb::AdpAdvertiserConfig
{
    nanoavb::AdpAdvertiserConfig cfg{};
    cfg.valid_time = 31;                                        // 62 seconds
    cfg.reannounce_interval = std::chrono::milliseconds{5000};  // 5 seconds
    return cfg;
}

/// An AS path from an Announce's @p path_trace (IEEE 802.1AS-2020 Clause 10.3.9.23): the trace,
/// then @p own_clock_identity unless it is unknown, the trace is empty (no grandmaster), the
/// trace ends with it already (this system is the grandmaster) or the path is full.
[[nodiscard]] auto compose_as_path(nanoavb::AsPath const& path_trace, std::optional<ieee::Eui64> const& own_clock_identity)
    -> nanoavb::AsPath;

/// What a gPTP stack's report did to the grandmaster the entity follows (AvbEntityHost::tell_gptp), for AVTP tu
/// (IEEE 1722-2016 Clause 4.4.4.7).
enum class GrandmasterTransition : uint8_t
{
    unchanged,  ///< the same one again
    changed,    ///< another one, the stack's first, or one named after none or after this entity's own
    lost,       ///< none named, or none yet
    own,        ///< this entity's own clock, first named: its time base does not step
};

/// What an AVB interface's last unsolicited GET_AVB_INFO carried: the answer, and its propagation delay as known or
/// unknown (a measured 0 ns is known), the baseline the next is measured from (Milan v1.3 Table 5.20).
struct NotifiedAvbInfo
{
    nanoavb::AvbInfo info{};
    std::optional<uint32_t> propagation_delay_ns{};
};

/// How AvbEntityHost::entity_state_string() reads an entity on more than one AVB interface.
enum class EntityStateRule : uint8_t
{
    furthest,     ///< the state of the interface that has come furthest: Ready while any interface is
    every_ready,  ///< Ready while every interface is, Partial while only some are Ready, else the furthest
};

/// The shared AVB entity control plane: state machines + NanoAvbComponents + net
/// handlers + lifecycle. Owned by a concrete entity (composition). Non-copyable and
/// non-movable (NanoAvbComponents pins itself), so build it in place in the entity's
/// constructor init list.
class AvbEntityHost
{
  public:
    using TimePoint = sm::TimePoint;

    /// @param model               the AEM entity model (from a blob or hand-built).
    /// @param adp_config          ADP advertiser identity/capabilities.
    /// @param talker_max_streams  number of STREAM_OUTPUT (talker) streams.
    /// @param talker_max_listeners max listeners per talker stream.
    /// @param listener_max_streams number of STREAM_INPUT (listener) streams.
    AvbEntityHost(
        nanoavb::EntityModel model,
        nanoavb::AdpAdvertiserConfig adp_config,
        size_t talker_max_streams,
        size_t talker_max_listeners,
        size_t listener_max_streams);

    /// Symbol-aware construction. The host serves descriptors and resolves their
    /// well-known **symbols** through a caller-built @p handler (typically a
    /// DescriptorStorageHandler subclass that serves the entity's .aem blob and
    /// patches dynamic fields) instead of a parsed model. Enables symbol_of() /
    /// descriptor_for_symbol() / get_descriptor(). The host neither owns nor
    /// copies the handler: it must outlive the host (declare it before the host).
    /// @param handler  the entity's descriptor/command handler.
    AvbEntityHost(
        nanoavb::AemEntityHandler& handler,
        nanoavb::AdpAdvertiserConfig adp_config,
        size_t talker_max_streams,
        size_t talker_max_listeners,
        size_t listener_max_streams);

    AvbEntityHost(AvbEntityHost const&) = delete;
    auto operator=(AvbEntityHost const&) -> AvbEntityHost& = delete;
    AvbEntityHost(AvbEntityHost&&) = delete;
    auto operator=(AvbEntityHost&&) -> AvbEntityHost& = delete;
    ~AvbEntityHost();

    // --- Lifecycle -------------------------------------------------------------

    /// Bring up the control plane on @p interface_name: create the net handlers, add
    /// them to @p reactor, wire the (generic) state-machine callbacks, and mark the
    /// host running. Call this first from the entity's start(), then attach stream
    /// behavior + the data plane. Idempotent guard: fails if already running.
    [[nodiscard]] auto start_control_plane(net::MessageReactor& reactor, std::string_view interface_name, TimePoint now) -> Status;

#if STATUSBAR_HAS_DEPRECATED_API()
    /// The same for a caller that was told no time: the start time is then the epoch, however
    /// late the times of the calls that follow are.
    STATUSBAR_DEPRECATED("use start_control_plane(reactor, interface_name, now)")
    [[nodiscard]] auto start_control_plane(net::MessageReactor& reactor, std::string_view const interface_name) -> Status
    {
        return start_control_plane(reactor, interface_name, TimePoint{});
    }
#endif

    /// Run the control plane on one more AVB interface too, network interface
    /// @p interface_name, the next index: before start_control_plane(), which
    /// brings up interface 0 on the name it is given and each one added here
    /// on its own. Each interface is its own gPTP end station with its own
    /// ADP, MVRP and MSRP, Ready on its own (Milan v1.3 8.3.4); the AECP and
    /// ACMP of the entity are routed between them
    /// (NanoAvbComponents::add_avb_interface). Errors: already_connected while
    /// running, result_out_of_range past nanoavb::MAX_AVB_INTERFACES.
    [[nodiscard]] auto add_avb_interface(std::string_view interface_name) -> StatusValue<uint16_t>;

    /// The AVB interfaces the control plane runs on: 1 until add_avb_interface().
    [[nodiscard]] auto avb_interface_count() const noexcept -> size_t { return run_count_; }

    /// Withdraw the MSRP reservations and the MVRP VID with their Leaves sent
    /// at once, stop ADP advertising and release the net handlers. The entity
    /// should tear down its own data plane (sockets, workers) around this
    /// call. Fails if not running.
    [[nodiscard]] auto stop_control_plane(TimePoint now) -> Status;

    [[nodiscard]] auto is_running() const noexcept -> bool { return running_; }

    /// The latest time the control plane was told: start_control_plane()'s, then each tick of its
    /// handlers. It serves one caller, a destructor that finds the entity still running: nobody
    /// can tell a destructor the time and it reads no clock, so it stops the entity at this one.
    /// An owner that has the time calls stop(now) itself.
    [[nodiscard]] auto last_told() const noexcept -> TimePoint;

    /// Drive this entity's OWN identify control (front-panel button, GPIO,
    /// software trigger): applies the value as a controller's SET_CONTROL would
    /// and multicasts the unsolicited IDENTIFY notification. Call from the
    /// entity's event loop. Returns false when the model has no identify
    /// control (or the value was refused).
    auto set_local_identify(bool const on) -> bool
    {
        return components_.aem_handler.set_local_identify(on) == nanoavb::AEM_STATUS_SUCCESS;
    }

    // --- Event handlers (forward the entity's events into the SM stack) --------
    // Each is of AVB interface @p avb_interface (below avb_interface_count());
    // the forms without one are interface 0's. An interface's on_gptp_announce is ignored
    // when it is told from its start: its told grandmaster is the lock (tell_gptp_from_start).
    void on_link_up(uint16_t avb_interface, TimePoint time);
    void on_link_down(uint16_t avb_interface, TimePoint time);
    void on_gptp_announce(uint16_t avb_interface, TimePoint time, bool has_grandmaster);
    void on_timeout(uint16_t avb_interface, TimePoint time);
    void on_link_up(TimePoint const time) { on_link_up(0, time); }
    void on_link_down(TimePoint const time) { on_link_down(0, time); }
    void on_gptp_announce(TimePoint const time, bool const has_grandmaster) { on_gptp_announce(0, time, has_grandmaster); }
    void on_timeout(TimePoint const time) { on_timeout(0, time); }

    /// Whether the Link Up holds the first ENTITY_AVAILABLE for release_adp().
    /// A kit acquiring its talker addresses through MAAP sets it while the
    /// block is being probed: an ENTITY_AVAILABLE sent before the block is
    /// defended has a Milan listener probe at once, be told
    /// TALKER_DEST_MAC_FAIL (IEEE 1722.1-2021 Table 8-3) and sit out its
    /// retry timer, seconds a held ENTITY_AVAILABLE costs nobody. ADP starts at
    /// the Link Up all the same (NanoAvbAdpAdvertiser::hold()), so Milan's
    /// TMR_DELAY runs alongside the probing: the ENTITY_AVAILABLE goes at the
    /// later of its end and release_adp(). A Link Down cancels what is owed;
    /// the next Link Up asks again. Off by default: static addresses, or a
    /// MAAP set-up that fell back to them, hold nothing. The advertiser ends
    /// a hold by itself after nanoavb::ADP_HOLD_LIMIT, so a block that is
    /// never defended does not keep the entity from being discovered; the
    /// release_adp() that comes after that changes nothing.
    /// Each AVB interface holds its own (@p avb_interface); the form without one is interface 0's.
    void hold_adp(uint16_t const avb_interface, bool const on) noexcept { run(avb_interface).adp_held = on; }
    void hold_adp(bool const on) noexcept { hold_adp(0, on); }

    /// The talker addresses are defended: release the ENTITY_AVAILABLE a Link
    /// Up left owed (at once if its TMR_DELAY has ended, else at its end).
    /// Nothing otherwise, so it is safe on every re-defend.
    void release_adp(uint16_t avb_interface, TimePoint time);
    void release_adp(TimePoint const time) { release_adp(0, time); }

    /// Whether a Link Up has left the first ENTITY_AVAILABLE held for release_adp().
    [[nodiscard]] auto adp_owed(uint16_t const avb_interface = 0) const noexcept -> bool { return run(avb_interface).adp_owed; }

    /// gPTP grandmaster @p grandmaster found by the Announce handler: the grandmaster in force unless
    /// a gPTP stack (tell_gptp) or a mirrored device names it. Reactor thread.
    void notify_grandmaster_changed(gptp::ClockIdentity const& grandmaster);
    /// The grandmaster was lost (no Announce within the receipt timeout): a grandmaster-capable
    /// entity is its own grandmaster in force from now; GET_AVB_INFO and ADP name none on one that
    /// is not. Reactor thread.
    void notify_grandmaster_lost();
    /// Whether a gPTP stack (tell_gptp) or a mirrored device, not the Announces, gives the grandmaster.
    [[nodiscard]] auto follows_parent_grandmaster() const noexcept -> bool { return grandmaster_from_parent_; }
    /// Whether this entity is the grandmaster in force: a grandmaster-capable one whose Announces timed
    /// out, or one whose own PTP instance's clock a gPTP stack names (tell_gptp).
    [[nodiscard]] auto own_grandmaster_in_force() const noexcept -> bool { return own_grandmaster_; }
    /// Told each transition of the grandmaster a gPTP stack or a mirrored device names, and `lost` when interface 0
    /// first follows a stack (tell_gptp, tell_gptp_from_start). Reactor thread.
    void set_on_grandmaster_transition(statusbar::sg14::inplace_function<void(GrandmasterTransition), 32> fn)
    {
        on_grandmaster_transition_ = std::move(fn);
    }
    /// The Announces' path trace changed: an unsolicited GET_AS_PATH (Milan
    /// v1.2 Table 5.22). Reactor thread.
    void notify_as_path_changed();

    /// The most CLOCK_DOMAINs whose LOCKED/UNLOCKED counters the kit keeps (AvbEntityKit::notify_clock_domain_locked).
    static constexpr uint16_t MAX_CLOCK_DOMAINS = 4;

    /// The clock identity AVB_INTERFACE 0 reports, once known.
    [[nodiscard]] auto own_clock_identity() const noexcept -> std::optional<ieee::Eui64> const& { return own_clock_identity_; }

    // --- State queries (of AVB interface @p avb_interface, 0 by default) -------
    [[nodiscard]] auto is_ready(uint16_t avb_interface = 0) const noexcept -> bool;
    /// SRP and streaming are up: Ready, or Degraded, where a lost grandmaster
    /// leaves the streams held over (Milan v1.3 Annex B.1) and stops nothing.
    /// A talker that moves VLAN or re-defends its addresses there advertises
    /// again.
    [[nodiscard]] auto streams_up(uint16_t avb_interface = 0) const noexcept -> bool;
    [[nodiscard]] auto state_string(uint16_t avb_interface = 0) const -> std::string_view;
    /// The entity's state: that of the AVB interface that has come furthest, Ready before Degraded
    /// before Init before Down before Start. Each interface is Ready on its own (Milan v1.3 8.3.4),
    /// so an entity on two networks that loses one is Ready while the other is, its streams there
    /// flowing. With EntityStateRule::every_ready it is Partial then (not a supervisor's Degraded, a
    /// held-over grandmaster loss), Ready only while every interface is. On one interface it is
    /// state_string().
    [[nodiscard]] auto entity_state_string() const -> std::string_view;
    /// How entity_state_string() reads several interfaces from now on: EntityStateRule::furthest by default.
    void set_entity_state_rule(EntityStateRule const rule) noexcept { entity_state_rule_ = rule; }
    /// The rule entity_state_string() reads by (set_entity_state_rule()).
    [[nodiscard]] auto entity_state_rule() const noexcept -> EntityStateRule { return entity_state_rule_; }

    // --- Control-plane access for the entity's stream wiring -------------------
    [[nodiscard]] auto components() noexcept -> nanoavb::NanoAvbComponents& { return components_; }
    [[nodiscard]] auto components() const noexcept -> nanoavb::NanoAvbComponents const& { return components_; }
    /// The net handlers of AVB interface @p avb_interface while the control plane is up; null otherwise.
    [[nodiscard]] auto net_handlers(uint16_t const avb_interface = 0) noexcept -> nanoavb::NanoAvbNetHandlers*
    {
        return run(avb_interface).net_handlers.get();
    }
    [[nodiscard]] auto net_handlers(uint16_t const avb_interface = 0) const noexcept -> nanoavb::NanoAvbNetHandlers const*
    {
        return run(avb_interface).net_handlers.get();
    }

    /// Kit phase 5b: persist the listener's bindings at @p path, for
    /// whichever ACMP listener the components run. One call from any kit
    /// entity's start path. Reactor thread only.
    ///
    /// IEEE 1722.1: loads any saved bindings as fast-connect goals (the ACMP
    /// listener's reactor tick then re-connects each remembered talker until
    /// it answers), leaving out one for a stream input the listener does
    /// not have, turns on sticky bindings (every successful connect is
    /// remembered; a controller DISCONNECT forgets it) and mirrors every
    /// goal change back to the file. Empty @p path disables.
    ///
    /// Milan v1.3: each saved binding starts its sink in PRB_W_AVAIL
    /// (5.5.3.6.2), and every bind and unbind is written to the file before
    /// the controller is answered (5.5.2.4). With an empty @p path the
    /// bindings are still kept, for as long as the process runs: nothing
    /// is written anywhere the configuration did not name.
    void enable_listener_binding_persistence(std::string path);

    /// Serve local ATDECC controllers on an AF_UNIX datagram socket at @p path with
    /// file mode @p mode. Call before start_control_plane(); empty disables. A socket
    /// that will not open is a warning: the entity still serves the network.
    void set_local_atdecc_socket(std::string path, int mode = 0660)
    {
        local_atdecc_socket_ = nanoavb::AtdeccLocalPort::Config{.path = std::move(path), .mode = mode};
    }
    /// The local ATDECC port while the control plane is up, or nullptr.
    [[nodiscard]] auto local_atdecc_port() noexcept -> nanoavb::AtdeccLocalPort*
    {
        return net_handlers() != nullptr ? net_handlers()->local_port() : nullptr;
    }

    /// Called after any Milan sink's binding parameters changed (a bind, an
    /// unbind, a started/stopped change), once they are saved where they are
    /// saved at all, and before the controller is answered. For what follows
    /// a binding beside its file: the kit's stopped state of each stream
    /// input. Reactor thread.
    void set_on_milan_bindings_changed(statusbar::sg14::inplace_function<void(), 64> fn)
    {
        on_milan_bindings_changed_ = std::move(fn);
    }

    // --- Logging -----------------------------------------------------------------
    //
    // The host owns two SPSC log channels, one per producer thread context:
    //   ctl   — the reactor/main thread (control plane: ACMP/MSRP/MAAP/identify,
    //           supervisor events, periodic status).
    //   media — the real-time media-timer thread. Deferred formatting makes
    //           logging from process_audio() safe (see statusbar/logging).
    // The entity's tool registers both with its LogCollector and drains them
    // from its main loop. Verbosity per channel at runtime; Debug lines under
    // --verbose is the tools' convention.

    /// Producer facade for reactor/main-thread code (single thread only).
    [[nodiscard]] auto ctl_log() noexcept -> logging::Logger { return ctl_log_channel_.logger(); }
    /// Producer facade for the RT media-timer thread (single thread only).
    [[nodiscard]] auto media_log() noexcept -> logging::Logger { return media_log_channel_.logger(); }

    [[nodiscard]] auto ctl_log_channel() noexcept -> logging::LogChannelBase& { return ctl_log_channel_; }
    [[nodiscard]] auto media_log_channel() noexcept -> logging::LogChannelBase& { return media_log_channel_; }

    /// Set both channels' verbosity (any thread).
    void set_log_verbosity(logging::LogLevel const v) noexcept
    {
        ctl_log_channel_.set_verbosity(v);
        media_log_channel_.set_verbosity(v);
    }

    // --- Symbol <-> descriptor lookups (symbol-aware construction only) ---------
    // These let entity command-handling code reference descriptors by the designer's
    // well-known symbol instead of the blob's (volatile) descriptor index. All return
    // empty/failure on the legacy parsed-model path (no backing storage).

    /// The backing descriptor blob, or nullptr on the legacy path.
    [[nodiscard]] auto descriptor_storage() const noexcept -> atdecc::aem::DescriptorStorage const*
    {
        return handler_ != nullptr ? handler_->descriptor_storage() : nullptr;
    }

    /// Forward: the well-known symbol assigned to descriptor (@p type, @p index) in
    /// configuration @p config, or nullopt if none / no storage.
    [[nodiscard]] auto symbol_of(uint16_t type, uint16_t index, uint16_t config = 0) const noexcept -> std::optional<uint32_t>
    {
        auto const* store = descriptor_storage();
        if (store == nullptr) {
            return std::nullopt;
        }
        auto r = store->get_symbol(config, type, index);
        return r ? std::optional<uint32_t>{*r} : std::nullopt;
    }

    /// Reverse: the descriptor (config/type/index) carrying @p symbol, or failure.
    [[nodiscard]] auto descriptor_for_symbol(uint32_t symbol) const noexcept
        -> StatusValue<atdecc::aem::DescriptorStorageSymbolEntry>
    {
        auto const* store = descriptor_storage();
        if (store == nullptr) {
            return failure(BufferError::invalid_offset);
        }
        return store->find_by_symbol(symbol);
    }

    /// The raw on-wire bytes of descriptor (@p type, @p index) -- the GET_DESCRIPTOR
    /// equivalent, e.g. to decode a CONTROL descriptor's value ranges. Failure if none.
    [[nodiscard]] auto get_descriptor(uint16_t type, uint16_t index, uint16_t config = 0) const noexcept
        -> StatusValue<std::span<uint8_t const>>
    {
        auto const* store = descriptor_storage();
        if (store == nullptr) {
            return failure(BufferError::invalid_offset);
        }
        return store->get_descriptor(config, type, index);
    }

    /// gPTP / MVRP status for the entity's print_state (the SM contexts are private).
    [[nodiscard]] auto gptp_locked(uint16_t const avb_interface = 0) const noexcept -> bool
    {
        return run(avb_interface).gptp_ctx.time_locked;
    }

    // --- AVB_INTERFACE and GET_AVB_INFO: the entity's gPTP state over 1722.1 --
    //
    // The host answers GET_AVB_INFO (IEEE 1722.1 7.4.40) for every entity and
    // keeps the AVB_INTERFACE descriptor's identity fields truthful (through
    // the handler's set_avb_interface_runtime). By default it reports what it
    // observes on the AVB wire: the grandmaster and domain of the gPTP
    // Announces, its own gPTP state machine, its link and SRP state, and the
    // NIC's MAC-derived clock identity. A proxy entity instead mirrors the
    // device it stands in for over 1722.1 (mirror_avb_info_from): that
    // device's AVB_INTERFACE descriptors and GET_AVB_INFO answers become the
    // proxy's own. Changes go out as unsolicited GET_AVB_INFO notifications
    // (7.5.2) and update the ADP grandmaster.

    /// Mirror @p target_entity_id's AVB interface state over 1722.1, sending
    /// as @p controller_entity_id (the entity's own id is fine). Call before
    /// start_control_plane(); the mirror joins the reactor with the control
    /// plane. Interface index N of the target maps to AVB_INTERFACE N here.
    void mirror_avb_info_from(
        ieee::Eui64 target_entity_id, ieee::Eui64 controller_entity_id, int64_t poll_interval_ns = 5'000'000'000);

    /// mirror_avb_info_from() with the time between polls of the target as the length of time it is.
    void mirror_avb_info_from(
        ieee::Eui64 const target_entity_id, ieee::Eui64 const controller_entity_id, realtime::Nanoseconds const poll_interval)
    {
        mirror_avb_info_from(target_entity_id, controller_entity_id, int64_t{poll_interval.count()});
    }

    /// Take AVB interface @p avb_interface's grandmaster (0 by default) from ptp4l, this host's gPTP
    /// instance on that interface, over its management socket (@p config), not from the gPTP Announces
    /// on the wire: ADP's gptp_grandmaster_id, GET_AVB_INFO and AS_PATH, and the grandmaster change
    /// counts then follow what ptp4l follows (followed_grandmaster), with @p config's domain. Each
    /// interface is its own gPTP end station with its own ptp4l (Milan v1.3 8.3.4), so each takes its
    /// own socket; an interface given none keeps the Announces. Call before start_control_plane(); the
    /// client joins the reactor with the control plane. Where it cannot be made (off Linux) the
    /// Announces' grandmaster stays in use. An interface past nanoavb::MAX_AVB_INTERFACES is ignored.
    ///
    /// This and the three below are a ptp4l build's (STATUSBAR_GPTP_SOURCE=ptp4l, the default): a build
    /// that is told its gPTP facts (told) declares them and has none of them.
    void follow_ptp4l_grandmaster(ptpclient::PtpManagementConfig config, uint16_t avb_interface = 0);

    /// The ptp4l management socket AVB interface @p avb_interface takes its grandmaster from
    /// (follow_ptp4l_grandmaster); nullopt for one that keeps the Announces.
    [[nodiscard]] auto ptp4l_socket(uint16_t avb_interface) const -> std::optional<std::string>;
    /// Take AVB interface @p avb_interface's ptp4l's @p state at @p now_ns: the grandmaster it puts in
    /// force, and its port's link delay and asCapable for GET_AVB_INFO. Its management client calls this;
    /// an interface follow_ptp4l_grandmaster() was not called for takes nothing. Reactor thread.
    void on_ptp4l_state(uint16_t avb_interface, int64_t now_ns, ptpclient::PtpManagementState const& state);
    /// AVB interface @p avb_interface's ptp4l management client's state while it is attached, nullptr
    /// otherwise. Reactor thread.
    [[nodiscard]] auto ptp4l_state(uint16_t avb_interface = 0) const noexcept -> ptpclient::PtpManagementState const*;

    /// Tell AVB interface @p avb_interface's gPTP facts at @p now_ns, from the gPTP stack this entity
    /// runs beside (Zephyr's, say): the grandmaster it follows, put in force in place of the Announces'
    /// for ADP, GET_AVB_INFO and AS_PATH; its port's link delay and asCapable for GET_AVB_INFO; and
    /// its own PTP instance for the AVB_INTERFACE descriptor (nullopt while unknown). Every build has
    /// it; a told build (STATUSBAR_GPTP_SOURCE=told) has nothing else to learn them by. An interface
    /// with no control plane running, or past nanoavb::MAX_AVB_INTERFACES, takes nothing. Reactor thread.
    ///
    /// The path is @p grandmaster's path_trace where the stack keeps one. An interface told from its start
    /// (tell_gptp_from_start) goes further: see there.
    void tell_gptp(
        uint16_t avb_interface,
        int64_t now_ns,
        nanoavb::FollowedGrandmaster const& grandmaster,
        GptpLink const& link,
        std::optional<GptpInstance> const& instance);
    /// AVB interface @p avb_interface's facts are told (tell_gptp) from its start: every start_control_plane()
    /// puts it on the stack's grandmaster before any Announce is read, none in force until the stack tells
    /// one, and the stack's facts stand over its ptp4l client's. Its lock follows the told grandmaster at
    /// once (not on_gptp_announce), and GET_AVB_INFO and ADP report the told grandmaster's domain. Interface
    /// 0's told grandmaster is the entity's: GPTP_GM_CHANGED counts each new one, AVTP tu follows it, it is
    /// this entity's own when it is the told instance's clock, and none told is none (no own-clock fallback,
    /// Milan v1.3 Section 4.2.6.2.1). Off by default; an interface past nanoavb::MAX_AVB_INTERFACES is ignored.
    /// Before start_control_plane(); safe to call twice.
    void tell_gptp_from_start(uint16_t avb_interface = 0);

    /// The entity whose AVB interface state is mirrored, if any.
    [[nodiscard]] auto mirror_target() const noexcept -> std::optional<ieee::Eui64>;

    /// The time between polls of the mirrored entity, if one is mirrored.
    [[nodiscard]] auto mirror_poll_interval() const noexcept -> std::optional<realtime::Nanoseconds>
    {
        return mirror_config_.has_value() ? std::optional{realtime::Nanoseconds{mirror_config_->poll_interval_ns}} : std::nullopt;
    }

    /// The GET_AVB_INFO answer for AVB_INTERFACE @p index: what controllers see.
    [[nodiscard]] auto avb_info(uint16_t index = 0) const -> nanoavb::AvbInfo;

    /// The GET_AS_PATH answer for AVB_INTERFACE @p index (IEEE 1722.1-2021 Clause 7.4.41): the
    /// gPTP Announces' path trace, then the clock identity the interface's descriptor reports
    /// (compose_as_path); empty without a grandmaster or before start_control_plane(). False
    /// for an interface the model lacks. Reactor thread.
    [[nodiscard]] auto as_path(uint16_t index, nanoavb::AsPath& path) const -> bool;

    /// The propagation delay (ns) AVB interface @p avb_interface reports in the observed (non-mirrored)
    /// state, for an owner that measures it itself (the gPTP port's neighborPropDelay); it stands before
    /// the one the interface's ptp4l tells (follow_ptp4l_grandmaster with a port_interface). Controllers
    /// are notified when it has moved LINK_DELAY_NOTIFY_NS or more from what they last heard (Milan v1.3
    /// Table 5.20). Reactor thread.
    void set_propagation_delay_ns(uint32_t ns, uint16_t avb_interface = 0);
    /// The gPTP stack's asCapable for this port (IEEE 802.1AS-2020 Clause 10.2.5.1): GET_AVB_INFO's
    /// AS_CAPABLE (IEEE 1722.1-2021 Clause 7.4.40.2) follows it, not the entity's gPTP lock; nullopt
    /// returns to the entity's own state. Never while the link is down. Reactor thread.
    void notify_port_as_capable(std::optional<bool> as_capable);
    /// Notify GET_AVB_INFO of interface @p i asynchronously (Milan v1.3 Table 5.20) when a listed field differs
    /// from the last notification's (the delay by LINK_DELAY_NOTIFY_NS), interface 0's with ADP's grandmaster;
    /// e.g. after the SR class Domain moved.
    void refresh_avb_info(uint16_t i = 0);

    /// Whether this end declares @p vlan_id over MVRP.
    [[nodiscard]] auto mvrp_declares(uint16_t const vlan_id) const noexcept -> bool
    {
        return components_.mvrp_handler.declares_vlan(vlan_id);
    }

    /// Whether the peer (the bridge) declares @p vlan_id to us over MVRP: our Registrar is IN.
    [[nodiscard]] auto mvrp_peer_declares(uint16_t const vlan_id) const noexcept -> bool
    {
        return components_.mvrp_handler.peer_declares_vlan(vlan_id);
    }

    /// Declare @p vlan_id over MVRP on @p avb_interface (MvrpHandler::register_vlan). A VLAN that is
    /// not declared is logged: the bridge keeps the port out of it, and the streams on it are dropped.
    /// One there was no record for is logged as waiting, and the handler declares it when a record
    /// is free. Reactor thread.
    void register_vlan(uint16_t avb_interface, uint16_t vlan_id, TimePoint now);

    // --- Typed stream hooks (the stream-specific bits of the SM wiring) ---------

    /// Called when MSRP enters the advertise state, AFTER the host has declared the
    /// SR class domain for you. Declare your talker reservations here (one
    /// talker_advertise per STREAM_OUTPUT). Stream-set-specific, so the entity supplies it.
    void set_advertise_streams(statusbar::sg14::inplace_function<void(TimePoint), 64> fn) { advertise_streams_ = std::move(fn); }

    /// Called when MSRP withdraws: withdraw the reservations declared above.
    void set_withdraw_streams(statusbar::sg14::inplace_function<void(TimePoint), 64> fn) { withdraw_streams_ = std::move(fn); }

    /// The hooks above for an entity on several AVB interfaces: told which
    /// interface's MSRP advertises or withdraws, so the entity declares (or
    /// withdraws) the streams on that interface, through components().msrp(i).
    /// Set, they are called in place of the two above for every interface;
    /// unset, the two above are called for interface 0.
    using InterfaceStreamsFn = statusbar::sg14::inplace_function<void(uint16_t avb_interface, TimePoint), 64>;
    void set_advertise_streams_on(InterfaceStreamsFn fn) { advertise_streams_on_ = std::move(fn); }
    void set_withdraw_streams_on(InterfaceStreamsFn fn) { withdraw_streams_on_ = std::move(fn); }

    /// Called for every MSRP Listener Ready register/leave on one of our talker
    /// streams, told the time of the receive or tick that fired it (after the host drives
    /// the talker SM + logs the gate debug). Wire it to TalkerGate::note_listener_ready.
    void set_on_listener_ready(statusbar::sg14::inplace_function<void(nanoavb::StreamId const&, bool, TimePoint), 64> fn)
    {
        on_listener_ready_ = std::move(fn);
    }

    /// What the host holds, the components' protocols among it (MemoryMap).
    void map_memory(nanoavb::MemoryMap& map, std::string_view at) const;
    /// map_memory()'s parts kept for each AVB interface, the control plane start() makes among them.
    void map_interfaces(nanoavb::MemoryMap& map, std::string_view at) const;

  private:
    /// Scan configuration 0's CONTROL descriptors for the standard IDENTIFY
    /// control_type and, when found, mirror its index into the AEM handler
    /// (SET_CONTROL on it additionally notifies the IDENTIFY multicast) and the
    /// ADP advertiser (identify_control_index + the
    /// AEM_IDENTIFY_CONTROL_INDEX_VALID capability). Symbol-aware path only —
    /// no-op without a descriptor storage.
    ///
    /// Identify customization points for entities:
    ///  - INBOUND indicator (a controller identified us): replace the default
    ///    journal log via components().aem_handler.set_identify_changed(fn) —
    ///    e.g. blink a real LED. The callback also fires for local triggers.
    ///  - OUTBOUND trigger (front-panel button / GPIO): call
    ///    set_local_identify(on) from the entity's event loop; it applies the
    ///    control and multicasts the unsolicited IDENTIFY notification.
    void wire_identify_control();

    // AVB_INTERFACE / GET_AVB_INFO plumbing (see mirror_avb_info_from).
    void wire_avb_info();
    /// This entity's own GET_AVB_INFO answer, when no mirrored device's
    /// stands in for it: link and gPTP state, and one MSRP mapping per
    /// declared SR class.
    [[nodiscard]] auto own_avb_info(uint16_t i) const -> nanoavb::AvbInfo;
    /// gPTP on, AVTP_DOWN valid, and AVTP_DOWN itself while the link is down.
    [[nodiscard]] auto own_avb_flags(uint16_t i) const -> uint8_t;
    void add_srp_mapping(uint16_t i, nanoavb::AvbInfo& info) const;
    void add_gptp_state(uint16_t i, nanoavb::AvbInfo& info) const;
    /// The clock identity AVB_INTERFACE @p index reports (READ_DESCRIPTOR), nullopt when unset or unknown.
    [[nodiscard]] auto interface_clock_identity(uint16_t index) const -> std::optional<ieee::Eui64>;
    void attach_mirror(net::MessageReactor& reactor);
    /// The mirror's ATDECC port on interface 0, its updates wired; null (logged) if it cannot open.
    [[nodiscard]] auto open_mirror_port() -> std::unique_ptr<AvbInfoMirrorPort>;
    /// Each interface's gPTP source onto @p reactor: in a ptp4l build its management client, where
    /// follow_ptp4l_grandmaster() asked for one; nothing in a told build.
    void attach_gptp_source(net::MessageReactor& reactor);
    /// attach_gptp_source() for AVB interface @p avb_interface.
    void attach_gptp_source_on(uint16_t avb_interface, net::MessageReactor& reactor);
    /// Stop the gPTP sources telling this host anything; the reactor drops them.
    void detach_gptp_source() noexcept;
    /// AVB interface @p avb_interface's net handlers, for tell_gptp(), with the stack's grandmaster put
    /// in force in place of the Announces' the first time; nullptr for an interface with none.
    [[nodiscard]] auto told_handlers(uint16_t avb_interface) -> nanoavb::NanoAvbNetHandlers*;
    /// Whether AVB interface @p avb_interface was asked for a ptp4l client, has none attached, and is
    /// up. A ptp4l build's.
    [[nodiscard]] auto wants_ptp4l_port(uint16_t avb_interface) const -> bool;
    /// Record the link @p now of AVB interface @p avb_interface, and notify GET_AVB_INFO when controllers
    /// are owed it (refresh_avb_info).
    void follow_link(uint16_t avb_interface, GptpLink const& now);
    /// Whether GET_AVB_INFO @p now of interface @p i differs from the last notification's enough to send.
    [[nodiscard]] auto avb_info_owed(uint16_t i, NotifiedAvbInfo const& now) const -> bool;
    /// @p info notified for interface @p i, through its ADP's grandmaster and domain.
    void send_avb_info(uint16_t i, nanoavb::AvbInfo const& info);
    /// The link GET_AVB_INFO reports for AVB interface @p i: its ptp4l's, the delay an owner told before it.
    [[nodiscard]] auto reported_link(uint16_t i) const noexcept -> GptpLink;
    /// Whether AVB interface @p i is asCapable, its gPTP source's @p link given (GET_AVB_INFO).
    [[nodiscard]] auto as_capable(uint16_t i, GptpLink const& link) const -> bool;
    /// The grandmaster AVB interface @p i's own gPTP names, for GET_AVB_INFO of a further interface; zero for none.
    [[nodiscard]] auto interface_grandmaster(uint16_t i) const -> ieee::Eui64;
    /// GET_AVB_INFO's gPTP domain of AVB interface @p i: the one its stack last told (tell_gptp), else its last
    /// Announce's, else 0.
    [[nodiscard]] auto gptp_domain(uint16_t i) const -> uint8_t;
    /// follow_told_stack() for each interface told from its start (tell_gptp_from_start).
    void follow_told_stacks();
    /// AVB interface @p i follows the stack that tells its facts from now, on these net handlers: the Announce
    /// handler takes the stack's grandmaster, and on interface 0 told from its start the Announces' is dropped.
    void follow_told_stack(uint16_t i);
    /// The grandmaster a stack tells for AVB interface @p i, told from its start, at @p now_ns: its domain,
    /// interface 0's the entity's (follow_entity_grandmaster), and the interface's gPTP lock on it.
    void follow_told_grandmaster(
        uint16_t i, int64_t now_ns, nanoavb::FollowedGrandmaster const& grandmaster, std::optional<GptpInstance> const& instance);
    /// The entity's grandmaster as a stack tells it: @p grandmaster in force, this entity's own when it is @p instance's
    /// clock, or none.
    void follow_entity_grandmaster(gptp::ClockIdentity const& grandmaster, std::optional<GptpInstance> const& instance);
    /// Take what AVB interface @p avb_interface's ptp4l says of its own PTP instance; a change of it
    /// goes into the AVB_INTERFACE descriptors (apply_interface_runtime).
    void follow_instance(uint16_t avb_interface, std::optional<GptpInstance> const& now);
    void apply_interface_runtime();
    /// AVB_INTERFACE @p index's runtime fields: the NIC's identity from @p mac, its gPTP source's PTP instance over it,
    /// and a mirrored device's descriptor over both.
    [[nodiscard]] auto interface_runtime(uint16_t index, std::optional<ieee::Eui48> const& mac) const
        -> nanoavb::AvbInterfaceRuntime;
    void on_mirror_update(uint16_t index, atdecc::aem::DescriptorAvbInterface const* desc, nanoavb::AvbInfo const* info);
    /// @p grandmaster is in force.
    void notify_grandmaster_in_force(ieee::Eui64 const& grandmaster);
    /// The gPTP stack names @p grandmaster, this entity's own clock when @p own; the caller refreshes GET_AVB_INFO.
    void follow_parent_grandmaster(ieee::Eui64 const& grandmaster, bool own);
    /// The stack or mirrored device names no grandmaster now (a clientOnly stack naming its own clock):
    /// GET_AVB_INFO and ADP name none once refreshed, and the next is compared with the last named.
    void lose_parent_grandmaster();
    /// The gPTP state machine of AVB interface @p i told whether a grandmaster is in force at @p time.
    void drive_gptp_lock(uint16_t i, TimePoint time, bool has_grandmaster);
    /// The entity's grandmaster follows a gPTP stack from now: the Announce handler's is dropped, once.
    void drop_announced_grandmaster();
    /// The grandmaster in force, the Announces' and the told domains forgotten at a stop: none until the next
    /// start's source names one.
    void forget_grandmaster() noexcept;
    /// ADP's and an unsolicited GET_AVB_INFO's gPTP domain: the one interface 0's stack last told, the last
    /// Announce's while the Announces give the grandmaster, else what ADP carries.
    [[nodiscard]] auto reported_domain() const -> uint8_t;
    /// A gPTP stack report: it is followed from now, naming none (@p names_none) or this entity (@p own).
    void record_parent_report(bool names_none, bool own) noexcept;
    /// What the stack naming @p grandmaster (@p own) does to the grandmaster followed, before it is recorded.
    [[nodiscard]] auto parent_transition(ieee::Eui64 const& grandmaster, bool own) const -> GrandmasterTransition;
    /// on_grandmaster_transition_ told @p transition, if set.
    void notify_grandmaster_transition(GrandmasterTransition transition);
    /// GET_AVB_INFO's and ADP's gptp_grandmaster_id: the parent data set's (zero while it names none),
    /// else the Announces', else the entity's own clock when grandmaster-capable and its link is up, else zero.
    [[nodiscard]] auto reported_grandmaster() const -> ieee::Eui64;
    /// This entity's clock identity: the NIC's once the control plane has started, AVB_INTERFACE 0's
    /// authored one before.
    [[nodiscard]] auto own_clock() const -> ieee::Eui64;
    /// AVB_INTERFACE 0's descriptor into @p desc; false when the model has none.
    [[nodiscard]] auto interface_zero(atdecc::aem::DescriptorAvbInterface& desc) const -> bool;
    /// @p grandmaster in @p domain to AVB interface @p i's ADP, through nanoavb::report_grandmaster, when either
    /// differs from what it carries; else only the unsolicited GET_AVB_INFO (IEEE 1722.1-2021 Clause 7.5.2).
    void report_gptp_info(uint16_t i, tsn::ClockIdentity const& grandmaster, uint8_t domain);
    /// AVB_INTERFACE 0's priority1 is below 255 (IEEE 802.1AS-2020 Clause 8.6.2.1).
    [[nodiscard]] auto grandmaster_capable() const -> bool;

    /// stop_control_plane's first half: the MSRP reservations and the MVRP VID withdrawn with their
    /// Leaves sent at once, ENTITY_DEPARTING, then the supervisor back to Down.
    void withdraw_from_the_network(TimePoint now);
    /// Its second: the SRP senders dropped, the net handlers released, the
    /// mirror detached from them.
    void release_net_handlers();
    /// The net handlers of AVB interface @p i, on @p reactor, their callbacks wired.
    void install_interface(net::MessageReactor& reactor, uint16_t i);
    /// start_control_plane's parts, in order: the net handlers made and put on @p reactor; the
    /// callbacks wired to them (the ptp4l client with them); the host running on @p reactor.
    void install_net_handlers(net::MessageReactor& reactor);
    void wire_net_handlers(net::MessageReactor& reactor);
    /// AVB interface @p i's Announce handler told the host's own clock identity, its own Announces' sender:
    /// the interface's AVB_INTERFACE clock_identity, else the NIC's MAC-derived one.
    void set_announces_own_clock(uint16_t i);
    void join_reactor(net::MessageReactor& reactor, TimePoint now);
    /// AVB interface @p i's net handlers before they join the reactor: interface 0's local ATDECC port.
    void configure_net_handlers(uint16_t i);
    /// The net handlers' loggers: the local ATDECC socket's, the ATDECC handler's and MSRP's.
    void set_net_loggers(uint16_t i);
    /// The IEEE 1722.1 and the Milan halves of enable_listener_binding_persistence().
    void enable_fast_connect_persistence();
    void enable_milan_binding_persistence();
    void load_milan_bindings();
    void save_milan_bindings();
    /// A Milan sink's binding parameters changed: save them, tell the kit.
    void milan_bindings_changed();

    // Generic SM-callback wiring (no stream specifics): split by SM group.
    void wire_callbacks(uint16_t i);  // of AVB interface i
    void wire_supervisor_callbacks(uint16_t i);
    void wire_grandmaster_callbacks(uint16_t i);  ///< Degraded and its end: reported, nothing stopped or restarted
    void wire_gptp_callbacks(uint16_t i);
    void wire_mvrp_callbacks(uint16_t i);
    void wire_srp_callbacks(uint16_t i);  ///< MSRP talker SM drive + the talker-listener bridge (uses the hooks)
    void wire_msrp_talker_callbacks(uint16_t i);
    void wire_talker_listener_bridge(uint16_t i);  ///< MSRP Listener Ready on our talker streams -> talker SM + the hook
    /// The Debug line of why the talker gate of a stream on interface @p i decided as it did.
    void log_listener_permit(uint16_t i, nanoavb::StreamId const& stream_id);

    logging::LogChannel<256> ctl_log_channel_{logging::lit("ctl")};
    logging::LogChannel<64> media_log_channel_{logging::lit("media")};

    /// One AVB interface's run of the control plane (Milan v1.3 8.3.4: its own
    /// gPTP end station, Ready on its own): its network interface, its net
    /// handlers, its state machines and its ADP hold.
    struct InterfaceRun
    {
        std::string interface_name{};
        std::unique_ptr<nanoavb::NanoAvbNetHandlers> net_handlers{};
        nanoavb::gptp_sm::Context gptp_ctx{};
        nanoavb::msrp_talker_sm::Context msrp_talker_ctx{};
        nanoavb::mvrp_sm::Context mvrp_ctx{};
        nanoavb::supervisor_sm::Context supervisor_ctx{};
        nanoavb::supervisor_sm::Machine supervisor{};
        nanoavb::gptp_sm::Machine gptp{};
        nanoavb::mvrp_sm::Machine mvrp{};
        nanoavb::msrp_talker_sm::Machine msrp_talker{};
        bool adp_held{false};        ///< see hold_adp()
        bool adp_owed{false};        ///< a Link Up under the hold holds the first ENTITY_AVAILABLE for release_adp()
        bool gptp_wait_told{false};  ///< the gPTP lock timeout of this stay in Init has been logged
    };

    /// AVB interface @p avb_interface's run, below avb_interface_count().
    [[nodiscard]] auto run(uint16_t const avb_interface) noexcept -> InterfaceRun&
    {
        STATUSBAR_ASSERT(avb_interface < nanoavb::MAX_AVB_INTERFACES);
        return runs_.at(avb_interface);
    }
    [[nodiscard]] auto run(uint16_t const avb_interface) const noexcept -> InterfaceRun const&
    {
        STATUSBAR_ASSERT(avb_interface < nanoavb::MAX_AVB_INTERFACES);
        return runs_.at(avb_interface);
    }

    /// Symbol-aware path only: the caller's descriptor/command handler (not owned;
    /// it outlives the host by construction contract). Null on the legacy
    /// (parsed-EntityModel) construction path.
    nanoavb::AemEntityHandler* handler_{nullptr};

    nanoavb::NanoAvbComponents components_;
    std::array<InterfaceRun, nanoavb::MAX_AVB_INTERFACES> runs_{};
    size_t run_count_{1};

    statusbar::sg14::inplace_function<void(TimePoint), 64> advertise_streams_{};
    statusbar::sg14::inplace_function<void(TimePoint), 64> withdraw_streams_{};
    InterfaceStreamsFn advertise_streams_on_{};
    InterfaceStreamsFn withdraw_streams_on_{};
    statusbar::sg14::inplace_function<void(nanoavb::StreamId const&, bool, TimePoint), 64> on_listener_ready_{};
    statusbar::sg14::inplace_function<void(GrandmasterTransition), 32> on_grandmaster_transition_{};

    net::MessageReactor* reactor_{nullptr};  ///< set while the control plane is up
    std::optional<AvbInfoMirror::Config> mirror_config_{};
    AvbInfoMirrorPort* mirror_{nullptr};  ///< owned by the reactor once attached
    /// Each AVB interface's gPTP facts, as its source last told them.
    struct GptpFacts
    {
        GptpLink link{};                         ///< its port's link (GET_AVB_INFO answers with it)
        std::optional<GptpInstance> instance{};  ///< its own PTP instance
        bool told_by_stack{false};               ///< tell_gptp() has put its grandmaster in force
        bool from_start{false};                  ///< tell_gptp_from_start()
        std::optional<uint8_t> told_domain{};    ///< the domain of the grandmaster tell_gptp() last named
    };
    std::array<GptpFacts, nanoavb::MAX_AVB_INTERFACES> gptp_{};
    /// Each AVB interface's gPTP source: a ptp4l client in a ptp4l build (follow_ptp4l_grandmaster),
    /// nothing in a told build (avb_entity_gptp_source*.hpp).
    std::array<GptpSourceClient, nanoavb::MAX_AVB_INTERFACES> sources_{};
    /// Mirrored state per AVB_INTERFACE index (see mirror_avb_info_from).
    struct MirroredInterface
    {
        uint16_t index{0};
        std::optional<atdecc::aem::DescriptorAvbInterface> descriptor{};
        std::optional<nanoavb::AvbInfo> info{};
    };
    std::vector<MirroredInterface> mirrored_{};
    std::array<NotifiedAvbInfo, nanoavb::MAX_AVB_INTERFACES> notified_avb_info_{};  ///< what each last notification carried
    /// The clock identity AVB_INTERFACE 0 reports (apply_interface_runtime).
    std::optional<ieee::Eui64> own_clock_identity_{};

    std::optional<ieee::Eui64> grandmaster_in_force_{};   ///< none before the first
    std::optional<ieee::Eui64> announced_grandmaster_{};  ///< the Announces' while one is known (notify_grandmaster_*)
    bool grandmaster_from_parent_{false};                 ///< a gPTP stack or mirrored device names the grandmaster
    bool parent_names_none_{false};                       ///< lose_parent_grandmaster, until the next follow_parent_grandmaster
    bool own_grandmaster_{false};                         ///< this entity is the grandmaster in force (own_grandmaster_in_force)
    /// Each AVB interface's propagation delay as set_propagation_delay_ns() told it.
    std::array<std::optional<uint32_t>, nanoavb::MAX_AVB_INTERFACES> propagation_delay_told_ns_{};
    std::optional<bool> port_as_capable_{};                   ///< see notify_port_as_capable
    std::string listener_bindings_path_{};                    ///< see enable_listener_binding_persistence
    nanoavb::AtdeccLocalPort::Config local_atdecc_socket_{};  ///< see set_local_atdecc_socket
    statusbar::sg14::inplace_function<void(), 64> on_milan_bindings_changed_{};
    EntityStateRule entity_state_rule_{EntityStateRule::furthest};  ///< set_entity_state_rule()
    bool running_{false};
    TimePoint started_at_{};  ///< the time start_control_plane() was told; see last_told()

    // Each of AVB interface @p i:
    /// The ADP advertiser told the link is up: it advertises after TMR_DELAY (Milan v1.2 Section 5.6.3.5.3).
    void start_adp(uint16_t i, TimePoint time);
    /// start_adp() on a Link Up: held for the talker addresses when hold_adp() asked for it.
    void start_adp_under_hold(uint16_t i, TimePoint time);
    /// At Down: ADP pauses when the link went down, and stops (ENTITY_DEPARTING) when it is up (stop_all).
    void leave_adp(uint16_t i, TimePoint time);
    /// At Down: the gPTP, MVRP and MSRP state machines start again from the beginning.
    void reset_protocols(uint16_t i);
    /// At a Link Up: MSRP and MVRP forget the old registrations and declare again, and the
    /// configured Domain is declared (start_protocols).
    void restart_srp(uint16_t i, TimePoint time);
    /// The entity's hooks: declare or withdraw the streams of interface @p i.
    void advertise_streams(uint16_t i, TimePoint time);
    void withdraw_streams(uint16_t i, TimePoint time);
};

}  // namespace statusbar::avb_entity
