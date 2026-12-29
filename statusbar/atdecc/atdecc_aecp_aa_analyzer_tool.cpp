// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AECP Address Access & Memory Object Upload Analyzer Tool
///
/// Reads a pcap/pcapng capture and analyzes AECP Address Access conversations
/// and Memory Object Upload sessions (Annex D). Reports response times, errors,
/// retransmits, upload state machine tracking, and transfer integrity.

#include "statusbar/atdecc/atdecc_aecp_aa_analysis.hpp"
#include "statusbar/avtp/avtp_capture_walk.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/config/config.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/pcap/pcap.hpp"
#include "statusbar/stats/stats.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <print>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::ieee;
using namespace statusbar::pcap;

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

struct AnalyzerConfig
{
    std::string input_file;
    Eui64 controller_filter{};
    Eui64 target_filter{};
    bool has_controller_filter{false};
    bool has_target_filter{false};
    bool verbose{false};
};

static auto build_arg_specs(AnalyzerConfig& cfg) -> args::ArgumentSpecs
{
    args::ArgumentSpecs specs;
    specs.add_file("input", "Input pcap/pcapng file", "", [&](auto v) { cfg.input_file = std::string{v}; });
    specs.add<std::string>("controller", "Filter by controller entity ID", "", [&](std::string v) {
        if (!v.empty()) {
            if (auto parsed = eui64_from_string(v); parsed.has_value()) {
                cfg.controller_filter = *parsed;
                cfg.has_controller_filter = true;
            }
        }
    });
    specs.add<std::string>("target", "Filter by target entity ID", "", [&](std::string v) {
        if (!v.empty()) {
            if (auto parsed = eui64_from_string(v); parsed.has_value()) {
                cfg.target_filter = *parsed;
                cfg.has_target_filter = true;
            }
        }
    });
    specs.add_flag("verbose", "Print per-packet details", [&](auto v) { cfg.verbose = v; });
    return specs;
}

// ---------------------------------------------------------------------------
// Report formatting (tool-specific)
// ---------------------------------------------------------------------------

// Use ieee::to_string() directly for Eui64/Eui48 formatting

[[nodiscard]] static auto is_contiguous_transfer(AddressTracker const& trk) -> bool
{
    return (trk.gap_count == 0) && (trk.backward_count == 0) && (trk.overlap_count == 0);
}

static void print_address_tracker(char const* mode, AddressTracker const& trk)
{
    if (!trk.has_first) {
        return;
    }
    std::println("\n  {} address transfer:", mode);
    std::println("    Address range:       0x{:X}..0x{:X}", trk.first_address, trk.expected_next);
    std::println("    Total bytes:         {}", trk.total_bytes);
    std::println("    Gaps:                {}", trk.gap_count);
    std::println("    Backward moves:      {}", trk.backward_count);
    std::println("    Overlaps:            {}", trk.overlap_count);
    if (is_contiguous_transfer(trk)) {
        std::println("    Transfer:            CONTIGUOUS (no gaps or backward moves)");
    }
    for (auto const& issue : trk.issues) {
        std::println("      {}", issue);
    }
}

