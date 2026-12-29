// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for ControllerTuiApp TUI state machine (three-pane layout)

#include "statusbar/atdecc_tools/atdecc_controller_tui.hpp"

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/tui/tui.hpp"

#include <unistd.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc_tools;
using namespace statusbar::ieee;
using namespace statusbar::tui;

// ---------------------------------------------------------------------------
// Test helpers
// ---------------------------------------------------------------------------

/// Test helper — counts occurrences of each action kind in a drained queue.
struct ActionCounts
{
    int discover_count{0};
    std::optional<StreamRequest> last_connect;
    std::optional<StreamRequest> last_disconnect;
};

auto count_actions(std::vector<ControllerAction> const& actions) -> ActionCounts
{
    ActionCounts c{};
    for (auto const& a : actions) {
        switch (a.kind) {
            case ControllerActionKind::DiscoverAll:
                ++c.discover_count;
                break;
            case ControllerActionKind::ConnectStream:
                c.last_connect = a.request;
                break;
            case ControllerActionKind::DisconnectStream:
                c.last_disconnect = a.request;
                break;
            default:
                break;
        }
    }
    return c;
}

/// Entity fixture produces (header rows are non-selectable, cursor skips them):
///   Talkers (5 rows, 3 selectable):
///     row 0: Header "Talker A"
///     row 1: T0 @ Talker A       (00:01:..:07)       <- initial cursor
///     row 2: Header "Both C"
///     row 3: T0 @ Both C         (AA:BB:..:11)
///     row 4: T1 @ Both C
///   Listeners (9 rows, 6 selectable):
///     row 0: Header "Listener B"
///     row 1: L0 @ Listener B     (00:11:..:77)       <- initial cursor
///     row 2: Header "Both C"
///     row 3: L0 @ Both C
///     row 4: Header "MultiListener D"
///     row 5: L0 @ MultiListener D (11:22:..:88)
///     row 6: L1 @ MultiListener D
///     row 7: L2 @ MultiListener D
///     row 8: L3 @ MultiListener D
auto make_test_entities() -> std::vector<EntityDisplayInfo>
{
    return {
        EntityDisplayInfo{
            .entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07},
            .name = "Talker A",
            .talker_stream_sources = 1,
            .listener_stream_sinks = 0,
            .has_talker = true,
            .has_listener = false,
        },
        EntityDisplayInfo{
            .entity_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
            .name = "Listener B",
            .talker_stream_sources = 0,
            .listener_stream_sinks = 1,
            .has_talker = false,
            .has_listener = true,
        },
        EntityDisplayInfo{
            .entity_id = Eui64{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11},
            .name = "Both C",
            .talker_stream_sources = 2,
            .listener_stream_sinks = 1,
            .has_talker = true,
            .has_listener = true,
        },
        EntityDisplayInfo{
            .entity_id = Eui64{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88},
            .name = "MultiListener D",
            .talker_stream_sources = 0,
            .listener_stream_sinks = 4,
            .has_talker = false,
            .has_listener = true,
        },
    };
}

// ---------------------------------------------------------------------------
// Initial state
// ---------------------------------------------------------------------------

TEST(controller_app_state, initial_mode_is_normal)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
}

TEST(controller_app_state, initial_focus_is_talkers)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    EXPECT_TRUE(app.focus() == Focus::Talkers);
}

TEST(controller_app_state, initial_cursors_are_zero_before_entities)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    EXPECT_EQ(app.talker_cursor(), size_t{0});
    EXPECT_EQ(app.listener_cursor(), size_t{0});
    EXPECT_EQ(app.connection_cursor(), size_t{0});
}

TEST(controller_app_state, initial_row_lists_are_empty)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    EXPECT_EQ(app.talker_rows().size(), size_t{0});
    EXPECT_EQ(app.listener_rows().size(), size_t{0});
}

// ---------------------------------------------------------------------------
// Row expansion from entities
// ---------------------------------------------------------------------------

TEST(controller_app_rows, flatten_with_headers_produces_5_talker_rows_and_9_listener_rows)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    EXPECT_EQ(app.talker_rows().size(), size_t{5});    // 2 headers + 3 streams
    EXPECT_EQ(app.listener_rows().size(), size_t{9});  // 3 headers + 6 streams
}

TEST(controller_app_rows, talker_row_order_with_headers)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    auto rows = app.talker_rows();
    EXPECT_TRUE(rows[0].kind == StreamRowKind::Header);  // "Talker A"
    EXPECT_TRUE(rows[1].kind == StreamRowKind::Talker);  // T0 @ Talker A
    EXPECT_EQ(rows[1].stream_index, uint16_t{0});
    EXPECT_TRUE(rows[2].kind == StreamRowKind::Header);  // "Both C"
    EXPECT_TRUE(rows[3].kind == StreamRowKind::Talker);  // T0 @ Both C
    EXPECT_EQ(rows[3].stream_index, uint16_t{0});
    EXPECT_TRUE(rows[4].kind == StreamRowKind::Talker);  // T1 @ Both C
    EXPECT_EQ(rows[4].stream_index, uint16_t{1});
}

TEST(controller_app_rows, listener_row_order_with_headers)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    auto rows = app.listener_rows();
    EXPECT_TRUE(rows[0].kind == StreamRowKind::Header);  // "Listener B"
    EXPECT_TRUE(rows[1].kind == StreamRowKind::Listener);
    EXPECT_EQ(rows[1].stream_index, uint16_t{0});
    EXPECT_TRUE(rows[2].kind == StreamRowKind::Header);  // "Both C"
    EXPECT_TRUE(rows[4].kind == StreamRowKind::Header);  // "MultiListener D"
    EXPECT_TRUE(rows[8].kind == StreamRowKind::Listener);
    EXPECT_EQ(rows[8].stream_index, uint16_t{3});
}

// ---------------------------------------------------------------------------
// Cursor movement (within active pane)
// ---------------------------------------------------------------------------

TEST(controller_app_cursor, initial_cursor_lands_on_first_stream_row)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    // Row 0 is "Talker A" header; first selectable stream is row 1
    EXPECT_EQ(app.talker_cursor(), size_t{1});
    // Row 0 is "Listener B" header; first selectable sink is row 1
    EXPECT_EQ(app.listener_cursor(), size_t{1});
}

TEST(controller_app_cursor, down_skips_header_rows)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    EXPECT_EQ(app.talker_cursor(), size_t{1});  // T0 @ Talker A
    app.handle_key(KEY_DOWN);
    // Should skip header at row 2 and land on T0 @ Both C at row 3
    EXPECT_EQ(app.talker_cursor(), size_t{3});
    app.handle_key('j');
    EXPECT_EQ(app.talker_cursor(), size_t{4});  // T1 @ Both C
}

TEST(controller_app_cursor, talker_cursor_stops_at_last_stream)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    for (int i = 0; i < 10; ++i) {
        app.handle_key(KEY_DOWN);
    }
    EXPECT_EQ(app.talker_cursor(), size_t{4});  // T1 @ Both C (last stream)
}

TEST(controller_app_cursor, cursor_up_stops_at_first_stream_row)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key(KEY_UP);
    EXPECT_EQ(app.talker_cursor(), size_t{1});  // Can't go above first stream row
}

TEST(controller_app_cursor, cursor_up_skips_header_rows)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    // Start at T0 @ Talker A (row 1), go down twice to T1 @ Both C (row 4)
    app.handle_key('j');
    app.handle_key('j');
    EXPECT_EQ(app.talker_cursor(), size_t{4});
    // Up should skip header at row 2 back to T0 @ Talker A
    app.handle_key('k');
    EXPECT_EQ(app.talker_cursor(), size_t{3});  // T0 @ Both C
    app.handle_key('k');
    EXPECT_EQ(app.talker_cursor(), size_t{1});  // back to T0 @ Talker A (skipped header)
}

TEST(controller_app_cursor, no_crash_with_empty_list)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.handle_key(KEY_UP);
    app.handle_key(KEY_DOWN);
    EXPECT_EQ(app.talker_cursor(), size_t{0});
}

// ---------------------------------------------------------------------------
// Pane focus switching (3-way: Talkers <-> Listeners <-> Connections)
// ---------------------------------------------------------------------------

