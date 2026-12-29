#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// ControllerTuiApp — ATDECC controller TUI presentation layer.
///
/// Subscribes to ControllerEvents from the business layer (ControllerSimple)
/// via handle_event() and maintains its own UI state. The TUI emits
/// ControllerActions via take_pending_actions() which the main loop
/// dispatches to the business layer via ControllerSimple::dispatch().
///
/// No direct coupling to the network layer — only shared model types.

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_model.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/tui/tui.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::atdecc_tools {

/// Interaction mode for the controller UI.
enum class ControllerMode
{
    Normal,                    ///< Browsing stream list
    SelectListener,            ///< Talker pending, waiting for listener selection
    DisconnectSelectListener,  ///< Talker pending for disconnect, waiting for listener
    EntityDetail,              ///< Browsing entity descriptors
    TextEntry,                 ///< Typing a name, a max transit time, a stream port or mappings on the status line
};

/// What a line being typed is for.
enum class TextEntryKind : uint8_t
{
    StreamName,      ///< The object name of a stream input or output (SET_NAME)
    EntityName,      ///< An entity's name (SET_NAME of the ENTITY descriptor, name 0)
    MaxTransitTime,  ///< A stream output's presentation time offset in nanoseconds (SET_MAX_TRANSIT_TIME)
    AudioMapPort,    ///< The index of the stream port whose audio map to read (GET_AUDIO_MAP)
    AddMappings,     ///< A stream port's index and the mappings to add to it (ADD_AUDIO_MAPPINGS)
    RemoveMappings,  ///< A stream port's index and the mappings to remove from it (REMOVE_AUDIO_MAPPINGS)
};

/// A line the user is typing: what it is for, whose it is, and the text so far.
struct TextEntry
{
    TextEntryKind kind{TextEntryKind::StreamName};
    StreamRequest request{};                      ///< the entity and descriptor the command will name
    std::string prompt;                           ///< shown before the text
    std::string text;                             ///< typed so far
    ControllerMode back{ControllerMode::Normal};  ///< the mode to return to
};

/// The columns a stream row has for its format, after a name of @p name_columns and the two
/// columns between the name and the format. None when the row, as narrow as the terminal makes
/// it, has no room for the name and those two.
[[nodiscard]] constexpr auto stream_row_format_columns(size_t const row_columns, size_t const name_columns) noexcept -> size_t
{
    constexpr size_t SEPARATOR_COLUMNS = 2;
    if ((name_columns > row_columns) || ((row_columns - name_columns) < SEPARATOR_COLUMNS)) {
        return 0;
    }
    return row_columns - name_columns - SEPARATOR_COLUMNS;
}

/// The map after map @p map_index of a stream port with @p number_of_maps of them, or nothing
/// when that was the last. Both numbers come from a GET_AUDIO_MAP answer, so the sum is formed
/// in 32 bits: the map after map 65535 is no map, and never map 0.
[[nodiscard]] constexpr auto map_after(uint16_t const map_index, uint16_t const number_of_maps) noexcept -> std::optional<uint16_t>
{
    uint32_t const next = uint32_t{map_index} + 1;
    return (next < number_of_maps) ? std::optional{static_cast<uint16_t>(next)} : std::nullopt;
}

/// Whether the map view takes a GET_AUDIO_MAP answer that says it is of map @p answered. A first
/// map is taken when a read of a first map is owed an answer. A later map is taken when it is the
/// one the view asked for of the port it shows. Any other answer is of a map nobody asked for, and
/// an entity that sends one is not read further.
/// @param first_reads_owed How many reads of a first map have been asked for and not yet answered.
/// @param asked_of_port The later map the view asked for of the answer's port; unset when the
///        view shows another port, or asked for no later map.
[[nodiscard]] constexpr auto map_answer_is_taken(
    uint16_t const answered, uint32_t const first_reads_owed, std::optional<uint16_t> const asked_of_port) noexcept -> bool
{
    if (answered == 0) {
        return first_reads_owed > 0;
    }
    return asked_of_port.has_value() && (*asked_of_port == answered);
}

/// Which pane currently has focus (cursor + key input).
enum class Focus : uint8_t
{
    Talkers,       ///< Left pane: talker stream sources
    Listeners,     ///< Middle pane: listener stream sinks
    Connections,   ///< Right pane: active connections
    EntityDetail,  ///< Right pane: entity descriptor detail
};

/// Kind of stream endpoint row.
enum class StreamRowKind : uint8_t
{
    Header,    ///< Entity name header (non-selectable)
    Talker,    ///< Talker stream source (selectable)
    Listener,  ///< Listener stream sink (selectable)
};

/// A single row in the stream list.
struct StreamRow
{
    StreamRowKind kind{StreamRowKind::Talker};
    ieee::Eui64 entity_id{};
    uint16_t stream_index{0};
    std::string entity_name;
    std::string stream_name;
    std::string format;
};

/// A stream's name and format as text on its row.
struct StreamRowText
{
    std::string name;
    std::string format;

    bool operator==(StreamRowText const&) const = default;
};

/// @p text cut to stand in @p columns columns: the name gets half of them at most, and the format
/// what the name and the two columns after it leave. With no name the format has all of them.
[[nodiscard]] auto fit_stream_row_text(StreamRowText text, size_t columns) -> StreamRowText;

/// What a stream's row is marked with.
struct StreamRowMarks
{
    bool cursor{false};   ///< the cursor is on it
    bool pending{false};  ///< it is the talker chosen for a connection
};

/// The line of the stream @p row, exactly @p width columns: its marks, T or L and its index, its
/// name and its format. Blank when @p width leaves no room after the index.
[[nodiscard]] auto format_stream_row(StreamRow const& row, StreamRowMarks marks, int width) -> std::string;

/// TUI presentation layer for the ATDECC controller.
class ControllerTuiApp
{
  public:
    explicit ControllerTuiApp(ControllerTuiLimits limits = {});

    /// The limits from now on: what is already listed stays.
    void set_limits(ControllerTuiLimits const& limits) { limits_ = limits; }

    /// Replace the entity list with a fresh snapshot. Rebuilds the flat
    /// stream row list (one row per talker source + one per listener sink).
    void update_entities(std::span<EntityDisplayInfo const> entities);

    /// Set the network interface name shown in the header.
    void set_interface_name(std::string_view name);

    /// Handle a controller event from the business layer.
    /// The event updates TUI state (connections, detail, status).
    void handle_event(ControllerEvent const& event);

    /// Set the status bar message directly (used for local-only messages
    /// like keybinding feedback).
    void set_status(std::string_view message);

    /// Handle a key press. Returns false when the user requests quit.
    auto handle_key(int key) -> bool;

    /// Render the full UI to the given terminal.
    void render(tui::TerminalTui& tui) const;

    // ---- state queries (for testing) ----

    [[nodiscard]] auto mode() const noexcept -> ControllerMode;
    [[nodiscard]] auto status_message() const noexcept -> std::string_view;
    [[nodiscard]] auto pending_request() const noexcept -> std::optional<StreamRequest>;
    [[nodiscard]] auto focus() const noexcept -> Focus;
    [[nodiscard]] auto talker_rows() const noexcept -> std::span<StreamRow const>;
    [[nodiscard]] auto listener_rows() const noexcept -> std::span<StreamRow const>;
    [[nodiscard]] auto talker_cursor() const noexcept -> size_t;
    [[nodiscard]] auto listener_cursor() const noexcept -> size_t;
    [[nodiscard]] auto connection_cursor() const noexcept -> size_t;
    [[nodiscard]] auto entity_detail() const noexcept -> EntityDetail const* { return entity_detail_ ? &*entity_detail_ : nullptr; }
    [[nodiscard]] auto detail_scroll() const noexcept -> size_t { return detail_scroll_; }
    [[nodiscard]] auto connection_count() const noexcept -> size_t { return connections_.size(); }
    /// Connections not listed because the list was full.
    [[nodiscard]] auto refused_connections() const noexcept -> uint64_t { return refused_connections_; }
    /// The line being typed, nullptr outside ControllerMode::TextEntry.
    [[nodiscard]] auto text_entry() const noexcept -> TextEntry const* { return entry_ ? &*entry_ : nullptr; }

    /// Returns true if state changed since last render, resets the flag.
    auto needs_render() noexcept -> bool;

    /// Force a full redraw on the next needs_render() call.
    void force_redraw() noexcept { dirty_ = true; }

    /// Drain and return the list of actions the app wants dispatched.
    [[nodiscard]] auto take_pending_actions() -> std::vector<ControllerAction>;

  private:
    // Event handlers (called by handle_event based on variant)
    void on_connection_added(ActiveConnection conn);
    void on_connection_removed(ieee::Eui64 const& listener_entity_id, uint16_t listener_unique_id);
    void on_entity_detail_ready(EntityDetail detail);
    /// What follows a command the entity took: a name set has its descriptor read again, an
    /// audio map read is shown, mappings added or removed have their port's map read again.
    void on_command_completed(CommandCompletedEvent const& event);
    /// A SET_NAME the entity took: its descriptor is read again, so the lists show the new name.
    void read_descriptor_again(CommandCompletedEvent const& event);
    /// A GET_AUDIO_MAP answer into the detail pane, one line a mapping: map 0 opens the view, a
    /// later map of the same port is added to it, and the map after it is asked for. An answer
    /// of a map that was not asked for is left out (map_answer_is_taken()).
    void show_audio_map(CommandCompletedEvent const& event);
    /// Whether the map view takes the answer @p header is of; a first map that is taken is no
    /// longer owed.
    [[nodiscard]] auto takes_map_answer(ieee::Eui64 const& entity, atdecc::aem::AemAudioMapResponseHeader const& header) -> bool;
    /// Whether the map view shows stream port (@p port_type, @p port_index) of @p entity.
    [[nodiscard]] auto shows_map_of(ieee::Eui64 const& entity, uint16_t port_type, uint16_t port_index) const noexcept -> bool;
    /// Count @p action as a read whose answer the map view will take, when it is a read of a first map.
    void owe_first_map_answer(ControllerAction const& action) noexcept;
    /// Make the detail pane the map view of the port @p header names, unless it is that already
    /// and @p header is of a later map than the first.
    void open_map_view(ieee::Eui64 const& entity, atdecc::aem::AemAudioMapResponseHeader const& header);
    /// The mappings one GET_AUDIO_MAP answer carries, as lines of the map view; "(no mapping)" after the last map of a port with none.
    /// Whether the audio map on show has as many mappings as are listed.
    [[nodiscard]] auto map_view_is_full() const noexcept -> bool;
    void add_map_lines(atdecc::aem::AemAudioMapResponseHeader const& header, std::span<uint8_t const> mappings);
    /// GET_AUDIO_MAP of the map after the one @p header is of, when the port has one. The view
    /// then takes that map and no other.
    void ask_for_next_map(ieee::Eui64 const& entity, atdecc::aem::AemAudioMapResponseHeader const& header);
    /// An ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS the entity took: its port's map is read again.
    void read_audio_map_again(CommandCompletedEvent const& event);
    /// The name of entity @p id as the stream lists have it; its ID in text when they have none.
    [[nodiscard]] auto entity_name_of(ieee::Eui64 const& id) const -> std::string;

    // Detail / selection helpers
    void set_entity_detail(EntityDetail detail);
    void clear_entity_detail();

    // Key handlers
    void cursor_up();
    void cursor_down();
    void focus_left();
    void focus_right();
    void begin_connect();
    void begin_disconnect();
    void confirm_selection();
    /// The talker source row under the cursor, where a connect or a disconnect
    /// starts. nullptr, with the status line saying why, when the talker pane
    /// does not have the focus or the cursor is on no talker source; @p what
    /// names the action in that line.
    [[nodiscard]] auto talker_row_to_start(std::string_view what) -> StreamRow const*;
    /// Start a request at @p talker and move to the listener pane in @p mode
    /// to pick the sink.
    void select_listener_for(StreamRow const& talker, ControllerMode mode);
    /// Queue the connect or the disconnect the selection describes and go
    /// back to the talker pane.
    void submit_pending_selection();
    void cancel_selection();
    /// The stream rows an entity that says it has @p streams gets.
    [[nodiscard]] auto rows_of(uint16_t streams) const -> size_t;
    void rebuild_rows(std::span<EntityDisplayInfo const> entities);
    void disconnect_selected_connection();

    auto handle_key_normal(int key) -> bool;
    void handle_key_select_listener(int key);
    void handle_key_entity_detail(int key);
    void trigger_refresh();
    void open_entity_detail();
    void identify_from_cursor();
    /// The stream row under the cursor of the talker or the listener pane,
    /// whichever has the focus. nullptr when neither has it, or the cursor is
    /// past the rows or on an entity's header row.
    [[nodiscard]] auto focused_row() const noexcept -> StreamRow const*;
    /// Queue an action of @p kind that names only an entity.
    void push_entity_action(ControllerActionKind kind, ieee::Eui64 const& entity_id);
    void identify_current_entity();
    void stream_control(bool start);
    // Text entry: a name or a max transit time typed on the status line
    /// The stream row under the cursor of the talker or listener pane; nullptr on a header or in another pane.
    [[nodiscard]] auto row_under_cursor() const noexcept -> StreamRow const*;
    void begin_rename_stream();
    void begin_rename_entity();
    void begin_max_transit_time();
    /// m, + and -: the audio map of a stream port of the entity under the cursor, an input port
    /// in the listener pane and an output port in the talker pane.
    void begin_audio_map(TextEntryKind kind);
    void begin_text_entry(TextEntryKind kind, StreamRequest const& request, std::string prompt);
    void handle_key_text_entry(int key);
    /// Whether the line being typed takes @p key: digits for a time, any printable octet for a name, up to its length.
    [[nodiscard]] auto text_entry_takes(int key) const noexcept -> bool;
    void erase_last_character();
    void confirm_text_entry();
    void end_text_entry(std::string status);
    /// The prompt and the text typed so far onto the status line.
    void show_text_entry();
    /// The action the finished line asks for; nullopt for a time that is not a number, a port
    /// that is no index, or mappings that are not a list of them.
    [[nodiscard]] auto text_entry_action() const -> std::optional<ControllerAction>;
    /// text_entry_action() of a name or a max transit time.
    [[nodiscard]] auto name_or_time_entry_action() const -> std::optional<ControllerAction>;
    /// text_entry_action() of a stream port to read, or of a port and mappings: "<port> <mappings>".
    [[nodiscard]] auto audio_map_entry_action() const -> std::optional<ControllerAction>;
    /// What the status line says once the finished line is sent.
    [[nodiscard]] auto sending_status() const -> std::string;

    void connection_cursor_up();
    void connection_cursor_down();
    void try_focus_connections();

    // Rendering helpers
    void render_normal_layout(tui::TerminalTui& tui) const;
    void render_entity_detail_layout(tui::TerminalTui& tui) const;
    void render_header(tui::TerminalTui& tui, int talker_width, int listener_width, int conn_width) const;
    void render_lists(tui::TerminalTui& tui, int talker_width, int listener_width, int conn_width) const;
    void render_footer(tui::TerminalTui& tui) const;
    [[nodiscard]] auto build_action_bar() const -> std::string;
    [[nodiscard]] auto build_normal_action_bar() const -> std::string;

    void render_talker_cell(tui::TerminalTui& tui, size_t row_abs_idx, int width) const;
    void render_listener_cell(tui::TerminalTui& tui, size_t row_abs_idx, int width) const;
    void render_connection_cell(tui::TerminalTui& tui, size_t row_abs_idx, int width) const;
    [[nodiscard]] auto is_pending_talker_row(StreamRow const& r) const noexcept -> bool;

    ControllerTuiLimits limits_;
    std::vector<ControllerAction> pending_actions_;
    std::vector<StreamRow> talker_rows_;
    std::vector<StreamRow> listener_rows_;
    std::string interface_name_;
    std::string status_{"Ready"};
    ControllerMode mode_{ControllerMode::Normal};
    Focus focus_{Focus::Talkers};
    size_t talker_cursor_{0};
    size_t listener_cursor_{0};
    size_t connection_cursor_{0};
    std::optional<StreamRequest> pending_;
    std::vector<ActiveConnection> connections_;
    uint64_t refused_connections_{0};
    std::optional<EntityDetail> entity_detail_;
    std::optional<TextEntry> entry_;
    /// The stream port whose audio map the detail pane shows; unset while it shows descriptors.
    struct ShownMap
    {
        ieee::Eui64 entity_id{};
        uint16_t port_type{0};
        uint16_t port_index{0};
        /// Mappings listed so far: 65535 maps of one answer's worth each are far inside 32 bits.
        uint32_t mappings{0};
        /// The later map the view asked for and has not been answered; unset when it asked for none.
        std::optional<uint16_t> asked_map;
    };
    std::optional<ShownMap> shown_map_;
    /// Reads of a first map asked for and not yet answered.
    uint32_t first_map_reads_{0};
    /// The status that arrived while a line was being typed: shown again when the entry ends.
    std::string status_behind_entry_;
    size_t detail_scroll_{0};
    bool dirty_{true};
};

}  // namespace statusbar::atdecc_tools