static void print_conversation_report(ConversationStats const& conv, uint64_t capture_start_us)
{  // NOLINT(statusbar-block-statements) a long block that waits for a split
    std::println(
        "\n--- AA Conversation: controller={} -> target={} ---\n",
        ieee::to_string(conv.controller).view(),
        ieee::to_string(conv.target).view());

    std::println("  Summary:");
    std::println("    Commands sent:       {}", conv.commands_sent);
    std::println("    Responses received:  {}", conv.responses_received);
    std::println("    Unanswered:          {}", conv.unanswered.size());
    std::println("    Retransmits:         {}", conv.retransmits);
    std::println("    Duplicate payloads:  {}", conv.duplicate_payloads);

    if (!conv.status_counts.empty()) {
        std::println("\n  Status breakdown:");
        for (auto const& [status, count] : conv.status_counts) {
            std::println("    {:<24} {}", aa_status_name(status), count);
        }
    }

    std::println("\n  TLV mode breakdown:");
    std::println("    READ:                {}", conv.read_count);
    std::println("    WRITE:               {}", conv.write_count);
    std::println("    EXECUTE:             {}", conv.execute_count);

    print_address_tracker("READ", conv.read_tracker);
    print_address_tracker("WRITE", conv.write_tracker);

    if (!conv.rtt_us.empty()) {
        std::vector<double> sorted(conv.rtt_us.begin(), conv.rtt_us.end());
        auto ds = stats::analyze(std::move(sorted));
        std::println("\n  Response time (microseconds):");
        std::println("    Min:       {:>10.0f}", ds.min);
        std::println("    Max:       {:>10.0f}", ds.max);
        std::println("    Mean:      {:>10.0f}", ds.mean);
        std::println("    Median:    {:>10.0f}", ds.median);
        std::println("    P95:       {:>10.0f}", ds.p95);
        std::println("    P99:       {:>10.0f}", ds.p99);
        std::println("    Std Dev:   {:>10.0f}", ds.stddev);
        std::vector<double> rtt_copy(conv.rtt_us.begin(), conv.rtt_us.end());
        auto hist = stats::histogram(rtt_copy, stats::log_scale_us_buckets());
        if (hist.total_count > 0) {
            std::string bar_chart;
            bar_chart.reserve(512);
            stats::format_histogram_to(std::back_inserter(bar_chart), hist);
            std::println("\n  Response time histogram:");
            std::print("{}", bar_chart);
        }
    }

    if (!conv.retransmit_details.empty()) {
        std::println("\n  Retransmit details:");
        for (auto const& r : conv.retransmit_details) {
            double const t = capture_seconds_between(capture_start_us, r.time_us);
            std::println(
                "    seq={} at {:.3f}s (retransmitted {}x, response after {:.1f}us)",
                r.sequence_id,
                t,
                r.retransmit_count,
                r.response_time_us);
        }
    }

    if (!conv.errors.empty()) {
        std::println("\n  Errors:");
        for (auto const& e : conv.errors) {
            double const t = capture_seconds_between(capture_start_us, e.time_us);
            std::println("    seq={} at {:.3f}s {} {}", e.sequence_id, t, aa_status_name(e.status), e.detail);
        }
    }

    if (!conv.unanswered.empty()) {
        std::println("\n  Unanswered commands:");
        for (auto const& u : conv.unanswered) {
            double const t = capture_seconds_between(capture_start_us, u.send_time_us);
            std::println("    seq={} at {:.3f}s ({})", u.sequence_id, t, format_tlv_detail(u));
        }
    }
}

/// Print how long the store took, and the whole upload, once the store has completed.
static void print_store_times(UploadSession const& session)
{
    if ((session.store_complete_time_us > 0) && (session.store_request_time_us > 0)) {
        double const s = capture_seconds_between(session.store_request_time_us, session.store_complete_time_us);
        std::println("    Store time:          {:.3f}s", s);
    }
    if ((session.store_complete_time_us > 0) && (session.upload_start_time_us > 0)) {
        double const s = capture_seconds_between(session.upload_start_time_us, session.store_complete_time_us);
        std::println("    Total time:          {:.3f}s", s);
    }
}