TEST(controller_app_focus, right_from_talkers_moves_to_listeners)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key(KEY_RIGHT);
    EXPECT_TRUE(app.focus() == Focus::Listeners);
}

TEST(controller_app_focus, l_key_moves_right)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('l');
    EXPECT_TRUE(app.focus() == Focus::Listeners);
}

TEST(controller_app_focus, right_from_listeners_moves_to_connections_when_present)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    ActiveConnection conn{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };
    app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});

    app.handle_key(KEY_RIGHT);  // to Listeners
    app.handle_key(KEY_RIGHT);  // to Connections
    EXPECT_TRUE(app.focus() == Focus::Connections);
}

TEST(controller_app_focus, right_from_listeners_no_op_when_no_connections)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key(KEY_RIGHT);  // to Listeners
    app.handle_key(KEY_RIGHT);  // no connections — stays
    EXPECT_TRUE(app.focus() == Focus::Listeners);
}

TEST(controller_app_focus, left_from_listeners_moves_to_talkers)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('l');
    app.handle_key('h');
    EXPECT_TRUE(app.focus() == Focus::Talkers);
}

TEST(controller_app_focus, left_from_connections_moves_to_listeners)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    ActiveConnection conn{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };
    app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});

    app.handle_key('l');
    app.handle_key('l');
    EXPECT_TRUE(app.focus() == Focus::Connections);
    app.handle_key('h');
    EXPECT_TRUE(app.focus() == Focus::Listeners);
}

TEST(controller_app_focus, left_from_talkers_is_noop)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('h');
    EXPECT_TRUE(app.focus() == Focus::Talkers);
}

TEST(controller_app_focus, down_in_listeners_moves_listener_cursor)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('l');                          // focus on Listeners
    EXPECT_EQ(app.listener_cursor(), size_t{1});  // L0 @ Listener B (row 0 is header)
    app.handle_key(KEY_DOWN);
    // Skips header at row 2, lands on L0 @ Both C at row 3
    EXPECT_EQ(app.listener_cursor(), size_t{3});
    // Talker cursor unchanged (still on first stream)
    EXPECT_EQ(app.talker_cursor(), size_t{1});
}

TEST(controller_app_focus, focus_returns_to_talkers_when_last_connection_removed)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    ActiveConnection conn{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };
    app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});
    app.handle_key('l');
    app.handle_key('l');
    EXPECT_TRUE(app.focus() == Focus::Connections);

    app.handle_event(atdecc_tools::ConnectionRemovedEvent{conn.listener_entity_id, conn.listener_unique_id});
    EXPECT_TRUE(app.focus() == Focus::Talkers);
}

// ---------------------------------------------------------------------------
// Global keys
// ---------------------------------------------------------------------------

TEST(controller_app_keys, q_returns_false)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    EXPECT_FALSE(app.handle_key('q'));
}

TEST(controller_app_keys, r_calls_discover)
{
    ControllerTuiApp app{};
    app.handle_key('r');
    auto ta = count_actions(app.take_pending_actions());
    EXPECT_EQ(ta.discover_count, 1);
}

TEST(controller_app_keys, ctrl_l_forces_redraw)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.needs_render();
    app.handle_key(KEY_CTRL_L);
    EXPECT_TRUE(app.needs_render());
}

// ---------------------------------------------------------------------------
// Connect flow: Talker pane -> C -> auto-focus Listener pane -> Enter
// ---------------------------------------------------------------------------

TEST(controller_app_connect, c_moves_focus_to_listeners_and_sets_pending)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    // Cursor on T0 @ Talker A
    app.handle_key('c');
    EXPECT_TRUE(app.mode() == ControllerMode::SelectListener);
    EXPECT_TRUE(app.focus() == Focus::Listeners);
    EXPECT_TRUE(app.pending_request().has_value());
    EXPECT_EQ(app.pending_request()->talker_unique_id, uint16_t{0});
}

TEST(controller_app_connect, c_in_listeners_pane_shows_error)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('l');  // focus Listeners
    app.handle_key('c');
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_FALSE(app.pending_request().has_value());
}

TEST(controller_app_connect, full_connect_flow)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    // T0 @ Talker A (row 1) — press C
    app.handle_key('c');
    EXPECT_TRUE(app.focus() == Focus::Listeners);
    EXPECT_EQ(app.listener_cursor(), size_t{1});  // L0 @ Listener B (row 1, row 0 is header)

    // Enter to confirm
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.focus() == Focus::Talkers);
    ta = count_actions(app.take_pending_actions());
    EXPECT_TRUE(ta.last_connect.has_value());

    auto entities = make_test_entities();
    EXPECT_EQ(ta.last_connect->talker_entity_id, entities[0].entity_id);
    EXPECT_EQ(ta.last_connect->talker_unique_id, uint16_t{0});
    EXPECT_EQ(ta.last_connect->listener_entity_id, entities[1].entity_id);
    EXPECT_EQ(ta.last_connect->listener_unique_id, uint16_t{0});
}

TEST(controller_app_connect, full_connect_flow_with_cursor_moves)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    // Start at T0 @ Talker A (row 1). j skips header, lands on T0 @ Both C (row 3).
    // Another j lands on T1 @ Both C (row 4).
    app.handle_key('j');
    app.handle_key('j');
    EXPECT_EQ(app.talker_cursor(), size_t{4});

    app.handle_key('c');
    EXPECT_TRUE(app.focus() == Focus::Listeners);
    // Listener cursor is at L0 @ Listener B (row 1)
    EXPECT_EQ(app.listener_cursor(), size_t{1});

    // Navigate to L2 @ MultiListener D:
    //   j: skip header row 2, land on L0 @ Both C (row 3)
    //   j: skip header row 4, land on L0 @ MultiListener D (row 5)
    //   j: L1 @ MultiListener D (row 6)
    //   j: L2 @ MultiListener D (row 7)
    for (int i = 0; i < 4; ++i) {
        app.handle_key('j');
    }
    EXPECT_EQ(app.listener_cursor(), size_t{7});

    app.handle_key(KEY_ENTER);
    ta = count_actions(app.take_pending_actions());
    EXPECT_TRUE(ta.last_connect.has_value());
    EXPECT_EQ(ta.last_connect->talker_unique_id, uint16_t{1});
    EXPECT_EQ(ta.last_connect->listener_unique_id, uint16_t{2});
}

TEST(controller_app_connect, escape_cancels_from_listener_pane)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('c');
    EXPECT_TRUE(app.mode() == ControllerMode::SelectListener);
    app.handle_key(KEY_ESCAPE);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.focus() == Focus::Talkers);
    EXPECT_FALSE(app.pending_request().has_value());
}

TEST(controller_app_connect, talker_departs_during_listener_selection)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('c');
    EXPECT_TRUE(app.mode() == ControllerMode::SelectListener);

    // Remove Talker A from the entity list
    std::vector<EntityDisplayInfo> smaller = {
        EntityDisplayInfo{
            .entity_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
            .name = "Listener B",
            .talker_stream_sources = 0,
            .listener_stream_sinks = 1,
            .has_talker = false,
            .has_listener = true,
        },
    };
    app.update_entities(smaller);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.focus() == Focus::Talkers);
}

TEST(controller_app_connect, connect_with_empty_list_shows_error)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.handle_key('c');
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
}

// ---------------------------------------------------------------------------
// Disconnect flow
// ---------------------------------------------------------------------------

TEST(controller_app_disconnect, d_on_talker_moves_focus_to_listeners)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('d');
    EXPECT_TRUE(app.mode() == ControllerMode::DisconnectSelectListener);
    EXPECT_TRUE(app.focus() == Focus::Listeners);
    EXPECT_TRUE(app.pending_request().has_value());
}

TEST(controller_app_disconnect, full_disconnect_flow_via_panes)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    app.handle_key('d');
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    ta = count_actions(app.take_pending_actions());
    EXPECT_TRUE(ta.last_disconnect.has_value());
}

TEST(controller_app_disconnect, d_in_connections_pane_disconnects_selected)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    ActiveConnection conn{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .talker_unique_id = 3,
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
        .listener_unique_id = 2,
    };
    app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});
    app.handle_key('l');  // to Listeners
    app.handle_key('l');  // to Connections
    app.handle_key('d');

    ta = count_actions(app.take_pending_actions());
    EXPECT_TRUE(ta.last_disconnect.has_value());
    EXPECT_EQ(ta.last_disconnect->talker_unique_id, uint16_t{3});
    EXPECT_EQ(ta.last_disconnect->listener_unique_id, uint16_t{2});
}

