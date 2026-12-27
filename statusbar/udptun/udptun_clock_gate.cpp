// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_clock_gate.hpp"

#include <format>
#include <iterator>
#include <ostream>

namespace statusbar::udptun {

namespace {

using Out = std::ostreambuf_iterator<char>;

/// A worst-case error in the unit a reader takes in at a glance: integer
/// arithmetic, one decimal.
void print_accuracy(std::ostream& out, int64_t const accuracy_ns)
{
    if (accuracy_ns == ClockReport::UNBOUNDED) {
        std::format_to(Out{out}, "unbounded");
        return;
    }
    bool const in_ms = accuracy_ns >= 1'000'000;
    int64_t const unit_ns = in_ms ? 1'000'000 : 1'000;
    // Rounded up, a bound never reads low. The whole units and the rest of them are taken apart
    // first, so that no step is larger than the bound itself, whatever an option made it.
    int64_t const part_tenths = (((accuracy_ns % unit_ns) * 10) + (unit_ns - 1)) / unit_ns;  // 0 to 10
    int64_t const units = (accuracy_ns / unit_ns) + (part_tenths / 10);
    std::format_to(Out{out}, "+/-{}.{} {}", units, part_tenths % 10, in_ms ? "ms" : "us");
}

void print_tenths_of_seconds(std::ostream& out, int64_t const ns)
{
    int64_t const tenths = ns / 100'000'000;
    std::format_to(Out{out}, "{}.{} s", tenths / 10, tenths % 10);
}

void print_limit(std::ostream& out, int64_t const limit_ns)
{
    std::format_to(Out{out}, " (limit ");
    print_accuracy(out, limit_ns);
}

void print_link(std::ostream& out, ClockReport const& report)
{
    std::format_to(Out{out}, " link ");
    print_accuracy(out, report.link_accuracy_ns);
    print_limit(out, report.link_limit_ns);
    std::format_to(Out{out}, ", synced ");
    print_tenths_of_seconds(out, report.link_age_ns);
    std::format_to(Out{out}, " ago)");
}

void print_link_record(std::ostream& out, ClockReport const& report)
{
    std::format_to(Out{out}, " excursions={} outside=", report.link_excursions);
    print_tenths_of_seconds(out, report.link_outside_ns);
    std::format_to(Out{out}, " timeline_changes={}", report.link_timeline_changes);
}

void print_utc(std::ostream& out, ClockReport const& report)
{
    std::format_to(Out{out}, " utc ");
    print_accuracy(out, report.utc_accuracy_ns);
    if (report.utc_limit_ns > 0) {
        print_limit(out, report.utc_limit_ns);
        std::format_to(Out{out}, ") excursions={}", report.utc_excursions);
    }
}

/// Whether the session measures and sends: its clocks are inside their
/// limits and the reference's mapping holds.
[[nodiscard]] auto measured_by(ClockReport const& report) -> bool
{
    return report.usable && report.mapping_settled;
}

/// The figures of the reference's mapping that are worth a word: its
/// self-corrections, steps and far pairs where there were any, and that it
/// is not settled where it is not.
void print_mapping(std::ostream& out, ClockReport const& report)
{
    if (report.tai_self_corrections > 0) {
        std::format_to(Out{out}, "  tai filter self-corrections {}", report.tai_self_corrections);
    }
    if ((report.mapping_steps > 0) || (report.mapping_far_pairs > 0)) {
        std::format_to(Out{out}, "  clock steps {} far pairs {}", report.mapping_steps, report.mapping_far_pairs);
    }
    if (!report.mapping_settled) {
        std::format_to(Out{out}, "  clock on the move");
    }
}

}  // namespace

void print_clock_report(std::ostream& out, ClockReport const& report)
{
    if ((!report.has_link) && (!report.tracks_utc)) {
        return;
    }
    std::format_to(Out{out}, "  clock:");
    if (report.has_link) {
        print_link(out, report);
        print_link_record(out, report);
    }
    if (report.tracks_utc) {
        print_utc(out, report);
    }
    print_mapping(out, report);
    std::format_to(Out{out}, "{}\n", measured_by(report) ? "" : "  NOT USABLE: nothing measured or sent");
}

}  // namespace statusbar::udptun