/// Print the summary of an upload that reached its transfer phase.
static void print_upload_summary(UploadSession const& session)
{
    std::println("\n  Upload summary:");
    std::println("    Upload operation_id: {}", session.upload_operation_id);
    if (session.write_count > 0) {
        std::println("    Bytes transferred:   {}", session.bytes_transferred);
        std::println("    Write commands:      {}", session.write_count);
        if (session.last_write_time_us > session.first_write_time_us) {
            double const xfer = static_cast<double>(session.last_write_time_us - session.first_write_time_us) / 1e6;
            std::println("    Transfer time:       {:.3f}s", xfer);
            std::println("    Transfer rate:       {:.1f} KiB/s", static_cast<double>(session.bytes_transferred) / 1024.0 / xfer);
        }
    }
    if (session.store_operation_id != 0) {
        std::println("    Store operation_id:  {}", session.store_operation_id);
        std::println("    Store type:          {}", operation_type::name(session.store_operation_type));
    }
    if (session.status_update_count > 0) {
        std::println("    Status updates:      {}", session.status_update_count);
        std::println("    Last progress:       {:.1f}%", static_cast<double>(session.last_percent_complete) / 10.0);
    }
    print_store_times(session);
}

static void print_upload_session_report(UploadSession const& session, size_t index)
{
    std::println(
        "\n--- Upload Session #{}: controller={} -> target={}, descriptor_index={} ---\n",
        index + 1,
        ieee::to_string(session.controller).view(),
        ieee::to_string(session.target).view(),
        session.descriptor_index);

    std::println("  Phase:               {}", upload_phase_name(session.phase));

    if (!session.timeline.empty()) {
        std::println("\n  Phase timeline:");
        for (auto const& entry : session.timeline) {
            std::println("    {}", entry);
        }
    }

    if (session.phase >= UploadPhase::Transferring) {
        print_upload_summary(session);
    }

    print_address_tracker("WRITE", session.write_tracker);

    if (session.issues.empty()) {
        std::println("\n  Issues: NONE");
    } else {
        std::println("\n  Issues:");
        for (auto const& issue : session.issues) {
            std::println("    {}", issue);
        }
    }
}

// ---------------------------------------------------------------------------
// Packet dispatch helpers
// ---------------------------------------------------------------------------

static void handle_aa_packet(AnalysisState& state, std::span<uint8_t const> payload, uint64_t capture_us, bool verbose)
{
    AecpAaDu pdu{};
    span_load(pdu, payload.subspan(0, AecpAaDu::LENGTH));

    ConversationKey const ck{pdu.common.controller_entity_id, pdu.common.target_entity_id};
    auto& conv = state.conversations[ck];
    conv.controller = pdu.common.controller_entity_id;
    conv.target = pdu.common.target_entity_id;

    if (pdu.common.is_command()) {
        process_aa_command(conv, state, pdu, payload, capture_us);
    } else {
        process_aa_response(conv, state, pdu, capture_us);
    }

    if (verbose) {
        uint16_t const seq = pdu.common.sequence_id.get();
        if (pdu.common.is_command()) {
            std::println("  [{:.6f}] AA CMD seq={} tlvs={}", static_cast<double>(capture_us) / 1e6, seq, pdu.tlv_count.get());
        } else {
            std::println(
                "  [{:.6f}] AA RSP seq={} status={}",
                static_cast<double>(capture_us) / 1e6,
                seq,
                aa_status_name(pdu.common.status()));
        }
    }
}

/// The AEM PDU at the start of a payload that is long enough to hold one.
static auto loaded_aem(std::span<uint8_t const> payload) -> AemDu
{
    AemDu aem{};
    span_load(aem, payload.subspan(0, AemDu::LENGTH));
    return aem;
}

/// The operation payload that follows the AEM PDU, when it is there and names a memory object.
static auto memory_object_operation(std::span<uint8_t const> payload) -> std::optional<aem::AemStartOperationCommandPayload>
{
    constexpr size_t OP_PAYLOAD_LEN = 8;
    if (payload.size() < (AemDu::LENGTH + OP_PAYLOAD_LEN)) {
        return std::nullopt;
    }

    aem::AemStartOperationCommandPayload op_payload{};
    span_load(op_payload, payload.subspan(AemDu::LENGTH, OP_PAYLOAD_LEN));
    if (op_payload.descriptor_type.get() != DESCRIPTOR_MEMORY_OBJECT) {
        return std::nullopt;
    }
    return op_payload;
}