// ---------------------------------------------------------------------------
// Active connection tracking
// ---------------------------------------------------------------------------

TEST(controller_app_connections, add_connection)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    ActiveConnection conn{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };
    app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});
    EXPECT_EQ(app.connection_count(), size_t{1});
}

TEST(controller_app_connections, remove_connection)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    ActiveConnection conn{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };
    app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});
    app.handle_event(atdecc_tools::ConnectionRemovedEvent{conn.listener_entity_id, conn.listener_unique_id});
    EXPECT_EQ(app.connection_count(), size_t{0});
}

TEST(controller_app_connections, duplicate_listener_replaces)
{
    ActionCounts ta;
    ControllerTuiApp app{};

    ActiveConnection first{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };
    ActiveConnection replacement{
        .talker_entity_id = Eui64{11, 12, 13, 14, 15, 16, 17, 18},
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
    };

    app.handle_event(atdecc_tools::ConnectionAddedEvent{first});
    app.handle_event(atdecc_tools::ConnectionAddedEvent{replacement});
    EXPECT_EQ(app.connection_count(), size_t{1});
}

// ---------------------------------------------------------------------------
// Rendering smoke test
// ---------------------------------------------------------------------------

TEST(controller_app_render, render_does_not_crash)
{
    ActionCounts ta;
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.set_interface_name("eth0");
    EXPECT_TRUE(app.needs_render());
    EXPECT_FALSE(app.needs_render());
}

// ---------------------------------------------------------------------------
// Rendering to pipe (verifies actual ANSI output without a real terminal)
// ---------------------------------------------------------------------------

namespace {
struct TuiPipe
{
    int read_fd{-1};
    int write_fd{-1};

    TuiPipe()
    {
        int fds[2]{};
        if (::pipe(fds) == 0) {
            read_fd = fds[0];
            write_fd = fds[1];
        }
    }

    ~TuiPipe()
    {
        if (read_fd >= 0) {
            ::close(read_fd);
        }
        if (write_fd >= 0) {
            ::close(write_fd);
        }
    }

    auto drain() -> std::string
    {
        std::string result;
        char buf[4096]{};
        while (true) {
            auto const n = ::read(read_fd, buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            result.append(buf, static_cast<size_t>(n));
        }
        return result;
    }
};
}  // namespace

TEST(controller_app_render, render_normal_contains_title)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        app.set_interface_name("eth0");
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("ATDECC Controller") != std::string::npos);
}

TEST(controller_app_render, render_normal_contains_interface_name)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        app.set_interface_name("en7");
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("en7") != std::string::npos);
}

TEST(controller_app_render, render_normal_shows_entity_names)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("Talker A") != std::string::npos);
    EXPECT_TRUE(output.find("Listener B") != std::string::npos);
}

TEST(controller_app_render, render_shows_status_message)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.set_status("Test status message");
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("Test status message") != std::string::npos);
}

TEST(controller_app_render, render_shows_action_bar)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    // Normal mode, Talkers focus shows [C]onnect
    EXPECT_TRUE(output.find("[C]onnect") != std::string::npos);
}

TEST(controller_app_render, render_select_listener_shows_action_bar)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        app.handle_key('c');  // enter SelectListener mode
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("Select LISTENER") != std::string::npos);
}

TEST(controller_app_render, render_connections_pane_shows_connection)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        ActiveConnection conn{
            .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
            .talker_unique_id = 0,
            .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
            .listener_unique_id = 0,
            .talker_name = "MyTalker",
            .listener_name = "MyListener",
        };
        app.handle_event(atdecc_tools::ConnectionAddedEvent{conn});
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("MyTalker") != std::string::npos);
}

// ---------------------------------------------------------------------------
// Entity detail mode
// ---------------------------------------------------------------------------

TEST(controller_app_detail, enter_opens_detail_mode)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    // Press Enter on a talker stream row
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::EntityDetail);
    EXPECT_TRUE(app.focus() == Focus::EntityDetail);
    // Should generate a ReadEntityDescriptors action
    auto actions = app.take_pending_actions();
    EXPECT_TRUE(!actions.empty());
    EXPECT_TRUE(actions[0].kind == ControllerActionKind::ReadEntityDescriptors);
}

TEST(controller_app_detail, entity_detail_event_sets_detail)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key(KEY_ENTER);

    EntityDetail detail{
        .entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07},
        .name = "Detail Entity",
        .lines = {{.text = "Line 1", .bold = true}, {.text = "Line 2"}, {.text = "Line 3"}},
    };
    app.handle_event(EntityDetailReadyEvent{detail});
    EXPECT_TRUE(app.entity_detail() != nullptr);
    EXPECT_EQ(app.entity_detail()->name, "Detail Entity");
    EXPECT_EQ(app.detail_scroll(), size_t{0});
}

TEST(controller_app_detail, detail_scroll_down)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key(KEY_ENTER);

    EntityDetail detail{
        .entity_id = Eui64{},
        .name = "Test",
        .lines = {{.text = "L0"}, {.text = "L1"}, {.text = "L2"}, {.text = "L3"}},
    };
    app.handle_event(EntityDetailReadyEvent{detail});

    app.handle_key('j');
    EXPECT_EQ(app.detail_scroll(), size_t{1});
    app.handle_key(KEY_DOWN);
    EXPECT_EQ(app.detail_scroll(), size_t{2});
}

TEST(controller_app_detail, detail_scroll_up)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key(KEY_ENTER);

    EntityDetail detail{
        .entity_id = Eui64{},
        .name = "Test",
        .lines = {{.text = "L0"}, {.text = "L1"}, {.text = "L2"}},
    };
    app.handle_event(EntityDetailReadyEvent{detail});

    app.handle_key('j');
    app.handle_key('j');
    EXPECT_EQ(app.detail_scroll(), size_t{2});
    app.handle_key('k');
    EXPECT_EQ(app.detail_scroll(), size_t{1});
}

TEST(controller_app_detail, escape_exits_detail)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key(KEY_ENTER);

    EntityDetail detail{.entity_id = Eui64{}, .name = "Test", .lines = {}};
    app.handle_event(EntityDetailReadyEvent{detail});

    app.handle_key(KEY_ESCAPE);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.focus() == Focus::Talkers);
    EXPECT_TRUE(app.entity_detail() == nullptr);
}

TEST(controller_app_detail, render_detail_layout_contains_detail)
{
    TuiPipe pipe;
    {
        TerminalTui tui{pipe.write_fd};
        ControllerTuiApp app{};
        app.update_entities(make_test_entities());
        app.handle_key(KEY_ENTER);

        EntityDetail detail{
            .entity_id = Eui64{},
            .name = "DetailTarget",
            .lines = {{.text = "Descriptor info line", .bold = false}},
        };
        app.handle_event(EntityDetailReadyEvent{detail});
        app.render(tui);
    }
    ::close(pipe.write_fd);
    pipe.write_fd = -1;
    auto output = pipe.drain();
    EXPECT_TRUE(output.find("DetailTarget") != std::string::npos);
    EXPECT_TRUE(output.find("Descriptor info line") != std::string::npos);
}

TEST(controller_app_detail, r_in_detail_refreshes_descriptors)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key(KEY_ENTER);

    EntityDetail detail{
        .entity_id = Eui64{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11},
        .name = "Test",
        .lines = {},
    };
    app.handle_event(EntityDetailReadyEvent{detail});
    (void)app.take_pending_actions();  // clear any previous

    app.handle_key('r');
    auto actions = app.take_pending_actions();
    EXPECT_TRUE(!actions.empty());
    EXPECT_TRUE(actions[0].kind == ControllerActionKind::ReadEntityDescriptors);
    EXPECT_EQ(actions[0].request.talker_entity_id, detail.entity_id);
}

TEST(controller_app_detail, i_in_detail_identifies_entity)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key(KEY_ENTER);

    EntityDetail detail{
        .entity_id = Eui64{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88},
        .name = "IdTarget",
        .lines = {},
    };
    app.handle_event(EntityDetailReadyEvent{detail});
    (void)app.take_pending_actions();

    app.handle_key('i');
    auto actions = app.take_pending_actions();
    EXPECT_TRUE(!actions.empty());
    EXPECT_TRUE(actions[0].kind == ControllerActionKind::IdentifyEntity);
}

// ---------------------------------------------------------------------------
// Additional key handling: identify, stream control
// ---------------------------------------------------------------------------

TEST(controller_app_keys, i_identifies_entity)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();

    app.handle_key('i');
    auto actions = app.take_pending_actions();
    EXPECT_TRUE(!actions.empty());
    EXPECT_TRUE(actions[0].kind == ControllerActionKind::IdentifyEntity);
}

TEST(controller_app_keys, s_starts_streaming)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();

    app.handle_key('s');
    auto actions = app.take_pending_actions();
    EXPECT_TRUE(!actions.empty());
    EXPECT_TRUE(actions[0].kind == ControllerActionKind::StartStreaming);
}

TEST(controller_app_keys, S_stops_streaming)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();

    app.handle_key('S');
    auto actions = app.take_pending_actions();
    EXPECT_TRUE(!actions.empty());
    EXPECT_TRUE(actions[0].kind == ControllerActionKind::StopStreaming);
}

// ---------------------------------------------------------------------------
// Connection cursor navigation
// ---------------------------------------------------------------------------

TEST(controller_app_conn_cursor, connection_cursor_up_down)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());

    ActiveConnection c1{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .talker_unique_id = 0,
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
        .listener_unique_id = 0,
    };
    ActiveConnection c2{
        .talker_entity_id = Eui64{1, 2, 3, 4, 5, 6, 7, 8},
        .talker_unique_id = 1,
        .listener_entity_id = Eui64{9, 10, 11, 12, 13, 14, 15, 16},
        .listener_unique_id = 1,
    };
    app.handle_event(ConnectionAddedEvent{c1});
    app.handle_event(ConnectionAddedEvent{c2});

    // Navigate to connections pane
    app.handle_key('l');  // to Listeners
    app.handle_key('l');  // to Connections
    EXPECT_TRUE(app.focus() == Focus::Connections);
    EXPECT_EQ(app.connection_cursor(), size_t{0});

    app.handle_key(KEY_DOWN);
    EXPECT_EQ(app.connection_cursor(), size_t{1});

    app.handle_key(KEY_DOWN);
    EXPECT_EQ(app.connection_cursor(), size_t{1});  // stays at last

    app.handle_key(KEY_UP);
    EXPECT_EQ(app.connection_cursor(), size_t{0});

    app.handle_key(KEY_UP);
    EXPECT_EQ(app.connection_cursor(), size_t{0});  // stays at first
}

// ---------------------------------------------------------------------------
// Status event handling
// ---------------------------------------------------------------------------

TEST(controller_app_events, status_changed_event)
{
    ControllerTuiApp app{};
    app.handle_event(StatusChangedEvent{.status = "Network ready"});
    EXPECT_TRUE(app.status_message() == "Network ready");
}

TEST(controller_app_events, set_status_directly)
{
    ControllerTuiApp app{};
    app.set_status("Custom status");
    EXPECT_TRUE(app.status_message() == "Custom status");
    EXPECT_TRUE(app.needs_render());
}

TEST(controller_app_events, force_redraw)
{
    ControllerTuiApp app{};
    (void)app.needs_render();  // clear dirty flag
    app.force_redraw();
    EXPECT_TRUE(app.needs_render());
}

// ---------------------------------------------------------------------------
// Stream name and format display
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Text entry: SET_NAME and SET_MAX_TRANSIT_TIME
// ---------------------------------------------------------------------------

namespace {

/// Type @p text into @p app, one key per octet.
void type(ControllerTuiApp& app, std::string_view const text)
{
    for (char const c : text) {
        app.handle_key(static_cast<uint8_t>(c));
    }
}

/// The one action of @p kind in @p actions, nullopt with none.
auto action_of(std::vector<ControllerAction> const& actions, ControllerActionKind const kind) -> std::optional<ControllerAction>
{
    for (auto const& a : actions) {
        if (a.kind == kind) {
            return a;
        }
    }
    return std::nullopt;
}

auto name_of(ControllerAction const& action) -> std::string
{
    return {action.request.control_values.begin(), action.request.control_values.end()};
}

}  // namespace

TEST(controller_app_text, n_names_the_talker_stream_under_the_cursor)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();

    app.handle_key('n');
    EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
    EXPECT_TRUE((app.text_entry() != nullptr) && (app.text_entry()->kind == TextEntryKind::StreamName));
    EXPECT_TRUE(app.status_message().find("Name of Talker A output 0") != std::string_view::npos);
    type(app, "Keys L");
    EXPECT_TRUE(app.status_message().ends_with(": Keys L_"));
    EXPECT_TRUE(app.take_pending_actions().empty());  // nothing is sent before Enter

    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.text_entry() == nullptr);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetName);
    EXPECT_TRUE(set.has_value());
    EXPECT_EQ(set->request.talker_entity_id, (Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07}));
    EXPECT_EQ(set->request.desc_type, 0x0006);  // STREAM_OUTPUT
    EXPECT_EQ(set->request.desc_index, 0);
    EXPECT_EQ(set->request.name_index, 0);
    EXPECT_EQ(name_of(*set), std::string{"Keys L"});
}

TEST(controller_app_text, n_in_the_listener_pane_names_the_stream_input)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key('l');  // to the listeners
    app.handle_key('n');
    EXPECT_TRUE(app.status_message().find("Name of Listener B input 0") != std::string_view::npos);
    type(app, "In");
    app.handle_key(KEY_ENTER);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetName);
    EXPECT_TRUE(set.has_value());
    EXPECT_EQ(set->request.talker_entity_id, (Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77}));
    EXPECT_EQ(set->request.desc_type, 0x0005);  // STREAM_INPUT
}

TEST(controller_app_text, capital_n_names_the_entity_of_the_stream_under_the_cursor)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key('N');
    EXPECT_TRUE((app.text_entry() != nullptr) && (app.text_entry()->kind == TextEntryKind::EntityName));
    EXPECT_TRUE(app.status_message().find("Entity name of Talker A") != std::string_view::npos);
    type(app, "Stage left");
    app.handle_key(KEY_ENTER);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetName);
    EXPECT_TRUE(set.has_value());
    EXPECT_EQ(set->request.desc_type, 0x0000);  // ENTITY
    EXPECT_EQ(set->request.desc_index, 0);
    EXPECT_EQ(set->request.name_index, 0);
    EXPECT_EQ(name_of(*set), std::string{"Stage left"});
}

TEST(controller_app_text, n_in_the_detail_view_names_its_entity_and_returns_to_it)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    EntityDetail detail{};
    detail.entity_id = Eui64{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11};
    detail.name = "Both C";
    app.handle_event(EntityDetailReadyEvent{.detail = detail});
    EXPECT_TRUE(app.mode() == ControllerMode::EntityDetail);

    app.handle_key('n');
    EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
    EXPECT_TRUE(app.status_message().find("Entity name of Both C") != std::string_view::npos);
    type(app, "Pit");
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::EntityDetail);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetName);
    EXPECT_TRUE(set.has_value());
    EXPECT_EQ(set->request.talker_entity_id, detail.entity_id);
    EXPECT_EQ(set->request.desc_type, 0x0000);
}

TEST(controller_app_text, t_sets_the_max_transit_time_of_the_talker_stream_under_the_cursor)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key('j');  // to T0 of Both C
    app.handle_key('j');  // to T1 of Both C
    app.handle_key('t');
    EXPECT_TRUE((app.text_entry() != nullptr) && (app.text_entry()->kind == TextEntryKind::MaxTransitTime));
    EXPECT_TRUE(app.status_message().find("Max transit time of Both C output 1 in ns") != std::string_view::npos);
    type(app, "15x00 000");  // only digits are taken
    EXPECT_TRUE(app.status_message().ends_with(": 1500000_"));
    app.handle_key(KEY_ENTER);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetMaxTransitTime);
    EXPECT_TRUE(set.has_value());
    EXPECT_EQ(set->request.talker_entity_id, (Eui64{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11}));
    EXPECT_EQ(set->request.desc_index, 1);
    EXPECT_EQ(set->request.max_transit_time_ns, uint64_t{1'500'000});
}