/// What the upload analysis reads from an operation PDU and its payload.
static auto operation_fields(AemDu const& aem, aem::AemStartOperationCommandPayload const& op_payload) -> AemOperationFields
{
    return {
        .controller = aem.controller_entity_id,
        .target = aem.target_entity_id,
        .desc_index = op_payload.descriptor_index.get(),
        .seq = aem.sequence_id.get(),
        .op_id = op_payload.operation_id.get(),
        .op_type_or_pct = op_payload.operation_type.get(),
        .status = aem.status(),
        .is_command = aem.is_command(),
    };
}

/// Hand an operation PDU to the upload analysis that its command code and message type select.
static void analyze_operation(AnalysisState& state, AemDu const& aem, AemOperationFields const& fields, uint64_t capture_us)
{
    uint16_t const cmd_code = aem.command_code();
    if ((cmd_code == AEM_COMMAND_START_OPERATION) && aem.is_command()) {
        process_aem_start_operation_command(state, fields, capture_us);
    } else if ((cmd_code == AEM_COMMAND_START_OPERATION) && aem.is_response()) {
        process_aem_start_operation_response(state, fields, capture_us);
    } else if (cmd_code == AEM_COMMAND_ABORT_OPERATION) {
        process_aem_abort_operation(state, fields, capture_us);
    } else if ((cmd_code == AEM_COMMAND_OPERATION_STATUS) && aem.is_unsolicited()) {
        process_aem_operation_status(state, fields, capture_us);
    }
}

/// Returns true if an AEM memory-object operation packet was processed.
static auto handle_aem_packet(AnalysisState& state, std::span<uint8_t const> payload, uint64_t capture_us, bool verbose) -> bool
{
    auto const aem = loaded_aem(payload);
    auto const op_payload = memory_object_operation(payload);
    if (!op_payload) {
        return false;
    }
    analyze_operation(state, aem, operation_fields(aem, *op_payload), capture_us);

    if (verbose) {
        uint16_t const seq = aem.sequence_id.get();
        std::println("  [{:.6f}] AEM {} seq={}", static_cast<double>(capture_us) / 1e6, aem_command_name(aem.command_code()), seq);
    }
    return true;
}