TEST(controller_app_text, t_is_for_a_talker_stream_only_and_an_empty_or_too_large_time_sends_nothing)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key('l');  // the listeners
    app.handle_key('t');
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.status_message().find("talker") != std::string_view::npos);

    app.handle_key('h');
    app.handle_key('t');
    app.handle_key(KEY_ENTER);  // nothing typed: no number
    EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
    type(app, "99999999999999999999");  // twenty digits, past 64 bits
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
    EXPECT_TRUE(app.text_entry()->text.empty());  // the line starts again
    EXPECT_TRUE(app.take_pending_actions().empty());
    type(app, "0");
    app.handle_key(KEY_ENTER);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetMaxTransitTime);
    EXPECT_TRUE(set.has_value() && (set->request.max_transit_time_ns == 0));
}

TEST(controller_app_text, escape_cancels_and_backspace_erases_one_character)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.set_status("Before");
    app.handle_key('n');
    type(app, "Caf\xc3\xa9!");
    app.handle_key(127);  // the '!'
    app.handle_key(8);    // the two octets of the e with an accent
    EXPECT_TRUE(app.text_entry()->text == "Caf");
    app.handle_key(127);
    app.handle_key(127);
    app.handle_key(127);
    app.handle_key(127);  // nothing left to erase
    EXPECT_TRUE(app.text_entry()->text.empty());

    // Keys that act in the lists are text here, and q does not quit.
    EXPECT_TRUE(app.handle_key('q'));
    EXPECT_TRUE(app.text_entry()->text == "q");
    app.handle_key(KEY_ESCAPE);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_EQ(app.status_message(), "Before");
    EXPECT_TRUE(app.take_pending_actions().empty());
}

TEST(controller_app_text, a_name_stops_at_64_octets_and_an_empty_one_is_sent)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key('n');
    type(app, std::string(70, 'x'));
    EXPECT_EQ(app.text_entry()->text.size(), size_t{64});
    app.handle_key(KEY_ESCAPE);

    // An empty name asks the entity for its default name back.
    app.handle_key('n');
    app.handle_key(KEY_ENTER);
    auto const set = action_of(app.take_pending_actions(), ControllerActionKind::SetName);
    EXPECT_TRUE(set.has_value() && set->request.control_values.empty());
}

TEST(controller_app_text, a_status_that_arrives_while_typing_waits_behind_the_line)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    app.handle_key('n');
    type(app, "Ke");
    app.handle_event(StatusChangedEvent{.status = "Discovered 4 entities"});
    EXPECT_TRUE(app.status_message().ends_with(": Ke_"));
    app.handle_key(KEY_ESCAPE);
    EXPECT_EQ(app.status_message(), "Discovered 4 entities");
}

TEST(controller_app_text, a_name_the_entity_took_has_its_descriptor_read_again)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();
    Eui64 const entity{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    CommandCompletedEvent done{};
    done.entity_id = entity;
    done.command_type = atdecc::AEM_COMMAND_SET_NAME;
    done.delivery = atdecc::AemCommandDelivery::Responded;
    done.aem_status = atdecc::AEM_STATUS_SUCCESS;
    done.response.assign({0x00, 0x06, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00});
    app.handle_event(done);
    auto const read = action_of(app.take_pending_actions(), ControllerActionKind::ReadDescriptor);
    EXPECT_TRUE(read.has_value());
    EXPECT_EQ(read->request.talker_entity_id, entity);
    EXPECT_EQ(read->request.desc_type, 0x0006);
    EXPECT_EQ(read->request.desc_index, 2);

    // A name the entity refused, or another command's answer, reads nothing.
    done.aem_status = atdecc::AEM_STATUS_NOT_IMPLEMENTED;
    app.handle_event(done);
    done.aem_status = atdecc::AEM_STATUS_SUCCESS;
    done.command_type = atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME;
    app.handle_event(done);
    EXPECT_TRUE(app.take_pending_actions().empty());
}

// ---------------------------------------------------------------------------
// Audio maps: GET_AUDIO_MAP, ADD_AUDIO_MAPPINGS and REMOVE_AUDIO_MAPPINGS
// ---------------------------------------------------------------------------

namespace {

constexpr Eui64 TALKER_A{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
constexpr Eui64 LISTENER_B{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
constexpr Eui64 BOTH_C{0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x00, 0x11};

/// A command of @p type that @p entity answered @p status with @p response.
auto completed(Eui64 const& entity, uint16_t const type, uint8_t const status, std::initializer_list<uint8_t> const response)
    -> CommandCompletedEvent
{
    CommandCompletedEvent done{};
    done.entity_id = entity;
    done.command_type = type;
    done.delivery = atdecc::AemCommandDelivery::Responded;
    done.aem_status = status;
    done.response.assign(response.begin(), response.end());
    return done;
}

/// The texts of the lines the detail pane shows.
auto detail_lines(ControllerTuiApp const& app) -> std::vector<std::string>
{
    std::vector<std::string> lines;
    for (auto const& line : app.entity_detail()->lines) {
        lines.push_back(line.text);
    }
    return lines;
}

}  // namespace

TEST(controller_app_maps, m_reads_the_audio_map_of_a_stream_port_of_the_entity_under_the_cursor)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();

    // In the talker pane the port is an output port.
    app.handle_key('m');
    EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
    EXPECT_TRUE((app.text_entry() != nullptr) && (app.text_entry()->kind == TextEntryKind::AudioMapPort));
    EXPECT_TRUE(app.status_message().find("Audio map of Talker A, output port") != std::string_view::npos);
    type(app, "1x 2:");  // only digits are taken
    EXPECT_TRUE(app.status_message().ends_with(": 12_"));
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.status_message().find("Reading the audio map of port 12") != std::string_view::npos);
    auto const out = action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap);
    EXPECT_TRUE(out.has_value());
    EXPECT_EQ(out->request.talker_entity_id, TALKER_A);
    EXPECT_EQ(out->request.desc_type, 0x000f);  // STREAM_PORT_OUTPUT
    EXPECT_EQ(out->request.desc_index, 12);
    EXPECT_EQ(out->request.map_index, 0);

    // In the listener pane it is an input port; with nothing typed, port 0.
    app.handle_key('l');
    app.handle_key('m');
    EXPECT_TRUE(app.status_message().find("Audio map of Listener B, input port") != std::string_view::npos);
    app.handle_key(KEY_ENTER);
    auto const in = action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap);
    EXPECT_TRUE(in.has_value());
    EXPECT_EQ(in->request.talker_entity_id, LISTENER_B);
    EXPECT_EQ(in->request.desc_type, 0x000e);  // STREAM_PORT_INPUT
    EXPECT_EQ(in->request.desc_index, 0);

    // A port index has five digits at most, and one past 65535 is none: the line starts again.
    app.handle_key('m');
    type(app, "655369");
    EXPECT_TRUE(app.status_message().ends_with(": 65536_"));
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
    EXPECT_TRUE(app.take_pending_actions().empty());
    app.handle_key(KEY_ESCAPE);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
}

TEST(controller_app_maps, plus_and_minus_send_a_port_and_its_mappings)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();
    app.handle_key('l');
    app.handle_key('j');  // to L0 of Both C

    app.handle_key('+');
    EXPECT_TRUE((app.text_entry() != nullptr) && (app.text_entry()->kind == TextEntryKind::AddMappings));
    EXPECT_TRUE(app.status_message().find("Add to Both C input port (port stream:ch:cluster:ch,...)") != std::string_view::npos);
    type(app, "1 1:1:0:0,1:0:1:0x");  // digits, colons, commas and spaces
    EXPECT_TRUE(app.status_message().ends_with(": 1 1:1:0:0,1:0:1:0_"));
    app.handle_key(KEY_ENTER);
    EXPECT_TRUE(app.mode() == ControllerMode::Normal);
    EXPECT_TRUE(app.status_message().find("Adding mappings: 1 1:1:0:0,1:0:1:0") != std::string_view::npos);
    auto const add = action_of(app.take_pending_actions(), ControllerActionKind::AddAudioMappings);
    EXPECT_TRUE(add.has_value());
    EXPECT_EQ(add->request.talker_entity_id, BOTH_C);
    EXPECT_EQ(add->request.desc_type, 0x000e);
    EXPECT_EQ(add->request.desc_index, 1);
    std::vector<uint8_t> const wire{0, 1, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0};
    EXPECT_TRUE(std::ranges::equal(add->request.control_values, wire));

    // In the talker pane, an output port; a port left out before the space is port 0.
    app.handle_key('h');
    app.handle_key('-');
    EXPECT_TRUE((app.text_entry() != nullptr) && (app.text_entry()->kind == TextEntryKind::RemoveMappings));
    EXPECT_TRUE(app.status_message().find("Remove from Talker A output port") != std::string_view::npos);
    type(app, " 0:2:4:0");
    app.handle_key(KEY_ENTER);
    auto const remove = action_of(app.take_pending_actions(), ControllerActionKind::RemoveAudioMappings);
    EXPECT_TRUE(remove.has_value());
    EXPECT_TRUE((remove->request.desc_type == 0x000f) && (remove->request.desc_index == 0));
    EXPECT_EQ(remove->request.control_values.size(), size_t{8});
}

TEST(controller_app_maps, a_line_that_is_no_port_and_mappings_sends_nothing_and_starts_again)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();
    for (std::string_view const bad : {"", "1", "1 ", "1 1:0:0", "1 1:0:0:0,", "70000 1:0:0:0", "1 1:0:0:0 2:0:0:0"}) {
        app.handle_key('+');
        type(app, bad);
        app.handle_key(KEY_ENTER);
        EXPECT_TRUE(app.mode() == ControllerMode::TextEntry);
        EXPECT_TRUE((app.text_entry() != nullptr) && app.text_entry()->text.empty());
        EXPECT_TRUE(app.take_pending_actions().empty());
        app.handle_key(KEY_ESCAPE);
    }
    // Where there is no stream under the cursor there is no entity to ask.
    ControllerTuiApp empty{};
    for (int const key : {'m', '+', '-'}) {
        empty.handle_key(key);
        EXPECT_TRUE(empty.mode() == ControllerMode::Normal);
        EXPECT_TRUE(empty.status_message().find("An audio map is a stream port's") != std::string_view::npos);
        empty.set_status("Ready");
    }
}

/// Have @p app ask for the first audio map of port 0 of the entity under the cursor, as 'm' and
/// Enter do, and take the read away: the view then takes one answer of a first map.
void ask_for_a_map(ControllerTuiApp& app)
{
    app.handle_key('m');
    app.handle_key(KEY_ENTER);
    (void)app.take_pending_actions();
}

/// A GET_AUDIO_MAP answer of STREAM_PORT_INPUT 1 of Both C: map @p map_index of @p number_of_maps,
/// with one mapping.
auto map_answer(uint16_t const map_index, uint16_t const number_of_maps) -> CommandCompletedEvent
{
    auto const high = [](uint16_t const v) { return static_cast<uint8_t>(v >> 8U); };
    auto const low = [](uint16_t const v) { return static_cast<uint8_t>(v & 0xFFU); };
    return completed(
        BOTH_C,
        atdecc::AEM_COMMAND_GET_AUDIO_MAP,
        atdecc::AEM_STATUS_SUCCESS,
        {0x00,
         0x0e,
         0x00,
         0x01,
         high(map_index),
         low(map_index),
         high(number_of_maps),
         low(number_of_maps),
         0x00,
         0x01,
         0x00,
         0x00,
         0,
         1,
         0,
         1,
         0,
         0,
         0,
         0});
}

// The map after a map is the next index while the port has one; the map after map 65535 is none.
TEST(controller_app_maps, the_map_after_a_map_is_none_at_the_last_map_and_at_the_last_index)
{
    EXPECT_TRUE(map_after(0, 2) == std::optional<uint16_t>{1});
    EXPECT_FALSE(map_after(1, 2).has_value());
    EXPECT_FALSE(map_after(0, 0).has_value());
    EXPECT_TRUE(map_after(0xFFFD, 0xFFFF) == std::optional<uint16_t>{0xFFFE});
    EXPECT_FALSE(map_after(0xFFFE, 0xFFFF).has_value());
    EXPECT_FALSE(map_after(0xFFFF, 0xFFFF).has_value());
    EXPECT_FALSE(map_after(0xFFFF, 1).has_value());
}

// A first map is taken only when a read of one is owed an answer; a later map only when it is the
// one asked for.
TEST(controller_app_maps, an_answer_is_taken_only_when_it_is_of_a_map_that_was_asked_for)
{
    EXPECT_TRUE(map_answer_is_taken(0, 1, std::nullopt));
    EXPECT_TRUE(map_answer_is_taken(0, 2, std::optional<uint16_t>{1}));
    EXPECT_FALSE(map_answer_is_taken(0, 0, std::nullopt));
    EXPECT_FALSE(map_answer_is_taken(0, 0, std::optional<uint16_t>{1}));
    EXPECT_TRUE(map_answer_is_taken(1, 0, std::optional<uint16_t>{1}));
    EXPECT_FALSE(map_answer_is_taken(1, 0, std::optional<uint16_t>{2}));
    EXPECT_FALSE(map_answer_is_taken(1, 5, std::nullopt));
    EXPECT_FALSE(map_answer_is_taken(0xFFFF, 1, std::optional<uint16_t>{0}));
}

// An answer nobody asked for opens no view and asks for nothing.
TEST(controller_app_maps, an_answer_of_a_first_map_that_was_not_asked_for_is_left_out)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();
    app.handle_event(map_answer(0, 2));
    EXPECT_TRUE((app.mode() == ControllerMode::Normal) && (app.entity_detail() == nullptr));
    EXPECT_TRUE(app.take_pending_actions().empty());
    // Two reads asked for: two answers are taken, and a third is not.
    ask_for_a_map(app);
    ask_for_a_map(app);
    app.handle_event(map_answer(0, 1));
    app.handle_event(map_answer(0, 1));
    EXPECT_EQ(detail_lines(app).size(), size_t{2});
    app.handle_key(KEY_ESCAPE);
    app.handle_event(map_answer(0, 1));
    EXPECT_TRUE(app.entity_detail() == nullptr);
}

// A stream row's format gets what the name and the two columns after it leave, and nothing in a
// row too narrow for them: 1 - 0 - 2 and 2 - 1 - 2 are no column counts.
TEST(controller_app_rows, a_row_too_narrow_for_a_name_and_its_separator_has_no_format_columns)
{
    EXPECT_EQ(stream_row_format_columns(20, 10), size_t{8});
    EXPECT_EQ(stream_row_format_columns(3, 1), size_t{0});
    EXPECT_EQ(stream_row_format_columns(2, 1), size_t{0});
    EXPECT_EQ(stream_row_format_columns(1, 0), size_t{0});
    EXPECT_EQ(stream_row_format_columns(2, 0), size_t{0});
    EXPECT_EQ(stream_row_format_columns(4, 9), size_t{0});
}

TEST(controller_app_rows, a_name_gets_half_of_a_stream_row_and_the_format_the_rest)
{
    using Text = StreamRowText;
    // Both fit.
    EXPECT_TRUE(fit_stream_row_text({"Main Left", "AAF 48k"}, 40) == Text({"Main Left", "AAF 48k"}));
    // Both are cut: 10 for the name, 20 - 10 - 2 for the format.
    EXPECT_TRUE(fit_stream_row_text({"A long stream name", "AAF 48k 8ch 24bit"}, 20) == Text({"A long str", "AAF 48k "}));
    // A short name leaves its share to the format: 20 - 4 - 2.
    EXPECT_TRUE(fit_stream_row_text({"Main", "AAF 48k 8ch 24bit"}, 20) == Text({"Main", "AAF 48k 8ch 24"}));
    // No name, no separator.
    EXPECT_TRUE(fit_stream_row_text({"", "AAF 48k 8ch 24bit"}, 12) == Text({"", "AAF 48k 8ch "}));
    // Half of one column is none, and neither fits.
    EXPECT_TRUE(fit_stream_row_text({"Main", "AAF"}, 1) == Text({"", ""}));
    EXPECT_TRUE(fit_stream_row_text({"Main", "AAF"}, 0) == Text({"", ""}));
}