static void print_report(
    std::string_view input_file,
    AnalysisState const& state,
    uint32_t total_packets,
    uint32_t aa_packets,
    uint32_t aem_packets,
    uint64_t last_time_us)
{  // NOLINT(statusbar-block-statements) the report, printed from top to bottom
    double const duration_s = capture_seconds_between(state.capture_start_us, last_time_us);
    std::println("=== AECP Address Access & Upload Analysis ===\n");
    std::println(
        "Capture: {} ({} packets, {:.3f}s duration, {} AA packets, {} AEM operation packets)",
        input_file,
        total_packets,
        duration_s,
        aa_packets,
        aem_packets);

    size_t idx = 0;
    for (auto const& [key, session] : state.upload_sessions) {
        print_upload_session_report(session, idx++);
    }
    for (auto const& [key, conv] : state.conversations) {
        print_conversation_report(conv, state.capture_start_us);
    }
    if (state.conversations.empty() && state.upload_sessions.empty()) {
        std::println("\nNo Address Access or Memory Object Upload packets found.");
    }
    std::println("");
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

static void print_usage(char const* program_name, args::ArgumentSpecs const& specs)
{
    config::default_print_usage(
        program_name,
        specs,
        "AECP Address Access & Memory Object Upload Analyzer. "
        "Analyzes AA conversations and firmware upload sessions in pcap captures.");
}

/// What the walk over a capture has counted.
struct WalkCounts
{
    uint32_t total{0};         ///< every packet of the file
    uint32_t aa{0};            ///< AECP Address Access PDUs analysed
    uint32_t aem{0};           ///< AEM PDUs that belong to an upload
    uint64_t last_time_us{0};  ///< the last packet's capture time
};

/// The AECPDU common header of @p payload, when the packet is an AECPDU that
/// the controller and target filters of @p cfg let through.
[[nodiscard]] static auto accepted_aecpdu(AnalyzerConfig const& cfg, uint16_t ethertype, Packet const& payload)
    -> std::optional<AecpDuCommon>
{
    bool const is_aecp = (ethertype == protocols::ETHERTYPE_AVTP) && (payload.size() >= AecpDuCommon::LENGTH) &&
        (payload[0] == avtp::AvtpSubtype::aecp);
    if (!is_aecp) {
        return std::nullopt;
    }
    AecpDuCommon common{};
    span_load(common, make_const_span(payload).first<AecpDuCommon::LENGTH>());
    bool const filtered_out = (cfg.has_controller_filter && (common.controller_entity_id != cfg.controller_filter)) ||
        (cfg.has_target_filter && (common.target_entity_id != cfg.target_filter));
    return filtered_out ? std::nullopt : std::optional{common};
}

/// Hand an accepted AECPDU to the Address Access or the AEM analysis.
static void analyze_aecpdu(
    AnalyzerConfig const& cfg,
    AnalysisState& state,
    WalkCounts& counts,
    AecpDuCommon const& common,
    Packet const& payload,
    uint64_t capture_us)
{
    if (common.is_address_access() && (payload.size() >= AecpAaDu::LENGTH)) {
        ++counts.aa;
        handle_aa_packet(state, payload, capture_us, cfg.verbose);
    } else if (common.is_aem() && (payload.size() >= AemDu::LENGTH)) {
        if (handle_aem_packet(state, payload, capture_us, cfg.verbose)) {
            ++counts.aem;
        }
    }
}

/// One packet of the capture: counted, and analysed when it is an AECPDU the
/// filters let through.
static void analyze_packet(
    AnalyzerConfig const& cfg,
    AnalysisState& state,
    WalkCounts& counts,
    uint64_t capture_us,
    uint16_t ethertype,
    Packet const& payload)
{
    ++counts.total;
    if (state.capture_start_us == 0) {
        state.capture_start_us = capture_us;
    }
    counts.last_time_us = capture_us;
    if (auto const common = accepted_aecpdu(cfg, ethertype, payload)) {
        analyze_aecpdu(cfg, state, counts, *common, payload, capture_us);
    }
}

/// Close what the capture left open and print the report.
static auto report_analysis(AnalyzerConfig const& cfg, AnalysisState& state, WalkCounts const& counts) -> int
{
    finalize_pending(state);
    print_report(cfg.input_file, state, counts.total, counts.aa, counts.aem, counts.last_time_us);
    return EXIT_SUCCESS;
}

/// Walk the capture, a classic pcap or a pcapng file (avtp::walk_capture), and
/// print the report.
static auto analyze_capture(AnalyzerConfig const& cfg) -> int
{
    AnalysisState state;
    WalkCounts counts;
    auto const walk = avtp::walk_capture(
        cfg.input_file,
        [&](uint64_t capture_us, Eui48 const& /*da*/, Eui48 const& /*sa*/, uint16_t ethertype, Packet const& payload) {
            analyze_packet(cfg, state, counts, capture_us, ethertype, payload);
        });
    if (!walk) {
        std::println(stderr, "Error: capture '{}': {}", cfg.input_file, walk.error().message());
        return EXIT_FAILURE;
    }
    return report_analysis(cfg, state, counts);
}

auto main(int argc, char* argv[]) -> int
{
    AnalyzerConfig cfg;
    auto specs = build_arg_specs(cfg);
    auto result = config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-aecp-aa-analyzer");
    if (!result) {
        return config::handled_builtin_command(result) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    if (cfg.input_file.empty()) {
        std::println(stderr, "Error: --input is required");
        return EXIT_FAILURE;
    }
    return analyze_capture(cfg);
}