TEST(controller_app_rows, a_stream_row_shows_its_marks_its_index_its_name_and_its_format)
{
    StreamRow row{.kind = StreamRowKind::Talker, .stream_index = 3, .stream_name = "Main Left", .format = "AAF 48k"};
    EXPECT_EQ(format_stream_row(row, {}, 30), std::string{"     T3  Main Left  AAF 48k   "});
    EXPECT_EQ(format_stream_row(row, {.cursor = true}, 30), std::string{"  >  T3  Main Left  AAF 48k   "});
    EXPECT_EQ(format_stream_row(row, {.pending = true}, 30), std::string{"   * T3  Main Left  AAF 48k   "});
    row.kind = StreamRowKind::Listener;
    row.stream_index = 12;
    row.stream_name.clear();
    row.format.clear();
    EXPECT_EQ(format_stream_row(row, {.cursor = true, .pending = true}, 34), std::string{"  >* L12  (format pending...)     "});
}

// However narrow the terminal makes the pane, a row is as wide as the pane.
TEST(controller_app_rows, a_stream_row_is_as_wide_as_it_is_told_to_be)
{
    StreamRow const row{
        .kind = StreamRowKind::Talker, .stream_index = 65535, .stream_name = "A long stream name", .format = "AAF 48k 8ch"};
    for (int width = 0; width < 60; ++width) {
        EXPECT_EQ(format_stream_row(row, {.cursor = true}, width).size(), static_cast<size_t>(width));
    }
    EXPECT_EQ(format_stream_row(row, {}, 11), std::string(11, ' '));
    EXPECT_EQ(format_stream_row(row, {}, -1), std::string{});
}

// An answer that says it is map 65535 has no map after it: 65535 + 1 is not map 0, and the first
// map is not read again.
TEST(controller_app_maps, an_answer_of_map_65535_has_no_map_after_it_to_ask_for)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(map_answer(0xFFFF, 1));
    EXPECT_TRUE(app.take_pending_actions().empty());
}

// An entity that answers every read with the first map is asked for the second map once. Its
// second answer is not the map asked for: nothing more is read and nothing is added to the view.
TEST(controller_app_maps, an_entity_that_never_moves_on_from_the_first_map_is_not_read_without_end)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(map_answer(0, 2));
    auto const second = action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap);
    EXPECT_TRUE(second.has_value() && (second->request.map_index == 1));
    EXPECT_EQ(detail_lines(app).size(), size_t{2});
    for (int i = 0; i < 3; ++i) {
        app.handle_event(map_answer(0, 2));
        EXPECT_TRUE(app.take_pending_actions().empty());
        EXPECT_EQ(detail_lines(app).size(), size_t{2});
    }
}

// An entity that answers every later read with the same later map: that map is taken once, the
// one after it is asked for once, and a repeat of it adds no line and asks for nothing.
TEST(controller_app_maps, an_entity_that_repeats_a_later_map_is_not_read_without_end)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(map_answer(0, 3));
    (void)app.take_pending_actions();
    app.handle_event(map_answer(1, 3));
    auto const third = action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap);
    EXPECT_TRUE(third.has_value() && (third->request.map_index == 2));
    EXPECT_EQ(detail_lines(app).size(), size_t{3});
    for (int i = 0; i < 3; ++i) {
        app.handle_event(map_answer(1, 3));
        EXPECT_TRUE(app.take_pending_actions().empty());
        EXPECT_EQ(detail_lines(app).size(), size_t{3});
    }
    // The map that was asked for is still taken when it comes, and ends the read.
    app.handle_event(map_answer(2, 3));
    EXPECT_EQ(detail_lines(app).size(), size_t{4});
    EXPECT_TRUE(app.take_pending_actions().empty());
}

TEST(controller_app_maps, an_audio_map_the_entity_answered_is_shown_and_its_later_maps_are_asked_for)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);

    // STREAM_PORT_INPUT 1 of Both C: map 0 of 2 with two mappings.
    app.handle_event(completed(
        BOTH_C,
        atdecc::AEM_COMMAND_GET_AUDIO_MAP,
        atdecc::AEM_STATUS_SUCCESS,
        {0x00, 0x0e, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x00, 0, 1, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0}));
    EXPECT_TRUE(app.mode() == ControllerMode::EntityDetail);
    EXPECT_TRUE((app.entity_detail() != nullptr) && (app.entity_detail()->name == "Both C: audio map of STREAM_PORT_INPUT 1"));
    EXPECT_TRUE(app.entity_detail()->lines.front().bold);
    EXPECT_TRUE(
        (detail_lines(app) ==
         std::vector<std::string>{
             "Audio map of STREAM_PORT_INPUT 1",
             "  cluster 0 channel 0  <-  stream 1 channel 1",
             "  cluster 1 channel 0  <-  stream 1 channel 0"}));
    EXPECT_TRUE(app.status_message().find("2 mappings of STREAM_PORT_INPUT 1") != std::string_view::npos);
    auto const next = action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap);
    EXPECT_TRUE(next.has_value());
    EXPECT_TRUE((next->request.talker_entity_id == BOTH_C) && (next->request.desc_type == 0x000e));
    EXPECT_TRUE((next->request.desc_index == 1) && (next->request.map_index == 1));

    // Map 1 of 2 is added to the view; there is no map after it to ask for.
    app.handle_event(
        completed(BOTH_C, atdecc::AEM_COMMAND_GET_AUDIO_MAP, atdecc::AEM_STATUS_SUCCESS, {0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00,
                                                                                          0x02, 0x00, 0x01, 0x00, 0x00, 0,    1,
                                                                                          0,    7,    0,    200,  0,    0}));
    EXPECT_EQ(detail_lines(app).size(), size_t{4});
    EXPECT_EQ(detail_lines(app).back(), std::string{"  cluster 200 channel 0  <-  stream 1 channel 7"});
    EXPECT_TRUE(app.status_message().find("3 mappings of STREAM_PORT_INPUT 1") != std::string_view::npos);
    EXPECT_TRUE(app.take_pending_actions().empty());

    // Esc leaves the view, as it leaves the descriptors.
    app.handle_key(KEY_ESCAPE);
    EXPECT_TRUE((app.mode() == ControllerMode::Normal) && (app.entity_detail() == nullptr));
}

TEST(controller_app_maps, an_output_ports_map_reads_stream_from_cluster_and_an_empty_one_says_so)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(completed(
        TALKER_A, atdecc::AEM_COMMAND_GET_AUDIO_MAP, atdecc::AEM_STATUS_SUCCESS, {0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                                                  0x01, 0x00, 0x01, 0x00, 0x00, 0,    0,
                                                                                  0,    2,    0,    4,    0,    0}));
    EXPECT_TRUE(
        (detail_lines(app) ==
         std::vector<std::string>{"Audio map of STREAM_PORT_OUTPUT 0", "  stream 0 channel 2  <-  cluster 4 channel 0"}));

    // A port with no mapping, of an entity the lists do not have: it is named by its ID.
    Eui64 const stranger{0x02, 0x00, 0x00, 0xff, 0xfe, 0x00, 0x00, 0x09};
    app.handle_key(KEY_ESCAPE);
    ask_for_a_map(app);
    app.handle_event(completed(
        stranger,
        atdecc::AEM_COMMAND_GET_AUDIO_MAP,
        atdecc::AEM_STATUS_SUCCESS,
        {0x00, 0x0e, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00}));
    EXPECT_TRUE((detail_lines(app) == std::vector<std::string>{"Audio map of STREAM_PORT_INPUT 3", "  (no mapping)"}));
    EXPECT_TRUE(app.entity_detail()->name.find("02:00:00:ff:fe:00:00:09") != std::string::npos);
    EXPECT_TRUE(app.status_message().find("0 mappings of STREAM_PORT_INPUT 3") != std::string_view::npos);
}

TEST(controller_app_maps, a_map_the_entity_refused_or_cut_short_shows_nothing)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();
    app.handle_event(completed(
        BOTH_C,
        atdecc::AEM_COMMAND_GET_AUDIO_MAP,
        atdecc::AEM_STATUS_NOT_SUPPORTED,
        {0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}));
    app.handle_event(
        completed(BOTH_C, atdecc::AEM_COMMAND_GET_AUDIO_MAP, atdecc::AEM_STATUS_SUCCESS, {0x00, 0x0e, 0x00, 0x00, 0x00, 0x00}));
    EXPECT_TRUE((app.mode() == ControllerMode::Normal) && (app.entity_detail() == nullptr));
    EXPECT_TRUE(app.take_pending_actions().empty());
}

TEST(controller_app_maps, mappings_the_entity_took_have_their_ports_map_read_again)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    (void)app.take_pending_actions();
    for (uint16_t const command : {atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS}) {
        app.handle_event(completed(
            BOTH_C, command, atdecc::AEM_STATUS_SUCCESS, {0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0, 1, 0, 0, 0, 0, 0, 0}));
        auto const read = action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap);
        EXPECT_TRUE(read.has_value());
        EXPECT_TRUE((read->request.talker_entity_id == BOTH_C) && (read->request.desc_type == 0x000e));
        EXPECT_TRUE((read->request.desc_index == 1) && (read->request.map_index == 0));
    }
    // Mappings the entity refused change nothing: there is nothing new to read.
    app.handle_event(completed(
        BOTH_C,
        atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS,
        atdecc::AEM_STATUS_BAD_ARGUMENTS,
        {0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0}));
    EXPECT_TRUE(app.take_pending_actions().empty());
}

// A later map is added to the view only when the view asked for it: one of another port than the
// one shown is left out, and so is one that comes after the descriptors took the pane back.
TEST(controller_app_maps, a_later_map_the_view_did_not_ask_for_is_left_out)
{
    ControllerTuiApp app{};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(
        completed(BOTH_C, atdecc::AEM_COMMAND_GET_AUDIO_MAP, atdecc::AEM_STATUS_SUCCESS, {0x00, 0x0e, 0x00, 0x01, 0x00, 0x00, 0x00,
                                                                                          0x02, 0x00, 0x01, 0x00, 0x00, 0,    1,
                                                                                          0,    1,    0,    0,    0,    0}));
    EXPECT_EQ(detail_lines(app).size(), size_t{2});
    app.handle_event(
        completed(BOTH_C, atdecc::AEM_COMMAND_GET_AUDIO_MAP, atdecc::AEM_STATUS_SUCCESS, {0x00, 0x0e, 0x00, 0x00, 0x00, 0x01, 0x00,
                                                                                          0x02, 0x00, 0x01, 0x00, 0x00, 0,    0,
                                                                                          0,    5,    0,    5,    0,    0}));
    EXPECT_TRUE(
        (detail_lines(app) ==
         std::vector<std::string>{"Audio map of STREAM_PORT_INPUT 1", "  cluster 0 channel 0  <-  stream 1 channel 1"}));
    // The descriptors of an entity take the pane back: the map the view had asked for is no
    // longer taken, and the pane keeps the descriptors.
    app.handle_event(EntityDetailReadyEvent{.detail = EntityDetail{.entity_id = BOTH_C, .name = "Both C", .lines = {}}});
    app.handle_event(map_answer(1, 2));
    EXPECT_TRUE((app.entity_detail() != nullptr) && (app.entity_detail()->name == "Both C"));
    EXPECT_TRUE(detail_lines(app).empty());
    // A first map that is asked for after them starts a view anew.
    app.handle_key(KEY_ESCAPE);
    ask_for_a_map(app);
    app.handle_event(map_answer(0, 1));
    EXPECT_EQ(detail_lines(app).size(), size_t{2});
}

TEST(controller_app_rows, stream_names_and_formats_in_rows)
{
    ControllerTuiApp app{};
    std::vector<EntityDisplayInfo> entities = {
        EntityDisplayInfo{
            .entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07},
            .name = "NamedEntity",
            .talker_stream_sources = 1,
            .listener_stream_sinks = 1,
            .has_talker = true,
            .has_listener = true,
            .talker_stream_formats = {"AAF 48k 2ch"},
            .listener_stream_formats = {"AM824 48k 8ch"},
            .talker_stream_names = {"Stream Out 1"},
            .listener_stream_names = {"Stream In 1"},
        },
    };
    app.update_entities(entities);
    auto const& t_rows = app.talker_rows();
    auto const& l_rows = app.listener_rows();

    // Row 0 is header, Row 1 is the stream
    EXPECT_EQ(t_rows[1].stream_name, "Stream Out 1");
    EXPECT_EQ(t_rows[1].format, "AAF 48k 2ch");
    EXPECT_EQ(l_rows[1].stream_name, "Stream In 1");
    EXPECT_EQ(l_rows[1].format, "AM824 48k 8ch");
}

/// The connection of listener input @p sink of Both C to Talker A.
auto connection_of(uint16_t const sink) -> ConnectionAddedEvent
{
    ActiveConnection conn{};
    conn.talker_entity_id = TALKER_A;
    conn.listener_entity_id = BOTH_C;
    conn.listener_unique_id = sink;
    return ConnectionAddedEvent{conn};
}

TEST(controller_app_limits, an_entity_that_says_it_has_65535_streams_gets_rows_up_to_the_limit)
{
    ControllerTuiApp app{{.streams_per_entity = 3}};
    std::vector<EntityDisplayInfo> const entities{EntityDisplayInfo{
        .entity_id = TALKER_A,
        .talker_stream_sources = 65535,
        .listener_stream_sinks = 3,
        .has_talker = true,
        .has_listener = true}};
    app.update_entities(entities);
    // A header, then the streams.
    EXPECT_EQ(app.talker_rows().size(), size_t{1 + 3});
    EXPECT_EQ(app.listener_rows().size(), size_t{1 + 3});

    ControllerTuiApp by_default{};
    by_default.update_entities(entities);
    EXPECT_EQ(by_default.talker_rows().size(), size_t{1 + 256});
    by_default.set_limits({.streams_per_entity = 5});
    by_default.update_entities(entities);
    EXPECT_EQ(by_default.talker_rows().size(), size_t{1 + 5});
}

TEST(controller_app_limits, a_full_connection_list_keeps_what_it_has_and_counts_the_rest)
{
    ControllerTuiApp app{{.connections = 2}};
    app.handle_event(connection_of(0));
    app.handle_event(connection_of(1));
    app.handle_event(connection_of(2));
    EXPECT_EQ(app.connection_count(), size_t{2});
    EXPECT_EQ(app.refused_connections(), uint64_t{1});
    EXPECT_EQ(app.status_message(), std::string_view{"The connection list is full: 2 connections, 1 not listed"});

    // An input that is listed is listed anew, and one that is removed makes room.
    app.handle_event(connection_of(1));
    EXPECT_EQ(app.refused_connections(), uint64_t{1});
    app.handle_event(ConnectionRemovedEvent{.listener_entity_id = BOTH_C, .listener_unique_id = 0});
    app.handle_event(connection_of(2));
    EXPECT_EQ(app.connection_count(), size_t{2});
    EXPECT_EQ(app.refused_connections(), uint64_t{1});
}

TEST(controller_app_limits, an_audio_map_is_listed_up_to_the_limit_and_no_later_map_is_asked_for)
{
    ControllerTuiApp app{{.mappings = 2}};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(map_answer(0, 65535));
    EXPECT_TRUE(action_of(app.take_pending_actions(), ControllerActionKind::GetAudioMap).has_value());
    app.handle_event(map_answer(1, 65535));
    EXPECT_TRUE(app.take_pending_actions().empty());
    EXPECT_EQ(detail_lines(app).size(), size_t{1 + 2 + 1});
    EXPECT_EQ(detail_lines(app).back(), std::string{"  (the list ends at 2 mappings)"});
}

TEST(controller_app_limits, an_audio_map_of_exactly_the_limit_is_whole)
{
    ControllerTuiApp app{{.mappings = 2}};
    app.update_entities(make_test_entities());
    ask_for_a_map(app);
    app.handle_event(map_answer(0, 2));
    (void)app.take_pending_actions();
    app.handle_event(map_answer(1, 2));
    EXPECT_EQ(detail_lines(app).size(), size_t{1 + 2});
}

TEST(controller_app_limits, a_limit_the_controller_reached_is_the_status)
{
    ControllerTuiApp app{};
    app.handle_event(LimitReachedEvent{.entity_id = TALKER_A, .limit = ControllerLimit::StreamsPerEntity, .maximum = 256});
    EXPECT_TRUE(app.status_message().ends_with("the limit streams-per-entity is 256"));
}

TEST_MAIN(statusbar_atdecc_tools, atdecc_controller_tui_test)
